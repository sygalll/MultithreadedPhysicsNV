// Multithreaded Physics NV 1.0.0 - xNVSE plugin for Fallout: New Vegas 1.4.0.525.
// Copyright (C) 2026 the Multithreaded Physics NV authors. Licensed under the GNU GPL v3 (see LICENSE).
// Ports repairs from Multithreaded Physics NG (Skyrim, GPL-3.0); addresses from the FNV decomp.
//
// 0.2.0 adds the first repairs (with Enabled=1 only):
//   KF  every Havok key-check flag validated once, single-threaded, before any worker runs.
//   F   one reentrant lock around every Havok listener fire function, so the game's listeners run one at a time
//       and the in-place compaction of the listener arrays (u16 count) never runs on two threads at once.
// 0.2.1 adds:
//   WS  a 0x60000-byte Havok stack for every worker thread (the game only gives its own threads one), found
//       after the first in-game test crashed on a worker's first stack allocation.
// 0.2.2 adds:
//   SO  solver memory for an island that does not fit the solver buffer (a block of its own), found after the
//       second test froze with a worker spinning in integrateJob's bufAlloc retry loop.
// 0.3.0 adds the remaining Skyrim repairs whose bug the FNV decomp shows too:
//   DL  the dirty-island appends of activate/deactivate under the world's m_islandDirtyListCriticalSection.
//   DQ  bhkEntity::Deactivate through deactivateAsCriticalOperation (queued while the step runs).
// 0.3.1: SO hands out heap memory (the solver buffer is 0 bytes and a solver buffer may be freed through another
//   thread's router, whose solver leads to its heap); DL also on hkpEntity::activate's call; DQ on the tail jump.
// 0.4.0 beta: physics report every 60 s by default, with frame times (fps); WS for the stepping thread; KP.
// 1.0.0: first public release (0.4.0 tested with the popular engine mods and a 4GB patcher).
// Checked and not needed in FNV: G6 (no per-thread-number triangle scratch), S (every Havok thread's temp
// allocator is an hkThreadMemory of one shared free-list system, no per-thread scrap heap), RM/SG (no game code
// adds response modifiers), Q1 (the first multithreaded steps ran), KF2/AR (no Havok Behavior).
//
// Switches on the multithreaded Havok step that the game already contains (the same code path the game
// takes when Fallout.ini has iSimType=4 under [HAVOK]) and logs how long every physics step takes, so the
// single-threaded and multithreaded step can be compared.
//
// See REPAIRS.md for every Skyrim repair and its status in FNV. With Enabled=0 the plugin only measures, which
// gives the baseline to compare against.
//
// All addresses come from the FNV decompilation (github.com/momusdigital/fnv_decomp) and are for
// FalloutNV.exe 1.4.0.525. Every patch is a call-site patch that is checked first: the plugin scans the
// calling function for exactly one `call <expected target>` and patches nothing if it does not find it.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <array>
#include <atomic>
#include <utility>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

#include "debug.h"
#include "nvse_min.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

constexpr const char* kName = "MultithreadedPhysicsNV";
constexpr UInt32 kVersion = 0x01000000;  // 1.0.0

// ---- Game addresses (FalloutNV.exe 1.4.0.525) -------------------------------------------------------
namespace addr {
// HavokSystem_Init: calls bhkWorldCinfo::SetSimulationType(iSimType:HAVOK) once at start-up.
constexpr std::uintptr_t HavokSystemInit = 0x00624BF0;
constexpr std::size_t HavokSystemInitSize = 378;
// bhkWorldCinfo::SetSimulationType(int): maps 0->1, 1->2, 4->3, else 2, into the global below.
constexpr std::uintptr_t SetSimulationType = 0x00C661D0;
// The simulation type every bhkWorldCinfo copies into hkpWorldCinfo::m_simulationType (a byte at +0xD1).
constexpr std::uintptr_t SimTypeGlobal = 0x011AFE5C;
// The iSimType:HAVOK setting (Setting: vtable, value at +4).
constexpr std::uintptr_t ISimTypeSetting = 0x011CC2E8;
// bhkWorld::Update: picks hkpWorld::stepDeltaTime or hkpWorld::stepMultithreaded per step.
constexpr std::uintptr_t BhkWorldUpdate = 0x00C6AE70;
constexpr std::size_t BhkWorldUpdateSize = 508;
constexpr std::uintptr_t StepDeltaTime = 0x00C91B10;      // hkpWorld::stepDeltaTime(float), thiscall
constexpr std::uintptr_t StepMultithreaded = 0x00C93AE0;  // hkpWorld::stepMultithreaded(queue, pool, float), thiscall
// bhkMultithreadedSystem::AcquireMTResources(bool): builds the hkJobQueue and hkCpuJobThreadPool for the
// calling thread. The pool's thread count is the iNumThreads:HAVOK value at +4 of this object.
constexpr std::uintptr_t AcquireMTResources = 0x00CBF6B0;
constexpr std::uintptr_t MTSystemPtr = 0x012677D0;  // bhkMultithreadedSystem*

// KF: ValidateHavokKeyCode(bool* flag), cdecl. Sets *flag = 0 first and 1 after parsing the key, so a thread that
// reads a caller's flag mid-check skips its work (hkSolveConstraints returns 0: a solver batch is dropped).
constexpr std::uintptr_t ValidateHavokKeyCode = 0x00DF22F0;
constexpr std::uintptr_t KeyFlags[] = {
    0x01269204,  // hkSolveConstraints
    0x01269CBC,  // MOPP OBB virtual machine
    0x0126EFBA,  // MOPP early-exit OBB virtual machine
    0x0126EFBB,  // MOPP sphere virtual machine
    0x0126EFB9,  // staging blk_00e40000
    0x01269B0C,  // staging blk_00da0000 (g_initFlag)
};

// F: Havok's listener fire functions (all __cdecl, at most 3 arguments). Each calls the game's listeners, then
// compacts the listener array in place (u16 count), which two threads doing at once corrupt.
struct FireFn {
    std::uintptr_t at;
    const char* name;
};
constexpr FireFn Fires[] = {
    {0x00CFFF00, "hkpEntityCallbackUtil::fireContactPointCallbackInternal"},
    {0x00D00110, "hkpEntityCallbackUtil::fireContactPointAddedInternal"},
    {0x00D001C0, "hkpEntityCallbackUtil::fireContactPointRemovedInternal"},
    {0x00D00270, "hkpEntityCallbackUtil::fireContactProcessInternal"},
    {0x00CFFFB0, "hkpEntityCallbackUtil::fireContactConstraintAddedCallback"},
    {0x00D00060, "hkpEntityCallbackUtil::fireContactConstraintRemovedCallback"},
    {0x00D00CA0, "hkpWorldCallbackUtil::fireContactPointCallback"},
    {0x00D01850, "hkpWorldCallbackUtil::fireContactPointAdded"},
    {0x00D01900, "hkpWorldCallbackUtil::fireContactPointRemoved"},
    {0x00D019B0, "hkpWorldCallbackUtil::fireContactProcess"},
    {0x00D00D40, "hkpWorldCallbackUtil::fireContactConstraintAddedCallback"},
    {0x00D00DE0, "hkpWorldCallbackUtil::fireContactConstraintRemovedCallback"},
    {0x00D01700, "hkpWorldCallbackUtil::fireContactImpulseLimitBreached"},
    {0x00D00960, "hkpWorldCallbackUtil::fireConstraintAdded"},
    {0x00D00A00, "hkpWorldCallbackUtil::fireConstraintRemoved"},
    {0x00D00AA0, "hkpWorldCallbackUtil::fireConstraintViolated"},
    {0x00D00B40, "hkpWorldCallbackUtil::fireConstraintBroken"},
    {0x00D00BF0, "hkpWorldCallbackUtil::fireConstraintRepaired"},
};
constexpr std::size_t kFireCount = sizeof(Fires) / sizeof(Fires[0]);
// WS: Havok's worker thread entry. It builds a memory router for itself (hkFreeListMemorySystem::threadInit with
// the frame stack size the game set: 0), so the router's stack (m_next/m_start/m_end at +0/+4/+8) is empty. The
// game gives its own threads a stack by hand (main thread 0x60000 bytes in bhkWorld::InitSystem, tasklet threads
// 0x5000 in CreateThreadMemory) but never runs these workers, so the first stack allocation on a worker
// (hkpContinuousSimulation::collideEntitiesBroadPhaseContinuousFindPairs, 0x00D0C030) writes to a near-null address.
constexpr std::uintptr_t WorkerThreadFunc = 0x00D2CFB0;
constexpr std::size_t WorkerThreadFuncSize = 349;
constexpr std::uintptr_t BaseSystemInitThread = 0x00CBB930;  // hkBaseSystem::initThread(hkMemoryRouter*), cdecl
constexpr std::uintptr_t BaseSystemQuitThread = 0x00CBB990;  // hkBaseSystem::quitThread(), cdecl
constexpr std::size_t WorkerStackBytes = 0x200000;           // 2 MB (the main thread gets 0x60000)
// SO: the solver allocator (hkSolverAllocator, the memory router's +0x18) hands out pieces of one fixed buffer and
// returns null for an ask that does not fit. integrateJob (0x00D95CF0) then spins for ever: it retries bufAlloc
// until it gets memory, which never happens when the island needs more than the whole buffer.
constexpr std::uintptr_t SolverBufAlloc = 0x00D5E9B0;  // hkSolverAllocator::bufAlloc(int& n), thiscall, vtable slot 3
constexpr std::uintptr_t SolverBufFree = 0x00D5EB10;   // hkSolverAllocator::bufFree(void*, int), thiscall, slot 4
constexpr std::size_t RouterSolverOffset = 0x18;       // hkMemoryRouter::m_solver
constexpr std::size_t RouterHeapOffset = 0x10;         // hkMemoryRouter::m_heap (the thread's hkThreadMemory)
constexpr std::uintptr_t RouterGetInstance = 0x00C85750;  // hkMemoryRouter::getInstance(), cdecl
// DL: hkpWorldOperationUtil::markIslandActive / markIslandInactive (both __cdecl(world, island)) append the island
// to the world's dirty-island list (world +0x40) with no lock; only the multithreaded variant (0x00CB5480) takes the
// world's m_islandDirtyListCriticalSection (+0xC0). hkpEntity::activate (0x00C9C1D0) and deactivateImmediately
// (0x00C9C240) reach them from listeners on workers. The island's m_world is at +0x18.
constexpr std::uintptr_t MarkIslandActive = 0x00CB5500;
constexpr std::uintptr_t MarkIslandInactive = 0x00CB5420;
constexpr std::size_t WorldDirtyListLock = 0xC0;
constexpr std::size_t IslandWorld = 0x18;
constexpr std::uintptr_t EntityActivate = 0x00C9C1D0;  // hkpEntity::activate
constexpr std::size_t EntityActivateSize = 111;
// DQ: bhkEntity::Deactivate calls hkpEntity::deactivate at once (it splits a sparse island, rebuilding arrays other
// workers walk); deactivateAsCriticalOperation queues it while the world's critical operations are locked (the whole
// step) and otherwise runs it at once. Both are __fastcall(hkpEntity*).
constexpr std::uintptr_t BhkEntityDeactivate = 0x00C9D600;
constexpr std::size_t BhkEntityDeactivateSize = 17;
constexpr std::uintptr_t DeactivateImmediately = 0x00C9C240;
constexpr std::uintptr_t DeactivateQueued = 0x00C9C340;

// The callers of the fire functions are Havok and bhk code; only this part of .text is scanned.
constexpr std::uintptr_t CallerScanBegin = 0x00C00000;
constexpr std::uintptr_t CallerScanEnd = 0x00FD0000;
}  // namespace addr

// ---- Config -------------------------------------------------------------------------------------------
struct Config {
    bool enabled = false;
    int workers = 2;
    bool logTimings = true;
    int reportSeconds = 60;
    bool keyCheckFix = true;
    bool listenerLock = true;
    bool workerStackFix = true;
    bool solverOverflowFix = true;
    bool islandListLock = true;
    bool deactivateQueue = true;
    bool keepThreadPool = true;
    bool crashLog = true;
    int freezeSeconds = 5;
} g_cfg;
bool g_listenerLockInstalled = false;

std::string g_dir;  // folder of this DLL, with a trailing backslash

// ---- Log ----------------------------------------------------------------------------------------------
CRITICAL_SECTION g_logLock;
FILE* g_log = nullptr;

void LogImpl(const char* fmt, va_list a) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    std::vfprintf(g_log, fmt, a);
    std::fputc('\n', g_log);
    std::fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

void Log(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    LogImpl(fmt, a);
    va_end(a);
}

void OpenLog() {
    InitializeCriticalSection(&g_logLock);
    std::string path = g_dir + kName + ".log";
    g_log = std::fopen(path.c_str(), "w");
}

void LoadConfig() {
    std::string ini = g_dir + kName + ".ini";
    const char* f = ini.c_str();
    // A UTF-8 byte order mark glues itself to the first line, so GetPrivateProfile* no longer sees a section
    // that starts the file and silently falls back to the defaults.
    if (FILE* fp = std::fopen(f, "rb")) {
        unsigned char bom[3] = {};
        std::size_t got = std::fread(bom, 1, 3, fp);
        std::fclose(fp);
        if (got == 3 && bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF)
            Log("WARNING: %s.ini starts with a UTF-8 byte order mark: a section on its first line is ignored. "
                "Save it as ANSI or as UTF-8 without BOM.", kName);
    } else {
        Log("WARNING: %s.ini not found next to the DLL: using the defaults (Enabled=0).", kName);
    }
    g_cfg.enabled = GetPrivateProfileIntA("Core", "Enabled", 0, f) != 0;
    int w = static_cast<int>(GetPrivateProfileIntA("Core", "Workers", 2, f));
    g_cfg.workers = w < 1 ? 1 : (w > 11 ? 11 : w);
    g_cfg.logTimings = GetPrivateProfileIntA("Logging", "LogTimings", 1, f) != 0;
    int r = static_cast<int>(GetPrivateProfileIntA("Logging", "ReportSeconds", 60, f));
    g_cfg.reportSeconds = r < 1 ? 1 : r;
    g_cfg.keyCheckFix = GetPrivateProfileIntA("Repairs", "KeyCheckFix", 1, f) != 0;
    g_cfg.listenerLock = GetPrivateProfileIntA("Repairs", "ListenerLock", 1, f) != 0;
    g_cfg.workerStackFix = GetPrivateProfileIntA("Repairs", "WorkerStackFix", 1, f) != 0;
    g_cfg.solverOverflowFix = GetPrivateProfileIntA("Repairs", "SolverOverflowFix", 1, f) != 0;
    g_cfg.islandListLock = GetPrivateProfileIntA("Repairs", "IslandListLock", 1, f) != 0;
    g_cfg.deactivateQueue = GetPrivateProfileIntA("Repairs", "DeactivateQueue", 1, f) != 0;
    g_cfg.keepThreadPool = GetPrivateProfileIntA("Repairs", "KeepThreadPool", 1, f) != 0;
    g_cfg.crashLog = GetPrivateProfileIntA("Debug", "CrashLog", 1, f) != 0;
    g_cfg.freezeSeconds = static_cast<int>(GetPrivateProfileIntA("Debug", "FreezeSeconds", 5, f));
}

// ---- Patching -----------------------------------------------------------------------------------------
template <class T>
T& At(std::uintptr_t a) { return *reinterpret_cast<T*>(a); }

std::uintptr_t CallTarget(std::uintptr_t at) {
    return at + 5 + static_cast<std::uintptr_t>(At<std::int32_t>(at + 1));
}

// The one `call target` (E8 rel32; with jumps too, also `jmp target`, E9 rel32) in [start, start+size), or 0 when
// there is none or more than one. PatchCall works on both: it only rewrites the rel32.
std::uintptr_t FindCall(std::uintptr_t start, std::size_t size, std::uintptr_t target, const char* what,
                        bool jumps = false) {
    std::uintptr_t found = 0;
    int count = 0;
    for (std::uintptr_t p = start; p + 5 <= start + size; ++p) {
        const std::uint8_t op = At<std::uint8_t>(p);
        if ((op == 0xE8 || (jumps && op == 0xE9)) && CallTarget(p) == target) {
            found = p;
            ++count;
        }
    }
    if (count != 1) {
        Log("CHECK FAILED: %s: expected 1 call to %08X in %08X..%08X, found %d. Not patched.", what,
            static_cast<unsigned>(target), static_cast<unsigned>(start), static_cast<unsigned>(start + size), count);
        return 0;
    }
    return found;
}

bool PatchCall(std::uintptr_t site, const void* newTarget) {
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    At<std::int32_t>(site + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(newTarget) - (site + 5));
    VirtualProtect(reinterpret_cast<void*>(site), 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
    return true;
}

// ---- KF: validate every Havok key flag once, single-threaded ---------------------------------------------
std::atomic<bool> g_keysDone{false};

void ValidateKeyFlags(const char* when) {
    if (!g_cfg.enabled || !g_cfg.keyCheckFix || g_keysDone.exchange(true)) return;
    auto validate = reinterpret_cast<int(__cdecl*)(bool*)>(addr::ValidateHavokKeyCode);
    int ok = 0;
    for (auto flag : addr::KeyFlags) {
        auto& f = At<std::uint8_t>(flag);
        if (f > 1) {
            Log("KF: flag %08X holds %u (expected 0 or 1): left alone.", static_cast<unsigned>(flag), f);
            continue;
        }
        if (f == 0) validate(reinterpret_cast<bool*>(flag));
        if (f == 1) ++ok;
        else Log("KF: flag %08X still 0 after the key check.", static_cast<unsigned>(flag));
    }
    Log("KF (%s): %d of %u Havok key flags set before any worker runs.", when, ok,
        static_cast<unsigned>(sizeof(addr::KeyFlags) / sizeof(addr::KeyFlags[0])));
}

// ---- F: one reentrant lock around every listener fire function ------------------------------------------
CRITICAL_SECTION g_listenerLock;
std::uintptr_t g_fireOrig[addr::kFireCount];
std::atomic<std::uint32_t> g_fireCalls[addr::kFireCount];

// Every fire function is __cdecl with at most 3 arguments: the caller pushes them and cleans up, so forwarding
// 4 argument slots passes the real ones through unchanged (the extra slot reads the caller's own frame).
template <std::size_t I>
void __cdecl FireLocked(void* a, void* b, void* c, void* d) {
    EnterCriticalSection(&g_listenerLock);
    g_fireCalls[I].fetch_add(1, std::memory_order_relaxed);
    dbg::FireEnter(static_cast<int>(I));
    reinterpret_cast<void(__cdecl*)(void*, void*, void*, void*)>(g_fireOrig[I])(a, b, c, d);
    dbg::FireLeave();
    LeaveCriticalSection(&g_listenerLock);
}

template <std::size_t... I>
constexpr std::array<const void*, sizeof...(I)> MakeFireHooks(std::index_sequence<I...>) {
    return {reinterpret_cast<const void*>(&FireLocked<I>)...};
}
const auto g_fireHooks = MakeFireHooks(std::make_index_sequence<addr::kFireCount>{});

// A plausible call site of a cdecl function: a push right before it, or `add esp, imm8` right after it.
bool PlausibleCdeclCall(std::uintptr_t site) {
    std::uint8_t before = At<std::uint8_t>(site - 1);
    std::uint8_t after0 = At<std::uint8_t>(site + 5), after1 = At<std::uint8_t>(site + 6);
    bool pushReg = before >= 0x50 && before <= 0x57;
    bool addEsp = after0 == 0x83 && after1 == 0xC4;
    return pushReg || addEsp;
}

void InstallListenerLock() {
    InitializeCriticalSectionAndSpinCount(&g_listenerLock, 4000);
    int patched = 0, rejected = 0;
    std::uint32_t perFire[addr::kFireCount] = {};
    for (std::uintptr_t p = addr::CallerScanBegin; p + 5 <= addr::CallerScanEnd; ++p) {
        if (At<std::uint8_t>(p) != 0xE8) continue;
        std::uintptr_t t = CallTarget(p);
        for (std::size_t i = 0; i < addr::kFireCount; ++i) {
            if (t != addr::Fires[i].at) continue;
            if (!PlausibleCdeclCall(p)) {
                ++rejected;
                Log("F: skipped a possible call to %s at %08X (no push before / add esp after).", addr::Fires[i].name,
                    static_cast<unsigned>(p));
                break;
            }
            g_fireOrig[i] = addr::Fires[i].at;
            if (PatchCall(p, g_fireHooks[i])) {
                ++patched;
                ++perFire[i];
            }
            break;
        }
    }
    for (std::size_t i = 0; i < addr::kFireCount; ++i)
        Log("F:   %u call site(s) -> %s", perFire[i], addr::Fires[i].name);
    Log("Installed: listener lock on %d call site(s) (%d skipped).", patched, rejected);
    g_listenerLockInstalled = patched > 0;
}

// ---- SO: solver memory from the Havok heap -----------------------------------------------------------------
// FNV never gives the solver allocator (hkSolverAllocator, the memory system +0xB30) a buffer: it is 0 bytes, since
// the game's own single-threaded step never uses it. So every bufAlloc fails and integrateJob waits for ever. And a
// solver buffer is not always freed through the allocator it came from: the integrate job allocates it through its
// thread's router (+0x18 = hkSolverAllocator on a worker), the broadphase job of that island, often on another thread,
// frees it through that thread's router, whose +0x18 on the game's stepping thread leads to its heap. So the solver
// allocator hands out heap memory now: the calling thread's hkThreadMemory (router +0x10) bufAlloc, and its bufFree for
// any block outside the (empty) solver buffer. Heap blocks may be freed on any thread (hkThreadMemory caches over the
// one shared free-list allocator), so it no longer matters which router frees a solver buffer.
// 0.4.0 (tested): a private heap for solver buffers broke this, since the stepping thread frees a worker's buffer
// through its own heap; every block must come from, and go back to, Havok's heaps.
namespace so {
using AllocFn = void*(__fastcall*)(void* self, void* edx, int* n);
using FreeFn = void(__fastcall*)(void* self, void* edx, void* p, int n);
std::atomic<long> g_allocs{0}, g_frees{0}, g_failed{0};
std::atomic_flag g_firstSaid = ATOMIC_FLAG_INIT;

std::uintptr_t Field(void* self, int off) { return *reinterpret_cast<std::uintptr_t*>(static_cast<char*>(self) + off); }

// This thread's heap (an hkThreadMemory), or null when it has none or it is the solver allocator itself.
void* ThreadHeap(void* self) {
    auto* router = static_cast<char*>(reinterpret_cast<void*(__cdecl*)()>(addr::RouterGetInstance)());
    void* heap = router ? *reinterpret_cast<void**>(router + addr::RouterHeapOffset) : nullptr;
    return heap == self ? nullptr : heap;
}

void* __fastcall BufAlloc(void* self, void*, int* n) {
    void* heap = (n && *n > 0) ? ThreadHeap(self) : nullptr;
    if (!heap) {
        if (n && *n > 0) ++g_failed;
        return reinterpret_cast<AllocFn>(addr::SolverBufAlloc)(self, nullptr, n);
    }
    const int asked = *n;
    void* p = reinterpret_cast<AllocFn>((*reinterpret_cast<std::uintptr_t**>(heap))[3])(heap, nullptr, n);
    if (p) ++g_allocs;
    if (!g_firstSaid.test_and_set())
        Log("SO: first solver buffer: %d bytes asked on thread %u, %d given from its heap %p at %p.", asked,
            GetCurrentThreadId(), *n, heap, p);
    return p;
}

void __fastcall BufFree(void* self, void*, void* p, int n) {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (!p || (a >= Field(self, 4) && a < Field(self, 8))) {  // the stock buffer's own (none while it is empty)
        reinterpret_cast<FreeFn>(addr::SolverBufFree)(self, nullptr, p, n);
        return;
    }
    void* heap = ThreadHeap(self);
    if (!heap) {  // no heap on this thread: leave the block (a leak) rather than corrupt anything
        ++g_failed;
        return;
    }
    ++g_frees;
    reinterpret_cast<FreeFn>((*reinterpret_cast<std::uintptr_t**>(heap))[4])(heap, nullptr, p, n);
}

// On the first Havok worker, after its router is set up (before it runs a job). The stepping thread may already be
// spinning in integrateJob; it calls bufAlloc through the vtable on every retry, so it picks the hook up too.
void Install(void* router) {
    static std::atomic_flag once = ATOMIC_FLAG_INIT;
    if (once.test_and_set()) return;
    void* alloc = router ? *reinterpret_cast<void**>(static_cast<char*>(router) + addr::RouterSolverOffset) : nullptr;
    auto* vt = alloc ? *reinterpret_cast<std::uintptr_t**>(alloc) : nullptr;
    if (!vt || vt[3] != addr::SolverBufAlloc || vt[4] != addr::SolverBufFree) {
        Log("SO: NOT installed: the solver allocator (%p, vtable %p) is not the expected one.", alloc, vt);
        return;
    }
    DWORD old;
    if (!VirtualProtect(&vt[3], 2 * sizeof(std::uintptr_t), PAGE_READWRITE, &old)) {
        Log("SO: NOT installed: VirtualProtect failed (%lu).", GetLastError());
        return;
    }
    vt[4] = reinterpret_cast<std::uintptr_t>(&BufFree);  // the free first: an own block never reaches the stock free
    vt[3] = reinterpret_cast<std::uintptr_t>(&BufAlloc);
    VirtualProtect(&vt[3], 2 * sizeof(std::uintptr_t), old, &old);
    Log("Installed: solver memory from the Havok heap, on the solver allocator %p (its own buffer: %u KB at %08X).",
        alloc, static_cast<unsigned>((Field(alloc, 8) - Field(alloc, 4)) / 1024),
        static_cast<unsigned>(Field(alloc, 4)));
}
}  // namespace so

// ---- DL: the dirty-island list under the world's own lock -----------------------------------------------
namespace dl {
std::atomic<long> g_locked{0}, g_unlocked{0};

template <std::uintptr_t Target>
void __cdecl LockedMark(void* world, void* island) {
    CRITICAL_SECTION* cs = nullptr;
    // Only lock when the arguments are what they should be: an island of this world (null in a world built
    // without multithreading).
    if (world && island && *reinterpret_cast<void**>(static_cast<char*>(island) + addr::IslandWorld) == world)
        cs = *reinterpret_cast<CRITICAL_SECTION**>(static_cast<char*>(world) + addr::WorldDirtyListLock);
    if (cs) {
        EnterCriticalSection(cs);
        g_locked.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_unlocked.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(__cdecl*)(void*, void*)>(Target)(world, island);
    if (cs) LeaveCriticalSection(cs);
}

bool Install() {
    struct T { std::uintptr_t target; const void* hook; const char* name; int n; } ts[] = {
        {addr::MarkIslandActive, reinterpret_cast<const void*>(&LockedMark<addr::MarkIslandActive>), "markIslandActive", 0},
        {addr::MarkIslandInactive, reinterpret_cast<const void*>(&LockedMark<addr::MarkIslandInactive>), "markIslandInactive", 0},
    };
    int skipped = 0;
    for (std::uintptr_t p = addr::CallerScanBegin; p + 5 <= addr::CallerScanEnd; ++p) {
        if (At<std::uint8_t>(p) != 0xE8) continue;
        const std::uintptr_t t = CallTarget(p);
        for (auto& x : ts) {
            if (t != x.target) continue;
            if (!PlausibleCdeclCall(p)) {
                ++skipped;
                Log("DL: skipped a possible call to %s at %08X (no push before / add esp after).", x.name,
                    static_cast<unsigned>(p));
            } else if (PatchCall(p, x.hook)) {
                ++x.n;
            }
            break;
        }
    }
    // hkpEntity::activate's call (the one that matters most: a listener waking a body) passes its arguments in a way
    // the push check does not see; it is the only call in that function, so check that instead.
    if (auto site = FindCall(addr::EntityActivate, addr::EntityActivateSize, addr::MarkIslandActive,
                             "hkpEntity::activate -> markIslandActive")) {
        if (PatchCall(site, ts[0].hook)) {
            ++ts[0].n;
            --skipped;
        }
    }
    Log("Installed: island list lock on %d call(s) to markIslandActive and %d to markIslandInactive (%d skipped).",
        ts[0].n, ts[1].n, skipped);
    return ts[0].n + ts[1].n > 0;
}
}  // namespace dl

// ---- DQ: bhkEntity::Deactivate through Havok's queued deactivate ----------------------------------------
bool InstallDeactivateQueue() {
    // A tail call: `jmp deactivate` after the null checks.
    auto site = FindCall(addr::BhkEntityDeactivate, addr::BhkEntityDeactivateSize, addr::DeactivateImmediately,
                         "bhkEntity::Deactivate -> hkpEntity::deactivate", true);
    if (!site || !PatchCall(site, reinterpret_cast<const void*>(addr::DeactivateQueued))) return false;
    Log("Installed: queued deactivate at %08X (bhkEntity::Deactivate -> deactivateAsCriticalOperation).",
        static_cast<unsigned>(site));
    return true;
}

// ---- WS: a Havok stack for every worker thread ------------------------------------------------------------
// Havok's stack allocation is a bump of m_next with no bounds check, so a stack that is too small silently
// overwrites whatever lies behind it. Each worker stack is therefore followed by an uncommitted guard region (an
// overflow faults at once, in the crash log, instead of corrupting memory), and is filled with a pattern so the
// highest offset ever used can be measured.
constexpr std::size_t kStackGuard = 0x10000;
constexpr std::uint32_t kStackPattern = 0x5AFE57AC;
thread_local void* t_workerStack = nullptr;
std::atomic<std::uintptr_t> g_workerStacks[16];
std::atomic<unsigned> g_stackPeak{0};  // highest bytes used on any worker stack (this session)

unsigned StackUsed(std::uintptr_t base) {
    auto* w = reinterpret_cast<const std::uint32_t*>(base);
    std::size_t n = addr::WorkerStackBytes / 4;
    while (n > 0 && w[n - 1] == kStackPattern) --n;
    return static_cast<unsigned>(n * 4);
}

void NoteStackPeak(unsigned used) {
    unsigned cur = g_stackPeak.load();
    while (used > cur && !g_stackPeak.compare_exchange_weak(cur, used)) {
    }
}

// Highest use over the live worker stacks and the session so far; called from the report.
unsigned WorkerStackPeak() {
    for (auto& s : g_workerStacks)
        if (auto base = s.load()) NoteStackPeak(StackUsed(base));
    return g_stackPeak.load();
}

// The stepping thread's own Havok stack is 384 KB (012077A0..012677A0) with the game's globals right behind it
// (0x012677D0 is the bhkMultithreadedSystem pointer). In a multithreaded step that thread also runs jobs and the
// single-threaded jobs on islands, whose stack use grows with island size. So during each step it gets a stack of
// its own, with a guard behind it, and its peak use is measured.
constexpr std::size_t kStepStackBytes = 0x400000;  // 4 MB
std::uintptr_t g_stepStack = 0;
std::atomic<long> g_stepStackUnbalanced{0};
int g_stepStackDepth = 0;  // under g_updateLock

unsigned StepStackUsed() {
    if (!g_stepStack) return 0;
    auto* w = reinterpret_cast<const std::uint32_t*>(g_stepStack);
    std::size_t n = kStepStackBytes / 4;
    while (n > 0 && w[n - 1] == kStackPattern) --n;
    return static_cast<unsigned>(n * 4);
}

struct StepStack {
    std::uintptr_t* r = nullptr;
    std::uintptr_t saved[3] = {};
    StepStack() {
        if (!g_cfg.enabled || !g_cfg.workerStackFix || g_stepStackDepth++ > 0) return;
        if (!g_stepStack) {
            void* s = VirtualAlloc(nullptr, kStepStackBytes + kStackGuard, MEM_RESERVE, PAGE_NOACCESS);
            if (!s || !VirtualAlloc(s, kStepStackBytes, MEM_COMMIT, PAGE_READWRITE)) {
                if (s) VirtualFree(s, 0, MEM_RELEASE);
                static std::atomic_flag said = ATOMIC_FLAG_INIT;
                if (!said.test_and_set()) Log("WS: could not allocate a stack for the stepping thread.");
                return;
            }
            auto* w = static_cast<std::uint32_t*>(s);
            for (std::size_t i = 0; i < kStepStackBytes / 4; ++i) w[i] = kStackPattern;
            g_stepStack = reinterpret_cast<std::uintptr_t>(s);
            Log("WS: the stepping thread gets a %u KB Havok stack at %p (guard behind it) during each step.",
                static_cast<unsigned>(kStepStackBytes / 1024), s);
        }
        r = static_cast<std::uintptr_t*>(reinterpret_cast<void*(__cdecl*)()>(addr::RouterGetInstance)());
        if (!r) return;
        saved[0] = r[0];
        saved[1] = r[1];
        saved[2] = r[2];
        r[0] = g_stepStack;
        r[1] = g_stepStack;
        r[2] = g_stepStack + kStepStackBytes;
    }
    ~StepStack() {
        --g_stepStackDepth;
        if (!r) return;
        if (r[0] != g_stepStack) ++g_stepStackUnbalanced;
        // One word at the 384 KB mark: touched means this step needed more than the thread's own stack holds.
        static bool said = false;
        if (!said && reinterpret_cast<const std::uint32_t*>(g_stepStack)[0x60000 / 4] != kStackPattern) {
            said = true;
            Log("WS: a physics step needed more than 384 KB of Havok stack on the stepping thread (%u KB): without "
                "this stack it would have overwritten the game's memory behind its own.",
                StepStackUsed() / 1024);
        }
        r[0] = saved[0];
        r[1] = saved[1];
        r[2] = saved[2];
    }
    StepStack(const StepStack&) = delete;
    StepStack& operator=(const StepStack&) = delete;
};

void __cdecl Hook_WorkerInitThread(void* router) {
    auto* r = static_cast<std::uintptr_t*>(router);  // +0 m_next, +4 m_start, +8 m_end
    if (r && r[0] == 0 && r[1] == 0) {
        void* stack = VirtualAlloc(nullptr, addr::WorkerStackBytes + kStackGuard, MEM_RESERVE, PAGE_NOACCESS);
        if (stack && VirtualAlloc(stack, addr::WorkerStackBytes, MEM_COMMIT, PAGE_READWRITE)) {
            t_workerStack = stack;
            auto base = reinterpret_cast<std::uintptr_t>(stack);  // page aligned, so 16-byte aligned
            auto* w = reinterpret_cast<std::uint32_t*>(base);
            for (std::size_t i = 0; i < addr::WorkerStackBytes / 4; ++i) w[i] = kStackPattern;
            for (auto& s : g_workerStacks) {
                std::uintptr_t expected = 0;
                if (s.compare_exchange_strong(expected, base)) break;
            }
            r[0] = base;
            r[1] = base;
            r[2] = base + addr::WorkerStackBytes;
            Log("WS: Havok worker thread %u got a %u KB stack at %p (guard behind it).", GetCurrentThreadId(),
                static_cast<unsigned>(addr::WorkerStackBytes / 1024), stack);
        } else {
            if (stack) VirtualFree(stack, 0, MEM_RELEASE);
            Log("WS: could not allocate a stack for Havok worker thread %u.", GetCurrentThreadId());
        }
    } else if (r) {
        Log("WS: Havok worker thread %u already has a stack (%08X..%08X): left alone.", GetCurrentThreadId(),
            static_cast<unsigned>(r[1]), static_cast<unsigned>(r[2]));
    }
    reinterpret_cast<void(__cdecl*)(void*)>(addr::BaseSystemInitThread)(router);
    if (g_cfg.solverOverflowFix) so::Install(router);
}

void __cdecl Hook_WorkerQuitThread() {
    reinterpret_cast<void(__cdecl*)()>(addr::BaseSystemQuitThread)();
    unsigned used = 0;
    if (t_workerStack) {
        auto base = reinterpret_cast<std::uintptr_t>(t_workerStack);
        for (auto& s : g_workerStacks) {
            std::uintptr_t expected = base;
            if (s.compare_exchange_strong(expected, 0)) break;
        }
        used = StackUsed(base);
        NoteStackPeak(used);
        VirtualFree(t_workerStack, 0, MEM_RELEASE);
        t_workerStack = nullptr;
    }
    Log("WS: Havok worker thread %u stopped; its stack is freed (it used at most %u KB).", GetCurrentThreadId(),
        used / 1024);
}

bool InstallWorkerStack() {
    auto init = FindCall(addr::WorkerThreadFunc, addr::WorkerThreadFuncSize, addr::BaseSystemInitThread,
                         "hkWorkerThreadFunc -> hkBaseSystem::initThread");
    auto quit = FindCall(addr::WorkerThreadFunc, addr::WorkerThreadFuncSize, addr::BaseSystemQuitThread,
                         "hkWorkerThreadFunc -> hkBaseSystem::quitThread");
    if (!init || !quit) return false;
    PatchCall(init, reinterpret_cast<const void*>(&Hook_WorkerInitThread));
    PatchCall(quit, reinterpret_cast<const void*>(&Hook_WorkerQuitThread));
    Log("Installed: worker stack at %08X and %08X.", static_cast<unsigned>(init), static_cast<unsigned>(quit));
    return true;
}

// ---- Simulation type ----------------------------------------------------------------------------------
std::atomic<int> g_simHookCalls{0};

void __cdecl Hook_SetSimulationType(int code) {
    ++g_simHookCalls;
    if (g_cfg.enabled) {
        At<int>(addr::SimTypeGlobal) = 3;  // SIMULATION_TYPE_MULTITHREADED
        Log("SetSimulationType(iSimType=%d) -> forced simulation type 3 (multithreaded).", code);
        ValidateKeyFlags("HavokSystem_Init");
    } else {
        reinterpret_cast<void(__cdecl*)(int)>(addr::SetSimulationType)(code);
        Log("SetSimulationType(iSimType=%d) -> game chose type %d (Enabled=0, not changed).", code,
            At<int>(addr::SimTypeGlobal));
    }
}

// ---- One physics update at a time (PU) ----------------------------------------------------------------
// bhkMultithreadedSystem::AcquireMTResources (bhkWorld::Update calls it before stepping a multithreaded world)
// destroys and rebuilds the Havok thread pool and job queue whenever the calling thread differs from the last
// one (InitMTSystem, 0x00CBF540). bhkWorld::Update also keeps its state in globals (0x012677A0 ...). When two
// threads update physics, one could rebuild the pool and queue while the other is still stepping with them. So
// every step (single- and multithreaded) and every AcquireMTResources call runs under one recursive lock.
CRITICAL_SECTION g_updateLock;
std::atomic<DWORD> g_updateThread{0};
std::atomic<long> g_threadMoves{0}, g_waitedForStep{0}, g_staleQueue{0}, g_poolsKept{0};

struct StepGuard {
    StepGuard() {
        if (TryEnterCriticalSection(&g_updateLock) == 0) {  // held by another thread (recursion succeeds)
            ++g_waitedForStep;
            EnterCriticalSection(&g_updateLock);
        }
    }
    ~StepGuard() { LeaveCriticalSection(&g_updateLock); }
    StepGuard(const StepGuard&) = delete;
    StepGuard& operator=(const StepGuard&) = delete;
};

// ---- Worker count -------------------------------------------------------------------------------------
// thiscall (ecx = this, 1 stack arg) wrapped as fastcall (ecx, edx unused, 1 stack arg): same cleanup.
void __fastcall Hook_AcquireMTResources(void* sys, void*, int arg) {
    if (sys) {
        int& n = At<int>(reinterpret_cast<std::uintptr_t>(sys) + 4);
        if (n != g_cfg.workers) {
            Log("iNumThreads:HAVOK %d -> %d (worker threads for the Havok job pool).", n, g_cfg.workers);
            n = g_cfg.workers;
        }
    }
    DWORD me = GetCurrentThreadId(), was = g_updateThread.exchange(me);
    bool busy = TryEnterCriticalSection(&g_updateLock) == 0;
    if (busy) EnterCriticalSection(&g_updateLock);
    // KP: AcquireMTResources destroys and rebuilds the job queue and thread pool whenever it is called from another
    // thread than the one they were made for (bhkMultithreadedSystem +0xC). The game updates physics on its physics
    // thread and now and then on the main thread, so every switch made two new worker threads; each one that ran a
    // game listener got a scrap heap of 8 MB address space that the game never frees, until a scrap heap could not
    // be reserved any more and the game crashed in ScrapHeap::Allocate. With a pool in place, it is now kept: the
    // pool and queue do not belong to a thread (steps never overlap, under g_updateLock).
    bool kept = false;
    if (sys && g_cfg.enabled && g_cfg.keepThreadPool) {
        auto s = reinterpret_cast<std::uintptr_t>(sys);
        int& owner = At<int>(s + 0xC);
        if (At<void*>(s + 0x14) && At<void*>(s + 0x18) && owner != static_cast<int>(me)) {
            owner = static_cast<int>(me);
            kept = true;
            ++g_poolsKept;
        }
    }
    if (was && was != me) {
        long moves = ++g_threadMoves;
        if (moves <= 10)
            Log("PU: physics update moved from thread %u to thread %u%s%s.", was, me,
                kept ? "; the Havok thread pool is kept" : "; the game rebuilds the Havok thread pool",
                busy ? "; it waited for a step still running on another thread" : "");
    } else if (busy) {
        ++g_waitedForStep;
    }
    reinterpret_cast<void(__thiscall*)(void*, int)>(addr::AcquireMTResources)(sys, arg);
    LeaveCriticalSection(&g_updateLock);
}

// ---- Step timing --------------------------------------------------------------------------------------
struct StepStats {
    std::uint64_t count = 0;
    double totalMs = 0;
    double maxMs = 0;
    void Add(double ms) {
        ++count;
        totalMs += ms;
        if (ms > maxMs) maxMs = ms;
    }
};

// Frame times, from xNVSE's once-per-frame MainGameLoop message. Gaps over a second (loading screens) are
// counted apart so they do not skew the average.
struct FrameStats {
    std::uint64_t count = 0, slow = 0, pauses = 0;
    double totalMs = 0, maxMs = 0;
};

CRITICAL_SECTION g_statLock;
StepStats g_st, g_mt;
FrameStats g_fr;
LARGE_INTEGER g_freq, g_lastReport, g_lastFrame;
std::atomic<int> g_maxIslandBodies{0}, g_maxIslands{0};  // per report window, from NoteIslands

double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    return static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(g_freq.QuadPart);
}

void RecordFrame() {
    if (!g_cfg.logTimings) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    EnterCriticalSection(&g_statLock);
    if (g_lastFrame.QuadPart) {
        double ms = static_cast<double>(now.QuadPart - g_lastFrame.QuadPart) * 1000.0 /
                    static_cast<double>(g_freq.QuadPart);
        if (ms > 1000.0) {
            ++g_fr.pauses;
        } else {
            ++g_fr.count;
            g_fr.totalMs += ms;
            if (ms > g_fr.maxMs) g_fr.maxMs = ms;
            if (ms > 1000.0 / 30.0) ++g_fr.slow;
        }
    }
    g_lastFrame = now;
    LeaveCriticalSection(&g_statLock);
}

void Record(bool mt, double ms) {
    if (!g_cfg.logTimings) return;
    EnterCriticalSection(&g_statLock);
    (mt ? g_mt : g_st).Add(ms);
    double sinceReport = MsSince(g_lastReport);
    if (sinceReport >= g_cfg.reportSeconds * 1000.0) {
        double secs = sinceReport / 1000.0;
        auto line = [&](const char* n, const StepStats& s) {
            if (!s.count) return;
            Log("  %s: %llu steps (%.0f/s), avg %.3f ms, max %.3f ms, %.1f%% of wall time", n,
                static_cast<unsigned long long>(s.count), s.count / secs, s.totalMs / s.count, s.maxMs,
                s.totalMs / sinceReport * 100.0);
        };
        Log("Physics over the last %.1f s:", secs);
        line("single-threaded step", g_st);
        line("multithreaded step  ", g_mt);
        if (g_fr.count) {
            double avg = g_fr.totalMs / g_fr.count;
            Log("  frames: %llu, avg %.2f ms (%.1f fps), slowest %.1f ms, %llu below 30 fps%s",
                static_cast<unsigned long long>(g_fr.count), avg, 1000.0 / avg, g_fr.maxMs,
                static_cast<unsigned long long>(g_fr.slow), g_fr.pauses ? " (plus a pause over 1 s)" : "");
        }
        g_fr = FrameStats{};
        Log("  active islands: up to %d; largest island: %d bodies", g_maxIslands.exchange(0),
            g_maxIslandBodies.exchange(0));
        {
            // The game is a 32-bit process; without the Large Address Aware flag it has 2 GB. Its scrap heaps need
            // free blocks of 8 MB, so the largest free block shows how close it is to running out.
            std::uintptr_t a = 0x10000, freeBytes = 0, largest = 0, top = 0;
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            top = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
            MEMORY_BASIC_INFORMATION mbi;
            while (a < top && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) == sizeof(mbi)) {
                if (mbi.State == MEM_FREE) {
                    freeBytes += mbi.RegionSize;
                    if (mbi.RegionSize > largest) largest = mbi.RegionSize;
                }
                const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (next <= a) break;
                a = next;
            }
            Log("  address space: %u MB free of %u MB, largest free block %u MB", static_cast<unsigned>(freeBytes >> 20),
                static_cast<unsigned>((top + 1) >> 20), static_cast<unsigned>(largest >> 20));
        }
        if (unsigned peak = WorkerStackPeak())
            Log("  worker Havok stack: at most %u KB of %u KB used so far", peak / 1024,
                static_cast<unsigned>(addr::WorkerStackBytes / 1024));
        if (unsigned used = StepStackUsed()) {
            long unbalanced = g_stepStackUnbalanced.exchange(0);
            Log("  stepping thread Havok stack: at most %u KB used so far (its own stack is 384 KB)%s", used / 1024,
                unbalanced ? "; some steps did not give all of it back" : "");
        }
        {
            long moves = g_threadMoves.exchange(0), waits = g_waitedForStep.exchange(0),
                 stale = g_staleQueue.exchange(0), kept = g_poolsKept.exchange(0);
            if (moves || waits || stale || kept)
                Log("  physics update: moved between threads %ld time(s) (thread pool kept %ld time(s) instead of "
                    "rebuilt), waited %ld time(s) for a step on another thread, %ld step(s) given a rebuilt pool",
                    moves, kept, waits, stale);
        }
        std::uint32_t fires = 0;
        for (auto& c : g_fireCalls) fires += c.exchange(0, std::memory_order_relaxed);
        if (fires) Log("  listener calls under the lock: %u", fires);
        long dlLocked = dl::g_locked.exchange(0), dlUnlocked = dl::g_unlocked.exchange(0);
        if (dlLocked || dlUnlocked)
            Log("  dirty-island appends (DL): %ld under the world's lock, %ld without (world has no lock)", dlLocked,
                dlUnlocked);
        long soA = so::g_allocs.exchange(0), soF = so::g_frees.exchange(0), soX = so::g_failed.exchange(0);
        if (soA || soF || soX)
            Log("  solver buffers (SO): %ld allocated and %ld freed on worker heaps (the stepping thread uses its own "
                "heap directly); %ld on a thread without a heap",
                soA, soF, soX);
        g_st = StepStats{};
        g_mt = StepStats{};
        QueryPerformanceCounter(&g_lastReport);
    }
    LeaveCriticalSection(&g_statLock);
}

// The world's active islands (hkpWorld +0x28 data, +0x2C count) and the largest one's body count
// (hkpSimulationIsland +0x4C), read before each step for the report and for crash reports.

void ReadIslands(void* world, int* islands, int* largest) {
    *islands = -1;
    *largest = -1;
    __try {
        auto w = reinterpret_cast<std::uintptr_t>(world);
        auto data = *reinterpret_cast<std::uintptr_t* const*>(w + 0x28);
        int count = *reinterpret_cast<const int*>(w + 0x2C);
        if (count < 0 || count > 100000) return;
        int most = 0;
        for (int i = 0; i < count; ++i) {
            int n = *reinterpret_cast<const int*>(data[i] + 0x4C);
            if (n > most) most = n;
        }
        *islands = count;
        *largest = most;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void NoteIslands(void* world) {
    int islands, largest;
    ReadIslands(world, &islands, &largest);
    dbg::SetIslands(islands, largest);
    if (largest > g_maxIslandBodies.load(std::memory_order_relaxed)) g_maxIslandBodies.store(largest);
    if (islands > g_maxIslands.load(std::memory_order_relaxed)) g_maxIslands.store(islands);
}

int __fastcall Hook_StepDeltaTime(void* world, void*, float dt) {
    StepGuard guard;
    StepStack stepStack;
    NoteIslands(world);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    dbg::StepBegin(false);
    int r = reinterpret_cast<int(__thiscall*)(void*, float)>(addr::StepDeltaTime)(world, dt);
    dbg::StepEnd();
    Record(false, MsSince(t0));
    return r;
}

std::atomic<bool> g_firstMtStep{true};

int __fastcall Hook_StepMultithreaded(void* world, void*, void* queue, void* pool, float dt) {
    StepGuard guard;
    StepStack stepStack;
    // bhkWorld::Update read the job queue and thread pool (bhkMultithreadedSystem +0x14, +0x18) before this call;
    // if another thread rebuilt them since, those are freed: take the current ones.
    if (auto sys = At<std::uintptr_t>(addr::MTSystemPtr)) {
        void* q = At<void*>(sys + 0x14);
        void* p = At<void*>(sys + 0x18);
        if (q && p && (q != queue || p != pool)) {
            if (++g_staleQueue <= 5)
                Log("PU: a step was handed a job queue/thread pool that had been rebuilt (%p/%p -> %p/%p).", queue,
                    pool, q, p);
            queue = q;
            pool = p;
        }
    }
    if (g_firstMtStep.exchange(false)) {
        Log("First multithreaded Havok step (world %p, job queue %p, thread pool %p).", world, queue, pool);
        auto* r = reinterpret_cast<const std::uintptr_t*>(reinterpret_cast<void*(__cdecl*)()>(addr::RouterGetInstance)());
        if (r)
            Log("The stepping thread's own Havok stack: %u KB (%08X..%08X).",
                static_cast<unsigned>((r[2] - r[1]) / 1024), static_cast<unsigned>(r[1]), static_cast<unsigned>(r[2]));
    }
    NoteIslands(world);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    dbg::StepBegin(true);
    int r = reinterpret_cast<int(__thiscall*)(void*, void*, void*, float)>(addr::StepMultithreaded)(world, queue,
                                                                                                   pool, dt);
    dbg::StepEnd();
    Record(true, MsSince(t0));
    return r;
}

// ---- Install ------------------------------------------------------------------------------------------
void Install() {
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_lastReport);
    InitializeCriticalSection(&g_statLock);
    InitializeCriticalSection(&g_updateLock);

    Log("%s 1.0.0. Enabled=%d Workers=%d LogTimings=%d ReportSeconds=%d KeyCheckFix=%d "
        "ListenerLock=%d WorkerStackFix=%d SolverOverflowFix=%d IslandListLock=%d DeactivateQueue=%d "
        "KeepThreadPool=%d",
        kName, g_cfg.enabled, g_cfg.workers, g_cfg.logTimings, g_cfg.reportSeconds, g_cfg.keyCheckFix,
        g_cfg.listenerLock, g_cfg.workerStackFix, g_cfg.solverOverflowFix, g_cfg.islandListLock, g_cfg.deactivateQueue,
        g_cfg.keepThreadPool);
    Log("At plugin load: simulation type global = %d, iSimType:HAVOK = %d.", At<int>(addr::SimTypeGlobal),
        At<int>(addr::ISimTypeSetting + 4));

    // Timing (always, so Enabled=0 gives the baseline).
    if (auto s = FindCall(addr::BhkWorldUpdate, addr::BhkWorldUpdateSize, addr::StepDeltaTime,
                          "bhkWorld::Update -> stepDeltaTime"))
        if (PatchCall(s, reinterpret_cast<const void*>(&Hook_StepDeltaTime)))
            Log("Installed: step timing (single-threaded) at %08X.", static_cast<unsigned>(s));
    if (auto s = FindCall(addr::BhkWorldUpdate, addr::BhkWorldUpdateSize, addr::StepMultithreaded,
                          "bhkWorld::Update -> stepMultithreaded"))
        if (PatchCall(s, reinterpret_cast<const void*>(&Hook_StepMultithreaded)))
            Log("Installed: step timing (multithreaded) at %08X.", static_cast<unsigned>(s));

    // Simulation type and worker count: all or nothing.
    auto simSite = FindCall(addr::HavokSystemInit, addr::HavokSystemInitSize, addr::SetSimulationType,
                            "HavokSystem_Init -> SetSimulationType");
    auto mtSite = FindCall(addr::BhkWorldUpdate, addr::BhkWorldUpdateSize, addr::AcquireMTResources,
                           "bhkWorld::Update -> AcquireMTResources");
    if (!simSite || !mtSite) {
        Log("Multithreading NOT installed (a check failed); the game keeps its own physics step.");
        return;
    }
    PatchCall(simSite, reinterpret_cast<const void*>(&Hook_SetSimulationType));
    PatchCall(mtSite, reinterpret_cast<const void*>(&Hook_AcquireMTResources));
    Log("Installed: simulation type hook at %08X, worker count hook at %08X.", static_cast<unsigned>(simSite),
        static_cast<unsigned>(mtSite));

    // Repairs, only with multithreading on.
    if (g_cfg.enabled && g_cfg.workerStackFix && !InstallWorkerStack())
        Log("WS: NOT installed; Havok workers will crash on their first stack allocation.");
    if (g_cfg.enabled && g_cfg.listenerLock) InstallListenerLock();
    if (g_cfg.enabled && g_cfg.islandListLock && !dl::Install()) Log("DL: NOT installed (no call found).");
    if (g_cfg.enabled && g_cfg.deactivateQueue && !InstallDeactivateQueue()) Log("DQ: NOT installed (check failed).");
    if (g_cfg.enabled && !g_cfg.keyCheckFix) Log("KF: off (KeyCheckFix=0).");
}

void OnMessage(NVSEMessagingInterface::Message* msg) {
    if (msg->type == NVSEMessagingInterface::kMessage_MainGameLoop) {
        RecordFrame();
        return;
    }
    if (msg->type != NVSEMessagingInterface::kMessage_DeferredInit) return;
    int simType = At<int>(addr::SimTypeGlobal);
    Log("DeferredInit: SetSimulationType hook called %d time(s); simulation type global = %d.",
        g_simHookCalls.load(), simType);
    if (g_cfg.enabled && g_simHookCalls.load() == 0 && simType != 3) {
        // HavokSystem_Init ran before this plugin was loaded: set the global directly. Worlds built from now
        // on (each cell's bhkWorld) copy it.
        At<int>(addr::SimTypeGlobal) = 3;
        Log("HavokSystem_Init ran before plugin load: wrote simulation type 3 directly.");
    }
    ValidateKeyFlags("DeferredInit");  // no-op when HavokSystem_Init already did it
    dbg::Reinstall();
    auto sys = At<std::uintptr_t>(addr::MTSystemPtr);
    Log("bhkMultithreadedSystem = %08X%s", static_cast<unsigned>(sys),
        sys ? "" : " (not created yet; the worker count is set when the job pool is built)");
}

}  // namespace

void LogV(const char* fmt, va_list a) { LogImpl(fmt, a); }

extern "C" {

__declspec(dllexport) bool NVSEPlugin_Query(const NVSEInterface* nvse, PluginInfo* info) {
    info->infoVersion = PluginInfo::kInfoVersion;
    info->name = kName;
    info->version = kVersion;
    if (nvse->isEditor) return false;  // nothing to do in the GECK
    if (nvse->runtimeVersion != RUNTIME_VERSION_1_4_0_525) return false;
    return true;
}

__declspec(dllexport) bool NVSEPlugin_Load(const NVSEInterface* nvse) {
    char path[MAX_PATH];
    GetModuleFileNameA(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
    g_dir = path;
    g_dir.resize(g_dir.find_last_of("\\/") + 1);

    OpenLog();
    LoadConfig();
    Install();

    static const char* fireNames[addr::kFireCount];
    for (std::size_t i = 0; i < addr::kFireCount; ++i) fireNames[i] = addr::Fires[i].name;
    dbg::Settings ds;
    ds.crashLog = g_cfg.crashLog;
    ds.freezeSeconds = g_cfg.freezeSeconds;
    ds.fireNames = fireNames;
    ds.fireCount = addr::kFireCount;
    ds.listenerLock = g_listenerLockInstalled ? &g_listenerLock : nullptr;
    dbg::Init(ds);

    auto* messaging = static_cast<NVSEMessagingInterface*>(nvse->QueryInterface(kInterface_Messaging));
    if (messaging) messaging->RegisterListener(nvse->GetPluginHandle(), "NVSE", OnMessage);
    return true;
}

}  // extern "C"
