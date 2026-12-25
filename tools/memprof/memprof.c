// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Sampling heap profiler for LD_PRELOAD. Samples about one allocation per
// MEMPROF_RATE bytes (default 64 KB) with its call stack, keeps the sampled
// blocks that are still live, and on request writes live bytes by stack.
//
// Active only in a process whose executable name is MEMPROF_EXE.
// A request is a file MEMPROF_DIR/req-NAME; the answer is MEMPROF_DIR/dump-NAME.txt
// (lines "weight_bytes count addr addr ..."), dump-NAME.maps (a copy of /proc/self/maps) and
// dump-NAME.info (malloc's in-use and free totals, and /proc/self/smaps_rollup).
// MEMPROF_EVERY=N also dumps every N seconds (dump-auto-001...). MEMPROF_RATE=huge
// samples nothing: the .info totals of an undisturbed run.
//
// MEMPROF_PEAK_MB=N dumps (dump-peak-MB, with .smaps) when RSS passes N MB, and
// again at each 25 % more: for peaks too short for the timed dumps.
//
// MEMPROF_PAGES=1 also marks where every live block starts (a bitmap, no lock),
// and each dump scores the resident pages of the heap by how full they are:
// dump-NAME.pages (pages by fill, and the block sizes on nearly empty pages) and
// dump-NAME.sparse.txt (as dump-NAME.txt, weighted by the bytes of nearly empty
// pages each sampled block holds: a page's 4096 bytes split among its blocks).
#define _GNU_SOURCE
#include <dirent.h>
#include <malloc.h>
#include <math.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FRAMES 28
#define PTR_SLOTS (1u << 22)   // live sampled blocks
#define STACK_SLOTS (1u << 18) // distinct stacks

typedef struct { uintptr_t ptr; uint64_t weight; uint32_t stack; uint32_t size; } Live;
typedef struct { uint64_t hash; uint32_t depth; void* pc[FRAMES]; } Stack;

static void* (*real_malloc)(size_t);
static void (*real_free)(void*);
static void* (*real_calloc)(size_t, size_t);
static void* (*real_realloc)(void*, size_t);
static int (*real_posix_memalign)(void**, size_t, size_t);
static void* (*real_aligned_alloc)(size_t, size_t);
static void* (*real_memalign)(size_t, size_t);

static int active;
static uint64_t rate = 65536;
static Live* live;
static Stack* stacks;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int busy;
static __thread int64_t countdown;
static __thread int countdownSet;
static const char* dir;

// Pages mode: one bit per 16 bytes of address space, set where a live block
// starts; a leaf covers 4 MB, made on first use
#define LEAF_SHIFT 22
#define ROOT_SLOTS (1ul << (47 - LEAF_SHIFT))
#define LEAF_WORDS ((1ul << LEAF_SHIFT) / 16 / 64)
static int pagesMode;
static _Atomic(_Atomic uint64_t*)* root;

static _Atomic uint64_t* leafFor(uintptr_t p, int make) {
    uintptr_t i = p >> LEAF_SHIFT;
    if (i >= ROOT_SLOTS) return 0;
    _Atomic uint64_t* leaf = atomic_load_explicit(&root[i], memory_order_acquire);
    if (leaf || !make) return leaf;
    _Atomic uint64_t* fresh = mmap(0, LEAF_WORDS * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fresh == MAP_FAILED) return 0;
    _Atomic uint64_t* expected = 0;
    if (!atomic_compare_exchange_strong(&root[i], &expected, fresh)) {
        munmap((void*)fresh, LEAF_WORDS * 8);
        return expected;
    }
    return fresh;
}

static void mark(void* p) {
    if (!pagesMode || !p) return;
    _Atomic uint64_t* leaf = leafFor((uintptr_t)p, 1);
    if (!leaf) return;
    uintptr_t bit = ((uintptr_t)p & ((1ul << LEAF_SHIFT) - 1)) >> 4;
    atomic_fetch_or_explicit(&leaf[bit >> 6], 1ull << (bit & 63), memory_order_relaxed);
}

static void unmark(void* p) {
    if (!pagesMode || !p) return;
    _Atomic uint64_t* leaf = leafFor((uintptr_t)p, 0);
    if (!leaf) return;
    uintptr_t bit = ((uintptr_t)p & ((1ul << LEAF_SHIFT) - 1)) >> 4;
    atomic_fetch_and_explicit(&leaf[bit >> 6], ~(1ull << (bit & 63)), memory_order_relaxed);
}

// dlsym's own calloc during setup
static char boot[65536];
static size_t bootUsed;
static int booting;

static uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}

// The bytes until the next sample: exponential with mean `rate`, so a program
// that allocates in a fixed pattern is not sampled in step with it
static __thread uint64_t rng;
static int64_t nextGap(void) {
    if (!rng) rng = mix((uintptr_t)&rng ^ (uint64_t)getpid() << 32) | 1;
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    double u = ((rng >> 11) + 0.5) / 9007199254740992.0;  // (0, 1)
    double gap = -log(u) * (double)rate;
    return gap < 1 ? 1 : gap > 9e18 ? (int64_t)9e18 : (int64_t)gap;
}

static uint32_t stackId(void** pc, int depth) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < depth; ++i) h = mix(h ^ (uintptr_t)pc[i]);
    if (h == 0) h = 1;
    uint32_t i = (uint32_t)h & (STACK_SLOTS - 1);
    for (;;) {
        if (stacks[i].hash == h) return i;
        if (stacks[i].hash == 0) {
            stacks[i].hash = h;
            stacks[i].depth = (uint32_t)depth;
            memcpy(stacks[i].pc, pc, sizeof(void*) * (size_t)depth);
            return i;
        }
        i = (i + 1) & (STACK_SLOTS - 1);
    }
}

static void sample(void* p, size_t size) {
    if (!p || !active || busy) return;
    mark(p);
    if (!countdownSet) { countdownSet = 1; countdown = nextGap(); }  // a new thread
    countdown -= (int64_t)size;
    if (countdown > 0) return;
    // The block stands for the bytes since the last sample (at least its own size)
    uint64_t weight = size > rate ? size : rate;
    countdown = nextGap();
    busy = 1;
    void* pc[FRAMES + 2];
    int depth = backtrace(pc, FRAMES + 2) - 2;
    if (depth < 0) depth = 0;
    pthread_mutex_lock(&lock);
    uint32_t sid = stackId(pc + 2, depth);
    uint32_t i = (uint32_t)mix((uintptr_t)p) & (PTR_SLOTS - 1);
    while (live[i].ptr != 0 && live[i].ptr != 1) i = (i + 1) & (PTR_SLOTS - 1);
    live[i] = (Live){(uintptr_t)p, weight, sid, size > 0xffffffffu ? 0xffffffffu : (uint32_t)size};
    pthread_mutex_unlock(&lock);
    busy = 0;
}

static void unsample(void* p) {
    if (!p || !active) return;
    unmark(p);
    pthread_mutex_lock(&lock);
    uint32_t i = (uint32_t)mix((uintptr_t)p) & (PTR_SLOTS - 1);
    while (live[i].ptr != 0) {
        if (live[i].ptr == (uintptr_t)p) { live[i].ptr = 1; break; }  // 1: deleted
        i = (i + 1) & (PTR_SLOTS - 1);
    }
    pthread_mutex_unlock(&lock);
}

// Pages mode: resident heap pages by how full they are
typedef struct { uintptr_t page; uint32_t bytes; uint32_t blocks; } PageFill;
#define PAGE_SLOTS (1u << 23)
static PageFill* pageFill;

static PageFill* fillOf(uintptr_t page, int make) {
    uint32_t i = (uint32_t)mix(page) & (PAGE_SLOTS - 1);
    for (;;) {
        if (pageFill[i].page == page) return &pageFill[i];
        if (pageFill[i].page == 0) {
            if (!make) return 0;
            pageFill[i].page = page;
            return &pageFill[i];
        }
        i = (i + 1) & (PAGE_SLOTS - 1);
    }
}

static int sizeClass(size_t usable) {
    int c = 0;
    while (c < 20 && (16ul << c) < usable) c++;
    return c;  // up to 16 << c bytes
}

static void scanPages(const char* name) {
    char path[4096];
    if (!pageFill) pageFill = mmap(0, sizeof(PageFill) * PAGE_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    memset(pageFill, 0, sizeof(PageFill) * PAGE_SLOTS);
    // Every marked block, by the pages it covers (mmapped chunks left out: their own mappings)
    uint64_t blocks = 0, liveBytes = 0;
    for (uintptr_t r = 0; r < ROOT_SLOTS; ++r) {
        _Atomic uint64_t* leaf = atomic_load_explicit(&root[r], memory_order_acquire);
        if (!leaf) continue;
        for (uintptr_t w = 0; w < LEAF_WORDS; ++w) {
            uint64_t bits = atomic_load_explicit(&leaf[w], memory_order_relaxed);
            while (bits) {
                int b = __builtin_ctzll(bits);
                bits &= bits - 1;
                uintptr_t p = (r << LEAF_SHIFT) + ((w * 64 + (uintptr_t)b) << 4);
                size_t header = ((size_t*)p)[-1];
                if (header & 2) continue;  // mmapped
                size_t usable = malloc_usable_size((void*)p);
                if (usable == 0 || usable > (64ul << 20)) continue;
                blocks++; liveBytes += usable;
                for (uintptr_t a = p; a < p + usable;) {
                    uintptr_t page = a & ~4095ul, end = page + 4096 < p + usable ? page + 4096 : p + usable;
                    PageFill* f = fillOf(page, 1);
                    f->bytes += (uint32_t)(end - a);
                    if (a == p) f->blocks++;
                    a = end;
                }
            }
        }
    }
    // Resident pages of the mappings that hold blocks
    static const char* bucketNames[] = {"0 (free, held)", "under 10 %", "10-25 %", "25-50 %", "50-75 %", "75-100 %"};
    uint64_t bucket[6] = {0}, bucketLive[6] = {0};
    uint64_t sparseBlocks[21] = {0}, sparseBlockBytes[21] = {0};
    FILE* maps = fopen("/proc/self/maps", "r");
    char line[8192];
    unsigned char* vec = 0; size_t vecSize = 0;
    while (maps && fgets(line, sizeof line, maps)) {
        uintptr_t lo, hi; char perms[8]; char pathName[4096] = "";
        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %4095s", &lo, &hi, perms, pathName) < 3) continue;
        if (strncmp(perms, "rw", 2) != 0) continue;
        if (pathName[0] && strcmp(pathName, "[heap]") != 0) continue;
        // Holds a marked block?
        int holds = 0;
        for (uintptr_t r = lo >> LEAF_SHIFT; r <= (hi - 1) >> LEAF_SHIFT && !holds; ++r) {
            _Atomic uint64_t* leaf = r < ROOT_SLOTS ? atomic_load_explicit(&root[r], memory_order_acquire) : 0;
            if (!leaf) continue;
            uintptr_t from = r == lo >> LEAF_SHIFT ? (lo & ((1ul << LEAF_SHIFT) - 1)) >> 10 : 0;
            uintptr_t to = r == (hi - 1) >> LEAF_SHIFT ? (((hi - 1) & ((1ul << LEAF_SHIFT) - 1)) >> 10) + 1 : LEAF_WORDS;
            for (uintptr_t w = from; w < to; ++w) if (atomic_load_explicit(&leaf[w], memory_order_relaxed)) { holds = 1; break; }
        }
        if (!holds) continue;
        size_t pages = (hi - lo) / 4096;
        if (pages > vecSize) { free(vec); vec = malloc(pages); vecSize = pages; }
        if (!vec || mincore((void*)lo, hi - lo, vec) != 0) continue;
        for (size_t i = 0; i < pages; ++i) {
            if (!(vec[i] & 1)) continue;
            PageFill* f = fillOf(lo + i * 4096, 0);
            uint32_t bytes = f ? (f->bytes > 4096 ? 4096 : f->bytes) : 0;
            int k = bytes == 0 ? 0 : bytes < 410 ? 1 : bytes < 1024 ? 2 : bytes < 2048 ? 3 : bytes < 3072 ? 4 : 5;
            bucket[k]++; bucketLive[k] += bytes;
            if (f && k >= 1 && k <= 2) f->blocks |= 0x80000000u;  // nearly empty
        }
    }
    if (maps) fclose(maps);
    free(vec);
    // Block sizes on the nearly empty pages (by start page)
    for (uintptr_t r = 0; r < ROOT_SLOTS; ++r) {
        _Atomic uint64_t* leaf = atomic_load_explicit(&root[r], memory_order_acquire);
        if (!leaf) continue;
        for (uintptr_t w = 0; w < LEAF_WORDS; ++w) {
            uint64_t bits = atomic_load_explicit(&leaf[w], memory_order_relaxed);
            while (bits) {
                int b = __builtin_ctzll(bits);
                bits &= bits - 1;
                uintptr_t p = (r << LEAF_SHIFT) + ((w * 64 + (uintptr_t)b) << 4);
                PageFill* f = fillOf(p & ~4095ul, 0);
                if (!f || !(f->blocks & 0x80000000u)) continue;
                if (((size_t*)p)[-1] & 2) continue;
                size_t usable = malloc_usable_size((void*)p);
                if (usable == 0 || usable > (64ul << 20)) continue;
                int c = sizeClass(usable);
                sparseBlocks[c]++; sparseBlockBytes[c] += usable;
            }
        }
    }
    snprintf(path, sizeof path, "%s/dump-%s.pages", dir, name);
    FILE* out = fopen(path, "w");
    if (!out) return;
    fprintf(out, "marked_blocks %llu\nmarked_mb %.1f\n", (unsigned long long)blocks, liveBytes / 1048576.0);
    fprintf(out, "# resident heap pages by fill: pages MB live_MB\n");
    for (int k = 0; k < 6; ++k)
        fprintf(out, "fill %-16s %8llu %8.1f %8.1f\n", bucketNames[k], (unsigned long long)bucket[k], bucket[k] * 4096 / 1048576.0, bucketLive[k] / 1048576.0);
    fprintf(out, "# blocks starting on pages under 25 %% full, by usable size: up_to_bytes blocks MB\n");
    for (int c = 0; c <= 20; ++c)
        if (sparseBlocks[c]) fprintf(out, "size %8lu %10llu %8.1f\n", 16ul << c, (unsigned long long)sparseBlocks[c], sparseBlockBytes[c] / 1048576.0);
    fclose(out);
}

static pthread_mutex_t dumpLock = PTHREAD_MUTEX_INITIALIZER;
static void dump(const char* name) {
    busy = 1;
    pthread_mutex_lock(&dumpLock);
    char path[4096];
    // The blocks first: a short peak is gone by the time the other files are written
    // Sum by stack
    uint64_t* bytes = mmap(0, sizeof(uint64_t) * STACK_SLOTS * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t* count = bytes + STACK_SLOTS;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < PTR_SLOTS; ++i) {
        if (live[i].ptr > 1) { bytes[live[i].stack] += live[i].weight; count[live[i].stack]++; }
    }
    snprintf(path, sizeof path, "%s/dump-%s.txt", dir, name);
    FILE* out = fopen(path, "w");
    for (uint32_t s = 0; out && s < STACK_SLOTS; ++s) {
        if (!bytes[s]) continue;
        fprintf(out, "%llu %llu", (unsigned long long)bytes[s], (unsigned long long)count[s]);
        for (uint32_t f = 0; f < stacks[s].depth; ++f) fprintf(out, " %p", stacks[s].pc[f]);
        fputc('\n', out);
    }
    // fclose frees, and free takes the lock
    pthread_mutex_unlock(&lock);
    if (out) fclose(out);
    snprintf(path, sizeof path, "%s/dump-%s.maps", dir, name);
    FILE* in = fopen("/proc/self/maps", "r");
    out = fopen(path, "w");
    if (in && out) {
        char buf[8192]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    }
    if (in) fclose(in);
    if (out) fclose(out);
    snprintf(path, sizeof path, "%s/dump-%s.info", dir, name);
    out = fopen(path, "w");
    if (out) {
        struct mallinfo2 mi = mallinfo2();
        fprintf(out, "malloc_in_use_mb %.1f\nmalloc_free_mb %.1f\nmalloc_mmapped_mb %.1f\n",
                mi.uordblks / 1048576.0, mi.fordblks / 1048576.0, mi.hblkhd / 1048576.0);
        in = fopen("/proc/self/smaps_rollup", "r");
        char buf[8192]; size_t n;
        while (in && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        if (in) fclose(in);
        fclose(out);
    }
    if (pagesMode) scanPages(name);
    if (pagesMode) {
        // The nearly empty pages' bytes, split among their blocks, by the sampled ones' stacks
        memset(bytes, 0, sizeof(uint64_t) * STACK_SLOTS * 2);
        pthread_mutex_lock(&lock);
        for (uint32_t i = 0; i < PTR_SLOTS; ++i) {
            if (live[i].ptr <= 1) continue;
            PageFill* f = fillOf(live[i].ptr & ~4095ul, 0);
            if (!f || !(f->blocks & 0x80000000u)) continue;
            uint32_t k = f->blocks & 0x7fffffffu;
            if (!k) continue;
            double scale = live[i].size && live[i].size < rate ? (double)rate / live[i].size : 1.0;
            bytes[live[i].stack] += (uint64_t)(4096.0 / k * scale);
            count[live[i].stack]++;
        }
        snprintf(path, sizeof path, "%s/dump-%s.sparse.txt", dir, name);
        out = fopen(path, "w");
        for (uint32_t s = 0; out && s < STACK_SLOTS; ++s) {
            if (!bytes[s]) continue;
            fprintf(out, "%llu %llu", (unsigned long long)bytes[s], (unsigned long long)count[s]);
            for (uint32_t f = 0; f < stacks[s].depth; ++f) fprintf(out, " %p", stacks[s].pc[f]);
            fputc('\n', out);
        }
        pthread_mutex_unlock(&lock);
        if (out) fclose(out);
    }
    munmap(bytes, sizeof(uint64_t) * STACK_SLOTS * 2);
    pthread_mutex_unlock(&dumpLock);
    busy = 0;
}

static void copyFile(const char* from, const char* name, const char* ext) {
    char path[4096], buf[65536];
    snprintf(path, sizeof path, "%s/dump-%s.%s", dir, name, ext);
    int in = open(from, O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ssize_t n;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) break;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
}

// MEMPROF_PEAK_MB=N: a dump (and smaps) when RSS first passes N MB, then each 25 % more.
// Looks every 2 ms, so it catches peaks far shorter than MEMPROF_EVERY's second.
static void* peakWatcher(void* arg) {
    busy = 1;
    double next = atof((const char*)arg);
    int statm = open("/proc/self/statm", O_RDONLY);
    while (statm >= 0) {
        usleep(2000);
        char buf[128];
        ssize_t n = pread(statm, buf, sizeof buf - 1, 0);
        if (n <= 0) continue;
        buf[n] = 0;
        unsigned long size = 0, rss = 0;
        if (sscanf(buf, "%lu %lu", &size, &rss) != 2) continue;
        double mb = rss * 4096.0 / 1048576.0;
        if (mb < next) continue;
        char nm[32];
        snprintf(nm, sizeof nm, "peak-%05.0f", mb);
        dump(nm);
        busy = 1;
        copyFile("/proc/self/smaps", nm, "smaps");
        while (next <= mb) next *= 1.25;
    }
    return 0;
}

static void* watcher(void* arg) {
    (void)arg;
    busy = 1;  // this thread's own allocations are not the program's
    unsigned every = getenv("MEMPROF_EVERY") ? (unsigned)atoi(getenv("MEMPROF_EVERY")) : 0, ticks = 0, n_auto = 0;
    for (;;) {
        usleep(200000);
        if (every && ++ticks % (every * 5) == 0) {
            char nm[32];
            snprintf(nm, sizeof nm, "auto-%03u", ++n_auto);
            dump(nm);
            busy = 1;
        }
        DIR* d = opendir(dir);
        if (!d) continue;
        struct dirent* e;
        char names[16][256]; int n = 0;
        while ((e = readdir(d)) && n < 16) {
            if (strncmp(e->d_name, "req-", 4) == 0) snprintf(names[n++], 256, "%s", e->d_name + 4);
        }
        closedir(d);
        for (int i = 0; i < n; ++i) {
            char path[4096 + 512];
            snprintf(path, sizeof path, "%s/req-%s", dir, names[i]);
            unlink(path);
            dump(names[i]);
            busy = 1;
        }
    }
    return 0;
}

static void setup(void) {
    booting = 1;
    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_free = dlsym(RTLD_NEXT, "free");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    real_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    real_aligned_alloc = dlsym(RTLD_NEXT, "aligned_alloc");
    real_memalign = dlsym(RTLD_NEXT, "memalign");
    booting = 0;
}

__attribute__((constructor)) static void init(void) {
    if (!real_malloc) setup();
    const char* exe = getenv("MEMPROF_EXE");
    dir = getenv("MEMPROF_DIR");
    if (!exe || !dir) return;
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0) return;
    self[n] = 0;
    const char* base = strrchr(self, '/');
    if (strcmp(base ? base + 1 : self, exe) != 0) return;
    if (getenv("MEMPROF_RATE")) rate = strtoull(getenv("MEMPROF_RATE"), 0, 10);
    if (getenv("MEMPROF_PAGES") && atoi(getenv("MEMPROF_PAGES"))) {
        root = mmap(0, sizeof(void*) * ROOT_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        pagesMode = root != MAP_FAILED;
    }
    live = mmap(0, sizeof(Live) * PTR_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    stacks = mmap(0, sizeof(Stack) * STACK_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void* warm[4];
    busy = 1; backtrace(warm, 4); busy = 0;  // loads libgcc before sampling starts
    countdown = (int64_t)rate;
    pthread_t t;
    pthread_create(&t, 0, watcher, 0);
    if (getenv("MEMPROF_PEAK_MB")) pthread_create(&t, 0, peakWatcher, getenv("MEMPROF_PEAK_MB"));
    active = 1;
}

static int inBoot(void* p) { return (char*)p >= boot && (char*)p < boot + sizeof boot; }

void* malloc(size_t size) {
    if (!real_malloc) {
        if (booting) { void* p = boot + bootUsed; bootUsed += (size + 15) & ~15ul; return p; }
        setup();
    }
    void* p = real_malloc(size);
    sample(p, size);
    return p;
}

void* calloc(size_t n, size_t size) {
    if (!real_calloc) {
        if (booting) { void* p = boot + bootUsed; bootUsed += (n * size + 15) & ~15ul; memset(p, 0, n * size); return p; }
        setup();
    }
    void* p = real_calloc(n, size);
    sample(p, n * size);
    return p;
}

void free(void* p) {
    if (!p || inBoot(p)) return;
    unsample(p);
    real_free(p);
}

void* realloc(void* p, size_t size) {
    if (!real_realloc) setup();
    if (inBoot(p)) { void* q = real_malloc(size); memcpy(q, p, size); return q; }
    unsample(p);
    void* q = real_realloc(p, size);
    sample(q, size);
    return q;
}

int posix_memalign(void** out, size_t align, size_t size) {
    if (!real_posix_memalign) setup();
    int r = real_posix_memalign(out, align, size);
    if (r == 0) sample(*out, size);
    return r;
}

void* aligned_alloc(size_t align, size_t size) {
    if (!real_aligned_alloc) setup();
    void* p = real_aligned_alloc(align, size);
    sample(p, size);
    return p;
}

void* memalign(size_t align, size_t size) {
    if (!real_memalign) setup();
    void* p = real_memalign(align, size);
    sample(p, size);
    return p;
}
