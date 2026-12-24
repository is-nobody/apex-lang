// source/core/table_arena.c
// Implementation of Table Arena for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "table_arena.h"

#include <stdbool.h>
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

#define TARENA_SLAB_SIZE   ((size_t)2 << 20)    // 2 MiB, hugepage-sized
#define TARENA_STRIDE      ((sizeof(Table) + 63) & ~(size_t)63)  // 64B lines
#define TARENA_CACHE_BYTES ((size_t)1 << 20)    // free-list cap
#define TARENA_MAX_SLABS   4096                 // 8 GiB of headers, hard stop

// per-thread magazine depth
#define TMAG_CAP 16

typedef struct TSlab {
    uint8_t* base;                              // 2 MiB-aligned slab start
    size_t    used;                             // bump offset inside slab
} TSlab;

#ifdef _WIN32
static CRITICAL_SECTION g_lock;
static volatile LONG g_lock_init = 0;

static void tarena_lock(void) {
    if (!g_lock_init) {
        InitializeCriticalSection(&g_lock);
        InterlockedExchange(&g_lock_init, 1);
    }
    EnterCriticalSection(&g_lock);
}

static void tarena_unlock(void) {
    LeaveCriticalSection(&g_lock);
}
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void tarena_lock(void) {
    pthread_mutex_lock(&g_lock);
}

static void tarena_unlock(void) {
    pthread_mutex_unlock(&g_lock);
}
#endif

static TSlab   g_slabs[TARENA_MAX_SLABS];       // every arena slab (static:
static int      g_nslabs;                       //   freed headers are only
static Table*   g_free;                         //   ever linked through the
static size_t   g_cached;                       //   blocks themselves)
static Table**  g_free_tail = &g_free;           // FIFO: reuse in order

// per-thread magazine
static __thread Table* t_mag_head;
static __thread int    t_mag_count;

// maps one 2 MiB-aligned slab and advises it hugepage-backed
static uint8_t* table_slab_new(void) {
    const size_t a = TARENA_SLAB_SIZE;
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
    madvise((void*)start, a, MADV_HUGEPAGE);
    return (uint8_t*)start;
#endif
}

// is this pointer inside one of our slabs? (malloc fallback blocks are not)
static bool table_slab_member(const void* p) {
    for (int i = 0; i < g_nslabs; i++) {
        const uint8_t* b = g_slabs[i].base;
        if ((const uint8_t*)p >= b && (const uint8_t*)p < b + TARENA_SLAB_SIZE)
            return true;                        // arena-owned block
    }
    return false;                               // came from malloc
}

// refills the thread magazine under the arena lock
static void tmag_refill(void) {
    Table* head = NULL;
    Table* tail = NULL;
    Table* t = NULL;
    int n = 0;
    tarena_lock();
    while (n < TMAG_CAP) {
        if (g_free != NULL) {                   // cached header: recycle
            t = g_free;
            g_free = *(Table**)t;               // link rides in the block
            if (g_free == NULL) g_free_tail = &g_free;   // list drained
            g_cached -= TARENA_STRIDE;
        } else if (g_nslabs > 0 &&
                   g_slabs[g_nslabs - 1].used + TARENA_STRIDE <= TARENA_SLAB_SIZE) {
            TSlab* s = &g_slabs[g_nslabs - 1];  // bump from the newest slab
            t = (Table*)(s->base + s->used);
            s->used += TARENA_STRIDE;
        } else {
            uint8_t* b = table_slab_new();      // every slab full: new one
            if (b == NULL || g_nslabs >= TARENA_MAX_SLABS) {
                if (b != NULL) {
#ifdef _WIN32
                    VirtualFree(b, 0, MEM_RELEASE);
#else
                    munmap(b, TARENA_SLAB_SIZE);   // unused mapping
#endif
                }
                break;
            }
            g_slabs[g_nslabs].base = b;         // register, then bump
            g_slabs[g_nslabs].used = TARENA_STRIDE;
            g_nslabs++;
            t = (Table*)b;
        }
        *(Table**)t = head;                     // prepend to the magazine
        head = t;
        if (tail == NULL) tail = t;
        n++;
    }
    tarena_unlock();
    t_mag_head = head;
    t_mag_count = n;
}

Table* sinter_table_alloc(void) {
    if (t_mag_count == 0) {
        tmag_refill();                          // one locked refill per batch
        if (t_mag_count == 0)                   // arenas exhausted: degrade
            return (Table*)malloc(sizeof(Table));
    }
    Table* t = t_mag_head;                      // common path: no lock
    t_mag_head = *(Table**)t;
    t_mag_count--;
    return t;
}

void sinter_table_free(Table* table) {
    if (!table) return;
    if (t_mag_count < TMAG_CAP) {               // common path: no lock, no scan
        *(Table**)table = t_mag_head;
        t_mag_head = table;
        t_mag_count++;
        return;
    }
    tarena_lock();                              // magazine full: park one
    if (!table_slab_member(table)) {            // malloc fallback block
        tarena_unlock();
        free(table);                            // release to the system
        return;
    }
    if (g_cached < TARENA_CACHE_BYTES) {        // cache under cap: keep
        *(Table**)table = NULL;                 // tail link terminates
        *g_free_tail = table;                   // FIFO push at the tail
        g_free_tail = (Table**)table;
        g_cached += TARENA_STRIDE;
        tarena_unlock();
        return;
    }
    tarena_unlock();
    // cache full: drop; its slab stays mapped for future bumps
}