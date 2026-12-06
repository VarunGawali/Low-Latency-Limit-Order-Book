#pragma once

// Cycle-accurate timing via the CPU timestamp counter (TSC).
//
// Why not std::chrono::steady_clock? On Windows it ticks every 100 ns, and on
// any OS a call costs tens of ns. Reading the TSC takes ~10-25 cycles and has
// sub-nanosecond resolution. Modern x86 CPUs have an "invariant" TSC that ticks
// at a constant rate regardless of frequency scaling, so ticks convert to ns
// with a single calibrated factor.

#include <chrono>
#include <cstdint>

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace lob::timing {

// The lfences stop the CPU from executing the TSC read out of order with the
// code being measured (rdtsc itself is not a serializing instruction).
inline std::uint64_t rdtsc() noexcept {
    _mm_lfence();
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
}

// Measure TSC ticks per nanosecond against steady_clock over a busy-wait window.
inline double calibrate_ticks_per_ns(std::chrono::milliseconds window = std::chrono::milliseconds(250)) {
    using Clock = std::chrono::steady_clock;
    const auto c0 = Clock::now();
    const auto t0 = rdtsc();
    while (Clock::now() - c0 < window) {
    }
    const auto c1 = Clock::now();
    const auto t1 = rdtsc();
    const double ns = std::chrono::duration<double, std::nano>(c1 - c0).count();
    return static_cast<double>(t1 - t0) / ns;
}

}  // namespace lob::timing
