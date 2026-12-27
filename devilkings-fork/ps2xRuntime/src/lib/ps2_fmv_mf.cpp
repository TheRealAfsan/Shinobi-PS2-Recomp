// LOCAL PATCH (HD movies, GitHub #31, v0.8.2): the replacement movies through Windows Media Foundation, fast version.
// The decoder's own output (NV12, or P010 for 10-bit video) is taken as it is and converted to RGBA with libswscale (SIMD),
// instead of going through Media Foundation's software video processor plus a per-pixel copy, which could not keep up with
// 2336x1280 60 fps files: the movie fell further and further behind the game's sound (#31). Pictures that are already
// late are decoded but not converted, so a slow moment is caught up instead of carried to the end of the scene.
#include "runtime/ps2_fmv_ffmpeg.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

extern "C"
{
#include <libswscale/swscale.h>
}

namespace ps2x::fmv
{
    namespace
    {
        template <class T>
        void release(T *&p)
        {
            if (p)
            {
                p->Release();
                p = nullptr;
            }
        }

        struct Picture
        {
            double time = 0.0;
            std::vector<uint8_t> rgba;
        };

        class MfFastDecoder final : public Decoder
        {
        public:
            ~MfFastDecoder() override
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
                release(m_reader);
                if (m_started)
                    MFShutdown();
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
                        rgba.swap(m_ready.front().rgba);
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
                const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                (void)com; // RPC_E_CHANGED_MODE is fine: COM is already set up on this thread
                if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE)))
                {
                    why = "Media Foundation is not available";
                    return false;
                }
                m_started = true;
                IMFAttributes *attributes = nullptr;
                if (FAILED(MFCreateAttributes(&attributes, 2)))
                {
                    why = "Media Foundation attributes";
                    return false;
                }
                // a hardware decoder when Windows offers one for this file without a graphics device; else the software one
                attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
                const std::wstring wpath = std::filesystem::absolute(std::filesystem::u8path(path)).wstring();
                const HRESULT hr = MFCreateSourceReaderFromURL(wpath.c_str(), attributes, &m_reader);
                release(attributes);
                if (FAILED(hr) || !m_reader)
                {
                    why = "Windows cannot open it";
                    return false;
                }
                m_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
                m_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
                // the decoder's own formats: NV12 (8-bit), P010 (10-bit H.265)
                bool set = false;
                for (const GUID &subtype : {MFVideoFormat_NV12, MFVideoFormat_P010})
                {
                    IMFMediaType *type = nullptr;
                    MFCreateMediaType(&type);
                    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    type->SetGUID(MF_MT_SUBTYPE, subtype);
                    set = SUCCEEDED(m_reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type));
                    release(type);
                    if (set)
                    {
                        m_tenBit = subtype == MFVideoFormat_P010;
                        break;
                    }
                }
                if (!set)
                {
                    why = "no Windows decoder for its video (H.265 needs Microsoft's HEVC Video Extensions; H.264 always works)";
                    return false;
                }
                if (!readType())
                {
                    why = "no picture size";
                    return false;
                }
                std::fprintf(stderr, "[hd-movies] Windows decoder %ux%u %s\n", m_width, m_height, m_tenBit ? "10-bit" : "8-bit");
                m_worker = std::thread([this] { run(); });
                return true;
            }

        private:
            // The output picture's coded size (the planes' layout: a 1080-line H.264 picture is coded as 1088) and the
            // part to show (the display aperture).
            bool readType()
            {
                IMFMediaType *current = nullptr;
                if (FAILED(m_reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &current)))
                    return false;
                UINT32 w = 0, h = 0;
                MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &w, &h);
                m_codedWidth = w;
                m_codedHeight = h;
                MFVideoArea area{};
                UINT32 size = 0;
                if (SUCCEEDED(current->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8 *>(&area), sizeof(area), &size)) &&
                    size == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0)
                {
                    w = static_cast<UINT32>(area.Area.cx);
                    h = static_cast<UINT32>(area.Area.cy);
                }
                UINT32 stride = 0;
                m_defaultStride = SUCCEEDED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? static_cast<int32_t>(stride) : 0;
                // colours: BT.709 for HD unless the file says BT.601 (MF_MT_YUV_MATRIX)
                UINT32 matrix = 0;
                m_bt601 = SUCCEEDED(current->GetUINT32(MF_MT_YUV_MATRIX, &matrix)) ? matrix == MFVideoTransferMatrix_BT601
                                                                                   : h < 720u;
                UINT32 range = 0;
                m_fullRange = SUCCEEDED(current->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) && range == MFNominalRange_0_255;
                release(current);
                if (w == 0u || h == 0u || w > m_codedWidth || h > m_codedHeight)
                    return false;
                if (m_width != 0u && (w != m_width || h != m_height))
                    return false; // a size change mid-movie: not supported, stop
                m_width = w;
                m_height = h;
                return true;
            }

            bool convert(const uint8_t *data, int pitch, std::vector<uint8_t> &rgba)
            {
                const AVPixelFormat format = m_tenBit ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
                if (!m_sws)
                {
                    m_sws = sws_getContext(static_cast<int>(m_width), static_cast<int>(m_height), format, static_cast<int>(m_width),
                                           static_cast<int>(m_height), AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!m_sws)
                        return false;
                    sws_setColorspaceDetails(m_sws, sws_getCoefficients(m_bt601 ? SWS_CS_ITU601 : SWS_CS_ITU709), m_fullRange ? 1 : 0,
                                             sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
                }
                const uint8_t *src[4] = {data, data + static_cast<size_t>(pitch) * m_codedHeight, nullptr, nullptr};
                const int srcPitch[4] = {pitch, pitch, 0, 0};
                rgba.resize(static_cast<size_t>(m_width) * m_height * 4u);
                uint8_t *dst[4] = {rgba.data(), nullptr, nullptr, nullptr};
                const int dstPitch[4] = {static_cast<int>(m_width * 4u), 0, 0, 0};
                return sws_scale(m_sws, src, srcPitch, 0, static_cast<int>(m_height), dst, dstPitch) == static_cast<int>(m_height);
            }

            void run()
            {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                double frameSeconds = 1001.0 / 60000.0;
                for (;;)
                {
                    {
                        std::unique_lock<std::mutex> lock(m_mutex);
                        m_cv.wait(lock, [&] { return m_stop || m_ready.size() < 4u; });
                        if (m_stop)
                            break;
                    }
                    DWORD stream = 0, flags = 0;
                    LONGLONG timestamp = 0;
                    IMFSample *sample = nullptr;
                    const HRESULT hr =
                        m_reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &stream, &flags, &timestamp, &sample);
                    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM) || (flags & MF_SOURCE_READERF_ERROR))
                    {
                        release(sample);
                        break;
                    }
                    if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !readType())
                    {
                        release(sample);
                        break;
                    }
                    if (!sample)
                        continue;
                    const double time = static_cast<double>(timestamp) / 1e7;
                    LONGLONG duration = 0;
                    if (SUCCEEDED(sample->GetSampleDuration(&duration)) && duration > 0)
                        frameSeconds = static_cast<double>(duration) / 1e7;
                    const double wanted = m_wanted.load(std::memory_order_relaxed);
                    if (wanted >= 0.0 && time < wanted - 2.0 * frameSeconds)
                    {
                        ++m_dropped; // late: not converted (decoding still has to go through it)
                        release(sample);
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
                    bool ok = false;
                    IMFMediaBuffer *buffer = nullptr;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)))
                    {
                        IMF2DBuffer *buffer2d = nullptr;
                        BYTE *scan0 = nullptr;
                        LONG pitch = 0;
                        if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(&buffer2d))) && SUCCEEDED(buffer2d->Lock2D(&scan0, &pitch)))
                        {
                            if (pitch > 0)
                                ok = convert(scan0, static_cast<int>(pitch), picture.rgba);
                            buffer2d->Unlock2D();
                        }
                        else
                        {
                            BYTE *data = nullptr;
                            DWORD maxLength = 0, length = 0;
                            if (SUCCEEDED(buffer->Lock(&data, &maxLength, &length)))
                            {
                                const int bytes = m_tenBit ? 2 : 1;
                                const int p = m_defaultStride > 0 ? m_defaultStride : static_cast<int>(m_codedWidth) * bytes;
                                if (static_cast<size_t>(length) >= static_cast<size_t>(p) * m_codedHeight * 3u / 2u)
                                    ok = convert(data, p, picture.rgba);
                                buffer->Unlock();
                            }
                        }
                        release(buffer2d);
                        release(buffer);
                    }
                    release(sample);
                    if (!ok)
                        continue;
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_ready.push_back(std::move(picture));
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_ended = true;
                }
                CoUninitialize();
            }

            IMFSourceReader *m_reader = nullptr;
            bool m_started = false;
            bool m_tenBit = false;
            bool m_bt601 = false;
            bool m_fullRange = false;
            uint32_t m_width = 0, m_height = 0, m_codedWidth = 0, m_codedHeight = 0;
            int32_t m_defaultStride = 0;
            SwsContext *m_sws = nullptr;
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

    std::unique_ptr<Decoder> openMediaFoundation(const std::string &path, std::string &why)
    {
        auto decoder = std::make_unique<MfFastDecoder>();
        if (!decoder->open(path, why))
            return nullptr;
        return decoder;
    }
}
#else
namespace ps2x::fmv
{
    std::unique_ptr<Decoder> openMediaFoundation(const std::string &, std::string &why)
    {
        why = "Media Foundation is Windows only";
        return nullptr;
    }
}
#endif
