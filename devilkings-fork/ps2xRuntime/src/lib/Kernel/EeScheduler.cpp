#include "runtime/ee_scheduler.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <cassert>
#include <cstring>
#include <limits>
#include <stdexcept>
#include "runtime/ps2_settings.h"
#include "runtime/ps2_netplay_mode.h"
#include "runtime/gs/gs_pgs.h"
#include <atomic>
#include <string>

extern std::atomic<long long> g_ps2CaptureTraceTick; // gs_frontend.cpp (F9 capture)

// LOCAL PATCH: what the guest's threads wait for. blockCurrent/makeReady note when a guest thread starts and stops waiting; once a
// second the performance recorder takes the frequent waits (a thread that waits 10+ times a second is a loop, not a sleeper):
//   t<thread id>@<entry address> <kind><object id> n=<waits> ms=<time waiting> max=<longest wait>
// e.g. the game's main loop waiting for the vblank shows as VSync, a worker waiting on a semaphore shows as Sema<id>.
#include <chrono>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>
// LOCAL PATCH (performance): read once - std::getenv scans the whole environment each call
static bool ps2xEnvOn_PS2X_NO_VSYNC_SNAPSHOT() { static const bool on = std::getenv("PS2X_NO_VSYNC_SNAPSHOT") != nullptr; return on; }
namespace
{
    struct BlockAgg
    {
        uint64_t count = 0;
        uint64_t totalNs = 0;
        uint64_t maxNs = 0;
        uint32_t entry = 0;
    };
    struct BlockOpen
    {
        std::chrono::steady_clock::time_point since;
        int kind = 0;
        int objectId = 0;
        uint32_t entry = 0;
    };
    std::mutex g_blockMutex;
    std::map<int, BlockOpen> g_blockOpen;                      // thread id -> the wait in progress
    std::map<std::tuple<int, int, int>, BlockAgg> g_blockAgg;  // (thread id, kind, object id)

    const char *blockKindName(int kind)
    {
        switch (kind)
        {
        case 1: return "Sleep";
        case 2: return "Sema";
        case 3: return "EvFlag";
        case 4: return "VSync";
        case 5: return "External";
        case 6: return "Mpeg";
        default: return "?";
        }
    }

    void blockNoteStart(int threadId, int kind, int objectId, uint32_t entry)
    {
        std::lock_guard<std::mutex> lock(g_blockMutex);
        g_blockOpen[threadId] = BlockOpen{std::chrono::steady_clock::now(), kind, objectId, entry};
    }

    void blockNoteEnd(int threadId)
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(g_blockMutex);
        const auto it = g_blockOpen.find(threadId);
        if (it == g_blockOpen.end())
            return;
        const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - it->second.since).count());
        BlockAgg &agg = g_blockAgg[{threadId, it->second.kind, it->second.objectId}];
        ++agg.count;
        agg.totalNs += ns;
        agg.maxNs = std::max(agg.maxNs, ns);
        agg.entry = it->second.entry;
        g_blockOpen.erase(it);
    }
}

// Takes the waits since the last call as text (the 3 largest by time among those seen at least `minCount` times), and resets.
std::string ps2x_takeGuestBlockStats(double seconds, uint64_t minCount)
{
    std::map<std::tuple<int, int, int>, BlockAgg> taken;
    {
        std::lock_guard<std::mutex> lock(g_blockMutex);
        taken.swap(g_blockAgg);
    }
    std::vector<std::pair<std::tuple<int, int, int>, BlockAgg>> rows;
    for (const auto &kv : taken)
        if (kv.second.count >= minCount)
            rows.push_back(kv);
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second.totalNs > b.second.totalNs; });
    std::ostringstream out;
    for (size_t i = 0; i < rows.size() && i < 3u; ++i)
    {
        const auto &[key, agg] = rows[i];
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "%st%d@%X %s%d n=%.0f ms=%.0f max=%.0f", i ? " / " : "", std::get<0>(key), agg.entry,
                      blockKindName(std::get<1>(key)), std::get<2>(key), agg.count / seconds, agg.totalNs / 1e6 / seconds,
                      agg.maxNs / 1e6);
        out << buffer;
    }
    return out.str();
}

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;
    constexpr uint32_t kHostSyncCheckpointInterval = 1024u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankPeriodCycles = microsecondsToEeCycles(16667u);
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    // LOCAL PATCH: frame timeline (ps2xFrameTimelineSwap in ps2_runtime.cpp). Time the game thread spends asleep in the
    // scheduler (nothing to run until the next event / vblank), and how late each vblank reached the game.
    uint64_t steadyNs()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    struct SleepAccount
    {
        uint64_t start = steadyNs();
        ~SleepAccount();
    };
}

std::atomic<uint64_t> g_ps2EeSleepNs{0};
// LOCAL PATCH (netplay pacing, 2026-12-05): in netplay mode real time follows the vblank beat only. The last VBlankStart's
// cycle and host deadline are the anchor; any cycle's host time = anchor + its distance in cycles. Events' own host
// deadlines (set from the clock when they were scheduled) made the idle game over-sleep: 33 ms frames ~twice every 0.6 s.
static uint64_t s_netPaceCycle = 0;
static std::chrono::steady_clock::time_point s_netPaceHost{};
static std::chrono::steady_clock::time_point netPaceHost(uint64_t cycle, std::chrono::steady_clock::time_point fallback)
{
    static const bool s_off = [] { const char *e = std::getenv("PS2X_NET_PACE_ALL"); return e && e[0] == '1'; }();
    if (s_off || s_netPaceHost == std::chrono::steady_clock::time_point{} || cycle < s_netPaceCycle)
        return fallback;
    const uint64_t d = cycle - s_netPaceCycle;
    // more than ~2 frames past the last vblank cannot be a normal step: the anchor is stale (a state was loaded and
    // moved the game clock) - use the event's own deadline until the next vblank sets a new anchor
    if (d > 2u * static_cast<uint64_t>(EeScheduler::kEeClockHz / 60u))
        return fallback;
    return s_netPaceHost + std::chrono::nanoseconds(static_cast<int64_t>(static_cast<double>(d) * 1e9 / static_cast<double>(EeScheduler::kEeClockHz)));
}
std::atomic<uint64_t> g_ps2VblankLateNs{0};
std::atomic<uint64_t> g_ps2VblankLateMaxNs{0};
std::atomic<uint64_t> g_ps2VblankCount{0};
// The first vblank after the game's buffer swap (ps2xFrameTimelineSwap arms it): when it came and how long the game thread
// had slept by then, so a missed frame can be split into "still working at the deadline" and "asleep, waiting on something".
std::atomic<bool> g_ps2SwapArmed{false};
std::atomic<uint64_t> g_ps2FirstVblankNs{0};
std::atomic<uint64_t> g_ps2FirstVblankSleepNs{0};

namespace
{
    SleepAccount::~SleepAccount()
    {
        g_ps2EeSleepNs.fetch_add(steadyNs() - start, std::memory_order_relaxed);
    }

    // The vblank wait sleeps until this long before the deadline, then waits actively (yielding) the rest of the way: a
    // plain sleep wakes 0.5-2 ms late with Windows' 1 ms timer, and every bit of that comes off the game's next frame.
    // PS2X_VBLANK_SPIN_US=<n> (default 1500), 0 = plain sleep.
    std::chrono::microseconds vblankSpin()
    {
        static const auto s_spin = []()
        {
            const char *value = std::getenv("PS2X_VBLANK_SPIN_US");
            const int us = value ? std::atoi(value) : 1500;
            return std::chrono::microseconds(us < 0 ? 0 : us);
        }();
        return s_spin;
    }

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

EeScheduler::~EeScheduler()
{
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_hostSyncStart = {};
    m_hostSyncCycleBase = 0u;
    m_hostSyncCountdown = 0u;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + kVBlankPeriodCycles,
                  std::chrono::steady_clock::now() + kVBlankPeriod,
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        // LOCAL PATCH (save states): no guest code is on the host stack here (see reference/savestates.md).
        ps2x::savestate::servicePending(m_runtime);
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            running->resumeCompletionPc = 0u;
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        if (!m_pendingInvocations.empty() && running->invocations.empty())
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        try
        {
            // GS VSync callbacks and alarm handlers run from interrupt handlers on
            // hardware, so non-i syscalls inside them must not switch threads.
            m_insideInterrupt = false;
            if (!running->invocations.empty())
            {
                const GuestInvocationKind kind = running->invocations.back().kind;
                m_insideInterrupt = kind == GuestInvocationKind::Interrupt ||
                                    kind == GuestInvocationKind::GsCallback ||
                                    kind == GuestInvocationKind::Alarm;
            }
            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    m_checkpointPending.store(true, std::memory_order_release);
    m_eventCv.notify_all();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
    accountCycles(cycles);
    if (m_hostSyncCountdown-- == 0u)
    {
        m_hostSyncCountdown = kHostSyncCheckpointInterval;
        syncCyclesToHostTime();
    }

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

void EeScheduler::syncCyclesToHostTime() noexcept
{
    // Checkpoints charge a fixed, small cycle cost per guest loop iteration, so
    // a busy guest can fall far behind real time. EE timers and VSync are driven
    // by m_eeCycle; keep it from lagging behind the host clock so time-based
    // waits (e.g. polling GetTimerSystemTime) behave like hardware.
    // LOCAL PATCH (netplay C1): never in netplay mode - the game clock moves only by the game's own work and the fixed
    // idle steps (waitForNextEvent), so it reaches the same instruction at the same cycle on every PC.
    if (ps2x::deterministic())
        return;
    const auto now = std::chrono::steady_clock::now();
    if (m_hostSyncStart == std::chrono::steady_clock::time_point{})
    {
        m_hostSyncStart = now;
        m_hostSyncCycleBase = m_eeCycle;
        return;
    }

    const uint64_t elapsedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now - m_hostSyncStart).count());
    const uint64_t target = m_hostSyncCycleBase + microsecondsToEeCycles(elapsedUs);
    if (target <= m_eeCycle)
    {
        return;
    }

    const uint64_t behind = target - m_eeCycle;
    if (behind > EeScheduler::kEeClockHz)
    {
        // More than a second behind (debugger pause, host stall): rebase instead
        // of replaying the whole gap.
        m_hostSyncStart = now;
        m_hostSyncCycleBase = m_eeCycle;
        return;
    }
    // Pull the EE clock (timers, VSync deadlines) forward, and the IOP with it:
    // IOP sound modules pace SPU2 output by their cycle count, so an IOP that
    // only advances with checkpoint charges plays audio (and drives the movie
    // clocks that follow it) far slower than real time. An idle IOP skips to its
    // next wake-up, so this is cheap. PS2X_IOP_HOST_SYNC=0 restores EE-only sync.
    static const bool iopHostSync = []()
    {
        const char *value = std::getenv("PS2X_IOP_HOST_SYNC");
        return !(value && value[0] == '0');
    }();
    const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(behind, kVBlankPeriodCycles));
    if (iopHostSync)
    {
        accountCycles(step);
    }
    else
    {
        advanceEeClock(step);
    }
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    advanceEeClock(cycles);
    m_runtime.advanceIopEeCycles(std::max<uint32_t>(1u, cycles));
}

namespace
{
    struct GuestPoke
    {
        uint32_t address;
        uint32_t value;
        uint32_t size;
    };

    // PS2X_POKE=<addr>[.b|.h]=<value>[,...] (hex) writes each value to EE RAM on every
    // VSync, the way a CodeBreaker constant-write code does: 32 bits by default, 8 bits
    // with .b and 16 bits with .h.
    const std::vector<GuestPoke> &guestPokes()
    {
        static const std::vector<GuestPoke> s_pokes = []()
        {
            std::vector<GuestPoke> pokes;
            const char *env = std::getenv("PS2X_POKE");
            for (const char *cursor = env; cursor && *cursor;)
            {
                char *end = nullptr;
                const unsigned long address = std::strtoul(cursor, &end, 16);
                uint32_t size = 4u;
                if (end && end[0] == '.' && (end[1] == 'b' || end[1] == 'h'))
                {
                    size = end[1] == 'b' ? 1u : 2u;
                    end += 2;
                }
                if (!end || *end != '=')
                {
                    std::cerr << "[poke] ignoring malformed PS2X_POKE at '" << cursor << "'" << std::endl;
                    break;
                }
                const unsigned long value = std::strtoul(end + 1, &end, 16);
                pokes.push_back({static_cast<uint32_t>(address) & 0x1FFFFFFFu & ~(size - 1u),
                                 static_cast<uint32_t>(value), size});
                std::cerr << std::hex << "[poke] 0x" << pokes.back().address << " = 0x" << pokes.back().value
                          << std::dec << " (" << size * 8u << " bits) every VSync" << std::endl;
                cursor = (end && *end == ',') ? end + 1 : end;
            }
            return pokes;
        }();
        return s_pokes;
    }
}

void EeScheduler::dumpThreadsForDiagnostics() const
{
    for (const GuestPoke &poke : guestPokes())
    {
        if (m_rdram && poke.address <= PS2_RAM_SIZE - poke.size)
        {
            std::memcpy(m_rdram + poke.address, &poke.value, poke.size);
        }
    }
    // Cheat groups enabled in the settings menu (cheats/*.pnach).
    if (m_rdram)
    {
        const auto writes = ps2x::settings::activeFrameWrites();
        for (const ps2x::settings::FrameWrite &write : *writes)
        {
            if (write.address <= PS2_RAM_SIZE - write.size)
                std::memcpy(m_rdram + write.address, &write.value, write.size);
        }
    }

    // LOCAL PATCH: the F9 capture (ps2_runtime.cpp) also saves EE RAM and VU1 memory, at most 8 times per run and
    // not more than once every 2 seconds of game time (each EE RAM image is 32 MiB).
    {
        static long long s_lastCapture = -1;
        static long long s_lastCaptureTick = -1000;
        static int s_captures = 0;
        const long long cap = g_ps2CaptureTraceTick.load(std::memory_order_relaxed);
        if (cap >= 0 && cap != s_lastCapture && static_cast<long long>(m_vsyncTick) >= cap)
        {
            s_lastCapture = cap;
            if (s_captures < 8 && cap - s_lastCaptureTick >= 120)
            {
                ++s_captures;
                s_lastCaptureTick = cap;
                const std::string base = "captures/f9_t" + std::to_string(cap);
                m_runtime.memory().syncVif1();
                if (std::FILE *file = std::fopen((base + ".ee.bin").c_str(), "wb"))
                {
                    std::fwrite(m_runtime.memory().getRDRAM(), 1, PS2_RAM_SIZE, file);
                    std::fclose(file);
                }
                if (std::FILE *file = std::fopen((base + ".vu1.bin").c_str(), "wb"))
                {
                    std::fwrite(m_runtime.memory().getVU1Data(), 1, PS2_VU1_DATA_SIZE, file);
                    std::fclose(file);
                }
                if (std::FILE *file = std::fopen((base + ".vu1code.bin").c_str(), "wb"))
                {
                    std::fwrite(m_runtime.memory().getVU1Code(), 1, PS2_VU1_CODE_SIZE, file);
                    std::fclose(file);
                }
                std::cerr << "[F9] saved EE RAM + VU1 memory: " << base << ".*" << std::endl;
            }
        }
    }

    // PS2X_THREAD_DUMP=<n>: print every guest thread's state every n VSyncs.
    // PS2X_RDRAM_DUMP=<vsync>:<path> writes the 32 MiB of EE RAM at that VSync.
    static const char *rdramDump = std::getenv("PS2X_RDRAM_DUMP");
    if (rdramDump && *rdramDump)
    {
        char *pathStart = nullptr;
        const uint64_t dumpTick = std::strtoull(rdramDump, &pathStart, 10);
        if (pathStart && *pathStart == ':' && m_vsyncTick == dumpTick)
        {
            if (std::FILE *file = std::fopen(pathStart + 1, "wb"))
            {
                std::fwrite(m_runtime.memory().getRDRAM(), 1, PS2_RAM_SIZE, file);
                std::fclose(file);
                std::cerr << "[rdram-dump] vsync=" << m_vsyncTick << " -> " << (pathStart + 1) << std::endl;
            }
        }
    }

    // PS2X_VU1_DUMP=<vsync>:<path> writes VU1 data memory to <path> and VU1
    // micro memory to <path>.code at that VSync.
    static const char *vu1Dump = std::getenv("PS2X_VU1_DUMP");
    if (vu1Dump && *vu1Dump)
    {
        char *pathStart = nullptr;
        const uint64_t dumpTick = std::strtoull(vu1Dump, &pathStart, 10);
        if (pathStart && *pathStart == ':' && m_vsyncTick == dumpTick)
        {
            const std::string path = pathStart + 1;
            m_runtime.memory().syncVif1();
            if (std::FILE *file = std::fopen(path.c_str(), "wb"))
            {
                std::fwrite(m_runtime.memory().getVU1Data(), 1, PS2_VU1_DATA_SIZE, file);
                std::fclose(file);
            }
            if (std::FILE *file = std::fopen((path + ".code").c_str(), "wb"))
            {
                std::fwrite(m_runtime.memory().getVU1Code(), 1, PS2_VU1_CODE_SIZE, file);
                std::fclose(file);
            }
            std::cerr << "[vu1-dump] vsync=" << m_vsyncTick << " -> " << path << std::endl;
        }
    }

    static const uint64_t interval = []() -> uint64_t
    {
        const char *value = std::getenv("PS2X_THREAD_DUMP");
        return value ? std::strtoull(value, nullptr, 10) : 0u;
    }();
    if (interval == 0u || (m_vsyncTick % interval) != 0u)
    {
        return;
    }
    std::cerr << "[thread-dump] vsync=" << m_vsyncTick << std::endl;
    for (const auto &[threadId, thread] : m_threads)
    {
        R5900Context context = thread.activeContext();
        R5900Context *contextPtr = &context;
        std::cerr << "  id=" << threadId
                  << " status=" << static_cast<int>(thread.status)
                  << " wait=" << static_cast<int>(thread.wait.reason)
                  << " prio=" << thread.currentPriority
                  << std::hex << " entry=0x" << thread.entry
                  << " pc=0x" << context.pc
                  << " ra=0x" << GPR_U32(contextPtr, 31)
                  << std::dec << " invocations=" << thread.invocations.size() << std::endl;
        // the return addresses on its stack (code-range words), innermost first: who it is waiting for
        {
            const uint8_t *rdram = m_runtime.memory().getRDRAM();
            const uint32_t sp = GPR_U32(contextPtr, 29) & 0x01FFFFFCu;
            std::cerr << "    sp=0x" << std::hex << sp << " stack:";
            int shown = 0;
            for (uint32_t off = 0; off < 0x400u && shown < 14 && sp + off + 4u <= PS2_RAM_SIZE; off += 4u)
            {
                uint32_t word = 0;
                std::memcpy(&word, rdram + sp + off, 4u);
                if (word >= 0x100000u && word < 0x400000u && (word & 3u) == 0u)
                {
                    std::cerr << " 0x" << word;
                    ++shown;
                }
            }
            std::cerr << std::dec << std::endl;
        }
    }

    // PS2X_PEEK=<addr>[:<words>],...: print guest memory words with each dump.
    static const char *peek = std::getenv("PS2X_PEEK");
    if (peek && *peek)
    {
        const uint8_t *rdram = m_runtime.memory().getRDRAM();
        const char *cursor = peek;
        while (*cursor)
        {
            char *end = nullptr;
            const uint32_t address = static_cast<uint32_t>(std::strtoul(cursor, &end, 16));
            uint32_t words = 1u;
            if (end && *end == ':')
                words = static_cast<uint32_t>(std::strtoul(end + 1, &end, 10));
            std::fprintf(stderr, "  peek %08x:", address);
            for (uint32_t i = 0; i < words && i < 64u; ++i)
            {
                uint32_t value = 0u;
                const uint32_t offset = (address + i * 4u) & 0x01FFFFFCu;
                std::memcpy(&value, rdram + offset, sizeof(value));
                std::fprintf(stderr, " %08x", value);
            }
            std::fprintf(stderr, "\n");
            if (!end || *end != ',')
                break;
            cursor = end + 1;
        }
    }
}

void EeScheduler::advanceEeClock(uint32_t cycles) noexcept
{
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    // EE kernel priorities are 0..127 (0 is highest); 1..126 is the IOP range.
    if (params.priority < 0 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    // A thread cannot wake itself, but iWakeupThread from an interrupt handler
    // may target the thread it interrupted: the wakeup is counted, so its next
    // SleepThread returns at once (CRI middleware wakes its decode threads from
    // the VSync handler and would otherwise sleep forever on that race).
    if (id == 0 || (id == m_currentThreadId && !interruptSafe))
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

// LOCAL FIX: the GS FINISH command only sets CSR.FINISH here. Games that register an INTC GS (cause 0)
// handler and unmask FINISH in GS_IMR (Shinobi: HySystemBeginFrame waits for it before sending the next
// frame, otherwise it drops every frame after the first) never saw the interrupt. Raise it once per
// FINISH flag: when CSR.FINISH is set and IMR.FINISHMSK (bit 9) is clear. Polled on the vblank events.
// LOCAL PATCH (netplay perf, 2026-12-04): in netplay mode the FINISH interrupt for the drawing queued by a vblank comes a
// fixed time after it (NetFinishPoll), not at the vblank itself after waiting for all of that drawing: the wait took
// ~8 ms a frame (both players' views are drawn) and held the game at ~50 fps. The time is game cycles, so it is the same
// point on every PC. PS2X_NET_FINISH_LAG_US (default 0 = the old wait at the vblank; 8000 = the early FINISH).
// (2026-12-05) OFF by default: with it the game ran ahead of its own drawing - boot logos all drawn at once in the wrong
// colours and stage scenery missing (netplay mode only). Do not turn back on without a picture check.
static uint32_t netFinishLagUs()
{
    static const uint32_t s_us = []() {
        const char *e = std::getenv("PS2X_NET_FINISH_LAG_US");
        const long us = e ? std::atol(e) : 0;
        return static_cast<uint32_t>(us < 0 ? 0 : us > 16000 ? 16000 : us);
    }();
    return s_us;
}
extern std::atomic<uint32_t> g_ps2GsFinishEventsOther, g_ps2GsSignalEventsOther, g_ps2NetCsrBits; // ps2_memory.cpp
// (ps2_memory.cpp) CSR's SIGNAL / FINISH bits come from the fixed points too, so reading CSR need not wait for the drawing
bool ps2xNetCsrShadow() { return ps2x::deterministic() && netFinishLagUs() != 0u; }

// LOCAL PATCH (online speed, 2026-12-05, two-PC test: player 2's PC at ~37 fps). In a two-view frame pass A's StartDraw
// sends pass B's lists (player 2's view) right after the vblank starts, and the vblank END then waited for all of them:
// player 2's PC drew its own whole view with the game stopped (6-8 ms a frame); player 1's PC skips that view (not shown
// there), so it never waited. Traced (PS2X_NET_FINISH_TRACE=1): vblank start +0.1 ms game time pass A sends them, +0.5 ms
// vblank end, +2.6 ms pass B's StartDraw, whose HySystemBeginFrame needs their FINISH. Now ps2_coop.cpp arms
// g_ps2xNetDeferPending / g_ps2xNetDeferQ (job count with those lists) when pass A sends them; the vblank end does not
// wait for them; ps2xNetP2FinishNow() at the end of pass A (ps2xSplitLoopAgain: a fixed point of the game, the same on
// both PCs) waits for jobs 1..Q and raises their FINISH - before pass B needs it, after a whole pass of overlap. If pass B
// never comes, the next vblank start waits for everything as before. PS2X_NET_P2_FINISH=0: off (the old full wait).
extern uint64_t g_ps2xNetDeferQ;        // ps2_coop.cpp (netstate)
extern uint32_t g_ps2xNetDeferPending; // ps2_coop.cpp (netstate)
extern std::atomic<uint32_t> g_ps2GsFinishEventsVif1;
static EeScheduler *s_netSched = nullptr;
static bool s_pollAtVblankStart = false;
bool ps2xNetP2FinishOn()
{
    static const bool s_on = []() { const char *e = std::getenv("PS2X_NET_P2_FINISH"); return !(e && e[0] == '0'); }();
    return s_on && ps2x::deterministic() && netFinishLagUs() == 0u;
}
// (debug, PS2X_NET_FINISH_TRACE=1) frames 3600..3610 of the run: what happens in which order (game cycles, job counts)
void ps2xNetFinishTrace(const char *what, uint64_t a, uint64_t b)
{
    static const auto t0 = std::chrono::steady_clock::now();
    if (!s_netSched)
        return;
    const uint64_t tick = s_netSched->currentVSyncTick();
    if (tick < 3600u || tick > 3610u)
        return;
    std::fprintf(stderr, "[net-trace] %8.3f ms  tick %llu  cycle %llu  %s  (%llu, %llu)\n",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                 static_cast<unsigned long long>(tick), static_cast<unsigned long long>(s_netSched->eeCycleNow()), what,
                 static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
}
void ps2xNetP2FinishNow()
{
    if (g_ps2xNetDeferPending == 0u || !s_netSched)
        return;
    static const bool s_trace = std::getenv("PS2X_NET_FINISH_TRACE") != nullptr;
    if (s_trace)
        ps2xNetFinishTrace("end of pass A: player 2's FINISH (waits for jobs to Q)", g_ps2xNetDeferQ, 0u);
    s_netSched->netDeliverFinishUpTo(g_ps2xNetDeferQ);
    g_ps2xNetDeferPending = 0u;
    if (s_trace)
        ps2xNetFinishTrace("end of pass A: done", g_ps2xNetDeferQ, 0u);
    static int s_logged = 0;
    if (s_logged < 1)
    {
        ++s_logged;
        std::fprintf(stderr, "[net-finish] player 2's drawing: FINISH at the end of pass A (not the vblank end)\n");
    }
}
void EeScheduler::netDeliverFinishUpTo(uint64_t queued)
{
    const uint64_t at = m_runtime.memory().vif1FinishCountAtPacked(queued);
    const uint32_t events = static_cast<uint32_t>(at) + g_ps2GsFinishEventsOther.load(std::memory_order_relaxed);
    if (static_cast<int32_t>(events - m_gsFinishSeen) > 0) // only ever forwards (never a count from before)
        deliverGsFinishIrq(events);
}

void EeScheduler::pollGsFinishIrq()
{
    GSRegisters &gs = m_runtime.memory().gs();
    // LOCAL PATCH (netplay T3, 2026-12-03): in netplay mode every FINISH the game has sent so far is counted here, not
    // only the ones the VIF1 / GS thread happened to reach yet (found: _hyIntcGsHandler / HySystemBeginFrame wrote
    // different counters run to run). This poll runs at fixed points (vblank start / end), so the interrupt does too.
    if (ps2x::deterministic())
    {
        if (netFinishLagUs() != 0u)
            return; // NetFinishPoll
        s_netSched = this;
        const bool atStart = s_pollAtVblankStart;
        s_pollAtVblankStart = false;
        if (g_ps2xNetDeferPending != 0u && !atStart)
            return; // vblank end: player 2's lists are still drawing; their FINISH comes at the end of pass A
        g_ps2xNetDeferPending = 0u; // (vblank start with them still pending: no pass B came - wait for all, as before)
        static const bool s_trace = std::getenv("PS2X_NET_FINISH_TRACE") != nullptr;
        if (s_trace)
            ps2xNetFinishTrace(atStart ? "vblank start: waits for all drawing" : "vblank end: waits for all drawing",
                               m_runtime.memory().vif1QueuedCount(), 0u);
        m_runtime.memory().syncVif1();
        if (s_trace)
            ps2xNetFinishTrace("  done", m_runtime.memory().vif1QueuedCount(), 0u);
        (void)gs;
        deliverGsFinishIrq(g_ps2GsFinishEventsVif1.load(std::memory_order_relaxed) +
                           g_ps2GsFinishEventsOther.load(std::memory_order_relaxed));
        return;
    }
    (void)gs;
    deliverGsFinishIrq(g_ps2GsFinishEvents.load(std::memory_order_relaxed));
}

void EeScheduler::deliverGsFinishIrq(uint32_t events)
{
    GSRegisters &gs = m_runtime.memory().gs();
    static const bool dbg = std::getenv("PS2X_DMA_DEBUG") != nullptr;
    static uint32_t polls = 0u, shown = 0u;
    ++polls;
    if (events == m_gsFinishSeen)
    {
        if (dbg && (polls % 600u) == 0u && shown < 40u)
        {
            ++shown;
            std::fprintf(stderr, "[finishirq] poll #%u: no new FINISH (total=%u) imr=%llx csr=%llx intcMask=%x\n", polls,
                         events, static_cast<unsigned long long>(gs.imr),
                         static_cast<unsigned long long>(gs.csr.load()), m_enabledIntcMask);
        }
        return;
    }
    m_gsFinishSeen = events;
    if (dbg && shown < 40u)
    {
        ++shown;
        std::fprintf(stderr, "[finishirq] poll #%u: FINISH total=%u imr=%llx csr=%llx intcMask=%x -> %s\n", polls, events,
                     static_cast<unsigned long long>(gs.imr), static_cast<unsigned long long>(gs.csr.load()),
                     m_enabledIntcMask, (gs.imr & 0x200u) == 0u ? "dispatch" : "MASKED");
    }
    if ((gs.imr & 0x200u) == 0u) // IMR.FINISHMSK clear: the game wants the interrupt
        dispatchIrq(false, 0u);
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

void EeScheduler::setPaused(bool paused) noexcept
{
    m_pauseRequested.store(paused, std::memory_order_release);
    if (!paused)
        m_eventCv.notify_all();
}

bool EeScheduler::paused() const noexcept
{
    return m_pauseRequested.load(std::memory_order_acquire);
}

// LOCAL PATCH: called on the game thread at the start of a vblank while a pause is requested. Waits, then moves every pending
// deadline and the host-time sync on by the time spent paused (so the game neither fast-forwards nor replays vblanks).
std::chrono::steady_clock::duration EeScheduler::waitWhilePaused()
{
    const auto start = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[pause] game paused\n");
    while (m_pauseRequested.load(std::memory_order_acquire) && !m_stopRequested.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    const auto now = std::chrono::steady_clock::now();
    const auto paused = now - start;
    {
        std::lock_guard lock(m_eventMutex);
        for (ScheduledEvent &item : m_deadlines)
            item.hostDeadline += paused;
        updateNextDeadline();
    }
    m_hostSyncStart = now;
    m_hostSyncCycleBase = m_eeCycle;
    std::fprintf(stderr, "[pause] resumed after %.1f s\n", std::chrono::duration<double>(paused).count());
    return paused;
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

[[noreturn]] void EeScheduler::waitVSyncResume(uint64_t afterTick, int fixedResult, uint32_t resumePc)
{
    EeWaitState wait{EeWaitReason::VSync, EeVSyncWait{afterTick, fixedResult},
                     [resumePc](R5900Context &context) { context.pc = resumePc; }};
    wait.resumePc = resumePc;
    blockCurrent(std::move(wait));
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.resumeCompletionPc = 0u;
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    {
        int objectId = 0;
        if (wait.reason == EeWaitReason::Semaphore)
            objectId = std::get<EeSemaphoreWait>(wait.payload).id;
        else if (wait.reason == EeWaitReason::EventFlag)
            objectId = std::get<EeEventFlagWait>(wait.payload).id;
        blockNoteStart(self->id, static_cast<int>(wait.reason), objectId, self->entry);
    }
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    blockNoteEnd(item.id);
    auto completion = std::move(item.wait.completion);
    const uint32_t completionPc = item.wait.resumePc;
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    item.resumeCompletionPc = item.resumeCompletion ? completionPc : 0u;
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void ps2xNetIoNote(uint32_t address, uint64_t value); // ps2_netplay_hash.cpp

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            ps2xNetIoNote(0xF0000000u | timer, m_eeCycle); // PS2X_NET_IOTRACE: the cycle each timer interrupt lands at
            dispatchIrq(false, 9u + timer);
        }
    }
    std::deque<EeEvent> pending;
    {
        std::lock_guard lock(m_eventMutex);
        pending.swap(m_events);
    }
    for (const EeEvent &event : pending)
    {
        // PS2X_NET_IOTRACE: events from other threads, and the cycle they are taken at
        ps2xNetIoNote(0xE0000000u | (static_cast<uint32_t>(event.type) << 16) | (event.id & 0xFFFFu), m_eeCycle);
        processEvent(event);
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            // LOCAL PATCH (netplay pacing, 2026-12-05): in netplay mode only the vblanks pace the game against real
            // time. Other events' host deadlines were set from the clock when they were scheduled (timers, alarms):
            // waiting for them held a vblank back ~16 ms twice every ~0.6 s (33 ms frames, 1% low 26 fps, the game
            // itself 9 ms). Which events go in the batch is still decided by cycle only (C2), so nothing changes in the
            // game. PS2X_NET_PACE_ALL=1: the old rule.
            static const bool s_paceAll = [] { const char *e = std::getenv("PS2X_NET_PACE_ALL"); return e && e[0] == '1'; }();
            for (const ScheduledEvent &item : m_deadlines)
            {
                // LOCAL PATCH (netplay C2): in netplay mode wait for the LATEST host deadline of everything due by cycle,
                // then take all of it as one batch (sorted by cycle below). Taking only the host-due ones let real time
                // decide which events went in which batch - their order then differed from PC to PC.
                if (item.deadlineCycle > m_eeCycle)
                    continue;
                auto host = item.hostDeadline;
                if (ps2x::deterministic() && !s_paceAll && item.event.type != EeEventType::VBlankStart &&
                    item.event.type != EeEventType::VBlankEnd)
                    host = now; // (due by cycle: taken now, paces nothing)
                const bool later = ps2x::deterministic() ? host > pacingDeadline : host < pacingDeadline;
                if (pacingDeadline == std::chrono::steady_clock::time_point{} || later)
                    pacingDeadline = host;
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                SleepAccount sleeping;
                // LOCAL PATCH (netplay C1): in netplay mode only a stop interrupts this wait. An event from another
                // thread used to end it early and let the game run on past the deadline's cycle - how far depended on
                // this PC.
                const auto wake = [this]() { return (!ps2x::deterministic() && !m_events.empty()) || m_stopRequested.load(std::memory_order_acquire); };
                const auto coarse = pacingDeadline - vblankSpin();
                if (now < coarse)
                    m_eventCv.wait_until(lock, coarse, wake);
                // The last stretch: short yields, still waking for any new event.
                while (!wake() && std::chrono::steady_clock::now() < pacingDeadline)
                {
                    lock.unlock();
                    std::this_thread::yield();
                    lock.lock();
                }
                if (wake())
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       (ps2x::deterministic() || item.hostDeadline <= pacedNow); });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                if (m_pauseRequested.load(std::memory_order_acquire))
                {
                    const auto pausedFor = waitWhilePaused();
                    for (ScheduledEvent &item : due)
                        item.hostDeadline += pausedFor; // this vblank and any due with it
                }
                // LOCAL PATCH (netplay lockstep pacing, 2026-12-04): the PC running ahead of the other moves its 60 Hz
                // beat later by a little (net/ps2_lockstep.cpp). Host deadlines only: the game's cycles are untouched.
                {
                    extern std::atomic<int64_t> g_ps2xLockstepShiftNs;
                    const int64_t shift = g_ps2xLockstepShiftNs.exchange(0, std::memory_order_relaxed);
                    if (shift > 0)
                    {
                        const auto by = std::chrono::nanoseconds(shift);
                        for (ScheduledEvent &item : due)
                            item.hostDeadline += by;
                        std::lock_guard lock(m_eventMutex);
                        for (ScheduledEvent &item : m_deadlines)
                            item.hostDeadline += by;
                        updateNextDeadline();
                    }
                }
                if (ps2x::deterministic())
                {
                    s_netPaceCycle = scheduled.deadlineCycle;
                    s_netPaceHost = scheduled.hostDeadline;
                }
                const auto lateNow = std::chrono::steady_clock::now();
                const uint64_t late = lateNow > scheduled.hostDeadline
                                          ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                      lateNow - scheduled.hostDeadline)
                                                                      .count())
                                          : 0u;
                g_ps2VblankLateNs.fetch_add(late, std::memory_order_relaxed);
                g_ps2VblankCount.fetch_add(1u, std::memory_order_relaxed);
                uint64_t seenMax = g_ps2VblankLateMaxNs.load(std::memory_order_relaxed);
                while (late > seenMax && !g_ps2VblankLateMaxNs.compare_exchange_weak(seenMax, late, std::memory_order_relaxed))
                {
                }
                if (g_ps2SwapArmed.exchange(false, std::memory_order_relaxed))
                {
                    g_ps2FirstVblankNs.store(steadyNs(), std::memory_order_relaxed);
                    g_ps2FirstVblankSleepNs.store(g_ps2EeSleepNs.load(std::memory_order_relaxed), std::memory_order_relaxed);
                }
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              scheduled.hostDeadline + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                scheduleEvent(scheduled.deadlineCycle + kVBlankPeriodCycles,
                              scheduled.hostDeadline + kVBlankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
                if (ps2x::deterministic() && netFinishLagUs() != 0u)
                {
                    const uint32_t us = netFinishLagUs();
                    scheduleEvent(scheduled.deadlineCycle + static_cast<uint64_t>(us) * kEeClockHz / 1000000u,
                                  scheduled.hostDeadline + std::chrono::microseconds(us),
                                  EeEvent{EeEventType::NetFinishPoll, 0, m_runtime.memory().vif1QueuedCount()});
                }
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        // LOCAL PATCH: the guest is stopped here, so everything it submitted this frame is already in the VIF1 queue and
        // nothing of the next frame is. Drain it and snapshot the finished frame, in submission order, before the
        // game starts overdrawing its single display buffer.
        if (!ps2xEnvOn_PS2X_NO_VSYNC_SNAPSHOT())
        {
            // The snapshot is queued behind the frame's transfers on the VIF1 thread, so the game does not wait for
            // them. PS2X_VSYNC_SNAPSHOT_SYNC=1 restores the old behaviour (the game waits for the drain).
            static const bool blocking = std::getenv("PS2X_VSYNC_SNAPSHOT_SYNC") != nullptr;
            if (blocking)
            {
                m_runtime.memory().syncVif1();
                m_runtime.gs().presentAtFrameEnd();
            }
            else if (ps2x::pgs::active() && !std::getenv("PS2X_PCSX2_WINDOW_SNAPSHOT"))
            {
                // LOCAL PATCH (PCSX2 renderer): the picture of this frame is taken HERE, at the emulated vblank, by a marker that
                // runs on the VIF1 thread after every draw the game submitted so far and before any of the next frame's
                // (the display registers are read when the marker runs, after the swap writes queued before it). Until now the
                // window thread asked for it at whatever moment it happened to look: pictures sometimes missed the last draws
                // of a frame (a repeat) or included the next frame's. The software renderer has always done it this way
                // and shows 59.8 distinct frames a second; the PCSX2 path showed ~50 with ~10 repeats.
                // PS2X_PCSX2_WINDOW_SNAPSHOT=1 = the old way.
                m_runtime.gs().setVblankDriven(true);
                m_runtime.memory().queueVif1Marker([]() { ps2x::pgs::vsync(); });
            }
            else
                m_runtime.memory().queueVif1Marker(m_runtime.gs().prepareFrameEndPresent());
        }
        ++m_vsyncTick;
        {
            extern void ps2xNetHashFrame(PS2Runtime & runtime, uint64_t tick); // net/ps2_netplay_hash.cpp (netplay phase 1)
            ps2xNetHashFrame(m_runtime, m_vsyncTick);
            extern void ps2xCriRnaVblank(); // ps2_cri_rna.cpp (netplay S1: the game's ADX clock ticks per frame)
            if (ps2x::deterministic())
                ps2xCriRnaVblank();
        }
        dumpThreadsForDiagnostics();
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        {
            // LOCAL PATCH: an aspect ratio changed in the F1 menu widens the camera now (see ps2_runtime.cpp).
            extern void ps2xWidescreenVsync(PS2Runtime &runtime);
            ps2xWidescreenVsync(m_runtime);
            extern void ps2xHapticTraceVsync(uint64_t tick);
            ps2xHapticTraceVsync(m_vsyncTick);
            // LOCAL PATCH (achievements): Recomp Achievements' memory rules, once a vsync (ps2_achievements.cpp)
            extern void ps2xAchievementsVsync(PS2Runtime &runtime);
            ps2xAchievementsVsync(m_runtime);
        }
        s_pollAtVblankStart = true; // (player 2's late FINISH) this poll is the vblank start's
        pollGsFinishIrq();
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::NetFinishPoll:
    {
        const uint64_t at = m_runtime.memory().vif1FinishCountAtPacked(event.value);
        const uint32_t finish = static_cast<uint32_t>(at) + g_ps2GsFinishEventsOther.load(std::memory_order_relaxed);
        const uint32_t signal = static_cast<uint32_t>(at >> 32) + g_ps2GsSignalEventsOther.load(std::memory_order_relaxed);
        extern uint32_t g_ps2NetSignalSeen; // ps2_memory.cpp (carried with netplay states)
        if (signal != g_ps2NetSignalSeen)
        {
            g_ps2NetSignalSeen = signal;
            g_ps2NetCsrBits.fetch_or(0x1u, std::memory_order_relaxed);
        }
        if (finish != m_gsFinishSeen)
            g_ps2NetCsrBits.fetch_or(0x2u, std::memory_order_relaxed);
        deliverGsFinishIrq(finish);
        break;
    }
    case EeEventType::VBlankEnd:
        pollGsFinishIrq();
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        // The VIF1 thread (PS2X_VIF1_THREAD) finished its queue: complete the transfers.
        m_runtime.memory().pollVif1();
        m_runtime.drainCompletedDmacHandlers(m_rdram);
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    {
        std::lock_guard early(m_eventMutex);
        if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
        {
            return;
        }
    }
    // LOCAL PATCH (frame pacing): nothing to run, so this is where the IOP work left over from the busy part of the
    // frame is done (see PS2Runtime::iopIdlePoint). It may raise an event, which the check below then returns for.
    m_runtime.iopIdlePoint();
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        SleepAccount sleeping;
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    bool deadlineIsTimer = false; // an EE timer interrupt: no precise (active) wait for these, they can be frequent
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        // LOCAL PATCH (netplay C1): in netplay mode the nearer deadline is the one with the smaller CYCLE, not the
        // earlier host time (that comparison depended on when this PC got here, and the idle step size follows it).
        const bool timerFirst = ps2x::deterministic()
                                    ? (m_deadlines.empty() || m_eeCycle + timerCycles < deadlineCycle)
                                    : timerHostDeadline < hostDeadline;
        if (timerFirst)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
            deadlineIsTimer = true;
        }
    }

    // LOCAL PATCH (netplay C1, 2026-12-03): in netplay mode the idle game clock moves in FIXED steps (0.5 ms of EE cycles,
    // stopping one short of the deadline), never by how much real time a sleep took; real time only paces the steps (each
    // step waits until the host time its cycle position stands for). Only a stop request wakes the wait: other threads'
    // events are picked up at the next step, a fixed point (T1 makes their arrival fixed too).
    if (ps2x::deterministic() && hostDeadline != std::chrono::steady_clock::time_point::max() && deadlineCycle > m_eeCycle)
    {
        constexpr uint64_t kStep = kEeClockHz / 2000u; // 0.5 ms
        hostDeadline = netPaceHost(deadlineCycle, hostDeadline);
        const uint64_t toDeadline = deadlineCycle - m_eeCycle;
        const uint64_t step = toDeadline > 1u ? std::min<uint64_t>(kStep, toDeadline - 1u) : toDeadline;
        const auto paceUntil = hostDeadline - eeCyclesToHostDuration(static_cast<uint32_t>(std::min<uint64_t>(toDeadline - step, 0xFFFFFFFFull)));
        {
            SleepAccount sleeping;
            m_eventCv.wait_until(lock, paceUntil, [this]() { return m_stopRequested.load(std::memory_order_acquire); });
        }
        lock.unlock();
        extern thread_local bool g_ps2xIopIdleStep; // (ps2xIOP iop_emulator.cpp, stats only)
        g_ps2xIopIdleStep = true;
        accountCycles(static_cast<uint32_t>(step));
        g_ps2xIopIdleStep = false;
        m_checkpointPending.store(true, std::memory_order_release);
        return;
    }

    // LOCAL PATCH: keep the IOP running while every guest thread waits. The IOP runs inline on this thread, so a single
    // sleep to the next deadline (usually the next vblank, up to 16.7 ms away) froze it: anything a guest thread waits for
    // that the IOP produces (a no-wait RPC reply, streamed file data, a sound buffer) could only arrive at that deadline,
    // costing the game a whole frame while the machine sat idle. Sleep in slices instead, and after each one advance the EE
    // clock and the IOP by the share of the way to the deadline that really passed (stopping short of the deadline itself,
    // which the normal path below still handles). PS2X_IDLE_SLICE_US=<n> sets the slice (default 500), 0 restores one wait.
    static const auto s_idleSlice = []()
    {
        const char *value = std::getenv("PS2X_IDLE_SLICE_US");
        const int us = value ? std::atoi(value) : 500;
        return std::chrono::microseconds(us < 0 ? 0 : us);
    }();
    {
        const auto sliceStart = std::chrono::steady_clock::now();
        // Slices stop a spin-length short of the deadline, so a late-waking slice cannot overshoot it.
        if (s_idleSlice.count() > 0 && hostDeadline > sliceStart + s_idleSlice + (deadlineIsTimer ? std::chrono::microseconds(0) : vblankSpin()) &&
            deadlineCycle > m_eeCycle + 1u)
        {
            const auto sliceEnd = sliceStart + s_idleSlice;
            bool woken = false;
            {
                SleepAccount sleeping;
                woken = m_eventCv.wait_until(lock, sliceEnd, [this]()
                                             { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
            }
            if (woken)
                return;
            const auto now = std::chrono::steady_clock::now();
            const double share = std::clamp(std::chrono::duration<double>(now - sliceStart).count() /
                                                std::chrono::duration<double>(hostDeadline - sliceStart).count(),
                                            0.0, 1.0);
            const uint64_t toDeadline = deadlineCycle - m_eeCycle;
            uint64_t cycles = static_cast<uint64_t>(static_cast<double>(toDeadline) * share);
            cycles = std::min(cycles, toDeadline - 1u);
            lock.unlock();
            while (cycles > 0u)
            {
                const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(cycles, std::numeric_limits<uint32_t>::max()));
                accountCycles(step);
                cycles -= step;
            }
            // Back to the run loop, which looks at whatever the IOP raised and waits again if nothing is ready.
            m_checkpointPending.store(true, std::memory_order_release);
            return;
        }
    }

    bool signaled = false;
    {
        SleepAccount sleeping;
        const auto wake = [this]() { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); };
        const auto coarse = deadlineIsTimer ? hostDeadline : hostDeadline - vblankSpin();
        if (hostDeadline == std::chrono::steady_clock::time_point::max() || std::chrono::steady_clock::now() < coarse)
            signaled = m_eventCv.wait_until(lock, hostDeadline == std::chrono::steady_clock::time_point::max() ? hostDeadline : coarse, wake);
        // The last stretch to the deadline: short yields (see vblankSpin), still waking for any new event.
        while (!signaled && !deadlineIsTimer && hostDeadline != std::chrono::steady_clock::time_point::max() &&
               std::chrono::steady_clock::now() < hostDeadline)
        {
            lock.unlock();
            std::this_thread::yield();
            lock.lock();
            signaled = wake();
        }
        signaled = signaled || wake();
    }
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}

// ---- LOCAL PATCH (save states, GitHub #16) ------------------------------------------------------------------------
// Everything the EE kernel keeps outside guest memory. Written at the top of run() (no guest code on the host stack),
// so a thread is fully described by its context: generated code resumes from context.pc.
namespace
{
    static_assert(std::is_trivially_copyable_v<R5900Context>, "R5900Context must be plain data for save states");
    static_assert(std::is_trivially_copyable_v<EeAlarm>);
    static_assert(std::is_trivially_copyable_v<EeIrqHandler>);
    static_assert(std::is_trivially_copyable_v<EeEvent>);

    int64_t untilNs(std::chrono::steady_clock::time_point when, std::chrono::steady_clock::time_point now)
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(when - now).count();
    }
    std::chrono::steady_clock::time_point fromNs(int64_t ns, std::chrono::steady_clock::time_point now)
    {
        return now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(ns));
    }

    void writeWait(ps2x::savestate::Writer &out, const EeWaitState &wait)
    {
        out.pod(static_cast<uint8_t>(wait.reason));
        out.u32(static_cast<uint32_t>(wait.payload.index()));
        if (const auto *s = std::get_if<EeSemaphoreWait>(&wait.payload))
            out.pod(*s);
        else if (const auto *e = std::get_if<EeEventFlagWait>(&wait.payload))
            out.pod(*e);
        else if (const auto *v = std::get_if<EeVSyncWait>(&wait.payload))
            out.pod(*v);
        else if (const auto *x = std::get_if<EeExternalWait>(&wait.payload))
            out.pod(*x);
        out.u32(wait.resumePc);
    }

    std::function<void(R5900Context &)> resumeAt(uint32_t pc)
    {
        if (pc == 0u)
            return {};
        return [pc](R5900Context &context) { context.pc = pc; };
    }

    EeWaitState readWait(ps2x::savestate::Reader &in)
    {
        EeWaitState wait;
        wait.reason = static_cast<EeWaitReason>(in.pod<uint8_t>());
        switch (in.u32())
        {
        case 1: wait.payload = in.pod<EeSemaphoreWait>(); break;
        case 2: wait.payload = in.pod<EeEventFlagWait>(); break;
        case 3: wait.payload = in.pod<EeVSyncWait>(); break;
        case 4: wait.payload = in.pod<EeExternalWait>(); break;
        default: wait.payload = std::monostate{}; break;
        }
        wait.resumePc = in.u32();
        wait.completion = resumeAt(wait.resumePc);
        return wait;
    }
}

bool EeScheduler::saveStateClean(std::string &why) const
{
    if (!m_pendingInvocations.empty())
    {
        why = "an interrupt or callback is queued";
        return false;
    }
    for (const auto &[id, t] : m_threads)
    {
        if (!t.invocations.empty())
        {
            why = "thread " + std::to_string(id) + " is inside an interrupt or callback";
            return false;
        }
        if (t.resumeCompletion && t.resumeCompletionPc == 0u)
        {
            why = "thread " + std::to_string(id) + " is finishing a system call";
            return false;
        }
        if (t.wait.completion && t.wait.resumePc == 0u)
        {
            why = "thread " + std::to_string(id) + " waits on a stream or movie";
            return false;
        }
    }
    return true;
}

void EeScheduler::saveState(ps2x::savestate::Writer &out) const
{
    // (netplay resync debugging) PS2X_SAVESTATE_TRACE=1: each thread's pc / v0 / sp and the current one
    if (const char *e = std::getenv("PS2X_SAVESTATE_TRACE"); e && e[0] == '1')
    {
        std::fprintf(stderr, "[sstrace] %s tick %llu current %d\n", "save", static_cast<unsigned long long>(m_vsyncTick), static_cast<int>(m_currentThreadId));
        for (const auto &[id, t] : m_threads)
            std::fprintf(stderr, "[sstrace]   thread %d status %d pc %08x v0 %08x sp %08x inv %zu\n", static_cast<int>(id), static_cast<int>(t.status),
                         t.activeContext().pc, getRegU32(&t.activeContext(), 2), getRegU32(&t.activeContext(), 29), t.invocations.size());
    }
    const auto now = std::chrono::steady_clock::now();
    out.section("ee-scheduler");
    out.u32(static_cast<uint32_t>(m_threads.size()));
    for (const auto &[id, t] : m_threads)
    {
        out.pod(t.id);
        out.pod(t.context);
        out.u32(t.entry); out.u32(t.stack); out.u32(t.stackSize); out.u32(t.gp);
        out.u32(t.attr); out.u32(t.option); out.u32(t.arg);
        out.pod(t.initialPriority); out.pod(t.currentPriority);
        out.pod(static_cast<uint8_t>(t.status));
        out.pod(t.suspendCount); out.u32(t.wakeupCount);
        out.pod(t.ownsStack); out.u32(t.tlsBase);
        writeWait(out, t.wait);
        out.u32(t.resumeCompletion ? t.resumeCompletionPc : 0u);
    }
    for (const auto &queue : m_readyQueues)
        out.podDeque(queue);
    out.u32(static_cast<uint32_t>(m_semaphores.size()));
    for (const auto &[id, s] : m_semaphores)
    {
        out.pod(s.id); out.pod(s.count); out.pod(s.maxCount); out.pod(s.initCount);
        out.u32(s.attr); out.u32(s.option);
        out.podDeque(s.waiters);
    }
    out.u32(static_cast<uint32_t>(m_eventFlags.size()));
    for (const auto &[id, f] : m_eventFlags)
    {
        out.pod(f.id); out.u32(f.attr); out.u32(f.option); out.u32(f.initBits); out.u32(f.bits);
        out.podDeque(f.waiters);
    }
    auto writeMap = [&out](const auto &map) {
        out.u32(static_cast<uint32_t>(map.size()));
        for (const auto &[id, v] : map)
            out.pod(v);
    };
    writeMap(m_alarms);
    writeMap(m_intcHandlers);
    writeMap(m_dmacHandlers);
    const int counters[] = {m_nextThreadId, m_nextInvocationThreadId, m_nextSemaphoreId, m_nextEventFlagId,
                            m_nextAlarmId, m_nextIntcHandlerId, m_nextDmacHandlerId, m_intcHeadOrder, m_intcTailOrder,
                            m_dmacHeadOrder, m_dmacTailOrder, m_currentThreadId};
    out.pod(counters);
    out.u32(m_enabledIntcMask); out.u32(m_enabledDmacMask);
    out.pod(m_rescheduleRequested); out.pod(m_timeSliceExpired);
    out.u32(m_pendingEeTimerInterrupts);
    out.u64(m_eeCycle); out.u64(m_sliceEndCycle);
    out.pod(untilNs(m_hostSyncStart, now));
    out.u64(m_hostSyncCycleBase); out.u32(m_hostSyncCountdown);
    {
        std::lock_guard lock(m_eventMutex);
        out.podDeque(m_events);
        out.u32(static_cast<uint32_t>(m_deadlines.size()));
        for (const ScheduledEvent &d : m_deadlines)
        {
            out.u64(d.deadlineCycle);
            out.pod(untilNs(d.hostDeadline, now));
            out.pod(d.event);
            out.u64(d.sequence);
        }
    }
    out.u64(m_eventSequence); out.u64(m_invocationSequence); out.u64(m_vsyncTick);
    out.u32(m_vsyncFlagAddress); out.u32(m_vsyncTickAddress);
    out.u32(m_gsVSyncCallback); out.u32(m_gsVSyncCallbackGp); out.u32(m_gsVSyncCallbackSp);
    out.u32(m_gsFinishSeen);
    out.u32(static_cast<uint32_t>(m_invocationStackTops.size()));
    for (const auto &[k, v] : m_invocationStackTops)
    {
        out.u64(k);
        out.u32(v);
    }
}

extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId();
bool EeScheduler::loadState(ps2x::savestate::Reader &in)
{
    assertExecutor();
    // (netplay resync debugging) PS2X_SAVESTATE_TRACE=1: each thread's pc / v0 / sp and the current one
    if (const char *e = std::getenv("PS2X_SAVESTATE_TRACE"); e && e[0] == '1')
    {
        std::fprintf(stderr, "[sstrace] %s tick %llu current %d\n", "before load", static_cast<unsigned long long>(m_vsyncTick), static_cast<int>(m_currentThreadId));
        for (const auto &[id, t] : m_threads)
            std::fprintf(stderr, "[sstrace]   thread %d status %d pc %08x v0 %08x sp %08x inv %zu\n", static_cast<int>(id), static_cast<int>(t.status),
                         t.activeContext().pc, getRegU32(&t.activeContext(), 2), getRegU32(&t.activeContext(), 29), t.invocations.size());
    }
    const auto now = std::chrono::steady_clock::now();
    if (!in.section("ee-scheduler"))
        return false;
    std::unordered_map<int, GuestThread> threads;
    const uint32_t threadCount = in.u32();
    for (uint32_t i = 0; i < threadCount && !in.failed(); ++i)
    {
        GuestThread t;
        in.pod(t.id);
        in.pod(t.context);
        t.entry = in.u32(); t.stack = in.u32(); t.stackSize = in.u32(); t.gp = in.u32();
        t.attr = in.u32(); t.option = in.u32(); t.arg = in.u32();
        in.pod(t.initialPriority); in.pod(t.currentPriority);
        t.status = static_cast<EeThreadStatus>(in.pod<uint8_t>());
        in.pod(t.suspendCount); t.wakeupCount = in.u32();
        in.pod(t.ownsStack); t.tlsBase = in.u32();
        t.wait = readWait(in);
        t.resumeCompletionPc = in.u32();
        t.resumeCompletion = resumeAt(t.resumeCompletionPc);
        const int id = t.id;
        threads[id] = std::move(t);
    }
    std::array<std::deque<int>, kPriorityCount> ready{};
    for (auto &queue : ready)
        in.podDeque(queue);
    std::unordered_map<int, EeSemaphore> semaphores;
    const uint32_t semCount = in.u32();
    for (uint32_t i = 0; i < semCount && !in.failed(); ++i)
    {
        EeSemaphore s;
        in.pod(s.id); in.pod(s.count); in.pod(s.maxCount); in.pod(s.initCount);
        s.attr = in.u32(); s.option = in.u32();
        in.podDeque(s.waiters);
        const int id = s.id;
        semaphores[id] = std::move(s);
    }
    std::unordered_map<int, EeEventFlag> flags;
    const uint32_t flagCount = in.u32();
    for (uint32_t i = 0; i < flagCount && !in.failed(); ++i)
    {
        EeEventFlag f;
        in.pod(f.id); f.attr = in.u32(); f.option = in.u32(); f.initBits = in.u32(); f.bits = in.u32();
        in.podDeque(f.waiters);
        const int id = f.id;
        flags[id] = std::move(f);
    }
    auto readMap = [&in](auto &map) {
        using V = typename std::decay_t<decltype(map)>::mapped_type;
        map.clear();
        const uint32_t n = in.u32();
        for (uint32_t i = 0; i < n && !in.failed(); ++i)
        {
            V v = in.pod<V>();
            map[v.id] = v;
        }
    };
    std::unordered_map<int, EeAlarm> alarms;
    std::unordered_map<int, EeIrqHandler> intc, dmac;
    readMap(alarms);
    readMap(intc);
    readMap(dmac);
    int counters[12] = {};
    in.pod(counters);
    const uint32_t intcMask = in.u32();
    const uint32_t dmacMask = in.u32();
    const bool reschedule = in.pod<bool>();
    const bool sliceExpired = in.pod<bool>();
    const uint32_t timerIrqs = in.u32();
    const uint64_t eeCycle = in.u64();
    const uint64_t sliceEnd = in.u64();
    const int64_t hostSyncStart = in.pod<int64_t>();
    const uint64_t hostSyncBase = in.u64();
    const uint32_t hostSyncCountdown = in.u32();
    std::deque<EeEvent> events;
    in.podDeque(events);
    std::vector<ScheduledEvent> deadlines;
    const uint32_t deadlineCount = in.u32();
    for (uint32_t i = 0; i < deadlineCount && !in.failed(); ++i)
    {
        ScheduledEvent d;
        d.deadlineCycle = in.u64();
        d.hostDeadline = fromNs(in.pod<int64_t>(), now);
        in.pod(d.event);
        d.sequence = in.u64();
        deadlines.push_back(d);
    }
    const uint64_t eventSeq = in.u64();
    const uint64_t invocationSeq = in.u64();
    const uint64_t vsyncTick = in.u64();
    const uint32_t vsyncFlag = in.u32();
    const uint32_t vsyncTickAddr = in.u32();
    const uint32_t gsCb = in.u32();
    const uint32_t gsCbGp = in.u32();
    const uint32_t gsCbSp = in.u32();
    const uint32_t gsFinish = in.u32();
    std::unordered_map<uint64_t, uint32_t> stackTops;
    const uint32_t topCount = in.u32();
    for (uint32_t i = 0; i < topCount && !in.failed(); ++i)
    {
        const uint64_t k = in.u64();
        stackTops[k] = in.u32();
    }
    if (in.failed())
        return false;

    // All read: now replace the live state.
    m_threads = std::move(threads);
    m_readyQueues = std::move(ready);
    m_semaphores = std::move(semaphores);
    m_eventFlags = std::move(flags);
    m_alarms = std::move(alarms);
    m_intcHandlers = std::move(intc);
    m_dmacHandlers = std::move(dmac);
    m_nextThreadId = counters[0]; m_nextInvocationThreadId = counters[1]; m_nextSemaphoreId = counters[2];
    m_nextEventFlagId = counters[3]; m_nextAlarmId = counters[4]; m_nextIntcHandlerId = counters[5];
    m_nextDmacHandlerId = counters[6]; m_intcHeadOrder = counters[7]; m_intcTailOrder = counters[8];
    m_dmacHeadOrder = counters[9]; m_dmacTailOrder = counters[10]; m_currentThreadId = counters[11];
    m_enabledIntcMask = intcMask; m_enabledDmacMask = dmacMask;
    m_rescheduleRequested = reschedule; m_timeSliceExpired = sliceExpired;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = timerIrqs;
    m_eeCycle = eeCycle; m_sliceEndCycle = sliceEnd;
    m_hostSyncStart = fromNs(hostSyncStart, now);
    m_hostSyncCycleBase = hostSyncBase; m_hostSyncCountdown = hostSyncCountdown;
    m_pendingInvocations.clear();
    {
        std::lock_guard lock(m_eventMutex);
        m_events = std::move(events);
        m_deadlines = std::move(deadlines);
        updateNextDeadline();
    }
    m_eventSequence = eventSeq; m_invocationSequence = invocationSeq; m_vsyncTick = vsyncTick;
    // LOCAL PATCH (netplay resync / join, 2026-12-05): the frame clock (ps2x::gameMs: the port's "seen lately" timers)
    // follows at once. It was set at the next vblank only, so until then a copy that loaded another PC's state still
    // had its own frame number (R0: 599 against 6000 - every timer looked fresh, frames drawn differently).
    ps2x::netTick.store(vsyncTick, std::memory_order_relaxed);
    s_netPaceHost = {}; // (netplay pacing) the vblank anchor is from before the load: the next vblank sets a new one
    m_vsyncFlagAddress = vsyncFlag; m_vsyncTickAddress = vsyncTickAddr;
    m_gsVSyncCallback = gsCb; m_gsVSyncCallbackGp = gsCbGp; m_gsVSyncCallbackSp = gsCbSp;
    m_gsFinishSeen = gsFinish;
    m_invocationStackTops = std::move(stackTops);
    m_checkpointPending.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
    // (netplay resync debugging) PS2X_SAVESTATE_TRACE=1: each thread's pc / v0 / sp and the current one
    if (const char *e = std::getenv("PS2X_SAVESTATE_TRACE"); e && e[0] == '1')
    {
        std::fprintf(stderr, "[sstrace] %s tick %llu current %d (executor tid %lu)\n", "load", static_cast<unsigned long long>(m_vsyncTick), static_cast<int>(m_currentThreadId), GetCurrentThreadId());
        for (const auto &[id, t] : m_threads)
            std::fprintf(stderr, "[sstrace]   thread %d status %d pc %08x v0 %08x sp %08x inv %zu\n", static_cast<int>(id), static_cast<int>(t.status),
                         t.activeContext().pc, getRegU32(&t.activeContext(), 2), getRegU32(&t.activeContext(), 29), t.invocations.size());
    }
    return true;
}
