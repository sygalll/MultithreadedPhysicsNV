# Repairs: from Skyrim to New Vegas

Every repair in *Multithreaded Physics NG* (Skyrim, `havok_threads.cpp` 1.1.6), and whether the same problem exists
in the FNV decomp. Addresses are for FalloutNV.exe 1.4.0.525.

## Built in

| Repair | Problem | In FNV |
|---|---|---|
| P1/P2 | The game never runs the multithreaded step | `HavokSystem_Init` (0x00624BF0) calls `SetSimulationType` (0x00C661D0); the plugin passes type 3. `bhkWorld::Update` (0x00C6AE70) calls `AcquireMTResources`; the plugin sets the worker count first |
| KF (`KeyCheckFix`) | `ValidateHavokKeyCode` (0x00DF22F0) sets the caller's flag to 0 and only to 1 after checking; a second thread that reads it halfway skips work (for example a solver batch) | Flags at 0x01269204, 0x01269CBC, 0x0126EFBA, 0x0126EFBB and two more. The plugin calls the check once for every flag at load |
| CL, F, P3, C3 (`ListenerLock`) | Havok calls the game's listeners from the workers, and every `fire...` function compacts the listener array in place (u16 count); two threads on one body corrupt it | Entity `fire...` functions 0x00CFFF00-0x00D00270, world `fire...` functions 0x00D00B40-0x00D019B0, game listener `FOCollisionListener::contactPointAddedCallback` 0x00623CB0. All 64 call sites run under one reentrant lock; 2 sites in `hkpCollisionCallbackUtil` (0x00D0AF09, 0x00D0AFE9) are skipped |
| G1 / WS (`WorkerStackFix`) | A worker's thread memory is not set up | Workers (`hkWorkerThreadFunc` 0x00D2CFB0) get a router from `threadInit` (0x00CD0830) with stack size 0. The first stack allocation (0x00D0C0EC) crashed. Every worker now gets 2 MB with an uncommitted guard behind it, freed when it quits. The stepping thread's own stack is 384 KB (0x012077A0-0x012677A0) with game globals right behind it (0x012677D0 is the `bhkMultithreadedSystem` pointer); the bump allocator has no bounds check, and an island of about 1000 bodies used 840 KB, which corrupted game memory. During each step it now gets a 4 MB stack with a guard |
| SO (`SolverOverflowFix`) | The solver buffer is too small | FNV's `hkSolverAllocator` (bufAlloc 0x00D5E9B0, bufFree 0x00D5EB10) has a 0-byte buffer, so `integrateJob` (0x00D95CF0) retried forever. A solver buffer can also be freed through another thread's router (`cpuBroadPhaseJob` 0x00D93BA0). Solver memory now comes from the calling thread's `hkThreadMemory` and goes back to the freeing thread's; all of them share one free-list allocator. (A private heap was tried and crashed: the stepping thread frees a worker's buffer through its own heap, bypassing the hook) |
| PU, KP (`KeepThreadPool`) | `bhkWorld::Update` (0x00C6AE70) rebuilds the Havok thread pool and job queue (`AcquireMTResources` 0x00CBF6B0, `InitMTSystem` 0x00CBF540) when the update runs on another thread than `bhkMultithreadedSystem+0xC` | The game alternates between its physics thread and the main thread. Every rebuild made two new workers, and each one that ran a game listener got a scrap heap (`MemoryManager::GetThreadScrapHeap` 0x00AA42E0) reserving 8 MB that is only freed at shutdown; the game then crashed in `ScrapHeap::Allocate` (0x00AA54A0) when a reserve failed. With a pool in place, the owner field is set to the calling thread so the pool is kept. Steps and `AcquireMTResources` run under one lock; a step handed a stale queue/pool uses the current one |
| DL (`IslandListLock`) | `activate`/`deactivate` add an island to the world's dirty list without the world's lock | `markIslandActive` (0x00CB5500) and `markIslandInactive` (0x00CB5420) append to `world+0x40` unlocked; only `markIslandInactiveMt` takes `world+0xC0`. Every call now takes that lock when the island belongs to the world |
| DQ (`DeactivateQueue`) | `deactivate` from a callback must be the queued version | `bhkEntity::Deactivate` (0x00C9D600) jumps to `deactivateImmediately` (0x00C9C240); it now goes to the queued version (0x00C9C340) |

## Not needed in FNV

| Repair | Why |
|---|---|
| G6 | No triangle decoder with a static scratch block per thread number; the thread number is only used by the thread pool, job queue and `integrateJob` |
| S | Every Havok thread's temp allocator is an `hkThreadMemory` of one shared free-list system; Skyrim's problem came from its own per-thread scrap heap |
| RM, SG | No game code outside Havok adds response modifiers |
| Q1 | The multithreaded step runs with the game's own job queue setup |
| KF2, AR | FNV has no Havok Behavior |
| AW, PC, PN | Skyrim AI and pathing bugs, unrelated to physics threads |
| VR, HIGGS, PLANCK | Skyrim VR only |

## Not built yet (only if a log shows the problem in FNV)

| Repair | What | Notes |
|---|---|---|
| M, H1, H2 | World lock and global spinlock held by the stepping thread while workers need them | `BSReadWriteLock` and `BSSpinLock` exist; no deadlock seen so far |
| C2 | Object destruction during a step | Not checked how FNV handles it |
| BS, C1 | Background task queue too small for extra threads | FNV has another task system (IOManager, bhkTasklet) |
| JC | A very large island makes too many collide jobs | Same Havok job code |
| TC | A sudden game speed change (VATS) mistunes the solver for one frame | Step size is `DAT_011AC3A0 * DAT_01267B38` in `bhkWorld::Update` |
| TM | Higher free-list limit per thread (speed only) | `threadInit` uses 8, like Skyrim |
| CP, ActionsInJobs, DriverSplit | Speed only | |
| WindFix | Wind pushes too hard below 60 fps | A game bug, unrelated to multithreading |
