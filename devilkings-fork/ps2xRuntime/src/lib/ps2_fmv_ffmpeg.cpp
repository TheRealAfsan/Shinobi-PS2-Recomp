// LOCAL PATCH (HD movies, GitHub #31, v0.8.2): see runtime/ps2_fmv_ffmpeg.h.
#include "runtime/ps2_fmv_ffmpeg.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace ps2x::fmv
{
    bool ffmpegAvailable()
    {
#if defined(_WIN32)
        // avformat-61.dll is delay-loaded (CMakeLists.txt): calling into it when it cannot be loaded would end the game,
        // so it is loaded here first (the same file the delay-load helper then uses).
        static const bool s_ok = [] {
            // only the game's own folder (and Windows'): never an FFmpeg a player has on PATH
            const HMODULE h = LoadLibraryExW(L"avformat-61.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            // (not shipped while the game's FFmpeg is the MPEG-2-only build: Windows' decoder plays the HD movies)
            return h != nullptr;
        }();
        return s_ok;
#else
        return true;
#endif
    }

    namespace
    {
        struct Picture
        {
            double time = 0.0;
            std::vector<uint8_t> rgba;
        };

        class FfDecoder final : public Decoder
        {
        public:
            ~FfDecoder() override
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_stop = true;
                }
                m_cv.notify_all();
                if (m_worker.joinable())
                    m_worker.join();
                if (m_dropped > 0u)
                    std::fprintf(stderr, "[hd-movies] %u late pictures skipped to stay in time\n", m_dropped);
                sws_freeContext(m_sws);
                avcodec_free_context(&m_dec);
                avformat_close_input(&m_fmt);
            }

            uint32_t width() const override { return m_width; }
            uint32_t height() const override { return m_height; }

            bool pictureAt(double time, std::vector<uint8_t> &rgba, bool &finished) override
            {
                m_wanted.store(time, std::memory_order_relaxed);
                bool got = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    while (!m_ready.empty() && m_ready.front().time <= time)
                    {
                        rgba.swap(m_ready.front().rgba); // the caller's old buffer goes back to be refilled
                        if (m_ready.front().rgba.capacity() != 0u && m_spare.size() < 4u)
                            m_spare.push_back(std::move(m_ready.front().rgba));
                        m_ready.pop_front();
                        got = true;
                    }
                    finished = m_ended && m_ready.empty();
                }
                if (got)
                    m_cv.notify_all();
                return got;
            }

            bool open(const std::string &path, std::string &why)
            {
                if (avformat_open_input(&m_fmt, path.c_str(), nullptr, nullptr) < 0)
                {
                    why = "FFmpeg cannot open it";
                    return false;
                }
                if (avformat_find_stream_info(m_fmt, nullptr) < 0)
                {
                    why = "FFmpeg cannot read its streams";
                    return false;
                }
                const AVCodec *codec = nullptr;
                m_stream = av_find_best_stream(m_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
                if (m_stream < 0 || !codec)
                {
                    why = "no video stream FFmpeg can decode";
                    return false;
                }
                // only the pictures are read (the game plays its own sound)
                for (unsigned i = 0; i < m_fmt->nb_streams; ++i)
                    if (static_cast<int>(i) != m_stream)
                        m_fmt->streams[i]->discard = AVDISCARD_ALL;
                const AVStream *st = m_fmt->streams[m_stream];
                m_dec = avcodec_alloc_context3(codec);
                if (!m_dec || avcodec_parameters_to_context(m_dec, st->codecpar) < 0)
                {
                    why = "decoder setup failed";
                    return false;
                }
                // Several threads, but leave most of the CPU to the game.
                const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
                m_dec->thread_count = static_cast<int>(std::clamp(cores / 2u, 2u, 8u));
                m_dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                if (avcodec_open2(m_dec, codec, nullptr) < 0)
                {
                    why = std::string("the ") + codec->name + " decoder cannot open it";
                    return false;
                }
                m_width = static_cast<uint32_t>(m_dec->width);
                m_height = static_cast<uint32_t>(m_dec->height);
                if (m_width == 0u || m_height == 0u)
                {
                    why = "no picture size";
                    return false;
                }
                m_timeBase = st->time_base;
                m_start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
                const AVRational rate = av_guess_frame_rate(m_fmt, const_cast<AVStream *>(st), nullptr);
                m_frameSeconds = rate.num > 0 && rate.den > 0 ? av_q2d(av_inv_q(rate)) : 1001.0 / 30000.0;
                std::fprintf(stderr, "[hd-movies] FFmpeg %s %ux%u %s, %.3f fps, %d decoder threads\n", codec->name, m_width,
                             m_height, av_get_pix_fmt_name(m_dec->pix_fmt) ? av_get_pix_fmt_name(m_dec->pix_fmt) : "?",
                             1.0 / m_frameSeconds, m_dec->thread_count);
                m_worker = std::thread([this] { run(); });
                return true;
            }

        private:
            bool convert(const AVFrame *frame, std::vector<uint8_t> &rgba)
            {
                if (frame->width != static_cast<int>(m_width) || frame->height != static_cast<int>(m_height))
                    return false;
                const AVPixelFormat format = static_cast<AVPixelFormat>(frame->format);
                const int space = frame->colorspace;
                const bool full = frame->color_range == AVCOL_RANGE_JPEG;
                if (!m_sws || format != m_swsFormat || space != m_swsSpace || full != m_swsFull)
                {
                    m_sws = sws_getCachedContext(m_sws, frame->width, frame->height, format, frame->width, frame->height,
                                                 AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!m_sws)
                        return false;
                    // Untagged HD video is BT.709 (as players assume), SD BT.601.
                    int cs = SWS_CS_ITU601;
                    if (space == AVCOL_SPC_BT709 || (space == AVCOL_SPC_UNSPECIFIED && frame->height >= 720))
                        cs = SWS_CS_ITU709;
                    else if (space == AVCOL_SPC_BT2020_NCL || space == AVCOL_SPC_BT2020_CL)
                        cs = SWS_CS_BT2020;
                    sws_setColorspaceDetails(m_sws, sws_getCoefficients(cs), full ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1,
                                             0, 1 << 16, 1 << 16);
                    m_swsFormat = format;
                    m_swsSpace = space;
                    m_swsFull = full;
                }
                rgba.resize(static_cast<size_t>(m_width) * m_height * 4u);
                uint8_t *dst[4] = {rgba.data(), nullptr, nullptr, nullptr};
                const int pitch[4] = {static_cast<int>(m_width * 4u), 0, 0, 0};
                return sws_scale(m_sws, frame->data, frame->linesize, 0, frame->height, dst, pitch) == frame->height;
            }

            void run()
            {
                AVPacket *packet = av_packet_alloc();
                AVFrame *frame = av_frame_alloc();
                bool draining = false;
                double last = -m_frameSeconds;
                while (packet && frame)
                {
                    {
                        std::unique_lock<std::mutex> lock(m_mutex);
                        m_cv.wait(lock, [&] { return m_stop || m_ready.size() < 4u; });
                        if (m_stop)
                            break;
                    }
                    const int got = avcodec_receive_frame(m_dec, frame);
                    if (got == AVERROR(EAGAIN))
                    {
                        if (draining)
                            break;
                        if (av_read_frame(m_fmt, packet) < 0)
                        {
                            avcodec_send_packet(m_dec, nullptr); // end of file: the decoder hands out what it holds
                            draining = true;
                            continue;
                        }
                        if (packet->stream_index == m_stream)
                            avcodec_send_packet(m_dec, packet);
                        av_packet_unref(packet);
                        continue;
                    }
                    if (got < 0)
                        break; // AVERROR_EOF or a broken file
                    int64_t ts = frame->best_effort_timestamp;
                    if (ts == AV_NOPTS_VALUE)
                        ts = frame->pts;
                    const double time = ts != AV_NOPTS_VALUE ? static_cast<double>(ts - m_start) * av_q2d(m_timeBase)
                                                             : last + m_frameSeconds;
                    last = time;
                    // Late already (the PC fell behind for a moment): skip the colour conversion so decoding catches
                    // up, and skip non-reference pictures while far behind. Showing late pictures put the movie out
                    // of step with the game's sound for the rest of the scene (2336x1280 60 fps files, #31).
                    const double wanted = m_wanted.load(std::memory_order_relaxed);
                    const bool late = wanted >= 0.0 && time < wanted - 2.0 * m_frameSeconds;
                    m_dec->skip_frame = wanted >= 0.0 && time < wanted - 0.5 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
                    if (late)
                    {
                        ++m_dropped;
                        av_frame_unref(frame);
                        continue;
                    }
                    Picture picture;
                    picture.time = time;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (!m_spare.empty())
                        {
                            picture.rgba.swap(m_spare.back());
                            m_spare.pop_back();
                        }
                    }
                    const bool ok = convert(frame, picture.rgba);
                    av_frame_unref(frame);
                    if (!ok)
                        continue;
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_ready.push_back(std::move(picture));
                }
                av_frame_free(&frame);
                av_packet_free(&packet);
                std::lock_guard<std::mutex> lock(m_mutex);
                m_ended = true;
            }

            AVFormatContext *m_fmt = nullptr;
            AVCodecContext *m_dec = nullptr;
            SwsContext *m_sws = nullptr;
            AVPixelFormat m_swsFormat = AV_PIX_FMT_NONE;
            int m_swsSpace = -1;
            bool m_swsFull = false;
            int m_stream = -1;
            AVRational m_timeBase{1, 1};
            int64_t m_start = 0;
            double m_frameSeconds = 1001.0 / 30000.0;
            uint32_t m_width = 0, m_height = 0;
            std::atomic<double> m_wanted{-1.0};
            unsigned m_dropped = 0;
            std::thread m_worker;
            std::mutex m_mutex;
            std::condition_variable m_cv;
            std::deque<Picture> m_ready;
            std::vector<std::vector<uint8_t>> m_spare;
            bool m_stop = false;
            bool m_ended = false;
        };
    }

    std::unique_ptr<Decoder> openFfmpeg(const std::string &path, std::string &why)
    {
        if (!ffmpegAvailable())
        {
            why = "avformat-61.dll is missing";
            return nullptr;
        }
        auto decoder = std::make_unique<FfDecoder>();
        if (!decoder->open(path, why))
            return nullptr;
        return decoder;
    }
}
