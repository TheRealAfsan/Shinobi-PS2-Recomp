// LOCAL PATCH (netplay phase 1, 2026-12-03, reference/netplay_plan.md section 10): per-frame checksums of the game's
// memory, to prove (or find where it fails) that the same buttons give the same game.
//
//   PS2X_NET_HASH=<file>          one text line per vblank:
//                                 <tick> <total> r00..r31 (EE RAM per MiB) spr vu0 iop [vu1]
//                                 (hex, 64-bit). scripts/desync_compare.py reads two of these.
//   PS2X_NET_HASH_VU1=1           also VU1 data memory (waits for the VIF1 thread first: changes timing a little)
//   PS2X_NET_HASH_DUMP=<tick>:<dir>  at that vblank also writes ee.bin, spr.bin, vu0.bin, iop.bin (vu1.bin) to <dir>,
//                                 for a byte-by-byte compare of the first differing frame.
// Called from EeScheduler at every vblank (dumpThreadsForDiagnostics), on the game thread, between guest code.
#include "runtime/ps2_netplay_mode.h"
#include "ps2_runtime.h"
#include "ps2_lockstep.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <mutex>

namespace
{
    constexpr uint32_t kIopRamSize = 2u * 1024u * 1024u;

    inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

    // xxHash64-style: 4 lanes over 32-byte stripes (~10 GB/s), then a final mix. Not cryptographic; it only has to tell
    // two memory images apart.
    uint64_t hash64(const uint8_t *data, size_t size, uint64_t seed = 0)
    {
        constexpr uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
                           P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
        uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
        size_t i = 0;
        auto round = [&](uint64_t acc, uint64_t in) { acc += in * P2; acc = rotl(acc, 31); return acc * P1; };
        for (; i + 32 <= size; i += 32)
        {
            uint64_t w[4];
            std::memcpy(w, data + i, 32);
            v1 = round(v1, w[0]);
            v2 = round(v2, w[1]);
            v3 = round(v3, w[2]);
            v4 = round(v4, w[3]);
        }
        uint64_t h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h += static_cast<uint64_t>(size);
        for (; i + 8 <= size; i += 8)
        {
            uint64_t w;
            std::memcpy(&w, data + i, 8);
            h ^= round(0, w);
            h = rotl(h, 27) * P1 + P4;
        }
        for (; i < size; ++i)
        {
            h ^= data[i] * P5;
            h = rotl(h, 11) * P1;
        }
        h ^= h >> 33;
        h *= P2;
        h ^= h >> 29;
        h *= P3;
        h ^= h >> 32;
        return h;
    }

    void writeFile(const std::string &path, const uint8_t *data, size_t size)
    {
        if (std::FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fwrite(data, 1, size, f);
            std::fclose(f);
        }
    }
}

// ---- PS2X_WATCH=<guest address hex>[:<bytes>] (netplay phase 1, D36): every write to those bytes of EE RAM is logged
// with the vblank, the writing code's address in this program (module offset: scripts/resolve_addrs.py turns it into a
// function name with the .pdb) and the value before / after. How: the 4 KiB page is made read-only; a write faults, the
// handler logs it, opens the page, lets that one instruction run (single step) and closes the page again. Slow on a
// busy page, free elsewhere. Windows only; a test tool.
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
namespace
{
    uint8_t *g_watchPage = nullptr;           // host page holding the watched bytes
    uint8_t *g_watchFrom = nullptr, *g_watchTo = nullptr;
    uint32_t g_watchGuest = 0;
    std::atomic<uint64_t> g_watchTick{0};
    thread_local bool t_stepping = false;
    thread_local uint8_t *t_faultAt = nullptr;
    thread_local uint64_t t_before = 0;
    thread_local uintptr_t t_rip = 0;
    uintptr_t g_moduleBase = 0;
    std::FILE *g_watchOut = nullptr;

    uint64_t readWatched()
    {
        uint64_t v = 0;
        std::memcpy(&v, g_watchFrom, std::min<size_t>(8, g_watchTo - g_watchFrom));
        return v;
    }

    LONG CALLBACK watchHandler(EXCEPTION_POINTERS *info)
    {
        const DWORD code = info->ExceptionRecord->ExceptionCode;
        if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2 &&
            info->ExceptionRecord->ExceptionInformation[0] == 1)
        {
            uint8_t *at = reinterpret_cast<uint8_t *>(info->ExceptionRecord->ExceptionInformation[1]);
            if (at < g_watchPage || at >= g_watchPage + 4096)
                return EXCEPTION_CONTINUE_SEARCH;
            DWORD old;
            VirtualProtect(g_watchPage, 4096, PAGE_READWRITE, &old);
            t_faultAt = at;
            t_rip = static_cast<uintptr_t>(info->ContextRecord->Rip);
            t_before = readWatched();
            t_stepping = true;
            info->ContextRecord->EFlags |= 0x100; // trap after this one instruction
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (code == EXCEPTION_SINGLE_STEP && t_stepping)
        {
            t_stepping = false;
            const uint64_t after = readWatched();
            // log only writes that touched the watched bytes (the page holds others too)
            if (t_faultAt + 16 > g_watchFrom && t_faultAt < g_watchTo && g_watchOut)
                std::fprintf(g_watchOut, "%llu +0x%llx host %p guest 0x%08x: %016llx -> %016llx tid %lu\n",
                             static_cast<unsigned long long>(g_watchTick.load()),
                             static_cast<unsigned long long>(t_rip - g_moduleBase), static_cast<void *>(t_faultAt),
                             g_watchGuest + static_cast<uint32_t>(t_faultAt - g_watchFrom),
                             static_cast<unsigned long long>(t_before), static_cast<unsigned long long>(after), GetCurrentThreadId());
            DWORD old;
            VirtualProtect(g_watchPage, 4096, PAGE_READONLY, &old);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void watchSetup(uint8_t *rdram)
    {
        static bool s_done = false;
        if (s_done)
            return;
        s_done = true;
        const char *w = std::getenv("PS2X_WATCH");
        if (!w || !*w || !rdram)
            return;
        char *rest = nullptr;
        g_watchGuest = static_cast<uint32_t>(std::strtoul(w, &rest, 16)) & 0x01FFFFFFu;
        uint32_t len = (rest && *rest == ':') ? static_cast<uint32_t>(std::strtoul(rest + 1, nullptr, 10)) : 4u;
        len = std::max<uint32_t>(1u, std::min<uint32_t>(len, 4096u - (g_watchGuest & 4095u)));
        g_watchFrom = rdram + g_watchGuest;
        g_watchTo = g_watchFrom + len;
        g_watchPage = reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(g_watchFrom) & ~uintptr_t(4095));
        g_moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const char *out = std::getenv("PS2X_WATCH_LOG");
        g_watchOut = out && *out ? std::fopen(out, "wb") : stderr;
        if (g_watchOut && g_watchOut != stderr)
            std::setvbuf(g_watchOut, nullptr, _IONBF, 0);
        AddVectoredExceptionHandler(1, watchHandler);
        DWORD old;
        VirtualProtect(g_watchPage, 4096, PAGE_READONLY, &old);
        std::fprintf(stderr, "[watch] EE 0x%08x (%u bytes) watched; module base %p\n", g_watchGuest, len,
                     reinterpret_cast<void *>(g_moduleBase));
    }
}
#endif

// ---- PS2X_NET_IOTRACE=<file> (netplay test tool): per vblank, for each hardware register the game read: how many
// reads and a checksum of the values in order. Two runs' files differ first at the register whose reads depend on this
// PC's timing (a worker thread's progress, real time) - the leak. Lines: <tick> <address> <reads> <value checksum>.
namespace
{
    struct IoStat
    {
        uint64_t reads = 0, hash = 0;
    };
    std::mutex g_ioMutex;
    std::map<uint32_t, IoStat> g_io;
    const bool g_ioOn = [] { const char *v = std::getenv("PS2X_NET_IOTRACE"); return v && *v; }();
}

void ps2xNetIoNote(uint32_t address, uint64_t value)
{
    if (!g_ioOn)
        return;
    std::lock_guard lock(g_ioMutex);
    IoStat &st = g_io[address];
    ++st.reads;
    st.hash = rotl(st.hash ^ (value * 0x9E3779B185EBCA87ull), 7) * 0xC2B2AE3D27D4EB4Full + 1u;
}

static void ioTraceFrame(uint64_t tick)
{
    if (!g_ioOn)
        return;
    static std::FILE *s_out = std::fopen(std::getenv("PS2X_NET_IOTRACE"), "wb");
    std::lock_guard lock(g_ioMutex);
    if (s_out)
    {
        for (const auto &[addr, st] : g_io)
            std::fprintf(s_out, "%llu %08x %llu %016llx\n", static_cast<unsigned long long>(tick), addr,
                         static_cast<unsigned long long>(st.reads), static_cast<unsigned long long>(st.hash));
        if ((tick % 60u) == 0u)
            std::fflush(s_out);
    }
    g_io.clear();
}

void ps2xNetHashFrame(PS2Runtime &runtime, uint64_t tick)
{
    ioTraceFrame(tick);
    ps2x::netTick.store(tick, std::memory_order_relaxed);
#if defined(_WIN32)
    g_watchTick.store(tick);
    watchSetup(runtime.memory().getRDRAM());
#endif
    static const char *s_path = std::getenv("PS2X_NET_HASH");
    static const char *s_dump = std::getenv("PS2X_NET_HASH_DUMP");
    static const char *s_fine = std::getenv("PS2X_NET_FINEHASH");
    // LOCAL PATCH (netplay phase 3): lockstep checks every 60 frames - the same memory as the PS2X_NET_HASH total (no VU1).
    if (ps2xLockstepActive())
    {
        // LOCAL PATCH (2026-12-05 two-PC test): the 34 MB were hashed all in one frame, once a second - a slow frame every
        // second on a laptop, and the other PC waited for it. Now one piece per frame: EE RAM 1 MB at frames 1..32 of
        // each 60, then scratchpad, VU0, IOP RAM at 33..35; the total goes out at the next multiple of 60. Both PCs hash
        // the same piece at the same frame, so the totals still match. A cycle cut by a state load sends no check (0).
        static uint64_t s_acc = 0, s_accStart = ~0ull;
        uint64_t total = 0;
        const uint64_t phase = tick % 60u;
        if (phase >= 1u && phase <= 35u)
        {
            PS2Memory &m = runtime.memory();
            constexpr uint32_t kRegion = 1u << 20;
            const uint32_t piece = static_cast<uint32_t>(phase - 1u);
            if (piece == 0u)
            {
                s_acc = 0;
                s_accStart = tick;
            }
            uint64_t h = 0;
            if (piece < 32u)
            {
                if (const uint8_t *ee = m.getRDRAM())
                    h = hash64(ee + piece * kRegion, kRegion, piece);
            }
            else if (piece == 32u)
            {
                if (const uint8_t *spr = m.getScratchpad())
                    h = hash64(spr, PS2_SCRATCHPAD_SIZE);
            }
            else if (piece == 33u)
            {
                if (const uint8_t *vu0 = m.getVU0Data())
                    h = hash64(vu0, PS2_VU0_DATA_SIZE);
            }
            else if (const uint8_t *iop = m.getIOPRAM())
                h = hash64(iop, kIopRamSize);
            s_acc = rotl(s_acc, 5) ^ h;
        }
        else if (phase == 0u && tick >= 60u && s_accStart == tick - 59u)
            total = s_acc | 1u; // never 0 (0 = no check this time)
        ps2xLockstepVblank(tick, total);
    }
    if ((!s_path || !*s_path) && (!s_dump || !*s_dump) && (!s_fine || !*s_fine))
        return;
    static const bool s_vu1 = [] { const char *v = std::getenv("PS2X_NET_HASH_VU1"); return v && v[0] == '1'; }();
    PS2Memory &mem = runtime.memory();
    if (s_vu1)
        mem.syncVif1();
    const uint8_t *ee = mem.getRDRAM();
    const uint8_t *spr = mem.getScratchpad();
    const uint8_t *vu0 = mem.getVU0Data();
    const uint8_t *iop = mem.getIOPRAM();
    const uint8_t *vu1 = mem.getVU1Data();

    if (s_path && *s_path && ee)
    {
        static std::FILE *s_out = std::fopen(s_path, "wb");
        if (s_out)
        {
            constexpr uint32_t kRegion = 1u << 20;
            uint64_t region[32];
            uint64_t total = 0;
            for (uint32_t r = 0; r < 32u; ++r)
            {
                region[r] = hash64(ee + r * kRegion, kRegion, r);
                total = rotl(total, 5) ^ region[r];
            }
            const uint64_t hs = spr ? hash64(spr, PS2_SCRATCHPAD_SIZE) : 0;
            const uint64_t h0 = vu0 ? hash64(vu0, PS2_VU0_DATA_SIZE) : 0;
            const uint64_t hi = iop ? hash64(iop, kIopRamSize) : 0;
            total = rotl(total, 5) ^ hs;
            total = rotl(total, 5) ^ h0;
            total = rotl(total, 5) ^ hi;
            uint64_t h1 = 0;
            if (s_vu1 && vu1)
            {
                h1 = hash64(vu1, PS2_VU1_DATA_SIZE);
                total = rotl(total, 5) ^ h1;
            }
            std::fprintf(s_out, "%llu %016llx", static_cast<unsigned long long>(tick), static_cast<unsigned long long>(total));
            for (uint64_t v : region)
                std::fprintf(s_out, " %016llx", static_cast<unsigned long long>(v));
            std::fprintf(s_out, " %016llx %016llx %016llx", static_cast<unsigned long long>(hs), static_cast<unsigned long long>(h0),
                         static_cast<unsigned long long>(hi));
            if (s_vu1)
                std::fprintf(s_out, " %016llx", static_cast<unsigned long long>(h1));
            std::fputc('\n', s_out);
            if ((tick % 60u) == 0u)
                std::fflush(s_out);
        }
    }

    // PS2X_NET_FINEHASH=<file>: every vblank, a checksum of each 256-byte block of EE RAM, IOP RAM and scratchpad
    // (binary: u64 tick, then 131072 + 8192 + 64 u64 hashes). scripts/finehash_compare.py finds the first frame and the
    // exact blocks where two runs differ, wherever that is (the difference moves from run to run).
    if (s_fine && *s_fine && ee && iop && spr)
    {
        static std::FILE *s_fout = std::fopen(s_fine, "wb");
        if (s_fout)
        {
            constexpr size_t kBlock = 256u;
            static std::vector<uint64_t> s_buf;
            const size_t nEe = PS2_RAM_SIZE / kBlock, nIop = kIopRamSize / kBlock, nSpr = PS2_SCRATCHPAD_SIZE / kBlock;
            s_buf.resize(1u + nEe + nIop + nSpr);
            size_t k = 0;
            s_buf[k++] = tick;
            for (size_t b = 0; b < nEe; ++b)
                s_buf[k++] = hash64(ee + b * kBlock, kBlock);
            for (size_t b = 0; b < nIop; ++b)
                s_buf[k++] = hash64(iop + b * kBlock, kBlock);
            for (size_t b = 0; b < nSpr; ++b)
                s_buf[k++] = hash64(spr + b * kBlock, kBlock);
            std::fwrite(s_buf.data(), sizeof(uint64_t), s_buf.size(), s_fout);
            if ((tick % 60u) == 0u)
                std::fflush(s_fout);
        }
    }

    // PS2X_NET_HASH_DUMP=<from>[-<to>]:<dir>: <dir>/<vblank>/{ee,spr,vu0,iop[,vu1]}.bin for each vblank in the range.
    // No waiting here (it would change the timing being studied): VU1 only with PS2X_NET_HASH_VU1=1 (synced above).
    if (s_dump && *s_dump)
    {
        char *rest = nullptr;
        const unsigned long long from = std::strtoull(s_dump, &rest, 10);
        unsigned long long to = from;
        if (rest && *rest == '-')
            to = std::strtoull(rest + 1, &rest, 10);
        if (rest && *rest == ':' && tick >= from && tick <= to)
        {
            const std::string dir = std::string(rest + 1) + "/" + std::to_string(tick);
#if defined(_WIN32)
            CreateDirectoryA(dir.c_str(), nullptr);
#endif
            const std::string base = dir + "/";
            if (ee) writeFile(base + "ee.bin", ee, PS2_RAM_SIZE);
            if (spr) writeFile(base + "spr.bin", spr, PS2_SCRATCHPAD_SIZE);
            if (vu0) writeFile(base + "vu0.bin", vu0, PS2_VU0_DATA_SIZE);
            if (iop) writeFile(base + "iop.bin", iop, kIopRamSize);
            if (s_vu1 && vu1) writeFile(base + "vu1.bin", vu1, PS2_VU1_DATA_SIZE);
        }
    }
}
