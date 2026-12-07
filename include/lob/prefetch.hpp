#pragma once

#if defined(_MSC_VER) && !defined(__clang__)
#include <xmmintrin.h>
#endif

namespace lob {

// Software prefetch: ask the CPU to start loading the cache line holding `p`
// into L1 without waiting for it. It is only a hint: it never faults (even on
// a bad address), never blocks, and has no visible effect except timing.
//
// On x86 with GCC/Clang this is inline asm rather than __builtin_prefetch:
// GCC 13 at -O2/-O3 silently deleted every __builtin_prefetch in the
// benchmark's hot loop (kept at -O1, and in small test files). `asm volatile`
// can't be removed. The "m" operand only names the address: nothing is loaded.
inline void prefetch(const void* p) noexcept {
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    asm volatile("prefetcht0 %0" : : "m"(*static_cast<const char*>(p)));
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(p, 0 /*read*/, 3 /*keep in all cache levels*/);
#elif defined(_MSC_VER)
    _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#else
    (void)p;
#endif
}

}  // namespace lob
