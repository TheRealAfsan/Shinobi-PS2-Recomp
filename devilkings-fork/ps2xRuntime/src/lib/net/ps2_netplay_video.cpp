// LOCAL PATCH (online co-op, 2026-11-29): the host's video to the guest (online_coop_plan.md, "Host video").
// Every presented picture is already in memory as RGBA (ps2_runtime.cpp, the PCSX2 GS path); while hosting online,
// player 2's half of it is handed to an encoder thread (newest wins, so a slow encode drops pictures instead of
// queueing them), scaled to 1280x720 YUV and encoded as low-latency H.264 by the first encoder that opens:
// NVENC (NVIDIA), AMF (AMD), QSV (Intel), then Windows Media Foundation (every PC). Each picture goes out as VIDEO
// packets: u32 frameId, u16 part, u16 parts, u8 key, then up to 1100 bytes of the Annex-B stream.
#include "ps2_netplay.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include "runtime/ps2_settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

bool ps2xNetHosting();         // ps2_netplay_game.cpp
double ps2xWidescreenShape();  // ps2_runtime.cpp: the host's picture shape (4:3 ... 32:9)
bool ps2xSplitHorizontal();    // ps2_coop.cpp
bool ps2xSplitActive();        // ps2_coop.cpp

namespace
{
    constexpr int kOutW = 1280, kOutH = 720, kFps = 60;
    constexpr size_t kChunk = 1100;

    struct Encoder
    {
        std::thread thread;
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<uint8_t> frame; // the newest half, RGBA
        uint32_t frameW = 0, frameH = 0;
        bool haveFrame = false, stop = false;
        std::atomic<bool> wantKey{true};
        AVCodecContext *ctx = nullptr;
        SwsContext *sws = nullptr;
        AVFrame *yuv = nullptr;
        AVPacket *pkt = nullptr;
        int swsW = 0, swsH = 0;
        int boxW = 0, boxH = 0; // the picture's box inside the frame (the host's shape)
        uint32_t frameId = 0;
        uint32_t padFrame = 0, encPadFrame = 0; // (X9 delay measure) the guest's newest pad when the picture was taken
        int64_t pts = 0;
        const char *name = "";
    };
    Encoder g_enc;

    // (2026-11-29) adaptive bitrate: home uploads are often under 8 Mbit/s or shared. The guest's NACKs (parts it never
    // got) against the parts sent, every 2 s: over 3% lost -> one step down (the encoder is opened again at the new rate,
    // starting with a key frame); 10 s under 0.5% -> one step up, never above [online] bitrate (Mbit/s, default 8).
    constexpr int kSteps[] = {8000, 6000, 4500, 3000, 2000}; // kbit/s
    constexpr int kStepCount = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));
    std::atomic<uint64_t> g_partsSent{0}, g_partsLost{0};
    int g_step = 0, g_topStep = 0;
    uint64_t g_windowStartMs = 0, g_cleanSinceMs = 0, g_sentAtWindow = 0, g_lostAtWindow = 0;

    uint64_t nowMsVideo()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    void closeEncoder()
    {
        if (g_enc.ctx)
            avcodec_free_context(&g_enc.ctx);
        if (g_enc.yuv)
            av_frame_free(&g_enc.yuv);
        if (g_enc.pkt)
            av_packet_free(&g_enc.pkt);
        sws_freeContext(g_enc.sws);
        g_enc.sws = nullptr;
        g_enc.swsW = g_enc.swsH = 0;
        g_enc.boxW = g_enc.boxH = 0;
    }

    // Called by the encoder thread before each picture: true = the rate changed (the encoder must be opened again).
    bool adaptBitrate()
    {
        const uint64_t now = nowMsVideo();
        if (!g_windowStartMs)
        {
            g_windowStartMs = g_cleanSinceMs = now;
            return false;
        }
        if (now - g_windowStartMs < 2000u)
            return false;
        const uint64_t sent = g_partsSent.load() - g_sentAtWindow, lost = g_partsLost.load() - g_lostAtWindow;
        g_sentAtWindow = g_partsSent.load();
        g_lostAtWindow = g_partsLost.load();
        g_windowStartMs = now;
        if (sent < 200u)
            return false; // (too little to judge: menus, a pause)
        const double loss = static_cast<double>(lost) / static_cast<double>(sent);
        if (loss > 0.03 && g_step + 1 < kStepCount)
        {
            ++g_step;
            g_cleanSinceMs = now;
            std::fprintf(stderr, "[net] the guest is losing %.1f%% of the picture: %.1f Mbit/s now\n", loss * 100.0, kSteps[g_step] / 1000.0);
            return true;
        }
        if (loss > 0.005)
        {
            g_cleanSinceMs = now;
            return false;
        }
        if (g_step > g_topStep && now - g_cleanSinceMs >= 10000u)
        {
            --g_step;
            g_cleanSinceMs = now;
            std::fprintf(stderr, "[net] the connection is clean: %.1f Mbit/s now\n", kSteps[g_step] / 1000.0);
            return true;
        }
        return false;
    }

    // (2026-11-29, 2% loss test: the guest's picture stopped) the last 128 pictures' packets are kept, so the guest can
    // ask for just the parts it lost (NACK) instead of dropping the picture and waiting for a key frame
    constexpr uint32_t kKeep = 128;
    struct Sent
    {
        uint32_t id = 0xFFFFFFFFu;
        std::vector<std::vector<uint8_t>> parts;
    };
    Sent g_sent[kKeep];
    std::mutex g_sentMutex;

    bool openEncoder()
    {
        static const char *kNames[] = {"h264_nvenc", "h264_amf", "h264_qsv", "h264_mf"};
        // (test, PS2X_NET_ENCODER=h264_amf / h264_qsv / h264_mf: only that encoder - to test the ones other PCs get)
        const char *forced = std::getenv("PS2X_NET_ENCODER");
        for (const char *name : kNames)
        {
            if (forced && *forced && std::strcmp(forced, name) != 0)
                continue;
            const AVCodec *codec = avcodec_find_encoder_by_name(name);
            if (!codec)
                continue;
            AVCodecContext *c = avcodec_alloc_context3(codec);
            c->width = kOutW;
            c->height = kOutH;
            c->time_base = AVRational{1, kFps};
            c->framerate = AVRational{kFps, 1};
            c->pix_fmt = std::strcmp(name, "h264_mf") == 0 || std::strcmp(name, "h264_qsv") == 0 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
            static const bool s_topRead = [] {
                // [online] bitrate = Mbit/s at most (default 8): the first step at or under it
                const double mbit = std::atof(ps2x::settings::get("online", "bitrate").c_str());
                if (mbit > 0.0)
                {
                    g_topStep = kStepCount - 1;
                    for (int i = 0; i < kStepCount; ++i)
                        if (kSteps[i] <= mbit * 1000.0)
                        {
                            g_topStep = i;
                            break;
                        }
                }
                g_step = std::max(g_step, g_topStep);
                return true;
            }();
            (void)s_topRead;
            const int64_t rate = static_cast<int64_t>(kSteps[g_step]) * 1000;
            c->bit_rate = rate;
            c->rc_max_rate = rate + rate / 4;
            c->rc_buffer_size = static_cast<int>(rate / 8); // small VBV (1/8 s): low delay
            c->gop_size = 120;
            c->max_b_frames = 0;
            c->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (std::strcmp(name, "h264_nvenc") == 0)
            {
                av_opt_set(c->priv_data, "preset", "p2", 0);
                av_opt_set(c->priv_data, "tune", "ull", 0);
                av_opt_set(c->priv_data, "zerolatency", "1", 0);
                av_opt_set(c->priv_data, "rc", "cbr", 0);
                av_opt_set(c->priv_data, "forced-idr", "1", 0);
            }
            else if (std::strcmp(name, "h264_amf") == 0)
            {
                av_opt_set(c->priv_data, "usage", "ultralowlatency", 0);
                av_opt_set(c->priv_data, "rc", "cbr", 0);
            }
            else if (std::strcmp(name, "h264_qsv") == 0)
            {
                av_opt_set(c->priv_data, "low_delay_brc", "1", 0);
                av_opt_set(c->priv_data, "async_depth", "1", 0);
            }
            else if (std::strcmp(name, "h264_mf") == 0)
            {
                av_opt_set(c->priv_data, "scenario", "display_remoting", 0);
                av_opt_set_int(c->priv_data, "hw_encoding", 1, 0);
            }
            if (avcodec_open2(c, codec, nullptr) == 0)
            {
                g_enc.ctx = c;
                g_enc.name = name;
                std::fprintf(stderr, "[net] video encoder: %s, %dx%d at %d fps, %.1f Mbit/s\n", name, kOutW, kOutH, kFps,
                             c->bit_rate / 1e6);
                return true;
            }
            avcodec_free_context(&c);
        }
        std::fprintf(stderr, "[net] no H.264 encoder could be opened: the guest gets no picture\n");
        return false;
    }

    void sendEncoded(const AVPacket *p)
    {
        const uint32_t id = g_enc.frameId++;
        // (2026-12-03, X9) which of the guest's pad readings this picture was made after: the guest times its own pad
        // reading to the picture's display (u32 picture id, u32 pad frame)
        {
            uint8_t echo[8];
            std::memcpy(echo, &id, 4);
            std::memcpy(echo + 4, &g_enc.encPadFrame, 4);
            ps2x::net::sendPacket(ps2x::net::kPadEcho, echo, sizeof(echo));
        }
        const size_t parts = (static_cast<size_t>(p->size) + kChunk - 1u) / kChunk;
        if (parts == 0u || parts > 0xFFFFu)
            return;
        uint8_t buffer[9 + kChunk];
        g_partsSent.fetch_add(parts);
        Sent &keep = g_sent[id % kKeep];
        std::unique_lock<std::mutex> keepLock(g_sentMutex);
        keep.id = id;
        keep.parts.assign(parts, {});
        keepLock.unlock();
        for (size_t i = 0; i < parts; ++i)
        {
            const size_t offset = i * kChunk;
            const size_t n = std::min(kChunk, static_cast<size_t>(p->size) - offset);
            const uint16_t part = static_cast<uint16_t>(i), count = static_cast<uint16_t>(parts);
            std::memcpy(buffer, &id, 4);
            std::memcpy(buffer + 4, &part, 2);
            std::memcpy(buffer + 6, &count, 2);
            buffer[8] = (p->flags & AV_PKT_FLAG_KEY) ? 1u : 0u;
            std::memcpy(buffer + 9, p->data + offset, n);
            {
                std::lock_guard<std::mutex> lock(g_sentMutex);
                if (keep.id == id)
                    keep.parts[i].assign(buffer, buffer + 9u + n);
            }
            ps2x::net::sendPacket(ps2x::net::kVideo, buffer, 9u + n);
        }
    }

    void encodeLoop()
    {
        std::vector<uint8_t> local;
        uint32_t w = 0, h = 0;
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(g_enc.mutex);
                g_enc.cv.wait(lock, [] { return g_enc.stop || g_enc.haveFrame; });
                if (g_enc.stop)
                    break;
                local.swap(g_enc.frame);
                w = g_enc.frameW;
                h = g_enc.frameH;
                g_enc.encPadFrame = g_enc.padFrame;
                g_enc.haveFrame = false;
            }
            if (g_enc.ctx && adaptBitrate())
            {
                closeEncoder(); // opened again below at the new rate
                g_enc.wantKey.store(true);
            }
            if (!g_enc.ctx && !openEncoder())
                continue;
            if (!g_enc.yuv)
            {
                g_enc.yuv = av_frame_alloc();
                g_enc.yuv->format = g_enc.ctx->pix_fmt;
                g_enc.yuv->width = kOutW;
                g_enc.yuv->height = kOutH;
                av_frame_get_buffer(g_enc.yuv, 32);
                g_enc.pkt = av_packet_alloc();
            }
            // (2026-12-02) the picture keeps the host's shape (4:3 / 16:9 / 21:9 / 32:9 / the monitor's for Auto,
            // ps2xWidescreenShape): scaled into a box of that shape in the middle of the 1280x720 frame, black bars
            // round it. It was stretched to 16:9 for every host.
            int boxW = kOutW, boxH = kOutH;
            {
                const double shape = std::clamp(ps2xWidescreenShape(), 1.0, 4.0);
                if (shape > static_cast<double>(kOutW) / kOutH + 0.01)
                    boxH = std::clamp(static_cast<int>(kOutW / shape + 0.5) & ~1, 2, kOutH);
                else if (shape < static_cast<double>(kOutW) / kOutH - 0.01)
                    boxW = std::clamp(static_cast<int>(kOutH * shape + 0.5) & ~3, 4, kOutW);
            }
            const int boxX = ((kOutW - boxW) / 2) & ~1, boxY = ((kOutH - boxH) / 2) & ~1;
            if (!g_enc.sws || g_enc.swsW != static_cast<int>(w) || g_enc.swsH != static_cast<int>(h) || g_enc.boxW != boxW ||
                g_enc.boxH != boxH)
            {
                sws_freeContext(g_enc.sws);
                g_enc.sws = sws_getContext(static_cast<int>(w), static_cast<int>(h), AV_PIX_FMT_RGBA, boxW, boxH,
                                           g_enc.ctx->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
                g_enc.swsW = static_cast<int>(w);
                g_enc.swsH = static_cast<int>(h);
                g_enc.boxW = boxW;
                g_enc.boxH = boxH;
                if (boxW != kOutW || boxH != kOutH)
                    std::fprintf(stderr, "[net] picture shape %.3f:1: %dx%d inside the 1280x720 stream\n",
                                 static_cast<double>(boxW) / boxH, boxW, boxH);
            }
            if (!g_enc.sws)
                continue;
            av_frame_make_writable(g_enc.yuv);
            const bool nv12 = g_enc.ctx->pix_fmt == AV_PIX_FMT_NV12;
            if (boxW != kOutW || boxH != kOutH)
            {
                // black bars (limited range: Y 16, chroma 128), the whole frame each time (the buffer may be new)
                for (int y = 0; y < kOutH; ++y)
                    std::memset(g_enc.yuv->data[0] + static_cast<size_t>(y) * g_enc.yuv->linesize[0], 16, kOutW);
                for (int y = 0; y < kOutH / 2; ++y)
                {
                    std::memset(g_enc.yuv->data[1] + static_cast<size_t>(y) * g_enc.yuv->linesize[1], 128, nv12 ? kOutW : kOutW / 2);
                    if (!nv12)
                        std::memset(g_enc.yuv->data[2] + static_cast<size_t>(y) * g_enc.yuv->linesize[2], 128, kOutW / 2);
                }
            }
            uint8_t *dst[4] = {
                g_enc.yuv->data[0] + static_cast<size_t>(boxY) * g_enc.yuv->linesize[0] + boxX,
                g_enc.yuv->data[1] + static_cast<size_t>(boxY / 2) * g_enc.yuv->linesize[1] + (nv12 ? boxX : boxX / 2),
                nv12 ? nullptr : g_enc.yuv->data[2] + static_cast<size_t>(boxY / 2) * g_enc.yuv->linesize[2] + boxX / 2,
                nullptr};
            const uint8_t *src[1] = {local.data()};
            const int srcStride[1] = {static_cast<int>(w) * 4};
            sws_scale(g_enc.sws, src, srcStride, 0, static_cast<int>(h), dst, g_enc.yuv->linesize);
            g_enc.yuv->pts = g_enc.pts++;
            if (g_enc.wantKey.exchange(false))
            {
                g_enc.yuv->pict_type = AV_PICTURE_TYPE_I;
                g_enc.yuv->flags |= AV_FRAME_FLAG_KEY;
            }
            else
            {
                g_enc.yuv->pict_type = AV_PICTURE_TYPE_NONE;
                g_enc.yuv->flags &= ~AV_FRAME_FLAG_KEY;
            }
            if (avcodec_send_frame(g_enc.ctx, g_enc.yuv) < 0)
                continue;
            while (avcodec_receive_packet(g_enc.ctx, g_enc.pkt) == 0)
            {
                sendEncoded(g_enc.pkt);
                av_packet_unref(g_enc.pkt);
            }
        }
    }
}

// The guest lost parts of a picture: u32 frameId, u16 count, then the part numbers. They are sent again if still kept.
void ps2xNetVideoResend(const uint8_t *body, size_t size)
{
    if (size < 6u)
        return;
    uint32_t id = 0;
    uint16_t count = 0;
    std::memcpy(&id, body, 4);
    std::memcpy(&count, body + 4, 2);
    // (the first ask for a picture counts its missing parts as lost, for the bitrate; repeats of the same ask do not)
    {
        static uint32_t s_lastId = 0xFFFFFFFFu;
        if (id != s_lastId)
        {
            s_lastId = id;
            g_partsLost.fetch_add(count);
        }
    }
    std::lock_guard<std::mutex> lock(g_sentMutex);
    const Sent &keep = g_sent[id % kKeep];
    if (keep.id != id)
        return;
    for (uint16_t i = 0; i < count && 6u + i * 2u + 2u <= size; ++i)
    {
        uint16_t part = 0;
        std::memcpy(&part, body + 6 + i * 2u, 2);
        if (part < keep.parts.size() && !keep.parts[part].empty())
            ps2x::net::sendPacket(ps2x::net::kVideo, keep.parts[part].data(), keep.parts[part].size());
    }
}

// The guest asked for a key frame (it lost part of a picture).
void ps2xNetVideoKeyFrame() { g_enc.wantKey.store(true); }

// (the encoder thread is started once, from whichever thread has the first picture: the window's or the renderer's)
static void startEncoderOnce()
{
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_enc.thread = std::thread(encodeLoop);
        std::fprintf(stderr, "[net] video stream started\n");
    });
}

// (2026-11-29) the online view (ps2_netplay_game.cpp ps2xNetOnlineView): player 2's whole picture straight from the
// renderer (gs_pcsx2.cpp, the GS thread), each time pass B (or a steady-mode player 2 frame) is drawn. The renderer's
// buffer is swapped with the encoder's (it gets the encoder's last one back to fill next time): no copy on its thread.
void ps2xNetVideoSwapPicture(std::vector<uint8_t> &picture, uint32_t width, uint32_t height, uint32_t stride)
{
    if (width < 16u || height < 16u || stride < width * 4u || picture.size() < static_cast<size_t>(stride) * height ||
        !ps2xNetHosting())
        return;
    startEncoderOnce();
    std::lock_guard<std::mutex> lock(g_enc.mutex);
    if (stride == width * 4u)
        g_enc.frame.swap(picture);
    else
    {
        g_enc.frame.resize(static_cast<size_t>(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(g_enc.frame.data() + static_cast<size_t>(y) * width * 4u, picture.data() + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(width) * 4u);
    }
    g_enc.frameW = width;
    g_enc.frameH = height;
    {
        ps2x::net::PadState pad;
        g_enc.padFrame = ps2x::net::latestPad(pad) ? pad.frame : 0u;
    }
    g_enc.haveFrame = true;
    g_enc.cv.notify_one();
}

// After each presented picture (ps2_runtime.cpp): while hosting online, the picture goes to the encoder - the whole
// picture outside the split screen (menus, cutscenes: both players see the same); while split, player 2's half, or
// nothing with the online view (player 2's own picture comes from ps2xNetVideoPicture).
void ps2xNetVideoFrame(const uint8_t *rgba, uint32_t width, uint32_t height)
{
    if (!rgba || width < 16u || height < 16u || !ps2xNetHosting())
        return;
    extern bool ps2xNetOnlineView();
    if (ps2xNetOnlineView() && ps2xSplitActive())
        return;
    startEncoderOnce();
    // player 2's part: the right half (side by side) or the bottom half (top / bottom); the whole picture when the
    // screen is not split (a joint view: both players see the same)
    uint32_t x0 = 0, y0 = 0, w = width, h = height;
    if (ps2xSplitActive())
    {
        if (ps2xSplitHorizontal())
        {
            y0 = height / 2u;
            h = height - y0;
        }
        else
        {
            x0 = width / 2u;
            w = width - x0;
        }
    }
    std::lock_guard<std::mutex> lock(g_enc.mutex);
    g_enc.frame.resize(static_cast<size_t>(w) * h * 4u);
    for (uint32_t y = 0; y < h; ++y)
        std::memcpy(g_enc.frame.data() + static_cast<size_t>(y) * w * 4u,
                    rgba + (static_cast<size_t>(y0 + y) * width + x0) * 4u, static_cast<size_t>(w) * 4u);
    g_enc.frameW = w;
    g_enc.frameH = h;
    g_enc.haveFrame = true;
    g_enc.cv.notify_one();
}
