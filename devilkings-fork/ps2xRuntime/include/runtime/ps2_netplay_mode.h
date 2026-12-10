#pragma once
// LOCAL PATCH (netplay phase 2, 2026-12-03, reference/netplay_plan.md section 3): netplay mode. When on, nothing the
// game can see may depend on the PC: its clock, other threads' timing, the sound card, the real date. Each place that
// used real time checks this and uses game cycles / frame numbers instead. Single player keeps the old behaviour.
// PS2X_NETPLAY=1 turns it on (later the online session sets it).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>

namespace ps2x
{
    inline bool deterministic()
    {
        static const bool on = []
        {
            const char *e = std::getenv("PS2X_NETPLAY");
            return e && e[0] == '1';
        }();
        return on;
    }

    // Netplay R1: the game's date and time. Real time differs between PCs (and time zones), so in netplay mode the
    // clock is the session's start time (PS2X_NET_CLOCK = Unix seconds, the host picks it; default 2026-01-01 00:00)
    // plus the frames played, read as UTC on every PC. netTick is the vblank count (set by ps2xNetHashFrame).
    inline std::atomic<uint64_t> netTick{0};
    inline std::time_t netClockNow()
    {
        static const long long base = []
        {
            const char *e = std::getenv("PS2X_NET_CLOCK");
            return e && *e ? std::atoll(e) : 1767225600ll;
        }();
        return static_cast<std::time_t>(base + static_cast<long long>(netTick.load(std::memory_order_relaxed) * 1001u / 60000u));
    }
    // LOCAL PATCH (netplay M2, 2026-12-04): milliseconds for the port's own "was it seen lately" timers (gameplay heartbeat,
    // TATE / boss / cinema bars, co-op TATE end, fair boss, close camera). Real time normally; in netplay mode the frame
    // count (one vblank = 1001/60 ms), so a frame that waits for the other player's buttons cannot flip them on one PC
    // only (first found: the gameplay heartbeat's 0.25 s ran out during a wait -> one PC drew the frame whole, the other
    // split -> different game memory).
    inline int64_t gameMs()
    {
        if (deterministic())
            return static_cast<int64_t>(netTick.load(std::memory_order_relaxed) * 1001u / 60u);
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    inline double gameSeconds() { return static_cast<double>(gameMs()) / 1000.0; }
    // localtime normally; UTC in netplay mode (the same on every PC).
    inline bool gameLocalTime(std::time_t t, std::tm &out)
    {
#ifdef _WIN32
        return (deterministic() ? gmtime_s(&out, &t) : localtime_s(&out, &t)) == 0;
#else
        return (deterministic() ? gmtime_r(&t, &out) : localtime_r(&t, &out)) != nullptr;
#endif
    }
}
