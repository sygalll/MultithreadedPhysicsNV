// Crash and freeze diagnostics for Multithreaded Physics NV.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdarg>
#include <cstddef>

// Defined in main.cpp: writes one line to MultithreadedPhysicsNV.log.
void LogV(const char* fmt, va_list a);

namespace dbg {

struct Settings {
    bool crashLog = true;      // unhandled-exception report with registers and a stack scan
    int freezeSeconds = 5;     // a physics step running this long is reported as a freeze (0 = off)
    const char* const* fireNames = nullptr;
    std::size_t fireCount = 0;
    CRITICAL_SECTION* listenerLock = nullptr;  // null when ListenerLock is off
};

void Init(const Settings& s);
void Reinstall();  // at DeferredInit: put the crash filter back on top if another module replaced it

// Called by the hooks in main.cpp.
void StepBegin(bool multithreaded);
void StepEnd();
void SetIslands(int islands, int largest);  // the world's active islands at the last step, for crash reports
void FireEnter(int index);
void FireLeave();

}  // namespace dbg
