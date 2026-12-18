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
#define _GNU_SOURCE
#include <dirent.h>
#include <malloc.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FRAMES 28
#define PTR_SLOTS (1u << 22)   // live sampled blocks
#define STACK_SLOTS (1u << 18) // distinct stacks

typedef struct { uintptr_t ptr; uint64_t weight; uint32_t stack; } Live;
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

// dlsym's own calloc during setup
static char boot[65536];
static size_t bootUsed;
static int booting;

static uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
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
    if (!countdownSet) { countdownSet = 1; countdown = (int64_t)rate; }  // a new thread
    countdown -= (int64_t)size;
    if (countdown > 0) return;
    // The block stands for the bytes since the last sample (at least its own size)
    uint64_t weight = size > rate ? size : rate;
    countdown = (int64_t)rate;
    busy = 1;
    void* pc[FRAMES + 2];
    int depth = backtrace(pc, FRAMES + 2) - 2;
    if (depth < 0) depth = 0;
    pthread_mutex_lock(&lock);
    uint32_t sid = stackId(pc + 2, depth);
    uint32_t i = (uint32_t)mix((uintptr_t)p) & (PTR_SLOTS - 1);
    while (live[i].ptr != 0 && live[i].ptr != 1) i = (i + 1) & (PTR_SLOTS - 1);
    live[i] = (Live){(uintptr_t)p, weight, sid};
    pthread_mutex_unlock(&lock);
    busy = 0;
}

static void unsample(void* p) {
    if (!p || !active) return;
    pthread_mutex_lock(&lock);
    uint32_t i = (uint32_t)mix((uintptr_t)p) & (PTR_SLOTS - 1);
    while (live[i].ptr != 0) {
        if (live[i].ptr == (uintptr_t)p) { live[i].ptr = 1; break; }  // 1: deleted
        i = (i + 1) & (PTR_SLOTS - 1);
    }
    pthread_mutex_unlock(&lock);
}

static void dump(const char* name) {
    busy = 1;
    char path[4096];
    snprintf(path, sizeof path, "%s/dump-%s.maps", dir, name);
    FILE* in = fopen("/proc/self/maps", "r");
    FILE* out = fopen(path, "w");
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
    // Sum by stack
    uint64_t* bytes = mmap(0, sizeof(uint64_t) * STACK_SLOTS * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t* count = bytes + STACK_SLOTS;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < PTR_SLOTS; ++i) {
        if (live[i].ptr > 1) { bytes[live[i].stack] += live[i].weight; count[live[i].stack]++; }
    }
    snprintf(path, sizeof path, "%s/dump-%s.txt", dir, name);
    out = fopen(path, "w");
    for (uint32_t s = 0; out && s < STACK_SLOTS; ++s) {
        if (!bytes[s]) continue;
        fprintf(out, "%llu %llu", (unsigned long long)bytes[s], (unsigned long long)count[s]);
        for (uint32_t f = 0; f < stacks[s].depth; ++f) fprintf(out, " %p", stacks[s].pc[f]);
        fputc('\n', out);
    }
    pthread_mutex_unlock(&lock);
    if (out) fclose(out);
    munmap(bytes, sizeof(uint64_t) * STACK_SLOTS * 2);
    busy = 0;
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
    live = mmap(0, sizeof(Live) * PTR_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    stacks = mmap(0, sizeof(Stack) * STACK_SLOTS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void* warm[4];
    busy = 1; backtrace(warm, 4); busy = 0;  // loads libgcc before sampling starts
    countdown = (int64_t)rate;
    pthread_t t;
    pthread_create(&t, 0, watcher, 0);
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
