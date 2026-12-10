// LOCAL PATCH (online co-op, 2026-11-29): the guest's viewer (online_coop_plan.md, "Guest viewer").
// No game files needed: it shows player 2's picture from the host and sends this PC's controller as player 2's pad.
//   ShinobiOnline --join "SHN1:..."   prints our code to give back to the host (also copied to the clipboard)
//   ShinobiOnline --join-dir <dir>    test: reads <dir>/host.code, writes <dir>/guest.code
#include "../lib/net/ps2_netplay.h"
#include "../lib/net/ps2_net_http.h"
#include "../lib/net/ps2_lobby_default.h"

#include "raylib.h"
#include "rlgl.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    struct Assembly
    {
        uint16_t parts = 0, have = 0;
        bool key = false;
        std::vector<std::vector<uint8_t>> chunks;
        uint64_t firstMs = 0, lastNackMs = 0;
        int nacks = 0;
    };

    std::mutex g_mutex;
    std::map<uint32_t, Assembly> g_pending;      // frames still arriving
    std::deque<std::tuple<bool, std::vector<uint8_t>, uint32_t>> g_ready; // complete frames (key, Annex-B, id), oldest first
    // (2026-12-03, X9) delay measure: when each of our pad readings was made (by its frame number), and which pad
    // reading each of the host's pictures came after (kPadEcho)
    std::atomic<uint64_t> g_padMadeAt[4096];
    std::atomic<uint64_t> g_echo[1024]; // (picture id << 32) | pad frame
    std::atomic<uint64_t> g_delaySum{0}, g_delayCount{0}, g_delayMax{0};
    uint32_t g_nextFrame = 0;
    bool g_haveNext = false, g_needKey = true;
    uint64_t g_lastKeyAsk = 0;

    uint64_t nowMs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    // sound from the host: a 1 s ring of 48 kHz stereo frames; playback starts at 60 ms buffered, skips ahead to 80 ms
    // past 250 ms (the delay must not grow), and waits for 60 ms again after running dry
    constexpr size_t kRing = 48000;
    std::mutex g_audioMutex;
    std::vector<int16_t> g_ring(kRing * 2);
    size_t g_ringRead = 0, g_buffered = 0;
    bool g_primed = false;
    uint64_t g_underruns = 0;

    void pushAudio(const int16_t *s, size_t frames)
    {
        std::lock_guard<std::mutex> lock(g_audioMutex);
        for (size_t i = 0; i < frames; ++i)
        {
            if (g_buffered == kRing) // full: the oldest goes
            {
                g_ringRead = (g_ringRead + 1) % kRing;
                --g_buffered;
            }
            const size_t w = (g_ringRead + g_buffered) % kRing;
            g_ring[w * 2] = s[i * 2];
            g_ring[w * 2 + 1] = s[i * 2 + 1];
            ++g_buffered;
        }
    }

    void audioCallback(void *buffer, unsigned int frames)
    {
        auto *out = static_cast<int16_t *>(buffer);
        std::lock_guard<std::mutex> lock(g_audioMutex);
        if (!g_primed)
        {
            if (g_buffered < 48000 * 60 / 1000)
            {
                std::memset(out, 0, static_cast<size_t>(frames) * 4u);
                return;
            }
            g_primed = true;
        }
        if (g_buffered > 48000 * 250 / 1000)
        {
            const size_t skip = g_buffered - 48000 * 80 / 1000;
            g_ringRead = (g_ringRead + skip) % kRing;
            g_buffered -= skip;
        }
        for (unsigned int i = 0; i < frames; ++i)
        {
            if (g_buffered == 0)
            {
                std::memset(out + i * 2u, 0, static_cast<size_t>(frames - i) * 4u);
                g_primed = false;
                ++g_underruns;
                return;
            }
            out[i * 2u] = g_ring[g_ringRead * 2];
            out[i * 2u + 1u] = g_ring[g_ringRead * 2 + 1];
            g_ringRead = (g_ringRead + 1) % kRing;
            --g_buffered;
        }
    }

    // (2026-12-02, test m3_aspect43: the viewer froze) requests to the host (key frame, NACK) were sent while g_mutex was
    // held; a send waits for libjuice's lock, and libjuice's thread - holding it while delivering a packet - waited for
    // g_mutex in onPacket: deadlock. Requests made under g_mutex now go into this outbox; the main loop sends them after
    // letting go of g_mutex (flushOutbox).
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> g_outbox; // under g_mutex
    // (2026-12-02, the viewer froze twice: watchdog) where the main loop and the packet callback are; logged when the
    // main loop has not come round for 3 s
    std::atomic<uint64_t> g_mainTick{0};
    std::atomic<int> g_mainStep{0}, g_recvStep{0};

    // (2026-12-02) the network work runs on its own thread (netLoop, ~120 Hz): the pad the main loop read last, the
    // picture time-outs / NACKs, the outbox - so a stalled window (a driver holding a swap, a covered or minimised window)
    // never stops the connection or player 2's input
    std::mutex g_padMutex;
    ps2x::net::PadState g_latestPad;
    bool g_havePadToSend = false;
    std::atomic<bool> g_netStop{false};
    void deliverLocked(); // (below)
    void flushOutbox();
    void netLoop()
    {
        while (!g_netStop.load())
        {
            ps2x::net::PadState pad;
            bool have = false;
            {
                std::lock_guard<std::mutex> lock(g_padMutex);
                pad = g_latestPad;
                have = g_havePadToSend;
            }
            if (have)
                ps2x::net::sendPad(pad); // (sent again even if the window stalls: the host keeps hearing from us)
            {
                static uint64_t s_lastBeat = 0;
                static uint32_t s_loops = 0;
                ++s_loops;
                if (nowMs() - s_lastBeat >= 5000u)
                {
                    s_lastBeat = nowMs();
                    std::fprintf(stderr, "[guest] net thread: %u loops in the last 5 s, state %s, pad %s\n", s_loops,
                                 ps2x::net::stateName(ps2x::net::state()), have ? "yes" : "no");
                    s_loops = 0;
                }
            }
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                deliverLocked(); // time-outs and NACKs even when nothing arrives
            }
            flushOutbox();
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }
    void queueSend(uint8_t type, const void *data, size_t size)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        g_outbox.emplace_back(type, std::vector<uint8_t>(p, p + size));
    }
    void flushOutbox() // NOT with g_mutex held
    {
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> out;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            out.swap(g_outbox);
        }
        for (auto &[type, bytes] : out)
            ps2x::net::sendPacket(type, bytes.data(), bytes.size());
    }

    void askKey() // (with g_mutex held)
    {
        const uint64_t now = nowMs();
        if (now - g_lastKeyAsk < 250u)
            return;
        g_lastKeyAsk = now;
        const uint32_t frame = g_nextFrame;
        queueSend(ps2x::net::kAck, &frame, sizeof(frame));
    }

    // (2026-11-29, 2% loss test: the picture stopped) a picture with a gap is not dropped at once: the missing parts
    // are asked for again (NACK, every 30 ms, 4 times), and only a picture still incomplete after 150 ms is given up
    // (then a key frame is asked for). Pictures go to the decoder in order. Called with g_mutex held.
    void deliverLocked()
    {
        const uint64_t now = nowMs();
        while (!g_pending.empty())
        {
            auto it = g_pending.begin();
            Assembly &first = it->second;
            const bool complete = first.parts != 0u && first.have == first.parts;
            if (!complete)
            {
                const bool newerSeen = std::next(it) != g_pending.end();
                if (now - first.firstMs > 150u)
                {
                    g_pending.erase(it); // lost for good: wait for a key frame
                    g_needKey = true;
                    askKey();
                    continue;
                }
                // a gap is known once a later packet (of this picture or a later one) arrived: ask for what is missing
                if ((newerSeen || first.have > 0u) && first.nacks < 4 && now - first.lastNackMs >= 30u &&
                    now - first.firstMs >= 5u)
                {
                    uint8_t nack[6 + 2 * 256];
                    uint16_t count = 0;
                    for (uint16_t part = 0; part < first.parts && count < 256u; ++part)
                        if (first.chunks[part].empty())
                        {
                            std::memcpy(nack + 6 + count * 2u, &part, 2);
                            ++count;
                        }
                    const uint32_t id = it->first;
                    std::memcpy(nack, &id, 4);
                    std::memcpy(nack + 4, &count, 2);
                    if (count)
                        queueSend(ps2x::net::kNack, nack, 6u + count * 2u);
                    first.lastNackMs = now;
                    ++first.nacks;
                }
                break;
            }
            if (g_needKey && !first.key)
            {
                g_pending.erase(it);
                askKey();
                continue;
            }
            std::vector<uint8_t> bytes;
            for (auto &c : first.chunks)
                bytes.insert(bytes.end(), c.begin(), c.end());
            g_ready.emplace_back(first.key, std::move(bytes), it->first);
            if (g_ready.size() > 4u)
                g_ready.pop_front();
            g_needKey = false;
            g_nextFrame = it->first + 1u;
            g_haveNext = true;
            g_pending.erase(it);
        }
    }

    // (2026-11-29) Opus sound from the host: decoded to 16-bit stereo here, then the same timeline / gap filling as raw PCM
    AVCodecContext *g_opusDec = nullptr;
    AVPacket *g_opusPkt = nullptr;
    AVFrame *g_opusOut = nullptr;
    std::vector<int16_t> g_opusPcm;
    bool decodeOpus(const uint8_t *data, size_t size)
    {
        if (!g_opusDec)
        {
            const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
            if (!codec)
                return false;
            g_opusDec = avcodec_alloc_context3(codec);
            g_opusDec->sample_rate = 48000;
            av_channel_layout_default(&g_opusDec->ch_layout, 2);
            if (avcodec_open2(g_opusDec, codec, nullptr) < 0)
            {
                avcodec_free_context(&g_opusDec);
                return false;
            }
            g_opusPkt = av_packet_alloc();
            g_opusOut = av_frame_alloc();
        }
        g_opusPkt->data = const_cast<uint8_t *>(data);
        g_opusPkt->size = static_cast<int>(size);
        g_opusPcm.clear();
        if (avcodec_send_packet(g_opusDec, g_opusPkt) < 0)
            return false;
        while (avcodec_receive_frame(g_opusDec, g_opusOut) == 0)
        {
            const int n = g_opusOut->nb_samples;
            const int ch = g_opusOut->ch_layout.nb_channels;
            const bool planar = g_opusOut->format == AV_SAMPLE_FMT_FLTP;
            for (int i = 0; i < n; ++i)
                for (int c = 0; c < 2; ++c)
                {
                    const int sc = ch > 1 ? c : 0;
                    float v = 0.0f;
                    if (g_opusOut->format == AV_SAMPLE_FMT_FLTP || g_opusOut->format == AV_SAMPLE_FMT_FLT)
                        v = planar ? reinterpret_cast<const float *>(g_opusOut->data[sc])[i]
                                   : reinterpret_cast<const float *>(g_opusOut->data[0])[i * ch + sc];
                    else if (g_opusOut->format == AV_SAMPLE_FMT_S16)
                        v = reinterpret_cast<const int16_t *>(g_opusOut->data[0])[i * ch + sc] / 32768.0f;
                    v = std::clamp(v, -1.0f, 1.0f);
                    g_opusPcm.push_back(static_cast<int16_t>(v * 32767.0f));
                }
        }
        return true;
    }

    // (2026-12-02) the host's status (kStatus): host menu open (game paused), who is down and the seconds left, the
    // newest message (shown for 4 s when its number changes)
    std::mutex g_statusMutex;
    struct HostStatus
    {
        bool paused = false;
        int downWho = 0, downLeft = 0;
        int messageId = -1;
        std::string message;
        uint64_t messageAt = 0;
        uint64_t at = 0; // when it came (old = ignore)
    } g_status;

    void onPacket(uint8_t type, const uint8_t *data, size_t size)
    {
        if (type == ps2x::net::kPadEcho && size >= 8u)
        {
            uint32_t id = 0, padFrame = 0;
            std::memcpy(&id, data, 4);
            std::memcpy(&padFrame, data + 4, 4);
            g_echo[id % 1024u].store((static_cast<uint64_t>(id) << 32) | padFrame, std::memory_order_relaxed);
            return;
        }
        if (type == ps2x::net::kStatus && size >= 5u && size >= 5u + data[4])
        {
            std::lock_guard<std::mutex> lock(g_statusMutex);
            {
                static int s_lastLog = -1;
                const int key = (data[0] & 1) | (data[1] << 1) | (data[2] << 4) | (data[3] << 12);
                if (key != s_lastLog)
                {
                    s_lastLog = key;
                    std::fprintf(stderr, "[guest] host status: paused %d, down %d (%d s left), message %d '%.*s'\n", data[0] & 1,
                                 data[1], data[2], data[3], static_cast<int>(data[4]), reinterpret_cast<const char *>(data + 5));
                }
            }
            g_status.paused = (data[0] & 1u) != 0u;
            g_status.downWho = data[1];
            g_status.downLeft = data[2];
            if (g_status.messageId >= 0 && g_status.messageId != data[3] && data[4])
            {
                g_status.message.assign(reinterpret_cast<const char *>(data + 5), data[4]);
                g_status.messageAt = nowMs();
            }
            g_status.messageId = data[3]; // (the first status only learns the number: an old message is not shown)
            g_status.at = nowMs();
            return;
        }
        if (type == ps2x::net::kAudioOpus && size > 4u)
        {
            // the host sends each packet twice: a copy (or a late packet) is dropped before the decoder, whose state must
            // only see each packet once and in order
            {
                static uint32_t s_lastIndex = 0;
                static bool s_haveIndex = false;
                uint32_t index = 0;
                std::memcpy(&index, data, 4);
                // (2026-12-03, host restarted with Ctrl+R: the sound stopped) far back (over 2 s) = the host's new session
                // counting from 0 again: a new stream, not an old packet
                const int32_t back = static_cast<int32_t>(index - s_lastIndex);
                if (s_haveIndex && back <= 0 && back > -96000)
                    return;
                s_lastIndex = index;
                s_haveIndex = true;
            }
            // decoded, then handed on as if it were a raw PCM packet (index + samples)
            if (!decodeOpus(data + 4, size - 4u) || g_opusPcm.empty())
                return;
            std::vector<uint8_t> raw(4u + g_opusPcm.size() * 2u);
            std::memcpy(raw.data(), data, 4);
            std::memcpy(raw.data() + 4, g_opusPcm.data(), g_opusPcm.size() * 2u);
            onPacket(ps2x::net::kAudio, raw.data(), raw.size());
            return;
        }
        if (type == ps2x::net::kAudio && size >= 4u + 4u)
        {
            // (2026-11-29, 2% loss: the buffer drained, an underrun every ~3 s) a lost packet leaves a gap in the
            // host's sample count: up to 4 packets of it are filled with the last samples fading out, so the timeline
            // (and the buffered delay) stays put; a packet from the past (reordered) is dropped
            static uint32_t s_expect = 0;
            static bool s_have = false;
            static int16_t s_last[2] = {0, 0};
            uint32_t index = 0;
            std::memcpy(&index, data, 4);
            const size_t frames = (size - 4u) / 4u;
            int32_t gap = s_have ? static_cast<int32_t>(index - s_expect) : 0;
            if (gap < -96000)
                gap = 0; // (a new session from the host: its count started again - see the Opus check above)
            if (gap < 0)
                return;
            if (gap > 0 && gap <= 240 * 8) // (up to 40 ms: two lost 20 ms Opus packets)
            {
                std::vector<int16_t> fill(static_cast<size_t>(gap) * 2u);
                for (int32_t i = 0; i < gap; ++i)
                {
                    const float k = 1.0f - static_cast<float>(i) / static_cast<float>(gap);
                    fill[i * 2u] = static_cast<int16_t>(s_last[0] * k);
                    fill[i * 2u + 1u] = static_cast<int16_t>(s_last[1] * k);
                }
                pushAudio(fill.data(), static_cast<size_t>(gap));
            }
            const int16_t *pcm = reinterpret_cast<const int16_t *>(data + 4);
            pushAudio(pcm, frames);
            // test: PS2X_GUEST_WAV=<file> appends the received sound as raw 48 kHz stereo s16 (compare with the host's
            // PS2X_AUDIO_DUMP)
            static FILE *s_wav = []() -> FILE * { const char *p = std::getenv("PS2X_GUEST_WAV"); return p ? std::fopen(p, "wb") : nullptr; }();
            if (s_wav)
                std::fwrite(pcm, 4u, frames, s_wav);
            if (frames)
            {
                s_last[0] = pcm[(frames - 1u) * 2u];
                s_last[1] = pcm[(frames - 1u) * 2u + 1u];
            }
            s_expect = index + static_cast<uint32_t>(frames);
            s_have = true;
            return;
        }
        if (type != ps2x::net::kVideo || size < 9u)
            return;
        uint32_t id = 0;
        uint16_t part = 0, parts = 0;
        std::memcpy(&id, data, 4);
        std::memcpy(&part, data + 4, 2);
        std::memcpy(&parts, data + 6, 2);
        if (parts == 0u || part >= parts)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_haveNext && static_cast<int32_t>(id - g_nextFrame) < 0)
            return; // late: already given up on
        Assembly &a = g_pending[id];
        if (a.parts == 0u)
        {
            a.parts = parts;
            a.chunks.resize(parts);
        }
        a.key = a.key || data[8] != 0u;
        if (part < a.chunks.size() && a.chunks[part].empty())
        {
            a.chunks[part].assign(data + 9, data + size);
            ++a.have;
        }
        if (a.firstMs == 0u)
            a.firstMs = nowMs();
        deliverLocked();
    }

    std::string readFile(const std::string &path)
    {
        std::ifstream f(path, std::ios::binary);
        std::stringstream s;
        s << f.rdbuf();
        return s.str();
    }

    ps2x::net::PadState readPad()
    {
        ps2x::net::PadState pad;
        static uint32_t s_frame = 0;
        pad.frame = ++s_frame; // (newest wins on the host: the counter must move)
        g_padMadeAt[pad.frame % 4096u].store(nowMs(), std::memory_order_relaxed); // (X9 delay measure)
        auto axis = [](float v) { return static_cast<uint8_t>(std::clamp(128.0f + v * 127.0f, 0.0f, 255.0f)); };
        uint16_t b = 0;
        const int g = 0;
        if (IsGamepadAvailable(g))
        {
            static const std::pair<int, uint16_t> map[] = {
                {GAMEPAD_BUTTON_MIDDLE_LEFT, 0x0001}, {GAMEPAD_BUTTON_LEFT_THUMB, 0x0002}, {GAMEPAD_BUTTON_RIGHT_THUMB, 0x0004},
                {GAMEPAD_BUTTON_MIDDLE_RIGHT, 0x0008}, {GAMEPAD_BUTTON_LEFT_FACE_UP, 0x0010}, {GAMEPAD_BUTTON_LEFT_FACE_RIGHT, 0x0020},
                {GAMEPAD_BUTTON_LEFT_FACE_DOWN, 0x0040}, {GAMEPAD_BUTTON_LEFT_FACE_LEFT, 0x0080}, {GAMEPAD_BUTTON_LEFT_TRIGGER_2, 0x0100},
                {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, 0x0200}, {GAMEPAD_BUTTON_LEFT_TRIGGER_1, 0x0400}, {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, 0x0800},
                {GAMEPAD_BUTTON_RIGHT_FACE_UP, 0x1000}, {GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, 0x2000}, {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, 0x4000},
                {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, 0x8000}};
            for (const auto &[button, bit] : map)
                if (IsGamepadButtonDown(g, button))
                    b |= bit;
            pad.lx = axis(GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_X));
            pad.ly = axis(GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_Y));
            pad.rx = axis(GetGamepadAxisMovement(g, GAMEPAD_AXIS_RIGHT_X));
            pad.ry = axis(GetGamepadAxisMovement(g, GAMEPAD_AXIS_RIGHT_Y));
        }
        // keyboard too (same keys as player 1's default layout)
        static const std::pair<int, uint16_t> keys[] = {
            {KEY_TAB, 0x0001}, {KEY_ENTER, 0x0008}, {KEY_UP, 0x0010}, {KEY_RIGHT, 0x0020}, {KEY_DOWN, 0x0040}, {KEY_LEFT, 0x0080},
            {KEY_LEFT_SHIFT, 0x0100}, {KEY_RIGHT_SHIFT, 0x0200}, {KEY_F, 0x0400}, {KEY_R, 0x0800}, {KEY_Q, 0x1000},
            {KEY_C, 0x2000}, {KEY_SPACE, 0x4000}, {KEY_Z, 0x8000}};
        for (const auto &[key, bit] : keys)
            if (IsKeyDown(key))
                b |= bit;
        if (IsKeyDown(KEY_W)) pad.ly = 0;
        if (IsKeyDown(KEY_S)) pad.ly = 255;
        if (IsKeyDown(KEY_A)) pad.lx = 0;
        if (IsKeyDown(KEY_D)) pad.lx = 255;
        pad.buttons = b;
        // pressure bytes in the pad report's order: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
        static const uint16_t pressureBits[12] = {0x0020, 0x0080, 0x0010, 0x0040, 0x1000, 0x2000,
                                                  0x4000, 0x8000, 0x0400, 0x0800, 0x0100, 0x0200};
        for (int i = 0; i < 12; ++i)
            pad.pressure[i] = (b & pressureBits[i]) ? 0xFF : 0x00;
        return pad;
    }
}

int main(int argc, char **argv)
{
    // the lobby (tools/online/worker); set once it is deployed, or pass --lobby <url>
    std::string lobby = "";
    std::string hostCode, dir, room, myName = "Player 2";
    int lobbyStatus = -1; // (the room lookup's HTTP status, 0 = the lobby did not answer)
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--name") == 0) // (the host sees "<name> joined")
        {
            myName = argv[i + 1];
            if (myName.size() > 24u)
            {
                size_t cut = 24u; // (not inside a UTF-8 character: back off continuation bytes 10xxxxxx)
                while (cut > 0u && (static_cast<unsigned char>(myName[cut]) & 0xC0u) == 0x80u)
                    --cut;
                myName.resize(cut);
            }
        }
        else if (std::strcmp(argv[i], "--join") == 0)
            hostCode = argv[i + 1];
        else if (std::strcmp(argv[i], "--join-dir") == 0)
            dir = argv[i + 1];
        else if (std::strcmp(argv[i], "--room") == 0)
            room = argv[i + 1];
        else if (std::strcmp(argv[i], "--lobby") == 0)
            lobby = argv[i + 1];
    }
    if (!dir.empty())
        for (int i = 0; i < 3000 && hostCode.empty(); ++i) // (up to 5 minutes: the host may still be starting)
        {
            hostCode = readFile(dir + "/host.code");
            if (hostCode.empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    if (lobby.empty() && argc > 0) // no --lobby: lobby.txt next to the program (one line, the Worker's address)
    {
        std::string exe = argv[0];
        const size_t slash = exe.find_last_of("\\/");
        lobby = readFile((slash == std::string::npos ? std::string() : exe.substr(0, slash + 1)) + "lobby.txt");
        while (!lobby.empty() && std::isspace(static_cast<unsigned char>(lobby.back())))
            lobby.pop_back();
        while (!lobby.empty() && std::isspace(static_cast<unsigned char>(lobby.front())))
            lobby.erase(lobby.begin());
    }
    if (lobby.empty())
        lobby = PS2X_DEFAULT_LOBBY;
    if (!lobby.empty() && lobby.back() == '/')
        lobby.pop_back();
    if (hostCode.empty() && !room.empty() && lobby.empty())
        std::fprintf(stderr, "[guest] no lobby address: put it in lobby.txt next to ShinobiOnline.exe or pass --lobby <url>\n");
    if (hostCode.empty() && !room.empty() && !lobby.empty())
    {
        for (char &c : room)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        const ps2x::net::HttpResult r = ps2x::net::httpRequest("GET", lobby + "/room/" + room);
        hostCode = ps2x::net::jsonField(r.body, "host");
        lobbyStatus = r.status;
        if (hostCode.empty())
            std::fprintf(stderr, "[guest] room %s: %s\n", room.c_str(), r.status ? r.body.c_str() : r.error.c_str());
    }
    // (2026-11-29) relay credentials from the lobby (GET /turn), for routers that block a direct connection
    std::string turnHost, turnUser, turnPass;
    unsigned short turnPort = 0;
    if (!hostCode.empty() && !lobby.empty() && ps2x::net::lobbyTurn(lobby, turnHost, turnPort, turnUser, turnPass))
        std::fprintf(stderr, "[guest] relay ready (%s:%u)\n", turnHost.c_str(), turnPort);
    std::string startError;
    if (hostCode.empty())
    {
        std::fprintf(stderr, "usage: ShinobiOnline --room <ROOM> [--lobby <url>] | --join <host code> | --join-dir <dir>\n");
        if (room.empty())
            startError = "Nothing to join: start it with a room code (join.bat) or the host's code.";
        else if (lobby.empty())
            startError = "No lobby address: put it in lobby.txt next to ShinobiOnline.exe.";
        else if (lobbyStatus == 0)
            startError = "The lobby could not be reached. Check your internet connection and try again.";
        else
            startError = "Room " + room + " was not found (it may have expired). Ask the host for a new code.";
    }

    SetTraceLogLevel(LOG_WARNING);
    // (2026-12-02, test m3_aspect43*: the viewer froze in EndDrawing while its window was covered - the driver held the
    // vsync'd swap - and with it the pad / keep-alive sends, so the host dropped player 2) no vsync: the frame limiter
    // (SetTargetFPS) paces the loop, and a minimised window is not drawn at all
    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(1280, 720, room.empty() ? "Shinobi Online (player 2)" : ("Shinobi Online (player 2) - room " + room).c_str());
    SetExitKey(KEY_NULL); // (Escape is a game key for some; the window's close button quits)
    SetTargetFPS(120);
    if (!startError.empty())
    {
        // no console when started from the launcher: say it in the window
        while (!WindowShouldClose())
        {
            BeginDrawing();
            ClearBackground(BLACK);
            DrawText(startError.c_str(), 40, GetScreenHeight() / 2 - 20, 24, RAYWHITE);
            DrawText("Close this window to quit.", 40, GetScreenHeight() / 2 + 20, 20, GRAY);
            EndDrawing();
        }
        CloseWindow();
        return 2;
    }
    InitAudioDevice();
    AudioStream sound = LoadAudioStream(48000, 16, 2);
    SetAudioStreamCallback(sound, audioCallback);
    int volume = 100; // (2026-12-02: - / + and M in the window)
    bool muted = false;
    if (const char *v = std::getenv("PS2X_GUEST_VOLUME")) // (0-100; tests run muted)
        volume = std::clamp(std::atoi(v), 0, 100);
    SetAudioStreamVolume(sound, static_cast<float>(volume) / 100.0f);
    PlayAudioStream(sound);

    ps2x::net::Config config;
    config.name = myName;
    if (!turnHost.empty())
    {
        config.turnHost = turnHost;
        config.turnPort = turnPort;
        config.turnUser = turnUser;
        config.turnPass = turnPass;
    }
    {
        extern void guestStackInit();
        guestStackInit(); // (the watchdog's stack dump of this thread)
    }
    ps2x::net::setPacketHandler([](uint8_t type, const uint8_t *data, size_t size) {
        g_recvStep.store(100 + type); // (watchdog: in the handler for this packet type)
        onPacket(type, data, size);
        g_recvStep.store(0);
    });
    std::thread([]() {
        bool told = false;
        while (true)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const uint64_t tick = g_mainTick.load();
            if (tick && nowMs() - tick > 3000u)
            {
                if (!told)
                {
                    std::fprintf(stderr, "[guest] WATCHDOG: main loop stuck at step %d for %llu ms; packet handler at %d\n",
                                 g_mainStep.load(), static_cast<unsigned long long>(nowMs() - tick), g_recvStep.load());
                    extern void guestStackDump();
                    guestStackDump();
                }
                told = true;
            }
            else
                told = false;
        }
    }).detach();
    if (!ps2x::net::startGuest(config, hostCode))
        std::fprintf(stderr, "[guest] the host's code could not be used\n");
    bool codeShown = false;
    std::thread netThread(netLoop); // (the pad, time-outs, NACKs: independent of the window)

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    dec->thread_count = 1; // frame threading adds a frame of delay
    avcodec_open2(dec, codec, nullptr);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    SwsContext *sws = nullptr;
    std::vector<uint8_t> rgba;
    Texture2D tex{};
    int texW = 0, texH = 0;
    uint32_t shown = 0, shownLastSecond = 0;
    uint64_t secondStart = nowMs();
    float fps = 0.0f;

    // (2026-11-29) joined through a room: when the session ends (the host's game was cut off or player 2's connection
    // dropped) the host opens the same room again with a new code; the room is checked every 2 s (on its own thread,
    // the lobby may be slow) and a new code is joined by itself.
    std::mutex rejoinMutex;
    std::string rejoinCode;
    std::atomic<bool> rejoinBusy{false};
    uint64_t lastRejoinAsk = 0;
    int rejoins = 0;

    while (!WindowShouldClose())
    {
        const ps2x::net::State sessionState = ps2x::net::state();
        if (!room.empty() && !lobby.empty() &&
            (sessionState == ps2x::net::State::Closed || sessionState == ps2x::net::State::Failed))
        {
            std::string fresh;
            {
                std::lock_guard<std::mutex> lock(rejoinMutex);
                fresh.swap(rejoinCode);
            }
            if (!fresh.empty() && fresh != hostCode)
            {
                std::fprintf(stderr, "[guest] the host opened room %s again: joining\n", room.c_str());
                ps2x::net::stop();
                hostCode = fresh;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_pending.clear();
                    g_ready.clear();
                    g_haveNext = false;
                    g_needKey = true;
                }
                if (!ps2x::net::startGuest(config, hostCode))
                    std::fprintf(stderr, "[guest] the host's new code could not be used\n");
                codeShown = false;
                ++rejoins;
            }
            else if (!rejoinBusy.load() && nowMs() - lastRejoinAsk >= 2000u)
            {
                lastRejoinAsk = nowMs();
                rejoinBusy.store(true);
                std::thread([&rejoinMutex, &rejoinCode, &rejoinBusy, lobby, room]() {
                    const ps2x::net::HttpResult r = ps2x::net::httpRequest("GET", lobby + "/room/" + room, {}, 5000);
                    const std::string code = ps2x::net::jsonField(r.body, "host");
                    {
                        std::lock_guard<std::mutex> lock(rejoinMutex);
                        rejoinCode = code;
                    }
                    rejoinBusy.store(false);
                }).detach();
            }
        }
        if (!codeShown)
        {
            const std::string code = ps2x::net::localCode();
            if (!code.empty())
            {
                codeShown = true;
                if (!dir.empty())
                    std::ofstream(dir + "/guest.code", std::ios::binary) << code;
                if (!room.empty() && !lobby.empty())
                {
                    std::thread([lobby, room, code]() {
                        const ps2x::net::HttpResult r = ps2x::net::httpRequest("PUT", lobby + "/room/" + room + "/guest", code);
                        std::fprintf(stderr, "[guest] answer sent to room %s (%d)\n", room.c_str(), r.status);
                    }).detach();
                }
                else
                {
                    SetClipboardText(code.c_str());
                    std::fprintf(stderr, "[guest] our code (also on the clipboard) - give it to the host:\n%s\n", code.c_str());
                }
            }
        }
        g_mainTick.store(nowMs());
        g_mainStep.store(1);
        {
            // the pad is read here (window input); the network thread sends it
            const ps2x::net::PadState pad = readPad();
            std::lock_guard<std::mutex> lock(g_padMutex);
            g_latestPad = pad;
            g_havePadToSend = true;
        }
        g_mainStep.store(4);

        std::deque<std::tuple<bool, std::vector<uint8_t>, uint32_t>> frames;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            frames.swap(g_ready);
        }
        g_mainStep.store(5);
        for (auto &[key, bytes, pictureId] : frames)
        {
            // (X9) this picture came after our pad reading N (kPadEcho): pad reading -> shown here (+ the next present)
            {
                const uint64_t echo = g_echo[pictureId % 1024u].load(std::memory_order_relaxed);
                if (echo && static_cast<uint32_t>(echo >> 32) == pictureId)
                {
                    const uint32_t padFrame = static_cast<uint32_t>(echo);
                    const uint64_t made = g_padMadeAt[padFrame % 4096u].load(std::memory_order_relaxed);
                    const uint64_t now = nowMs();
                    if (made && now >= made && now - made < 2000u)
                    {
                        g_delaySum.fetch_add(now - made);
                        g_delayCount.fetch_add(1);
                        uint64_t prev = g_delayMax.load();
                        while (now - made > prev && !g_delayMax.compare_exchange_weak(prev, now - made))
                        {
                        }
                    }
                }
            }
            pkt->data = bytes.data();
            pkt->size = static_cast<int>(bytes.size());
            if (avcodec_send_packet(dec, pkt) < 0)
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_needKey = true;
                askKey();
                continue;
            }
            while (avcodec_receive_frame(dec, frame) == 0)
            {
                if (!sws || frame->width != texW || frame->height != texH)
                {
                    sws_freeContext(sws);
                    sws = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                         frame->width, frame->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (tex.id)
                        UnloadTexture(tex);
                    Image blank = GenImageColor(frame->width, frame->height, BLACK);
                    tex = LoadTextureFromImage(blank);
                    UnloadImage(blank);
                    texW = frame->width;
                    texH = frame->height;
                    rgba.resize(static_cast<size_t>(texW) * texH * 4u);
                }
                uint8_t *dst[1] = {rgba.data()};
                const int dstStride[1] = {texW * 4};
                sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, dstStride);
                UpdateTexture(tex, rgba.data());
                ++shown;
                // test: PS2X_GUEST_DUMP=<dir> saves a decoded picture every 10 seconds
                static const char *s_dump = std::getenv("PS2X_GUEST_DUMP");
                static uint64_t s_lastDump = 0;
                if (s_dump && nowMs() - s_lastDump > 10000u)
                {
                    s_lastDump = nowMs();
                    Image img{rgba.data(), texW, texH, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                    ExportImage(img, TextFormat("%s/guest_%u.png", s_dump, shown));
                }
            }
        }
        g_mainStep.store(6);
        const uint64_t now = nowMs();
        if (now - secondStart >= 1000u)
        {
            fps = static_cast<float>(shown - shownLastSecond) * 1000.0f / static_cast<float>(now - secondStart);
            static uint32_t s_logTick = 0;
            if ((++s_logTick % 5u) == 0u)
            {
                g_mainStep.store(59);
                const ps2x::net::Stats st = ps2x::net::stats();
                size_t buffered = 0;
                uint64_t underruns = 0;
                {
                    g_mainStep.store(60);
                    std::lock_guard<std::mutex> lock(g_audioMutex);
                    buffered = g_buffered;
                    underruns = g_underruns;
                }
                std::fprintf(stderr, "[guest] %s, %.0f fps shown (%u pictures so far), round trip %.1f ms, in %llu packets (%.1f MB), sound %zu ms buffered, %llu underruns\n",
                             ps2x::net::stateName(ps2x::net::state()), fps, shown, st.rttMs,
                             static_cast<unsigned long long>(st.packetsIn), st.bytesIn / 1048576.0, buffered * 1000 / 48000,
                             static_cast<unsigned long long>(underruns));
                const uint64_t n = g_delayCount.exchange(0);
                const uint64_t sum = g_delaySum.exchange(0), mx = g_delayMax.exchange(0);
                if (n)
                    std::fprintf(stderr, "[guest] delay: pad reading -> picture decoded %.1f ms average, %llu ms worst (%llu pictures)\n",
                                 static_cast<double>(sum) / n, static_cast<unsigned long long>(mx), static_cast<unsigned long long>(n));
            }
            shownLastSecond = shown;
            secondStart = now;
        }

        g_mainStep.store(61);
        if (IsWindowMinimized())
        {
            // not drawn: input and the network keep going (the loop must come round)
            PollInputEvents();
            WaitTime(1.0 / 120.0);
            continue;
        }
        BeginDrawing();
        ClearBackground(BLACK);
        if (tex.id)
        {
            // 16:9, as large as the window allows
            const float sw = static_cast<float>(GetScreenWidth()), sh = static_cast<float>(GetScreenHeight());
            float w = sw, h = sw * 9.0f / 16.0f;
            if (h > sh)
            {
                h = sh;
                w = sh * 16.0f / 9.0f;
            }
            DrawTexturePro(tex, Rectangle{0, 0, static_cast<float>(texW), static_cast<float>(texH)},
                           Rectangle{(sw - w) * 0.5f, (sh - h) * 0.5f, w, h}, Vector2{0, 0}, 0.0f, WHITE);
        }
        // F11 / Alt+Enter: full screen (borderless); F1: the connection numbers
        // the title says whose game this is, once the host's HELLO (its name) is in
        {
            g_mainStep.store(62);
            static std::string s_titleHost;
            const std::string host = ps2x::net::peerName();
            if (!host.empty() && host != s_titleHost)
            {
                s_titleHost = host;
                g_mainStep.store(63);
                SetWindowTitle(("Shinobi Online - player 2 in " + host + "'s game" + (room.empty() ? std::string() : " (room " + room + ")")).c_str());
            }
        }
        static bool s_showStats = false;
        if (IsKeyPressed(KEY_F11) || (IsKeyPressed(KEY_ENTER) && (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT))))
        {
            ToggleBorderlessWindowed();
            if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
                HideCursor();
            else
                ShowCursor();
        }
        if (IsKeyPressed(KEY_F1))
            s_showStats = !s_showStats;
        // (2026-12-02) player 2's own keys: H the list, M mute, - / + volume, Esc twice to leave (one press only asks)
        static bool s_showKeys = false;
        static double s_leaveAskedAt = -10.0;
        static std::string s_note;
        static double s_noteAt = -10.0;
        if (IsKeyPressed(KEY_H))
            s_showKeys = !s_showKeys;
        const bool volDown = IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT);
        const bool volUp = IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD);
        if (IsKeyPressed(KEY_M) || volDown || volUp)
        {
            if (IsKeyPressed(KEY_M))
                muted = !muted;
            else
            {
                muted = false;
                volume = std::clamp(volume + (volUp ? 10 : -10), 0, 100);
            }
            SetAudioStreamVolume(sound, muted ? 0.0f : static_cast<float>(volume) / 100.0f);
            s_note = muted ? "Sound off (M)" : TextFormat("Volume %d%%", volume);
            s_noteAt = GetTime();
        }
        if (IsKeyPressed(KEY_ESCAPE))
        {
            if (GetTime() - s_leaveAskedAt < 3.0)
                break;
            s_leaveAskedAt = GetTime();
            s_note = "Press Esc again to leave the game";
            s_noteAt = GetTime();
        }
        g_mainStep.store(64);
        const ps2x::net::Stats st = ps2x::net::stats();
        const ps2x::net::State state = ps2x::net::state();
        if (s_showStats)
            DrawText(TextFormat("%s  %s  %.0f ms  %.0f fps", ps2x::net::stateName(state), st.path.c_str(), st.rttMs, fps),
                     10, 10, 20, GREEN);
        const char *message = nullptr;
        const bool viaRoom = !room.empty() && !lobby.empty();
        static std::string s_why; // (another version etc.: ps2x::net::lastError, kept once seen)
        if (state == ps2x::net::State::Failed && s_why.empty())
            s_why = ps2x::net::lastError();
        if (!s_why.empty() && state != ps2x::net::State::Connected)
            message = s_why.c_str();
        else if ((state == ps2x::net::State::Closed || state == ps2x::net::State::Failed) && viaRoom)
            message = state == ps2x::net::State::Closed ? "The host's session ended - waiting for the room to open again..."
                                                        : "Connection lost - waiting for the host to open the room again...";
        else if (state == ps2x::net::State::Closed)
            message = "The host ended the session. Close this window to quit.";
        else if (state == ps2x::net::State::Failed)
            message = "Could not connect to the host (or the connection was lost). Close this window and try again.";
        else if (!tex.id)
            message = state == ps2x::net::State::Connected ? "Connected - waiting for the picture..."
                      : (!room.empty() && !lobby.empty()) ? "Connecting to the host..."
                                                          : "Your code is on the clipboard: send it to the host.";
        // the host's status: paused (F1 menu), who is down, the host's newest message
        HostStatus hs;
        {
            std::lock_guard<std::mutex> lock(g_statusMutex);
            hs = g_status;
        }
        const bool fresh = state == ps2x::net::State::Connected && hs.at && nowMs() - hs.at < 3000u;
        const int sw = GetScreenWidth(), sh = GetScreenHeight();
        auto banner = [&](const char *text, int y, int size, Color colour) {
            const int w = MeasureText(text, size);
            DrawRectangle((sw - w) / 2 - 18, y - 10, w + 36, size + 20, Fade(BLACK, 0.75f));
            DrawText(text, (sw - w) / 2, y, size, colour);
        };
        if (fresh && hs.paused && !message)
            banner(TextFormat("PAUSED - %s has the menu open", ps2x::net::peerName().empty() ? "the host" : ps2x::net::peerName().c_str()),
                   sh / 2 - 20, 30, RAYWHITE);
        if (fresh && hs.downWho && !message)
            banner(hs.downWho == 2 ? TextFormat("You are down - back in %d s, beside player 1", hs.downLeft)
                                   : TextFormat("Player 1 is down - back in %d s. Stay alive!", hs.downLeft),
                   sh / 4, 26, hs.downWho == 2 ? Color{255, 120, 120, 255} : ORANGE);
        if (!hs.message.empty() && nowMs() - hs.messageAt < 4000u && !message)
            banner(hs.message.c_str(), 24, 22, RAYWHITE);
        if (!s_note.empty() && GetTime() - s_noteAt < 2.5)
            banner(s_note.c_str(), sh - 110, 22, RAYWHITE);
        if (s_showKeys)
        {
            static const char *kKeys[] = {
                "YOUR KEYS (player 2)",
                "Controller / keyboard: you play player 2",
                "F11  full screen",
                "M    sound on / off      - / +  volume",
                "F1   connection info",
                "Esc  twice: leave the game",
                "H    hide this list",
                "",
                "The host runs the game: menus, levels,",
                "saving and pausing are on their side.",
            };
            const int lines = static_cast<int>(sizeof(kKeys) / sizeof(kKeys[0]));
            DrawRectangle(20, 50, 470, lines * 26 + 24, Fade(BLACK, 0.8f));
            for (int i = 0; i < lines; ++i)
                DrawText(kKeys[i], 36, 62 + i * 26, 20, i == 0 ? Color{230, 60, 60, 255} : RAYWHITE);
        }
        if (message)
        {
            const int y = GetScreenHeight() - 60;
            DrawRectangle(0, y - 10, GetScreenWidth(), 44, Fade(BLACK, 0.7f));
            DrawText(message, 20, y, 24, RAYWHITE);
        }
        else if (st.rttMs > 150.0 && state == ps2x::net::State::Connected)
            DrawText("Slow connection", 10, GetScreenHeight() - 30, 20, ORANGE);
        else if (GetTime() < 12.0)
            DrawText("H: keys   F11: full screen   M: sound   Esc twice: leave", 10, GetScreenHeight() - 30, 18, GRAY);
        // (test, 2026-12-03) PS2X_GUEST_SHOTS=<dir>: the whole window (banners, key list) every 2 s
        {
            static const char *s_shots = std::getenv("PS2X_GUEST_SHOTS");
            static double s_nextShot = 2.0;
            if (s_shots && *s_shots && GetTime() >= s_nextShot)
            {
                s_nextShot = GetTime() + 2.0;
                rlDrawRenderBatchActive(); // (the drawing is batched: put it in the frame before reading it back)
                Image screen = LoadImageFromScreen();
                ExportImage(screen, TextFormat("%s/win_%04d.png", s_shots, static_cast<int>(GetTime())));
                UnloadImage(screen);
            }
        }
        g_mainStep.store(65);
        EndDrawing();
        g_mainStep.store(66);
    }
    for (int i = 0; i < 120 && rejoinBusy.load(); ++i) // (a room check still running uses main's locals)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g_netStop.store(true);
    if (netThread.joinable())
        netThread.join();
    ps2x::net::stop();
    StopAudioStream(sound);
    UnloadAudioStream(sound);
    CloseAudioDevice();
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    sws_freeContext(sws);
    if (tex.id)
        UnloadTexture(tex);
    CloseWindow();
    return 0;
}
