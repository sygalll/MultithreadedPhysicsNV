// Crash and freeze diagnostics for Multithreaded Physics NV.
//
// Crash: an unhandled-exception filter (chained to the one it replaces) writes the exception, the thread's
// physics state (stepping thread or worker, inside which listener, who holds the listener lock), the registers
// and a scan of the stack for return addresses. The first few first-chance access violations are logged in
// one line each as well, in case another module swallows the crash.
//
// Freeze: a watchdog thread reports a physics step that runs longer than FreezeSeconds. It briefly suspends the
// stepping thread, the listener lock's owner and every worker seen so far, reads their registers and stacks,
// resumes them and only then writes the report (nothing that can take a lock runs while a thread is suspended).
#include "debug.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace dbg {
namespace {

void Log(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    LogV(fmt, a);
    va_end(a);
}

Settings g_s;
LARGE_INTEGER g_freq;

// ---- Physics thread table -------------------------------------------------------------------------------
struct ThreadSlot {
    std::atomic<DWORD> tid{0};
    std::atomic<int> fire{-1};   // innermost listener fire function, -1 = none
    std::atomic<int> depth{0};   // listener nesting depth
    std::atomic<int> step{0};    // 1 = in a single-threaded step, 2 = in a multithreaded step
};
constexpr int kSlots = 32;
ThreadSlot g_slots[kSlots];
thread_local ThreadSlot* t_slot = nullptr;

ThreadSlot* MySlot() {
    if (t_slot) return t_slot;
    DWORD me = GetCurrentThreadId();
    for (auto& s : g_slots) {
        DWORD expected = 0;
        if (s.tid.load() == me || s.tid.compare_exchange_strong(expected, me)) return t_slot = &s;
    }
    return nullptr;  // table full: this thread is not tracked
}

ThreadSlot* SlotOf(DWORD tid) {
    for (auto& s : g_slots)
        if (s.tid.load() == tid) return &s;
    return nullptr;
}

std::atomic<DWORD> g_stepThread{0};
std::atomic<int> g_stepKind{0};
std::atomic<long long> g_stepStart{0};
std::atomic<unsigned> g_stepSerial{0};
std::atomic<unsigned> g_freezeReported{0xFFFFFFFF};

long long Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Seconds(long long ticks) { return static_cast<double>(ticks) / static_cast<double>(g_freq.QuadPart); }

const char* FireName(int i) {
    return (i >= 0 && static_cast<std::size_t>(i) < g_s.fireCount) ? g_s.fireNames[i] : "-";
}

DWORD LockOwner() {
    if (!g_s.listenerLock) return 0;
    return static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(g_s.listenerLock->OwningThread));
}

// ---- Addresses ------------------------------------------------------------------------------------------
bool Readable(std::uintptr_t at, void* out, std::size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), out, n, &got) && got == n;
}

bool IsCode(std::uintptr_t v) {
    if (v < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<const void*>(v), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// True when the bytes before v look like a call instruction, so v is likely a return address.
bool AfterCall(std::uintptr_t v) {
    std::uint8_t b[7];
    if (!Readable(v - 7, b, 7)) return false;
    return b[2] == 0xE8 ||                                          // call rel32
           (b[1] == 0xFF && (b[2] & 0x38) == 0x10) ||               // call [mem32] / [reg+disp32]
           (b[4] == 0xFF && (b[5] & 0x38) == 0x10) ||               // call [reg+disp8]
           (b[5] == 0xFF && ((b[6] & 0x38) == 0x10));               // call reg / [reg]
}

// "FalloutNV.exe+0x86B2C1 (game 00C6B2C1)" style text for an address.
void Describe(std::uintptr_t v, char* out, std::size_t n) {
    HMODULE m = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(v), &m) &&
        m) {
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* name = path;
        for (const char* p = path; *p; ++p)
            if (*p == '\\' || *p == '/') name = p + 1;
        auto base = reinterpret_cast<std::uintptr_t>(m);
        if (base == 0x00400000)
            std::snprintf(out, n, "%08X  %s+0x%X  (game address, look up in the decomp)", static_cast<unsigned>(v),
                          name, static_cast<unsigned>(v - base));
        else
            std::snprintf(out, n, "%08X  %s+0x%X", static_cast<unsigned>(v), name, static_cast<unsigned>(v - base));
    } else {
        std::snprintf(out, n, "%08X  (no module)", static_cast<unsigned>(v));
    }
}

constexpr int kStackDwords = 2048;  // 8 KB of stack
constexpr int kMaxFrames = 40;

// Log the likely return addresses among the dwords read from a stack.
void LogStack(const std::uint32_t* words, int count) {
    int shown = 0;
    char text[300];
    for (int i = 0; i < count && shown < kMaxFrames; ++i) {
        std::uintptr_t v = words[i];
        if (!IsCode(v) || !AfterCall(v)) continue;
        Describe(v, text, sizeof(text));
        Log("    [esp+%04X] %s", i * 4, text);
        ++shown;
    }
    if (!shown) Log("    (no return addresses found)");
}

void LogThreadState(DWORD tid) {
    ThreadSlot* s = SlotOf(tid);
    DWORD owner = LockOwner();
    Log("  thread %u: %s%s, listener depth %d (%s)%s", tid,
        tid == g_stepThread.load() ? (g_stepKind.load() ? "stepping thread" : "the thread that steps physics (between steps)")
                                   : (s ? "physics thread seen in a listener" : "other thread"),
        s && s->step.load() ? (s->step.load() == 2 ? ", in a multithreaded step" : ", in a single-threaded step") : "",
        s ? s->depth.load() : 0, s ? FireName(s->fire.load()) : "-", owner == tid ? ", OWNS the listener lock" : "");
}

void LogRegisters(const CONTEXT& c) {
    Log("  eip %08X esp %08X ebp %08X eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X",
        static_cast<unsigned>(c.Eip), static_cast<unsigned>(c.Esp), static_cast<unsigned>(c.Ebp),
        static_cast<unsigned>(c.Eax), static_cast<unsigned>(c.Ebx), static_cast<unsigned>(c.Ecx),
        static_cast<unsigned>(c.Edx), static_cast<unsigned>(c.Esi), static_cast<unsigned>(c.Edi));
}

int ReadStack(std::uintptr_t esp, std::uint32_t* out) {
    // Read as much of the 8 KB as is readable (the stack may end sooner).
    for (int n = kStackDwords; n >= 64; n /= 2)
        if (Readable(esp, out, n * 4)) return n;
    return 0;
}

// ---- Crash ----------------------------------------------------------------------------------------------
LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;
std::atomic<bool> g_crashed{false};
std::atomic<int> g_firstChance{0};

const char* CodeName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
        case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
        default: return "exception";
    }
}

bool Fatal(DWORD code) {
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
           code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
           code == EXCEPTION_PRIV_INSTRUCTION || code == EXCEPTION_ARRAY_BOUNDS_EXCEEDED ||
           code == EXCEPTION_IN_PAGE_ERROR;
}

void LogException(const EXCEPTION_RECORD& r) {
    char where[300];
    Describe(reinterpret_cast<std::uintptr_t>(r.ExceptionAddress), where, sizeof(where));
    Log("  %s (%08X) at %s", CodeName(r.ExceptionCode), static_cast<unsigned>(r.ExceptionCode), where);
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2) {
        auto kind = r.ExceptionInformation[0];
        Log("  %s address %08X", kind == 0 ? "reading" : (kind == 1 ? "writing" : "executing"),
            static_cast<unsigned>(r.ExceptionInformation[1]));
    }
}

std::atomic<bool> g_reportDone{false};
std::atomic<int> g_islands{-1}, g_largestIsland{-1};

// Every fault gets one full report per thread, written at its first chance (before any other handler or crash
// logger can end the process or resume the thread into the same fault again). Repeats on a thread are not logged.
constexpr int kMaxReports = 6;
std::atomic<DWORD> g_reported[kMaxReports];
std::uint32_t g_reportStack[kStackDwords];
CRITICAL_SECTION g_reportLock;
std::atomic<int> g_reportLockInit{0};

// True when this thread may write a report now (it claimed a free entry); false when it already had one.
bool ClaimReport(DWORD tid) {
    for (int i = 0; i < kMaxReports; ++i) {
        DWORD cur = g_reported[i].load();
        if (cur == tid) return false;
        if (cur == 0) {
            DWORD expected = 0;
            if (g_reported[i].compare_exchange_strong(expected, tid)) return true;
            if (expected == tid) return false;
        }
    }
    return false;
}

void LogCode(std::uintptr_t eip) {
    std::uint8_t b[32];
    if (!Readable(eip - 16, b, sizeof(b))) return;
    char text[200];
    int n = 0;
    for (int i = 0; i < 32; ++i)
        n += std::snprintf(text + n, sizeof(text) - n, i == 16 ? "[%02X]" : " %02X", b[i]);
    Log("  code around eip:%s", text);
}

void FullReport(EXCEPTION_POINTERS* ep, const char* title) {
    DWORD tid = GetCurrentThreadId();
    EnterCriticalSection(&g_reportLock);
    Log("==================== %s (thread %u) ====================", title, tid);
    LogException(*ep->ExceptionRecord);
    LogThreadState(tid);
    DWORD owner = LockOwner();
    Log("  listener lock owner: %s%u; current physics step: %s (thread %u, %.3f s); last step: %d active islands, "
        "largest %d bodies",
        owner ? "thread " : "none ", owner,
        g_stepKind.load() == 2 ? "multithreaded" : (g_stepKind.load() == 1 ? "single-threaded" : "none"),
        g_stepThread.load(), g_stepKind.load() ? Seconds(Now() - g_stepStart.load()) : 0.0, g_islands.load(),
        g_largestIsland.load());
    LogRegisters(*ep->ContextRecord);
    LogCode(ep->ContextRecord->Eip);
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
        Log("  likely return addresses on the stack (innermost first):");
        int n = ReadStack(ep->ContextRecord->Esp, g_reportStack);
        LogStack(g_reportStack, n);
    }
    Log("================================================");
    LeaveCriticalSection(&g_reportLock);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    bool first = !g_crashed.exchange(true);
    if (ClaimReport(GetCurrentThreadId())) FullReport(ep, first ? "CRASH" : "CRASH, another thread");
    else if (first) Log("==== CRASH on thread %u: its fault is reported above ====", GetCurrentThreadId());
    if (first) g_reportDone.store(true);
    else for (int i = 0; i < 100 && !g_reportDone.load(); ++i) Sleep(50);  // let the first report finish
    return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK FirstChance(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (Fatal(code) && code != EXCEPTION_STACK_OVERFLOW && g_firstChance.fetch_add(1) < 8 &&
        ClaimReport(GetCurrentThreadId()))
        FullReport(ep, "FAULT (first chance; the game may still handle it)");
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallFilter() {
    if (!g_reportLockInit.exchange(1)) InitializeCriticalSection(&g_reportLock);
    auto prev = SetUnhandledExceptionFilter(&CrashFilter);
    if (prev != &CrashFilter) g_prevFilter = prev;
}

// ---- Freeze ---------------------------------------------------------------------------------------------
struct Snapshot {
    DWORD tid;
    bool ok;
    CONTEXT ctx;
    int words;
    std::uint32_t stack[kStackDwords];
};
Snapshot g_snaps[kSlots + 2];

void Capture(Snapshot& s, DWORD tid) {
    s.tid = tid;
    s.ok = false;
    s.words = 0;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    if (SuspendThread(h) != static_cast<DWORD>(-1)) {
        s.ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(h, &s.ctx)) {
            s.ok = true;
            s.words = ReadStack(s.ctx.Esp, s.stack);
        }
        ResumeThread(h);
    }
    CloseHandle(h);
}

void ReportFreeze(unsigned serial, double secs) {
    DWORD me = GetCurrentThreadId();
    DWORD tids[kSlots + 2];
    int n = 0;
    auto add = [&](DWORD t) {
        if (!t || t == me) return;
        for (int i = 0; i < n; ++i)
            if (tids[i] == t) return;
        tids[n++] = t;
    };
    add(g_stepThread.load());
    add(LockOwner());
    for (auto& s : g_slots) add(s.tid.load());

    // Capture first (no locks, no allocation while a thread is suspended), log afterwards.
    for (int i = 0; i < n; ++i) Capture(g_snaps[i], tids[i]);

    DWORD owner = LockOwner();
    Log("==================== FREEZE? ====================");
    Log("  a %s physics step (#%u) has been running for %.1f s on thread %u; listener lock owner: %s%u",
        g_stepKind.load() == 2 ? "multithreaded" : "single-threaded", serial, secs, g_stepThread.load(),
        owner ? "thread " : "none ", owner);
    for (int i = 0; i < n; ++i) {
        const Snapshot& s = g_snaps[i];
        LogThreadState(s.tid);
        if (!s.ok) {
            Log("    (could not read this thread; it may have ended)");
            continue;
        }
        LogRegisters(s.ctx);
        LogStack(s.stack, s.words);
    }
    Log("  (if the step finishes later, a line 'step #%u finished after ...' follows)", serial);
    Log("=================================================");
}

DWORD WINAPI Watchdog(void*) {
    for (;;) {
        Sleep(250);
        int kind = g_stepKind.load();
        if (!kind) continue;
        unsigned serial = g_stepSerial.load();
        double secs = Seconds(Now() - g_stepStart.load());
        if (secs >= g_s.freezeSeconds && g_freezeReported.load() != serial && g_stepKind.load() &&
            g_stepSerial.load() == serial) {
            g_freezeReported.store(serial);
            ReportFreeze(serial, secs);
        }
    }
}

}  // namespace

void Init(const Settings& s) {
    g_s = s;
    QueryPerformanceFrequency(&g_freq);
    if (g_s.crashLog) {
        InstallFilter();
        AddVectoredExceptionHandler(0, &FirstChance);
        Log("Debug: crash report on (a full report per faulting thread, at its first fault).");
    }
    if (g_s.freezeSeconds > 0) {
        if (HANDLE h = CreateThread(nullptr, 0, &Watchdog, nullptr, 0, nullptr)) {
            CloseHandle(h);
            Log("Debug: freeze watchdog on (a physics step over %d s is reported).", g_s.freezeSeconds);
        }
    }
}

void Reinstall() {
    if (!g_s.crashLog) return;
    auto current = SetUnhandledExceptionFilter(&CrashFilter);
    if (current != &CrashFilter) {
        g_prevFilter = current;
        Log("Debug: another module had replaced the crash filter; ours is back on top and chains to it.");
    }
}

void StepBegin(bool multithreaded) {
    g_stepThread.store(GetCurrentThreadId());
    g_stepStart.store(Now());
    g_stepSerial.fetch_add(1);
    g_stepKind.store(multithreaded ? 2 : 1);
    if (auto* s = MySlot()) s->step.store(multithreaded ? 2 : 1);
}

void StepEnd() {
    unsigned serial = g_stepSerial.load();
    double secs = Seconds(Now() - g_stepStart.load());
    g_stepKind.store(0);
    if (auto* s = MySlot()) s->step.store(0);
    if (g_freezeReported.load() == serial) Log("Debug: step #%u finished after %.1f s (a stall, not a deadlock).", serial, secs);
}

void SetIslands(int islands, int largest) {
    g_islands.store(islands, std::memory_order_relaxed);
    g_largestIsland.store(largest, std::memory_order_relaxed);
}

void FireEnter(int index) {
    if (auto* s = MySlot()) {
        s->depth.fetch_add(1);
        s->fire.store(index);
    }
}

void FireLeave() {
    if (auto* s = MySlot()) {
        if (s->depth.fetch_sub(1) == 1) s->fire.store(-1);
    }
}

}  // namespace dbg
