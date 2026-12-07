#include "lob/huge_alloc.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace lob {

namespace {

constexpr std::size_t kSmallPage = 4096;
constexpr std::size_t kHugePage = std::size_t{2} << 20;

bool large_pages_disabled() {
    const char* v = std::getenv("LOB_NO_LARGE_PAGES");
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

std::size_t round_up(std::size_t n, std::size_t to) { return (n + to - 1) / to * to; }

// Touch one byte per small page so the OS maps every page now (startup), not
// on the first access in the hot path.
void prefault(void* p, std::size_t bytes) {
    auto* b = static_cast<volatile char*>(p);
    for (std::size_t off = 0; off < bytes; off += kSmallPage) b[off] = 0;
}

#if defined(_WIN32)
// Large pages need SeLockMemoryPrivilege. It must be granted to the user
// ("Lock pages in memory" in secpol.msc) and then enabled in our token.
bool enable_lock_memory_privilege() {
    static const bool ok = [] {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        bool good = LookupPrivilegeValueA(nullptr, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid) &&
                    AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr) &&
                    GetLastError() == ERROR_SUCCESS;  // ERROR_NOT_ALL_ASSIGNED: user lacks the right
        CloseHandle(token);
        return good;
    }();
    return ok;
}
#endif

}  // namespace

MemoryRegion allocate_region(std::size_t bytes) {
    MemoryRegion r;
    if (bytes == 0) bytes = 1;
    const bool want_large = !large_pages_disabled() && bytes >= kHugePage / 2;

#if defined(_WIN32)
    if (want_large) {
        const std::size_t lp = GetLargePageMinimum();
        if (lp != 0 && enable_lock_memory_privilege()) {
            const std::size_t sz = round_up(bytes, lp);
            void* p = VirtualAlloc(nullptr, sz, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
            if (p != nullptr) return {p, sz, true};  // large pages are committed, locked and zeroed
        }
    }
    const std::size_t sz = round_up(bytes, kSmallPage);
    void* p = VirtualAlloc(nullptr, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);  // zero-filled
    if (p != nullptr) prefault(p, sz);
    return {p, sz, false};

#elif defined(__linux__)
    // Over-allocate so the region can start on a 2 MB boundary (THP only backs
    // aligned 2 MB extents), then trim the slack.
    const std::size_t sz = want_large ? round_up(bytes, kHugePage) : round_up(bytes, kSmallPage);
    const std::size_t map_len = want_large ? sz + kHugePage : sz;
    void* raw = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return r;
    auto* base = static_cast<char*>(raw);
    if (want_large) {
        const auto addr = reinterpret_cast<std::uintptr_t>(base);
        auto* aligned = reinterpret_cast<char*>(round_up(addr, kHugePage));
        const std::size_t head = static_cast<std::size_t>(aligned - base);
        if (head > 0) munmap(base, head);
        const std::size_t tail = map_len - head - sz;
        if (tail > 0) munmap(aligned + sz, tail);
        base = aligned;
        r.large_pages = madvise(base, sz, MADV_HUGEPAGE) == 0;
    }
    prefault(base, sz);  // anonymous mappings are already zero-filled
    r.ptr = base;
    r.bytes = sz;
    return r;

#else
    const std::size_t sz = round_up(bytes, 64);
    void* p = std::aligned_alloc(64, sz);
    if (p != nullptr) std::memset(p, 0, sz);
    return {p, sz, false};
#endif
}

void free_region(const MemoryRegion& r) noexcept {
    if (r.ptr == nullptr) return;
#if defined(_WIN32)
    VirtualFree(r.ptr, 0, MEM_RELEASE);
#elif defined(__linux__)
    munmap(r.ptr, r.bytes);
#else
    std::free(r.ptr);
#endif
}

}  // namespace lob
