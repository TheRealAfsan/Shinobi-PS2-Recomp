// LOCAL PATCH (netplay phase 3, 2026-12-04): lockstep input exchange. See ps2_lockstep.h and reference/netplay_plan.md.
//
// Packets (over the encrypted channel of ps2_netplay.cpp):
//   kLsInput: u32 first frame, u8 count, u32 newest frame of the other's we hold (ack), u32 packet number, u32 the
//             sender's current frame, u8 the sender's input delay, then count x 11 bytes (u16 buttons, u8 lx ly rx ry,
//             i16 aimX aimY, u8 flags). The last up to 32 frames the other has not acked: a lost packet is covered by the next one,
//             nothing is resent on request.
//   kLsCheck: u64 frame, u64 game-memory checksum (every 60 frames), u32 epoch. A mismatch is logged ("DESYNC") and the
//             host re-syncs player 2 (below).
//   (all input / check packets end their header with the session's resync epoch: packets from before a resync are dropped)
//   kLsState / kLsStateNeed / kLsStateLoaded (2026-12-04, resync R1): the host's whole machine state at frame F, zlib,
//             in 1 KB chunks (u32 epoch, u32 total, u32 index, u64 F, data); the guest asks again for missing chunks
//             (u32 epoch, u16 n, n x u32) and says when it has loaded it (u32 epoch, u64 F). Both then play on from F with
//             frames F..F+8 neutral on both ports and new packets only (the epoch).
//   kLsPing / kLsPong: u64 sender's clock (echoed), u16 the sender's inbound packet loss (per mille) - round trip,
//             jitter and both directions' loss for the on-screen stats and the automatic input delay.
//
// Input delay (2026-12-04): each PC stamps its own input "delay" frames ahead. Either PC may change its own delay at any
// time without telling the other: the stream it sends is still one input per frame, so both games still use the same
// input for every frame. Auto (default): the smallest delay that covers half the round trip + jitter, raised while
// frames keep waiting, lowered slowly. PS2X_LOCKSTEP_DELAY=<n> fixes it.
// Pacing: the PC that runs ahead of the other (frame advantage) moves its own 60 Hz beat later by a fraction of a
// millisecond per frame (EeScheduler, host deadlines only - the game's cycles do not change), so neither waits.
#include "ps2_lockstep.h"
#include "ps2_netplay.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_netplay_mode.h"
#include "runtime/ps2_ingame_menu.h"
#include "ps2_net_http.h"
#include "ps2_lobby_default.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "runtime/ps2_savestate.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace
{
    constexpr uint8_t kLsInput = 13, kLsCheck = 14, kLsPing = 15, kLsPong = 16;
    constexpr uint8_t kLsPack = 17, kLsPackNeed = 18, kLsPackDone = 19; // session pack (before boot)
    constexpr uint8_t kLsState = 20, kLsStateNeed = 21, kLsStateLoaded = 22; // resync (R1)
    constexpr uint8_t kLsBye = 23;
    // (rejoin, 2026-12-05) guest -> host: "I joined a game that is already running and my game has started: send me
    // your state" (sent once a second until the state comes)
    constexpr uint8_t kLsJoin = 24; // this player quits (sent 3 times at a normal exit: the other carries on at once)
    constexpr uint32_t kPackChunk = 1024;
    constexpr size_t kEntry = 11, kHeader = 22; // (+ u32 epoch at 18)
    constexpr size_t kStateHeader = 20;
    constexpr uint64_t kResyncNeutral = 8; // frames after a resync both PCs play with neutral input on both ports
    constexpr double kFrameMs = 1001.0 / 60.0;
    constexpr uint32_t kMaxSend = 32;

    struct Setup
    {
        bool active = false, host = false;
        std::string dir;
        uint64_t delay = 2;   // fixed delay (autoDelay false)
        bool autoDelay = true;
        // LOCAL PATCH (2026-12-05): 2, not 1 - two PCs' frames never line up to the millisecond; at 1 the delay kept
        // bouncing 1 -> 4 -> 1 and each drop made both games wait (two-PC test and W12)
        uint64_t minDelay = 2;
        uint64_t lagUs = 0;
        bool pacing = true;
    };
    const Setup &setup()
    {
        static const Setup s = []() {
            Setup r;
            const char *e = std::getenv("PS2X_LOCKSTEP");
            if (!e || !*e)
                return r;
            const std::string v = e;
            const size_t colon = v.find(':');
            if (colon == std::string::npos)
                return r;
            r.host = v.substr(0, colon) == "host";
            r.dir = v.substr(colon + 1);
            r.active = true;
            if (const char *d = std::getenv("PS2X_LOCKSTEP_DELAY"); d && *d && std::string(d) != "auto")
            {
                r.delay = static_cast<uint64_t>(std::max(0, std::atoi(d)));
                r.autoDelay = false;
            }
            if (const char *d = std::getenv("PS2X_LOCKSTEP_DELAY_MIN"))
                r.minDelay = static_cast<uint64_t>(std::max(1, std::atoi(d)));
            if (const char *pc = std::getenv("PS2X_LOCKSTEP_PACING"))
                r.pacing = pc[0] != '0';
            if (const char *l = std::getenv("PS2X_LOCKSTEP_LAG_MS"))
                r.lagUs = static_cast<uint64_t>(std::max(0, std::atoi(l))) * 1000u;
            return r;
        }();
        return s;
    }

    uint64_t nowUs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    struct Received
    {
        LsInput in;
        uint64_t usableAtUs = 0; // PS2X_LOCKSTEP_LAG_MS
    };

    std::mutex g_mutex;
    std::condition_variable g_cv;
    std::map<uint64_t, LsInput> g_local;     // this PC's input by frame
    std::map<uint64_t, Received> g_remote;   // the other's
    uint64_t g_localNewest = 0;              // newest frame stamped here (0 = none yet)
    uint64_t g_localFirst = 0;               // first frame stamped here
    uint64_t g_ackedByRemote = 0;            // newest of ours the other holds
    uint64_t g_remoteNewest = 0;             // newest of theirs we hold
    std::map<uint64_t, uint64_t> g_myChecks, g_theirChecks;
    uint64_t g_checksOk = 0, g_desyncs = 0;
    uint64_t g_waits = 0, g_waitUs = 0, g_lastSendUs = 0;
    std::atomic<bool> g_started{false};

    // connection quality (g_mutex)
    uint64_t g_delay = 2;                    // this PC's input delay now
    uint32_t g_txSeq = 0;                    // input packets sent
    uint32_t g_rxWindowFirst = 0, g_rxWindowMax = 0, g_rxWindowCount = 0; // inbound packet numbers this window
    bool g_rxWindowOpen = false;
    uint64_t g_rxWindowStartUs = 0;
    uint64_t g_rxTotal = 0, g_rxExpectedTotal = 0;
    double g_lossInPct = 0.0, g_lossOutPct = 0.0;
    double g_rttMs = 0.0, g_rttMinMs = 1e9, g_jitterMs = 0.0;
    double g_netRttMs = 0.0;                 // the network's own round trip (without PS2X_LOCKSTEP_LAG_MS): frame advantage
    uint64_t g_peerWaits = 0;                // frames the other PC waited for OUR input, its last second (from its pings)
    uint64_t g_peerWaitsUsed = 0;            // (log) the waits that last raised the delay
    uint64_t g_lastPingUs = 0;
    uint64_t g_theirTick = 0, g_theirTickAtUs = 0, g_theirDelay = 0;
    double g_advFrames = 0.0;                // how far this PC's game runs ahead of the other's (smoothed)
    uint64_t g_tickNow = 0;
    uint64_t g_recentWaits = 0, g_recentWaitUs = 0;  // over the last 60 frames
    uint64_t g_shownWaits = 0, g_shownWaitMs = 0;    // last finished 60-frame window (for the panel)
    uint64_t g_delayLowFor = 0;              // evaluations in a row the delay could be lower
    uint64_t g_startUs = 0, g_connectedAtUs = 0;
    uint64_t g_paceShiftTotalUs = 0;
    std::atomic<uint64_t> g_lastRxUs{0};      // anything heard from the other PC
    std::atomic<uint64_t> g_waitingSinceUs{0}; // the game waits for the other's input since (0 = not waiting)
    std::atomic<bool> g_peerGone{false};
    // resync (R1)
    uint32_t g_epoch = 0;                     // (g_mutex) packets of another epoch are from before a resync: dropped
    std::atomic<bool> g_resyncWanted{false};  // host: re-sync player 2 at the next clean point
    uint64_t g_lastResyncUs = 0, g_resyncs = 0, g_desyncsAtResync = 0;
    std::atomic<bool> g_resyncing{false};
    std::atomic<int> g_resyncPermille{0};
    struct StateIn
    {
        uint32_t epoch = 0, total = 0, haveCount = 0;
        uint64_t frame = 0, lastChunkUs = 0, lastNeedUs = 0;
        std::vector<uint8_t> data;
        std::vector<bool> have;
    };
    StateIn g_stateIn;                        // guest (g_mutex)
    std::atomic<bool> g_stateReady{false};    // guest: a whole state has arrived
    std::atomic<bool> g_stateIncoming{false}; // guest: a state is arriving (cheap check for the game thread)
    std::atomic<bool> g_skipUntilLoaded{false}; // guest: frames until it is loaded are thrown away: do not wait for input
    std::set<uint32_t> g_stateResend;         // host (g_mutex)
    uint32_t g_stateLoadedEpoch = 0;          // host (g_mutex): the guest has loaded this epoch's state
    std::mutex g_roomMutex;
    std::string g_room; // lobby room code (host: made; guest: joined)
    // (rejoin, 2026-12-05) player 2 may leave and come back (or a new player 2 may take the place) while the host plays on:
    // the host opens the same room again, sends the newcomer the session pack (marked "@join") and then its state.
    std::string g_roomToken;                  // host (g_roomMutex): lets it put a new code into the same room
    ps2x::net::Config g_netConfig;            // host: as first connected (relay included)
    std::filesystem::path g_gameDir;          // host: for the memory card of a later pack
    std::atomic<bool> g_hostAlone{false};     // host: playing alone until the newcomer has loaded its state
    std::atomic<bool> g_joinWanted{false};    // host: the newcomer's game has started: send the state
    std::atomic<bool> g_joining{false};       // guest: joined a running game: plays alone until the host's state
    std::atomic<uint64_t> g_rejoins{0};
    std::atomic<bool> g_peerPaused{false};    // the other player's menu is open (from their pings)

    // The lobby: PS2X_LOBBY, else [online] lobby (once the settings are loaded), else the built-in one
    std::string lobbyUrl()
    {
        std::string l;
        if (const char *e = std::getenv("PS2X_LOBBY"); e && *e)
            l = e;
        else
            l = ps2x::settings::get("online", "lobby");
        if (l.empty())
            l = PS2X_DEFAULT_LOBBY;
        while (!l.empty() && l.back() == '/')
            l.pop_back();
        return l;
    }
    // 5 s without a packet (pings go 4 times a second, also while a game is paused): the other player has left. Was 10 s:
    // the game stood still that long when the other PC crashed (test D1, 2026-12-05).
    constexpr uint64_t kSilentGoneUs = 5000000u;

    // (g_mutex not needed) the other PC closed, failed, or went silent for 5 s after we were connected
    bool peerGoneNow()
    {
        if (g_peerGone.load(std::memory_order_relaxed))
            return true;
        const ps2x::net::State st = ps2x::net::state();
        const uint64_t last = g_lastRxUs.load(std::memory_order_relaxed);
        const bool gone = st == ps2x::net::State::Failed || st == ps2x::net::State::Closed ||
                          (st == ps2x::net::State::Connected && last && nowUs() - last > kSilentGoneUs);
        if (gone && !g_peerGone.exchange(true))
            std::fprintf(stderr, "[lockstep] the other player left (%s): playing on alone\n",
                         st == ps2x::net::State::Connected ? "silent for 5 s" : ps2x::net::stateName(st));
        return gone;
    }

    LsInput neutral() { return LsInput{}; }

    // ---- session pack (host -> guest before either game boots): the host's gameplay settings + memory card
    struct PackState
    {
        std::vector<uint8_t> data;        // host: what is sent; guest: what arrives
        std::vector<bool> have;           // guest: chunks received
        uint32_t total = 0, haveCount = 0;
        std::set<uint32_t> resend;        // host: chunks the guest asked for again
        bool done = false;                // host: the guest has it all
    };
    PackState g_pack;

    void writeEntry(uint8_t *p, const LsInput &in)
    {
        std::memcpy(p, &in.buttons, 2);
        p[2] = in.lx;
        p[3] = in.ly;
        p[4] = in.rx;
        p[5] = in.ry;
        std::memcpy(p + 6, &in.aimX, 2);
        std::memcpy(p + 8, &in.aimY, 2);
        p[10] = in.flags;
    }
    LsInput readEntry(const uint8_t *p)
    {
        LsInput in;
        std::memcpy(&in.buttons, p, 2);
        in.lx = p[2];
        in.ly = p[3];
        in.rx = p[4];
        in.ry = p[5];
        std::memcpy(&in.aimX, p + 6, 2);
        std::memcpy(&in.aimY, p + 8, 2);
        in.flags = p[10];
        return in;
    }

    // (g_mutex held)
    void sendInputsLocked()
    {
        if (g_localNewest == 0 || ps2x::net::state() != ps2x::net::State::Connected)
            return;
        uint64_t first = std::max<uint64_t>(g_ackedByRemote + 1u, g_localFirst);
        if (g_localNewest + 1u > first + kMaxSend)
            first = g_localNewest + 1u - kMaxSend;
        if (first > g_localNewest)
            first = g_localNewest; // everything acked: still send the newest (carries our ack)
        const uint32_t count = static_cast<uint32_t>(g_localNewest - first + 1u);
        uint8_t body[kHeader + kMaxSend * kEntry];
        const uint32_t first32 = static_cast<uint32_t>(first), ack32 = static_cast<uint32_t>(g_remoteNewest);
        const uint32_t seq = ++g_txSeq, tick32 = static_cast<uint32_t>(g_tickNow);
        std::memcpy(body, &first32, 4);
        body[4] = static_cast<uint8_t>(count);
        std::memcpy(body + 5, &ack32, 4);
        std::memcpy(body + 9, &seq, 4);
        std::memcpy(body + 13, &tick32, 4);
        body[17] = static_cast<uint8_t>(std::min<uint64_t>(g_delay, 255u));
        std::memcpy(body + 18, &g_epoch, 4);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto it = g_local.find(first + i);
            writeEntry(body + kHeader + i * kEntry, it != g_local.end() ? it->second : neutral());
        }
        ps2x::net::sendPacket(kLsInput, body, kHeader + count * kEntry);
        g_lastSendUs = nowUs();
    }

    void compareChecksLocked(uint64_t frame)
    {
        const auto mine = g_myChecks.find(frame);
        const auto theirs = g_theirChecks.find(frame);
        if (mine == g_myChecks.end() || theirs == g_theirChecks.end())
            return;
        if (mine->second == theirs->second)
            ++g_checksOk;
        else
        {
            ++g_desyncs;
            std::fprintf(stderr, "[lockstep] DESYNC at frame %llu: ours %016llx, theirs %016llx\n",
                         static_cast<unsigned long long>(frame), static_cast<unsigned long long>(mine->second),
                         static_cast<unsigned long long>(theirs->second));
            // (R1) the host sends player 2 its whole state and both go on from there (at most every 5 s;
            // PS2X_LOCKSTEP_RESYNC=0: only report)
            static const bool s_repair = [] { const char *e = std::getenv("PS2X_LOCKSTEP_RESYNC"); return !(e && e[0] == '0'); }();
            if (setup().host && s_repair && nowUs() - g_lastResyncUs > 5000000u)
                g_resyncWanted.store(true, std::memory_order_relaxed);
        }
        g_myChecks.erase(mine);
        g_theirChecks.erase(theirs);
    }

    void onPacket(uint8_t type, const uint8_t *body, size_t size)
    {
        g_lastRxUs.store(nowUs(), std::memory_order_relaxed);
        if (type == kLsJoin)
        {
            if (setup().host && g_hostAlone.load(std::memory_order_relaxed) && !g_peerGone.load(std::memory_order_relaxed))
                g_joinWanted.store(true, std::memory_order_relaxed);
            return;
        }
        if (type == kLsBye)
        {
            if (!g_peerGone.exchange(true))
                std::fprintf(stderr, "[lockstep] the other player quit: playing on alone\n");
            g_cv.notify_all();
            return;
        }
        if (type == kLsInput && size >= kHeader)
        {
            uint32_t first = 0, ack = 0, seq = 0, theirTick = 0;
            std::memcpy(&first, body, 4);
            const uint32_t count = body[4];
            std::memcpy(&ack, body + 5, 4);
            std::memcpy(&seq, body + 9, 4);
            std::memcpy(&theirTick, body + 13, 4);
            if (size < kHeader + count * kEntry)
                return;
            uint32_t epoch = 0;
            std::memcpy(&epoch, body + 18, 4);
            const uint64_t now = nowUs();
            const uint64_t usableAt = setup().lagUs ? now + setup().lagUs : 0u;
            {
                std::lock_guard lock(g_mutex);
                if (epoch != g_epoch)
                    return; // from before a resync
                g_ackedByRemote = std::max<uint64_t>(g_ackedByRemote, ack);
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint64_t frame = static_cast<uint64_t>(first) + i;
                    if (g_remote.find(frame) == g_remote.end())
                        g_remote[frame] = Received{readEntry(body + kHeader + i * kEntry), usableAt};
                    g_remoteNewest = std::max(g_remoteNewest, frame);
                }
                // inbound loss: packet numbers seen against the range they span, per 2 s window
                if (!g_rxWindowOpen)
                {
                    g_rxWindowOpen = true;
                    g_rxWindowFirst = seq;
                    g_rxWindowMax = seq;
                    g_rxWindowCount = 0;
                    g_rxWindowStartUs = now;
                }
                if (seq >= g_rxWindowFirst)
                {
                    ++g_rxWindowCount;
                    g_rxWindowMax = std::max(g_rxWindowMax, seq);
                }
                if (now - g_rxWindowStartUs >= 2000000u)
                {
                    const uint32_t expected = g_rxWindowMax - g_rxWindowFirst + 1u;
                    const uint32_t got = std::min(g_rxWindowCount, expected);
                    g_lossInPct = expected ? 100.0 * (expected - got) / expected : 0.0;
                    g_rxTotal += got;
                    g_rxExpectedTotal += expected;
                    g_rxWindowOpen = false;
                }
                if (theirTick >= g_theirTick || g_theirTick - theirTick > 600u)
                {
                    g_theirTick = theirTick;
                    g_theirTickAtUs = now;
                    g_theirDelay = body[17];
                }
            }
            g_cv.notify_all();
            return;
        }
        if (type == kLsPack && size >= 8u)
        {
            uint32_t total = 0, index = 0;
            std::memcpy(&total, body, 4);
            std::memcpy(&index, body + 4, 4);
            std::lock_guard lock(g_mutex);
            if (setup().host || total == 0u || total > (64u << 20))
                return;
            if (g_pack.total != total)
            {
                g_pack.total = total;
                g_pack.data.assign(total, 0);
                g_pack.have.assign((total + kPackChunk - 1u) / kPackChunk, false);
                g_pack.haveCount = 0;
            }
            if (index >= g_pack.have.size() || g_pack.have[index])
                return;
            const size_t at = static_cast<size_t>(index) * kPackChunk;
            const size_t n = std::min<size_t>(size - 8u, total - at);
            std::memcpy(g_pack.data.data() + at, body + 8, n);
            g_pack.have[index] = true;
            ++g_pack.haveCount;
            g_cv.notify_all();
            return;
        }
        if (type == kLsPackNeed && size >= 2u)
        {
            uint16_t n = 0;
            std::memcpy(&n, body, 2);
            std::lock_guard lock(g_mutex);
            for (uint16_t i = 0; i < n && 2u + 4u * (i + 1u) <= size; ++i)
            {
                uint32_t idx = 0;
                std::memcpy(&idx, body + 2 + 4 * i, 4);
                g_pack.resend.insert(idx);
            }
            g_cv.notify_all();
            return;
        }
        if (type == kLsPackDone)
        {
            std::lock_guard lock(g_mutex);
            g_pack.done = true;
            g_cv.notify_all();
            return;
        }
        if ((type == kLsPing || type == kLsPong) && size >= 10u)
        {
            uint64_t t = 0;
            uint16_t lossPermille = 0, waits = 0;
            std::memcpy(&t, body, 8);
            std::memcpy(&lossPermille, body + 8, 2);
            if (size >= 12u)
                std::memcpy(&waits, body + 10, 2);
            if (type == kLsPing && size >= 13u)
                g_peerPaused.store(body[12] != 0u, std::memory_order_relaxed);
            std::lock_guard lock(g_mutex);
            g_lossOutPct = lossPermille / 10.0; // what the other side lost of ours
            g_peerWaits = waits;
            if (type == kLsPing)
            {
                uint8_t reply[12];
                std::memcpy(reply, &t, 8);
                const uint16_t mine = static_cast<uint16_t>(std::min(1000.0, g_lossInPct * 10.0 + 0.5));
                const uint16_t myWaits = static_cast<uint16_t>(std::min<uint64_t>(g_shownWaits, 65535u));
                std::memcpy(reply + 8, &mine, 2);
                std::memcpy(reply + 10, &myWaits, 2);
                ps2x::net::sendPacket(kLsPong, reply, 12);
            }
            else
            {
                const uint64_t now = nowUs();
                if (now > t && now - t < 5000000u)
                {
                    // (PS2X_LOCKSTEP_LAG_MS holds each side's received inputs that long: count it as distance)
                    const double net = (now - t) / 1000.0;
                    const double rtt = net + 2.0 * setup().lagUs / 1000.0;
                    g_netRttMs = g_netRttMs == 0.0 ? net : g_netRttMs * 0.875 + net * 0.125;
                    if (g_rttMs == 0.0)
                        g_rttMs = rtt;
                    g_jitterMs = g_jitterMs * 0.875 + std::fabs(rtt - g_rttMs) * 0.125;
                    g_rttMs = g_rttMs * 0.875 + rtt * 0.125;
                    g_rttMinMs = std::min(g_rttMinMs, rtt);
                }
            }
            return;
        }
        if (type == kLsCheck && size >= 20u)
        {
            uint64_t frame = 0, hash = 0;
            uint32_t epoch = 0;
            std::memcpy(&frame, body, 8);
            std::memcpy(&hash, body + 8, 8);
            std::memcpy(&epoch, body + 16, 4);
            std::lock_guard lock(g_mutex);
            if (epoch != g_epoch)
                return;
            g_theirChecks[frame] = hash;
            compareChecksLocked(frame);
            return;
        }
        if (type == kLsState && size >= kStateHeader)
        {
            uint32_t epoch = 0, total = 0, index = 0;
            uint64_t frame = 0;
            std::memcpy(&epoch, body, 4);
            std::memcpy(&total, body + 4, 4);
            std::memcpy(&index, body + 8, 4);
            std::memcpy(&frame, body + 12, 8);
            std::lock_guard lock(g_mutex);
            if (setup().host || epoch <= g_epoch || total == 0u || total > (96u << 20))
                return;
            StateIn &in = g_stateIn;
            if (in.epoch != epoch || in.total != total)
            {
                in = StateIn{};
                in.epoch = epoch;
                in.total = total;
                in.frame = frame;
                in.data.assign(total, 0);
                in.have.assign((total + kPackChunk - 1u) / kPackChunk, false);
                std::fprintf(stderr, "[lockstep] the host is re-syncing us: state of frame %llu, %.1f MB\n",
                             static_cast<unsigned long long>(frame), total / 1048576.0);
            }
            in.lastChunkUs = nowUs();
            g_stateIncoming.store(true, std::memory_order_relaxed);
            if (index >= in.have.size() || in.have[index])
                return;
            const size_t at = static_cast<size_t>(index) * kPackChunk;
            const size_t n = std::min<size_t>(size - kStateHeader, total - at);
            std::memcpy(in.data.data() + at, body + kStateHeader, n);
            in.have[index] = true;
            ++in.haveCount;
            g_resyncPermille.store(static_cast<int>(1000u * in.haveCount / in.have.size()), std::memory_order_relaxed);
            if (in.haveCount == in.have.size())
                g_stateReady.store(true, std::memory_order_release);
            g_cv.notify_all();
            return;
        }
        if (type == kLsStateNeed && size >= 6u)
        {
            uint32_t epoch = 0;
            uint16_t n = 0;
            std::memcpy(&epoch, body, 4);
            std::memcpy(&n, body + 4, 2);
            std::lock_guard lock(g_mutex);
            if (epoch != g_epoch)
                return;
            for (uint16_t i = 0; i < n && 6u + 4u * (i + 1u) <= size; ++i)
            {
                uint32_t idx = 0;
                std::memcpy(&idx, body + 6 + 4 * i, 4);
                g_stateResend.insert(idx);
            }
            g_cv.notify_all();
            return;
        }
        if (type == kLsStateLoaded && size >= 12u)
        {
            uint32_t epoch = 0;
            std::memcpy(&epoch, body, 4);
            std::lock_guard lock(g_mutex);
            g_stateLoadedEpoch = std::max(g_stateLoadedEpoch, epoch);
            g_cv.notify_all();
            return;
        }
    }

    std::string readFile(const std::string &path)
    {
        std::ifstream f(path, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        std::string s = ss.str();
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
            s.pop_back();
        return s;
    }

    // Connection setup on its own thread: the game thread may already be waiting for the other player's first input.
    void connectThread()
    {
        const Setup &s = setup();
        ps2x::net::Config cfg;
        cfg.name = s.host ? "host" : "guest";
        ps2x::net::setPacketHandler(onPacket);
        const std::string hostCode = s.dir + "/host.code", guestCode = s.dir + "/guest.code";
        // PS2X_LOCKSTEP=host:lobby | guest:lobby:<ROOM> - the codes go through the lobby (a room code to share)
        const bool lobby = s.dir == "lobby" || s.dir.rfind("lobby:", 0) == 0;
        if (lobby)
        {
            const std::string url = lobbyUrl();
            {
                std::string th, tu, tp;
                unsigned short port = 0;
                if (ps2x::net::lobbyTurn(url, th, port, tu, tp))
                {
                    cfg.turnHost = th;
                    cfg.turnPort = port;
                    cfg.turnUser = tu;
                    cfg.turnPass = tp;
                    std::fprintf(stderr, "[lockstep] relay ready (%s:%u) for strict routers\n", th.c_str(), port);
                }
            }
            g_netConfig = cfg;
            if (s.host)
            {
                if (!ps2x::net::startHost(cfg))
                {
                    std::fprintf(stderr, "[lockstep] could not start hosting\n");
                    return;
                }
                while (ps2x::net::localCode().empty())
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                // the launcher made the room already (it shows the code at once): put our real code into it
                ps2x::net::HttpResult r;
                std::string room, token;
                if (const char *keep = std::getenv("PS2X_NET_KEEP_ROOM"); keep && std::strchr(keep, ':'))
                {
                    const std::string k = keep;
                    const size_t colon = k.find(':');
                    r = ps2x::net::httpRequest("PUT", url + "/room/" + k.substr(0, colon) + "/host", ps2x::net::localCode(), 8000,
                                               "x-room-token: " + k.substr(colon + 1) + "\r\n");
                    if (r.status == 200)
                    {
                        room = k.substr(0, colon);
                        token = k.substr(colon + 1);
                    }
                }
                if (room.empty())
                {
                    r = ps2x::net::httpRequest("POST", url + "/room", ps2x::net::localCode());
                    room = ps2x::net::jsonField(r.body, "room");
                    token = ps2x::net::jsonField(r.body, "token");
                }
                if (r.status != 200 || room.empty())
                {
                    std::fprintf(stderr, "[lockstep] the lobby could not be reached (%d %s)\n", r.status, r.error.c_str());
                    return;
                }
                {
                    std::lock_guard lock(g_roomMutex);
                    g_room = room;
                    g_roomToken = token;
                }
                std::fprintf(stderr, "[lockstep] ROOM %s - give this code to player 2\n", room.c_str());
                // (2026-12-05) a room the launcher made (PS2X_NET_KEEP_ROOM) is listed by the launcher's room screen (its seat:
                // players, in game); the game listing / unlisting it too made it vanish when player 2 came in
                const bool launcherRoom = std::getenv("PS2X_NET_KEEP_ROOM") != nullptr;
                const bool isPublic = !launcherRoom && ps2x::settings::get("online", "public") == "true";
                auto list = [&]() {
                    std::string name = ps2x::settings::get("online", "name"), esc;
                    for (const char c : name.empty() ? std::string("Player") : name)
                        if (c != '"' && c != '\\' && static_cast<unsigned char>(c) >= 0x20u)
                            esc += c;
                    ps2x::net::httpRequest("PUT", url + "/room/" + room + "/list",
                                           "{\"name\":\"" + esc + "\",\"ver\":" + std::to_string(ps2x::net::kVersion) + "}", 5000,
                                           "x-room-token: " + token + "\r\n");
                };
                if (isPublic)
                    list();
                for (int i = 0;; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    if (isPublic && i % 10 == 9)
                        list();
                    r = ps2x::net::httpRequest("GET", url + "/room/" + room + "/guest");
                    const std::string g = ps2x::net::jsonField(r.body, "guest");
                    if (r.status == 200 && !g.empty())
                    {
                        std::fprintf(stderr, "[lockstep] player 2 answered through the lobby\n");
                        if (!ps2x::net::acceptGuestCode(g))
                            std::fprintf(stderr, "[lockstep] the guest's code could not be used\n");
                        break;
                    }
                }
                if (isPublic)
                    ps2x::net::httpRequest("DELETE", url + "/room/" + room + "/list", {}, 5000, "x-room-token: " + token + "\r\n");
            }
            else
            {
                std::string room = s.dir.size() > 6 ? s.dir.substr(6) : std::string();
                for (char &c : room)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                {
                    std::lock_guard lock(g_roomMutex);
                    g_room = room;
                }
                std::string h;
                for (int i = 0; i < 60 && h.empty(); ++i)
                {
                    const ps2x::net::HttpResult r = ps2x::net::httpRequest("GET", url + "/room/" + room);
                    h = ps2x::net::jsonField(r.body, "host");
                    if (h.empty())
                    {
                        std::fprintf(stderr, "[lockstep] room %s: %s\n", room.c_str(), r.status ? r.body.c_str() : r.error.c_str());
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                    }
                }
                if (h.empty() || !ps2x::net::startGuest(cfg, h))
                {
                    std::fprintf(stderr, "[lockstep] room %s could not be joined\n", room.c_str());
                    return;
                }
                while (ps2x::net::localCode().empty())
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                const ps2x::net::HttpResult r = ps2x::net::httpRequest("PUT", url + "/room/" + room + "/guest", ps2x::net::localCode());
                std::fprintf(stderr, "[lockstep] joined room %s (answer sent: %d)\n", room.c_str(), r.status);
            }
        }
        else if (s.host)
        {
            std::remove(guestCode.c_str());
            if (!ps2x::net::startHost(cfg))
            {
                std::fprintf(stderr, "[lockstep] could not start hosting\n");
                return;
            }
            while (ps2x::net::localCode().empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            std::ofstream(hostCode, std::ios::binary) << ps2x::net::localCode();
            std::fprintf(stderr, "[lockstep] host: code written, waiting for the guest\n");
            for (;;)
            {
                const std::string g = readFile(guestCode);
                if (!g.empty())
                {
                    if (!ps2x::net::acceptGuestCode(g))
                        std::fprintf(stderr, "[lockstep] the guest's code could not be used\n");
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        else
        {
            std::string h;
            while ((h = readFile(hostCode)).empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!ps2x::net::startGuest(cfg, h))
            {
                std::fprintf(stderr, "[lockstep] the host's code could not be used\n");
                return;
            }
            while (ps2x::net::localCode().empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            std::ofstream(guestCode, std::ios::binary) << ps2x::net::localCode();
            std::fprintf(stderr, "[lockstep] guest: code written\n");
        }
        ps2x::net::State last = ps2x::net::State::Idle;
        for (;;)
        {
            const ps2x::net::State st = ps2x::net::state();
            if (st != last)
            {
                last = st;
                std::fprintf(stderr, "[lockstep] connection: %s\n", ps2x::net::stateName(st));
                g_cv.notify_all();
            }
            if (st == ps2x::net::State::Failed || st == ps2x::net::State::Closed)
                return;
            // keep inputs flowing while a side is stopped (loading, waiting): the other may need our newest
            {
                std::lock_guard lock(g_mutex);
                const uint64_t now = nowUs();
                if (st == ps2x::net::State::Connected && !g_connectedAtUs)
                    g_connectedAtUs = now;
                if (now - g_lastSendUs > 15000u)
                    sendInputsLocked();
                // ping 4 times a second (round trip, jitter; carries our inbound loss)
                if (st == ps2x::net::State::Connected && now - g_lastPingUs > 250000u)
                {
                    g_lastPingUs = now;
                    uint8_t ping[13];
                    std::memcpy(ping, &now, 8);
                    const uint16_t mine = static_cast<uint16_t>(std::min(1000.0, g_lossInPct * 10.0 + 0.5));
                    const uint16_t myWaits = static_cast<uint16_t>(std::min<uint64_t>(g_shownWaits, 65535u));
                    std::memcpy(ping + 8, &mine, 2);
                    std::memcpy(ping + 10, &myWaits, 2);
                    ping[12] = ps2x::ingame::isOpen() ? 1u : 0u; // (the other shows "paused" instead of a wait)
                    ps2x::net::sendPacket(kLsPing, ping, 13);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void sendBye()
    {
        if (ps2x::net::state() != ps2x::net::State::Connected || g_peerGone.load(std::memory_order_relaxed))
            return;
        for (int i = 0; i < 3; ++i)
            ps2x::net::sendPacket(kLsBye, nullptr, 0);
        std::fprintf(stderr, "[lockstep] told the other player we quit\n");
    }

    void ensureStarted()
    {
        static std::once_flag s_bye;
        std::call_once(s_bye, []() { std::atexit(sendBye); });
        bool expected = false;
        if (g_started.compare_exchange_strong(expected, true))
        {
            {
                std::lock_guard lock(g_mutex);
                g_delay = setup().autoDelay ? std::max<uint64_t>(setup().minDelay, 2u) : setup().delay;
                g_startUs = nowUs();
            }
            std::fprintf(stderr, "[lockstep] %s, input delay %s%llu frames%s%s\n", setup().host ? "host (port 1)" : "guest (port 2)",
                         setup().autoDelay ? "auto, starting at " : "", static_cast<unsigned long long>(g_delay),
                         setup().lagUs ? ", simulated lag" : "", setup().pacing ? "" : ", no pacing");
            std::thread(connectThread).detach();
        }
    }
}

// (EeScheduler.cpp, game thread at each vblank) how far to move this PC's 60 Hz beat later: frame-advantage pacing and
// the time spent waiting for the other's input
std::atomic<int64_t> g_ps2xLockstepShiftNs{0};

bool ps2xLockstepActive() { return setup().active; }


int ps2xLockstepLocalPort()
{
    if (setup().active)
        return setup().host ? 0 : 1;
    // (test only) PS2X_NET_VIEW_PORT=0/1 with PS2X_NETPLAY=1 and no lockstep: one copy does exactly one online PC's work
    // (both players' game passes, only this port's view drawn and shown) - measures one PC's speed without a second
    // copy sharing the CPU / GPU
    static const int s_viewPort = [] { const char *e = std::getenv("PS2X_NET_VIEW_PORT"); return e && (e[0] == '0' || e[0] == '1') ? e[0] - '0' : -1; }();
    return s_viewPort;
}

void ps2xLockstepSample(uint64_t tick, const LsInput &in)
{
    if (!setup().active)
        return;
    ensureStarted();
    std::lock_guard lock(g_mutex);
    const uint64_t to = tick + g_delay;
    // Frames the game did not read input for (loading) are filled with this sample, the same on both PCs.
    uint64_t from = g_localNewest ? g_localNewest + 1u : tick;
    if (!g_localFirst)
        g_localFirst = from;
    for (uint64_t f = from; f <= to; ++f)
        g_local[f] = in;
    g_localNewest = std::max(g_localNewest, to);
    while (!g_local.empty() && g_local.begin()->first + 600u < tick)
        g_local.erase(g_local.begin());
    sendInputsLocked();
}

static void lockstepGetInner(int port, uint64_t tick, LsInput &out)
{
    if (!setup().active)
        return;
    ensureStarted();
    const int localPort = setup().host ? 0 : 1;
    std::unique_lock lock(g_mutex);
    if (port == localPort)
    {
        const auto it = g_local.find(tick);
        out = it != g_local.end() ? it->second : neutral();
        return;
    }
    if (g_skipUntilLoaded.load(std::memory_order_relaxed))
    {
        out = neutral(); // (resync) these frames are thrown away when the host's state is loaded
        return;
    }
    const uint64_t start = nowUs();
    uint64_t lastNote = start;
    for (;;)
    {
        if (g_stateReady.load(std::memory_order_acquire))
        {
            g_skipUntilLoaded.store(true, std::memory_order_relaxed);
            out = neutral();
            break;
        }
        const auto it = g_remote.find(tick);
        if (it != g_remote.end() && (!it->second.usableAtUs || nowUs() >= it->second.usableAtUs))
        {
            out = it->second.in;
            break;
        }
        // Their stream starts at their first sample; frames before it (both PCs before any input was read) are neutral.
        if (!g_remote.empty() && tick < g_remote.begin()->first && g_remoteNewest > 0)
        {
            out = neutral();
            break;
        }
        if (peerGoneNow() || g_hostAlone.load(std::memory_order_relaxed))
        {
            out = neutral(); // the other player is gone (or still joining): carry on alone (their character stands still)
            break;
        }
        if (!g_waitingSinceUs.load(std::memory_order_relaxed) && nowUs() - start > 1000u)
            g_waitingSinceUs.store(start, std::memory_order_relaxed);
        if (nowUs() - g_lastSendUs > 5000u)
            sendInputsLocked();
        extern void ps2xLockstepAskMissingLocked(); // (resync: chunks of the host's state that did not come)
        ps2xLockstepAskMissingLocked();
        g_cv.wait_for(lock, std::chrono::milliseconds(2));
        if (nowUs() - lastNote > 2000000u)
        {
            lastNote = nowUs();
            std::fprintf(stderr, "[lockstep] waiting for the other player (frame %llu, %.1f s)\n",
                         static_cast<unsigned long long>(tick), (nowUs() - start) / 1e6);
        }
    }
    g_waitingSinceUs.store(0, std::memory_order_relaxed);
    const uint64_t waited = nowUs() - start;
    // a wait is a short pause: the 60 Hz beat moves on by it, so the game does not rush afterwards to catch up with the
    // time it stood still (host deadlines only, as pacing)
    if (waited > 500u)
        g_ps2xLockstepShiftNs.fetch_add(static_cast<int64_t>(waited) * 1000, std::memory_order_relaxed);
    if (waited > 1000u)
    {
        ++g_waits;
        g_waitUs += waited;
        ++g_recentWaits;
        g_recentWaitUs += waited;
    }
    while (!g_remote.empty() && g_remote.begin()->first + 600u < tick)
        g_remote.erase(g_remote.begin());
}

// ---- split screen "take turns" online (2026-12-05, user: "we are going through the same issues we already fixed").
// Offline, when both views do not fit in a frame the halves take turns (ps2_coop.cpp ps2xSplitDecideMode), chosen from
// this PC's frame times. Online that was switched off (netplay M1: both PCs must run the same passes), so a slower PC
// dragged the game down to 34-46 fps in fights. Now each PC measures its OWN work per two-view frame (real time minus
// sleeping in the scheduler minus waiting here for the other's input) and puts "too slow" (flags bit 0) into the input
// it sends; the game takes turns on a frame when either player's latest input says so. The input is the same on both
// PCs, so they switch on the same frame. A slow PC keeps asking for 5 s, then both views are tried again.
namespace
{
    uint8_t g_lastFlags[2] = {0, 0};      // game thread: flags of the input each port got last
    uint64_t g_getWaitNs = 0;             // game thread: all time spent in ps2xLockstepGet (waits for the other player)
    int g_splitModeNow = 0;               // what ps2xSplitDecideMode chose last (1 both views)
    uint64_t g_turnFrames = 0, g_bothFrames = 0, g_askedTimes = 0;
    uint64_t g_mixFrames = 0;             // (2026-12-09) frames played at split level 1 ("mixed")
    double g_workBothMs = 12.0, g_workOneMs = 7.0; // this PC's work for a frame with both views / with one
    int g_myLevel = 0;                    // the level this PC asks for
}

void ps2xLockstepGet(int port, uint64_t tick, LsInput &out)
{
    const auto t0 = std::chrono::steady_clock::now();
    lockstepGetInner(port, tick, out);
    g_getWaitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    if (port == 0 || port == 1)
        g_lastFlags[port] = out.flags;
}

int ps2xLockstepSplitLevel()
{
    return std::min(2, static_cast<int>(std::max(g_lastFlags[0] & 3u, g_lastFlags[1] & 3u)));
}

bool ps2xLockstepTurnsWanted()
{
    return ps2xLockstepSplitLevel() > 0;
}

void ps2xLockstepNoteSplitMode(int mode)
{
    g_splitModeNow = mode;
    if (ps2xLockstepSplitLevel() == 1)
        ++g_mixFrames;
    else
        ++(mode == 1 ? g_bothFrames : g_turnFrames);
}

extern std::atomic<uint64_t> g_ps2EeSleepNs; // Kernel/EeScheduler.cpp

// (2026-12-09, user: "smeared when moving" online) Taking turns all the time halves each player's own pictures to 30 a
// second, and frame generation then has to fill in twice the motion. Between "both views" and "turns" there is now a
// middle level: both, one, both, the other (each player's own view on 3 frames of 4 = 45 a second, 1.5 views a frame
// on average). This PC picks the lowest level whose average work fits the limit (15 ms):
//   level 0 if a frame with both views fits, level 1 if (both + one) / 2 fits, else level 2;
// stepping up (worse) at once, stepping down only after 5 s at the level (level 2 tries level 1 for 2 s to measure
// frames with both views again). The higher level of the two players' inputs is played, on the same frames on both PCs.
uint8_t ps2xLockstepLocalFlags(uint64_t tick)
{
    static const double s_limitMs = [] {
        const char *e = std::getenv("PS2X_NET_TURNS_MS"); // 0 = never take turns
        return e ? std::atof(e) : 15.0;
    }();
    // PS2X_NET_SPLIT_LEVEL=0|1|2 (tests): always ask for that level
    static const int s_forced = [] {
        const char *e = std::getenv("PS2X_NET_SPLIT_LEVEL");
        return e && *e ? std::clamp(std::atoi(e), 0, 2) : -1;
    }();
    if (s_limitMs <= 0.0)
        return 0u;
    static const std::string s_perf = ps2x::settings::get("coop", "performance"); // (the host's, for the session)
    if (s_perf == "both")
        return 0u;
    static auto s_last = std::chrono::steady_clock::now();
    static uint64_t s_lastSleep = 0, s_lastWait = 0, s_lastTick = 0, s_until = 0;
    static uint32_t s_samples = 0; // frames with both views measured since the level last changed
    // The split mode is chosen at the end of a frame for the NEXT one (ps2xSplitAfterKick), and this runs when the pad is
    // read, early in a frame: the time since the last call is mostly the PREVIOUS frame's, so it counts for the mode
    // that frame had (test MX1: credited to the newer mode, one-view frames read 15-20 ms and two-view 8-9 ms).
    static int s_measuredMode = 0;
    const int measuredMode = s_measuredMode;
    s_measuredMode = g_splitModeNow;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t sleep = g_ps2EeSleepNs.load(std::memory_order_relaxed);
    const double dt = std::chrono::duration<double, std::milli>(now - s_last).count();
    const double work = std::max(0.0, dt - (sleep - s_lastSleep) / 1e6 - (g_getWaitNs - s_lastWait) / 1e6);
    const bool oneFrame = tick == s_lastTick + 1u;
    s_last = now;
    s_lastSleep = sleep;
    s_lastWait = g_getWaitNs;
    s_lastTick = tick;
    if (oneFrame && dt < 100.0)
    {
        if (measuredMode == 1)
        {
            g_workBothMs = g_workBothMs * 0.9 + work * 0.1;
            ++s_samples;
        }
        else if (measuredMode == 2 || measuredMode == 3)
            g_workOneMs = g_workOneMs * 0.9 + work * 0.1;
    }
    const auto withTime = [](int level) {
        const int q = std::clamp(static_cast<int>(g_workBothMs * 2.0 + 0.5), 0, 63);
        return static_cast<uint8_t>(level | (q << 2));
    };
    if (s_forced >= 0)
        return withTime(g_myLevel = s_forced);
    if (s_perf == "steady")
        return withTime(g_myLevel = 2);
    const double mixed = (g_workBothMs + g_workOneMs) * 0.5;
    const int before = g_myLevel;
    if (g_myLevel == 0)
    {
        if (s_samples >= 20u && g_workBothMs > s_limitMs)
        {
            g_myLevel = mixed <= s_limitMs ? 1 : 2;
            s_until = tick + 300u;
        }
    }
    else if (g_myLevel == 1)
    {
        if (s_samples >= 20u && mixed > s_limitMs + 2.0)
        {
            g_myLevel = 2; // much too slow even mixed: at once
            s_until = tick + 300u;
        }
        else if (tick >= s_until)
        {
            if (s_samples >= 20u && g_workBothMs <= s_limitMs - 1.0)
                g_myLevel = 0;
            else if (s_samples >= 20u && mixed > s_limitMs + 0.5)
            {
                g_myLevel = 2;
                s_until = tick + 300u;
            }
            else
                s_until = tick + 300u;
        }
    }
    else if (tick >= s_until)
    {
        g_myLevel = 1; // try mixed for 2 s: it measures frames with both views again
        s_until = tick + 120u;
    }
    if (g_myLevel != before)
    {
        s_samples = 0u;
        ++g_askedTimes;
        if (g_askedTimes <= 60u)
            std::fprintf(stderr, "[lockstep] this PC: %.1f ms for a frame with both views, %.1f with one (mixed %.1f): split "
                                 "level %d -> %d (%s)\n", g_workBothMs, g_workOneMs, mixed, before, g_myLevel,
                         g_myLevel == 0 ? "both views every frame" : g_myLevel == 1 ? "mixed: own view 3 frames of 4" :
                                                                                      "halves take turns");
    }
    return withTime(g_myLevel);
}

void ps2xLockstepVblank(uint64_t tick, uint64_t memoryHash)
{
    if (!setup().active)
        return;
    ensureStarted();
    {
        std::lock_guard lock(g_mutex);
        g_tickNow = tick;
        const uint64_t now = nowUs();
        // frame advantage: our frame minus where the other's game is now (its last stated frame, aged by the time since
        // it was sent: half the round trip plus the time since it arrived)
        if (g_theirTickAtUs && ps2x::net::state() == ps2x::net::State::Connected)
        {
            const double ageMs = g_netRttMs / 2.0 + (now - g_theirTickAtUs) / 1000.0;
            const double theirs = static_cast<double>(g_theirTick) + ageMs / kFrameMs;
            const double adv = static_cast<double>(tick) - theirs;
            if (std::fabs(adv) < 120.0)
                g_advFrames = g_advFrames * 0.9 + adv * 0.1;
            if (setup().pacing && g_advFrames > 0.4)
            {
                // ahead: give back up to 1.5 ms a frame (about 1 frame every 11 frames at most), gently
                const double us = std::min(1500.0, (g_advFrames - 0.2) * kFrameMs * 1000.0 * 0.06);
                g_ps2xLockstepShiftNs.fetch_add(static_cast<int64_t>(us * 1000.0), std::memory_order_relaxed);
                g_paceShiftTotalUs += static_cast<uint64_t>(us);
            }
        }
        if (tick % 60u == 0u && tick)
        {
            // automatic input delay: the smallest that covers the trip one way plus jitter; more while frames keep
            // waiting; lowered one frame at a time after 5 s without waits
            if (setup().autoDelay && g_rttMs > 0.0)
            {
                // LOCAL PATCH (2026-12-05 two-PC test: 2 -> 27 frames at the start, 450 ms of lag): pings answered late
                // while a game is still loading or booting look like a huge round trip and jitter. Jitter counts at most
                // as much as the best round trip seen (10 ms floor) and the delay never goes above 12 frames (200 ms).
                const double jit = std::min(g_jitterMs, std::max(10.0, g_rttMinMs < 1e8 ? g_rttMinMs : 10.0));
                const double rttUse = std::min(g_rttMs, (g_rttMinMs < 1e8 ? g_rttMinMs : g_rttMs) * 2.0 + 20.0);
                const double need = (rttUse / 2.0 + 2.0 * jit + 1.5) / kFrameMs;
                const uint64_t target = std::min<uint64_t>(std::max<uint64_t>(12u, setup().minDelay),
                    std::max<uint64_t>(setup().minDelay, static_cast<uint64_t>(std::ceil(need))));
                const uint64_t old = g_delay;
                if (target > g_delay)
                    g_delay = target;
                else if (g_delay > 12u && g_delay > setup().minDelay)
                    g_delay = std::max<uint64_t>(target, std::max<uint64_t>(12u, setup().minDelay)), g_delayLowFor = 0;
                // the other waits for our input: more delay helps only if the network is the cause - when this game runs
                // behind (it is the slower PC), the other waits for our frames, not for the trip
                else if (g_peerWaits >= 3u && g_advFrames > -1.0 && g_delay < 10u)
                    ++g_delay, g_delayLowFor = 0, g_peerWaitsUsed = g_peerWaits, g_peerWaits = 0; // (once per report)
                else if (target < g_delay && (g_peerWaits == 0u || g_advFrames <= -1.0))
                {
                    // far above what the network needs: halve the gap after 2 s; close to it: one frame per 5 s
                    ++g_delayLowFor;
                    if (g_delay >= target + 4u && g_delayLowFor >= 2u)
                    {
                        g_delay -= (g_delay - target) / 2u;
                        g_delayLowFor = 0;
                    }
                    else if (g_delayLowFor >= 5u)
                    {
                        --g_delay;
                        g_delayLowFor = 0;
                    }
                }
                else
                    g_delayLowFor = 0;
                if (g_delay != old)
                    std::fprintf(stderr, "[lockstep] input delay %llu -> %llu frames (round trip %.1f ms, jitter %.1f ms, the other waited %llu)\n",
                                 static_cast<unsigned long long>(old), static_cast<unsigned long long>(g_delay), g_rttMs, g_jitterMs,
                                 static_cast<unsigned long long>(g_peerWaits ? g_peerWaits : g_peerWaitsUsed));
            }
            g_shownWaits = g_recentWaits;
            g_shownWaitMs = g_recentWaitUs / 1000u;
            g_recentWaits = 0;
            g_recentWaitUs = 0;
        }
    }
    if (tick % 60u == 0u && tick && memoryHash != 0u) // 0: this cycle's hash was cut short (a state load)
    {
        uint8_t body[20];
        std::memcpy(body, &tick, 8);
        std::memcpy(body + 8, &memoryHash, 8);
        std::lock_guard lock(g_mutex);
        std::memcpy(body + 16, &g_epoch, 4);
        if (ps2x::net::state() == ps2x::net::State::Connected && !g_skipUntilLoaded.load(std::memory_order_relaxed))
            ps2x::net::sendPacket(kLsCheck, body, 20);
        g_myChecks[tick] = memoryHash;
        compareChecksLocked(tick);
        while (g_myChecks.size() > 64u)
            g_myChecks.erase(g_myChecks.begin());
        while (g_theirChecks.size() > 64u)
            g_theirChecks.erase(g_theirChecks.begin());
    }
    if (tick % 600u == 0u && tick)
    {
        std::lock_guard lock(g_mutex);
        std::fprintf(stderr, "[lockstep] frame %llu: checks ok %llu, DESYNCS %llu | waited %llu times, %.0f ms | round trip %.1f ms "
                             "(min %.1f, jitter %.1f) | loss in %.1f%% out %.1f%% | delay %llu (theirs %llu) | advantage %+.2f "
                             "frames, paced %.0f ms\n",
                     static_cast<unsigned long long>(tick), static_cast<unsigned long long>(g_checksOk),
                     static_cast<unsigned long long>(g_desyncs), static_cast<unsigned long long>(g_waits), g_waitUs / 1000.0,
                     g_rttMs, g_rttMinMs < 1e8 ? g_rttMinMs : 0.0, g_jitterMs, g_lossInPct, g_lossOutPct,
                     static_cast<unsigned long long>(g_delay), static_cast<unsigned long long>(g_theirDelay), g_advFrames,
                     g_paceShiftTotalUs / 1000.0);
        g_waits = 0;
        g_waitUs = 0;
        // (2026-12-05, the online log for GitHub issues) how fast this PC really ran over these 600 frames: game frames a
        // second against the wall clock (60 = full speed; less = this PC or the other held the game back)
        static uint64_t s_lastUs = 0u;
        const uint64_t now = nowUs();
        if (s_lastUs != 0u && now > s_lastUs)
        {
            // (2026-12-09) both PCs' frame times in one log: the other PC's comes with its input (flags bits 2-7)
            const int me = ps2xLockstepLocalPort(), other = me == 0 ? 1 : 0;
            const uint8_t theirFlags = (me == 0 || me == 1) ? g_lastFlags[other] : 0u;
            std::fprintf(stderr, "[lockstep] speed: %.1f game fps over the last 600 frames | split: both views %llu frames, "
                                 "mixed %llu, halves taking turns %llu | this PC: both views %.1f ms, one %.1f ms, asks "
                                 "level %d | other PC: both views %.1f ms, asks level %d\n",
                         600.0 * 1e6 / static_cast<double>(now - s_lastUs), static_cast<unsigned long long>(g_bothFrames),
                         static_cast<unsigned long long>(g_mixFrames), static_cast<unsigned long long>(g_turnFrames),
                         g_workBothMs, g_workOneMs, g_myLevel, (theirFlags >> 2) * 0.5, theirFlags & 3);
        }
        g_bothFrames = g_turnFrames = g_mixFrames = 0;
        s_lastUs = now;
    }
}

bool ps2xLockstepStats(LsStats &out)
{
    if (!setup().active)
        return false;
    std::lock_guard lock(g_mutex);
    const uint64_t now = nowUs();
    out.host = setup().host;
    out.connected = ps2x::net::state() == ps2x::net::State::Connected;
    out.state = ps2x::net::stateName(ps2x::net::state());
    out.rttMs = g_rttMs;
    out.jitterMs = g_jitterMs;
    out.lossInPct = g_lossInPct;
    out.lossOutPct = g_lossOutPct;
    out.lossTotalPct = g_rxExpectedTotal ? 100.0 * (g_rxExpectedTotal - g_rxTotal) / g_rxExpectedTotal : 0.0;
    out.delay = static_cast<int>(g_delay);
    out.autoDelay = setup().autoDelay;
    out.advFrames = g_advFrames;
    out.checksOk = g_checksOk;
    out.desyncs = g_desyncs;
    out.waits = g_shownWaits;
    out.waitMs = g_shownWaitMs;
    out.frame = g_tickNow;
    out.sessionSeconds = g_startUs ? (now - g_startUs) / 1e6 : 0.0;
    out.connectedSeconds = g_connectedAtUs ? (now - g_connectedAtUs) / 1e6 : 0.0;
    out.path = ps2x::net::stats().path;
    out.peerGone = g_peerGone.load(std::memory_order_relaxed);
    out.rejoining = setup().host && g_hostAlone.load(std::memory_order_relaxed) && !out.peerGone;
    out.joining = !setup().host && g_joining.load(std::memory_order_relaxed);
    out.peerPaused = g_peerPaused.load(std::memory_order_relaxed) && !out.peerGone;
    {
        std::lock_guard rl(g_roomMutex);
        out.room = g_room;
    }
    const uint64_t since = g_waitingSinceUs.load(std::memory_order_relaxed);
    out.waitingNowMs = since && now > since ? (now - since) / 1000u : 0u;
    out.resyncs = g_resyncs;
    out.desyncsNow = g_desyncs - g_desyncsAtResync;
    out.resyncing = g_resyncing.load(std::memory_order_relaxed) ||
                    (!setup().host && g_stateIn.total != 0u && g_stateIn.epoch > g_epoch);
    out.resyncPct = g_resyncPermille.load(std::memory_order_relaxed) / 10;
    if (!setup().host && !g_stateIn.have.empty()) // (guest: how much of the host's state has come)
        out.resyncPct = static_cast<int>(100u * g_stateIn.haveCount / g_stateIn.have.size());
    return true;
}
bool ps2xLockstepPeerGone() { return setup().active && g_peerGone.load(std::memory_order_relaxed); }

// ---- session start (before the game boots) ------------------------------------------------------------------------
namespace
{
    std::filesystem::path &ownSettingsPath()
    {
        static std::filesystem::path p; // the guest's own settings file (empty: not a guest in a session)
        return p;
    }

    // The settings that change the game (reference/netplay_plan.md 3g): the host's are used on both PCs for the session.
    bool hostDecides(const char *section, const char *key)
    {
        const std::string sec = section, k = key;
        if (sec == "game" || sec == "language" || sec == "hacks") // (hacks: cheats write the game's memory every frame)
            return true;
        if (sec == "coop")
            return k == "enabled" || k == "split" || k == "respawn" || k == "performance";
        if (sec == "video")
            return k == "aspect" || k == "fov" || k == "hud" || k == "hud_shape";
        if (sec == "audio")
            return k == "sound_chip";
        if (sec == "performance")
            return k == "vif1_thread" || k == "vu1_threads" || k == "vu1_depth" || k == "fast_vu";
        return false;
    }

    void putEntry(std::vector<uint8_t> &out, const std::string &name, const std::string &data)
    {
        const uint16_t nl = static_cast<uint16_t>(name.size());
        const uint32_t dl = static_cast<uint32_t>(data.size());
        out.insert(out.end(), reinterpret_cast<const uint8_t *>(&nl), reinterpret_cast<const uint8_t *>(&nl) + 2);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), reinterpret_cast<const uint8_t *>(&dl), reinterpret_cast<const uint8_t *>(&dl) + 4);
        out.insert(out.end(), data.begin(), data.end());
    }

    const char *buildId() { return __DATE__ " " __TIME__; }

    std::filesystem::path memcardFolder(const std::filesystem::path &gameDir)
    {
        std::filesystem::path p = ps2x::settings::get("saves", "memcard_folder");
        if (p.empty())
            p = "../saves/mc0";
        if (p.is_relative())
            p = gameDir / p;
        return p.lexically_normal();
    }

    bool waitConnected()
    {
        uint64_t lastNote = nowUs();
        for (;;)
        {
            const ps2x::net::State st = ps2x::net::state();
            if (st == ps2x::net::State::Connected)
                return true;
            if (st == ps2x::net::State::Failed)
                return false;
            if (nowUs() - lastNote > 5000000u)
            {
                lastNote = nowUs();
                std::fprintf(stderr, "[lockstep] waiting for the other player to connect (%s)\n", ps2x::net::stateName(st));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

std::string ps2xAutoAspectPreset(); // ps2_runtime.cpp
void ps2xNetToast(const std::string &text); // ps2_netplay_game.cpp
namespace
{
    // the session pack: build id, the host's gameplay settings, its memory card (join: also "@join" = its frame now)
    std::vector<uint8_t> buildPack(const std::filesystem::path &gameDir, bool join)
    {
        std::vector<uint8_t> pack;
        putEntry(pack, "@build", buildId());
        if (join)
            putEntry(pack, "@join", std::to_string(ps2x::netTick.load(std::memory_order_relaxed)));
        std::string text;
        for (const auto &d : ps2x::settings::definitions())
            if (hostDecides(d.section, d.key))
            {
                std::string value = ps2x::settings::get(d.section, d.key);
                // (2026-12-05) "auto" picture shape: the host's monitor's, as a named shape (the guest's monitor would
                // give its camera another width: a different game)
                if (std::string(d.section) == "video" && std::string(d.key) == "aspect" && value == "auto")
                    value = ps2xAutoAspectPreset();
                text += std::string(d.section) + "|" + d.key + "|" + value + "\n";
            }
        putEntry(pack, "@settings", text);
        std::error_code ec;
        const std::filesystem::path mc = memcardFolder(gameDir);
        size_t files = 0;
        for (auto it = std::filesystem::recursive_directory_iterator(mc, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        {
            if (!it->is_regular_file())
                continue;
            std::ifstream f(it->path(), std::ios::binary);
            std::stringstream ss;
            ss << f.rdbuf();
            putEntry(pack, "mc0/" + std::filesystem::relative(it->path(), mc, ec).generic_string(), ss.str());
            ++files;
        }
        std::fprintf(stderr, "[lockstep] session pack%s: %zu gameplay settings lines, memory card %zu files (%s), %zu bytes\n",
                     join ? " (join)" : "", static_cast<size_t>(std::count(text.begin(), text.end(), '\n')), files,
                     mc.string().c_str(), pack.size());
        return pack;
    }

    // host: sends the pack and waits until the guest has it all (false: the connection went)
    bool sendPack(const std::vector<uint8_t> &pack)
    {
        {
            std::lock_guard lock(g_mutex);
            g_pack.resend.clear();
            g_pack.done = false;
        }
        const uint32_t total = static_cast<uint32_t>(pack.size());
        const uint32_t chunks = (total + kPackChunk - 1u) / kPackChunk;
        auto sendChunk = [&](uint32_t i) {
            uint8_t buf[8 + kPackChunk];
            std::memcpy(buf, &total, 4);
            std::memcpy(buf + 4, &i, 4);
            const uint32_t n = std::min(kPackChunk, total - i * kPackChunk);
            std::memcpy(buf + 8, pack.data() + static_cast<size_t>(i) * kPackChunk, n);
            ps2x::net::sendPacket(kLsPack, buf, 8u + n);
        };
        const uint64_t start = nowUs();
        for (uint32_t i = 0; i < chunks; ++i)
        {
            sendChunk(i);
            if (i % 32u == 31u)
                std::this_thread::sleep_for(std::chrono::milliseconds(2)); // about 16 MB/s at most
        }
        uint64_t lastAll = nowUs();
        for (;;)
        {
            std::set<uint32_t> again;
            {
                std::unique_lock lock(g_mutex);
                g_cv.wait_for(lock, std::chrono::milliseconds(20));
                if (g_pack.done)
                    break;
                again.swap(g_pack.resend);
            }
            for (uint32_t i : again)
                if (i < chunks)
                    sendChunk(i);
            if (ps2x::net::state() != ps2x::net::State::Connected)
                return false;
            if (nowUs() - lastAll > 3000000u) // nothing heard: send the last chunk again (the guest learns the size)
            {
                lastAll = nowUs();
                sendChunk(chunks - 1u);
            }
        }
        std::fprintf(stderr, "[lockstep] session pack delivered in %.2f s\n", (nowUs() - start) / 1e6);
        return true;
    }

    // host, lobby: whenever player 2 has gone, open the same room again (a new connection code under the same room code)
    // and take whoever comes: they get the pack, start their game, ask for the state (kLsJoin) and are re-synced into
    // this one (ps2xLockstepService -> hostResync). This game plays on alone meanwhile.
    void hostRejoinLoop()
    {
        const std::string url = lobbyUrl();
        for (;;)
        {
            while (!peerGoneNow())
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            g_hostAlone.store(true, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::string room, token;
            {
                std::lock_guard lock(g_roomMutex);
                room = g_room;
                token = g_roomToken;
            }
            if (room.empty() || token.empty())
                return;
            {
                std::lock_guard lock(g_mutex);
                ++g_epoch; // anything the newcomer sends before it has our state is from another game: dropped
            }
            ps2x::net::stop();
            if (!ps2x::net::startHost(g_netConfig))
            {
                std::fprintf(stderr, "[lockstep] rejoin: could not open the connection again\n");
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            while (ps2x::net::localCode().empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            ps2x::net::HttpResult r = ps2x::net::httpRequest("PUT", url + "/room/" + room + "/host", ps2x::net::localCode(), 8000,
                                                             "x-room-token: " + token + "\r\n");
            if (r.status != 200)
            {
                std::fprintf(stderr, "[lockstep] rejoin: room %s could not be opened again (%d %s)\n", room.c_str(), r.status,
                             r.error.c_str());
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            std::fprintf(stderr, "[lockstep] room %s open again: player 2 can come back with the same code\n", room.c_str());
            ps2xNetToast("Player 2 can join again with room code " + room);
            std::string g;
            for (int i = 0; g.empty(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                r = ps2x::net::httpRequest("GET", url + "/room/" + room + "/guest");
                if (r.status == 200)
                    g = ps2x::net::jsonField(r.body, "guest");
                if (i % 150 == 149) // (a code is good for a while only: a fresh one every 5 minutes)
                    break;
            }
            if (g.empty() || !ps2x::net::acceptGuestCode(g) || !waitConnected())
            {
                std::fprintf(stderr, "[lockstep] rejoin: no player 2 yet, opening again\n");
                continue;
            }
            g_lastRxUs.store(nowUs(), std::memory_order_relaxed);
            g_peerGone.store(false, std::memory_order_relaxed);
            std::fprintf(stderr, "[lockstep] player 2 is back: sending the session pack\n");
            ps2xNetToast("Player 2 is joining...");
            if (!sendPack(buildPack(g_gameDir, true)))
            {
                g_peerGone.store(true, std::memory_order_relaxed);
                continue;
            }
            ++g_rejoins;
            // the state goes when their game asks (kLsJoin -> g_joinWanted); until it is loaded we play alone
        }
    }
}

// Host: loads its own settings, connects, sends the pack (build id, its gameplay settings, its memory card) and waits until
// the guest has all of it. Guest: connects, receives the pack, writes a session folder (settings = its own file + the
// host's gameplay settings; the host's memory card) and points PS2X_SETTINGS at it. Its real settings and saves are not
// touched. false: no session (not connected).
bool ps2xLockstepPreBoot(const std::filesystem::path &elfPath)
{
    if (!setup().active)
        return true;
    std::error_code ec;
    const std::filesystem::path gameDir = std::filesystem::absolute(elfPath, ec).parent_path();
    if (setup().host)
        ps2x::settings::load(elfPath);
    ensureStarted();
    if (setup().host)
    {
        g_gameDir = gameDir;
        std::vector<uint8_t> pack = buildPack(gameDir, false);
        // sent from a thread of its own once player 2 is connected: this game boots now (its window shows the room code
        // and it waits at its first input read); the pack was taken before the game could change the memory card
        std::thread([pack = std::move(pack)]() {
            if (!waitConnected())
                return;
            sendPack(pack);
            // (rejoin) from now on a player 2 who leaves can come back into the same room (lobby only)
            if (setup().dir == "lobby" || setup().dir.rfind("lobby:", 0) == 0)
                hostRejoinLoop();
        }).detach();
        return true;
    }
    // guest
    if (!waitConnected())
        return false;
    const uint64_t start = nowUs();
    uint64_t lastNeed = 0;
    for (;;)
    {
        std::vector<uint32_t> missing;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::milliseconds(10));
            if (g_pack.total && g_pack.haveCount == g_pack.have.size())
                break;
            if (nowUs() - lastNeed > 100000u && g_pack.total)
            {
                for (uint32_t i = 0; i < g_pack.have.size() && missing.size() < 250u; ++i)
                    if (!g_pack.have[i])
                        missing.push_back(i);
            }
        }
        if (!missing.empty())
        {
            lastNeed = nowUs();
            std::vector<uint8_t> body(2 + missing.size() * 4);
            const uint16_t n = static_cast<uint16_t>(missing.size());
            std::memcpy(body.data(), &n, 2);
            std::memcpy(body.data() + 2, missing.data(), missing.size() * 4);
            ps2x::net::sendPacket(kLsPackNeed, body.data(), body.size());
        }
        if (ps2x::net::state() != ps2x::net::State::Connected)
            return false;
    }
    for (int i = 0; i < 3; ++i)
        { const uint8_t one = 1; ps2x::net::sendPacket(kLsPackDone, &one, 1); }
    std::vector<uint8_t> pack;
    {
        std::lock_guard lock(g_mutex);
        pack.swap(g_pack.data);
    }
    // unpack
    const std::filesystem::path session = std::filesystem::temp_directory_path(ec) / "ShinobiOnline" / "session";
    std::filesystem::remove_all(session, ec);
    std::filesystem::create_directories(session / "mc0", ec);
    std::string hostBuild, settingsText;
    size_t at = 0, files = 0;
    while (at + 6u <= pack.size())
    {
        uint16_t nl = 0;
        uint32_t dl = 0;
        std::memcpy(&nl, pack.data() + at, 2);
        if (at + 2u + nl + 4u > pack.size())
            break;
        const std::string name(reinterpret_cast<const char *>(pack.data() + at + 2), nl);
        std::memcpy(&dl, pack.data() + at + 2 + nl, 4);
        const size_t dataAt = at + 2u + nl + 4u;
        if (dataAt + dl > pack.size())
            break;
        const std::string data(reinterpret_cast<const char *>(pack.data() + dataAt), dl);
        at = dataAt + dl;
        if (name == "@build")
            hostBuild = data;
        else if (name == "@join")
        {
            // (rejoin) the host's game is running already: ours plays alone (neutral input, nothing waited for) until the
            // host's state comes, asked for once our game has started (ps2xLockstepService)
            g_joining.store(true, std::memory_order_relaxed);
            g_skipUntilLoaded.store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[lockstep] joining a game already running (frame %s): the host's state comes once ours has started\n", data.c_str());
        }
        else if (name == "@settings")
            settingsText = data;
        else if (name.rfind("mc0/", 0) == 0 && name.find("..") == std::string::npos)
        {
            const std::filesystem::path out = session / std::filesystem::path(name).lexically_normal();
            std::filesystem::create_directories(out.parent_path(), ec);
            std::ofstream(out, std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
            ++files;
        }
    }
    if (hostBuild != buildId())
        std::fprintf(stderr, "[lockstep] WARNING: the host runs another build (%s, ours %s): the games will not stay in step\n",
                     hostBuild.c_str(), buildId());
    // settings: our own file, then the host's gameplay settings (later lines win)
    std::filesystem::path own;
    if (const char *e = std::getenv("PS2X_SETTINGS"); e && *e && std::string(e) != "off")
        own = e;
    else
        own = gameDir / "settings.ini";
    std::string text;
    {
        std::ifstream f(own, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        text = ss.str();
    }
    // memory card folders and anything host-decided are overridden below; the menu would save to the session file only
    text += "\n; ---- online session: the host's gameplay settings and memory card (this file is temporary) ----\n";
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> bySection;
    {
        std::stringstream ss(settingsText);
        std::string line;
        while (std::getline(ss, line))
        {
            const size_t a = line.find('|'), b = a == std::string::npos ? a : line.find('|', a + 1);
            if (b == std::string::npos)
                continue;
            bySection[line.substr(0, a)].push_back({line.substr(a + 1, b - a - 1), line.substr(b + 1)});
        }
    }
    bySection["saves"].push_back({"memcard_folder", (session / "mc0").generic_string()});
    for (const auto &[section, items] : bySection)
    {
        text += "[" + section + "]\n";
        for (const auto &[k, v] : items)
            text += k + " = " + v + "\n";
    }
    const std::filesystem::path sessionIni = session / "settings.ini";
    std::ofstream(sessionIni, std::ios::binary) << text;
    ownSettingsPath() = own; // (personal switches like Shift+F2 are also kept there: ps2xLockstepKeepOwnSetting)
#ifdef _WIN32
    _putenv_s("PS2X_SETTINGS", sessionIni.string().c_str());
#else
    setenv("PS2X_SETTINGS", sessionIni.string().c_str(), 1);
#endif
    std::fprintf(stderr, "[lockstep] session pack received in %.2f s: host's settings + memory card (%zu files) in %s\n",
                 (nowUs() - start) / 1e6, files, session.string().c_str());
    return true;
}

// (2026-12-09) the guest plays on a temporary settings file: a personal switch changed in game (Shift+F2 online info) is
// also written into the player's own file, so it is still that way next time. Does nothing when not a guest in a session.
void ps2xLockstepKeepOwnSetting(const char *section, const char *key, const std::string &value)
{
    const std::filesystem::path own = ownSettingsPath();
    if (own.empty())
        return;
    std::vector<std::string> lines;
    {
        std::ifstream f(own, std::ios::binary);
        std::string l;
        while (std::getline(f, l))
            lines.push_back(l);
    }
    const std::string head = std::string("[") + section + "]";
    auto trim = [](std::string t) {
        while (!t.empty() && (t.back() == '\r' || t.back() == ' ' || t.back() == '\t'))
            t.pop_back();
        size_t i = 0;
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
            ++i;
        return t.substr(i);
    };
    const bool crlf = !lines.empty() && !lines[0].empty() && lines[0].back() == '\r';
    const std::string line = std::string(key) + " = " + value + (crlf ? "\r" : "");
    int sec = -1;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const std::string t = trim(lines[i]);
        if (!t.empty() && t[0] == '[')
        {
            if (sec >= 0)
            {
                lines.insert(lines.begin() + static_cast<long>(i), line); // (not in the section yet: at its end)
                sec = -2;
                break;
            }
            if (t == head)
                sec = static_cast<int>(i);
            continue;
        }
        if (sec >= 0)
        {
            const size_t eq = t.find('=');
            if (eq != std::string::npos && trim(t.substr(0, eq)) == key)
            {
                lines[i] = line;
                sec = -2;
                break;
            }
        }
    }
    if (sec >= 0)
        lines.push_back(line);
    else if (sec == -1)
    {
        lines.push_back(head + (crlf ? "\r" : ""));
        lines.push_back(line);
    }
    std::ofstream f(own, std::ios::binary);
    for (const std::string &l : lines)
        f << l << "\n";
}

// (ps2_settings.cpp set) online play: the host's game settings hold for the whole session on both PCs, so neither may
// change one while it runs (the other game would not follow: out of sync). Refused with a message.
void ps2xNetToast(const std::string &text); // ps2_netplay_game.cpp
bool ps2xLockstepRefuseSetting(const char *section, const char *key)
{
    if (!setup().active || !hostDecides(section, key))
        return false;
    std::fprintf(stderr, "[lockstep] setting %s.%s not changed: online play keeps the host's for the session\n", section, key);
    ps2xNetToast("Online play: the game settings stay as the host set them until you leave");
    return true;
}

// ---- resync (R1, 2026-12-04) ---------------------------------------------------------------------------------------
namespace
{
    // zlib from the zlib1.dll next to the game (no build dependency); raw bytes if it is missing
    struct Zlib
    {
        using Compress2 = int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long, int);
        using Bound = unsigned long (*)(unsigned long);
        using Uncompress = int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long);
        Compress2 compress2 = nullptr;
        Bound compressBound = nullptr;
        Uncompress uncompress = nullptr;
    };
    const Zlib &zlib()
    {
        static const Zlib z = []() {
            Zlib r;
            if (HMODULE m = LoadLibraryA("zlib1.dll"))
            {
                r.compress2 = reinterpret_cast<Zlib::Compress2>(GetProcAddress(m, "compress2"));
                r.compressBound = reinterpret_cast<Zlib::Bound>(GetProcAddress(m, "compressBound"));
                r.uncompress = reinterpret_cast<Zlib::Uncompress>(GetProcAddress(m, "uncompress"));
            }
            if (!r.compress2 || !r.compressBound || !r.uncompress)
                r = Zlib{};
            return r;
        }();
        return z;
    }
    // blob: u8 method (0 raw, 1 zlib), u32 raw size, data
    std::vector<uint8_t> packState(const std::vector<uint8_t> &raw)
    {
        std::vector<uint8_t> out(5);
        const uint32_t n = static_cast<uint32_t>(raw.size());
        std::memcpy(out.data() + 1, &n, 4);
        const Zlib &z = zlib();
        if (z.compress2)
        {
            unsigned long len = z.compressBound(n);
            out.resize(5 + len);
            if (z.compress2(out.data() + 5, &len, raw.data(), n, 1) == 0)
            {
                out[0] = 1;
                out.resize(5 + len);
                return out;
            }
        }
        out[0] = 0;
        out.resize(5);
        out.insert(out.end(), raw.begin(), raw.end());
        return out;
    }
    bool unpackState(const std::vector<uint8_t> &blob, std::vector<uint8_t> &raw)
    {
        if (blob.size() < 5u)
            return false;
        uint32_t n = 0;
        std::memcpy(&n, blob.data() + 1, 4);
        if (blob[0] == 0)
        {
            raw.assign(blob.begin() + 5, blob.end());
            return raw.size() == n;
        }
        const Zlib &z = zlib();
        if (blob[0] != 1 || !z.uncompress)
            return false;
        raw.resize(n);
        unsigned long len = n;
        return z.uncompress(raw.data(), &len, blob.data() + 5, static_cast<unsigned long>(blob.size() - 5u)) == 0 && len == n;
    }

    // (g_mutex) both PCs, at the resync: frames from F start again - F..F+8 neutral on both ports (F's input may not have
    // been read when the state was taken: the two PCs held different ones), then live input
    void resetForResyncLocked(uint64_t frame)
    {
        for (auto it = g_local.lower_bound(frame); it != g_local.end();)
            it = g_local.erase(it);
        for (auto it = g_remote.lower_bound(frame); it != g_remote.end();)
            it = g_remote.erase(it);
        for (uint64_t f = frame; f <= frame + kResyncNeutral; ++f)
        {
            g_local[f] = neutral();
            g_remote[f] = Received{neutral(), 0u};
        }
        g_localNewest = frame + kResyncNeutral;
        g_remoteNewest = frame + kResyncNeutral;
        g_ackedByRemote = frame + kResyncNeutral;
        if (!g_localFirst)
            g_localFirst = frame + 1u;
        g_myChecks.clear();
        g_theirChecks.clear();
        g_theirTick = frame;
        g_theirTickAtUs = nowUs();
        g_advFrames = 0.0;
        g_desyncsAtResync = g_desyncs;
        g_lastResyncUs = nowUs();
        ++g_resyncs;
    }

    void hostResync(PS2Runtime &runtime)
    {
        std::vector<uint8_t> raw;
        std::string why;
        if (!ps2x::savestate::captureNow(runtime, raw, why))
            return; // not at a clean point: the next one
        // The host loads the state it sends too: a load resets some of the port's own steps (co-op camera seeding,
        // runtime/ps2_netstate.h), and both PCs must go through exactly the same ones.
        if (!ps2x::savestate::restoreNow(runtime, raw, why))
            std::fprintf(stderr, "[lockstep] the host could not reload its own state: %s\n", why.c_str());
        g_resyncWanted.store(false, std::memory_order_relaxed);
        const uint64_t t0 = nowUs();
        const uint64_t frame = runtime.eeScheduler().currentVSyncTick();
        const std::vector<uint8_t> blob = packState(raw);
        const uint32_t total = static_cast<uint32_t>(blob.size());
        const uint32_t chunks = (total + kPackChunk - 1u) / kPackChunk;
        uint32_t epoch = 0;
        {
            std::lock_guard lock(g_mutex);
            epoch = ++g_epoch;
            resetForResyncLocked(frame);
            g_stateResend.clear();
        }
        g_resyncing.store(true, std::memory_order_relaxed);
        g_resyncPermille.store(0, std::memory_order_relaxed);
        std::fprintf(stderr, "[lockstep] re-syncing player 2: state of frame %llu, %.1f MB -> %.1f MB (%.0f ms)\n",
                     static_cast<unsigned long long>(frame), raw.size() / 1048576.0, total / 1048576.0, (nowUs() - t0) / 1000.0);
        auto sendChunk = [&](uint32_t i) {
            uint8_t buf[kStateHeader + kPackChunk];
            std::memcpy(buf, &epoch, 4);
            std::memcpy(buf + 4, &total, 4);
            std::memcpy(buf + 8, &i, 4);
            std::memcpy(buf + 12, &frame, 8);
            const uint32_t n = std::min(kPackChunk, total - i * kPackChunk);
            std::memcpy(buf + kStateHeader, blob.data() + static_cast<size_t>(i) * kPackChunk, n);
            ps2x::net::sendPacket(kLsState, buf, kStateHeader + n);
        };
        for (uint32_t i = 0; i < chunks; ++i)
        {
            sendChunk(i);
            if (i % 16u == 15u) // about 16 MB/s at most; missing chunks are asked for again
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (i % 256u == 0u)
                g_resyncPermille.store(static_cast<int>(1000u * i / chunks), std::memory_order_relaxed);
        }
        bool loaded = false;
        uint64_t lastAll = nowUs();
        while (nowUs() - t0 < 120000000u)
        {
            std::set<uint32_t> again;
            {
                std::unique_lock lock(g_mutex);
                g_cv.wait_for(lock, std::chrono::milliseconds(20));
                if (g_stateLoadedEpoch >= epoch)
                {
                    loaded = true;
                    break;
                }
                again.swap(g_stateResend);
            }
            if (!again.empty())
                lastAll = nowUs();
            uint32_t sent = 0;
            for (uint32_t i : again)
                if (i < chunks)
                {
                    sendChunk(i);
                    if (++sent % 16u == 0u)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            if (peerGoneNow())
                break;
            if (nowUs() - lastAll > 1000000u) // nothing heard: the last chunk again (the guest learns the size and asks)
            {
                lastAll = nowUs();
                sendChunk(chunks - 1u);
            }
        }
        g_resyncing.store(false, std::memory_order_relaxed);
        if (loaded)
            g_hostAlone.store(false, std::memory_order_relaxed);
        else if (g_hostAlone.load(std::memory_order_relaxed))
            g_peerGone.store(true, std::memory_order_relaxed); // (a newcomer that did not load: open the room again)
        const uint64_t took = nowUs() - t0;
        g_ps2xLockstepShiftNs.fetch_add(static_cast<int64_t>(took) * 1000, std::memory_order_relaxed); // a pause
        std::fprintf(stderr, "[lockstep] re-sync %s: frame %llu, %.1f MB in %.2f s\n", loaded ? "done" : "FAILED (no answer)",
                     static_cast<unsigned long long>(frame), total / 1048576.0, took / 1e6);
        ps2xNetToast(loaded ? "Back in sync with player 2" : "Player 2 could not be re-synced");
    }

    void guestLoad(PS2Runtime &runtime)
    {
        static std::vector<uint8_t> s_raw;
        static uint32_t s_epoch = 0;
        static uint64_t s_frame = 0;
        if (s_raw.empty() || s_epoch != g_stateIn.epoch)
        {
            std::vector<uint8_t> blob;
            {
                std::lock_guard lock(g_mutex);
                blob = g_stateIn.data;
                s_epoch = g_stateIn.epoch;
                s_frame = g_stateIn.frame;
            }
            if (!unpackState(blob, s_raw))
            {
                std::fprintf(stderr, "[lockstep] the host's state did not unpack\n");
                s_raw.clear();
                std::lock_guard lock(g_mutex);
                g_stateIn = StateIn{};
                g_stateReady.store(false);
                g_stateIncoming.store(false);
                g_skipUntilLoaded.store(false);
                return;
            }
        }
        std::string why;
        const uint64_t t0 = nowUs();
        if (!ps2x::savestate::restoreNow(runtime, s_raw, why))
        {
            if (why.rfind("load:", 0) == 0)
                std::fprintf(stderr, "[lockstep] the host's state did not load (%s)\n", why.c_str());
            return; // not at a clean point yet
        }
        const uint64_t now = runtime.eeScheduler().currentVSyncTick();
        {
            std::lock_guard lock(g_mutex);
            g_epoch = s_epoch;
            resetForResyncLocked(s_frame);
            g_stateIn = StateIn{};
        }
        g_stateReady.store(false, std::memory_order_release);
        g_stateIncoming.store(false, std::memory_order_relaxed);
        g_skipUntilLoaded.store(false, std::memory_order_relaxed);
        g_joining.store(false, std::memory_order_relaxed);
        s_raw.clear();
        s_raw.shrink_to_fit();
        uint8_t body[12];
        std::memcpy(body, &s_epoch, 4);
        std::memcpy(body + 4, &s_frame, 8);
        for (int i = 0; i < 3; ++i)
            ps2x::net::sendPacket(kLsStateLoaded, body, 12);
        std::fprintf(stderr, "[lockstep] re-synced: loaded the host's frame %llu (now %llu) in %.0f ms\n",
                     static_cast<unsigned long long>(s_frame), static_cast<unsigned long long>(now), (nowUs() - t0) / 1000.0);
        ps2xNetToast("Back in sync with the host");
    }
}

// (g_mutex held; guest) ask the host again for chunks of its state that did not come
void ps2xLockstepAskMissingLocked()
{
    StateIn &in = g_stateIn;
    if (setup().host || in.total == 0u || in.haveCount == in.have.size())
        return;
    const uint64_t now = nowUs();
    if (now - in.lastChunkUs < 40000u || now - in.lastNeedUs < 60000u)
        return;
    in.lastNeedUs = now;
    std::vector<uint8_t> body(6);
    uint16_t n = 0;
    for (uint32_t i = 0; i < in.have.size() && n < 300u; ++i)
        if (!in.have[i])
        {
            body.resize(body.size() + 4);
            std::memcpy(body.data() + 6 + 4u * n, &i, 4);
            ++n;
        }
    std::memcpy(body.data(), &in.epoch, 4);
    std::memcpy(body.data() + 4, &n, 2);
    ps2x::net::sendPacket(kLsStateNeed, body.data(), body.size());
}

// (ps2_savestate.cpp servicePending: game thread, no guest code running) resync: the host captures and sends, the guest
// loads. Test hooks: PS2X_NET_TEST_DESYNC_AT=<frame> changes one unused byte of game memory there (a real desync);
// PS2X_LOCKSTEP_RESYNC_AT=<frame> (host) re-syncs there.
void ps2xLockstepService(PS2Runtime &runtime)
{
    if (!setup().active)
        return;
    const uint64_t tick = runtime.eeScheduler().currentVSyncTick();
    {
        static const uint64_t s_desyncAt = std::getenv("PS2X_NET_TEST_DESYNC_AT") ? std::strtoull(std::getenv("PS2X_NET_TEST_DESYNC_AT"), nullptr, 10) : 0u;
        static bool s_done = false;
        if (s_desyncAt && !s_done && tick >= s_desyncAt)
        {
            s_done = true;
            runtime.memory().getRDRAM()[0x1FFF000u] ^= 0x5Au;
            std::fprintf(stderr, "[lockstep] TEST: changed game memory at frame %llu (a desync)\n", static_cast<unsigned long long>(tick));
        }
    }
    if (setup().host)
    {
        static const uint64_t s_resyncAt = std::getenv("PS2X_LOCKSTEP_RESYNC_AT") ? std::strtoull(std::getenv("PS2X_LOCKSTEP_RESYNC_AT"), nullptr, 10) : 0u;
        static bool s_done = false;
        if (s_resyncAt && !s_done && tick >= s_resyncAt)
        {
            s_done = true;
            g_resyncWanted.store(true, std::memory_order_relaxed);
        }
        if (g_joinWanted.exchange(false, std::memory_order_relaxed))
        {
            std::fprintf(stderr, "[lockstep] player 2's game has started: sending our state\n");
            g_resyncWanted.store(true, std::memory_order_relaxed);
        }
        if (g_resyncWanted.load(std::memory_order_relaxed) && ps2x::net::state() == ps2x::net::State::Connected && !peerGoneNow())
            hostResync(runtime);
        return;
    }
    // (rejoin) once our game has run a while (the same point a state was proven to load at: test R0), ask for the state
    if (g_joining.load(std::memory_order_relaxed) && !g_stateIncoming.load(std::memory_order_relaxed) &&
        ps2x::net::state() == ps2x::net::State::Connected)
    {
        static const uint64_t s_after = std::getenv("PS2X_JOIN_AFTER") ? std::strtoull(std::getenv("PS2X_JOIN_AFTER"), nullptr, 10) : 600u;
        static uint64_t s_lastUs = 0;
        if (tick >= s_after && nowUs() - s_lastUs > 1000000u)
        {
            s_lastUs = nowUs();
            ps2x::net::sendPacket(kLsJoin, nullptr, 0);
            std::fprintf(stderr, "[lockstep] asking the host for its state (our frame %llu)\n", static_cast<unsigned long long>(tick));
        }
    }
    if (g_stateReady.load(std::memory_order_acquire))
        guestLoad(runtime);
    else if (g_stateIncoming.load(std::memory_order_relaxed))
    {
        std::lock_guard lock(g_mutex);
        ps2xLockstepAskMissingLocked();
    }
}
