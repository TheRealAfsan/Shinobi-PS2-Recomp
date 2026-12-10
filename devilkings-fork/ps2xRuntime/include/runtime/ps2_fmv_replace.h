#pragma once
// LOCAL PATCH (HD movies, GitHub #31): replacement videos for the game's FMVs. A file movies/<NAME>.mp4 next to the
// launcher (the game runs in game/, so ../movies) replaces the picture of the game's movie <NAME>.SFD: the game still
// plays its own movie (its timing, sound, language track, subtitles and skipping are unchanged), and the window shows
// the replacement's picture over the movie's rows, at the replacement's own resolution and frame rate (an upscaled or
// 60 fps file stays smooth). [video] hd_movies (default on) turns it off. No Windows or raylib types here.
#include <cstdint>
#include <vector>

namespace ps2x::fmv
{
    // Game thread, movieTask::actSetup (runner hook via ps2_lang_overlay.cpp): a movie is about to start.
    void noteMovieStart(const char *path);
    // Game thread, sceMpegGetPicture (Kernel/Stubs/MPEG.cpp): the game was given its movie's picture number `index`
    // (presentation time pts90k, -1 when unknown).
    void notePicture(int64_t pts90k, uint64_t index);
    // Window thread, once per drawn frame: true while a replacement movie is showing. When a new picture is due,
    // `fresh` is true; rgba (width x height RGBA8) is the picture to show (valid until the next call).
    bool current(const uint8_t *&rgba, uint32_t &width, uint32_t &height, bool &fresh);
}
