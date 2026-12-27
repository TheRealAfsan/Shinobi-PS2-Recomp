#include <unordered_set>
#include <unordered_map>
// LOCAL PATCH (2-player split-screen co-op; plan: shinobi_port/reference/coop_plan.md).
//
// Split screen test (PS2X_SPLIT_TEST=1, runner_patches.py section 19): the game draws a frame by filling a list of draw
// entries (MlTaskSystem::ExecDraw) and then rendering that list once with one screen and one camera (RootMain ->
// HyEnv::Render). Here the render runs twice: the HyScreen is set to the left half (clip x 0..320, 3D centre x 160)
// for the first pass and to the right half (320..640, centre 480) for the second, then put back. Both halves keep the
// widescreen scale: a half of a 16:9 picture has the same pixel shape as the whole. Game logic runs once.
#include <algorithm>
#include "runtime/ps2_settings.h"
#include "runtime/ps2_netplay_mode.h"
#include "runtime/ps2_netstate.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <functional>
#include <array>
#include <map>
#include <utility>
#include <vector>
#include <string>
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_COOP_P2() { static const bool on = std::getenv("PS2X_COOP_P2") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_COOP_LOG() { static const bool on = std::getenv("PS2X_COOP_LOG") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_MODEL_LOG() { static const bool on = std::getenv("PS2X_MODEL_LOG") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_COOP_SHARED_MODEL() { static const bool on = std::getenv("PS2X_COOP_SHARED_MODEL") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_SPLIT_NO_INFO() { static const bool on = std::getenv("PS2X_SPLIT_NO_INFO") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_SPLIT_KICKLOG() { static const bool on = std::getenv("PS2X_SPLIT_KICKLOG") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_SPLIT_COUNT() { static const bool on = std::getenv("PS2X_SPLIT_COUNT") != nullptr; return on; }
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_SPLIT_ENVLOG() { static const bool on = std::getenv("PS2X_SPLIT_ENVLOG") != nullptr; return on; }

namespace
{
    int g_splitPass = 0;          // 0: first (left) render, 1: second (right)
    uint32_t g_splitScreen = 0;   // the HyScreen changed for the passes
    uint8_t g_splitSaved[0x48];   // its +0x10 .. +0x58, put back after the second pass

    // Co-op on: [coop] enabled (Mod Menu > Co-op), or the test switches PS2X_SPLIT_TEST=1 / PS2X_COOP_P2.
    bool coopSetting()
    {
        static uint64_t s_version = ~0ull;
        static bool s_on = false;
        const uint64_t v = ps2x::settings::version();
        if (v != s_version)
        {
            s_version = v;
            const char *forced = std::getenv("PS2X_COOP"); // tests: 0 / 1 overrides [coop] enabled
            s_on = forced ? forced[0] == '1' : ps2x::settings::getBool("coop", "enabled");
        }
        return s_on;
    }
    bool splitTest()
    {
        static const bool s_env = []()
        {
            const char *e = std::getenv("PS2X_SPLIT_TEST");
            return e && e[0] == '1';
        }();
        return s_env || coopSetting();
    }

    void wrf(uint8_t *rdram, uint32_t a, float v) { std::memcpy(rdram + (a & 0x01FFFFFFu), &v, 4u); }
    float rdf(const uint8_t *rdram, uint32_t a)
    {
        float v;
        std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4u);
        return v;
    }
}

// RootMain, after GetGameScreen: the screen about to be set for this render pass.
void ps2xSplitScreenSet(uint8_t *rdram, uint32_t screen, uint32_t env, uint32_t gp)
{
    {
        static int s_envLog = 0, s_envCalls = 0;
        if (ps2xEnvOn_PS2X_SPLIT_ENVLOG() && s_envLog < 12 && (++s_envCalls % 600) == 0)
        {
            ++s_envLog;
            auto rd = [rdram](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFCu), 4u); return v; };
            const uint32_t cur = rd(gp - 0x6EB4u), sys = rd(gp - 0x6EACu);
            std::fprintf(stderr, "[split-env] RootMain env 0x%08x (entries %u) | HyEnvGet 0x%08x | EndFrame env 0x%08x (entries %u)\n",
                         env, env ? rd(env + 0x174u) : 0u, cur, sys, sys ? rd(sys + 0x174u) : 0u);
        }
    }
    // (second try) only remember the game screen: the halves are now set before each ExecDraw pass
    if (splitTest() && screen)
        g_splitScreen = screen;
    extern uint32_t g_splitGp;
    g_splitGp = gp;
    extern uint8_t *g_coopRdram;
    g_coopRdram = rdram;
}

// RootMain, after HyEnv::Render: (first try, rendering the deferred list twice) no longer used.
bool ps2xSplitScreenAgain(uint8_t *)
{
    return false;
}

namespace
{
    bool g_drawApplied = false; // this pass's half has been set (the screen setup ran)
}

// RootMain, before MlTaskSystem::ExecDraw: the HyScreen to run the game's screen setup on for this pass (set to its
// half), or 0 when it is already set (or the test is off).
uint32_t ps2xSplitDrawScreen(uint8_t *rdram)
{
    if (!splitTest() || !g_splitScreen || g_drawApplied)
        return 0;
    // The game screen's setup runs once at the start of the pass (the halves themselves are applied to every screen
    // set up during the pass: ps2xSplitScreenEnter / Leave below).
    g_drawApplied = true;
    (void)rdram;
    return g_splitScreen;
}

// RootMain, after MlTaskSystem::ExecDraw: true = draw again (the right half).
int g_splitHudDraws = 0; // (debug) HUD draws counted by ps2_hud_mod.cpp ps2xHud2DEnter
bool ps2xSplitDrawAgain(uint8_t *rdram)
{
    {
        static int s_calls = 0, s_lines = 0;
        if (ps2xEnvOn_PS2X_SPLIT_COUNT() && (++s_calls % 600) == 0 && s_lines < 20)
        {
            ++s_lines;
            std::fprintf(stderr, "[split-count] after-draw calls %d, pass now %d, HUD draws so far %d\n", s_calls, g_splitPass,
                         g_splitHudDraws);
        }
    }
    if (!splitTest() || !g_splitScreen || !g_drawApplied)
        return false;
    g_drawApplied = false;
    if (g_splitPass == 0)
    {
        g_splitPass = 1;
        return true;
    }
    g_splitPass = 0;
    (void)rdram;
    return false;
}

// HyScreen::_settingToEnvironment, at its start (ps2_hud_mod.cpp ps2xScreenTrace hook) and after the projection is
// built (ps2xFovRestore hook): during a split draw pass, whichever screen is applied (the game screen, the stage's own)
// is turned into this pass's half for the call - clip left / right (+0x10 / +0x18) and 3D centre x (+0x20) - and put
// back right after, so no screen keeps the change.
namespace
{
    uint32_t g_enterScreen = 0;
    float g_enterSaved[3];
}
void ps2xSplitScreenEnter(uint8_t *rdram, uint32_t screen)
{
    // (superseded by the GS markers below: kept off)
    if (true || !splitTest() || !g_drawApplied || !screen || g_enterScreen)
        return;
    const uint32_t p = screen & 0x01FFFFFFu;
    const float x0 = rdf(rdram, p + 0x10u), x1 = rdf(rdram, p + 0x18u), cx = rdf(rdram, p + 0x20u);
    g_enterSaved[0] = x0, g_enterSaved[1] = x1, g_enterSaved[2] = cx;
    g_enterScreen = screen;
    const float half = (x1 - x0) * 0.5f;
    const float left = g_splitPass == 0 ? x0 : x0 + half;
    wrf(rdram, p + 0x10u, left);
    wrf(rdram, p + 0x18u, left + half);
    wrf(rdram, p + 0x20u, cx + (g_splitPass == 0 ? -half * 0.5f : half * 0.5f));
    static int s_logged = 0;
    if (s_logged < 8)
    {
        ++s_logged;
        std::fprintf(stderr, "[split] pass %d screen 0x%08x: clip %.0f..%.0f, centre %.0f\n", g_splitPass, screen, left,
                     left + half, rdf(rdram, p + 0x20u));
    }
}
void ps2xSplitScreenLeave(uint8_t *rdram, uint32_t screen)
{
    if (!g_enterScreen || screen != g_enterScreen)
        return;
    const uint32_t p = screen & 0x01FFFFFFu;
    wrf(rdram, p + 0x10u, g_enterSaved[0]);
    wrf(rdram, p + 0x18u, g_enterSaved[1]);
    wrf(rdram, p + 0x20u, g_enterSaved[2]);
    g_enterScreen = 0;
}

// The IMAX mod's whole-screen clip (runner _settingToEnvironment): during a split pass, only this pass's half of the
// width. true when it changed them.
bool ps2xSplitClipX(float &x0, float &x1)
{
    if (!splitTest() || !g_enterScreen)
        return false;
    const float full0 = g_enterSaved[0], full1 = g_enterSaved[1], half = (full1 - full0) * 0.5f;
    x0 = g_splitPass == 0 ? full0 : full0 + half;
    x1 = x0 + half - 1.0f;
    return true;
}

// ---- Split screen, marker version (runner_patches.py section 20; gs_frontend.cpp turns the markers into the halves).
namespace
{
    bool g_markSent = false;   // this pass's marker is in the GS stream
    bool g_endPending = false; // the end marker has been sent for this frame
}

// Before MlTaskSystem::ExecDraw: the LABEL marker value for this pass ('SPLT' << 32 | pass), or 0 when it is sent.
void ps2xSplitStageCamera(uint8_t *rdram, bool on);
uint64_t ps2xSplitDrawMarker(uint8_t *rdram)
{
    if (true || !splitTest() || g_markSent) // (superseded by the two-frame version below: kept off)
        return 0;
    g_markSent = true;
    static int s_logged = 0;
    if (s_logged < 6)
    {
        ++s_logged;
        std::fprintf(stderr, "[split] marker for pass %d sent\n", g_splitPass);
    }
    return (0x53504C54ull << 32) | static_cast<uint64_t>(g_splitPass);
}

// After MlTaskSystem::ExecDraw: 1 = draw the second pass, 2 = send the end marker (then come back here), 0 = go on.
int ps2xSplitDrawAfter(uint8_t *rdram)
{
    if (true || !splitTest()) // (superseded by the two-frame version below: kept off)
        return 0;
    if (g_endPending)
    {
        g_endPending = false;
        g_splitPass = 0;
        return 0;
    }
    if (!g_markSent)
        return 0;
    g_markSent = false;
    if (g_splitPass == 0)
    {
        g_splitPass = 1;
        return 1;
    }
    g_endPending = true;
    return 2;
}
// ---- Split screen, two-frame version (runner_patches.py section 21). The GS stream of one frame cannot be split by pass
// (the game sorts every packet into its draw-order lists, so both passes' copies of an object end up side by side). So
// each displayed frame is now TWO whole game frames: pass A (game logic + draw, player 1's view) and pass B (draw only,
// player 2's view), each sent to the GS on its own by the game's own HySystemBeginFrame. Right after each is sent, a
// marker on the VIF1 queue takes the PCSX2 renderer's picture of it (gs_pcsx2.cpp splitCapture): the picture of A is
// kept, the picture of B is joined with it - the middle half of A on the left, the middle half of B on the right - and
// that is the frame shown. The game shows one display buffer and waits for one vsync per displayed frame (pass B only).
namespace ps2x::pcsx2gs
{
    void splitCapture(uint8_t tag);
}
namespace
{
    int g_framePass = 0; // 0: pass A (game logic + draw), 1: pass B (draw only)
}

bool ps2xInGameplay();
namespace
{
    bool g_splitOn = false;    // this frame is split (any mode below but 0)
    // This frame's mode: 0 whole screen, 1 two passes (pass A = player 1's view, pass B = player 2's: both halves new
    // each frame), 2 / 3 one pass with player 1's / player 2's view (steady mode: the halves take turns, so a frame costs
    // what one view costs and the game always keeps its full speed). Decided at each frame's StartDraw.
    int g_mode = 0;
    int g_pictureDueMode = 0; // the mode of the frame whose picture the next StartDraw sends
}
bool ps2xSplitPassA() { return splitTest() && g_framePass == 0 && g_mode == 1; }
bool ps2xSplitPassB() { return splitTest() && g_framePass == 1; }
// this frame's game pass (logic) while split, in any mode
bool ps2xSplitFrameA() { return splitTest() && g_framePass == 0 && g_mode != 0; }
// the pass being drawn shows player 2's view
bool ps2xSplitViewP2() { return splitTest() && ((g_mode == 1 && g_framePass == 1) || (g_mode == 3 && g_framePass == 0)); }

// LOCAL PATCH (online speed, 2026-12-05; EeScheduler.cpp pollGsFinishIrq): player 2's lists (pass B's, sent by the next
// pass A's StartDraw) get their FINISH at the end of that pass A instead of the vblank end. g_ps2xNetPreKick: a split
// pass B ended (its lists are the next StartDraw's); g_ps2xNetDeferPending / Q: armed when they were sent (Q = jobs then).
uint64_t g_ps2xNetPreKick = 0;
uint64_t g_ps2xNetDeferQ = 0;
uint32_t g_ps2xNetDeferPending = 0;
PS2X_NETSTATE(g_ps2xNetPreKick);
PS2X_NETSTATE(g_ps2xNetDeferQ);
PS2X_NETSTATE(g_ps2xNetDeferPending);

// ps2_main, after GameSystem::Render: true = run the frame again as pass B (from GameSystem::StartDraw).
// Split only while the players are really playing (ps2_hud_mod.cpp heartbeat: stops on the title, in menus, the pause
// menu, cutscenes and stage loads); everywhere else the game is shown whole, as normal.
bool ps2xSplitLoopAgain()
{
    if (!splitTest())
        return false;
    if (g_framePass == 0)
    {
        if (g_mode != 1) // whole screen or one view this frame (decided at its StartDraw, ps2xSplitAfterKick)
        {
            g_pictureDueMode = g_mode;
            return false;
        }
        // (online) before pass B's StartDraw checks it: the FINISH of player 2's lists (EeScheduler.cpp)
        extern void ps2xNetP2FinishNow();
        ps2xNetP2FinishNow();
        g_framePass = 1;
        return true;
    }
    g_framePass = 0;
    g_pictureDueMode = 1;
    {
        // (online, EeScheduler pollGsFinishIrq) the drawing jobs before pass B's lists, which the next StartDraw sends
        extern int ps2xLockstepLocalPort();
        extern uint64_t ps2xVif1QueuedNow();
        if (ps2xLockstepLocalPort() >= 0)
            g_ps2xNetPreKick = ps2xVif1QueuedNow();
    }
    return false;
}

// ps2_main, after GameSystem::StartDraw: its HySystemBeginFrame has just sent the previous pass to the GS. The marker
// takes its picture: tag 1 = pass A (sent at the start of pass B), 2 = pass B (sent at the start of the next pass A).
// LOCAL PATCH (netplay lockstep perf, 2026-12-04): both PCs run both passes (their game memory must stay the same), but
// each shows only its own player's view. Every pass start puts a marker in the VIF1 queue saying whose view the drawing
// queued from here on is (0 whole, 1 player 1's, 2 player 2's: a pass's lists go out at the next StartDraw, before the
// next marker); the VIF1 thread skips the VU1 programs of the view this PC does not show (ps2_runtime.cpp).
extern std::atomic<int> g_ps2xVif1ContentView;
static std::function<void()> ps2xWithContentView(std::function<void()> f, int view)
{
    extern int ps2xLockstepLocalPort();
    if (ps2xLockstepLocalPort() < 0)
        return f;
    return [f = std::move(f), view]() {
        if (f)
            f();
        g_ps2xVif1ContentView.store(view, std::memory_order_relaxed);
    };
}
static int ps2xPassViewNow()
{
    if (g_framePass == 1)
        return 2;
    return g_mode == 0 ? 0 : g_mode == 3 ? 2 : 1;
}

std::function<void()> ps2xSplitAfterKick()
{
    if (!splitTest())
        return ps2xWithContentView({}, 0);
    uint8_t tag = 1u; // pass B starting: the picture of this frame's pass A (player 1's half)
    if (g_framePass == 0)
    {
        // the picture of the frame just sent: 2 = its pass B (join both), 4 / 5 = its only view (player 1 / player 2)
        const int due = g_pictureDueMode;
        g_pictureDueMode = 0;
        tag = due == 1 ? 2u : due == 2 ? 4u : due == 3 ? 5u : 0u;
        extern int ps2xSplitDecideMode();
        g_mode = ps2xSplitDecideMode();
        g_splitOn = g_mode != 0;
        if (!tag)
            return ps2xWithContentView({}, ps2xPassViewNow()); // the last frame was whole: the ordinary picture
    }
    {
        // (debug) PS2X_NET_FINISH_TRACE=1: the order of pass starts and vblanks, with job counts (EeScheduler too)
        static const bool s_trace = std::getenv("PS2X_NET_FINISH_TRACE") != nullptr;
        extern uint64_t ps2xVif1QueuedNow();
        extern void ps2xNetFinishTrace(const char *what, uint64_t a, uint64_t b);
        if (s_trace)
            ps2xNetFinishTrace(tag == 1u ? "pass B start (sent pass A lists)" : "pass A start (sent pass B lists)",
                               ps2xVif1QueuedNow(), g_ps2xNetPreKick);
    }
    // (online) pass B's lists (player 2's view) were just sent: their FINISH at the end of this pass A
    {
        extern bool ps2xNetP2FinishOn();
        extern uint64_t ps2xVif1QueuedNow();
        if (tag == 2u && g_ps2xNetPreKick != 0u && ps2xNetP2FinishOn())
        {
            g_ps2xNetDeferQ = ps2xVif1QueuedNow();
            g_ps2xNetDeferPending = 1u;
        }
        g_ps2xNetPreKick = 0u;
    }
    static int s_logged = 0;
    if (s_logged < 4)
    {
        ++s_logged;
        std::fprintf(stderr, "[split] frame pass %c: picture of pass %c queued\n", g_framePass ? 'B' : 'A', tag == 1 ? 'A' : 'B');
    }
    {
        extern std::atomic<uint32_t> g_ps2xDmaKicks;
        static uint32_t s_last = 0, s_n = 0, s_sum[6] = {};
        const uint32_t now = g_ps2xDmaKicks.load();
        s_sum[tag] += now - s_last;
        if (ps2xEnvOn_PS2X_SPLIT_KICKLOG() && ++s_n % 300u == 0u)
        {
            std::fprintf(stderr, "[split-kick] last 300 markers: kicks before pass-A pictures %u, before pass-B pictures %u (of 150 each)\n", s_sum[1], s_sum[2]);
            s_sum[1] = s_sum[2] = 0;
        }
        s_last = now;
    }
    { void ps2xSplitPrintDraws(); ps2xSplitPrintDraws(); }
    return ps2xWithContentView([tag]() { ps2x::pcsx2gs::splitCapture(tag); }, ps2xPassViewNow());
}

// ---- Pass B's camera. The stage is drawn during ExecDraw with the view the previous HyEnv::Render left; so the camera
// given to pass A's Render is the one pass B draws with (and pass B's Render, with the normal camera, sets up the next
// pass A). RootMain after GetGameCamera: in pass A, the camera is turned into player 2's for the Render, and put back
// after it (ps2xSplitCameraRestore). For now player 2's camera = player 1's swung round the target by
// PS2X_SPLIT_CAM_TURN degrees (default 180), to prove the halves can differ.
namespace
{
    uint32_t g_camSaved = 0;
    float g_camPos[4];
}
void ps2xSplitCamera(uint8_t *rdram, uint32_t camera)
{
    if (true || !ps2xSplitPassA() || !camera || g_camSaved) // the RootMain camera is the 2D (HUD) one: not used
        return;
    static const float turn = []() {
        const char *e = std::getenv("PS2X_SPLIT_CAM_TURN");
        return (e ? static_cast<float>(std::atof(e)) : 180.0f) * 3.14159265f / 180.0f;
    }();
    const uint32_t p = camera & 0x01FFFFFFu;
    for (int i = 0; i < 4; ++i)
        g_camPos[i] = rdf(rdram, p + 0x60u + 4u * i);
    g_camSaved = camera;
    const float tx = rdf(rdram, p + 0x70u), tz = rdf(rdram, p + 0x78u);
    const float dx = g_camPos[0] - tx, dz = g_camPos[2] - tz;
    const float c = std::cos(turn), s = std::sin(turn);
    wrf(rdram, p + 0x60u, tx + dx * c - dz * s);
    wrf(rdram, p + 0x68u, tz + dx * s + dz * c);
    const uint32_t dirty = 1u;
    std::memcpy(rdram + p + 0x10u, &dirty, 4u);
    static int s_logged = 0;
    if (s_logged < 6 && (s_logged++, true))
        std::fprintf(stderr, "[split-cam] camera 0x%08x eye %.1f %.1f %.1f target %.1f %.1f %.1f -> eye x %.1f z %.1f\n", camera, g_camPos[0], g_camPos[1], g_camPos[2], tx, rdf(rdram, p + 0x74u), tz, rdf(rdram, p + 0x60u), rdf(rdram, p + 0x68u));
}
void ps2xSplitCameraRestore(uint8_t *rdram)
{
    if (!g_camSaved)
        return;
    const uint32_t p = g_camSaved & 0x01FFFFFFu;
    for (int i = 0; i < 4; ++i)
        wrf(rdram, p + 0x60u + 4u * i, g_camPos[i]);
    const uint32_t dirty = 1u;
    std::memcpy(rdram + p + 0x10u, &dirty, 4u);
    g_camSaved = 0;
}

// (debug, PS2X_SPLIT_CAMLOG) the env and camera a Ninja model draw uses.
void ps2xSplitCamLog(uint8_t *rdram, uint32_t env)
{
    static const bool on = std::getenv("PS2X_SPLIT_CAMLOG") != nullptr;
    static int s_lines = 0, s_calls = 0;
    if (!on || s_lines >= 30 || (++s_calls % 997) != 0)
        return;
    ++s_lines;
    uint32_t cam = 0;
    std::memcpy(&cam, rdram + ((env + 0x24u) & 0x01FFFFFCu), 4u);
    const uint32_t p = cam & 0x01FFFFFFu;
    std::fprintf(stderr, "[split-camlog] pass %c env 0x%08x camera 0x%08x eye %.1f %.1f %.1f target %.1f %.1f %.1f\n",
                 ps2xSplitPassB() ? 'B' : 'A', env, cam, cam ? rdf(rdram, p + 0x60u) : 0.f, cam ? rdf(rdram, p + 0x64u) : 0.f,
                 cam ? rdf(rdram, p + 0x68u) : 0.f, cam ? rdf(rdram, p + 0x70u) : 0.f, cam ? rdf(rdram, p + 0x74u) : 0.f,
                 cam ? rdf(rdram, p + 0x78u) : 0.f);
}

// Pass B's view: the stage is drawn with StageCntl's HyCamera (GameSystem $gp-0x6F7C -> +0xA8C StageCntl -> +0xEC), whose
// look-at CamMngStatus::Flush sets during ExecMain (skipped in pass B). Before pass B's ExecDraw its eye is turned into
// player 2's view, and put back after it (both set the camera's "matrix out of date" flag +0x10).
uint32_t g_splitGp = 0;
namespace
{
    uint32_t g_stageCamSaved = 0;
    float g_stageCamEye[4];
    float g_stageCamTarget[3];
    bool g_stageCamTargetSaved = false;
    uint8_t g_passBSavedHy[0xA0];
    bool g_passBHySaved = false;
    uint32_t rdu(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & 0x01FFFFFCu), 4u);
        return v;
    }
}
// Player 2's own camera: a follow camera round player 2 with the feel of player 1's (its distance, height and look
// point above the player are taken from player 1's camera every frame) but its own turn (yaw): player 2's camera
// stick / mouse turns it (ps2_pad.cpp port 1), and while player 2 runs without touching it, it eases round behind them.
std::atomic<int> g_coopP2CamX{128}, g_coopP2CamY{128};
namespace
{
    bool g_p2CamInit = false;
    float g_p2Yaw = 0.0f;
    float g_p2LastPos[3];
}
void ps2xCoopP2CameraReset() { g_p2CamInit = false; }
void ps2xCoopP2Camera(uint8_t *rdram, const float *p1Eye, const float *p1Target, float *eye, float *target)
{
    extern uint32_t g_coopP1, g_coopP2;
    float p1[3], p2[3];
    for (int i = 0; i < 3; ++i)
    {
        p1[i] = rdf(rdram, (g_coopP1 & 0x01FFFFFFu) + 0x3B0u + 4u * i);
        p2[i] = rdf(rdram, (g_coopP2 & 0x01FFFFFFu) + 0x3B0u + 4u * i);
    }
    const float ox = p1Eye[0] - p1Target[0], oz = p1Eye[2] - p1Target[2];
    const float dist = std::sqrt(ox * ox + oz * oz);
    const float height = p1Eye[1] - p1Target[1];
    if (!g_p2CamInit)
    {
        g_p2CamInit = true;
        g_p2Yaw = std::atan2(oz, ox);
        for (int i = 0; i < 3; ++i)
            g_p2LastPos[i] = p2[i];
    }
    const float stick = (static_cast<float>(g_coopP2CamX.load(std::memory_order_relaxed)) - 128.0f) / 127.0f;
    const bool turning = std::fabs(stick) > 0.15f;
    if (turning)
        g_p2Yaw += stick * (2.6f / 60.0f);
    const float mx = p2[0] - g_p2LastPos[0], mz = p2[2] - g_p2LastPos[2];
    for (int i = 0; i < 3; ++i)
        g_p2LastPos[i] = p2[i];
    const float moved = std::sqrt(mx * mx + mz * mz);
    if (!turning && moved > 0.02f && moved < 5.0f)
    {
        // behind the way player 2 runs: the camera on the opposite side of the movement
        const float want = std::atan2(-mz, -mx);
        float diff = want - g_p2Yaw;
        while (diff > 3.14159265f) diff -= 6.2831853f;
        while (diff < -3.14159265f) diff += 6.2831853f;
        g_p2Yaw += diff * 0.02f;
    }
    // the look point keeps player 1's height above its player
    for (int i = 0; i < 3; ++i)
        target[i] = p2[i] + (p1Target[i] - p1[i]) * (i == 1 ? 1.0f : 0.0f);
    target[0] = p2[0];
    target[2] = p2[2];
    eye[0] = target[0] + std::cos(g_p2Yaw) * dist;
    eye[1] = target[1] + height;
    eye[2] = target[2] + std::sin(g_p2Yaw) * dist;
}
bool ps2xCoopP2HyCam(uint8_t *rdram, uint32_t hy, bool put);
uint32_t g_coopP1 = 0; // player 1's CPlayer when player 2 was made
// Both players still alive (a stage change frees them): their CPlayer vtable (+0x30) is still CPlayer's.
bool ps2xCoopPlayersValid(uint8_t *rdram)
{
    extern uint32_t g_coopP2;
    if (!g_coopP1 || !g_coopP2)
        return false;
    return rdu(rdram, g_coopP1 + 0x30u) == 0x00475F90u && rdu(rdram, g_coopP2 + 0x30u) == 0x00475F90u;
}
void ps2xSplitStageCamera(uint8_t *rdram, bool on)
{
    if (!on)
    {
        if (!g_stageCamSaved)
            return;
        const uint32_t p = g_stageCamSaved & 0x01FFFFFFu;
        for (int i = 0; i < 4; ++i)
            wrf(rdram, p + 0x60u + 4u * i, g_stageCamEye[i]);
        if (g_passBHySaved)
            std::memcpy(rdram + p, g_passBSavedHy, sizeof(g_passBSavedHy));
        g_passBHySaved = false;
        if (g_stageCamTargetSaved)
            for (int i = 0; i < 3; ++i)
                wrf(rdram, p + 0x70u + 4u * i, g_stageCamTarget[i]);
        g_stageCamTargetSaved = false;
        const uint32_t dirty = 1u;
        std::memcpy(rdram + p + 0x10u, &dirty, 4u);
        g_stageCamSaved = 0;
        return;
    }
    if (!ps2xSplitViewP2() || !g_splitGp || g_stageCamSaved)
        return;
    const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
    const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
    const uint32_t camera = cntl ? rdu(rdram, cntl + 0xECu) : 0u;
    if (!camera)
        return;
    static const float turn = []() {
        const char *e = std::getenv("PS2X_SPLIT_CAM_TURN");
        return (e ? static_cast<float>(std::atof(e)) : 180.0f) * 3.14159265f / 180.0f;
    }();
    const uint32_t p = camera & 0x01FFFFFFu;
    for (int i = 0; i < 4; ++i)
        g_stageCamEye[i] = rdf(rdram, p + 0x60u + 4u * i);
    g_stageCamSaved = camera;
    const float tx = rdf(rdram, p + 0x70u), tz = rdf(rdram, p + 0x78u);
    // Player 2 there: player 1's camera moved by (player 2 - player 1), eye and target, so it follows player 2 at the
    // same angle. Otherwise (test) player 1's camera swung round the target.
    extern uint32_t g_coopP1, g_coopP2;
    const bool coopPlayers = ps2xCoopPlayersValid(rdram);
    if (coopPlayers && ps2xCoopP2HyCam(rdram, camera, false))
    {
        // player 2's own camera (the game's camera run for player 2, ps2xCoopCamStep): its whole HyCamera state
        std::memcpy(g_passBSavedHy, rdram + p, sizeof(g_passBSavedHy));
        g_passBHySaved = true;
        ps2xCoopP2HyCam(rdram, camera, true);
    }
    else if (!coopPlayers) // (the split test only: in co-op with no state yet, player 1's camera as it is)
    {
        const float dx = g_stageCamEye[0] - tx, dz = g_stageCamEye[2] - tz;
        const float c = std::cos(turn), s = std::sin(turn);
        wrf(rdram, p + 0x60u, tx + dx * c - dz * s);
        wrf(rdram, p + 0x68u, tz + dx * s + dz * c);
    }
    const uint32_t dirty = 1u;
    std::memcpy(rdram + p + 0x10u, &dirty, 4u);
    static int s_logged = 0;
    if (s_logged < 4)
    {
        ++s_logged;
        std::fprintf(stderr, "[split-cam] stage camera 0x%08x eye %.1f %.1f %.1f target %.1f %.1f %.1f\n", camera,
                     g_stageCamEye[0], g_stageCamEye[1], g_stageCamEye[2], tx, rdf(rdram, p + 0x74u), tz);
    }
}

// RootMain before / after ExecDraw (runner_patches.py section 21b): guest calls to make for pass B's camera, one at a
// time (the hook makes the call, then comes back here): before = player 2's eye in, HyCamera::_updateMatrix (0x32cf10),
// StageCntl::CameraInfoUpdate (0x2d26e0, the cached position / target the world is drawn with); after = the same with
// player 1's eye put back. Returns the argument, *fn = the function (0 = nothing more).
namespace
{
    int g_camStep = 0;
    uint32_t g_camCntl = 0;
    bool g_splitRenderedB = false;
}
bool ps2xSplitActive();
// Each player's HUD only in their own half: around each pass's ExecDraw the other player's DrawPlayerInfo (CPlayer +0x430)
// gets MlTask's "not drawn" flag (bit 31 of +0x14; MlTask::DrawEntry then skips it and its children), put back after.
namespace
{
    uint32_t g_hudHiddenTask = 0, g_hudHiddenFlags = 0;
    // (cutscenes: player 2 hidden only during the draw, see ps2xCoopEventStep) the player hidden now and its bit 31
    bool g_p2CutsceneHide = false;
    uint32_t g_p2DrawHidden = 0, g_p2DrawSavedBit = 0;
}
bool ps2xCoopPlayersValid(uint8_t *rdram);
void ps2xCoopHudHide(uint8_t *rdram, bool on)
{
    extern uint32_t g_coopP1, g_coopP2;
    // player 2 in a cutscene: "not drawn" for this frame's draw only (kept past the draw, the game deletes the task)
    if (!on && g_p2DrawHidden)
    {
        const uint32_t p = g_p2DrawHidden & 0x01FFFFFFu;
        const uint32_t f = (rdu(rdram, p + 0x14u) & ~0x80000000u) | g_p2DrawSavedBit;
        std::memcpy(rdram + p + 0x14u, &f, 4u);
        g_p2DrawHidden = 0;
    }
    if (on && g_p2CutsceneHide && !g_p2DrawHidden && g_coopP2 && ps2xCoopPlayersValid(rdram))
    {
        const uint32_t p = g_coopP2 & 0x01FFFFFFu;
        const uint32_t f = rdu(rdram, p + 0x14u);
        g_p2DrawSavedBit = f & 0x80000000u;
        const uint32_t hidden = f | 0x80000000u;
        std::memcpy(rdram + p + 0x14u, &hidden, 4u);
        g_p2DrawHidden = g_coopP2;
    }
    if (!on)
    {
        if (g_hudHiddenTask)
            std::memcpy(rdram + ((g_hudHiddenTask + 0x14u) & 0x01FFFFFFu), &g_hudHiddenFlags, 4u);
        g_hudHiddenTask = 0;
        return;
    }
    if (!ps2xCoopPlayersValid(rdram))
        return;
    // split: the other pass's player's HUD; whole screen: the HUD of the player who is not "the player" now
    uint32_t hideOwner;
    if (ps2xSplitActive())
        hideOwner = ps2xSplitViewP2() ? g_coopP1 : g_coopP2;
    else
    {
        extern uint32_t ps2xCoopRegisteredPlayer(uint8_t *);
        hideOwner = ps2xCoopRegisteredPlayer(rdram) == g_coopP2 ? g_coopP1 : g_coopP2;
    }
    const uint32_t hud = rdu(rdram, hideOwner + 0x430u);
    // (2026-11-29, user: "when you pick up a scroll, the other player gets it too"; trace: player 1's HUD ran DrawOut 3
    // times in a whole run, player 2's twice a frame) pass B's hiding of player 1's HUD was not always undone after its
    // ExecDraw (player 2's camera still in: undone later), and pass A then found a HUD already hidden and kept it: player
    // 1's HUD hidden in both passes, player 2's drawn in both halves. A different HUD still hidden is put back first.
    if (g_hudHiddenTask)
    {
        if (g_hudHiddenTask == hud)
            return;
        std::memcpy(rdram + ((g_hudHiddenTask + 0x14u) & 0x01FFFFFFu), &g_hudHiddenFlags, 4u);
        g_hudHiddenTask = 0;
    }
    if (!hud || rdu(rdram, hud + 0x30u) != 0x004800C0u) // a DrawPlayerInfo
        return;
    g_hudHiddenTask = hud;
    g_hudHiddenFlags = rdu(rdram, hud + 0x14u);
    const uint32_t hidden = g_hudHiddenFlags | 0x80000000u;
    std::memcpy(rdram + ((hud + 0x14u) & 0x01FFFFFFu), &hidden, 4u);
}
// LOCAL PATCH (co-op, user 2026-11-27: "when I press L2 the scroll pops out and disappears ... and that replicates on
// the other side"). The pop-out is a VanishEffect (made by DrawMakimono::SetRollKind 0x3d94b0, parent = the
// DrawMakimono, whose parent is that player's DrawPlayerInfo, CPlayer +0x430); it is drawn outside the task tree's
// draw that the per-half HUD hiding covers. Its Draw (and VanishEffects') asks here first (hooks at 0x3db870 /
// 0x3dba70): the owner is found up the parent chain (MlTask +0x28) and the effect is drawn only in that player's half
// (whole screen: only for THE player, as the rest of the HUD). true = skip it.
namespace
{
    bool g_vanishFromScroll = false;
}
bool ps2xCoopVanishFromScroll() { return g_vanishFromScroll; }
bool ps2xCoopHudTaskHidden(uint8_t *rdram, uint32_t task)
{
    extern uint32_t g_coopP1, g_coopP2;
    g_vanishFromScroll = false;
    if (!rdram || !task || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return false;
    uint32_t info = 0u;
    uint32_t t = task;
    for (int i = 0; i < 6 && t; ++i)
    {
        const uint32_t vt = rdu(rdram, t + 0x30u);
        if (vt == 0x00480000u) // DrawMakimono: the scroll's pop-out
            g_vanishFromScroll = true;
        if (vt == 0x004800C0u) // DrawPlayerInfo
        {
            info = t;
            break;
        }
        t = rdu(rdram, t + 0x28u);
    }
    if (!info)
        return false;
    const uint32_t owner = rdu(rdram, g_coopP1 + 0x430u) == info ? g_coopP1 : rdu(rdram, g_coopP2 + 0x430u) == info ? g_coopP2 : 0u;
    if (!owner)
        return false;
    uint32_t shown;
    if (ps2xSplitActive())
        shown = ps2xSplitViewP2() ? g_coopP2 : g_coopP1;
    else
    {
        extern uint32_t ps2xCoopRegisteredPlayer(uint8_t *);
        shown = ps2xCoopRegisteredPlayer(rdram);
    }
    return owner != shown;
}
// LOCAL PATCH (co-op, user 2026-11-27: player 2 ahead saw no level - "an infinite mirror of player 1" - until player 1
// came). What the stage draws is chosen from the camera: StageCntl::_CheckSightCol (0x2d2b30) takes the stage
// HyCamera's position, finds the floor under it (scolSetUnderSight -> stgAreaSetFloorSight / ObjectSight) and sets the
// current area and the map's visible parts from there. It ran once a frame, for player 1's camera, and pass B drew with
// player 1's sight: an area only player 2 was in was not drawn (the half kept pass A's old picture there). Now pass B
// runs it again with player 2's camera in place (after CameraInfoUpdate), and once more after player 1's camera is back.
namespace
{
    bool g_sightDoneB = false;
}
// LOCAL PATCH (co-op, user 2026-11-27: "player 2 can't pick up any of the scrolls"). Every pick-up (CItemHealBase::Main
// 0x2b9850: scrolls, health, kunai...) asked GetStagePlayer - THE player - whether it was close enough, then flew to
// that player (+0x3c) and gave itself to them (Healing: AddSpellStock etc. on +0x3c). The hook at 0x2b9868 hands the
// item the standing player nearest to it instead, so either player picks things up.
// (2026-11-27) the same for the scenery: GM_ObjectBase::Main (0x2e7950) measured each object's distance to THE player
// (CalcPc2Dis) and switched far objects' drawing and collision off (DistanceClip / CameraClip / SkipCollision): far
// from player 1, the doors, walls, props and breakables around player 2 were not drawn or solid. Doors and walls also
// act on that player. GM_Item (0x2f2f80) and GM_Item2 (0x2f3540) pick-ups too. Hooks after their GetStagePlayer give
// the standing player nearest the object (position at obj + off: GM_ObjectBase +0xe0, items +0x90).
uint32_t ps2xCoopNearestPlayerTo(uint8_t *rdram, uint32_t stagePlayer, uint32_t obj, uint32_t off)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !obj || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return stagePlayer;
    const float ix = rdf(rdram, (obj + off) & 0x01FFFFFFu), iz = rdf(rdram, (obj + off + 8u) & 0x01FFFFFFu);
    if (!std::isfinite(ix) || !std::isfinite(iz))
        return stagePlayer;
    uint32_t best = stagePlayer;
    float bestD = 1e30f;
    for (const uint32_t pl : {g_coopP1, g_coopP2})
    {
        if (rdu(rdram, pl + 0x46Cu) != 0u || rdu(rdram, pl + 0x468u) != 0u)
            continue;
        const float dx = rdf(rdram, (pl + 0x3B0u) & 0x01FFFFFFu) - ix, dz = rdf(rdram, (pl + 0x3B8u) & 0x01FFFFFFu) - iz;
        const float d = dx * dx + dz * dz;
        if (std::isfinite(d) && d < bestD)
            bestD = d, best = pl;
    }
    return best;
}
// (2026-11-28) hit effects: the enemies' _callFunctionDamageEffect (CEc212 0x386d50, CEc214 0x3de480, CEc400 0x38d2f0,
// CEc480 0x3dd050, EaMa3ATaskEnemy 0x3e7820) built the hit spark / slash from THE player (its position via vtable +0xac,
// its matrix): player 2's hits flashed at player 1. The hit point (a1) is noted at their entry, and the hook after their
// GetStagePlayer gives the standing player nearest it - the one who hit. CEc20XBullet::CreateHitEffect (0x2dfc30) set its
// sound's distance from THE player: now from the player nearest the bullet (+0x3b0).
namespace
{
    uint32_t g_hitPoint = 0;
}
void ps2xCoopNoteHitPoint(uint32_t point) { g_hitPoint = point; }
uint32_t ps2xCoopHitPlayer(uint8_t *rdram, uint32_t stagePlayer)
{
    const uint32_t point = g_hitPoint;
    g_hitPoint = 0;
    return point ? ps2xCoopNearestPlayerTo(rdram, stagePlayer, point, 0u) : stagePlayer;
}
// (2026-11-28) particle emitters that sit on THE player each frame (PutMist::Main 0x2e14f0, PutSpark::Main 0x2e22c0,
// PutSAKURA::Main 0x2e3270: mist, sparks, petals around the player): with the screen split they take the two players
// in turn, one frame each, so both halves get them (half as many each) instead of only player 1's.
uint32_t ps2xCoopEmitterPlayer(uint8_t *rdram, uint32_t stagePlayer, uint32_t emitter)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !emitter || !g_coopP2 || !g_splitOn || !ps2xCoopPlayersValid(rdram))
        return stagePlayer;
    static std::unordered_map<uint32_t, uint8_t> s_turn;
    static const bool s_netstateTurn = ::ps2x::netstate::addCustom(PS2X_NETSTATE_KEY(s_turn), [](std::vector<uint8_t> &o) { std::map<uint32_t, uint8_t> m(s_turn.begin(), s_turn.end()); for (auto &[k, v] : m) { o.insert(o.end(), reinterpret_cast<const uint8_t *>(&k), reinterpret_cast<const uint8_t *>(&k) + 4); o.push_back(v); } }, [](const uint8_t *p, size_t n) { std::unordered_map<uint32_t, uint8_t> m; for (size_t i = 0; i + 5 <= n; i += 5) { uint32_t k; std::memcpy(&k, p + i, 4); m[k] = p[i + 4]; } s_turn.swap(m); }, [] { std::unordered_map<uint32_t, uint8_t> m; s_turn.swap(m); });
    if (s_turn.size() > 512u)
        s_turn.clear();
    uint8_t &turn = s_turn[emitter];
    turn ^= 1u;
    const uint32_t pick = turn ? g_coopP2 : g_coopP1;
    // a fallen / dead player gets none: the other one keeps them
    if (rdu(rdram, pick + 0x46Cu) != 0u || rdu(rdram, pick + 0x468u) != 0u)
        return pick == g_coopP1 ? g_coopP2 : g_coopP1;
    return pick;
}
// (2026-11-27) touch reactions: DestroyBase::CallBodyTouch (0x2fafa0, dash-breakables), PutRakkaYuka::CallUnderTouch
// (0x3095b0, falling floors), PutWaterFall::CallBodyTouch (0x2f2480) asked GetStagePlayer and reacted only when the
// toucher (SColMvParam +0x1c, its +0x310) was THE player: player 2 broke nothing and no floor fell under them. The hooks
// after GetStagePlayer give the player who touched (param in s1), so either player triggers them.
uint32_t ps2xCoopTouchPlayer(uint8_t *rdram, uint32_t stagePlayer, uint32_t param)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !param || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return stagePlayer;
    const uint32_t toucher = rdu(rdram, param + 0x1Cu);
    if (!toucher)
        return stagePlayer;
    const uint32_t id = rdu(rdram, toucher + 0x310u);
    for (const uint32_t pl : {g_coopP1, g_coopP2})
        if (rdu(rdram, pl + 0x310u) == id)
            return pl;
    return stagePlayer;
}
// (2026-11-27) scolCheckApproach (0x2c7cb0) runs for each player with that player's SCollisionData (owner at +0), but
// the ground effects after it (scolCheckEffect: splashes) were given THE player: hook at 0x2c7d30 gives the data's owner.
uint32_t ps2xCoopApproachOwner(uint8_t *rdram, uint32_t stagePlayer, uint32_t data)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !data || !g_coopP2)
        return stagePlayer;
    const uint32_t owner = rdu(rdram, data);
    return (owner == g_coopP1 || owner == g_coopP2) ? owner : stagePlayer;
}
// (2026-11-28, user: "the scroll keeps flickering on and off for player 1, player 2's is just off screen") a trace at
// DrawMakimono::SetRollKind (0x3d94b0), which starts the scroll's slide up / down: which HUD's scroll, the kind asked
// for, who asked (ra: CheckRoll 0x3dae10, SetRollNum 0x3d91f4 / 0x3d9280 / 0x3d93c0) and that HUD's player's own
// ninjutsu (+0x630) and scroll count (+0x634). At most 300 lines.
uint32_t ps2xCoopHudPlayer(uint8_t *rdram, uint32_t task, uint32_t stagePlayer);
void ps2xCoopTraceRollKind(uint8_t *rdram, uint32_t mk, uint32_t kind, uint32_t ra)
{
    extern uint32_t g_coopP1, g_coopP2;
    static uint32_t s_lines = 0;
    if (!rdram || !g_coopP2 || s_lines >= 300u)
        return;
    ++s_lines;
    const uint32_t pl = ps2xCoopHudPlayer(rdram, mk, 0u);
    std::fprintf(stderr, "[coop-scroll] %lld ms: scroll 0x%08x of player %d: kind %d asked by 0x%06x (player's ninjutsu %u, scrolls %u)\n",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()), mk, pl == g_coopP1 ? 1 : pl == g_coopP2 ? 2 : 0, static_cast<int>(kind), ra,
                 pl ? static_cast<uint32_t>(rdram[(pl + 0x630u) & 0x01FFFFFFu]) : 0u, pl ? rdu(rdram, pl + 0x634u) : 0u);
}
// LOCAL PATCH (co-op lock-on, user 2026-11-28: "the worst issue: in co-op you're forced to lock onto the most random guy
// from miles away, not the immediate danger"). CPlayer::MainControlLockon picks a target with
// CStageChara::SearchNearestEnemy (0x2d7b70), which compares what every enemy worked out about THE player in its own update
// (CTargetBase::CalculateWithPlayer 0x2ecd00: distance +0x4a0, angle off the player's facing +0x4c8): player 2 locked on to
// whoever was nearest player 1 and in front of player 1. When player 2 is about to search (lock pressed +0x45c, nothing
// locked +0x5c4; hook at 0x24ab58), every enemy's CalculateWithPlayer is run again with player 2 as THE player (CStageChara
// +0x3d0, put back after), and once more after the search (0x24abf4) with player 1, so the enemies' own use of those values
// is as before. The enemies: CStageChara +0x3c4's children (MlTask child +0x1c, next +0x20), as SearchNearestEnemy walks.
namespace
{
    int g_lockPhase = 0;        // 0 rest, 1 enemies done for player 2, 2 enemies done again for player 1
    uint32_t g_lockNext = 0;    // the next enemy to do
    uint32_t g_lockChara = 0;   // CStageChara
    uint32_t g_lockSavedThe = 0;
    bool g_lockRestore = false; // phase 1 ran: phase 2 due after the search
    uint32_t g_lockGuard = 0;   // (no more than 512 enemies a phase)
}
// point 0: before the search (s1 = CPlayer, s0 = CStageChara), point 1: after it. Returns the guest function to call
// (a0 = *arg), 0 = go on with the game's code.
uint32_t ps2xCoopLockStep(uint8_t *rdram, uint32_t player, uint32_t chara, int point, uint32_t *arg)
{
    extern uint32_t g_coopP2;
    if (g_lockPhase == 0)
    {
        if (point == 0)
        {
            g_lockRestore = false;
            extern uint32_t g_coopP1;
            // (2026-11-28, user: "player 1 also picked wrong targets") both players: in co-op every enemy's GetStagePlayer
            // answers with that enemy's own target (ps2xCoopTargetPlayer: the nearer player / the one who hit it), so its
            // cached distance was to whichever player it was after - an enemy far away but near the other player looked
            // close. Run from a player's own lock-on, GetStagePlayer answers with that player: measured from the searcher.
            // (point 0: the lock-on search - only when it will search; 2: the attack auto-aim GetReviseTarget, 3: the lock
            // marker DrawControlNearNpcMarker - whenever they search)
            if (!rdram || !g_coopP2 || (player != g_coopP2 && player != g_coopP1) || !chara || !ps2xCoopPlayersValid(rdram) ||
                (point == 0 && (rdu(rdram, player + 0x45Cu) == 0u || rdu(rdram, player + 0x5C4u) != 0u)))
                return 0u;
            const uint32_t list = rdu(rdram, chara + 0x3C4u);
            g_lockNext = list ? rdu(rdram, list + 0x1Cu) : 0u;
            if (!g_lockNext)
                return 0u;
            g_lockChara = chara;
            g_lockSavedThe = rdu(rdram, chara + 0x3D0u);
            std::memcpy(rdram + ((chara + 0x3D0u) & 0x01FFFFFFu), &player, 4u);
            g_lockPhase = 1;
        }
        else if (point == 1)
        {
            // (no second pass after the search: each enemy works its values out again against its own target in its next
            // update - run from here they would be measured from the searcher anyway)
            g_lockRestore = false;
            return 0u;
            if (!g_lockRestore || !rdram || !g_lockChara)
                return 0u;
            g_lockRestore = false;
            const uint32_t list = rdu(rdram, g_lockChara + 0x3C4u);
            g_lockNext = list ? rdu(rdram, list + 0x1Cu) : 0u;
            if (!g_lockNext)
                return 0u;
            g_lockPhase = 2;
        }
        g_lockGuard = 0;
    }
    if (g_lockNext && ++g_lockGuard <= 512u)
    {
        const uint32_t enemy = g_lockNext;
        g_lockNext = rdu(rdram, enemy + 0x20u);
        *arg = enemy;
        return 0x2ECD00u; // CTargetBase::CalculateWithPlayer
    }
    if (g_lockPhase == 1)
    {
        std::memcpy(rdram + ((g_lockChara + 0x3D0u) & 0x01FFFFFFu), &g_lockSavedThe, 4u); // THE player back
        g_lockRestore = true;
        *arg = g_lockChara; // (the caller's v0 was CStageChara at the hook: given back)
    }
    g_lockPhase = 0;
    g_lockNext = 0;
    return 0u;
}
bool ps2xCoopLockAtRest() { return g_lockPhase == 0; }
// GetReviseTarget (0x24cad0) loses its CPlayer (a0) to GetStageCharaBase before searching: noted at its entry
namespace { uint32_t g_revisePlayer = 0; }
void ps2xCoopNoteRevisePlayer(uint32_t player) { g_revisePlayer = player; }
uint32_t ps2xCoopRevisePlayer() { return g_revisePlayer; }
void ps2xCoopLockReset() { g_lockPhase = 0; g_lockNext = 0; g_lockRestore = false; }
// (2026-11-28, user: "when you pick up a scroll, the other player gets it too") every scroll added to a player
// (CPlayer::AddSpellStock 0x2b5930, player a0, count a1, caller ra) is logged: who got it and from where. 200 lines at most.
void ps2xCoopTraceSpellStock(uint8_t *rdram, uint32_t player, uint32_t add, uint32_t ra)
{
    extern uint32_t g_coopP1, g_coopP2;
    static uint32_t s_lines = 0;
    if (!rdram || !g_coopP2 || s_lines >= 200u)
        return;
    ++s_lines;
    std::fprintf(stderr, "[coop-spell] player %d gets %d scroll(s) (has %u) from 0x%06x\n",
                 player == g_coopP1 ? 1 : player == g_coopP2 ? 2 : 0, static_cast<int>(add), rdu(rdram, player + 0x634u), ra);
}
// (2026-11-28) CTargetBase::CheckLockedFromPlayer (0x2ecdd0, a virtual of every enemy: "is the player locked on me?",
// used for their guarding / dodging) asked THE player only (CheckLocked +0x460, target id +0x5c8 == the enemy's MlTask
// id +0x10): an enemy player 2 locked on never knew. Either player now. Returns 0 / 1, or 2 = not co-op (game's own).
uint32_t ps2xCoopLockedFromPlayer(uint8_t *rdram, uint32_t target)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !target || !g_coopP1 || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return 2u;
    const uint32_t id = rdu(rdram, target + 0x10u);
    for (const uint32_t pl : {g_coopP1, g_coopP2})
        if (rdu(rdram, pl + 0x460u) != 0u && rdu(rdram, pl + 0x5C8u) == id)
            return 1u;
    return 0u;
}
// (2026-11-27) the stage score's scroll count (CStageChara::SetScoreSpellStock 0x24aeb0, from each CPlayer's update with
// the CPlayer in s1): only player 1's, as in one-player games (it was player 2's, written last each frame).
bool ps2xCoopSkipScoreSpell(uint32_t player)
{
    extern uint32_t g_coopP2;
    return g_coopP2 && player == g_coopP2;
}
uint32_t ps2xCoopItemPlayer(uint8_t *rdram, uint32_t stagePlayer, uint32_t item)
{
    return ps2xCoopNearestPlayerTo(rdram, stagePlayer, item, 0x90u);
}
// LOCAL PATCH (co-op, user 2026-11-27: player 1's scroll animation played on player 2's screen). Each player has a HUD
// (DrawPlayerInfo, CPlayer +0x430), but DrawPlayerInfo::DrawOut (0x3dab20) set the player it shows (+0x13c) to
// GetStagePlayer - THE player - every frame, and DrawMakimono asked GetStagePlayer too (Main 0x3d8f3c, SetRollNum
// 0x3d91a8): player 2's HUD showed player 1's scrolls, ninjutsu and slash gauge, and played player 1's scroll pop-out.
// Hooks after those GetStagePlayer calls give the HUD's own player instead: the CPlayer whose +0x430 is the
// DrawPlayerInfo that the task belongs to (itself or up its parents, MlTask +0x28).
uint32_t g_hudDrawOutCalls[2] = {0u, 0u}; // (PS2X_SCROLL_STATE trace) DrawOut runs per player's HUD
uint32_t ps2xCoopHudPlayer(uint8_t *rdram, uint32_t task, uint32_t stagePlayer)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!rdram || !task || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return stagePlayer;
    uint32_t t = task;
    for (int i = 0; i < 6 && t; ++i)
    {
        if (rdu(rdram, t + 0x30u) == 0x004800C0u) // DrawPlayerInfo
        {
            extern uint32_t g_hudDrawOutCalls[2];
            if (rdu(rdram, g_coopP1 + 0x430u) == t)
            {
                if (i == 0)
                    ++g_hudDrawOutCalls[0]; // (called with the HUD itself: from DrawOut)
                return g_coopP1;
            }
            if (rdu(rdram, g_coopP2 + 0x430u) == t)
            {
                if (i == 0)
                    ++g_hudDrawOutCalls[1];
                return g_coopP2;
            }
            return stagePlayer;
        }
        t = rdu(rdram, t + 0x28u);
    }
    return stagePlayer;
}
// LOCAL PATCH (co-op, user 2026-11-27 with screenshots: player 2 ahead still saw no level until player 1 came). What is
// drawn is decided in the game logic, not while drawing: StageCntl::_CheckSightCol (0x2d2b30, from StageCntl::Main at
// 0x2d2a84) sets the map elements' "in sight" bit (MapElement +0x64 bit 4, stageMapSetSight: AndStatusAll(~4) then
// OR 4 on the elements seen from the floor under the camera) and the current area; each map piece's and object's Main
// then asks IsPermitDraw (status & 6) / CheckAreaObjectDraw (its area id == the current area's +0x60) and turns its
// drawing on or off. All from player 1's camera, so nothing near player 2 alone was drawn (setting it at draw time
// was too late). Now, right after the game's own call (hook at 0x2d2a8c), the same is done for player 2's position
// without clearing (AndStatusAll(~4) skipped: hook at its entry): map pieces seen from either player stay in sight; the
// object-sight id of player 2's area is kept for CheckAreaObjectDraw (hook at 0x2ca3e4); the current area, its cached
// values and its fog / light (CStageArea::_InitSightParam) go back to player 1's.
namespace
{
    int g_sightStep = 0;
    bool g_sightUnion = false;
    uint32_t g_sightUnionRuns = 0; // (TATE trace: how many times player 2's floors were added)
    uint32_t g_sightArea = 0;
    uint8_t g_sightAreaSaved[0x34];
    uint32_t g_p2ObjSight = 0;
}
// (2026-11-27, user: "a pit at every gate for player 2") the floors too: the same non-forced call also runs
// stageMapSetCollision (OrStatusAll(8) = every map piece passable, then the pieces listed for that floor solid again,
// AndStatus ~8). The forced call alone set only the sight: player 2 saw the next part past a gate but fell through it.
// While player 2's floors are added, OrStatusAll(8) (CStageMapRoot, hook at 0x2ba620) is skipped too.
bool ps2xCoopSightNoClear(uint32_t mask) { return g_sightUnion && (mask == 0xFFFFFFFBu || mask == 8u); }
uint32_t ps2xCoopObjSightFor(uint32_t areaId, uint32_t current)
{
    return (g_p2ObjSight && areaId == g_p2ObjSight) ? areaId : current;
}
void ps2xCoopSightStep(uint8_t *rdram, uint32_t *c) // c: function, a0, a1 (function 0 = go on)
{
    extern uint32_t g_coopP2;
    c[0] = 0;
    const uint32_t cur = g_splitGp ? (g_splitGp - 0x6F38u) : 0u; // stgArea current (CStageArea *)
    if (g_sightStep == 0)
    {
        g_p2ObjSight = 0;
        // (split or not: during a whole-screen TATE or scene player 1's own update may make player 2's floors passable)
        if (!rdram || !cur || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
            return;
        if (rdu(rdram, g_coopP2 + 0x46Cu) != 0u || rdu(rdram, g_coopP2 + 0x468u) != 0u)
            return; // (a fallen player 2: nothing more to show)
        g_sightArea = rdu(rdram, cur);
        if (!g_sightArea)
            return;
        std::memcpy(g_sightAreaSaved, rdram + ((g_sightArea + 0x5Cu) & 0x01FFFFFFu), sizeof(g_sightAreaSaved));
        g_sightUnion = true;
        ++g_sightUnionRuns;
        g_sightStep = 1;
        c[0] = 0x2BBF00u; // stgAreaSetFloorSight(player 2's place, force)
        c[1] = g_coopP2 + 0x3B0u;
        c[2] = 1u;
        return;
    }
    if (g_sightStep == 1)
    {
        // player 2's area is current now: its "already done for this place" caches forgotten, then the full (not
        // forced) update, which also makes player 2's floors solid
        const uint32_t area = rdu(rdram, cur);
        if (area)
        {
            const uint32_t none = 0xFFFFFFFFu;
            std::memcpy(rdram + ((area + 0x5Cu) & 0x01FFFFFFu), &none, 4u);
            const float far = 1.0e9f;
            for (uint32_t o : {0x70u, 0x74u, 0x78u})
                std::memcpy(rdram + ((area + o) & 0x01FFFFFFu), &far, 4u);
        }
        g_sightStep = 4;
        c[0] = 0x2BBF00u; // stgAreaSetFloorSight(player 2's place, 0): sight + collision
        c[1] = g_coopP2 + 0x3B0u;
        c[2] = 0u;
        return;
    }
    if (g_sightStep == 4)
    {
        g_sightStep = 2;
        c[0] = 0x2BC110u; // stgAreaSetObjectSight(player 2's place, force)
        c[1] = g_coopP2 + 0x3B0u;
        c[2] = 1u;
        return;
    }
    if (g_sightStep == 2)
    {
        g_sightUnion = false;
        const uint32_t p2Area = rdu(rdram, cur);
        g_p2ObjSight = p2Area ? rdu(rdram, p2Area + 0x60u) : 0u;
        if (p2Area && p2Area != g_sightArea)
        {
            // player 2's area: its "already seen from here" caches forgotten, so player 1's own update there is not skipped
            const uint32_t none = 0xFFFFFFFFu;
            std::memcpy(rdram + ((p2Area + 0x5Cu) & 0x01FFFFFFu), &none, 4u);
            const float far = 1.0e9f;
            for (uint32_t o : {0x70u, 0x74u, 0x78u, 0x80u, 0x84u, 0x88u})
                std::memcpy(rdram + ((p2Area + o) & 0x01FFFFFFu), &far, 4u);
        }
        std::memcpy(rdram + (cur & 0x01FFFFFFu), &g_sightArea, 4u);
        std::memcpy(rdram + ((g_sightArea + 0x5Cu) & 0x01FFFFFFu), g_sightAreaSaved, sizeof(g_sightAreaSaved));
        if (p2Area && p2Area != g_sightArea)
        {
            g_sightStep = 3;
            c[0] = 0x2BB530u; // CStageArea::_InitSightParam: player 1's area's fog and light back
            c[1] = g_sightArea;
            return;
        }
        g_sightStep = 0;
        return;
    }
    g_sightStep = 0;
}
uint32_t ps2xSplitCamStep(uint8_t *rdram, int after, uint32_t *fn)
{
    *fn = 0;
    // after = 0 before ExecDraw, 1 after ExecDraw, 2 after ExecPost. A one-view frame showing player 2 (mode 3) draws its
    // stage in its own ExecPost (StageCntl::Post), so player 2's camera stays in until after ExecPost there.
    const bool singleP2 = g_mode == 3 && g_framePass == 0;
    if (after == 2)
    {
        if (!singleP2)
            return 0;
    }
    else if (!after)
        ps2xCoopHudHide(rdram, true);
    else if (singleP2 || (g_camStep == 0 && (!ps2xSplitPassB() || g_splitRenderedB)))
        ps2xCoopHudHide(rdram, false);
    if (after == 1 && singleP2)
        return 0; // the camera goes back after ExecPost (after == 2)
    if (!after)
    {
        if (!ps2xSplitViewP2())
            return 0;
        if (g_camStep == 0 && !g_stageCamSaved)
        {
            g_splitRenderedB = false; // the start of pass B's draw
            g_sightDoneB = false;
            const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
            g_camCntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
            ps2xSplitStageCamera(rdram, true);
            if (!g_stageCamSaved)
                return 0;
            g_camStep = 1;
            *fn = 0x32CF10u;
            return g_stageCamSaved;
        }
        if (g_camStep == 1)
        {
            g_camStep = 2;
            if (g_camCntl && !ps2xEnvOn_PS2X_SPLIT_NO_INFO())
            {
                *fn = 0x2D26E0u;
                return g_camCntl;
            }
        }
        static const bool s_drawSight = std::getenv("PS2X_SPLIT_DRAWSIGHT") != nullptr; // (see ps2xCoopSightStep)
        if (s_drawSight && g_camStep == 2 && !g_sightDoneB && g_camCntl)
        {
            g_sightDoneB = true;
            *fn = 0x2D2B30u; // StageCntl::_CheckSightCol: player 2's area and visible map parts
            return g_camCntl;
        }
        return 0;
    }
    // StageCntl::Post = HyEnv::Render(StageCntl's env +0xDC, 1): the stage's models queued by ExecDraw are drawn there.
    // Pass B skips ExecPost, so its own stage render is made here, with player 2's camera still in place.
    if (ps2xSplitPassB() && !g_splitRenderedB)
    {
        g_splitRenderedB = true;
        const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
        const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
        const uint32_t env = cntl ? rdu(rdram, cntl + 0xDCu) : 0u;
        if (env)
        {
            *fn = 0x32E370u;
            return env;
        }
    }
    if (g_camStep == 2)
    {
        const uint32_t camera = g_stageCamSaved;
        ps2xSplitStageCamera(rdram, false);
        g_camStep = 3;
        *fn = 0x32CF10u;
        return camera;
    }
    if (g_camStep == 3)
    {
        g_camStep = 4;
        if (g_camCntl && !ps2xEnvOn_PS2X_SPLIT_NO_INFO())
        {
            *fn = 0x2D26E0u;
            return g_camCntl;
        }
    }
    if (g_camStep == 4)
    {
        g_camStep = 0;
        if (g_camCntl && g_sightDoneB)
        {
            g_sightDoneB = false;
            *fn = 0x2D2B30u; // player 1's area and visible map parts back
            return g_camCntl;
        }
    }
    // LOCAL PATCH (2026-12-05, user online: "host has no health", PS2X_HUD_TRACE): the steps after pass B's ExecDraw end
    // here (no more calls), but the put-back above only runs at the start of a call that finds the steps already done -
    // there was none, so player 1's HUD stayed "not drawn" (bit 31) through the next frame's logic: its Exec never ran
    // (no health flames, no scroll, the shuriken stack never laid out). Every frame showing both views had it: always
    // online (netplay draws both), and on fast PCs in local co-op. Put back as soon as the steps are over.
    if (after == 1 && g_camStep == 0)
        ps2xCoopHudHide(rdram, false);
    return 0;
}

// (debug, PS2X_SPLIT_RENDERLOG) every HyEnv::_renderMain: env, its camera and eye, pass.
void ps2xSplitRenderLog(uint8_t *rdram, uint32_t env, uint32_t sp)
{
    // distinct (pass, env, caller chain) seen, printed as they appear (PS2X_SPLIT_RENDERLOG)
    static const bool on = std::getenv("PS2X_SPLIT_RENDERLOG") != nullptr;
    static uint64_t seen[64];
    static int n = 0;
    if (!on || n >= 64)
        return;
    uint32_t chain[6] = {};
    int c = 0;
    for (uint32_t k = 0; k < 96 && c < 6; ++k)
    {
        const uint32_t w = rdu(rdram, sp + 4u * k);
        if (w >= 0x100000u && w < 0x400000u && (w & 3u) == 0u)
            chain[c++] = w;
    }
    const uint64_t key = (static_cast<uint64_t>(env) << 32) ^ (chain[0] * 31u + chain[1] * 7u + chain[2]) ^ (ps2xSplitPassB() ? 1u : 0u);
    for (int i = 0; i < n; ++i)
        if (seen[i] == key)
            return;
    seen[n++] = key;
    std::fprintf(stderr, "[split-render] pass %c env 0x%08x entries %u camera 0x%08x stack %08x %08x %08x %08x %08x %08x\n",
                 ps2xSplitPassB() ? 'B' : 'A', env, rdu(rdram, env + 0x174u), rdu(rdram, env + 0x24u), chain[0], chain[1], chain[2],
                 chain[3], chain[4], chain[5]);
}

// (debug, PS2X_SPLIT_B_NODRAW=1) pass B draws nothing: shows whether the right half really is pass B's picture.
bool ps2xSplitSkipDrawB()
{
    static const bool on = std::getenv("PS2X_SPLIT_B_NODRAW") != nullptr;
    return on && ps2xSplitPassB();
}

// (debug) which pass-B skips stop it from drawing: PS2X_SPLIT_B_COUNTERS=1 runs Render's time counters in pass B,
// PS2X_SPLIT_B_POST=1 runs ExecPost / CleanUp, PS2X_SPLIT_B_PRE=1 runs ExecPre (not ExecMain).
bool ps2xSplitSkipCountersB() { static const bool run = std::getenv("PS2X_SPLIT_B_COUNTERS") != nullptr; return !run && ps2xSplitPassB(); }
bool ps2xSplitSkipPostB() { static const bool run = std::getenv("PS2X_SPLIT_B_POST") != nullptr; return !run && ps2xSplitPassB(); }
bool ps2xSplitSkipCleanB() { static const bool run = std::getenv("PS2X_SPLIT_B_CLEAN") != nullptr; return !run && ps2xSplitPassB(); }
bool ps2xSplitSkipPreB() { static const bool run = std::getenv("PS2X_SPLIT_B_PRE") != nullptr; return !run && ps2xSplitPassB(); }

// (debug, PS2X_SPLIT_KICKLOG) model draws issued per pass (HyRealDrawModelDirect_Ninja / HyRealDrawModel calls).
uint32_t g_splitDrawCount[2][2] = {};
void ps2xSplitCountDraw(int kind)
{
    ++g_splitDrawCount[ps2xSplitPassB() ? 1 : 0][kind];
}
void ps2xSplitPrintDraws()
{
    static uint32_t s_n = 0;
    if (!ps2xEnvOn_PS2X_SPLIT_KICKLOG() || ++s_n % 600u != 0u)
        return;
    std::fprintf(stderr, "[split-draws] last 300 frames: direct model draws A %u B %u, env model draws A %u B %u\n",
                 g_splitDrawCount[0][0], g_splitDrawCount[1][0], g_splitDrawCount[0][1], g_splitDrawCount[1][1]);
    std::memset(g_splitDrawCount, 0, sizeof(g_splitDrawCount));
}

// (debug) who calls HyRealDrawModel: return address and the env being drawn, a few distinct ones.
void ps2xSplitDrawCaller(uint8_t *rdram, uint32_t ra, uint32_t env, uint32_t sp)
{
    static uint32_t seen[16] = {};
    static int n = 0;
    if (!ps2xEnvOn_PS2X_SPLIT_KICKLOG() || n >= 16)
        return;
    for (int i = 0; i < n; ++i)
        if (seen[i] == ra)
            return;
    seen[n++] = ra;
    std::fprintf(stderr, "[split-caller] HyRealDrawModel from ra 0x%08x env 0x%08x pass %c; stack:", ra, env, ps2xSplitPassB() ? 'B' : 'A');
    for (uint32_t k = 0; k < 64; ++k)
    {
        const uint32_t w = rdu(rdram, sp + 4u * k);
        if (w >= 0x100000u && w < 0x400000u && (w & 3u) == 0u)
            std::fprintf(stderr, " %08x", w);
    }
    std::fprintf(stderr, "\n");
}

// HySystemBeginFrame skips the kick while the previous transfer has not signalled FINISH (+0x24 == 2). With two
// passes a frame the GS is still busy with the other pass's buffer then, so the pass would be merged into the next
// one. The runtime keeps transfers in order on its VIF1 queue, so in split mode the kick is always made.
bool ps2xSplitKickAlways() { return splitTest() && g_splitOn; }

// Split screen on (the HUD moves inwards: ps2_hud_mod.cpp ps2xHud2DSqueeze).
bool ps2xSplitActive() { return splitTest() && g_splitOn; }

// ---- Co-op player 2 (PS2X_COOP_P2=1, runner_patches.py section 22). StageViewPlayer::Main (step 2) loads Hotsuma's
// model, makes the CPlayer (new 0x6d0; CPlayer::CPlayer(pos, rot, padId, MlMultiModelData*) 0x24a320, which hangs itself
// under CStageChara::GetPlayerRoot and makes its own HUD and scarf) and registers it as THE player
// (SetPlayerToStage). Right after that, the hook makes a second CPlayer the same way: pad 1, the same model data, a
// little to the side, and not registered. The hook calls one guest function at a time and comes back here.
uint32_t g_coopP2 = 0; // player 2's CPlayer, 0 = none
namespace
{
    int g_p2Step = 0;
    uint32_t g_p2View = 0;
    float g_p2SavedX = 0.0f;
    bool coopP2()
    {
        static const bool on = std::getenv("PS2X_COOP_P2") != nullptr;
        return on || coopSetting();
    }
}
// Player 2's own copy of Hotsuma's model (green scarf): StageViewPlayer +0x44 holds the model file ("IZCA", size at +4)
// before MlMultiModelData::Load fixes it up in place; a copy is kept here just before player 1's Load (hook at 0x2cbfac).
// For player 2 the copy goes into a new guest buffer, the scarf texture's palette (the PVRT chunk player 1's scarf
// uses, found through CPlayerMuffler +0xc4 -> unit buffer) gets its red and green swapped, and it is loaded as player 2's
// own MlMultiModelData. Anything failing (memory) falls back to player 1's model (red scarf).
namespace
{
    std::vector<uint8_t> g_modelFile;   // the untouched model file
    uint32_t g_modelFileGuest = 0;      // where it was (player 1's copy, fixed up)
    uint32_t g_p2Model = 0, g_p2File = 0;
    uint32_t g_p2FileRaw = 0;                       // what operator new gave (g_p2File is it aligned to 16)
    // destroyed views' copies (model data, file), freed by the next spawn steps once their player 2 is gone too
    struct P2Copies { uint32_t model, file, owner; }; // owner: the player 2 CPlayer that used them (0 = none left)
    std::vector<P2Copies> g_p2Free;
    uint32_t g_p2FreeingFile = 0;
    uint32_t g_p2CopiesView = 0;              // the StageViewPlayer the copies were made for
    P2Copies g_p2FreeNow = {0u, 0u, 0u};      // freed in that view's destructor (ps2xCoopViewFreeStep)
}
// StageViewPlayer::~StageViewPlayer (0x2cbdd0): the game frees player 1's model file (+0x44) and MlMultiModelData (+0x40)
// there, so player 2's copies (made for this view) go too. (2026-11-26, Retry froze on a black screen: the copy is ~2 MB
// of the game's small malloc heap; never freed, the next stage's copy did not fit and operator new threw - nothing catches
// it, the game thread stopped. The earlier free never ran: player 1's removal had already cleared g_p2View.) Now keyed
// to the view the copies were made for: freed right in its destructor (just after player 1's model, hook at 0x2cbe48)
// when player 2 is already gone, else by the next spawn once that player 2 is gone.
void ps2xCoopViewGone(uint32_t view)
{
    if (!view || view != g_p2CopiesView)
        return;
    if (g_p2Model || g_p2FileRaw)
    {
        if (g_coopP2)
            g_p2Free.push_back({g_p2Model, g_p2FileRaw, g_coopP2});
        else
            g_p2FreeNow = {g_p2Model, g_p2FileRaw, 0u};
    }
    g_p2Model = g_p2File = g_p2FileRaw = 0;
    g_p2CopiesView = 0;
    if (g_p2View == view)
        g_p2View = 0;
    g_p2Step = 0;
}
// Hook at 0x2cbe48 in ~StageViewPlayer (after player 1's model is destroyed): one guest call at a time, the hook runs
// again when it returns. fn 0 = nothing (left).
void ps2xCoopViewFreeStep(uint32_t *fn, uint32_t *a0, uint32_t *a1)
{
    *fn = 0u;
    if (g_p2FreeNow.model)
    {
        *fn = 0x39CE90u; // MlMultiModelData::~MlMultiModelData + delete (a1 = 1), as the game does for player 1's
        *a0 = g_p2FreeNow.model;
        *a1 = 1u;
        g_p2FreeNow.model = 0u;
        return;
    }
    if (g_p2FreeNow.file)
    {
        *fn = 0x35B360u; // free
        *a0 = g_p2FreeNow.file;
        g_p2FreeNow.file = 0u;
        std::fprintf(stderr, "[coop] player 2's model freed with the stage\n");
    }
}
void ps2xCoopModelSnapshot(uint8_t *rdram, uint32_t view)
{
    const uint32_t file = rdu(rdram, view + 0x44u);
    if (!coopP2() || !file || rdu(rdram, file) != 0x41435A49u) // "IZCA"
        return;
    const uint32_t size = rdu(rdram, file + 4u);
    if (size < 0x100u || size > 0x00800000u || file + size > 0x02000000u)
        return;
    g_modelFile.assign(rdram + (file & 0x01FFFFFFu), rdram + (file & 0x01FFFFFFu) + size);
    g_modelFileGuest = file;
}
// The scarf texture's offset in the model file: the 64x64 8-bit PVRT chunk whose pixels are those of player 1's scarf
// texture (CPlayerMuffler +0xc4 -> unit -> buffer; the texture system keeps its own copy of the chunk). 0 = not found.
static uint32_t scarfPaletteOffset(uint8_t *rdram, uint32_t p1, uint32_t &colours)
{
    colours = 0u;
    const uint32_t muffler = rdu(rdram, p1 + 0x6C4u);
    const uint32_t texture = muffler ? rdu(rdram, muffler + 0xC4u) : 0u;
    const uint32_t units = texture ? rdu(rdram, texture + 0x18u) : 0u;
    const uint32_t unit = units ? rdu(rdram, units) : 0u;
    const uint32_t index = unit ? rdu(rdram, unit + 0x48u) : 0u;
    const uint32_t buffer = unit && index < 4u ? rdu(rdram, unit + 0x4Cu + 4u * index) : 0u;
    // "PVRT" 64x64: 8-bit (256-colour palette, PLAYER00/01) or 4-bit (16 colours, PLAYER02's costume)
    const uint32_t kind = buffer ? rdu(rdram, buffer + 4u) : 0u;
    const uint32_t palBytes = kind == 0x1408u ? 1024u : kind == 0x0848u ? 64u : 0u;
    if (!buffer || rdu(rdram, buffer) != 0x54525650u || !palBytes || rdu(rdram, buffer + 12u) != 0x00400040u)
    {
        std::fprintf(stderr, "[coop] scarf texture: muffler 0x%08x texture 0x%08x unit 0x%08x buffer 0x%08x\n", muffler, texture,
                     unit, buffer);
        return 0u;
    }
    const uint32_t pixelBytes = palBytes == 1024u ? 4096u : 2048u;
    const uint8_t *pixels = rdram + ((buffer + 0x10u + palBytes) & 0x01FFFFFFu);
    const std::vector<uint8_t> &f = g_modelFile;
    for (size_t a = 0; a + 0x10u + palBytes + pixelBytes <= f.size(); a += 4u)
        if (f[a] == 'P' && f[a + 1] == 'V' && f[a + 2] == 'R' && f[a + 3] == 'T' && std::memcmp(f.data() + a + 4u, &kind, 4u) == 0 &&
            std::memcmp(f.data() + a + 0x10u + palBytes, pixels, pixelBytes) == 0)
        {
            colours = palBytes / 4u;
            return static_cast<uint32_t>(a);
        }
    std::fprintf(stderr, "[coop] scarf texture: no chunk in the model file has its pixels\n");
    return 0u;
}
// LOCAL PATCH (co-op: each player keeps their own ninjutsu and items, user 2026-11-27). Between areas the game keeps
// THE player's state (SPlayerConfig, 0x14 bytes: CPlayer +0x32c HP, +0x330, +0x624, +0x630 byte (the ninjutsu), +0x634;
// CPlayer::SavePlayerConfig 0x24ec80 when the area's characters are deleted, LoadPlayerConfig 0x24ecb0 in
// ApplyPlayerConfig when GameSystem +0x15c says one was kept). Player 2 never got any: a new area started them with
// none (no ninjutsu). Player 2's own is kept here when their CPlayer is deleted and given back when the next player 2 is
// made, whenever the game gives player 1 theirs; the first time, player 2 starts with a copy of player 1's.
namespace
{
    struct P2Config { uint32_t hp, w330, w624; uint8_t b630; uint32_t w634; bool valid; };
    P2Config g_p2Config = {0u, 0u, 0u, 0u, 0u, false};
}
static void p2ConfigSave(uint8_t *rdram, uint32_t player)
{
    g_p2Config.hp = rdu(rdram, player + 0x32Cu);
    g_p2Config.w330 = rdu(rdram, player + 0x330u);
    g_p2Config.w624 = rdu(rdram, player + 0x624u);
    g_p2Config.b630 = rdram[(player + 0x630u) & 0x01FFFFFFu];
    g_p2Config.w634 = rdu(rdram, player + 0x634u);
    g_p2Config.valid = true;
}
static void p2ConfigLoad(uint8_t *rdram, uint32_t player)
{
    const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
    if (!game || rdu(rdram, game + 0x15Cu) == 0u)
    {
        g_p2Config.valid = false; // (a new game or a retry from the start: everyone starts fresh, as player 1 does)
        return;
    }
    P2Config c = g_p2Config;
    if (!c.valid)
    {
        const uint32_t cfg = rdu(rdram, game + 0x160u);
        if (!cfg)
            return;
        c = {rdu(rdram, cfg), rdu(rdram, cfg + 4u), rdu(rdram, cfg + 8u), rdram[(cfg + 0xCu) & 0x01FFFFFFu], rdu(rdram, cfg + 0x10u), true};
    }
    const auto w = [&](uint32_t off, uint32_t v) { std::memcpy(rdram + ((player + off) & 0x01FFFFFFu), &v, 4u); };
    w(0x32Cu, c.hp ? c.hp : 10u); // (as LoadPlayerConfig: no health left = 10)
    w(0x330u, c.w330);
    w(0x624u, c.w624);
    rdram[(player + 0x630u) & 0x01FFFFFFu] = c.b630;
    w(0x634u, c.w634);
    std::fprintf(stderr, "[coop] player 2 keeps their own items and ninjutsu (%s)\n", g_p2Config.valid ? "their own" : "a copy of player 1's");
}
void ps2xCoopSpawnStep(uint8_t *rdram, uint32_t self, uint32_t v0, uint32_t *c)
{
    // c: function, a0, a1, a2, a3, t0 (function 0 = nothing to call)
    struct Call { uint32_t &fn, &a0, &a1, &a2, &a3, &t0; } callRef{c[0], c[1], c[2], c[3], c[4], c[5]};
    Call *call = &callRef;
    call->fn = 0;
    if (!coopP2())
        return;
    auto newPlayer = [&]() {
        g_p2Step = 1;
        // LOCAL PATCH (Retry froze, 2026-11-26): malloc (0x35b308), not operator new: out of memory, operator new throws
        // (nothing catches it: the game thread stops on a black screen); malloc returns 0 and the steps fall back.
        // The game frees these with operator delete = free, so either way is fine for it.
        call->fn = 0x35B308u; // malloc
        call->a0 = 0x6D0u;
    };
    if (g_p2Step == 20) // a destroyed view's model data was freed: now its file copy
    {
        g_p2Step = 0;
        if (g_p2FreeingFile)
        {
            call->fn = 0x180590u; // operator delete
            call->a0 = g_p2FreeingFile;
            g_p2FreeingFile = 0;
            return;
        }
    }
    if (g_p2Step == 0)
    {
        // Only once the player 2 that used them has been destroyed (ps2xCoopPlayerGone clears g_coopP2); otherwise
        // they wait for the next view.
        size_t k = 0;
        while (k < g_p2Free.size() && g_p2Free[k].owner && g_p2Free[k].owner == g_coopP2)
            ++k;
        if (k < g_p2Free.size())
        {
            const P2Copies f = g_p2Free[k];
            g_p2Free.erase(g_p2Free.begin() + static_cast<std::ptrdiff_t>(k));
            g_p2Step = 20;
            g_p2FreeingFile = f.file;
            std::fprintf(stderr, "[coop] player 2's old model freed (data 0x%08x, file 0x%08x)\n", f.model, f.file);
            if (f.model)
            {
                call->fn = 0x39CE90u; // MlMultiModelData::~MlMultiModelData, and delete it (a1 = 1), as the game does
                call->a0 = f.model;
                call->a1 = 1u;
                return;
            }
            return ps2xCoopSpawnStep(rdram, self, 0u, c);
        }
        extern uint32_t g_coopP1;
        if (g_coopP2 && g_p2View == self && g_coopP1 == rdu(rdram, self + 0x48u))
            return; // this player 1's player 2 exists (a retry or a new stage makes a new player 1)
        if (g_p2View == self && g_p2Model)
        {
            newPlayer(); // same view (its model is still loaded): player 2's green model is used again
            return;
        }
        g_p2View = self;
        g_p2Model = g_p2File = g_p2FileRaw = 0;
        if (!g_modelFile.empty() && g_modelFileGuest == rdu(rdram, self + 0x44u) && !ps2xEnvOn_PS2X_COOP_SHARED_MODEL())
        {
            g_p2Step = 10; // player 2's own model first
            call->fn = 0x35B308u; // malloc (see newPlayer)
            call->a0 = static_cast<uint32_t>(g_modelFile.size() + 64u);
            return;
        }
        newPlayer();
        return;
    }
    if (g_p2Step == 10) // the file copy's buffer
    {
        if (!v0)
        {
            std::fprintf(stderr, "[coop] player 2's model: no memory for a copy, sharing player 1's\n");
            newPlayer();
            return;
        }
        g_p2FileRaw = v0;
        g_p2CopiesView = self;
        g_p2File = (v0 + 15u) & ~15u;
        std::memcpy(rdram + (g_p2File & 0x01FFFFFFu), g_modelFile.data(), g_modelFile.size());
        uint32_t colours = 0u;
        const uint32_t off = scarfPaletteOffset(rdram, rdu(rdram, self + 0x48u), colours);
        if (off)
        {
            // the palette right after the PVRT header: 256 or 16 RGBA entries, red and green swapped
            uint8_t *pal = rdram + ((g_p2File + off + 0x10u) & 0x01FFFFFFu);
            // (2026-11-27, user: the white-haired character looked the same for both players - swapping red and green
            // leaves white and grey as they are) coloured entries swap red and green as before (Hotsuma's red scarf ->
            // green); white / grey ones get a green tint of the same brightness (a white tassel -> pale green)
            for (uint32_t e = 0; e < colours; ++e)
            {
                uint8_t *px = pal + e * 4;
                const int hi = std::max({px[0], px[1], px[2]}), lo = std::min({px[0], px[1], px[2]});
                if (hi - lo > 48)
                    std::swap(px[0], px[1]);
                else
                {
                    // (all three characters: Hotsuma's red scarf swaps; the two grey tassels, PLAYER01 #969696-#b2b2b2
                    // and PLAYER02 #96908c-#b9b5b2, get a clear green, brighter than the grey so it reads as green)
                    px[0] = static_cast<uint8_t>(hi * 25 / 100);
                    px[1] = static_cast<uint8_t>(std::min(255, hi * 115 / 100));
                    px[2] = static_cast<uint8_t>(hi * 35 / 100);
                }
            }
            std::fprintf(stderr, "[coop] player 2's scarf: green (palette at +0x%x)\n", off);
        }
        else
            std::fprintf(stderr, "[coop] player 2's scarf: texture not found, stays red\n");
        g_p2Step = 11;
        call->fn = 0x35B308u; // malloc
        call->a0 = 0x4Cu; // MlMultiModelData
        return;
    }
    if (g_p2Step == 15) // (no memory for the model data: the file copy was freed) player 1's model is shared
    {
        newPlayer();
        return;
    }
    if (g_p2Step == 11)
    {
        if (!v0)
        {
            std::fprintf(stderr, "[coop] player 2's model: no memory, sharing player 1's\n");
            g_p2Step = 15;
            call->fn = 0x35B360u; // free the file copy
            call->a0 = g_p2FileRaw;
            g_p2FileRaw = g_p2File = 0u;
            g_p2CopiesView = 0u;
            return;
        }
        g_p2Model = v0;
        g_p2Step = 12;
        call->fn = 0x39CE20u; // MlMultiModelData::MlMultiModelData
        call->a0 = v0;
        return;
    }
    if (g_p2Step == 12)
    {
        g_p2Step = 13;
        call->fn = 0x39D620u; // MlMultiModelData::Load
        call->a0 = g_p2Model;
        call->a1 = g_p2File;
        return;
    }
    if (g_p2Step == 13)
    {
        g_p2Step = 14;
        call->fn = 0x25D6A0u; // ActionCharacterLoaded
        call->a0 = g_p2Model;
        return;
    }
    if (g_p2Step == 14)
    {
        newPlayer();
        return;
    }
    if (g_p2Step == 1)
    {
        if (!v0)
        {
            g_p2Step = 0;
            std::fprintf(stderr, "[coop] player 2: out of memory\n");
            return;
        }
        g_coopP2 = v0;
        const uint32_t pos = (self + 0x50u) & 0x01FFFFFFu;
        g_p2SavedX = rdf(rdram, pos);
        static const float offset = []() { const char *e = std::getenv("PS2X_COOP_P2_OFFSET"); return e ? static_cast<float>(std::atof(e)) : 20.0f; }();
        wrf(rdram, pos, g_p2SavedX + offset);
        g_p2Step = 2;
        call->fn = 0x24A320u; // CPlayer::CPlayer
        call->a0 = v0;
        call->a1 = self + 0x50u;
        call->a2 = self + 0x60u;
        call->a3 = 1u; // pad 1
        call->t0 = g_p2Model ? g_p2Model : rdu(rdram, self + 0x40u); // player 2's own model, else player 1's
        return;
    }
    if (g_p2Step == 2)
    {
        wrf(rdram, (self + 0x50u) & 0x01FFFFFFu, g_p2SavedX);
        g_p2Step = 0;
        p2ConfigLoad(rdram, g_coopP2);
        // (2026-11-27, user: player 2's ninjutsu box never showed) player 2's HUD was made with player 1 as THE player:
        // its last-shown scroll count / ninjutsu (DrawPlayerInfo +0x120 / +0x122) are player 1's, so player 2's same
        // ninjutsu was never "new" and the box was never set up. Reset, so CheckRoll shows player 2's own next frame.
        {
            const uint32_t hud = rdu(rdram, g_coopP2 + 0x430u);
            if (hud && rdu(rdram, hud + 0x30u) == 0x004800C0u)
            {
                const uint16_t unset = 0xFFFFu;
                std::memcpy(rdram + ((hud + 0x120u) & 0x01FFFFFFu), &unset, 2u);
                std::memcpy(rdram + ((hud + 0x122u) & 0x01FFFFFFu), &unset, 2u);
                // (2026-11-28, trace: player 2's scroll stayed at its first step, capacity 0) its DrawMakimono was made with
                // player 1's scroll count as already shown (+0x50): with player 2's count the same, SetRollNum saw no
                // change and returned before setting the scroll up (capacity +0x6a0, roll-out). Shown count 0: the first
                // CheckRoll sets it up as a first pick-up does.
                const uint32_t mk = rdu(rdram, hud + 0x11Cu);
                if (mk)
                {
                    const int16_t none = 0;
                    std::memcpy(rdram + ((mk + 0x50u) & 0x01FFFFFFu), &none, 2u);
                    // (and its ninjutsu kind shown, +0x7b8: made as player 1's, so SetRollKind saw no change either and
                    // the kind icon never rolled in)
                    std::memcpy(rdram + ((mk + 0x7B8u) & 0x01FFFFFFu), &none, 2u);
                }
            }
        }
        extern uint32_t g_coopP1;
        g_coopP1 = rdu(rdram, self + 0x48u);
        extern void ps2xCoopP2CameraReset();
        ps2xCoopP2CameraReset();
        extern void ps2xCoopP2CamStateReset();
        ps2xCoopP2CamStateReset();
        std::fprintf(stderr, "[coop] player 2 made: CPlayer 0x%08x (player 1 0x%08x), model 0x%08x\n", g_coopP2,
                     rdu(rdram, self + 0x48u), g_p2Model);
    }
}

// ---- Player 2's camera = the game's own camera (CCameraControl, CStageChara +0x3cc, 0x6f0 bytes) run a second time
// each frame, after pass A's ExecMain: player 1's camera state (the object's body from +0x34, past the task links, and
// StageCntl's HyCamera +0x10..+0xa0) is put aside, player 2's is put in, "the player" (CStageChara +0x3d0) is player 2
// (so the camera follows player 2 and reads player 2's pad: GetPadId), the camera's Main (vtable +0x10) and MainOut
// (+0x14) run, the result is kept as player 2's state and player 1's is put back. Wall avoidance, recentring, lock-on
// and the camera stick all work for player 2 as they do for player 1. Pass B draws with player 2's HyCamera state.
namespace
{
    constexpr uint32_t kCamBody = 0x34u, kCamSize = 0x6F0u;
    constexpr uint32_t kHyCamFrom = 0x10u, kHyCamTo = 0xA0u;
    uint8_t g_p1CamBody[kCamSize], g_p2CamBody[kCamSize];
    uint8_t g_p1HyCam[kHyCamTo], g_p2HyCam[kHyCamTo];
    bool g_p2CamStateInit = false;
    bool g_p2CamResyncBody = false; // player 2's control body to be taken from player 1's at the next camera run
    int g_p2CamRunStep = 0;
    uint32_t g_p2CamCtl = 0, g_p2CamChara = 0, g_p2CamHy = 0, g_p2CamP1 = 0;
    uint32_t stageChara(uint8_t *rdram)
    {
        const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
        const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
        return cntl ? rdu(rdram, cntl + 0x12Cu) : 0u;
    }
    uint32_t stageHyCamera(uint8_t *rdram)
    {
        const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
        const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
        return cntl ? rdu(rdram, cntl + 0xECu) : 0u;
    }
    void copyIn(uint8_t *rdram, uint32_t addr, const uint8_t *src, uint32_t from, uint32_t to)
    {
        std::memcpy(rdram + ((addr + from) & 0x01FFFFFFu), src + from, to - from);
    }
    void copyOut(uint8_t *rdram, uint32_t addr, uint8_t *dst, uint32_t from, uint32_t to)
    {
        std::memcpy(dst + from, rdram + ((addr + from) & 0x01FFFFFFu), to - from);
    }
}
bool ps2xCoopPlayersValid(uint8_t *rdram);
// (2026-11-27, user screenshot after a teleport: player 2's half looked through a wall, both HUDs on it) a reset left
// player 2 with no camera state until the next camera run, and pass B fell back to the split test's view (player 1's
// camera swung half round). Now player 2's camera starts again at once from player 1's current camera: the stage
// camera's HyCamera state now (pass B shows it unchanged), and the next camera run takes player 1's control body.
void ps2xCoopP2CamStateReset()
{
    g_p2CamStateInit = false;
    extern uint8_t *g_coopRdram;
    uint8_t *rdram = g_coopRdram;
    if (!rdram || !g_splitGp || g_p2CamRunStep != 0)
        return;
    const uint32_t hy = stageHyCamera(rdram);
    if (!hy)
        return;
    copyOut(rdram, hy, g_p2HyCam, kHyCamFrom, kHyCamTo);
    g_p2CamResyncBody = true;
    g_p2CamStateInit = true;
}
// LOCAL PATCH (co-op mouse camera, 2026-11-26): true while player 2's camera runs (ps2xCoopCamStep), so the mouse hooks
// (ps2_runtime.cpp ps2xMouseAimX / Y) can give the mouse to the camera of whoever has the keyboard and mouse.
bool ps2xCoopP2CameraRunning() { return g_p2CamRunStep != 0; }

// LOCAL PATCH (co-op stage end, user 2026-11-26: "at the end of the stage you fall into a pit and die no matter what").
// CPlayer::MainOutControlLand (0x24bb50) hands the floor under the player (+0x224, its attribute) and the player's
// place to StageCntl every frame (SetStageCntlAttr -> StageCntl +0x90, SetStageCntlPos). An area ends when that floor
// is an exit (attribute bits 24-27 = 3: ExitStage::Main 0x2d67b0 then tells StageCntl, the next area loads). Every
// CPlayer does it, player 2 last, so player 2's floor replaced player 1's each frame: the exit was never seen, both
// players fell to the pit's bottom and died. Now only THE player (CStageChara +0x3d0) hands its floor and place over;
// the partner hands over only an exit floor, so either player reaching the exit ends the area. false = skip both calls.
bool ps2xCoopLandWrite(uint8_t *rdram, uint32_t player)
{
    extern uint32_t g_coopP2;
    if (!g_coopP2 || !g_splitGp || !rdram || !player)
        return true;
    const uint32_t chara = stageChara(rdram);
    const uint32_t thePlayer = chara ? rdu(rdram, chara + 0x3D0u) : 0u;
    if (!thePlayer || player == thePlayer)
        return true;
    const uint32_t attr = rdu(rdram, player + 0x224u);
    if (((attr >> 24) & 0xFu) == 3u)
    {
        const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
        const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
        if (cntl)
        {
            std::memcpy(rdram + ((cntl + 0x90u) & 0x01FFFFFFu), &attr, 4u);
            static uint32_t s_logged = 0;
            if (s_logged != cntl)
            {
                s_logged = cntl;
                std::fprintf(stderr, "[coop] the partner reached the area exit: the area ends\n");
            }
        }
    }
    return false;
}
// TATE camera for player 2 (ps2xCoopCamTateSkip): made in player 2's camera run
namespace
{
    bool g_camTatePendStart = false, g_camTatePendEnd = false, g_camTateOn = false;
    uint32_t g_camTateLevel = 0;
}
// The hook at 0x233c5c: c = function, a0, a1 (function 0 = go on).
void ps2xCoopNoteTask(uint32_t task);
void ps2xCoopCamStep(uint8_t *rdram, uint32_t *c)
{
    c[0] = 0;
    if (g_p2CamRunStep == 0)
        ps2xCoopNoteTask(0u); // player 1's camera back in StageCntl's camera first (it may still hold player 2's)
    if (g_p2CamRunStep == 0)
    {
        if (!ps2xSplitFrameA() || !g_splitGp || !ps2xCoopPlayersValid(rdram))
            return;
        extern uint32_t g_coopP2;
        const uint32_t chara = stageChara(rdram);
        const uint32_t ctl = chara ? rdu(rdram, chara + 0x3CCu) : 0u;
        const uint32_t hy = stageHyCamera(rdram);
        if (!ctl || !hy || rdu(rdram, ctl + 0x30u) != 0x00476230u) // a CCameraControl
            return;
        g_p2CamCtl = ctl, g_p2CamChara = chara, g_p2CamHy = hy;
        g_p2CamP1 = rdu(rdram, chara + 0x3D0u);
        copyOut(rdram, ctl, g_p1CamBody, kCamBody, kCamSize);
        copyOut(rdram, hy, g_p1HyCam, kHyCamFrom, kHyCamTo);
        if (!g_p2CamStateInit || g_p2CamResyncBody)
        {
            if (!g_p2CamStateInit)
                std::memcpy(g_p2HyCam, g_p1HyCam, sizeof(g_p2HyCam));
            g_p2CamStateInit = true;
            g_p2CamResyncBody = false;
            std::memcpy(g_p2CamBody, g_p1CamBody, sizeof(g_p2CamBody));
            // (and it snaps behind player 2 at once: CCameraManage +0x470 = 3, as ResetViewPos 0x2e52e0)
            const uint16_t snap = 3u;
            std::memcpy(g_p2CamBody + (0x470u - kCamBody), &snap, 2u);
        }
        copyIn(rdram, ctl, g_p2CamBody, kCamBody, kCamSize);
        copyIn(rdram, hy, g_p2HyCam, kHyCamFrom, kHyCamTo);
        std::memcpy(rdram + ((chara + 0x3D0u) & 0x01FFFFFFu), &g_coopP2, 4u);
        g_p2CamRunStep = 5; // (player 2's TATE camera calls first, then Main)
    }
    if (g_p2CamRunStep == 5)
    {
        g_p2CamRunStep = 6;
        if (g_camTatePendStart)
        {
            g_camTatePendStart = false;
            c[0] = 0x251050u; // CCameraControl::StartBeKilled(level)
            c[1] = g_p2CamCtl;
            c[2] = g_camTateLevel;
            return;
        }
    }
    if (g_p2CamRunStep == 6)
    {
        g_p2CamRunStep = 7;
        if (g_camTateOn)
        {
            c[0] = 0x251330u; // CCameraControl::ProcessBeKilled
            c[1] = g_p2CamCtl;
            return;
        }
    }
    if (g_p2CamRunStep == 7)
    {
        g_p2CamRunStep = 8;
        if (g_camTatePendEnd)
        {
            g_camTatePendEnd = false;
            c[0] = 0x2512D0u; // CCameraControl::EndBeKilled
            c[1] = g_p2CamCtl;
            return;
        }
    }
    if (g_p2CamRunStep == 8)
    {
        g_p2CamRunStep = 1;
        c[0] = rdu(rdram, rdu(rdram, g_p2CamCtl + 0x30u) + 0x10u); // Main
        c[1] = g_p2CamCtl;
        return;
    }
    if (g_p2CamRunStep == 1)
    {
        g_p2CamRunStep = 2;
        c[0] = rdu(rdram, rdu(rdram, g_p2CamCtl + 0x30u) + 0x14u); // MainOut
        c[1] = g_p2CamCtl;
        return;
    }
    if (g_p2CamRunStep == 2)
    {
        copyOut(rdram, g_p2CamCtl, g_p2CamBody, kCamBody, kCamSize);
        copyOut(rdram, g_p2CamHy, g_p2HyCam, kHyCamFrom, kHyCamTo);
        copyIn(rdram, g_p2CamCtl, g_p1CamBody, kCamBody, kCamSize);
        copyIn(rdram, g_p2CamHy, g_p1HyCam, kHyCamFrom, kHyCamTo);
        std::memcpy(rdram + ((g_p2CamChara + 0x3D0u) & 0x01FFFFFFu), &g_p2CamP1, 4u);
        g_p2CamRunStep = 0;
    }
}
// Pass B: player 2's HyCamera state (eye, target, roll, fov, matrix) for the stage camera; false = none yet.
bool ps2xCoopP2HyCam(uint8_t *rdram, uint32_t hy, bool put)
{
    if (!g_p2CamStateInit)
        return false;
    if (put)
        copyIn(rdram, hy, g_p2HyCam, kHyCamFrom, kHyCamTo);
    return true;
}

// (debug, PS2X_DOOR_LOG) PutDoor::Main: each door's state when it changes (+0x1b4 state, +0x1c8 mode 0/1 approach/2
// enemies, +0x1b0 approached, +0x1d0 enemy sets).
void ps2xDoorLog(uint8_t *rdram, uint32_t door)
{
    static const bool on = std::getenv("PS2X_DOOR_LOG") != nullptr;
    if (!on)
        return;
    static uint32_t doors[32], last[32];
    static int n = 0;
    const uint32_t state = rdu(rdram, door + 0x1B4u) | (rdu(rdram, door + 0x1C8u) << 8) | (rdu(rdram, door + 0x1B0u) << 16);
    int i = 0;
    for (; i < n; ++i)
        if (doors[i] == door)
            break;
    if (i == n)
    {
        if (n >= 32)
            return;
        doors[n] = door;
        last[n] = ~0u;
        ++n;
    }
    if (last[i] == state)
        return;
    last[i] = state;
    std::fprintf(stderr, "[door] 0x%08x state %u mode %u approached %u enemy sets %u\n", door, state & 0xFFu, (state >> 8) & 0xFFu,
                 state >> 16, rdu(rdram, door + 0x1D0u));
}

// ---- Enemies go after both players. GetStagePlayer() (0x2d92c0, ~300 callers, mostly enemies, their bullets and
// bosses) gives player 1. While MlTask::MainEntry runs an object's Main / MainOut (the task is noted here), an object
// that is a character in the world (CObjectBase: model data +0x2a0, position +0x250) gets the nearer living player
// instead; each object keeps its choice until the other player is clearly nearer, so enemies do not flip between them.
// The players themselves, the camera, the HUD and everything outside ExecMain still get player 1.
namespace
{
    uint32_t g_curTask = 0;
    struct TargetChoice
    {
        uint32_t task;
        uint32_t player;
        uint32_t holdUntil; // aggro: no switching by distance before this frame
        uint32_t lastFrame; // when it last asked (status log)
        float distP1, distP2;
    };
    uint32_t g_coopFrame = 0; // counted once a frame (RootMain, ps2xCoopStatusLog)
    TargetChoice g_choices[256];
    uint32_t g_choiceNext = 0;
    bool finite3(const float *v)
    {
        for (int i = 0; i < 3; ++i)
            if (!(v[i] > -1e6f && v[i] < 1e6f))
                return false;
        return true;
    }
}
// While player 2's own Main / MainOut runs (and only then), StageCntl's HyCamera holds player 2's camera state: the
// game turns the stick into a world direction with that camera (CPlayer::MainControlStick1Calculate ->
// GetStageCntlCamera / GetMatrix), so player 2 moves relative to their own view, not player 1's.
bool ps2xCoopP2CamSwap(uint8_t *rdram, bool in);
void ps2xCoopNoteTask(uint32_t task)
{
    extern uint8_t *g_coopRdram;
    extern uint32_t g_coopP2;
    if (g_coopRdram)
    {
        if (g_curTask == g_coopP2 && task != g_coopP2)
            ps2xCoopP2CamSwap(g_coopRdram, false);
        if (task == g_coopP2 && g_coopP2 && g_curTask != g_coopP2)
            ps2xCoopP2CamSwap(g_coopRdram, true);
    }
    g_curTask = task;
}
// ---- Co-op DualSense rumble per player (ps2_dualsense.cpp ps2xHapticPulse asks). The rumble effects come from the
// player's animation states and footstep sounds, raised while that player's object (or something it owns, MlTask parent
// +0x28) runs. The DualSense reads as Controller 1, so it belongs to the player who has Controller 1 in the side select:
// an effect raised by the OTHER player is skipped. Effects with no player behind them (enemies, the game) play as before.
uint32_t ps2xCoopPortMask(int port);
bool ps2xCoopHapticForPad()
{
    extern uint8_t *g_coopRdram;
    extern uint32_t g_coopP1, g_coopP2;
    if (!g_coopRdram || !g_coopP2 || !ps2xCoopPlayersValid(g_coopRdram))
        return true;
    int source = 0;
    uint32_t task = g_curTask;
    for (int depth = 0; depth < 8 && task; ++depth)
    {
        if (task == g_coopP2) { source = 2; break; }
        if (task == g_coopP1) { source = 1; break; }
        task = rdu(g_coopRdram, task + 0x28u);
    }
    if (!source)
        return true;
    const int owner = (ps2xCoopPortMask(0) & 1u) ? 1 : (ps2xCoopPortMask(1) & 1u) ? 2 : 0;
    return !owner || source == owner;
}

static uint32_t targetPlayerImpl(uint8_t *rdram, uint32_t player, int &why)
{
    why = 0;
    extern uint32_t g_coopP1, g_coopP2;
    const uint32_t task = g_curTask;
    if (!task || player != g_coopP1 || !ps2xCoopPlayersValid(rdram))
    {
        why = !task ? 1 : 2;
        return player;
    }
    // a player and everything it owns (scarf, shuriken, effects: tasks under it, MlTask parent +0x28) get that player
    {
        uint32_t t = task;
        for (int depth = 0; depth < 8 && t; ++depth)
        {
            if (t == g_coopP2)
            {
                why = 3;
                return g_coopP2;
            }
            if (t == g_coopP1)
            {
                why = 4;
                return player;
            }
            t = rdu(rdram, t + 0x28u);
        }
    }
    const uint32_t vt = rdu(rdram, task + 0x30u);
    if (vt == 0x00476230u || vt == 0x004800C0u || vt == 0x00475F90u) // camera, HUD, a player
    {
        why = 5;
        return player;
    }
    // LOCAL PATCH (2026-11-26, "at the end of the stage you fall into a pit and die"): only ENEMIES get the nearest
    // player. The old test ("has a model and a position") also caught map objects - falling / appearing floors
    // (PutRakkaYuka::CallUnderTouch, PutAreaAppearYuka), waterfalls, floods, SE areas - that ask GetStagePlayer() who is
    // standing on them; one stuck on player 2 never reacted to player 1, who then dropped into the pit. Enemies are
    // known by construction: CEnemyBase::CEnemyBase / ~CEnemyBase fill a registry (runner_patches.py section 29). The
    // asking task is the enemy itself or something under it (a boss's parts, attack controllers, bullets).
    extern bool ps2xCoopIsEnemy(uint32_t object);
    uint32_t subject = task;
    for (int depth = 0; depth < 6 && subject >= 0x100000u && subject < 0x02000000u && !ps2xCoopIsEnemy(subject); ++depth)
        subject = rdu(rdram, subject + 0x28u);
    if (subject < 0x100000u || subject >= 0x02000000u || !ps2xCoopIsEnemy(subject))
    {
        why = 6;
        return player; // not an enemy: map objects, floors, systems keep THE player
    }
    float pos[3], a[3], b[3];
    for (int i = 0; i < 3; ++i)
    {
        pos[i] = rdf(rdram, (subject & 0x01FFFFFFu) + 0x3B0u + 4u * i);
        a[i] = rdf(rdram, (g_coopP1 & 0x01FFFFFFu) + 0x3B0u + 4u * i);
        b[i] = rdf(rdram, (g_coopP2 & 0x01FFFFFFu) + 0x3B0u + 4u * i);
    }
    if (!finite3(pos))
    {
        why = 7;
        return player;
    }
    const bool p1Alive = static_cast<int32_t>(rdu(rdram, g_coopP1 + 0x32Cu)) > 0;
    const bool p2Alive = static_cast<int32_t>(rdu(rdram, g_coopP2 + 0x32Cu)) > 0;
    auto d2 = [&](const float *p) { float s = 0; for (int i = 0; i < 3; ++i) s += (p[i] - pos[i]) * (p[i] - pos[i]); return s; };
    const float da = d2(a), db = d2(b);
    TargetChoice *choice = nullptr;
    for (TargetChoice &c : g_choices)
        if (c.task == subject)
        {
            choice = &c;
            break;
        }
    if (!choice)
    {
        choice = &g_choices[g_choiceNext++ % 256u];
        choice->task = subject;
        choice->player = da <= db ? g_coopP1 : g_coopP2;
        choice->holdUntil = 0;
    }
    choice->lastFrame = g_coopFrame;
    choice->distP1 = std::sqrt(da);
    choice->distP2 = std::sqrt(db);
    // switch only when the other player is clearly nearer (distance below 70%: 0.49 squared), and not while the enemy
    // is set on a player that hurt it (aggro, a few seconds)
    if (g_coopFrame < choice->holdUntil)
        ;
    else if (choice->player == g_coopP1 && db < da * 0.49f)
        choice->player = g_coopP2;
    else if (choice->player == g_coopP2 && da < db * 0.49f)
        choice->player = g_coopP1;
    if (choice->player == g_coopP2 && !p2Alive)
        choice->player = g_coopP1;
    // (2026-11-29, online) hosting with no guest connected: player 2 is away (hidden, ps2xCoopOnlineAwayStep) and is
    // not a target, so it is not killed before its player arrives
    {
        extern bool ps2xNetOnlineView();
        extern bool ps2xNetHosting();
        extern bool ps2xLockstepPeerGone(); // (lockstep: the guest left - player 2 stands still, not a target)
        if (choice->player == g_coopP2 && p1Alive && ((ps2xNetOnlineView() && !ps2xNetHosting()) || ps2xLockstepPeerGone()))
            choice->player = g_coopP1;
    }
    if (choice->player == g_coopP1 && !p1Alive && p2Alive)
        choice->player = g_coopP2;
    extern uint32_t g_coopTargetCount[2];
    ++g_coopTargetCount[choice->player == g_coopP2 ? 1 : 0];
    why = choice->player == g_coopP2 ? 9 : 8;
    return choice->player;
}

// (debug, PS2X_TARGET_LOG) why each GetStagePlayer answer was what it was, every 5 s, with the object kinds (vtables).
uint32_t ps2xCoopTargetPlayer(uint8_t *rdram, uint32_t player)
{
    int why = 0;
    const uint32_t result = targetPlayerImpl(rdram, player, why);
    static const bool on = std::getenv("PS2X_TARGET_LOG") != nullptr;
    if (!on)
        return result;
    static uint32_t counts[10] = {};
    static std::map<uint64_t, uint32_t> kinds; // (why << 32 | vtable) -> calls
    ++counts[why];
    if (g_curTask)
        ++kinds[(static_cast<uint64_t>(why) << 32) | rdu(rdram, g_curTask + 0x30u)];
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(5))
    {
        last = now;
        static const char *const names[10] = {"?", "no task", "not P1", "P2's own", "P1's own", "camera/HUD/player",
                                              "not a character", "bad position", "-> P1", "-> P2"};
        std::fprintf(stderr, "[target]");
        for (int k = 1; k < 10; ++k)
            if (counts[k])
                std::fprintf(stderr, " %s %u;", names[k], counts[k]);
        std::fprintf(stderr, "\n");
        std::vector<std::pair<uint32_t, uint64_t>> top;
        for (const auto &kv : kinds)
            top.push_back({kv.second, kv.first});
        std::sort(top.rbegin(), top.rend());
        for (size_t k = 0; k < top.size() && k < 12; ++k)
            std::fprintf(stderr, "[target]   %-17s vtable 0x%08x: %u\n", names[top[k].second >> 32], static_cast<uint32_t>(top[k].second), top[k].first);
        std::memset(counts, 0, sizeof(counts));
        kinds.clear();
    }
    return result;
}

// ---- Death rules (user's spec): a dead player stays down until the end of the stage; the game is over only when both
// are. The game ends the stage when "the player" (CStageChara +0x3d0) is dead (StageMain::GetPlayerActivation ->
// CStageChara::CheckPlayerAlive -> CPlayer +0x46c). So when player 1 falls and player 2 still stands, player 2 becomes
// "the player"; while only one is standing the screen is whole (that player's view). Dead = CPlayer +0x46c set.
uint8_t *g_coopRdram = nullptr;
uint32_t ps2xCoopRegisteredPlayer(uint8_t *rdram)
{
    const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
    const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
    const uint32_t chara = cntl ? rdu(rdram, cntl + 0x12Cu) : 0u;
    return chara ? rdu(rdram, chara + 0x3D0u) : 0u;
}
// LOCAL PATCH (clean teleport, user 2026-11-27: "it should always be a clean teleport" - a moved player kept their fall
// speed, landed through the floor and fell again). Puts a player beside another standing one: same height (they stand on
// the floor there), the movement vector (CObjectBase +0x3e0, what gravity is added to: MainOut 0x251c70) zeroed, and
// player 2's camera started again from there.
void ps2xCoopPlayerGone(uint8_t *rdram, uint32_t player);
// LOCAL PATCH (co-op, user 2026-11-27: "this has got to work vice versa"): both players' positions over the last half
// second (ps2xCoopFrame), so the black wall can tell who just walked through it and which way.
namespace
{
    float g_posHist[2][32][3];
float g_posHistSlow[2][32][3];
    uint32_t g_posHistN = 0;
}
static void notePositions(uint8_t *rdram, uint32_t p1, uint32_t p2)
{
    const uint32_t players[2] = {p1, p2};
    const uint32_t slot = g_posHistN % 32u;
    for (int i = 0; i < 2; ++i)
        for (uint32_t j = 0; j < 3u; ++j)
            g_posHist[i][slot][j] = rdf(rdram, (players[i] & 0x01FFFFFFu) + 0x3B0u + 4u * j);
    // (2026-11-28) a slower history too: one place every 8 frames, 32 of them (about 4 seconds), for the black wall's
    // "which side is new" (half a second was fooled by a player who had turned back towards the wall)
    if ((g_posHistN & 7u) == 0u)
    {
        const uint32_t slow = (g_posHistN / 8u) % 32u;
        for (int i = 0; i < 2; ++i)
            for (uint32_t j = 0; j < 3u; ++j)
                g_posHistSlow[i][slow][j] = g_posHist[i][slot][j];
    }
    ++g_posHistN;
}
// (x, y, z) = the other player's place (y: where their floor is); (sx, sz) = which way to stand off them (any length).
// (2026-11-27, user screenshot: player 2 floated, a long green streak above them, then landed) the scarf (CPlayerMuffler,
// CPlayer +0x6c4: strands of points at +4, their speeds at +8, +0xc points a strand, +0x10 strands - as
// ResetMufflerPosition 0x2b8950 walks them) is moved along with the player and stilled, so it does not stretch back to
// where they were; the player is put 4 units to the side, not inside the other one.
static void cleanTeleport(uint8_t *rdram, uint32_t mover, float x, float y, float z, float sx = 1.0f, float sz = 0.0f)
{
    extern uint32_t g_coopP2;
    const uint32_t c = mover & 0x01FFFFFFu;
    float len = std::sqrt(sx * sx + sz * sz);
    if (!(len > 0.001f))
        sx = 1.0f, sz = 0.0f, len = 1.0f;
    // (1.5 to the side, not 4: next to a wall or an edge 4 could be off the floor the other player stands on)
    const float nx = x + 1.5f * sx / len, ny = y + 0.1f, nz = z + 1.5f * sz / len;
    const float dx = nx - rdf(rdram, c + 0x3B0u), dy = ny - rdf(rdram, c + 0x3B4u), dz = nz - rdf(rdram, c + 0x3B8u);
    wrf(rdram, c + 0x3B0u, nx);
    wrf(rdram, c + 0x3B4u, ny);
    wrf(rdram, c + 0x3B8u, nz);
    for (uint32_t i = 0; i < 4u; ++i)
        wrf(rdram, c + 0x3E0u + 4u * i, 0.0f);
    const uint32_t muffler = rdu(rdram, c + 0x6C4u);
    if (muffler && std::isfinite(dx) && std::isfinite(dy) && std::isfinite(dz))
    {
        const uint32_t pts = rdu(rdram, muffler + 4u), vel = rdu(rdram, muffler + 8u);
        const uint32_t n = rdu(rdram, muffler + 0xCu), strands = rdu(rdram, muffler + 0x10u);
        if (pts && vel && n && n <= 64u && strands && strands <= 16u)
            for (uint32_t k = 0; k < n * strands; ++k)
            {
                const uint32_t a = (pts + 16u * k) & 0x01FFFFFFu, b = (vel + 16u * k) & 0x01FFFFFFu;
                wrf(rdram, a, rdf(rdram, a) + dx);
                wrf(rdram, a + 4u, rdf(rdram, a + 4u) + dy);
                wrf(rdram, a + 8u, rdf(rdram, a + 8u) + dz);
                wrf(rdram, b, 0.0f);
                wrf(rdram, b + 4u, 0.0f);
                wrf(rdram, b + 8u, 0.0f);
            }
    }
    if (mover == g_coopP2)
        ps2xCoopP2CamStateReset();
    else
    {
        // (player 1 moved: their camera - the stage's CCameraControl, CStageChara +0x3cc - snaps behind them instead of
        // sweeping across the level: CCameraManage::ResetViewPos 0x2e52e0 only sets +0x470 = 3)
        const uint32_t chara = stageChara(rdram);
        const uint32_t cam = chara ? rdu(rdram, chara + 0x3CCu) : 0u;
        if (cam && rdu(rdram, cam + 0x30u) == 0x00476230u)
        {
            const uint16_t snap = 3u;
            std::memcpy(rdram + ((cam + 0x470u) & 0x01FFFFFFu), &snap, 2u);
        }
    }
}
// (2026-12-02) revive: the fallen player (g_reviveTarget) gets the game's own calls at its next CPlayer::Main (runner
// hook 29t at the entry, 0x24a710; registers put back after): SetDead(0) 0x2b4950, SetDeadStart(0) 0x2b48c0, then
// CPlayerAnimation (CPlayer +0x448)::RequestAnimationUseList(87 = STANDING, the get-up) 0x250720. One call per return
// to the hook; 0 = go on with Main. Health and place are set by ps2xCoopFrame when it starts.
uint32_t g_reviveTarget = 0;
int g_reviveStep = 0;
uint32_t g_reviveWatchStart = 0; // (trace: watch this player's flags for 2 s)
static std::atomic<int> g_respawnWho{0}, g_respawnLeft{0};
// The player waiting to come back (1 / 2, 0 = nobody) and the whole seconds left (online status to the guest).
int ps2xCoopRespawnInfo(int *secondsLeft)
{
    if (secondsLeft)
        *secondsLeft = g_respawnLeft.load(std::memory_order_relaxed);
    return g_respawnWho.load(std::memory_order_relaxed);
}
uint32_t ps2xCoopReviveStep(uint8_t *rdram, uint32_t self, uint32_t *a0, uint32_t *a1)
{
    if (!g_reviveStep || !rdram || self != g_reviveTarget)
        return 0u;
    switch (g_reviveStep)
    {
    case 1:
        g_reviveStep = 2;
        *a0 = self;
        *a1 = 0u;
        return 0x2B4950u; // CPlayer::SetDead(0)
    case 2:
        g_reviveStep = 3;
        *a0 = self;
        *a1 = 0u;
        return 0x2B48C0u; // CPlayer::SetDeadStart(0)
    case 3:
    {
        g_reviveStep = 0;
        const uint32_t anim = rdu(rdram, self + 0x448u);
        if (!anim)
            return 0u;
        // (test revive_p1c: player 1 stayed dead - the DEAD state sets SetDead(1) every frame) CAnimationBase::
        // RequestAnimation (0x257860) takes a request only above the pending one's priority (+0x34), and the death left a
        // high one: cleared first, so the get-up is taken
        const int32_t lowest = -1;
        std::memcpy(rdram + ((anim + 0x34u) & 0x01FFFFFFu), &lowest, 4u);
        *a0 = anim;
        *a1 = 87u; // STANDING: the get-up
        std::fprintf(stderr, "[coop] revive: player is up (get-up animation)\n");
        return 0x250720u; // CPlayerAnimation::RequestAnimationUseList
    }
    default:
        g_reviveStep = 0;
        return 0u;
    }
}

bool ps2xCoopFrame()
{
    uint8_t *rdram = g_coopRdram;
    if (!rdram || !g_splitGp)
        return true; // (not in a stage yet)
    if (!ps2xCoopPlayersValid(rdram))
        return !coopP2(); // split test without player 2: split as before
    extern uint32_t g_coopP1, g_coopP2;
    // (test) PS2X_COOP_TEST_HP=<p1>,<p2>: after 10 s of co-op play each player's health is set once (1 = the next hit
    // kills), to check the death rules in a scripted run.
    {
        static const char *s_hp = std::getenv("PS2X_COOP_TEST_HP");
        static uint32_t s_frames = 0;
        if (s_hp && ++s_frames == 600u)
        {
            int hp1 = 0, hp2 = 0;
            if (std::sscanf(s_hp, "%d,%d", &hp1, &hp2) >= 1)
            {
                if (hp1 > 0)
                    std::memcpy(rdram + ((g_coopP1 + 0x32Cu) & 0x01FFFFFFu), &hp1, 4u);
                if (hp2 > 0)
                    std::memcpy(rdram + ((g_coopP2 + 0x32Cu) & 0x01FFFFFFu), &hp2, 4u);
                std::fprintf(stderr, "[coop] test: health set to %d / %d\n", hp1, hp2);
            }
        }
    }
    // (test, PS2X_COOP_TEST_HIDE=<from>,<to>: player 2 gets the "not drawn" flag from co-op frame <from> to <to>, as a
    // cutscene does; +0x46c / +0x468 are logged every 30 frames around it - does hiding make the game count it as out,
    // and does that end when it is shown again?)
    {
        static int s_from = -1, s_to = -1;
        static bool s_read = false;
        if (!s_read)
        {
            s_read = true;
            if (const char *v = std::getenv("PS2X_COOP_TEST_HIDE"))
                std::sscanf(v, "%d,%d", &s_from, &s_to);
        }
        static int s_n = 0;
        if (s_from >= 0)
        {
            ++s_n;
            const uint32_t p2 = g_coopP2 & 0x01FFFFFFu;
            if (s_n == s_from || s_n == s_to)
            {
                // the cutscene path: hidden only during the draw (g_p2CutsceneHide -> ps2xCoopHudHide)
                g_p2CutsceneHide = s_n == s_from;
                std::fprintf(stderr, "[coop] test: player 2 %s\n", s_n == s_from ? "hidden" : "shown again");
            }
            if (s_n >= s_from - 60 && s_n <= s_to + 300 && (s_n % 30) == 0)
                std::fprintf(stderr, "[coop] test hide: frame %d p2 +0x46c %u +0x468 %u flags 0x%08x\n", s_n,
                             rdu(rdram, p2 + 0x46Cu), rdu(rdram, p2 + 0x468u), rdu(rdram, p2 + 0x14u));
        }
    }
    // (test, PS2X_COOP_TEST_KILL=<frame>,<player 1|2>: that player's health is set to 0 at that co-op frame - the game's
    // own death follows; for the revive test)
    {
        // (several: "900,2;960,1")
        static std::vector<std::pair<int, int>> s_kills;
        static bool s_read = false;
        if (!s_read)
        {
            s_read = true;
            if (const char *v = std::getenv("PS2X_COOP_TEST_KILL"))
            {
                const char *p = v;
                int at = 0, who = 0, used = 0;
                while (std::sscanf(p, "%d,%d%n", &at, &who, &used) == 2)
                {
                    s_kills.emplace_back(at, who);
                    p += used;
                    if (*p == ';')
                        ++p;
                    else
                        break;
                }
            }
        }
        static int s_n = 0;
        if (!s_kills.empty())
        {
            ++s_n;
            for (const auto &[at, w] : s_kills)
                if (s_n == at)
                {
                    const uint32_t who = w == 1 ? g_coopP1 : g_coopP2;
                    const int32_t zero = 0;
                    std::memcpy(rdram + ((who + 0x32Cu) & 0x01FFFFFFu), &zero, 4u);
                    std::fprintf(stderr, "[coop] test: player %d health set to 0 (max %d)\n", w == 1 ? 1 : 2,
                                 static_cast<int32_t>(rdu(rdram, who + 0x5DCu)));
                }
        }
    }
    // (revive trace: the revived player's flags for a second after)
    {
        static uint32_t s_watch = 0, s_left = 0;
        if (g_reviveWatchStart)
            s_watch = g_reviveWatchStart, s_left = 120, g_reviveWatchStart = 0;
        if (s_left && s_watch)
        {
            if ((s_left % 6u) == 0u)
                std::fprintf(stderr, "[coop] revive watch: 468=%u 46c=%u hp=%d anim state? 0x%08x\n", rdu(rdram, s_watch + 0x468u),
                             rdu(rdram, s_watch + 0x46Cu), static_cast<int32_t>(rdu(rdram, s_watch + 0x32Cu)),
                             rdu(rdram, rdu(rdram, s_watch + 0x448u) + 0x4u));
            --s_left;
        }
    }
    const bool p1Dead = rdu(rdram, g_coopP1 + 0x46Cu) != 0u || rdu(rdram, g_coopP1 + 0x468u) != 0u;
    const bool p2Dead = rdu(rdram, g_coopP2 + 0x46Cu) != 0u || rdu(rdram, g_coopP2 + 0x468u) != 0u;
    notePositions(rdram, g_coopP1, g_coopP2);
    // (2026-11-29, online) hosting with no guest connected (not yet, or after a drop): player 2 is away - not drawn
    // (MlTask "not drawn" flag, bit 31 of +0x14, which also hides its scarf and effects) and not a target (enemies:
    // targetPlayerImpl). When the guest connects, player 2 is shown again, beside player 1.
    {
        extern bool ps2xNetOnlineView();
        extern bool ps2xNetHosting();
        static bool s_away = false;
        PS2X_NETSTATE(s_away);
        const uint32_t p2 = g_coopP2 & 0x01FFFFFFu;
        if (ps2xNetOnlineView())
        {
            const bool away = !ps2xNetHosting();
            // (not hidden: the "not drawn" flag on player 2 made the game count it as out (+0x46c / +0x468), which ended
            // the co-op frame logic - test away1..3. Not a target is what matters.)
            (void)p2;
            if (away)
            {
                if (!s_away)
                    std::fprintf(stderr, "[coop] online: player 2 is away (not a target) until the guest connects\n");
                s_away = true;
            }
            else if (s_away)
            {
                s_away = false;
                if (!p1Dead)
                {
                    const uint32_t p1 = g_coopP1 & 0x01FFFFFFu;
                    cleanTeleport(rdram, g_coopP2, rdf(rdram, p1 + 0x3B0u), rdf(rdram, p1 + 0x3B4u), rdf(rdram, p1 + 0x3B8u));
                }
                std::fprintf(stderr, "[coop] online: the guest is here - player 2 shown beside player 1\n");
            }
        }
    }
    // (2026-11-28, user: "player 2's scroll still off screen"; trace: player 2's scroll had max 0 and never left its first
    // step) a player's performance data (+0x440) lies in its model file's data; player 2's copy of the file gave a scroll
    // capacity (+0xd8) of 0 while player 1's was 3, so DrawMakimono::SetRollNum (count above the capacity) never set the
    // scroll up. Same character: player 2's capacity follows player 1's.
    {
        const uint32_t perf1 = rdu(rdram, g_coopP1 + 0x440u), perf2 = rdu(rdram, g_coopP2 + 0x440u);
        if (perf1 && perf2 && perf1 != perf2)
        {
            const uint32_t cap1 = rdu(rdram, perf1 + 0xD8u);
            if (rdu(rdram, perf2 + 0xD8u) != cap1)
            {
                std::memcpy(rdram + ((perf2 + 0xD8u) & 0x01FFFFFFu), &cap1, 4u);
                std::fprintf(stderr, "[coop] player 2's scroll capacity set to player 1's (%u)\n", cap1);
            }
        }
    }
    // (2026-11-29 test, PS2X_COOP_TEST_SCROLL=<frames>) that many frames into the split screen, player 1 gets one scroll
    // (its stock +0x634 + 1, as a pick-up ends): the frame dumps / PS2X_SCROLL_STATE show whether only player 1's HUD
    // takes it ("when you pick up a scroll, the other player gets it too").
    {
        static const int s_at = [] { const char *v = std::getenv("PS2X_COOP_TEST_SCROLL"); return v ? std::atoi(v) : 0; }();
        static int s_frames = 0;
        if (s_at > 0 && ++s_frames == s_at)
        {
            const uint32_t before1 = rdu(rdram, g_coopP1 + 0x634u), before2 = rdu(rdram, g_coopP2 + 0x634u);
            const uint32_t after1 = before1 + 1u;
            std::memcpy(rdram + ((g_coopP1 + 0x634u) & 0x01FFFFFFu), &after1, 4u);
            std::fprintf(stderr, "[coop] test: player 1 given a scroll (%u -> %u); player 2 has %u\n", before1, after1, before2);
        }
    }
    // (2026-12-05 trace, PS2X_HUD_TRACE=1) per second: how many logic frames found each player's HUD "not drawn" (bit 31
    // of +0x14), and the HUD's flags now
    {
        static const bool s_on = std::getenv("PS2X_HUD_TRACE") != nullptr;
        static uint32_t s_tick = 0, s_hidden[2] = {0u, 0u};
        if (s_on)
        {
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t hud = rdu(rdram, (i ? g_coopP2 : g_coopP1) + 0x430u);
                if (hud && (rdu(rdram, hud + 0x14u) & 0x80000000u))
                    ++s_hidden[i];
            }
            if ((++s_tick % 60u) == 0u)
            {
                const uint32_t h1 = rdu(rdram, g_coopP1 + 0x430u), h2 = rdu(rdram, g_coopP2 + 0x430u);
                std::fprintf(stderr, "[hudtrace] logic frames hidden p1 %u p2 %u | flags p1 %08x p2 %08x | hiddenTask %08x (p1hud %08x) camStep %d renderedB %d\n",
                             s_hidden[0], s_hidden[1], h1 ? rdu(rdram, h1 + 0x14u) : 0u, h2 ? rdu(rdram, h2 + 0x14u) : 0u,
                             g_hudHiddenTask, h1, g_camStep, (int)g_splitRenderedB);
                s_hidden[0] = s_hidden[1] = 0u;
            }
        }
    }
    // (2026-11-28 trace, PS2X_SCROLL_STATE=1) each player's HUD scroll once a second: shown count +0x50, roll state
    // +0x6f4 / +0x7bc, max +0x6a0, body +0x920, HUD owner +0x13c, and the player's own stock +0x634 / timer +0x64c
    {
        static const bool s_on = std::getenv("PS2X_SCROLL_STATE") != nullptr;
        static uint32_t s_tick = 0;
        if (s_on && (++s_tick % 60u) == 0u)
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t pl = i ? g_coopP2 : g_coopP1;
                const uint32_t hud = rdu(rdram, pl + 0x430u);
                const uint32_t mk = hud ? rdu(rdram, hud + 0x11Cu) : 0u;
                if (!mk)
                    continue;
                int16_t shown = 0;
                std::memcpy(&shown, rdram + ((mk + 0x50u) & 0x01FFFFFFu), 2u);
                const uint32_t owner = rdu(rdram, hud + 0x13Cu);
                std::fprintf(stderr, "[coop-scrollstate] player %d: DrawOut %u, shown %d (hud %d) state %u kind-state %u max %u body %u | owner %s | stock %u timer %u\n",
                             i + 1, g_hudDrawOutCalls[i], shown, static_cast<int>(static_cast<int16_t>(rdu(rdram, hud + 0x120u) & 0xFFFFu)), rdu(rdram, mk + 0x6F4u), rdu(rdram, mk + 0x7BCu), rdu(rdram, mk + 0x6A0u),
                             rdu(rdram, mk + 0x920u), owner == pl ? "own" : owner == (i ? g_coopP1 : g_coopP2) ? "OTHER" : "none",
                             rdu(rdram, pl + 0x634u), rdu(rdram, pl + 0x64Cu));
            }
    }
    // (2026-11-28, user: "when the pink sword TATE happened for player 1, player 2 started falling through again") a
    // trace while a TATE runs: both players' height, their +0x468 / +0x46c flags (which also switch the floor union off
    // for player 2) and how many times the union ran, every 10 frames - to see what drops player 2's floor then.
    {
        extern bool ps2xTateActive();
        static uint32_t s_tick = 0;
        // (safety net) player 2 is held at their place from the TATE's start if they drop far below it while it runs
        static bool s_tateWas = false, s_p2Noted = false;
        PS2X_NETSTATE(s_tateWas); PS2X_NETSTATE(s_p2Noted);
        static float s_p2At[3];
        PS2X_NETSTATE(s_p2At);
        const bool tate = ps2xTateActive();
        if (tate && !s_tateWas)
        {
            s_p2Noted = !p2Dead;
            for (uint32_t j = 0; j < 3u; ++j)
                s_p2At[j] = rdf(rdram, (g_coopP2 + 0x3B0u + 4u * j) & 0x01FFFFFFu);
        }
        if (tate && s_p2Noted && !p2Dead)
        {
            const float y2 = rdf(rdram, (g_coopP2 + 0x3B4u) & 0x01FFFFFFu);
            if (std::isfinite(s_p2At[1]) && (!std::isfinite(y2) || y2 < s_p2At[1] - 120.0f))
            {
                cleanTeleport(rdram, g_coopP2, s_p2At[0], s_p2At[1] + 1.0f, s_p2At[2]);
                std::fprintf(stderr, "[coop] TATE: player 2 was falling (y %.1f, was %.1f): put back where the TATE started\n",
                             y2, s_p2At[1]);
            }
        }
        if (!tate)
            s_p2Noted = false;
        s_tateWas = tate;
        if (ps2xTateActive() && (++s_tick % 10u) == 0u)
            std::fprintf(stderr, "[coop-tate] y1 %.1f y2 %.1f | p1 468=%x 46c=%x | p2 468=%x 46c=%x | union %u | split %d\n",
                         rdf(rdram, (g_coopP1 + 0x3B4u) & 0x01FFFFFFu), rdf(rdram, (g_coopP2 + 0x3B4u) & 0x01FFFFFFu),
                         rdu(rdram, g_coopP1 + 0x468u), rdu(rdram, g_coopP1 + 0x46Cu), rdu(rdram, g_coopP2 + 0x468u),
                         rdu(rdram, g_coopP2 + 0x46Cu), g_sightUnionRuns, g_splitOn ? 1 : 0);
    }
    // (2026-11-27) StageMain::MainOut (0x2ee260) refills THE player's scrolls to 1 when they run out while the game's
    // system flag 0x10 (GameSystem +0x270, CheckSysDatStatus) is on - the unlimited-ninjutsu option; player 2 too
    {
        const uint32_t gsys = rdu(rdram, g_splitGp - 0x6F7Cu);
        if (gsys && (rdu(rdram, gsys + 0x270u) & 0x10u) != 0u && !p2Dead && rdu(rdram, g_coopP2 + 0x634u) == 0u)
        {
            const uint32_t one = 1u;
            std::memcpy(rdram + ((g_coopP2 + 0x634u) & 0x01FFFFFFu), &one, 4u);
        }
    }
    {
        static bool s_was1 = false, s_was2 = false;
        PS2X_NETSTATE(s_was1); PS2X_NETSTATE(s_was2);
        static uint32_t s_unlockFrames = 0;
        PS2X_NETSTATE(s_unlockFrames);
        if (p1Dead != s_was1 || p2Dead != s_was2)
        {
            std::fprintf(stderr, "[coop] down: player 1 %s, player 2 %s\n", p1Dead ? "DOWN" : "up", p2Dead ? "DOWN" : "up");
            // A player's DEAD_START (CPlayerAnimation 0x2b4620) locks the camera manager (camMngSetLock(1): the
            // view stays on the fallen player, then game over). With the other player still standing, the camera
            // must go on following them: the lock (CCameraManage +0x38, manager at $gp-0x6EEC) is cleared for the
            // next few frames (the death animation's start may run over more than one frame).
            if (p1Dead != p2Dead)
                s_unlockFrames = 30u;
        }
        s_was1 = p1Dead;
        s_was2 = p2Dead;
        if (s_unlockFrames && p1Dead != p2Dead)
        {
            --s_unlockFrames;
            const uint32_t mgr = rdu(rdram, g_splitGp - 0x6EECu);
            if (mgr && rdu(rdram, mgr + 0x38u) != 0u)
            {
                const uint32_t zero = 0u;
                std::memcpy(rdram + ((mgr + 0x38u) & 0x01FFFFFFu), &zero, 4u);
                std::fprintf(stderr, "[coop] camera unlocked: the standing player's view goes on\n");
            }
        }
    }
    // (2026-12-02, user: "a fallen player comes back after 10 s beside the other, with a third of their health"; [coop]
    // respawn = 10 (default) / 30 / off = out until the end of the stage) while one player is down and the other stands,
    // the fallen one is revived after the delay by ps2xCoopReviveStep (runner hook at CPlayer::Main's entry): the game's
    // own SetDead(0) / SetDeadStart(0), a third of their maximum health (+0x5dc), beside the partner, the get-up
    // animation (STANDING, 87). Both down at once is still game over.
    {
        static uint64_t s_version = ~0ull;
        static int s_respawnFrames = 600;
        if (const uint64_t v = ps2x::settings::version(); v != s_version)
        {
            s_version = v;
            const std::string r = ps2x::settings::get("coop", "respawn");
            s_respawnFrames = r == "off" ? 0 : r == "30" ? 1800 : 600;
        }
        static uint32_t s_downFrames = 0;
        PS2X_NETSTATE(s_downFrames);
        const uint32_t fallen = (p1Dead && !p2Dead) ? g_coopP1 : (p2Dead && !p1Dead) ? g_coopP2 : 0u;
        extern bool ps2xTateActive();
        // (2026-12-02) who is down and how long until they are back, for the online guest's screen (ps2xCoopRespawnInfo);
        // one toast when a player goes down
        g_respawnWho = (fallen && s_respawnFrames && g_reviveStep == 0) ? (fallen == g_coopP1 ? 1 : 2) : 0;
        g_respawnLeft = g_respawnWho ? std::max(1, (s_respawnFrames - static_cast<int>(s_downFrames) + 59) / 60) : 0;
        {
            static uint32_t s_toldDown = 0;
            PS2X_NETSTATE(s_toldDown);
            if (fallen && fallen != s_toldDown && s_downFrames == 0)
            {
                extern void ps2xNetToastText(const std::string &);
                const char *who = fallen == g_coopP1 ? "1" : "2";
                ps2xNetToastText(s_respawnFrames ? std::string("Player ") + who + " is down: back in " + std::to_string(s_respawnFrames / 60) + " s"
                                                 : std::string("Player ") + who + " is down until the end of the stage");
            }
            s_toldDown = fallen;
        }
        if (!fallen || !s_respawnFrames || g_reviveStep != 0)
            s_downFrames = 0;
        else if (!ps2xTateActive() && ++s_downFrames == static_cast<uint32_t>(s_respawnFrames))
        {
            s_downFrames = 0;
            const uint32_t partner = fallen == g_coopP1 ? g_coopP2 : g_coopP1;
            const uint32_t q = partner & 0x01FFFFFFu;
            const float px = rdf(rdram, q + 0x3B0u), py = rdf(rdram, q + 0x3B4u), pz = rdf(rdram, q + 0x3B8u);
            if (std::isfinite(px) && std::isfinite(py) && std::isfinite(pz))
            {
                cleanTeleport(rdram, fallen, px, py, pz); // (beside the partner, scarf moved along)
                const int32_t maxHp = static_cast<int32_t>(rdu(rdram, fallen + 0x5DCu));
                const int32_t hp = std::max<int32_t>(1, (maxHp > 0 ? maxHp : 100) / 3);
                std::memcpy(rdram + ((fallen + 0x32Cu) & 0x01FFFFFFu), &hp, 4u);
                g_reviveTarget = fallen;
                g_reviveStep = 1; // (ps2xCoopReviveStep runs the game's calls at that player's next update)
                g_reviveWatchStart = fallen;
                std::fprintf(stderr, "[coop] player %d back after %d s: beside player %d, health %d of %d\n",
                             fallen == g_coopP1 ? 1 : 2, s_respawnFrames / 60, fallen == g_coopP1 ? 2 : 1, hp, maxHp);
                extern void ps2xNetToastText(const std::string &);
                ps2xNetToastText(std::string("Player ") + (fallen == g_coopP1 ? "1" : "2") + " is back!");
            }
        }
    }
    const uint32_t game = rdu(rdram, g_splitGp - 0x6F7Cu);
    const uint32_t cntl = game ? rdu(rdram, game + 0xA8Cu) : 0u;
    const uint32_t chara = cntl ? rdu(rdram, cntl + 0x12Cu) : 0u;
    // (revive) player 1 standing again after player 2 carried on as "the player": player 1 is the stage's player again
    if (chara && !p1Dead && !p2Dead && rdu(rdram, chara + 0x3D0u) == g_coopP2)
    {
        std::memcpy(rdram + ((chara + 0x3D0u) & 0x01FFFFFFu), &g_coopP1, 4u);
        std::fprintf(stderr, "[coop] both players up: player 1 is the stage's player again\n");
    }
    if (chara && p1Dead && !p2Dead && rdu(rdram, chara + 0x3D0u) == g_coopP1)
    {
        std::memcpy(rdram + ((chara + 0x3D0u) & 0x01FFFFFFu), &g_coopP2, 4u);
        std::fprintf(stderr, "[coop] player 1 is down: player 2 carries on\n");
    }
    // LOCAL PATCH (catch-up warp, 2026-11-26): the stage loads around player 1 (the stage's player). A player 2 left far
    // behind lost the floor under them when player 1 got ~380 units away and fell through the world for good (test
    // coop_clear1: P2 y -12333). With both standing, a player 2 more than 220 units away (on the ground plane) or 150
    // below player 1 is put beside player 1, at most once every 2 seconds.
    if (!p1Dead && !p2Dead)
    {
        static uint32_t s_nextWarp = 0;
        PS2X_NETSTATE(s_nextWarp);
        const uint32_t a = g_coopP1 & 0x01FFFFFFu, c = g_coopP2 & 0x01FFFFFFu;
        const float p1x = rdf(rdram, a + 0x3B0u), p1y = rdf(rdram, a + 0x3B4u), p1z = rdf(rdram, a + 0x3B8u);
        const float p2x = rdf(rdram, c + 0x3B0u), p2y = rdf(rdram, c + 0x3B4u), p2z = rdf(rdram, c + 0x3B8u);
        const float dx = p2x - p1x, dz = p2z - p1z;
        // (2026-11-26, user: "players should be free to explore regardless"): no warp for distance any more - only the
        // black closing wall moves the one left behind (ps2xCoopBarrierStep). Kept: a player 2 who dropped out of the
        // world (far below player 1, where no floor or pit is: the old bug fell to y -12333) is put back.
        const bool far = false;
        // (2026-11-27) or: far from player 1 (where the stage is not kept loaded) and 120 below where player 2 last
        // stood - their floor is gone - put back at once, before a long fall
        static float s_p2Ground = 0.0f, s_p2Prev = 0.0f;
        PS2X_NETSTATE(s_p2Ground); PS2X_NETSTATE(s_p2Prev);
        static uint32_t s_p2Still = 0, s_p2Seen = 0;
        PS2X_NETSTATE(s_p2Still); PS2X_NETSTATE(s_p2Seen);
        if (s_p2Seen != g_coopP2)
        {
            s_p2Seen = g_coopP2; // (a new player 2: start from where they are)
            s_p2Ground = s_p2Prev = p2y;
        }
        s_p2Still =std::fabs(p2y - s_p2Prev) < 0.3f ? s_p2Still + 1u : 0u;
        s_p2Prev = p2y;
        if (s_p2Still >= 10u)
            s_p2Ground = p2y;
        const bool farAway = dx * dx + dz * dz > 250.0f * 250.0f;
        // (400, not 120: player 2 may explore ahead and jump off a roof; only a fall through the world goes that far)
        const bool fell = p2y < p1y - 600.0f || (farAway && p2y < s_p2Ground - 400.0f);
        if (fell)
            s_p2Ground = p1y;
        const bool sane = std::isfinite(p1x) && std::isfinite(p1y) && std::isfinite(p1z);
        // (2026-11-26) only while player 1 stands on solid ground - height steady for half a second - never mid-jump
        // over a gap (a warp then dropped player 2 into the pit beside them)
        static float s_hist[30];
        PS2X_NETSTATE(s_hist);
        static uint32_t s_histN = 0;
        PS2X_NETSTATE(s_histN);
        s_hist[s_histN++ % 30u] = p1y;
        float lo = p1y, hi = p1y;
        for (uint32_t h = 0; h < 30u && h < s_histN; ++h)
            lo = std::min(lo, s_hist[h]), hi = std::max(hi, s_hist[h]);
        const bool grounded = s_histN >= 30u && hi - lo < 0.8f;
        extern bool ps2xTateActive();
        extern bool ps2xBossFightActive();
        // (never mid-TATE, never in a boss arena: the arena is closed and both players stay in it)
        if ((far || fell) && sane && grounded && g_coopFrame >= s_nextWarp && !ps2xTateActive() && !ps2xBossFightActive())
        {
            s_nextWarp = g_coopFrame + 120u;
            cleanTeleport(rdram, g_coopP2, p1x, p1y, p1z);
            std::fprintf(stderr, "[coop] catch-up: player 2 was %s (%.0f away, %.0f below): moved beside player 1\n",
                         fell ? "falling" : "far behind", std::sqrt(dx * dx + dz * dz), p1y - p2y);
        }
    }
    return !p1Dead && !p2Dead;
}

// Player 2's input (ps2_pad.cpp): 0 no co-op, 1 keyboard and mouse ([coop] p2_input = keyboard, the default), 2 the
// second controller (p2_input = pad2), 3 both on the keyboard (keyboard_shared: player 2 arrows + number pad).
// PS2X_COOP_P2=pad2 / shared pick 2 / 3 for tests.
int ps2xCoopInputMode()
{
    static const char *s_env = std::getenv("PS2X_COOP_P2");
    if (s_env)
        return std::string(s_env) == "pad2" ? 2 : std::string(s_env) == "shared" ? 3 : 1;
    if (!coopSetting())
        return 0;
    static uint64_t s_version = ~0ull;
    static int s_mode = 1;
    const uint64_t v = ps2x::settings::version();
    if (v != s_version)
    {
        s_version = v;
        const std::string input = ps2x::settings::get("coop", "p2_input");
        s_mode = input == "pad2" ? 2 : input == "keyboard_shared" ? 3 : 1;
    }
    return s_mode;
}

// [coop] split = horizontal: player 1 on top, player 2 below (gs_pcsx2.cpp join, ps2_hud_mod.cpp HUD). PS2X_SPLIT_TB=1 too.
bool ps2xSplitHorizontal()
{
    static const bool s_env = std::getenv("PS2X_SPLIT_TB") != nullptr;
    if (s_env)
        return true;
    static uint64_t s_version = ~0ull;
    static bool s_on = false;
    const uint64_t v = ps2x::settings::version();
    if (v != s_version)
    {
        s_version = v;
        s_on = ps2x::settings::get("coop", "split") == "horizontal";
    }
    return s_on;
}

// (debug, PS2X_MODEL_LOG) Hotsuma's model file before it is loaded (StageViewPlayer +0x44): its header, the heap words
// before it, and the 64x64 8-bit PVRT chunks in it (the scarf texture's kind).
void ps2xCoopModelLog(uint8_t *rdram, uint32_t view)
{
    if (!ps2xEnvOn_PS2X_MODEL_LOG())
        return;
    const uint32_t file = rdu(rdram, view + 0x44u);
    std::fprintf(stderr, "[model] file 0x%08x; before:", file);
    for (int i = -8; i < 0; ++i)
        std::fprintf(stderr, " %08x", rdu(rdram, file + 4u * static_cast<uint32_t>(i)));
    std::fprintf(stderr, "\n[model] head:");
    for (int i = 0; i < 16; ++i)
        std::fprintf(stderr, " %08x", rdu(rdram, file + 4u * i));
    std::fprintf(stderr, "\n");
    int found = 0;
    for (uint32_t a = file; a < file + 0x400000u && a + 16u < 0x02000000u && found < 40; a += 4u)
        if (rdu(rdram, a) == 0x54525650u) // PVRT
        {
            const uint32_t size = rdu(rdram, a + 4u);
            const uint32_t wh = rdu(rdram, a + 0xCu);
            ++found;
            uint32_t red = 0;
            if (size == 0x1408u)
                for (uint32_t e = 0; e < 256u; ++e)
                {
                    const uint32_t c = rdu(rdram, a + 0x10u + 4u * e);
                    const uint32_t r = c & 0xFFu, g = (c >> 8) & 0xFFu, b = (c >> 16) & 0xFFu;
                    red += (r > g + 40u && r > b + 40u) ? 1u : 0u;
                }
            std::fprintf(stderr, "[model] PVRT at +0x%x size 0x%x dims 0x%08x red entries %u\n", a - file, size, wh, red);
        }
}

// (debug, PS2X_DOOR_LOG) DestroyBase::ChceckEnemy (the walls that open when an area's enemies are dead): the enemy
// set it waits for (+0x220) and the answer (flag 0x02000000 set), when it changes.
void ps2xWallLog(uint8_t *rdram, uint32_t wall, uint32_t result)
{
    static const bool on = std::getenv("PS2X_DOOR_LOG") != nullptr;
    if (!on)
        return;
    static uint32_t walls[32], last[32];
    static int n = 0;
    int i = 0;
    for (; i < n; ++i)
        if (walls[i] == wall)
            break;
    if (i == n)
    {
        if (n >= 32)
            return;
        walls[n] = wall;
        last[n] = ~0u;
        ++n;
    }
    const uint32_t state = (result ? 1u : 0u) | (rdu(rdram, wall + 0x1B0u) << 4);
    if (last[i] == state)
        return;
    last[i] = state;
    std::fprintf(stderr, "[wall] 0x%08x waits for enemy set %d: %s (state %u)\n", wall, static_cast<int32_t>(rdu(rdram, wall + 0x220u)),
                 result ? "CLEARED" : "not yet", rdu(rdram, wall + 0x1B0u));
}
// (debug, PS2X_COOP_LOG) every 2 s: both players' health and how many enemy decisions went to each.
uint32_t g_coopTargetCount[2] = {};
void ps2xCoopStatusLog(uint8_t *rdram)
{
    ++g_coopFrame;
    static const bool on = std::getenv("PS2X_COOP_LOG") != nullptr;
    static auto last = std::chrono::steady_clock::now();
    if (!on)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(2))
        return;
    last = now;
    extern uint32_t g_coopP1, g_coopP2;
    if (!ps2xCoopPlayersValid(rdram))
        return;
    std::fprintf(stderr, "[coop-status] P1 hp %d%s, P2 hp %d%s; enemy target picks: P1 %u, P2 %u\n",
                 static_cast<int32_t>(rdu(rdram, g_coopP1 + 0x32Cu)), rdu(rdram, g_coopP1 + 0x46Cu) ? " DEAD" : "",
                 static_cast<int32_t>(rdu(rdram, g_coopP2 + 0x32Cu)), rdu(rdram, g_coopP2 + 0x46Cu) ? " DEAD" : "",
                 g_coopTargetCount[0], g_coopTargetCount[1]);
    g_coopTargetCount[0] = g_coopTargetCount[1] = 0;
    auto pos = [&](uint32_t o, uint32_t off) { return std::array<float, 3>{rdf(rdram, (o & 0x01FFFFFFu) + off), rdf(rdram, (o & 0x01FFFFFFu) + off + 4u), rdf(rdram, (o & 0x01FFFFFFu) + off + 8u)}; };
    for (const TargetChoice &c : g_choices)
        if (c.task && c.lastFrame + 120u > g_coopFrame)
            std::fprintf(stderr, "[coop-enemy] 0x%08x (vtable 0x%08x) -> P%d   distance to P1 %.0f, to P2 %.0f%s\n", c.task,
                         rdu(rdram, c.task + 0x30u), c.player == g_coopP2 ? 2 : 1, c.distP1, c.distP2,
                         c.holdUntil > g_coopFrame ? "  (aggro)" : "");
    for (uint32_t off : {0x3B0u})
    {
        const auto a1 = pos(g_coopP1, off), a2 = pos(g_coopP2, off);
        std::fprintf(stderr, "[coop-pos] +0x%03x  P1 %.1f %.1f %.1f  P2 %.1f %.1f %.1f\n", off, a1[0], a1[1], a1[2], a2[0], a2[1], a2[2]);
    }
}

// ---- Aggro: an enemy that a player hurts turns on that player. CEnemyBase::CollisionCallDamage(enemy, SCollisionData*)
// (0x25c990) runs when an enemy takes a hit; the record names the attacker: the player, or something the player owns
// (shuriken, magic: a task whose parent chain reaches the player). That player becomes the enemy's target.
static uint32_t ownerPlayer(uint8_t *rdram, uint32_t object)
{
    extern uint32_t g_coopP1, g_coopP2;
    uint32_t t = object;
    for (int depth = 0; depth < 6 && t >= 0x100000u && t < 0x02000000u; ++depth)
    {
        if (t == g_coopP1 || t == g_coopP2)
            return t;
        t = rdu(rdram, t + 0x28u);
    }
    return 0u;
}
void ps2xCoopEnemyHit(uint8_t *rdram, uint32_t enemy, uint32_t data)
{
    if (!ps2xCoopPlayersValid(rdram) || data < 0x100000u || data >= 0x02000000u)
        return;
    uint32_t attacker = 0u;
    for (uint32_t off = 0; off < 0x24u && !attacker; off += 4u)
    {
        const uint32_t w = rdu(rdram, data + off);
        if (w != enemy)
            attacker = ownerPlayer(rdram, w);
    }
    if (!attacker)
        return;
    TargetChoice *choice = nullptr;
    for (TargetChoice &c : g_choices)
        if (c.task == enemy)
        {
            choice = &c;
            break;
        }
    if (!choice)
    {
        choice = &g_choices[g_choiceNext++ % 256u];
        choice->task = enemy;
    }
    extern uint32_t g_coopP2;
    if (choice->player != attacker && ps2xEnvOn_PS2X_COOP_LOG())
        std::fprintf(stderr, "[coop-aggro] enemy 0x%08x turns on player %d\n", enemy, attacker == g_coopP2 ? 2 : 1);
    choice->player = attacker;
    choice->holdUntil = g_coopFrame + 240u; // about 4 seconds
}

// (debug, PS2X_DOOR_LOG) PutKekkaiObject2 (the magic barriers): its seal counter source (+0x190, counter at its +0x70)
// against the threshold (+0x1c0), its state (+0x1b8) and mode (+0x1b4), when they change.
// ---- Co-op: the black wall behind a cleared area (user, 2026-11-26). Clearing an area opens its orange fire wall
// (PutKekkaiObject2 mode 1); walking on through, a black wall (mode 2: waits in state 4, then closes: seen 4 -> 5 -> 0 in
// captures/coop_clear1.log) shuts the area behind. It follows THE player (CStageChara +0x3d0), so a partner still in the
// old area was locked in there for good. When a black wall starts closing, the other standing player is moved beside
// THE player (who is on the new side) if they are more than 20 units apart; their camera starts again from there.
void ps2xCoopBarrierStep(uint8_t *rdram, uint32_t k)
{
    extern uint32_t g_coopP1, g_coopP2;
    static uint32_t objs[48], lastState[48];
    static int n = 0;
    if (!g_coopP2 || !ps2xCoopPlayersValid(rdram))
        return;
    int i = 0;
    for (; i < n; ++i)
        if (objs[i] == k)
            break;
    if (i == n)
    {
        if (n >= 48)
            return;
        objs[n] = k;
        lastState[n] = rdu(rdram, k + 0x1B8u);
        ++n;
        return;
    }
    const uint32_t state = rdu(rdram, k + 0x1B8u), mode = rdu(rdram, k + 0x1B4u);
    const uint32_t was = lastState[i];
    lastState[i] = state;
    // (2026-11-28, user: "player 2 fell during player 1's TATE - because it triggered a teleport at that point?") yes: the
    // kill that clears an area starts its TATE and closes its black wall in the same frame, and the TATE was only
    // requested then (CStageChara +0x1ec), not yet running - player 2 was moved beside player 1 as the TATE began, and
    // fell. A wall that closes while a TATE is requested, running or just over is kept and dealt with after it.
    static bool pending[48];
    if (mode == 2u && was == 4u && state != 4u)
        pending[i] = true; // the moment a waiting black wall starts to close
    if (!pending[i])
        return;
    {
        extern bool ps2xTateActive();
        extern bool ps2xTateRecentlyEnded();
        extern bool ps2xCoopTateJustEnded();
        const uint32_t chara = stageChara(rdram);
        const bool tateBusy = ps2xTateActive() || ps2xTateRecentlyEnded() || ps2xCoopTateJustEnded() ||
                              (chara && (rdu(rdram, chara + 0x1ECu) != 0u || rdu(rdram, chara + 0x1E8u) != 0u));
        if (tateBusy)
        {
            static uint32_t s_toldFor = 0;
            PS2X_NETSTATE(s_toldFor);
            if (s_toldFor != k)
            {
                s_toldFor = k;
                std::fprintf(stderr, "[coop] black wall closing (0x%08x) during a TATE: dealt with after it\n", k);
            }
            return;
        }
    }
    pending[i] = false;
    // (2026-11-27, user: "if I put player 2 ahead and the black gate appears, player 2 goes backwards") the same rule for
    // both players: whoever is nearest the wall as it starts to close just walked through it (THE player or not), and the
    // way they were going (the last half second) says which side is the new area. The other player is moved to them only
    // when on the old side; one already through stays. A fallen player stays where they fell.
    extern bool ps2xBossFightActive();
    if (ps2xBossFightActive()) // (no moving anyone in a boss arena)
        return;
    const uint32_t players[2] = {g_coopP1, g_coopP2};
    bool standing[2];
    float pos[2][3];
    for (int i = 0; i < 2; ++i)
    {
        standing[i] = rdu(rdram, players[i] + 0x46Cu) == 0u && rdu(rdram, players[i] + 0x468u) == 0u;
        for (uint32_t j = 0; j < 3u; ++j)
            pos[i][j] = rdf(rdram, (players[i] & 0x01FFFFFFu) + 0x3B0u + 4u * j);
    }
    if (!standing[0] || !standing[1])
        return;
    const float wx = rdf(rdram, (k + 0xE0u) & 0x01FFFFFFu), wz = rdf(rdram, (k + 0xE8u) & 0x01FFFFFFu);
    const auto wallDist2 = [&](int i) { const float x = pos[i][0] - wx, z = pos[i][2] - wz; return x * x + z * z; };
    const bool wallOk = std::isfinite(wx) && std::isfinite(wz) && (wx != 0.0f || wz != 0.0f);
    int crosser;
    if (wallOk)
    {
        crosser = wallDist2(0) <= wallDist2(1) ? 0 : 1;
        // (2026-11-28) a player waiting right at the wall (hardly moved in about 4 seconds) did not just walk through it;
        // if the other one has been moving, the other one did
        if (g_posHistN >= 32u * 8u)
        {
            const uint32_t oldest = (g_posHistN / 8u + 1u) % 32u;
            const auto moved2 = [&](int p) {
                const float x = pos[p][0] - g_posHistSlow[p][oldest][0], z = pos[p][2] - g_posHistSlow[p][oldest][2];
                return x * x + z * z;
            };
            if (moved2(crosser) < 2.0f * 2.0f && moved2(1 - crosser) > 10.0f * 10.0f)
                crosser = 1 - crosser;
        }
    }
    else
    {
        const uint32_t chara = stageChara(rdram);
        crosser = chara && rdu(rdram, chara + 0x3D0u) == g_coopP2 ? 1 : 0;
    }
    const int other = 1 - crosser;
    const float dx = pos[other][0] - pos[crosser][0], dz = pos[other][2] - pos[crosser][2];
    if (!std::isfinite(pos[crosser][0]) || dx * dx + dz * dz < 20.0f * 20.0f)
        return;
    if (wallOk)
    {
        // (2026-11-28, user screenshot: player 1 through and facing back at the wall, player 2 shut out behind it, the log
        // said "player 2 is already through") the new side from about 4 seconds of the crosser's way, not half a second:
        // a player who had turned back towards the wall pointed it at the old side.
        const bool slowFull = g_posHistN >= 32u * 8u;
        const uint32_t oldest = (g_posHistN / 8u + 1u) % 32u; // the slow history's oldest place
        float nx = 0.0f, nz = 0.0f;
        if (slowFull)
        {
            nx = pos[crosser][0] - g_posHistSlow[crosser][oldest][0];
            nz = pos[crosser][2] - g_posHistSlow[crosser][oldest][2];
        }
        // The crosser is on the new side by definition: a way that puts them on the old side (they walked back), or
        // no clear way (standing still), gives way to the wall -> crosser direction.
        const float cwx = pos[crosser][0] - wx, cwz = pos[crosser][2] - wz;
        if (nx * nx + nz * nz < 3.0f * 3.0f || (cwx * cwx + cwz * cwz >= 1.0f && cwx * nx + cwz * nz <= 0.0f))
            nx = cwx, nz = cwz;
        const float otherSide = (pos[other][0] - wx) * nx + (pos[other][2] - wz) * nz;
        std::fprintf(stderr, "[coop] black wall closing (0x%08x): crosser player %d, way (%.1f, %.1f), player %d's side %.1f\n",
                     k, crosser + 1, nx, nz, other + 1, otherSide);
        if (nx * nx + nz * nz >= 1.0f && otherSide > 0.0f)
        {
            std::fprintf(stderr, "[coop] black wall closing (0x%08x): player %d is already through, not moved\n", k, other + 1);
            return;
        }
    }
    // (2026-11-27, user: "player 2 just falls through the ground"): the height is the other player's now plus a lift
    // (cleanTeleport), not the lowest of the last half second - going up steps that was below the floor there
    float floorY = pos[crosser][1] + 1.0f, wayX = 1.0f, wayZ = 0.0f;
    if (g_posHistN >= 32u)
    {
        const uint32_t back = (g_posHistN + 32u - 30u) % 32u;
        const float tx = pos[crosser][0] - g_posHist[crosser][back][0], tz = pos[crosser][2] - g_posHist[crosser][back][2];
        if (tx * tx + tz * tz > 1.0f)
            wayX = -tz, wayZ = tx; // (across the way they were going)
    }
    cleanTeleport(rdram, players[other], pos[crosser][0], floorY, pos[crosser][2], wayX, wayZ);
    std::fprintf(stderr, "[coop] black wall closing (0x%08x): player %d moved through to player %d (%.0f away)\n", k,
                 other + 1, crosser + 1, std::sqrt(dx * dx + dz * dz));
}

void ps2xKekkaiLog(uint8_t *rdram, uint32_t k)
{
    ps2xCoopBarrierStep(rdram, k); // (co-op, always; the logging below only with PS2X_DOOR_LOG)
    static const bool on = std::getenv("PS2X_DOOR_LOG") != nullptr;
    if (!on)
        return;
    static uint32_t objs[32], last[32];
    static int n = 0;
    int i = 0;
    for (; i < n; ++i)
        if (objs[i] == k)
            break;
    if (i == n)
    {
        if (n >= 32)
            return;
        objs[n] = k;
        last[n] = ~0u;
        ++n;
    }
    const uint32_t src = rdu(rdram, k + 0x190u);
    const uint32_t count = src ? rdu(rdram, src + 0x70u) : 0u;
    const uint32_t state = rdu(rdram, k + 0x1B8u) | (rdu(rdram, k + 0x1B4u) << 8) | (count << 16);
    if (last[i] == state)
        return;
    last[i] = state;
    extern uint32_t g_coopP1, g_coopP2;
    const uint32_t chara = stageChara(rdram);
    std::fprintf(stderr, "[kekkai] 0x%08x source 0x%08x (%s) count %d / %d, state %u, mode %u, enemy sets %u\n", k, src,
                 src == g_coopP1 ? "P1" : src == g_coopP2 ? "P2" : src == chara ? "stage chara" : "?",
                 static_cast<int32_t>(count), static_cast<int32_t>(rdu(rdram, k + 0x1C0u)), rdu(rdram, k + 0x1B8u),
                 rdu(rdram, k + 0x1B4u), rdu(rdram, k + 0x1C4u));
}

// (test, PS2X_SPLIT_NOWAITVU1=1) GameSystem::Render's WaitVU1 (sceGsSyncPath) skipped while the screen is split.
bool ps2xSplitSkipWaitVU1()
{
    static const bool on = std::getenv("PS2X_SPLIT_NOWAITVU1") != nullptr;
    return on && ps2xSplitActive();
}

// ---- Co-op devices per player ([coop] devices = "pad1:p1,kb1:p2,kb2:,pad2:p2", from the launcher's side select).
// pad1..pad4: the connected controllers in order; kb1: the keyboard's usual keys + mouse; kb2: arrows + number pad.
// Bits: 0..3 pad1..pad4, 8 kb1, 9 kb2. ~0u = no co-op (every device reads for every port, as before). Without a devices
// list the older p2_input choice decides.
// LOCAL PATCH (online, user 2026-12-05: "no controller was connected, but basic keyboard movement was fully disabled";
// "an option in the lobby to choose the controller scheme ... and a shortcut to swap between them"). Online each PC has
// one player, so the local co-op split of devices (player 1 controllers, player 2 keyboard) does not apply: [online]
// controls = any (default: every controller + keyboard and mouse) | keyboard (keyboard and mouse only) | controller
// (controllers only). Chosen in the launcher's lobby; Shift+F3 cycles it in game (ps2_runtime.cpp).
uint32_t ps2xOnlineControlsMask()
{
    static uint64_t s_version = ~0ull;
    static uint32_t s_mask = ~0u;
    const uint64_t v = ps2x::settings::version();
    if (v != s_version)
    {
        s_version = v;
        const std::string c = ps2x::settings::get("online", "controls");
        s_mask = c == "keyboard" ? (1u << 8) : c == "controller" ? 0xFu : ~0u;
    }
    return s_mask;
}
uint32_t ps2xCoopPortMask(int port)
{
    {
        extern int ps2xLockstepLocalPort();
        if (ps2xLockstepLocalPort() >= 0)
            return ps2xOnlineControlsMask();
    }
    const int mode = ps2xCoopInputMode();
    if (mode == 0)
        return ~0u;
    // Menus, the title, the pause menu, cutscenes and loading: every device drives them (either player can press Start,
    // skip a scene or pick a menu item). Players only have their own devices while both are playing - which includes a
    // TATE and the moment after it (the screen is whole then, but it is still play: one controller must not drive both).
    extern bool ps2xTateActive();
    extern bool ps2xTateRecentlyEnded();
    extern bool ps2xCoopTateJustEnded();
    const bool tate = ps2xTateActive() || ps2xTateRecentlyEnded() || ps2xCoopTateJustEnded();
    if (!(ps2xInGameplay() || tate) || (!g_splitOn && !tate))
        return ~0u;
    static uint64_t s_version = ~0ull;
    static uint32_t s_mask[2] = {0u, 0u};
    static bool s_list = false;
    const uint64_t v = ps2x::settings::version();
    if (v != s_version)
    {
        s_version = v;
        s_mask[0] = s_mask[1] = 0u;
        const std::string list = ps2x::settings::get("coop", "devices");
        s_list = false;
        size_t pos = 0;
        while (pos < list.size())
        {
            const size_t end = std::min(list.find(',', pos), list.size());
            const std::string item = list.substr(pos, end - pos);
            pos = end + 1;
            const size_t colon = item.find(':');
            if (colon == std::string::npos)
                continue;
            const std::string dev = item.substr(0, colon), who = item.substr(colon + 1);
            uint32_t bit = 0u;
            if (dev.size() == 4 && dev.compare(0, 3, "pad") == 0 && dev[3] >= '1' && dev[3] <= '4')
                bit = 1u << (dev[3] - '1');
            else if (dev == "kb1")
                bit = 1u << 8;
            else if (dev == "kb2")
                bit = 1u << 9;
            if (!bit)
                continue;
            s_list = true;
            if (who == "p1")
                s_mask[0] |= bit;
            else if (who == "p2")
                s_mask[1] |= bit;
        }
    }
    if (s_list && !ps2xEnvOn_PS2X_COOP_P2())
        return port == 0 ? s_mask[0] : port == 1 ? s_mask[1] : 0u;
    // the older single choice: 1 = P2 keyboard + mouse, 2 = P2 second controller, 3 = P2 arrows + number pad
    const uint32_t pads = 0xFu, kb1 = 1u << 8, kb2 = 1u << 9;
    if (mode == 2)
        return port == 0 ? (1u | kb1) : port == 1 ? 2u : 0u;
    if (mode == 3)
        return port == 0 ? (pads | kb1) : port == 1 ? kb2 : 0u;
    return port == 0 ? pads : port == 1 ? kb1 : 0u;
}

// Player 2's HyCamera state in StageCntl's camera (in = true) or player 1's back (in = false); see ps2xCoopNoteTask.
namespace
{
    uint8_t g_mainSwapSaved[kHyCamTo];
    uint32_t g_mainSwapHy = 0;
}
bool ps2xCoopP2CamSwap(uint8_t *rdram, bool in)
{
    if (!in)
    {
        if (!g_mainSwapHy)
            return false;
        copyIn(rdram, g_mainSwapHy, g_mainSwapSaved, kHyCamFrom, kHyCamTo);
        g_mainSwapHy = 0;
        return true;
    }
    if (g_mainSwapHy || !g_p2CamStateInit || !ps2xSplitActive() || !ps2xCoopPlayersValid(rdram))
        return false;
    const uint32_t hy = stageHyCamera(rdram);
    if (!hy)
        return false;
    copyOut(rdram, hy, g_mainSwapSaved, kHyCamFrom, kHyCamTo);
    copyIn(rdram, hy, g_p2HyCam, kHyCamFrom, kHyCamTo);
    g_mainSwapHy = hy;
    return true;
}

// ---- Co-op picture mode ([coop] performance = auto (default) | smooth | steady; PS2X_SPLIT_PERF overrides).
// smooth: both views every frame (two passes). steady: one view per frame, taking turns (a frame costs one view; each
// half shows a new picture every other frame). auto: smooth while frames keep to the 60 Hz budget; when the two views
// take too long (the average frame over 18.5 ms, i.e. the game would slow down), steady for 5 s, then smooth is tried
// again. The game's logic and both cameras run every frame in every mode.
// ---- Co-op in-engine cutscenes. A story scene plays with its own actor (cEventPlayer) while the event system runs
// (GameSystem +0xaa4, the EventActionCtrl, set); the game hides only THE player. Player 2 is hidden too for the whole
// scene (MlTask "not drawn" flag, bit 31 of +0x14: MlTask::DrawEntry skips the task AND its children, so the green
// scarf and effects under player 2 go too; the CObjectBase switch +0x270 alone left the scarf floating), and when it ends player 2 is put back beside player 1 if the scene
// left them far apart (a scene often moves player 1 to the next area). Runs every frame (ps2xSplitDecideMode).
bool ps2xCoopEventStep(uint8_t *rdram) // true while a story scene (event) plays
{
    extern uint32_t g_coopP1, g_coopP2;
    static bool s_inEvent = false;
    PS2X_NETSTATE(s_inEvent);
    static uint32_t s_draw = 0; // the flag's bit as it was before the scene
    PS2X_NETSTATE(s_draw);
    if (!rdram || !g_splitGp || !g_coopP2 || !ps2xCoopPlayersValid(rdram))
    {
        s_inEvent = false;
        return false;
    }
    const uint32_t gs = rdu(rdram, g_splitGp - 0x6F7Cu);
    const bool event = gs && rdu(rdram, gs + 0xAA4u) != 0u;
    const uint32_t p2 = g_coopP2 & 0x01FFFFFFu, p1 = g_coopP1 & 0x01FFFFFFu;
    // (2026-11-29, test hidetest: MlTask +0x14 bit 31 kept set on player 2 made the game DESTROY player 2 - CPlayer's
    // destructor ran, "[coop] player 2 removed", and the game stopped drawing. The bit is safe only inside the draw, as
    // the HUD hiding uses it.) Player 2 is now hidden only around each frame's ExecDraw: g_p2CutsceneHide asks for it,
    // ps2xCoopHudHide sets the bit before the draw and puts it back after.
    (void)s_draw;
    (void)p2;
    if (event)
    {
        if (!s_inEvent)
        {
            s_inEvent = true;
            std::fprintf(stderr, "[coop] cutscene: player 2 hidden\n");
        }
        g_p2CutsceneHide = true;
        return true;
    }
    if (!s_inEvent)
        return false;
    s_inEvent = false;
    g_p2CutsceneHide = false;
    float a[3], c[3];
    for (int i = 0; i < 3; ++i)
    {
        a[i] = rdf(rdram, p1 + 0x3B0u + 4u * i);
        c[i] = rdf(rdram, p2 + 0x3B0u + 4u * i);
    }
    const float dx = a[0] - c[0], dy = a[1] - c[1], dz = a[2] - c[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (d2 > 30.0f * 30.0f)
    {
        cleanTeleport(rdram, g_coopP2, a[0], a[1], a[2]); // (scarf moved along, camera started again: no sweep)
        std::fprintf(stderr, "[coop] cutscene over: player 2 shown and moved beside player 1 (was %.0f away)\n", std::sqrt(d2));
    }
    else
        std::fprintf(stderr, "[coop] cutscene over: player 2 shown\n");
    return false;
}

int ps2xSplitDecideMode()
{
    // (trace, PS2X_SPLIT_WHY=1) why the frames were whole / split, every 600 decisions
    static const bool s_why = std::getenv("PS2X_SPLIT_WHY") != nullptr;
    static uint32_t s_whyCount[4] = {}, s_whyN = 0;
    if (s_why && ++s_whyN % 600u == 0u)
    {
        std::fprintf(stderr, "[split-why] event %u, not gameplay / coop frame %u, online away %u, normal %u (gameplay now %d)\n",
                     s_whyCount[0], s_whyCount[1], s_whyCount[2], s_whyCount[3], ps2xInGameplay() ? 1 : 0);
        std::memset(s_whyCount, 0, sizeof(s_whyCount));
    }
    if (ps2xCoopEventStep(g_coopRdram)) // a story scene: always whole (also right after a TATE)
    {
        ++s_whyCount[0];
        return 0;
    }
    extern bool ps2xCoopFrame(); // death rules; false = only one player is left standing
    extern bool ps2xTateActive(); // ps2_hud_mod.cpp: a TATE kill camera is playing - shown whole, to both players
    // (right after a TATE the HUD heartbeat is still off for a moment: the split comes back at once anyway)
    extern bool ps2xTateRecentlyEnded();
    extern bool ps2xCoopTateWhole();
    extern bool ps2xCoopTateJustEnded();
    if (!((ps2xInGameplay() || ps2xTateRecentlyEnded() || ps2xCoopTateJustEnded()) && ps2xCoopFrame()) || ps2xCoopTateWhole())
    {
        ++s_whyCount[1];
        return 0;
    }
    // (2026-11-29, online) hosting with nobody connected yet (or after a drop): player 2's picture would go nowhere, so
    // only player 1's view is drawn (mode 2 every frame: one view's cost) until the guest is there
    {
        extern bool ps2xNetOnlineView();
        extern bool ps2xNetHosting();
        if (ps2xNetOnlineView() && !ps2xNetHosting())
        {
            ++s_whyCount[2];
            return 2;
        }
    }
    ++s_whyCount[3];
    // LOCAL PATCH (netplay M1, 2026-12-04): in netplay mode both views are drawn every frame on both PCs, never chosen
    // from this PC's frame times: pass B writes game memory (StageCntl's camera cache, draw lists), so both PCs must run
    // the same passes. Each window then shows only its own player (ps2xNetOnlineView).
    // (2026-12-05) ...except that the halves take turns when either player's input asks for it (net/ps2_lockstep.cpp
    // ps2xLockstepLocalFlags): the input is the same on both PCs, so both switch on the same frame.
    if (ps2x::deterministic())
    {
        extern int ps2xLockstepSplitLevel();
        extern void ps2xLockstepNoteSplitMode(int mode);
        // (2026-12-09) level 1 "mixed": both, pass A only, both, pass B only - each player's own view on 3 frames of 4.
        // The counters only move on frames both PCs play at the same level, so they stay the same on both; they travel
        // in netplay states (a player joining mid-game gets the host's).
        static int s_netTurn = 0, s_netMix = 0;
        PS2X_NETSTATE(s_netTurn); PS2X_NETSTATE(s_netMix);
        const int level = ps2xLockstepSplitLevel();
        int mode = 1;
        if (level >= 2)
            mode = (s_netTurn ^= 1) ? 2 : 3;
        else if (level == 1)
        {
            static const int kMix[4] = {1, 2, 1, 3};
            mode = kMix[s_netMix];
            s_netMix = (s_netMix + 1) & 3;
        }
        ps2xLockstepNoteSplitMode(mode);
        return mode;
    }
    static uint64_t s_version = ~0ull;
    static int s_perf = 0; // 0 auto, 1 smooth, 2 steady
    const uint64_t v = ps2x::settings::version();
    if (v != s_version)
    {
        s_version = v;
        const char *e = std::getenv("PS2X_SPLIT_PERF");
        const std::string perf = e ? std::string(e) : ps2x::settings::get("coop", "performance");
        s_perf = perf == "smooth" ? 1 : perf == "steady" ? 2 : perf == "both" ? 3 : perf == "hostfirst" ? 4 : 0; // both: tests only (always two views)
    }
    static auto s_last = std::chrono::steady_clock::now();
    static double s_avgMs = 16.7;
    static uint32_t s_frame = 0, s_steadyUntil = 0;
    static int s_lastMode = 0, s_turn = 0;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - s_last).count();
    s_last = now;
    ++s_frame;
    if (s_lastMode == 1 && ms < 200.0)
        s_avgMs = s_avgMs * 0.9 + ms * 0.1;
    // LOCAL PATCH (split perf stats, PS2X_STATS_LOG): every 10 s, how many frames showed both views, how many of
    // those missed the 60 Hz frame, and how many were halves taking turns.
    {
        static const bool s_stats = std::getenv("PS2X_STATS_LOG") != nullptr;
        static uint32_t s_two = 0, s_twoSlow = 0, s_turns = 0, s_count = 0;
        static double s_twoMs = 0.0;
        if (s_stats && ms < 200.0)
        {
            if (s_lastMode == 1)
            {
                ++s_two;
                s_twoMs += ms;
                if (ms > 17.5)
                    ++s_twoSlow;
            }
            else if (s_lastMode == 2 || s_lastMode == 3)
                ++s_turns;
            if (++s_count >= 600u)
            {
                std::fprintf(stderr, "[split-stats] both views %u frames (avg %.1f ms, %u missed the frame), halves taking turns %u frames\n",
                             s_two, s_two ? s_twoMs / s_two : 0.0, s_twoSlow, s_turns);
                s_two = s_twoSlow = s_turns = s_count = 0;
                s_twoMs = 0.0;
            }
        }
    }
    bool steady = s_perf == 2;
    if (s_perf == 0 || s_perf == 4)
    {
        if (s_frame < s_steadyUntil)
            steady = true;
        else if (s_lastMode == 1 && s_avgMs > 18.5)
        {
            s_steadyUntil = s_frame + 300u; // 5 s
            s_avgMs = 16.7;
            steady = true;
            static int s_logged = 0;
            if (s_logged++ < 20)
                std::fprintf(stderr, "[split] two views a frame are too slow here: taking turns for 5 s\n");
        }
    }
    // LOCAL PATCH (2026-11-26, user: "make smooth smarter"): Smooth no longer runs the game in slow motion when both
    // views do not fit in a frame (21:9 at 4x in a fight: ~25-28 ms, the game at ~40 fps). The game's speed is its frame
    // rate, so two views that take longer than a frame cannot be shown every frame without slowing it. Smooth now shows
    // both views whenever they fit; two slow two-view frames in a row switch to the halves taking turns at once, for a
    // back-off that starts at 0.5 s and doubles (to 4 s) each time both views still do not fit when tried again, and
    // goes back to 0.5 s after 2 s of good two-view frames. Auto and Steady are unchanged.
    if (s_perf == 1)
    {
        // (2026-11-27, the user's own session: only 2.2% of two-view frames missed 60 Hz but the halves took turns for
        // 22% of all frames - two slow frames in a row switched for 0.5-4 s) now 3 slow of the last 8 two-view frames
        // switch, for 0.25 s doubling to 2 s at most
        static uint32_t s_smoothUntil = 0, s_backoff = 15, s_slowRun = 0, s_goodRun = 0, s_slowBits = 0;
        static bool s_probing = false;
        if (s_frame < s_smoothUntil)
            steady = true;
        else
        {
            if (s_lastMode == 1 && ms < 200.0)
            {
                s_slowBits = ((s_slowBits << 1) | (ms > 17.5 ? 1u : 0u)) & 0xFFu;
                if (ms > 17.5)
                    s_goodRun = 0;
                else if (++s_goodRun >= 120u)
                {
                    s_backoff = 15;
                    s_probing = false;
                }
                int slow = 0;
                for (uint32_t b = s_slowBits; b; b &= b - 1u)
                    ++slow;
                s_slowRun = slow >= 3 ? 2u : 0u;
            }
            if (s_slowRun >= 2u)
            {
                s_slowBits = 0;
                if (s_probing)
                    s_backoff = std::min<uint32_t>(s_backoff * 2u, 120u);
                s_smoothUntil = s_frame + s_backoff;
                s_slowRun = 0;
                s_goodRun = 0;
                s_probing = true;
                steady = true;
                static int s_logged = 0;
                if (s_logged++ < 30)
                    std::fprintf(stderr, "[split] smooth: both views do not fit in a frame here, halves take turns for %.1f s\n",
                                 s_backoff / 60.0);
            }
        }
    }
    int mode = 1;
    // (2026-12-03 experiment, PS2X_SPLIT_PERF=hostfirst) when the two views do not fit: player 1's view every frame,
    // player 2's every other frame (both, player 1 only, ...) instead of each taking turns (host 60, guest 30)
    if (steady && s_perf == 4)
        mode = (s_turn ^= 1) ? 1 : 2;
    else if (steady)
        mode = (s_turn ^= 1) ? 2 : 3;
    else if (s_lastMode != 1)
        s_avgMs = 16.7;
    s_lastMode = mode;
    return mode;
}

// ---- Enemy areas wake up for either player. EcGenerate::CheckIn (0x2d61d0) tests one point, GetStageCntlPos() (where
// "the player" is), against each enemy set's area (CheckGenerateCol 0x2d6d60, radius 3.0). When that says "outside",
// the hook asks again with player 2's position (CPlayer +0x3b0): a set is "inside" when either player is in it, so a
// group appears when player 2 walks in on their own too. Sets with nobody in them stay "outside" as before.
// LOCAL PATCH (2026-11-26, "the gate did not open"): GetStageCntlPos() is StageCntl's CACHED position, and in split
// screen pass B runs StageCntl::CameraInfoUpdate with player 2's camera, so during the next frame's logic it holds
// player 2's spot: player 1 walking in never woke a set (a straight walk from the start to the first barrier spawned
// nothing; the barrier then waited forever for sets that never came). So when the first test says "outside", it is
// asked again with player 1's own position (CPlayer +0x3b0), then with player 2's (when standing).
namespace
{
    int g_areaStep = 0; // 0 nothing retried yet, 1 player 1's point tried, 2 player 2's point tried
}
uint32_t ps2xCoopAreaRetry(uint8_t *rdram, uint32_t inside)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (inside || !ps2xCoopPlayersValid(rdram))
    {
        g_areaStep = 0;
        return 0u;
    }
    const bool p1Up = rdu(rdram, g_coopP1 + 0x46Cu) == 0u && rdu(rdram, g_coopP1 + 0x468u) == 0u;
    if (g_areaStep == 0)
    {
        g_areaStep = 1;
        if (p1Up)
            return g_coopP1 + 0x3B0u;
    }
    if (g_areaStep == 1 && rdu(rdram, g_coopP2 + 0x46Cu) == 0u && rdu(rdram, g_coopP2 + 0x468u) == 0u)
    {
        g_areaStep = 2;
        return g_coopP2 + 0x3B0u;
    }
    g_areaStep = 0;
    return 0u;
}

// Player 2's camera is being run now (ps2xCoopCamStep between its Main and the state swap back): mods that keep camera
// state (the close-up camera's usual distance) keep player 2's apart.
bool ps2xCoopCameraRunIsP2() { return g_p2CamRunStep == 1 || g_p2CamRunStep == 2 || (g_p2CamRunStep >= 5 && g_p2CamRunStep <= 8); }

// ---- Co-op double TATE (runner_patches.py section 28). The TATE finish ("BeKilled" in the game's code) is started by
// CStageChara::Main for THE player only (+0x3d0): StartBeKilled on that CPlayer, then the TATE camera; the kill chain
// (+0x1f0, AddBeKilledRemoveCount from CPlayer::CollisionCallHit) is already shared, kills by either player count.
// Right after the game starts it for its player, the hook starts it for the other one too (same level), and ends it
// with the game's own EndBeKilled: both Hotsumas strike the finishing pose together. The split screen is already whole
// during a TATE (ps2xTateActive), so the TATE camera shows it to both. Only a player who is standing joins in.
// phase 0 = start, 1 = end. Returns the other player's CPlayer to call the same function for, or 0.
// LOCAL PATCH (co-op TATE by who earned it, user 2026-11-27: "the TATE should only be joined if both players
// contributed to the group of kills ... individual to your screen if only you did it"). Each kill that goes into the
// TATE's group (CPlayer::CollisionCallHit -> AddEnemyKilled, hook at 0x24dd28, the hitting CPlayer in s5) is counted per
// player; the group is forgotten when the game clears it (_clearEnemyKilled 0x2d84f0, the chain ran out) and after a
// TATE. When the TATE starts (hook at 0x2d75f0, before StartBeKilled):
//   both players' kills -> both strike the finish (ps2xCoopTateOther), shown whole as before;
//   only player 1's     -> player 1 alone, and the split screen stays (player 2 keeps their own view);
//   only player 2's     -> player 2 becomes THE player (CStageChara +0x3d0) for this TATE, so the game runs the whole
//                          finish (pose, TATE camera) on player 2; put back when it ends (hook at 0x2d769c). Shown
//                          whole for now.
namespace
{
    uint32_t g_tateKills[2] = {0u, 0u};
    bool g_tateRunning = false, g_tateSolo = false, g_tateSwapped = false;
    bool g_tateP2Mode = false; // player 2 has this TATE alone (see ps2xCoopTateBegin)
    int64_t g_tateEndedAt = 0; // ps2x::gameMs (netplay M2: frames in netplay mode)
    bool g_tateEndedSeen = false;
    uint32_t g_tateSavedPlayer = 0u;
}
// player 1 earned this TATE alone: the split screen stays (ps2xSplitDecideMode)
bool ps2xCoopTateSoloKeepsSplit();
void ps2xCoopNoteKill(uint32_t player)
{
    extern uint32_t g_coopP1, g_coopP2;
    if (!g_coopP2)
        return;
    if (player == g_coopP1)
        ++g_tateKills[0];
    else if (player == g_coopP2)
        ++g_tateKills[1];
}
void ps2xCoopKillsCleared()
{
    if (!g_tateRunning)
        g_tateKills[0] = g_tateKills[1] = 0u;
}
void ps2xCoopTateBegin(uint8_t *rdram, uint32_t chara)
{
    extern uint32_t g_coopP1, g_coopP2;
    g_tateRunning = false;
    g_tateSolo = g_tateSwapped = false;
    if (!g_coopP2 || !g_coopP1 || !chara || !ps2xCoopPlayersValid(rdram))
        return;
    g_tateRunning = true;
    const uint32_t k1 = g_tateKills[0], k2 = g_tateKills[1];
    g_tateSolo = (k1 == 0u) != (k2 == 0u);
    const uint32_t thePlayer = rdu(rdram, chara + 0x3D0u);
    // (2026-11-27, user: player 2's own TATE showed whole, like a joint one) player 2 alone: player 1 stays THE player;
    // the TATE pose runs on player 2 (CPlayer Start/Process/EndBeKilled redirected: ps2xCoopTatePlayer) and the TATE
    // camera runs in player 2's own camera (CCameraControl Start/Process/EndBeKilled skipped for the stage camera and
    // made in ps2xCoopCamStep's run for player 2), so it shows only in player 2's half; the split stays.
    g_tateP2Mode = false;
    if (g_tateSolo && k2 != 0u && thePlayer == g_coopP1)
    {
        int32_t hp = 0;
        std::memcpy(&hp, rdram + ((g_coopP2 + 0x32Cu) & 0x01FFFFFFu), 4u);
        if (hp > 0 && rdu(rdram, g_coopP2 + 0x46Cu) == 0u && rdu(rdram, g_coopP2 + 0x468u) == 0u)
            g_tateP2Mode = true;
    }
    if (!g_tateSolo)
    {
        extern void ps2xAchEvent(const char *name); // LOCAL PATCH (achievements): both players strike the TATE
        ps2xAchEvent("coop_double_tate");
    }
    std::fprintf(stderr, "[coop] TATE: kills player 1 %u, player 2 %u -> %s\n", k1, k2,
                 !g_tateSolo ? "both strike" : g_tateP2Mode ? "player 2 alone, in player 2's half" : k1 ? "player 1 alone, in player 1's half" : "player 1 (player 2 cannot)");
}
bool ps2xCoopTateSoloKeepsSplit() { return g_tateRunning && g_tateSolo; }
// CPlayer::Start / Process / EndBeKilled (hooks at their entries, a0): player 1 -> player 2 while player 2 has it alone
uint32_t ps2xCoopTatePlayer(uint32_t player)
{
    extern uint32_t g_coopP1, g_coopP2;
    return g_tateP2Mode && player == g_coopP1 && g_coopP2 ? g_coopP2 : player;
}
// CCameraControl::Start (what 0, a1 = level) / Process (1) / EndBeKilled (2) for the stage camera while player 2 has
// the TATE alone: skipped (true) and made in player 2's camera run instead
bool ps2xCoopCamTateSkip(int what, uint32_t level)
{
    extern bool ps2xCoopCameraRunIsP2();
    if (!g_tateP2Mode || ps2xCoopCameraRunIsP2())
        return false;
    if (what == 0)
    {
        g_camTatePendStart = true;
        g_camTateLevel = level;
        g_camTateOn = true;
    }
    else if (what == 2)
    {
        g_camTatePendEnd = true;
        g_camTateOn = false;
    }
    return true;
}
void ps2xCoopTateEnd(uint8_t *rdram, uint32_t chara)
{
    extern uint32_t g_coopP1;
    if (!g_tateRunning || !chara || rdu(rdram, chara + 0x1E8u) != 0u)
        return; // (no TATE of ours, or it still runs)
    if (g_tateSwapped && g_tateSavedPlayer == g_coopP1 && g_coopP1)
    {
        int32_t hp = 0;
        std::memcpy(&hp, rdram + ((g_coopP1 + 0x32Cu) & 0x01FFFFFFu), 4u);
        if (hp > 0 && rdu(rdram, g_coopP1 + 0x46Cu) == 0u && rdu(rdram, g_coopP1 + 0x468u) == 0u)
            std::memcpy(rdram + ((chara + 0x3D0u) & 0x01FFFFFFu), &g_coopP1, 4u); // (a fallen player 1 stays out)
    }
    g_tateRunning = g_tateSolo = g_tateSwapped = false;
    g_tateP2Mode = false;
    g_tateKills[0] = g_tateKills[1] = 0u;
    g_tateEndedAt = ps2x::gameMs();
    g_tateEndedSeen = true;
}
// LOCAL PATCH (user 2026-11-27: "after the TATE it still does not go back to split screen quick enough"): the screen
// is whole exactly while the game's TATE runs (CStageChara +0x1e8, between the begin and end hooks above), not until
// its letterbox bars stop (they stay up a few seconds more while the enemies' deaths play out). The bars are the
// fallback only when no co-op TATE was seen.
bool ps2xCoopTateWhole()
{
    extern bool ps2xTateActive();
    if (g_tateRunning)
        return !ps2xCoopTateSoloKeepsSplit();
    const bool justEnded = g_tateEndedSeen &&
                           ps2x::gameMs() - g_tateEndedAt < 4000;
    return !justEnded && ps2xTateActive();
}
bool ps2xCoopTateJustEnded()
{
    return g_tateEndedSeen && ps2x::gameMs() - g_tateEndedAt < 4000;
}

uint32_t ps2xCoopTateOther(uint8_t *rdram, uint32_t player, int phase)
{
    extern uint32_t g_coopP1, g_coopP2;
    static bool s_joined = false;
    PS2X_NETSTATE(s_joined);
    if (!g_coopP2 || !g_coopP1 || !ps2xCoopPlayersValid(rdram))
    {
        s_joined = false;
        return 0;
    }
    const uint32_t other = player == g_coopP1 ? g_coopP2 : player == g_coopP2 ? g_coopP1 : 0u;
    if (!other)
        return 0;
    if (phase == 1)
    {
        if (!s_joined)
            return 0;
        s_joined = false;
        std::fprintf(stderr, "[coop] double TATE: done for both players\n");
        return other;
    }
    if (g_tateSolo) // (only one player earned it: they strike alone)
        return 0;
    if (s_joined) // (already started for this TATE: a resumed call)
        return 0;
    int32_t hp = 0;
    std::memcpy(&hp, rdram + ((other + 0x32Cu) & 0x01FFFFFFu), 4u);
    if (hp <= 0 || rdu(rdram, other + 0x46Cu) != 0u || rdu(rdram, other + 0x468u) != 0u)
        return 0;
    s_joined = true;
    std::fprintf(stderr, "[coop] double TATE: player %d joins the finish\n", other == g_coopP2 ? 2 : 1);
    return other;
}

// (test) PS2X_COOP_TEST_TATE=<seconds>: a TATE without having to win the fight. CStageChara::Main (runner_patches.py
// section 28b) asks here each frame: at that time the game's own "TATE requested" flag (+0x1ec) is set once, and the
// next start check reads the kill chain as level 2, so the game's real TATE start runs (only when no enemy is alive).
// what = 0: per frame (may set the flag), 1: the level just read (returns the level to use).
int ps2xCoopTestTate(uint8_t *rdram, uint32_t chara, int what, int level)
{
    static const double s_at = std::getenv("PS2X_COOP_TEST_TATE") ? std::atof(std::getenv("PS2X_COOP_TEST_TATE")) : -1.0;
    static bool s_armed = false, s_done = false;
    if (s_at < 0.0 || s_done)
        return level;
    if (what == 0)
    {
        static const auto s_start = std::chrono::steady_clock::now();
        if (!s_armed && std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count() >= s_at)
        {
            s_armed = true;
            const uint32_t one = 1;
            std::memcpy(rdram + ((chara + 0x1ECu) & 0x01FFFFFFu), &one, 4u);
            std::fprintf(stderr, "[coop] test: TATE requested\n");
        }
        else if (s_armed && rdu(rdram, chara + 0x1E8u) != 0u)
        {
            s_done = true;
            std::fprintf(stderr, "[coop] test: TATE started\n");
        }
        return level;
    }
    if (s_armed)
    {
        const uint32_t one = 1; // (keeps asking until no enemy is alive and the game starts it)
        std::memcpy(rdram + ((chara + 0x1ECu) & 0x01FFFFFFu), &one, 4u);
        return level < 2 ? 2 : level;
    }
    return level;
}

// ---- Split screen, narrow views (speed plan step 2; PS2X_SPLIT_ZOOM=1 or [coop] narrow_views = true while it is being
// tested). Side by side, each half used to show the middle half of a full-width picture: the game drew (and ran VU1 for)
// a whole scene of which half was never seen. With narrow views each pass's view is twice as narrow (HyScreen +0x28 x 2,
// ps2_hud_mod.cpp ps2xFovApply), so the game culls what that half does not show, and the compositor squeezes each whole
// picture into its half (gs_pcsx2.cpp). The HUD is drawn twice as wide to come out the same (ps2xHud2DSqueeze).
// Measured (same 2-player fight, smooth mode): seconds under 58 fps 14 -> 1 of ~95, mean 1% low 33 -> 44 fps.
bool ps2xSplitZoom()
{
    // On by default (benchmark, 3-4 runs each of the same 2-player fight, smooth mode: seconds under 58 fps 26 -> 7.5 of
    // 90, mean 1% low 30.7 -> 36.0 fps). Off: [coop] narrow_views = false, or PS2X_SPLIT_ZOOM=0.
    static const char *s_env = std::getenv("PS2X_SPLIT_ZOOM");
    if (!ps2xSplitActive()) // (both layouts: side by side narrows the width, top / bottom the height)
        return false;
    extern bool ps2xNetWholeViews(); // (online: each window shows one player's whole, normal view)
    if (ps2xNetWholeViews())
        return false;
    if (s_env)
        return s_env[0] != '0';
    static uint64_t s_version = ~0ull;
    static bool s_on = true;
    const uint64_t v = ps2x::settings::version(); // (asked on every HUD draw: re-read only when settings change)
    if (v != s_version)
    {
        s_version = v;
        s_on = ps2x::settings::get("coop", "narrow_views") != "false";
    }
    return s_on;
}

// ---- Enemy registry (runner_patches.py section 29: CEnemyBase::CEnemyBase / ~CEnemyBase, every enemy and boss goes
// through them) and players being destroyed (CPlayer::~CPlayer).
namespace
{
    std::unordered_set<uint32_t> g_enemies;
}
void ps2xCoopEnemyMade(uint32_t object) { g_enemies.insert(object & 0x01FFFFFFu); }
void ps2xCoopEnemyGone(uint32_t object) { g_enemies.erase(object & 0x01FFFFFFu); }
bool ps2xCoopIsEnemy(uint32_t object) { return g_enemies.count(object & 0x01FFFFFFu) != 0; }
// LOCAL PATCH (2026-11-26, "when I click Retry it restarts in single player"): a Retry rebuilds player 1, usually at
// the same address, so the spawn step's "this player 1 already has a player 2" check (same view, same player 1)
// skipped making player 2. Now the record is cleared when the player is destroyed: the next player 1 always gets a
// new player 2.
void ps2xCoopPlayerGone(uint8_t *rdram, uint32_t player)
{
    (void)rdram;
    extern uint32_t g_coopP1, g_coopP2;
    if (!player)
        return;
    if (player == g_p2DrawHidden)
        g_p2DrawHidden = 0; // (gone: nothing to put back)
    if (player == g_coopP2)
    {
        p2ConfigSave(rdram, player); // (their items and ninjutsu, for the next area: p2ConfigLoad)
        g_coopP2 = 0;
        g_p2Step = 0;
        ps2xCoopP2CamStateReset();
        std::fprintf(stderr, "[coop] player 2 removed (stage left / retry): made again with the next player 1\n");
    }
    else if (player == g_coopP1)
    {
        g_p2View = 0; // (the spawn step must not take the next player 1 for this one)
        std::fprintf(stderr, "[coop] player 1 removed\n");
    }
}


// LOCAL PATCH (co-op save states, user 2026-11-28: "I hit save then loaded ... it's frozen, and the screen is broken").
// A save state holds the game's memory, not the co-op code's own steps: player 2's camera run (g_p2CamRunStep), the
// guest-call chains (g_camStep, g_sightStep, g_areaStep), player 2's making (g_p2Step) and, while player 2's half is
// drawn, player 1's stage camera swapped out (g_stageCamSaved / g_passBHySaved). Loaded half way through one of
// those, the game started its frame again while the co-op code waited for a later step: the game thread ran and never
// finished a frame. Now a state is only written with all of them at rest (player 1's camera put back first: the next
// pass B swaps it again), and after a load they all start from rest, player 2's camera seeded from the loaded one.
bool ps2xCoopSaveStateClean(uint8_t *rdram, std::string &why)
{
    if (!g_coopP2)
        return true;
    if (g_camStep != 0 || g_sightStep != 0 || g_areaStep != 0 || g_p2Step != 0 || g_p2CamRunStep != 0 ||
        !ps2xCoopLockAtRest())
    {
        why = "co-op is half way through a step";
        return false;
    }
    if (rdram && g_stageCamSaved)
        ps2xSplitStageCamera(rdram, false);
    // (2026-11-29) a HUD hidden for the other half is put back first: the state must not keep its "not drawn" flag
    // (after a load nothing would clear it, and that player's HUD would stay hidden and never update)
    if (rdram && (g_hudHiddenTask || g_p2DrawHidden))
        ps2xCoopHudHide(rdram, false);
    return true;
}
void ps2xCoopStateLoaded()
{
    g_camStep = 0;
    g_sightStep = 0;
    g_sightUnion = false;
    g_sightDoneB = false;
    g_areaStep = 0;
    g_p2Step = 0;
    g_p2CamRunStep = 0;
    g_stageCamSaved = 0;
    g_passBHySaved = false;
    g_stageCamTargetSaved = false;
    g_tateRunning = g_tateSolo = g_tateSwapped = g_tateP2Mode = false;
    g_hitPoint = 0;
    g_hudHiddenTask = 0; // (the loaded memory has the HUDs as they were saved: nothing of ours to put back)
    ps2xCoopLockReset();
    ps2xCoopP2CamStateReset();
    std::fprintf(stderr, "[coop] state loaded: co-op steps reset, player 2's camera seeded again\n");
}

// LOCAL PATCH (netplay resync / join, 2026-12-05): the co-op code's own state travels with a netplay save state
// (runtime/ps2_netstate.h). Function-local ones register where they are declared.
PS2X_NETSTATE(g_splitPass);
PS2X_NETSTATE(g_splitScreen);
PS2X_NETSTATE(g_splitSaved);
PS2X_NETSTATE(g_drawApplied);
PS2X_NETSTATE(g_enterScreen);
PS2X_NETSTATE(g_enterSaved);
PS2X_NETSTATE(g_markSent);
PS2X_NETSTATE(g_endPending);
PS2X_NETSTATE(g_framePass);
PS2X_NETSTATE(g_splitOn);
PS2X_NETSTATE(g_mode);
PS2X_NETSTATE(g_pictureDueMode);
PS2X_NETSTATE(g_camSaved);
PS2X_NETSTATE(g_camPos);
PS2X_NETSTATE(g_splitGp);
PS2X_NETSTATE(g_stageCamSaved);
PS2X_NETSTATE(g_stageCamEye);
PS2X_NETSTATE(g_stageCamTarget);
PS2X_NETSTATE(g_stageCamTargetSaved);
PS2X_NETSTATE(g_passBSavedHy);
PS2X_NETSTATE(g_passBHySaved);
PS2X_NETSTATE(g_coopP2CamX);
PS2X_NETSTATE(g_coopP2CamY);
PS2X_NETSTATE(g_p2CamInit);
PS2X_NETSTATE(g_p2Yaw);
PS2X_NETSTATE(g_p2LastPos);
PS2X_NETSTATE(g_coopP1);
PS2X_NETSTATE(g_camStep);
PS2X_NETSTATE(g_camCntl);
PS2X_NETSTATE(g_splitRenderedB);
PS2X_NETSTATE(g_hudHiddenTask);
PS2X_NETSTATE(g_hudHiddenFlags);
PS2X_NETSTATE(g_p2CutsceneHide);
PS2X_NETSTATE(g_p2DrawHidden);
PS2X_NETSTATE(g_p2DrawSavedBit);
PS2X_NETSTATE(g_vanishFromScroll);
PS2X_NETSTATE(g_sightDoneB);
PS2X_NETSTATE(g_hitPoint);
PS2X_NETSTATE(g_lockPhase);
PS2X_NETSTATE(g_lockNext);
PS2X_NETSTATE(g_lockChara);
PS2X_NETSTATE(g_lockSavedThe);
PS2X_NETSTATE(g_lockRestore);
PS2X_NETSTATE(g_lockGuard);
PS2X_NETSTATE(g_sightStep);
PS2X_NETSTATE(g_sightUnion);
PS2X_NETSTATE(g_sightArea);
PS2X_NETSTATE(g_sightAreaSaved);
PS2X_NETSTATE(g_p2ObjSight);
PS2X_NETSTATE(g_coopP2);
PS2X_NETSTATE(g_p2Step);
PS2X_NETSTATE(g_p2View);
PS2X_NETSTATE(g_p2SavedX);
PS2X_NETSTATE(g_modelFileGuest);
PS2X_NETSTATE(g_p2Model);
PS2X_NETSTATE(g_p2File);
PS2X_NETSTATE(g_p2FileRaw);
PS2X_NETSTATE(g_p2FreeingFile);
PS2X_NETSTATE(g_p2CopiesView);
PS2X_NETSTATE(g_p2FreeNow);
PS2X_NETSTATE(g_p2Config);
PS2X_NETSTATE(g_p2CamStateInit);
PS2X_NETSTATE(g_p2CamResyncBody);
PS2X_NETSTATE(g_p2CamRunStep);
PS2X_NETSTATE(g_p2CamCtl);
PS2X_NETSTATE(g_p2CamChara);
PS2X_NETSTATE(g_p2CamHy);
PS2X_NETSTATE(g_p2CamP1);
PS2X_NETSTATE(g_camTatePendStart);
PS2X_NETSTATE(g_camTatePendEnd);
PS2X_NETSTATE(g_camTateOn);
PS2X_NETSTATE(g_camTateLevel);
PS2X_NETSTATE(g_curTask);
PS2X_NETSTATE(g_coopFrame);
PS2X_NETSTATE(g_choices);
PS2X_NETSTATE(g_choiceNext);
PS2X_NETSTATE(g_posHist);
PS2X_NETSTATE(g_posHistSlow);
PS2X_NETSTATE(g_posHistN);
PS2X_NETSTATE(g_reviveTarget);
PS2X_NETSTATE(g_reviveStep);
PS2X_NETSTATE(g_respawnWho);
PS2X_NETSTATE(g_respawnLeft);
PS2X_NETSTATE(g_coopTargetCount);
PS2X_NETSTATE(g_mainSwapSaved);
PS2X_NETSTATE(g_mainSwapHy);
PS2X_NETSTATE(g_areaStep);
PS2X_NETSTATE(g_tateKills);
PS2X_NETSTATE(g_tateRunning);
PS2X_NETSTATE(g_tateSolo);
PS2X_NETSTATE(g_tateSwapped);
PS2X_NETSTATE(g_tateP2Mode);
PS2X_NETSTATE(g_tateEndedAt);
PS2X_NETSTATE(g_tateEndedSeen);
PS2X_NETSTATE(g_tateSavedPlayer);
PS2X_NETSTATE_VECTOR(g_modelFile);
PS2X_NETSTATE_VECTOR(g_p2Free);
static const bool s_netstateEnemies = ::ps2x::netstate::addCustom(PS2X_NETSTATE_KEY(g_enemies),
    [](std::vector<uint8_t> &o) { std::vector<uint32_t> v(g_enemies.begin(), g_enemies.end()); std::sort(v.begin(), v.end()); ::ps2x::netstate::appendVector(o, v); },
    [](const uint8_t *p, size_t n) { std::vector<uint32_t> v; ::ps2x::netstate::readVector(v, p, n); std::unordered_set<uint32_t> s(v.begin(), v.end()); g_enemies.swap(s); },
    [] { std::unordered_set<uint32_t> s; g_enemies.swap(s); });
