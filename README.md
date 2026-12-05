# Multithreaded Physics NV (1.0.0)

An xNVSE plugin for Fallout: New Vegas 1.4.0.525. The game contains a multithreaded Havok physics step that it
never uses. This plugin switches it on and repairs what breaks when it runs: the physics step then runs on the
game's physics thread plus a pool of Havok worker threads.

It is a port of the repairs in *Multithreaded Physics NG* for Skyrim by ProxyTwisted, rebuilt for New Vegas from the FNV decomp.

## What to expect

- It helps when many bodies move at once: ragdolls after an explosion, piles of loose objects.
- In our tests, during combat with a grenade launcher, a physics step took 0.16-0.31 ms on average (longest 2.2 ms)
  against 0.2-0.58 ms (longest 3.9 ms) without the plugin.
- In a stress test with piles of hundreds of Nuka-Cola bottles (`player.placeatme 0001519E 500` several times):

  | | Without the plugin | With the plugin (2 workers) |
  |---|---|---|
  | Frame rate | 21-34 fps | 45-56 fps |
  | Average physics step | 16-24 ms | 4-14 ms |
  | Share of time spent in physics | 65-76% | 27-48% |

  With the plugin the game kept running with over 2,000 bodies in one physics island.
- In a big fight with the popular engine mods installed (see below) and a 4GB patcher, killing NPCs until the
  bodies piled up, `Enabled=1` and `Enabled=0` compared like this:

  | Largest physics island | With the plugin | Without the plugin |
  |---|---|---|
  | Walking around (20-60 bodies) | 128-143 fps, step 0.1 ms | 118-143 fps, step 0.1-0.4 ms |
  | First big pile | 2,000-2,500 bodies: 35-125 fps, step 1.3-6 ms | 1,150-1,580 bodies: 37-110 fps, step 3-15 ms |
  | Huge pile | 3,900-4,500 bodies: 24-107 fps, step 8-16 ms | 3,500-5,300 bodies: 3-13 fps, step 40-88 ms |
  | Largest island the game survived | 8,213 bodies | 5,332 bodies |

  Both runs ended in a crash in the game's own code, outside the physics step, deep in the thousands of bodies.
- Physics is usually only a few percent of a frame in New Vegas, so in normal play the frame rate barely changes.
  Do not expect large fps gains.
- Spawning thousands of objects at once still ends in a freeze, with or without the plugin: the 32-bit game runs out
  of memory (the log then shows `C0000017` in a `FREEZE?` block). The same goes for very large fights: two groups
  of 60 NPCs crashed the game in `ScrapHeap::Allocate` at the same moment with and without the plugin. Without the
  Large Address Aware flag the game has only 2 GB; a 4GB patcher doubles that. The physics report shows the free
  address space and the largest free block.

## Requirements

- Fallout: New Vegas **1.4.0.525** (Steam). Any other version, and the GECK, are left alone.
- **xNVSE** (tested with the current release).

## Install

Install with a mod manager, or copy `NVSE\Plugins\MultithreadedPhysicsNV.dll` and `MultithreadedPhysicsNV.ini`
to `Data\NVSE\Plugins`. Start the game through xNVSE.

If your `Fallout.ini` has an `iSimType=` line under `[HAVOK]`, remove it.

To uninstall, delete the two files. The plugin changes nothing in your saves.

## Settings (`MultithreadedPhysicsNV.ini`)

| Key | Default | What it does |
|---|---|---|
| `Enabled` | 1 | 1 = multithreaded physics with the repairs. 0 = change nothing, only measure step times |
| `Workers` | 2 | Extra Havok worker threads (1-11) |
| `KeyCheckFix` | 1 | Runs Havok's key check (0x00DF22F0) once up front for all six flags, so a worker never reads a flag that is briefly 0 and skips solver work |
| `ListenerLock` | 1 | One reentrant lock around all of Havok's `fire...` functions, so the game's collision listeners run one at a time and the listener arrays are never compacted by two threads at once |
| `WorkerStackFix` | 1 | Gives every Havok worker its own 2 MB memory stack (without it a worker crashes on its first stack allocation), and the game's stepping thread a 4 MB one during each step (its own is 384 KB with game data right behind it; a large island needed 840 KB and overwrote that data). Each stack has a guard behind it |
| `SolverOverflowFix` | 1 | FNV never gives the solver allocator a buffer, so every solver request failed and `integrateJob` waited forever. Solver memory now comes from the calling thread's Havok heap, which may be freed on any thread |
| `IslandListLock` | 1 | `markIslandActive` and `markIslandInactive` add an island to the world's dirty list without a lock. Every call now takes the lock Havok has for it (`world+0xC0`) |
| `DeactivateQueue` | 1 | `bhkEntity::Deactivate` uses Havok's queued deactivate, so an island is never split in the middle of a step |
| `KeepThreadPool` | 1 | The game rebuilds the Havok job queue and thread pool whenever another thread updates physics (it switches between its physics thread and the main thread). Every rebuild started two new worker threads, and each left an 8 MB scrap heap that the game never frees, until it crashed in `ScrapHeap::Allocate`. The pool is now kept |
| `CrashLog` | 1 | On a crash, writes the address, thread state, registers and stack to the log |
| `FreezeSeconds` | 5 | Reports a physics step that takes longer than this as a possible freeze, with the stacks of all physics threads. 0 = off |
| `LogTimings` / `ReportSeconds` | 1 / 60 | Writes step timings to the log every `ReportSeconds` seconds |

## Safety and compatibility

- Before changing anything, the plugin checks every patch site: each call must be there exactly once, with the
  expected target. If another mod changed it, that patch is skipped and the log says why.
- Tested on Steam 1.4.0.525 with xNVSE, installed with Mod Organizer 2, together with NVTF, JIP LN NVSE,
  JohnnyGuitar NVSE, ShowOff xNVSE, lStewieAl's Tweaks, lStewieAl's Engine Optimizations, Mod Limit Fix,
  Yvile's Crash Logger, Cell Offset Generator and the FNV 4GB Patcher: every repair installed, none was skipped.
- Not yet tested with heap replacers or large mod lists. Reports are welcome.
- It has been tested on one PC. Back up your saves.

## Reporting a problem

Send `Data\NVSE\Plugins\MultithreadedPhysicsNV.log` (written fresh every launch) and say what happened just before.
After a crash or freeze, the log contains a `CRASH` or `FREEZE?` block with the details needed to find the cause.
To check whether a problem comes from this plugin, set `Enabled=0` and try again.

## Building from source

You need Visual Studio 2022 or the Build Tools for Visual Studio, with the **Desktop development with C++** workload.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1 -Install "<Fallout New Vegas folder>"
```

This builds `out\MultithreadedPhysicsNV.dll` and copies it to `Data\NVSE\Plugins` (the ini only if none is there).

## Credits and license

- *Multithreaded Physics NG* for Skyrim Special Edition, by ProxyTwisted (nexusmods.com/skyrimspecialedition/mods/200921):
  the original repairs this plugin ports (GPL-3.0).
- The FNV decomp project (github.com/momusdigital/fnv_decomp): the addresses and code this plugin is checked against.
- The xNVSE team.

Licensed under the GNU General Public License v3; see `LICENSE`. The full source code is on GitHub:
https://github.com/sygalll/MultithreadedPhysicsNV
