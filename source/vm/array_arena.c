// source/core/array_arena.c
// Implementation of Array Arena for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "array_arena.h"

#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#endif

#define ARENA_SLAB_SIZE   ((size_t)2 << 20)   // 2 MiB, hugepage-sized
#define ARENA_HDR_SIZE    ((size_t)32)        // keeps payloads 32-byte aligned
#define ARENA_MIN_SLOTS   64
#define ARENA_CLASS_COUNT 10                   // 64 .. 32768 slots
#define ARENA_MAX_SLOTS   (ARENA_MIN_SLOTS << (ARENA_CLASS_COUNT - 1))
#define ARENA_CACHE_BYTES ((size_t)1 << 20)   // per-class free-list cap

// per-thread magazine depth
#define AMAG_CAP 16

// 32-byte header in front of every arena payload
typedef struct ArenaBlock {
    struct ArenaBlock* next;
    int                klass;
    uint32_t           pad0;
    uint64_t           pad1;
} ArenaBlock;

typedef struct {
    ArenaBlock* head;
    size_t      cached_bytes;
} ArenaClass;

#ifdef _WIN32
static CRITICAL_SECTION g_lock;
static volatile LONG g_lock_init = 0;

static void arena_lock(void) {
    if (!g_lock_init) {
        InitializeCriticalSection(&g_lock);
        InterlockedExchange(&g_lock_init, 1);
    }
    EnterCriticalSection(&g_lock);
}

static void arena_unlock(void) {
    LeaveCriticalSection(&g_lock);
}
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void arena_lock(void) {
    pthread_mutex_lock(&g_lock);
}

static void arena_unlock(void) {
    pthread_mutex_unlock(&g_lock);
}
#endif

static ArenaClass g_class[ARENA_CLASS_COUNT];
static uint8_t*   g_slab;      // current bump slab, 2 MiB aligned
static size_t     g_slab_off;  // bump offset inside g_slab

// per-thread per-class magazine
typedef struct {
    ArenaBlock* heads[ARENA_CLASS_COUNT];
    int         counts[ARENA_CLASS_COUNT];
} ArrayMagazine;

static __thread ArrayMagazine t_mag;

// size class of a request: 0 for <=64 slots, +1 per doubling
static int arena_class_of(int slots) {
    int c = 0;
    while (c + 1 < ARENA_CLASS_COUNT && (ARENA_MIN_SLOTS << c) < slots) c++;
    return c;
}

// maps one 2 MiB-aligned slab and advises it hugepage-backed
static uint8_t* arena_slab_new(void) {
    const size_t a = ARENA_SLAB_SIZE;
#ifdef _WIN32
    uint8_t* raw = (uint8_t*)VirtualAlloc(NULL, a * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (raw == NULL) return NULL;
    uintptr_t start = ((uintptr_t)raw + a - 1) & ~(uintptr_t)(a - 1);
    if ((void*)start != (void*)raw)
        VirtualFree(raw, (SIZE_T)((uintptr_t)start - (uintptr_t)raw), MEM_DECOMMIT);
    uintptr_t end = start + a;
    VirtualFree((void*)end, (SIZE_T)((uintptr_t)(raw + a * 2) - end), MEM_DECOMMIT);
    return (uint8_t*)start;
#else
    uint8_t* raw = (uint8_t*)mmap(NULL, a * 2, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    uintptr_t start = ((uintptr_t)raw + a - 1) & ~(uintptr_t)(a - 1);
    if ((void*)start != (void*)raw)
        munmap(raw, (size_t)((uintptr_t)start - (uintptr_t)raw));
    uintptr_t end = start + a;
    munmap((void*)end, (size_t)((uintptr_t)(raw + a * 2) - end));
    madvise((void*)start, a, MADV_HUGEPAGE);  // one fault per 2 MiB, not 512
    return (uint8_t*)start;
#endif
}

// refills the thread magazine for one class under the single arena lock
static void magazine_refill(int c) {
    const size_t payload = (size_t)ARENA_MIN_SLOTS << c;     // class size in slots
    ArenaBlock* head = NULL;
    int n = 0;
    arena_lock();
    while (n < AMAG_CAP) {
        ArenaBlock* b = g_class[c].head;                    // cached block: reuse
        if (b != NULL) {
            g_class[c].head = b->next;
            g_class[c].cached_bytes -= payload * sizeof(Value);
        } else {                                            // none cached: bump
            size_t need = ARENA_HDR_SIZE + payload * sizeof(Value);
            if (g_slab == NULL || g_slab_off + need > ARENA_SLAB_SIZE) {
                uint8_t* s = arena_slab_new();              // fresh slab
                if (s == NULL) break;                       // mmap failed: partial
                g_slab = s;
                g_slab_off = 0;
            }
            b = (ArenaBlock*)(g_slab + g_slab_off);
            g_slab_off += need;
            b->klass = c;
        }
        b->next = head;
        head = b;
        n++;
    }
    arena_unlock();
    t_mag.heads[c] = head;
    t_mag.counts[c] = n;
}

Value* sinter_array_alloc(int slots) {
    if (slots < 1) slots = 1;
    if (slots > ARENA_MAX_SLOTS)                       // huge: keep malloc semantics
        return (Value*)malloc((size_t)slots * sizeof(Value));
    int c = arena_class_of(slots);
    if (t_mag.counts[c] == 0) {
        magazine_refill(c);                            // one locked refill per batch
        if (t_mag.counts[c] == 0) return NULL;         // full oom
    }
    ArenaBlock* b = t_mag.heads[c];                    // common path: no lock
    t_mag.heads[c] = b->next;
    t_mag.counts[c]--;
    return (Value*)(b + 1);
}

void sinter_array_free(Value* block, int slots) {
    if (!block) return;
    if (slots < 1) return;                             // unsized: leak, never corrupt
    if (slots > ARENA_MAX_SLOTS) {                     // malloc fallback block
        free(block);
        return;
    }
    int c = arena_class_of(slots);
    ArenaBlock* b = (ArenaBlock*)block - 1;
    if (t_mag.counts[c] < AMAG_CAP) {                  // common path: no lock
        b->klass = c;
        b->next = t_mag.heads[c];
        t_mag.heads[c] = b;
        t_mag.counts[c]++;
        return;
    }
    const size_t payload = (size_t)ARENA_MIN_SLOTS << c;
    arena_lock();                                      // magazine full: park one
    if (g_class[c].cached_bytes < ARENA_CACHE_BYTES) { // cache under cap: keep
        b->next = g_class[c].head;
        b->klass = c;
        g_class[c].head = b;
        g_class[c].cached_bytes += payload * sizeof(Value);
        arena_unlock();
        return;
    }
    arena_unlock();
    // cache full: drop; its slab stays mapped for future bumps
}