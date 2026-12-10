// LOCAL PATCH (online co-op, 2026-12-02): the viewer's watchdog prints where the main thread is stuck (its call stack,
// with symbols from the .pdb), so a freeze can be found without a debugger. Kept apart from online_guest.cpp:
// windows.h and raylib.h do not go together.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

#include <cstdio>

namespace
{
#if defined(_WIN32)
    HANDLE g_mainThread = nullptr;
#endif
}

// Called once from the main thread at start.
void guestStackInit()
{
#if defined(_WIN32)
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_mainThread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
#endif
}

// From the watchdog thread: the main thread's stack, 24 frames at most.
void guestStackDump()
{
#if defined(_WIN32)
    if (!g_mainThread || SuspendThread(g_mainThread) == static_cast<DWORD>(-1))
        return;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(g_mainThread, &ctx))
    {
        STACKFRAME64 frame{};
        frame.AddrPC.Offset = ctx.Rip;
        frame.AddrPC.Mode = AddrModeFlat;
        frame.AddrFrame.Offset = ctx.Rbp;
        frame.AddrFrame.Mode = AddrModeFlat;
        frame.AddrStack.Offset = ctx.Rsp;
        frame.AddrStack.Mode = AddrModeFlat;
        for (int i = 0; i < 24; ++i)
        {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), g_mainThread, &frame, &ctx, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                !frame.AddrPC.Offset)
                break;
            char buf[sizeof(SYMBOL_INFO) + 256] = {};
            SYMBOL_INFO *sym = reinterpret_cast<SYMBOL_INFO *>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            char module[MAX_PATH] = "?";
            const DWORD64 base = SymGetModuleBase64(GetCurrentProcess(), frame.AddrPC.Offset);
            if (base)
                GetModuleFileNameA(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
            const char *leaf = module;
            for (const char *c = module; *c; ++c)
                if (*c == '\\' || *c == '/')
                    leaf = c + 1;
            if (SymFromAddr(GetCurrentProcess(), frame.AddrPC.Offset, &disp, sym))
                std::fprintf(stderr, "[guest]   #%d %s!%s+0x%llx\n", i, leaf, sym->Name, static_cast<unsigned long long>(disp));
            else
                std::fprintf(stderr, "[guest]   #%d %s+0x%llx\n", i, leaf, static_cast<unsigned long long>(frame.AddrPC.Offset - base));
        }
    }
    ResumeThread(g_mainThread);
#endif
}
