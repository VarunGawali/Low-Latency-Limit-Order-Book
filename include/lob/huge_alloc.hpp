#pragma once

// Large-page memory for the book's big fixed-size arrays (order pool, id map,
// price ladders).
//
// Why: with 4 KB pages, ~100 MB of randomly accessed memory spans ~25,000
// pages, far more than the TLB holds, so many loads first pay for a page-table
// walk (VTune measured ~1 walk per operation in v2). A 2 MB page covers 512x
// more memory per TLB entry.
//
//   Linux:   mmap + madvise(MADV_HUGEPAGE): transparent huge pages, no setup
//            needed when THP is in "madvise" or "always" mode.
//   Windows: VirtualAlloc(MEM_LARGE_PAGES): needs the "Lock pages in memory"
//            user right (SeLockMemoryPrivilege). Without it, falls back.
//
// Every region is zero-filled and pre-faulted (touched) at allocation, so page
// faults happen at startup instead of on the hot path. Set the environment
// variable LOB_NO_LARGE_PAGES=1 to force normal pages (A/B measurements).

#include <cstddef>
#include <new>
#include <type_traits>

namespace lob {

struct MemoryRegion {
    void*       ptr = nullptr;
    std::size_t bytes = 0;
    bool        large_pages = false;  // Linux: huge pages requested via madvise
};

MemoryRegion allocate_region(std::size_t bytes);
void free_region(const MemoryRegion& r) noexcept;

// Fixed-size array of trivially destructible T in a (possibly large-page) region.
template <class T>
class HugeArray {
    static_assert(std::is_trivially_destructible_v<T>, "HugeArray never runs destructors");

public:
    explicit HugeArray(std::size_t n) : n_(n), region_(allocate_region(n * sizeof(T))) {
        if (region_.ptr == nullptr) throw std::bad_alloc();
        data_ = static_cast<T*>(region_.ptr);
        for (std::size_t i = 0; i < n_; ++i) new (data_ + i) T();
    }
    ~HugeArray() { free_region(region_); }
    HugeArray(const HugeArray&) = delete;
    HugeArray& operator=(const HugeArray&) = delete;

    T& operator[](std::size_t i) noexcept { return data_[i]; }
    const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return n_; }
    bool large_pages() const noexcept { return region_.large_pages; }

private:
    std::size_t n_;
    MemoryRegion region_;
    T* data_ = nullptr;
};

}  // namespace lob
