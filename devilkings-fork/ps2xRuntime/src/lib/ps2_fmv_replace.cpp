// LOCAL PATCH (HD movies, GitHub #31): see runtime/ps2_fmv_replace.h.
#include "runtime/ps2_fmv_replace.h"
#include "runtime/ps2_fmv_ffmpeg.h"
#include "runtime/ps2_intro_video.h"
#include "runtime/ps2_settings.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace ps2x::fmv
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        struct Shared
        {
            std::mutex mutex;
            uint64_t generation = 0;  // a new movie started (game thread)
            std::string name;         // its file name without folder / extension, upper case
            double pictureSeconds = 0.0; // the movie time of the last picture the game was given
            Clock::time_point pictureWall{};
            uint64_t pictures = 0;    // pictures given since the movie started
            int64_t firstPts = -1;
            // the replacement being opened / open (window thread side owns the use; the opener thread fills it)
            uint64_t openedFor = ~0ull;
            std::shared_ptr<Decoder> video;
        };
        Shared &shared()
        {
            static Shared s;
            return s;
        }

        // Media Foundation (Windows' own decoder), used when FFmpeg is missing or cannot play the file.
        class MfDecoder final : public Decoder
        {
        public:
            explicit MfDecoder(std::unique_ptr<ps2x::intro::Video> video) : m_video(std::move(video)) {}
            uint32_t width() const override { return m_video->width(); }
            uint32_t height() const override { return m_video->height(); }
            bool pictureAt(double time, std::vector<uint8_t> &rgba, bool &finished) override
            {
                return m_video->pictureAt(time, rgba, finished);
            }

        private:
            std::unique_ptr<ps2x::intro::Video> m_video;
        };

        // (v0.8.2, #31) FFmpeg when its file reader is there (H.264 / H.265 on any PC), else Windows' decoder with the
        // fast colour conversion; late pictures are skipped in both. The old Media Foundation path is the last resort.
        std::shared_ptr<Decoder> openDecoder(const std::string &file, const std::string &name)
        {
            std::string why;
            if (ffmpegAvailable())
            {
                if (std::unique_ptr<Decoder> ff = openFfmpeg(file, why))
                    return std::shared_ptr<Decoder>(ff.release());
                std::fprintf(stderr, "[hd-movies] %s: FFmpeg could not play it (%s)\n", name.c_str(), why.c_str());
            }
            if (std::unique_ptr<Decoder> mf = openMediaFoundation(file, why))
                return std::shared_ptr<Decoder>(mf.release());
            std::fprintf(stderr, "[hd-movies] %s: %s\n", name.c_str(), why.c_str());
            std::unique_ptr<ps2x::intro::Video> mf = ps2x::intro::Video::open(file, false);
            if (!mf)
                return nullptr;
            return std::make_shared<MfDecoder>(std::move(mf));
        }

        std::string baseName(const char *path)
        {
            std::string name(path ? path : "");
            const size_t slash = name.find_last_of("\\/:");
            if (slash != std::string::npos)
                name.erase(0, slash + 1);
            const size_t semi = name.find(';');
            if (semi != std::string::npos)
                name.erase(semi);
            const size_t dot = name.find_last_of('.');
            if (dot != std::string::npos)
                name.erase(dot);
            for (char &c : name)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return name;
        }

        bool enabled()
        {
            static uint64_t s_version = ~0ull;
            static bool s_on = true;
            if (const uint64_t v = ps2x::settings::version(); v != s_version)
            {
                s_version = v;
                s_on = ps2x::settings::getBool("video", "hd_movies");
            }
            return s_on;
        }

        // ../movies/<NAME>.mp4 (or .mkv / .m4v / .mov / .wmv), case as the file system has it; PS2X_HD_MOVIES_DIR wins.
        std::string findFile(const std::string &name)
        {
            const char *env = std::getenv("PS2X_HD_MOVIES_DIR");
            std::error_code ec;
            const std::filesystem::path dir = env && *env ? std::filesystem::path(env) : std::filesystem::path("../movies");
            if (!std::filesystem::is_directory(dir, ec))
                return std::string();
            for (const char *ext : {".mp4", ".m4v", ".mkv", ".mov", ".wmv"})
            {
                const std::filesystem::path p = dir / (name + ext);
                if (std::filesystem::exists(p, ec))
                    return p.string();
            }
            // any case: EV01_00_00.mp4, ev01_00_00.MP4 ...
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                std::string stem = entry.path().stem().string();
                for (char &c : stem)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                if (stem == name && entry.is_regular_file(ec))
                    return entry.path().string();
            }
            return std::string();
        }
    }

    void noteMovieStart(const char *path)
    {
        Shared &s = shared();
        const std::string name = baseName(path);
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.generation;
        s.name = name;
        s.pictures = 0;
        s.firstPts = -1;
        s.pictureSeconds = 0.0;
        s.video.reset();
        s.openedFor = ~0ull;
        if (name.empty() || !enabled())
            return;
        const std::string file = findFile(name);
        if (file.empty())
            return;
        // Opened on its own thread (Media Foundation takes a moment): the game does not wait.
        const uint64_t generation = s.generation;
        s.openedFor = generation;
        std::thread([file, name, generation]() {
            std::shared_ptr<Decoder> video = openDecoder(file, name);
            Shared &s = shared();
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.generation != generation)
                return; // the movie is over already
            s.video = std::move(video);
            std::fprintf(stderr, "[hd-movies] %s: %s%s\n", name.c_str(), file.c_str(),
                         s.video ? "" : " could not be played (use H.264 or H.265 video in .mp4)");
        }).detach();
    }

    void notePicture(int64_t pts90k, uint64_t index)
    {
        Shared &s = shared();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.openedFor == ~0ull)
            return;
        if (pts90k >= 0 && s.firstPts < 0)
            s.firstPts = pts90k;
        s.pictureSeconds = pts90k >= 0 && s.firstPts >= 0 ? static_cast<double>(pts90k - s.firstPts) / 90000.0
                                                           : static_cast<double>(index) * (1001.0 / 30000.0);
        s.pictureWall = Clock::now();
        ++s.pictures;
    }

    bool current(const uint8_t *&rgba, uint32_t &width, uint32_t &height, bool &fresh)
    {
        fresh = false;
        rgba = nullptr;
        Shared &s = shared();
        static std::vector<uint8_t> s_shown;  // window thread: the replacement picture on screen
        static uint64_t s_shownFor = ~0ull;   // ... and the movie it belongs to
        std::shared_ptr<Decoder> video;
        double seconds = 0.0;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.generation != s_shownFor)
            {
                s_shownFor = s.generation;
                s_shown.clear();
            }
            if (!s.video || s.pictures < 3u)
                return false; // (the first pictures: the screen before the movie may still be showing)
            const double since = std::chrono::duration<double>(Clock::now() - s.pictureWall).count();
            if (since > 0.15)
                return false; // the game stopped giving pictures (skipped, ended, paused for long)
            // between the game's pictures (29.97 a second) the replacement's own pictures in between (60 fps files)
            seconds = s.pictureSeconds + std::min(since, 1001.0 / 30000.0);
            video = s.video;
        }
        bool finished = false;
        if (video->pictureAt(seconds, s_shown, finished))
            fresh = true;
        width = video->width();
        height = video->height();
        if (s_shown.size() < static_cast<size_t>(width) * height * 4u)
            return false;
        rgba = s_shown.data();
        return true;
    }
}
