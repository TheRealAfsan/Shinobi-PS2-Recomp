#include <chrono>
#include <cmath> // std::round / std::fabs below (kept here so this file builds on its own)
// LOCAL PATCH (mod): hide the HUD. The game's HUD pieces (DrawPlayerInfo, DrawHPInfo, DrawTateInfo, DrawKunaiInfo,
// DrawSLASHInfo, DrawMakimono, DrawOboroCoin, the boss and enemy gauges) each have a Draw function; the runner's copies
// of those return straight away while [game] hide_hud is on (F5 in game, the launcher's Display tab). Only drawing is
// skipped: the game still counts health, kunai and so on, so the HUD comes back exactly as it should be.
#include "runtime/ps2_settings.h"
#include "runtime/ps2_netplay_mode.h"
#include "runtime/ps2_netstate.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

bool ps2xHudHidden()
{
    static std::atomic<uint64_t> s_version{~0ull};
    static std::atomic<bool> s_hidden{false};
    const uint64_t version = ps2x::settings::version();
    if (s_version.load(std::memory_order_relaxed) != version)
    {
        s_hidden.store(ps2x::settings::getBool("game", "hide_hud"), std::memory_order_relaxed);
        s_version.store(version, std::memory_order_relaxed);
    }
    return s_hidden.load(std::memory_order_relaxed);
}

// LOCAL PATCH (mod): no black bars in the game's own cinematics (EventAction::Draw, 0x307ec0: a 640x48 band at the top
// and a 640x80 one at the bottom, e.g. the TATE kill camera). [game] hide_cinema_bars, Shift+F5 in game. Fades and the
// movies' own borders are not touched.
bool ps2xCinemaBarsHidden()
{
    static std::atomic<uint64_t> s_version{~0ull};
    static std::atomic<bool> s_hidden{false};
    const uint64_t version = ps2x::settings::version();
    if (s_version.load(std::memory_order_relaxed) != version)
    {
        s_hidden.store(ps2x::settings::getBool("game", "hide_cinema_bars"), std::memory_order_relaxed);
        s_version.store(version, std::memory_order_relaxed);
    }
    return s_hidden.load(std::memory_order_relaxed);
}

// LOCAL PATCH (mod): no scarf at all. CPlayerMuffler::Draw (0x2b8e60) returns straight away while [game] hide_scarf is
// on (Mod Menu); its movement still runs, so it is back exactly in place when shown again.
bool ps2xScarfHidden()
{
    static std::atomic<uint64_t> s_version{~0ull};
    static std::atomic<bool> s_hidden{false};
    const uint64_t version = ps2x::settings::version();
    if (s_version.load(std::memory_order_relaxed) != version)
    {
        s_hidden.store(ps2x::settings::getBool("game", "hide_scarf"), std::memory_order_relaxed);
        s_version.store(version, std::memory_order_relaxed);
    }
    return s_hidden.load(std::memory_order_relaxed);
}

// LOCAL PATCH (mod): Infinite health (Mod Menu, F8): CPlayer::Damage (runner hook, scripts/runner_patches.py section 11) ends at once, as
// it does for a hit the game ignores, so no hit costs health. Hotsuma still plays his usual animations.
bool ps2xInfiniteHealth()
{
    static std::atomic<uint64_t> s_version{~0ull};
    static std::atomic<bool> s_on{false};
    const uint64_t version = ps2x::settings::version();
    if (s_version.load(std::memory_order_relaxed) != version)
    {
        s_on.store(ps2x::settings::getBool("game", "infinite_health"), std::memory_order_relaxed);
        s_version.store(version, std::memory_order_relaxed);
    }
    return s_on.load(std::memory_order_relaxed);
}

// LOCAL PATCH (mod): Akujiki's hunger off. CPlayer::MainControlMeters (0x24acc0) drains the sword gauge (+0x330) every
// frame while the sword is "awake" (CheckSwordWake), then your health (+0x32C) once the gauge is empty. With [game]
// no_sword_hunger (Mod Menu) that drain step is skipped (the check reads as asleep there only); kills, the gauge and
// everything else work as normal.
// LOCAL PATCH (keyboard in menus): a heartbeat while Hotsuma is really being played. CPlayer::MainControlMeters (this
// hook) and the stage camera (ps2xMouseAimX / Y in ps2_runtime.cpp) run every frame of play and stop in menus, the pause
// menu, cutscenes and the title; ps2_pad.cpp makes Enter confirm (Cross) whenever they have stopped.
std::atomic<double> g_ps2PlayHeartbeat{-100.0};
double ps2xNowSeconds()
{
    return ps2x::gameSeconds(); // (netplay M2: the frame clock in netplay mode)
}
void ps2xPlayHeartbeat()
{
    g_ps2PlayHeartbeat.store(ps2xNowSeconds(), std::memory_order_relaxed);
}
bool ps2xInGameplay()
{
    return ps2xNowSeconds() - g_ps2PlayHeartbeat.load(std::memory_order_relaxed) < 0.25;
}

// LOCAL PATCH (mod, GitHub #22): no camera recentering. CCameraManage::_FollowTarget (0x2e59c0) takes the camera's
// turn (yaw) each frame from where the camera now stands relative to Hotsuma (VectorToRotation at 0x2e5c14, into
// sp+0x124). The camera's position trails him, so running sideways swings it round behind him. With [game]
// no_camera_recenter that yaw is replaced by the camera's own yaw from the last frame (CameraBase +0xB8): the angle stays
// where it is, and the game's own distance keeping (_moveToRate) slides the camera along with him. The right stick
// (_MovePad, eased by _FollowRotation), the camera-reset button, walls and collision all still turn it as before.
// Only the normal follow camera with the player in control: not the lock-on / other-follow camera (+0x2C), a scripted
// linear move (+0x38), or while the pad is off (cutscenes, CCameraManage +0x3C).
void ps2xCameraKeepYaw(uint8_t *rdram, uint32_t manage, uint32_t cam, uint32_t sp)
{
    static uint64_t s_version = ~0ull;
    static bool s_on = false;
    const uint64_t version = ps2x::settings::version();
    if (s_version != version)
    {
        s_on = ps2x::settings::getBool("game", "no_camera_recenter");
        s_version = version;
    }
    auto rd = [rdram](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4u); return v; };
    // Test hook: PS2X_CAM_TRACE=1 logs the camera's yaw (and the one the game wanted) twice a second.
    static const bool s_trace = std::getenv("PS2X_CAM_TRACE") != nullptr;
    static uint32_t s_calls = 0;
    if (s_trace && (++s_calls % 30u) == 0u)
        std::fprintf(stderr, "[camtrace] yaw=%u wanted=%u pad=%u other=%u linear=%u on=%d\n", rd(cam + 0xB8u) & 0xFFFFu,
                     rd(sp + 0x124u) & 0xFFFFu, rd(manage + 0x3Cu), rd(cam + 0x2Cu), rd(cam + 0x38u), s_on ? 1 : 0);
    if (!s_on)
        return;
    if (rd(manage + 0x3Cu) == 0u || rd(cam + 0x28u) == 0u || rd(cam + 0x2Cu) != 0u || rd(cam + 0x38u) != 0u)
        return;
    const uint32_t yaw = rd(cam + 0xB8u);
    std::memcpy(rdram + ((sp + 0x124u) & 0x01FFFFFFu), &yaw, 4u);
}

bool ps2xSwordHungerOff()
{
    ps2xPlayHeartbeat();
    static std::atomic<uint64_t> s_version{~0ull};
    static std::atomic<bool> s_off{false};
    const uint64_t version = ps2x::settings::version();
    if (s_version.load(std::memory_order_relaxed) != version)
    {
        // Infinite health also stops the drain (it takes health, so it would otherwise still hurt).
        s_off.store(ps2x::settings::getBool("game", "no_sword_hunger") || ps2x::settings::getBool("game", "infinite_health"),
                    std::memory_order_relaxed);
        s_version.store(version, std::memory_order_relaxed);
    }
    return s_off.load(std::memory_order_relaxed);
}

// LOCAL DEBUG (cinematic bars research): HyScreen's settings (+0x10 .. +0x54, floats) logged each time they change, so
// one TATE scene shows which value letterboxes the picture. At most 60 lines.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
void ps2xSplitScreenEnter(uint8_t *rdram, uint32_t screen); // ps2_coop.cpp
void ps2xSplitScreenLeave(uint8_t *rdram, uint32_t screen);
void ps2xScreenTrace(const uint8_t *rdram, uint32_t screen)
{
    ps2xSplitScreenEnter(const_cast<uint8_t *>(rdram), screen); // LOCAL PATCH (co-op split screen test)
    // Each distinct (screen, values) once, so two screens alternating every frame cannot use the lines up.
    static std::vector<std::vector<float>> s_seen;
    const uint32_t p = screen & 0x1FFFFFFFu;
    if (!screen || p + 0x58u > 0x2000000u || s_seen.size() >= 80)
        return;
    float v[18];
    std::memcpy(v, rdram + p + 0x10u, sizeof(v));
    std::vector<float> key(v, v + 18);
    key.push_back(static_cast<float>(screen & 0xFFFFFu));
    for (const auto &k : s_seen)
        if (k == key)
            return;
    s_seen.push_back(key);
    std::fprintf(stderr, "[screen] 0x%08x clip %.1f %.1f %.1f %.1f | 3d %.2f %.2f %.2f %.2f %.2f | near/far %.2f %.2f | +3c %.2f %.2f %.2f | 2d %.2f %.2f %.2f %.2f\n",
                 screen, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17]);
}

// LOCAL PATCH (cinematic bars mod): movies (movieTask, TitleMovie) and story cutscenes (cEventPlayer) call this from
// their Draw; their letterbox stays, since nothing is drawn behind it. Only the TATE kill camera loses its bars.
#include <chrono>
static std::atomic<int64_t> s_keepBarsAt{INT64_MIN / 2};
static int64_t ps2xNowMs()
{
    return ps2x::gameMs(); // (netplay M2: the frame clock in netplay mode)
}
void ps2xKeepBarsMark()
{
    s_keepBarsAt.store(ps2xNowMs(), std::memory_order_relaxed);
}
bool ps2xKeepBars()
{
    return ps2xNowMs() - s_keepBarsAt.load(std::memory_order_relaxed) < 300;
}

// LOCAL PATCH (cinematic bars mod): the TATE kill camera's black bars are effects of the game's effect system
// (Ml_TexScreen / Ml_TexScreenPT): a textured rectangle given by 4 corners (this + 0x128, 0x18 apart, x y z floats) that
// the effect glides in and out. Their Draw returns at once while the mod is on and the rectangle is a full-width thin
// strip; every other screen effect (flashes, full-screen tints) draws as normal.
// LOCAL PATCH (co-op): a TATE kill camera is on while its bars are being drawn (seen in the last 0.4 s); the split
// screen joins for it (ps2_coop.cpp ps2xSplitDecideMode), so both players see the TATE full screen.
static std::atomic<int64_t> s_tateBarsAt{INT64_MIN / 2};
bool ps2xTateActive()
{
    return ps2xNowMs() - s_tateBarsAt.load(std::memory_order_relaxed) < 400;
}
// LOCAL PATCH (co-op, user: "after the TATE it goes to one screen where one controller controls both characters"): a
// TATE ended in the last 2.5 s. The HUD (the "playing" heartbeat) comes back a little after the TATE camera, so without
// this the split stayed whole and every device drove both players for that moment.
bool ps2xTateRecentlyEnded()
{
    const auto since = ps2xNowMs() - s_tateBarsAt.load(std::memory_order_relaxed);
    return since >= 400 && since < 2500;
}
bool ps2xTexScreenIsBar(const uint8_t *rdram, uint32_t self)
{
    const uint32_t p = self & 0x1FFFFFFu;
    if (!self || p + 0x128u + 4u * 0x18u > 0x2000000u)
        return false;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < 4u; ++i)
    {
        float v[2];
        std::memcpy(v, rdram + p + 0x128u + i * 0x18u, sizeof(v));
        x0 = std::min(x0, v[0]);
        x1 = std::max(x1, v[0]);
        y0 = std::min(y0, v[1]);
        y1 = std::max(y1, v[1]);
    }
    const float w = x1 - x0, h = y1 - y0;
    const bool bar = w >= 560.0f && w <= 800.0f && h <= 180.0f;
    if (bar && !ps2xKeepBars())
        s_tateBarsAt.store(ps2xNowMs(), std::memory_order_relaxed);
    if (!ps2xCinemaBarsHidden() || ps2xKeepBars())
        return false;
    static std::vector<uint64_t> s_seen;
    const uint64_t key = (uint64_t(int(x0) & 0xFFFF) << 48) | (uint64_t(int(x1) & 0xFFFF) << 32) |
                         (uint64_t(int(y0) & 0xFFFF) << 16) | uint64_t(int(y1) & 0xFFFF);
    if (s_seen.size() < 60 && std::find(s_seen.begin(), s_seen.end(), key) == s_seen.end())
    {
        s_seen.push_back(key);
        std::fprintf(stderr, "[texscreen] x %.0f..%.0f y %.0f..%.0f -> %s\n", x0, x1, y0, y1, bar ? "bar, hidden" : "drawn");
    }
    return bar;
}

// LOCAL PATCH (GitHub issue #23): field of view. [video] fov is a percentage (100 = the original view). It changes the
// projection distance (HyScreen +0x30) of the MAIN camera's screen only - the one the game widens for 16:9
// (AdjustDisplayGameAspect, ps2xWidescreenMainScreen) - never the second, un-widened screen the game uses for 3D HUD
// pieces. The value is changed where it lives and kept changed (not only around the matrix build), so every part of the
// game that reads it (effects, glows, shadows, culling) sees the same view: changing it only for the matrix put effects
// in the wrong place (black boxes, a black scroll, a broken health ring at 110 %). Whenever the game writes its own
// value again it is scaled again; at 100 % the game's own value is put back. Hook: HyScreen::_settingToEnvironment
// (scripts/runner_patches.py section 15).
#include "runtime/ps2_settings.h"
#include <algorithm>
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_HUD2D_CORNER() { static const bool on = std::getenv("PS2X_HUD2D_CORNER") != nullptr; return on; }
uint32_t ps2xWidescreenMainScreen(); // ps2_runtime.cpp
namespace
{
    uint32_t g_fovScreen = 0;   // the screen whose distance is changed now (0 = none)
    float g_fovOriginal = 0.0f; // the game's own value
    float g_fovWritten = 0.0f;  // the value written there
}
void ps2xFovApply(uint8_t *rdram, uint32_t screen)
{
    const uint32_t p = screen & 0x1FFFFFFFu;
    if (!screen || p + 0x34u > 0x2000000u)
        return;
    // LOCAL PATCH (co-op narrow views, ps2_coop.cpp ps2xSplitZoom): side by side, each pass's view twice as narrow, so
    // the game culls what its half does not show; the game's own value is put back on whole frames. The base value is
    // whatever the game (or the widescreen hack) last wrote.
    {
        extern bool ps2xSplitZoom();
        static float s_base = 0.0f, s_written = -1.0f;
        PS2X_NETSTATE(s_base); PS2X_NETSTATE(s_written);
        if (screen == ps2xWidescreenMainScreen())
        {
            float sx;
            std::memcpy(&sx, rdram + p + 0x28u, 4u);
            if (sx != s_written)
                s_base = sx;
            extern bool ps2xSplitHorizontal();
            const bool zoomX = ps2xSplitZoom() && !ps2xSplitHorizontal();
            const float want = zoomX ? s_base * 2.0f : s_base;
            if (want > 0.01f && want < 100.0f && want != sx)
                std::memcpy(rdram + p + 0x28u, &want, 4u);
            s_written = want;
            // top / bottom: the height instead (+0x2c, the vertical scale)
            static float s_baseY = 0.0f, s_writtenY = -1.0f;
            PS2X_NETSTATE(s_baseY); PS2X_NETSTATE(s_writtenY);
            float sy;
            std::memcpy(&sy, rdram + p + 0x2Cu, 4u);
            if (sy != s_writtenY)
                s_baseY = sy;
            const float wantY = (ps2xSplitZoom() && ps2xSplitHorizontal()) ? s_baseY * 2.0f : s_baseY;
            if (wantY > 0.01f && wantY < 100.0f && wantY != sy)
                std::memcpy(rdram + p + 0x2Cu, &wantY, 4u);
            s_writtenY = wantY;
        }
    }
    // (test, PS2X_TEST_XSCALE=<n>) the main screen's horizontal scale (+0x28) times n: a view n times narrower, to
    // measure whether the game culls what is off screen (split screen speed plan, step 2).
    {
        static const float s_x = []() { const char *e = std::getenv("PS2X_TEST_XSCALE"); return e ? static_cast<float>(std::atof(e)) : 0.0f; }();
        static uint32_t s_done = 0;
        static float s_written = 0.0f;
        if (s_x > 0.0f && screen == ps2xWidescreenMainScreen())
        {
            float sx;
            std::memcpy(&sx, rdram + p + 0x28u, 4u);
            if (!(s_done == screen && sx == s_written) && sx > 0.01f && sx < 100.0f)
            {
                s_written = sx * s_x;
                std::memcpy(rdram + p + 0x28u, &s_written, 4u);
                s_done = screen;
            }
        }
    }
    static uint64_t s_version = ~0ull;
    static float s_scale = 1.0f;
    if (const uint64_t v = ps2x::settings::version(); v != s_version)
    {
        s_version = v;
        s_scale = static_cast<float>(std::clamp(ps2x::settings::getNumber("video", "fov"), 70, 150)) / 100.0f;
    }
    float current;
    std::memcpy(&current, rdram + p + 0x30u, 4u);
    bool ours = g_fovScreen == screen && current == g_fovWritten;
    // LOCAL PATCH (save states): a loaded state can hold a distance this mod wrote at another FOV setting (or in another
    // session). It is recognised as a known original divided by a whole percentage 70..150, so it is not scaled twice.
    if (!ours && screen == ps2xWidescreenMainScreen())
    {
        const float bases[2] = {g_fovOriginal, 554.3f};
        for (const float base : bases)
        {
            if (!(base > 1.0f) || !(current > 1.0f))
                continue;
            const float pct = base / current * 100.0f;
            const float whole = std::round(pct);
            if (whole >= 70.0f && whole <= 150.0f && whole != 100.0f && std::fabs(pct - whole) < 0.02f)
            {
                g_fovScreen = screen;
                g_fovOriginal = base;
                g_fovWritten = current;
                ours = true;
                std::fprintf(stderr, "[fov] loaded view distance %.1f recognised as %.0f %% of %.1f\n", current, whole, base);
                break;
            }
        }
    }
    const bool main = screen == ps2xWidescreenMainScreen();
    if (!main || (s_scale > 0.999f && s_scale < 1.001f))
    {
        if (ours) // back to the game's own view (setting back at 100 %)
            std::memcpy(rdram + p + 0x30u, &g_fovOriginal, 4u);
        if (g_fovScreen == screen)
            g_fovScreen = 0;
        return;
    }
    const float original = ours ? g_fovOriginal : current; // the game wrote its own value again: that is the base
    if (!(original > 1.0f && original < 100000.0f)) // not a projection distance: left alone
        return;
    const float wanted = original / s_scale;
    if (ours && wanted == current)
        return;
    std::memcpy(rdram + p + 0x30u, &wanted, 4u);
    g_fovScreen = screen;
    g_fovOriginal = original;
    g_fovWritten = wanted;
}
void ps2xFovRestore(uint8_t *rdram, uint32_t screen)
{
    ps2xSplitScreenLeave(rdram, screen); // LOCAL PATCH (co-op split screen test)
    // nothing: the changed value stays (see ps2xFovApply)
}

// LOCAL DEBUG (infinite health and pits): every hit on Hotsuma in the log - its kind (SPowerData +0xC: 7 / 8 are the
// game's instant kills), attack type (+0xD), power and his health - so a pit or death zone shows how it kills.
void ps2xPlayerHitTrace(uint8_t *rdram, uint32_t player, uint32_t power)
{
    if (!player || !power)
        return;
    auto rd32 = [rdram](uint32_t a) { int32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4u); return v; };
    const uint8_t kind = rdram[(power + 0xCu) & 0x01FFFFFFu];
    const uint8_t type = rdram[(power + 0xDu) & 0x01FFFFFFu];
    std::fprintf(stderr, "[player-hit] kind=%u type=%u power=%d hp=%d\n", kind, type, rd32(power), rd32(player + 0x32Cu));
}
// LOCAL PATCH (round HUD in widescreen; Reddit request). At 16:9 the game's 2D layer is laid out for a 4:3 screen and
// stretched with the picture, so the HUD comes out a third too wide (the health ring is an oval). While one of the HUD
// Draw functions runs (runner_patches.py section 18: ps2xHud2DEnter / Leave), the 2D draw functions hand their vertices
// to ps2xHud2DSqueeze just before copying them into the drawing packet; their X is narrowed by the widescreen factor
// (0.75 at 16:9) towards the side of the screen the piece sits on, and ps2xHud2DRestore puts the game's own values back
// right after the copy. [video] hud_shape = round (default) | stretched. PS2X_HUD2D_TRACE=1 logs the pieces instead.
float ps2xWidescreenFactor(); // ps2_runtime.cpp
bool ps2xSplitActive();       // ps2_coop.cpp
bool ps2xInGameplay();
bool ps2xCoopVanishFromScroll(); // ps2_coop.cpp
namespace
{
    struct HudSaved
    {
        uint32_t addr;
        uint32_t bits;
    };
    std::vector<int> g_hud2dStack;      // EE thread only
    std::vector<HudSaved> g_hud2dSaved;
    constexpr float kHud2DWidth = 640.0f; // the 2D layer's width (PS2 screen pixels)
    constexpr float kHud2DHeight = 448.0f; // and height

    // The anchor belongs to the HUD piece, not to the draw call that happens to be copying vertices now. Choosing it
    // from one draw call's bounding box makes it follow the piece's content: the boss bar grows to the right as the
    // boss loses health, its bbox centre crosses the middle band, and the bar jumps from the left edge to the screen
    // centre (GitHub #24). The boss gauge sits immediately to the right of the boss portrait, so its left edge must
    // stay on the left whatever the bar's current width.
    // 0 = left edge, 1 = screen centre, 2 = right edge, 3 = this draw call's own middle.
    int ps2xHud2DAnchor(int piece, float x0, float x1)
    {
        // LOCAL PATCH (v0.7.3, GitHub #24 / #25, checked in a boss fight): the boss bar is four HUD pieces - the frame and
        // portrait (8 DrawBossGauge, 10 DrawBossGauge02), the health fill (7 DrawGauge, made only by DrawBossGauge02) and
        // the damage segment shown on each hit (9 DrawDecGauge, made only by DrawGauge::SetBossHP). Squeezed one by one
        // they drift apart (the fill off the frame, the damage segment hovering on the right), so the boss bar is left as
        // the game draws it (as before the round HUD): all four parts stay together. -1 = not squeezed.
        if (piece >= 7 && piece <= 10)
            return -1;
        // (2026-11-28, user: "the scroll is always clipping out, not taking the split screen into account") the scroll (piece 5,
        // DrawMakimono) sits by the health ring on the left. Its body grows with the scroll stock, and once that draw call's
        // middle passed 40% of the width it was taken for a centre piece: centre pieces stay put in split screen while the
        // ring moved a quarter inwards, so the scroll was left behind outside the half. It is always a left piece now, and so
        // is its pop-out (a Vanish from the scroll).
        if (piece == 5 || ((piece == 12 || piece == 13) && ps2xCoopVanishFromScroll()))
            return 0;
        // (co-op 2026-11-27: a Vanish from the scroll - its pop-out - goes with the scroll's side cluster, so player 2's
        // plays bottom right by their scroll; other Vanish pieces keep their own middle as before)
        if (piece == 11 || ((piece == 12 || piece == 13) && !ps2xCoopVanishFromScroll()))
            return 3;
        const float centre = (x0 + x1) * 0.5f;
        return centre < kHud2DWidth * 0.4f ? 0 : centre > kHud2DWidth * 0.6f ? 2 : 1;
    }
}

bool ps2xSplitPassB(); // ps2_coop.cpp
bool ps2xSplitViewP2(); // ps2_coop.cpp
bool ps2xSplitHorizontal(); // ps2_coop.cpp
namespace
{
    // the HUD's side clusters, measured over the last frame (split screen side swap)
    // (2026-11-27: per half - [0] pass A / whole screen, [1] pass B: the two players' HUDs differ now (one has the
    // ninjutsu box, the other not), and one set of extents measured over both made player 2's pieces jump and clip)
    float g_leftClusterEnd[2] = {160.0f, 160.0f}, g_rightClusterStart[2] = {640.0f, 640.0f};
    float g_leftClusterEndNext[2] = {-1e9f, -1e9f}, g_rightClusterStartNext[2] = {1e9f, 1e9f};
    // LOCAL PATCH (co-op HUD, user 2026-11-27: player 2's scrolls clipped at the edge): where the left cluster starts, so
    // player 2's mirrored cluster keeps the same gap from its half's right edge as player 1's has from the left edge
    float g_leftClusterStart[2] = {0.0f, 0.0f}, g_leftClusterStartNext[2] = {1e9f, 1e9f};
    double g_clusterFrameTime = 0.0;
    // once per frame (a new frame = more than 8 ms since the last piece): last frame's extents become current
    void ps2xHudClusterFrame()
    {
        const double now = ps2x::gameSeconds(); // (netplay M2)
        if (now - g_clusterFrameTime > 0.008)
        {
            // (2026-11-27, user: "the scrolls keep popping in and out ... changing depending where I walk") the widest
            // extents seen so far, not last frame's: the cluster's width changed whenever a piece came or went (the
            // ninjutsu box sliding, a scroll added) and player 2's whole left cluster slid with it. The HUD's layout is the
            // same all game, so once seen whole it stays put.
            static bool s_seen[2] = {false, false};
            for (int h = 0; h < 2; ++h)
            {
                if (g_leftClusterEndNext[h] > -1e8f)
                {
                    g_leftClusterEnd[h] = s_seen[h] ? std::max(g_leftClusterEnd[h], g_leftClusterEndNext[h]) : g_leftClusterEndNext[h];
                    s_seen[h] = true;
                }
                if (g_leftClusterStartNext[h] < 1e8f)
                    g_leftClusterStart[h] = std::max(0.0f, std::min(g_leftClusterStart[h] > 0.0f ? g_leftClusterStart[h] : 1e9f, g_leftClusterStartNext[h]));
                g_leftClusterStartNext[h] = 1e9f;
                if (g_rightClusterStartNext[h] < 1e8f)
                    g_rightClusterStart[h] = std::min(g_rightClusterStart[h], g_rightClusterStartNext[h]);
                g_leftClusterEndNext[h] = -1e9f;
                g_rightClusterStartNext[h] = 1e9f;
            }
        }
        g_clusterFrameTime = now;
    }
    bool g_hud2dTailLeave = false; // a HUD Draw tail-jumped into a 2D draw: stop at its Restore
}
extern int g_splitHudDraws;
// LOCAL PATCH (co-op, user: "we don't need teleporting in boss arenas"): a boss fight is on while the boss bar (HUD
// pieces 7-10: DrawGauge, DrawBossGauge, DrawDecGauge, DrawBossGauge02) has been drawn in the last 2 seconds.
static std::atomic<int64_t> s_bossBarAt{-100000};
// when a HUD piece last started drawing (a stack older than a frame is left over, not a piece drawing now)
static int64_t g_hud2dLastEnterMs = 0;
bool ps2xBossFightActive() { return ps2xNowMs() - s_bossBarAt.load(std::memory_order_relaxed) < 2000; }
void ps2xHud2DEnter(int piece)
{
    if (piece == 1)
        ++g_splitHudDraws;
    if (piece >= 7 && piece <= 10)
        s_bossBarAt.store(ps2xNowMs(), std::memory_order_relaxed);
    if (g_hud2dStack.size() >= 8u) // safety: a HUD Draw that left another way must not leave the HUD on for good
        g_hud2dStack.clear();
    // (2026-11-28, user: player 1's scroll flickered; the stage-clear KILL read "7%9") a HUD Draw that returned early
    // without its Leave (co-op: the other player's scroll pop-out) left its piece on the stack, so every 2D shape after
    // it - the scroll, the results screen's digits - was laid out as that piece. The stack never outlives a frame now:
    // a new frame (more than 8 ms since the last HUD piece) starts it empty.
    {
        const int64_t now = ps2xNowMs();
        if (now - g_hud2dLastEnterMs > 8)
            g_hud2dStack.clear();
        g_hud2dLastEnterMs = now;
    }
    g_hud2dStack.push_back(piece);
}
void ps2xHud2DLeave()
{
    if (!g_hud2dStack.empty())
        g_hud2dStack.pop_back();
}
void ps2xHud2DTailLeave() { g_hud2dTailLeave = true; }

void ps2xHud2DSqueeze(uint8_t *rdram, uint32_t verts, uint32_t count, uint32_t count2, uint32_t stride, uint32_t raSlot)
{
    g_hud2dSaved.clear();
    static const bool s_traceAll = std::getenv("PS2X_HUD2D_TRACE") && std::getenv("PS2X_HUD2D_TRACE")[0] == '2';
    if ((g_hud2dStack.empty() && !s_traceAll) || !verts || count == 0u || count > 4096u)
        return;
    auto rdf = [rdram](uint32_t a) { float v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4u); return v; };
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < count; ++i)
    {
        const float x = rdf(verts + i * stride), y = rdf(verts + i * stride + 4u);
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    const int piece = g_hud2dStack.empty() ? -1 : g_hud2dStack.back();
    const int anchor = ps2xHud2DAnchor(piece, x0, x1);
    static const bool s_trace = std::getenv("PS2X_HUD2D_TRACE") != nullptr;
    if (s_trace)
    {
        static uint32_t s_lines = 0;
        const bool corner = ps2xEnvOn_PS2X_HUD2D_CORNER() && x0 > 480.0f && y1 < 100.0f;
        if (s_lines < 4000u && (!ps2xEnvOn_PS2X_HUD2D_CORNER() || corner))
        {
            ++s_lines;
            uint32_t ra = 0;
            std::memcpy(&ra, rdram + (raSlot & 0x01FFFFFFu), 4u);
            std::fprintf(stderr, "[hud2d] piece=%d anchor=%d depth=%zu n=%u/%u stride=%u x %.1f..%.1f y %.1f..%.1f ra=%08x\n",
                         piece, anchor, g_hud2dStack.size(), count, count2, stride, x0, x1, y0, y1, ra);
        }
        return;
    }
    if (g_hud2dStack.empty())
        return;
    if (ps2xNowMs() - g_hud2dLastEnterMs > 50) // (left over from an earlier frame: not a HUD piece)
    {
        g_hud2dStack.clear();
        return;
    }
    static uint64_t s_version = ~0ull;
    static bool s_on = true;
    if (const uint64_t v = ps2x::settings::version(); v != s_version)
    {
        s_version = v;
        const char *forced = std::getenv("PS2X_HUD_SHAPE"); // test hook: round | stretched
        s_on = forced ? std::string(forced) != "stretched" : ps2x::settings::get("video", "hud_shape") != "stretched";
    }
    // LOCAL PATCH (split screen, ps2_coop.cpp): each half of the screen shows the middle half of its picture, so the HUD
    // pieces that keep to a side move a quarter of the width inwards (left ones right, right ones left).
    // (hosting online, ps2_netplay_game.cpp ps2xNetOnlineView: each player's picture is shown whole, in its own window:
    // the HUD keeps its normal one-player layout)
    extern bool ps2xNetWholeViews();
    const bool split = ps2xSplitActive() && !ps2xNetWholeViews();
    const float kw = ps2xWidescreenFactor();
    // (anchor -1, the boss bar: not squeezed, only moved into its player's half when the screen is split)
    const float k = s_on && anchor >= 0 && kw > 0.0f && kw < 0.999f ? kw : 1.0f;
    if ((k >= 0.999f && !split) || !(x1 >= x0) || x1 - x0 > kHud2DWidth * 0.9f)
        return;
    const float centre = (x0 + x1) * 0.5f; // only used by the world-anchored pieces (anchor 3)
    const bool passB = split && ps2xSplitViewP2(); // player 2's view (pass B, or a steady-mode frame)
    const int ci = passB ? 1 : 0; // this half's cluster extents
    const bool horizontal = split && ps2xSplitHorizontal();
    extern bool ps2xSplitZoom();
    const bool zoom = ps2xSplitZoom();
    const float centreY = (y0 + y1) * 0.5f;
    const int vAnchor = centreY < kHud2DHeight * 0.4f ? 0 : centreY > kHud2DHeight * 0.6f ? 2 : 1;
    float leftEnd = -1e9f, rightStart = 1e9f;
    ps2xHudClusterFrame();
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t a = (verts + i * stride) & 0x01FFFFFFu;
        uint32_t bits;
        std::memcpy(&bits, rdram + a, 4u);
        float x;
        std::memcpy(&x, &bits, 4u);
        g_hud2dSaved.push_back({a, bits});
        const float nx = anchor == 0   ? x * k
                         : anchor == 2 ? kHud2DWidth - (kHud2DWidth - x) * k
                         : anchor == 3 ? centre + (x - centre) * k
                                       : kHud2DWidth * 0.5f + (x - kHud2DWidth * 0.5f) * k;
        // Pass A (player 1, left half): the side pieces move a quarter inwards. Pass B (player 2, right half): the sides
        // swap so player 2's HUD sits bottom right: the left cluster (health ring, scroll) ends at the half's right
        // edge, the right cluster (kunai) starts at its left edge. The clusters' extents come from the last frame.
        // (2026-11-28, user with a screenshot: "why is player 2's UI all over the place, it needs to be the same - health
        // bottom left, enemies top right") player 2's HUD is laid out exactly like player 1's in its own half: no more
        // mirrored sides. (Mirrored, the scroll to the right of player 2's health ring was pushed off the half's edge.)
        static const bool s_mirrorP2 = std::getenv("PS2X_SPLIT_HUD_MIRROR") != nullptr; // the old mirrored layout
        float sx = nx;
        if (split && horizontal)
        {
            // top / bottom: x stays; y moves a quarter inwards below
            if (passB && s_mirrorP2)
                sx = anchor == 0 ? nx + (kHud2DWidth - g_leftClusterEnd[ci]) : anchor == 2 ? nx - g_rightClusterStart[ci] : nx;
        }
        else if (split && anchor < 0)
        {
            // the boss bar (pieces 7-10, never squeezed): each half shows only the middle half of its picture, so the
            // whole bar is shrunk to half size into it (x 160..480, y towards the top), every part the same way so
            // the portrait, frame, fill and damage segment stay together and keep their shape
            sx = kHud2DWidth * 0.25f + x * 0.5f;
            const uint32_t ya = (verts + i * stride + 4u) & 0x01FFFFFFu;
            uint32_t ybits;
            std::memcpy(&ybits, rdram + ya, 4u);
            g_hud2dSaved.push_back({ya, ybits});
            float y;
            std::memcpy(&y, &ybits, 4u);
            // (2026-11-27, user: the boss bar was hidden at the top - halving its height also halved its distance from
            // the top edge, putting it out of sight): half size, its top kept as low as the game had it, a little lower
            y = y * 0.5f + kHud2DHeight * 0.06f;
            std::memcpy(rdram + ya, &y, 4u);
        }
        else if (split)
        {
            if (!passB || !s_mirrorP2)
                sx = anchor == 0 ? nx + kHud2DWidth * 0.25f : anchor == 2 ? nx - kHud2DWidth * 0.25f : nx;
            else
                sx = anchor == 0 ? nx + (kHud2DWidth * 0.75f - g_leftClusterStart[ci] - g_leftClusterEnd[ci])
                     : anchor == 2 ? nx + (kHud2DWidth * 0.25f - g_rightClusterStart[ci])
                                   : nx;
        }
        // (narrow views: the compositor squeezes each half's picture 2:1, so the HUD is laid out twice as wide here -
        // side pieces from the middle half out to the whole width, world pieces around their own middle)
        if (split && !horizontal && zoom)
            sx = anchor == 3 ? centre + (sx - centre) * 2.0f : (sx - kHud2DWidth * 0.25f) * 2.0f;
        if (split && horizontal && zoom)
        {
            // top / bottom with narrow views: each picture is squeezed 2:1 in height, so the HUD's Y is laid out twice
            // as tall (after the quarter move below for top / bottom pieces); world pieces around their own middle
            const uint32_t ya = (verts + i * stride + 4u) & 0x01FFFFFFu;
            uint32_t ybits;
            std::memcpy(&ybits, rdram + ya, 4u);
            g_hud2dSaved.push_back({ya, ybits});
            float y;
            std::memcpy(&y, &ybits, 4u);
            if (anchor != 3 && vAnchor != 1)
                y += vAnchor == 0 ? kHud2DHeight * 0.25f : -kHud2DHeight * 0.25f;
            y = anchor == 3 ? centreY + (y - centreY) * 2.0f : (y - kHud2DHeight * 0.25f) * 2.0f;
            std::memcpy(rdram + ya, &y, 4u);
        }
        // (the scroll's short-lived pop-out effects, pieces 12 / 13, are not measured: the cluster must not move while
        // they play)
        if (anchor == 0 && piece != 12 && piece != 13)
        {
            leftEnd = std::max(leftEnd, nx);
            g_leftClusterStartNext[ci] = std::min(g_leftClusterStartNext[ci], nx);
        }
        else if (anchor == 2 && piece != 12 && piece != 13)
            rightStart = std::min(rightStart, nx);
        std::memcpy(rdram + a, &sx, 4u);
        if (split && horizontal && !zoom && vAnchor != 1 && anchor != 3)
        {
            // the piece's Y (the float after X): top pieces a quarter down, bottom pieces a quarter up
            const uint32_t ya = (verts + i * stride + 4u) & 0x01FFFFFFu;
            uint32_t ybits;
            std::memcpy(&ybits, rdram + ya, 4u);
            g_hud2dSaved.push_back({ya, ybits});
            float y;
            std::memcpy(&y, &ybits, 4u);
            y += vAnchor == 0 ? kHud2DHeight * 0.25f : -kHud2DHeight * 0.25f;
            std::memcpy(rdram + ya, &y, 4u);
        }
    }
    if (leftEnd > -1e8f)
        g_leftClusterEndNext[ci] = std::max(g_leftClusterEndNext[ci], leftEnd);
    if (rightStart < 1e8f)
        g_rightClusterStartNext[ci] = std::min(g_rightClusterStartNext[ci], rightStart);
}

void ps2xHud2DRestore(uint8_t *rdram)
{
    for (const HudSaved &s : g_hud2dSaved)
        std::memcpy(rdram + s.addr, &s.bits, 4u);
    g_hud2dSaved.clear();
    if (g_hud2dTailLeave)
    {
        g_hud2dTailLeave = false;
        ps2xHud2DLeave();
    }
}

// LOCAL PATCH (netplay resync / join, 2026-12-05): these timers travel with a netplay save state (runtime/ps2_netstate.h)
PS2X_NETSTATE(g_ps2PlayHeartbeat);
PS2X_NETSTATE(s_keepBarsAt);
PS2X_NETSTATE(s_tateBarsAt);
PS2X_NETSTATE(s_bossBarAt);
PS2X_NETSTATE(g_hud2dLastEnterMs);
PS2X_NETSTATE(g_fovScreen);
PS2X_NETSTATE(g_fovOriginal);
PS2X_NETSTATE(g_fovWritten);
PS2X_NETSTATE(g_hud2dTailLeave);
PS2X_NETSTATE_VECTOR(g_hud2dStack);
