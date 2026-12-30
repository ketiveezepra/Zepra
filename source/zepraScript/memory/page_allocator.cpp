// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_allocator.cpp
 * @brief Page-based memory allocator for large allocations
 * 
 * Provides efficient allocation of memory in page-sized chunks
 * for the garbage collector and large object storage.
 */

#include "config.hpp"
#include "memory/reserved_memory.hpp"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <mutex>
#include <new>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#if ZEPRA_PLATFORM_POSIX
#include <unistd.h>
#endif
#endif

namespace Zepra::Memory {

// =============================================================================
// PageAllocator - Allocates memory in page-sized chunks
// =============================================================================

class PageAllocator {
public:
    // Standard page size (4KB on most systems)
    static constexpr size_t PAGE_SIZE = 4096;
    
    /**
     * @brief Get the singleton instance
     */
    static PageAllocator& instance() {
        static PageAllocator allocator;
        return allocator;
    }
    
    /**
     * @brief Allocate a single page
     * @return Pointer to allocated page, or nullptr on failure
     */
    void* allocatePage() {
        return allocatePages(1);
    }
    
    /**
     * @brief Allocate multiple contiguous pages
     * @param count Number of pages to allocate
     * @return Pointer to allocated pages, or nullptr on failure
     */
    void* allocatePages(size_t count) {
        if (count == 0) return nullptr;
        
        size_t size = count * PAGE_SIZE;
        void* ptr = nullptr;
        
#ifdef _WIN32
        ptr = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
        ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, 
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr == MAP_FAILED) ptr = nullptr;
#endif
        
        if (ptr) {
            std::lock_guard<std::mutex> lock(mutex_);
            allocations_.push_back({ptr, size});
            totalAllocated_ += size;
        }
        
        return ptr;
    }
    
    /**
     * @brief Free a single page
     * @param page Pointer to page to free
     */
    void freePage(void* page) {
        freePages(page, 1);
    }
    
    /**
     * @brief Free multiple contiguous pages
     * @param pages Pointer to first page
     * @param count Number of pages to free
     */
    void freePages(void* pages, size_t count) {
        if (!pages || count == 0) return;
        
        size_t size = count * PAGE_SIZE;
        
#ifdef _WIN32
        VirtualFree(pages, 0, MEM_RELEASE);
#else
        munmap(pages, size);
#endif
        
        std::lock_guard<std::mutex> lock(mutex_);
        // Remove from tracking
        for (auto it = allocations_.begin(); it != allocations_.end(); ++it) {
            if (it->ptr == pages) {
                totalAllocated_ -= it->size;
                allocations_.erase(it);
                break;
            }
        }
    }
    
    /**
     * @brief Get system page size
     */
    static size_t pageSize() {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return si.dwPageSize;
#else
        return static_cast<size_t>(sysconf(_SC_PAGESIZE));
#endif
    }
    
    /**
     * @brief Total bytes allocated
     */
    size_t totalAllocated() const { return totalAllocated_; }
    
    /**
     * @brief Number of allocations
     */
    size_t allocationCount() const { return allocations_.size(); }
    
private:
    PageAllocator() = default;
    ~PageAllocator() {
        // Free all remaining allocations
        for (const auto& alloc : allocations_) {
#ifdef _WIN32
            VirtualFree(alloc.ptr, 0, MEM_RELEASE);
#else
            munmap(alloc.ptr, alloc.size);
#endif
        }
    }
    
    PageAllocator(const PageAllocator&) = delete;
    PageAllocator& operator=(const PageAllocator&) = delete;
    
    struct Allocation {
        void* ptr;
        size_t size;
    };
    
    std::vector<Allocation> allocations_;
    size_t totalAllocated_ = 0;
    std::mutex mutex_;
};

// =============================================================================
// Free Functions for C-style API
// =============================================================================

void* allocatePage() {
    return PageAllocator::instance().allocatePage();
}

void* allocatePages(size_t count) {
    return PageAllocator::instance().allocatePages(count);
}

void freePage(void* page) {
    PageAllocator::instance().freePage(page);
}

void freePages(void* pages, size_t count) {
    PageAllocator::instance().freePages(pages, count);
}

size_t getPageSize() {
    return PageAllocator::pageSize();
}

// =============================================================================
// ReservedMemory - address space whose pages come with first use
// (memory/reserved_memory.hpp; the VM's stacks)
// =============================================================================

#if defined(__linux__)

namespace {
size_t systemPageSize() {
    static const size_t page = [] {
        long v = sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<size_t>(v) : static_cast<size_t>(4096);
    }();
    return page;
}
}

ReservedMemory::ReservedMemory(size_t bytes) : size_(bytes) {
    // Address space only: a page is taken from the system when it is first
    // written, and not counted against the commit limit before
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
#if defined(MADV_NOHUGEPAGE)
    // Where the system uses huge pages for everything, the first write would take
    // 2 MB, and release() would leave the part above the used range behind
    madvise(p, bytes, MADV_NOHUGEPAGE);
#endif
    data_ = p;
}

ReservedMemory::~ReservedMemory() {
    munmap(data_, size_);
}

void ReservedMemory::release(size_t from, size_t to) {
    const size_t page = systemPageSize();
    from = (from + page - 1) / page * page;
    if (to > size_) to = size_;
    to = to / page * page;
    if (from < to) madvise(static_cast<char*>(data_) + from, to - from, MADV_DONTNEED);
}

size_t ReservedMemory::residentBytes() const {
    // Not mincore(): it also counts the pages that were only read, which all
    // show the system's one zero page and take no memory. The page map marks
    // what is this process's own, in memory or swapped out.
    constexpr uint64_t kOwn = uint64_t(1) << 56, kSwapped = uint64_t(1) << 62;
    const size_t page = systemPageSize();
    std::vector<uint64_t> entries((size_ + page - 1) / page);
    const int map = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (map < 0) return 0;
    char* const to = reinterpret_cast<char*>(entries.data());
    const size_t bytes = entries.size() * sizeof(uint64_t);
    const off_t from = static_cast<off_t>(reinterpret_cast<uintptr_t>(data_) / page * sizeof(uint64_t));
    for (size_t done = 0; done < bytes;) {
        const ssize_t got = pread(map, to + done, bytes - done, from + static_cast<off_t>(done));
        if (got <= 0) break;
        done += static_cast<size_t>(got);
    }
    close(map);
    size_t resident = 0;
    for (const uint64_t entry : entries) resident += (entry & (kOwn | kSwapped)) ? page : 0;
    return resident;
}

#else

// No mapping calls here: a block that is not written up front, as the
// vector's reserve() this replaced was
ReservedMemory::ReservedMemory(size_t bytes) : size_(bytes) {
    data_ = std::malloc(bytes);
    if (!data_) throw std::bad_alloc();
}

ReservedMemory::~ReservedMemory() {
    std::free(data_);
}

void ReservedMemory::release(size_t, size_t) {}

size_t ReservedMemory::residentBytes() const { return 0; }

#endif

} // namespace Zepra::Memory
