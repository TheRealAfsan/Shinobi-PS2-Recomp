#pragma once
// LOCAL PATCH (netplay phase 3, 2026-12-04, reference/netplay_plan.md sections 5a-5c): lockstep. Each PC runs its own game;
// each frame's input of both players is swapped over the network and the game uses frame T's input only when both are there.
// The host plays port 0, the guest port 1. Netplay mode (ps2x::deterministic) makes the rest of the game identical.
//
//   PS2X_LOCKSTEP=host:<dir> | guest:<dir>   test session: the two connection codes are swapped as files in <dir>
//   PS2X_LOCKSTEP=host:lobby | guest:lobby:<ROOM>   online: through the lobby (PS2X_LOBBY / [online] lobby / built in)
//   PS2X_LOCKSTEP_DELAY=<frames>             input delay (default 2)
//   PS2X_LOCKSTEP_LAG_MS=<ms>                test: hold every received input that long before using it (a slow network)

#include <cstdint>

struct LsInput
{
    uint16_t buttons = 0xFFFF; // active-low, as the pad report
    uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    int16_t aimX = 0, aimY = 0; // mouse camera (netplay I2)
    // (2026-12-05) bit 0: this PC cannot fit both split-screen views in a frame - both games let the halves take turns
    // (the same frames on both PCs: it travels with the input, like the buttons)
    // (2026-12-09, net version 6) bits 0-1: the split level this PC asks for (0 both views every frame, 1 "mixed": both,
    // one, both, the other = each player's own view on 3 frames of 4, 2 halves take turns); bits 2-7: this PC's work
    // for a frame with both views, in 0.5 ms (for the other PC's log only: never used by the game)
    uint8_t flags = 0;
};
// This PC's flags for the input it samples now (game thread, once per frame); see ps2_lockstep.cpp.
uint8_t ps2xLockstepLocalFlags(uint64_t tick);
// The split-screen views take turns this frame: either player's last input asked for it (same answer on both PCs).
bool ps2xLockstepTurnsWanted();
// (2026-12-09) The split level for this frame: the higher of the two players' last inputs (0, 1 mixed, 2 turns), the same
// on both PCs.
int ps2xLockstepSplitLevel();
// What ps2xSplitDecideMode chose for the frame (1 both views, 2 / 3 halves taking turns), for the measurement above.
void ps2xLockstepNoteSplitMode(int mode);

bool ps2xLockstepActive();
// This PC's port: 0 host (player 1), 1 guest (player 2), -1 no lockstep. Its window shows only that player's view.
int ps2xLockstepLocalPort();
// This PC's own input for the frame being played at `tick` (sampled once per frame): used D frames later on both PCs.
void ps2xLockstepSample(uint64_t tick, const LsInput &in);
// The input the game uses on `port` at `tick`; waits (game thread) until the other player's has arrived.
void ps2xLockstepGet(int port, uint64_t tick, LsInput &out);
// Every vblank (game thread): checks and stats. `memoryHash` is this PC's game-memory checksum when tick % 60 == 0.
void ps2xLockstepVblank(uint64_t tick, uint64_t memoryHash);

// Connection quality for the on-screen panel (bottom left) and the logs.
#include <string>
struct LsStats
{
    bool host = false, connected = false, autoDelay = true;
    const char *state = "";
    double rttMs = 0.0, jitterMs = 0.0;          // round trip (smoothed) and its jitter
    double lossInPct = 0.0, lossOutPct = 0.0;    // last 2 s: packets of theirs we lost / of ours they lost
    double lossTotalPct = 0.0;                   // inbound, whole session
    int delay = 0;                               // this PC's input delay (frames)
    double advFrames = 0.0;                      // how far this game runs ahead of the other's (pacing pulls it to 0)
    uint64_t checksOk = 0, desyncs = 0;          // memory checks every second
    uint64_t waits = 0, waitMs = 0;              // frames that waited for the other's input, last second
    uint64_t frame = 0;
    double sessionSeconds = 0.0, connectedSeconds = 0.0;
    std::string path;                            // direct / relay
    std::string room;                            // lobby room code ("" without the lobby)
    bool peerGone = false;                       // the other player left (closed, failed or silent 5 s)
    uint64_t waitingNowMs = 0;                   // the game is waiting for the other's input right now, this long
    bool resyncing = false;                      // (R1) the host's state is being sent / loaded
    int resyncPct = 0;
    uint64_t resyncs = 0;                        // times re-synced this session
    uint64_t desyncsNow = 0;                     // failed checks since the last resync
    bool peerPaused = false;                     // the other player has their menu open (their game stands still)
    bool rejoining = false;                      // host: a new player 2 is connected and getting ready (we play alone)
    bool joining = false;                        // guest: we joined a running game, the host's state is not loaded yet
};
bool ps2xLockstepPeerGone();
bool ps2xLockstepStats(LsStats &out); // false: no lockstep session

// Before the game boots (main, before settings load): connect; the host sends its gameplay settings + memory card, the guest
// plays the session with them (its own settings and saves untouched). false: the session could not start.
#include <filesystem>
bool ps2xLockstepPreBoot(const std::filesystem::path &elfPath);
