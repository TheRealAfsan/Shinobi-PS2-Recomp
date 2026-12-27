// LOCAL PATCH (achievements): Recomp Achievements for RecompLauncher (third_party/rl_achievements, rl_achievements.h).
//
// RecompLauncher starts the game with RL_SESSION set; the library then sends small messages to it over a local pipe
// (the game never talks to accounts or servers). Started any other way (our own launcher, Steam, a shortcut) every
// call below does nothing. Test Mode without RecompLauncher: RL_ACH_TEST=<list.json> (or 1) logs every unlock, event
// and problem to the console and rl_achievements_test.log.
//
// What the game gives the library:
//   - the PS2's 32 MB of main memory at the console's own addresses ("ps2"), for the list's memory rules, checked once
//     a vsync (ps2xAchievementsVsync, from the EE scheduler);
//   - save_loaded when the game reads its memory card save, or a save state is loaded;
//   - casual when a save state is loaded or a cheat is on (Infinite health, Unlock everything, No sword hunger), so
//     those unlocks are kept but never count on the Ranked leaderboards (the library's fairness rules);
//   - code events (ps2xAchEvent) for what only this port has, such as co-op.
#include "ps2_runtime.h"
#include "runtime/ps2_settings.h"

#include <rl_achievements.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

bool ps2xResultsScreenActive();             // ps2_estimate_trace.cpp: the stage-clear results screen is up
bool ps2xCoopPlayersValid(uint8_t *rdram);  // ps2_coop.cpp: two players on the stage
bool ps2xLockstepActive();                  // net/ps2_lockstep.cpp: online co-op

namespace
{
    constexpr uint32_t kRamSize = 32u * 1024u * 1024u;
    // The game's GameSystem object (stage clear flags, Oboro coins, area records) is reached through this pointer
    // (gp - 0x6F7C, read by CheckClearBlock__FUc and the other GameSystem wrappers). Logged once for the list's rules.
    constexpr uint32_t kGameSystemPtr = 0x00482DF4u;

    std::atomic<uint8_t *> g_rdram{nullptr};
    std::atomic<bool> g_started{false};
    std::once_flag g_initOnce;

    uint32_t readRam(uint32_t address, uint8_t *buffer, uint32_t numBytes, void *)
    {
        uint8_t *ram = g_rdram.load(std::memory_order_acquire);
        address &= 0x1FFFFFFFu; // KSEG0/KSEG1 mirrors, as the console's own pointers use them
        if (!ram || address >= kRamSize || numBytes > kRamSize - address)
            return 0u;
        std::memcpy(buffer, ram + address, numBytes);
        return numBytes;
    }

    std::string trimmed(std::string s)
    {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
            s.pop_back();
        return s;
    }

    // version.txt sits next to the launcher, one folder above game/ (the game's working folder).
    std::string installedVersion()
    {
        for (const char *path : {"../version.txt", "version.txt"})
        {
            std::ifstream in(path);
            std::string line;
            if (in && std::getline(in, line) && !trimmed(line).empty())
                return trimmed(line);
        }
        return "";
    }

    void start(PS2Runtime &runtime)
    {
        g_rdram.store(runtime.memory().getRDRAM(), std::memory_order_release);
        static const std::string version = installedVersion();
        rl_ach_set_info("shinobi-ps2-recomp", version.empty() ? nullptr : version.c_str());
        const int connected = rl_ach_init("ps2", readRam, nullptr);
        std::fprintf(stderr, "[achievements] %s (version %s)\n",
                     connected ? "connected to RecompLauncher" : "not started by RecompLauncher: off",
                     version.empty() ? "unknown" : version.c_str());
        g_started.store(true, std::memory_order_release);
    }

    // Cheats that make unlocks Casual. Checked when the settings change (the F-keys and the Mod Menu change them live).
    void checkCheats()
    {
        static uint64_t s_version = ~0ull;
        const uint64_t version = ps2x::settings::version();
        if (version == s_version)
            return;
        s_version = version;
        static bool s_reported = false;
        if (s_reported)
            return; // one casual message is enough: it holds for the rest of the session
        const char *why = nullptr;
        if (ps2x::settings::getBool("game", "infinite_health"))
            why = "infinite_health";
        else if (ps2x::settings::getBool("game", "unlock_all"))
            why = "unlock_everything";
        else if (ps2x::settings::getBool("game", "no_sword_hunger"))
            why = "no_sword_hunger";
        if (why)
        {
            s_reported = true;
            rl_ach_casual(why);
            std::fprintf(stderr, "[achievements] casual from now on: %s\n", why);
        }
    }

    // ---- The game's own records (GameSystem), turned into code events. Read every vsync; an event fires when its
    // threshold is first crossed. Crossed within a few seconds of a save load = the save already had it (earlier).
    //   GameSystem + 0x27B + level (4 levels, the difficulty played, GameSystem + 0x14B): the furthest area cleared on that
    //     difficulty (SetClearBlock keeps the highest). 16 areas = the whole game (8 stages of 2 areas; the extras menu's
    //     own check, CheckSpecialMenu, unlocks on 16).
    //   GameSystem + 0x27F, 128 bytes: the secret items (Oboro coins) found, one byte each (GetSecretItemCount counts
    //     the non-zero ones; the extras unlock at 10, 20, 30, 40 and 50).
    constexpr uint32_t kClearBlock = 0x27Bu, kSecretItems = 0x27Fu, kSecretCount = 128u;
    constexpr int kLevels = 4, kAreasPerStage = 2, kStages = 8;
    constexpr int kCoinSteps[] = {10, 20, 30, 40, 50};

    std::atomic<int64_t> g_saveLoadedMs{INT64_MIN / 2};

    int64_t steadyMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    struct Records
    {
        int clear[kLevels] = {};
        int coins = 0;
    };

    bool readRecords(const uint8_t *ram, Records &out)
    {
        uint32_t gs = 0u;
        std::memcpy(&gs, ram + kGameSystemPtr, 4u);
        gs &= 0x1FFFFFFFu;
        if (gs < 0x100000u || gs + 0x400u >= kRamSize)
            return false;
        for (int i = 0; i < kLevels; ++i)
            out.clear[i] = ram[gs + kClearBlock + i];
        out.coins = 0;
        for (uint32_t i = 0; i < kSecretCount; ++i)
            out.coins += ram[gs + kSecretItems + i] != 0u ? 1 : 0;
        return true;
    }

    void fire(const std::string &name, bool earlier)
    {
        if (earlier)
            rl_ach_event_earlier(name.c_str());
        else
            rl_ach_event(name.c_str());
        std::fprintf(stderr, "[achievements] %s %s\n", earlier ? "already had" : "event", name.c_str());
    }

    void watchRecords(const uint8_t *ram)
    {
        static bool s_have = false;
        static Records s_last;
        Records now;
        if (!ram || !readRecords(ram, now))
            return;
        if (!s_have)
        {
            s_have = true;
            s_last = Records{}; // everything the first read shows is new: from the save (earlier) or played now
        }
        const bool earlier = steadyMs() - g_saveLoadedMs.load(std::memory_order_relaxed) < 5000;
        for (int level = 0; level < kLevels; ++level)
        {
            const int before = s_last.clear[level], after = now.clear[level];
            if (after <= before || after > 24)
                continue;
            const bool fromSave = earlier || after - before > 1; // live play clears one area at a time
            std::fprintf(stderr, "[achievements] areas cleared on difficulty %d: %d -> %d\n", level, before, after);
            for (int stage = 1; stage <= kStages; ++stage)
                if (before < stage * kAreasPerStage && after >= stage * kAreasPerStage)
                    fire("stage_" + std::to_string(stage), fromSave);
            if (before < kStages * kAreasPerStage && after >= kStages * kAreasPerStage)
            {
                fire("beat_game", fromSave);
                fire("beat_game_difficulty_" + std::to_string(level), fromSave);
            }
        }
        if (now.coins != s_last.coins)
            std::fprintf(stderr, "[achievements] Oboro coins: %d -> %d\n", s_last.coins, now.coins);
        const bool coinsFromSave = earlier || now.coins - s_last.coins > 1; // coins are picked up one at a time
        for (int step : kCoinSteps)
            if (s_last.coins < step && now.coins >= step)
                fire("coins_" + std::to_string(step), coinsFromSave);
        s_last = now;
    }

    // Co-op: an area cleared (the results screen comes up) with two players, split screen or online.
    void watchCoop(uint8_t *ram)
    {
        static bool s_results = false;
        const bool results = ps2xResultsScreenActive();
        if (results && !s_results && ram && ps2xCoopPlayersValid(ram))
        {
            fire("coop_area_clear", false);
            if (ps2xLockstepActive())
                fire("online_area_clear", false);
        }
        s_results = results;
    }

    void logGameSystemOnce(uint8_t *ram)
    {
        static bool s_logged = false;
        if (s_logged || !ram)
            return;
        uint32_t gs = 0u;
        std::memcpy(&gs, ram + kGameSystemPtr, 4u);
        gs &= 0x1FFFFFFFu;
        if (gs < 0x100000u || gs >= kRamSize)
            return;
        s_logged = true;
        std::fprintf(stderr, "[achievements] GameSystem at 0x%08x (pointer at 0x%08x)\n", gs, kGameSystemPtr);
    }
}

// Every vsync (EE scheduler thread, ps2_stubs EeScheduler.cpp).
void ps2xAchievementsVsync(PS2Runtime &runtime)
{
    // (v0.8.2) not switched on yet: the list is not submitted to RecompLauncher and the game-side checks are untested.
    // PS2X_ACHIEVEMENTS=1 (or RL_ACH_TEST) turns them on for testing.
    static const bool s_on = [] {
        const char *e = std::getenv("PS2X_ACHIEVEMENTS");
        return (e && e[0] == '1') || std::getenv("RL_ACH_TEST") != nullptr;
    }();
    if (!s_on)
        return;
    std::call_once(g_initOnce, [&runtime]() { start(runtime); });
    checkCheats();
    uint8_t *ram = g_rdram.load(std::memory_order_relaxed);
    logGameSystemOnce(ram);
    if (rl_ach_connected() || std::getenv("RL_ACH_TEST"))
    {
        watchRecords(ram);
        watchCoop(ram);
    }
    rl_ach_frame();
}

// The game read its memory card save (MemoryCard.cpp sceMcRead), or a save state was loaded. Several reads in a row
// are one load.
void ps2xAchSaveLoaded()
{
    if (!g_started.load(std::memory_order_acquire))
        return;
    static std::atomic<int64_t> s_lastMs{INT64_MIN / 2};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    g_saveLoadedMs.store(steadyMs(), std::memory_order_relaxed);
    if (now - s_lastMs.exchange(now) < 2000)
        return;
    rl_ach_save_loaded();
}

// A save state was loaded by the player (not the online resync, which only keeps the two PCs in step).
void ps2xAchSaveStateLoaded()
{
    if (!g_started.load(std::memory_order_acquire))
        return;
    g_saveLoadedMs.store(steadyMs(), std::memory_order_relaxed);
    rl_ach_save_loaded();
    static std::atomic<bool> s_reported{false};
    if (!s_reported.exchange(true))
    {
        rl_ach_casual("save_state");
        std::fprintf(stderr, "[achievements] casual from now on: save_state\n");
    }
}

// A code event (the list maps the name to an achievement). Short, stable names.
void ps2xAchEvent(const char *name)
{
    if (!g_started.load(std::memory_order_acquire) || !name)
        return;
    rl_ach_event(name);
}
