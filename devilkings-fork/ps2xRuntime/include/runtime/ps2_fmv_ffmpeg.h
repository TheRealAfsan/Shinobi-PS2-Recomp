#pragma once
// LOCAL PATCH (HD movies, GitHub #31, v0.8.2): the replacement movies decoded with FFmpeg (libavformat + libavcodec +
// libswscale) instead of Windows Media Foundation. FFmpeg plays H.264 and H.265 (HEVC) in 8 or 10 bits with no Windows
// add-on, decodes on several threads and converts the colours with SIMD, so 1440p / 60 fps files keep up. When a picture
// is already late it is decoded but not converted, so the movie catches up instead of falling behind. avformat-61.dll is
// delay-loaded: when it is missing, available() is false and ps2_fmv_replace.cpp uses Media Foundation as before.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ps2x::fmv
{
    class Decoder
    {
    public:
        virtual ~Decoder() = default;
        [[nodiscard]] virtual uint32_t width() const = 0;
        [[nodiscard]] virtual uint32_t height() const = 0;
        // The newest picture due at `time` seconds (RGBA8, width() x height()); false when no new one is due yet.
        virtual bool pictureAt(double time, std::vector<uint8_t> &rgba, bool &finished) = 0;
    };

    // avformat-61.dll (and the FFmpeg DLLs it needs) can be loaded.
    bool ffmpegAvailable();
    // Opens the file with FFmpeg; nullptr (and `why`) when it has no video stream FFmpeg can decode.
    std::unique_ptr<Decoder> openFfmpeg(const std::string &path, std::string &why);
    // Windows Media Foundation, the decoder's own NV12 / P010 output converted with libswscale (ps2_fmv_mf.cpp).
    std::unique_ptr<Decoder> openMediaFoundation(const std::string &path, std::string &why);
}
