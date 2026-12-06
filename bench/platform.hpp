#pragma once

// Benchmark-only OS helpers: pin the measuring thread to one core and raise
// its priority, so the scheduler migrating or preempting it pollutes the
// tail-latency numbers less.

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace bench {

inline bool pin_current_thread(unsigned core) {
#if defined(_WIN32)
    const bool pinned = SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core) != 0;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    return pinned;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    (void)core;
    return false;
#endif
}

// Raise the whole process's scheduling class (Windows HIGH_PRIORITY_CLASS,
// no admin rights needed) so ordinary processes preempt it less often.
inline bool raise_process_priority() {
#if defined(_WIN32)
    return SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS) != 0;
#else
    return false;
#endif
}

}  // namespace bench
