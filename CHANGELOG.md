# Changelog

## 1.0.0 (first public release)
- Same code as 0.4.0 beta, now tested together with NVTF, JIP LN NVSE, JohnnyGuitar NVSE, ShowOff xNVSE,
  lStewieAl's Tweaks, lStewieAl's Engine Optimizations, Mod Limit Fix, Yvile's Crash Logger, Cell Offset Generator
  and the FNV 4GB Patcher, installed with Mod Organizer 2. Every repair installed; none was skipped.
- In a fight that left piles of 3,500-5,300 bodies, a physics step took 8-16 ms with the plugin against 40-88 ms
  without it (24-107 fps against 3-13 fps).

## 0.4.0 beta (not released)
- Physics report in the log every 60 seconds by default (was 10).
- The report also shows frame times and fps, so runs with `Enabled=0` and `Enabled=1` can be compared.
- The report also shows the free address space and the largest free block.
- English ini, readme and build script.
- WorkerStackFix: the stepping thread gets a 4 MB Havok stack (with a guard behind it) during each step. Its own
  stack is 384 KB with the game's globals right behind it; an island of about 1000 bodies needed 840 KB, which
  overwrote game memory and crashed the game in random places.
- New: KeepThreadPool. The game rebuilt the Havok thread pool every time it switched the thread that updates
  physics; each new worker left an 8 MB scrap heap behind, and after a while the game crashed in
  `ScrapHeap::Allocate`. The pool is now kept. Physics steps and `AcquireMTResources` never overlap.

## 0.3.1
- SolverOverflowFix: solver memory now comes from the calling thread's Havok heap. FNV's solver buffer is 0 bytes,
  and a solver buffer can be freed through another thread's memory router; the 0.3.0 version crashed in
  `hkLargeBlockAllocator::Free` on the second kill.
- IslandListLock also covers the call in `hkpEntity::activate` (0x00C9C20E).
- DeactivateQueue patches the tail jump in `bhkEntity::Deactivate` (0x00C9D60B).

## 0.3.0
- Added IslandListLock (DL) and DeactivateQueue (DQ).
- Went through the whole list of Skyrim repairs; see REPAIRS.md.

## 0.2.2
- Added SolverOverflowFix: the game froze one frame after loading, a worker waiting forever for solver memory.

## 0.2.1
- Added WorkerStackFix: workers had no Havok stack and crashed when a save loaded.
- The crash log finishes its report even when a second thread crashes at the same time.

## 0.2.0
- Added KeyCheckFix and ListenerLock.
- Crash and freeze reports in the log.

## 0.1.0
- Switches on the multithreaded Havok step and logs step timings.
