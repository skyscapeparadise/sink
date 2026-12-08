// When sink crashes on Windows, the call stack goes to crash.txt in its
// settings folder (%APPDATA%\sink), for a bug report: each frame's module and
// offset, and the function and line where symbols are there to say. No
// memory, nothing from the terminals.
//
// When it freezes instead, a watchdog thread notices the main thread has
// stopped drawing frames, and writes every thread's stack to hang.txt
// beside it, the same way.

#include "crash_log_win.hpp"

#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdio>
#include <ctime>
#include <vector>

namespace {

wchar_t g_path[MAX_PATH];
wchar_t g_hang_path[MAX_PATH];

// The main thread's last frame (GetTickCount64), and which thread that is.
std::atomic<ULONGLONG> g_last_beat{0};
DWORD g_main_thread_id = 0;

// Long enough for anything sink does on purpose; Windows calls a window
// "not responding" after 5 seconds. A modal dialog (a file picker, Print)
// also stops frames, and shows as such in the stack.
constexpr ULONGLONG kHangMs = 15000;

void write_time(FILE* f, const char* what) {
    const time_t now = time(nullptr);
    char when[64] = "";
    tm local{};
    if (localtime_s(&local, &now) == 0) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
    fprintf(f, "sink %s %s at %s\n", SINK_VERSION, what, when);
}

// One line per frame: module+offset, then function+offset and file:line
// where there are symbols.
void write_frame(FILE* f, HANDLE process, int i, DWORD64 pc) {
    char module[MAX_PATH] = "?";
    const DWORD64 base = SymGetModuleBase64(process, pc);
    if (base) {
        GetModuleFileNameA(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
        if (const char* slash = strrchr(module, '\\')) memmove(module, slash + 1, strlen(slash + 1) + 1);
    }
    fprintf(f, "%2d  %s+0x%llx", i, module, static_cast<unsigned long long>(base ? pc - base : pc));

    alignas(SYMBOL_INFO) char symbol_buffer[sizeof(SYMBOL_INFO) + 256];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbol_buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255;
    DWORD64 displacement = 0;
    if (SymFromAddr(process, pc, &displacement, symbol)) {
        fprintf(f, "  %s+0x%llx", symbol->Name, static_cast<unsigned long long>(displacement));
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD line_displacement = 0;
        if (SymGetLineFromAddr64(process, pc, &line_displacement, &line)) {
            const char* file = strrchr(line.FileName, '\\');
            fprintf(f, "  (%s:%lu)", file ? file + 1 : line.FileName, line.LineNumber);
        }
    }
    fprintf(f, "\n");
}

// A suspended thread's return addresses, by the unwind tables alone: no
// allocation and no locks, since the thread may be holding the heap's.
int unwind(CONTEXT context, DWORD64* pcs, int max) {
    int n = 0;
    while (n < max && context.Rip) {
        pcs[n++] = context.Rip;
        DWORD64 image_base = 0;
        RUNTIME_FUNCTION* fn = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (!fn) {  // a leaf function: the return address is on top of the stack
            context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
            context.Rsp += 8;
        } else {
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, fn, &context, &handler_data,
                             &establisher, nullptr);
        }
    }
    return n;
}

void write_hang_log(ULONGLONG stalled_ms) {
    // Every thread's stack first, each suspended only while it's read;
    // names are looked up afterwards, with everything running again.
    struct Stack {
        DWORD id;
        int count;
        DWORD64 pcs[64];
    };
    std::vector<Stack> stacks;
    stacks.reserve(64);
    const DWORD self = GetCurrentThreadId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL more = Thread32First(snapshot, &te); more; more = Thread32Next(snapshot, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) continue;
        if (stacks.size() == stacks.capacity()) break;  // no growing the vector while a thread is held
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!thread) continue;
        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            stacks.push_back({ te.th32ThreadID, 0, {} });
            if (GetThreadContext(thread, &context)) {
                stacks.back().count = unwind(context, stacks.back().pcs, 64);
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);

    FILE* f = _wfopen(g_hang_path, L"w");
    if (!f) return;
    write_time(f, "stopped responding");
    fprintf(f, "no frame drawn for %llu seconds\n", static_cast<unsigned long long>(stalled_ms / 1000));

    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(process, nullptr, TRUE);
    // The main thread first: it's the one that froze.
    for (int pass = 0; pass < 2; ++pass) {
        for (const Stack& s : stacks) {
            if ((s.id == g_main_thread_id) != (pass == 0)) continue;
            fprintf(f, "\nthread %lu%s\n", s.id, s.id == g_main_thread_id ? " (main)" : "");
            for (int i = 0; i < s.count; ++i) write_frame(f, process, i, s.pcs[i]);
        }
    }
    SymCleanup(process);
    fclose(f);
}

DWORD WINAPI watchdog(void*) {
    bool reported = false;
    ULONGLONG stalled_since = 0;
    for (;;) {
        Sleep(1000);
        const ULONGLONG beat = g_last_beat.load(std::memory_order_relaxed);
        if (beat == 0) continue;  // no frame yet: still starting
        const ULONGLONG since = GetTickCount64() - beat;
        if (since >= kHangMs && !reported) {
            reported = true;
            stalled_since = beat;
            write_hang_log(since);
        } else if (reported && beat != stalled_since) {
            // Frames again: it was a stall, not a freeze. Say how long.
            reported = false;
            if (FILE* f = _wfopen(g_hang_path, L"a")) {
                fprintf(f, "\n");
                write_time(f, "responding again");
                fprintf(f, "after about %llu seconds\n", static_cast<unsigned long long>((beat - stalled_since) / 1000));
                fclose(f);
            }
        }
    }
}

LONG WINAPI write_crash_log(EXCEPTION_POINTERS* info) {
    FILE* f = _wfopen(g_path, L"w");
    if (!f) return EXCEPTION_CONTINUE_SEARCH;

    write_time(f, "crashed");
    fprintf(f, "exception 0x%08lX at %p\n\n", info->ExceptionRecord->ExceptionCode,
            info->ExceptionRecord->ExceptionAddress);

    HANDLE process = GetCurrentProcess();
    HANDLE thread = GetCurrentThread();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(process, nullptr, TRUE);

    CONTEXT context = *info->ContextRecord;
    STACKFRAME64 frame{};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    for (int i = 0; i < 48; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
            frame.AddrPC.Offset == 0) {
            break;
        }
        write_frame(f, process, i, frame.AddrPC.Offset);
    }
    SymCleanup(process);
    fclose(f);
    return EXCEPTION_CONTINUE_SEARCH;  // then Windows' own crash handling, as before
}

} // namespace

namespace crash_log {

void install(const std::string& config_root) {
    if (config_root.empty()) return;
    const std::string path = config_root + "\\crash.txt";
    if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, g_path, MAX_PATH) == 0) return;
    SetUnhandledExceptionFilter(write_crash_log);

    const std::string hang_path = config_root + "\\hang.txt";
    if (MultiByteToWideChar(CP_UTF8, 0, hang_path.c_str(), -1, g_hang_path, MAX_PATH) == 0) return;
    g_main_thread_id = GetCurrentThreadId();
    if (HANDLE thread = CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr)) CloseHandle(thread);
}

void heartbeat() {
    g_last_beat.store(GetTickCount64(), std::memory_order_relaxed);
}

} // namespace crash_log
