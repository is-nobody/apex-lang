// source/core/array_arena.c
// Implementation of Array Arena for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#include "array_arena.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>

#define ARENA_SLAB_SIZE   ((size_t)2 << 20)   // 2 MiB, hugepage-sized
#define ARENA_HDR_SIZE    ((size_t)32)        // keeps payloads 32-byte aligned
#define ARENA_MIN_SLOTS   64
#define ARENA_CLASS_COUNT 10                   // 64 .. 32768 slots
#define ARENA_MAX_SLOTS   (ARENA_MIN_SLOTS << (ARENA_CLASS_COUNT - 1))
#define ARENA_CACHE_BYTES ((size_t)1 << 20)   // per-class free-list cap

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

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ArenaClass g_class[ARENA_CLASS_COUNT];
static uint8_t*   g_slab;      // current bump slab, 2 MiB aligned
static size_t     g_slab_off;  // bump offset inside g_slab

// size class of a request: 0 for <=64 slots, +1 per doubling
static int arena_class_of(int slots) {
    int c = 0;
    while (c + 1 < ARENA_CLASS_COUNT && (ARENA_MIN_SLOTS << c) < slots) c++;
    return c;
}

// maps one 2 MiB-aligned slab and advises it hugepage-backed
static uint8_t* arena_slab_new(void) {
    const size_t a = ARENA_SLAB_SIZE;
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
}

Value* apex_array_alloc(int slots) {
    if (slots < 1) slots = 1;
    if (slots > ARENA_MAX_SLOTS)                       // huge: keep malloc semantics
        return (Value*)malloc((size_t)slots * sizeof(Value));
    int c = arena_class_of(slots);
    size_t payload = (size_t)ARENA_MIN_SLOTS << c;     // class size in slots

    pthread_mutex_lock(&g_lock);
    ArenaBlock* b = g_class[c].head;                   // cached block: reuse
    if (b) {
        g_class[c].head = b->next;
        g_class[c].cached_bytes -= payload * sizeof(Value);
        pthread_mutex_unlock(&g_lock);
        return (Value*)(b + 1);
    }
    size_t need = ARENA_HDR_SIZE + payload * sizeof(Value);
    if (!g_slab || g_slab_off + need > ARENA_SLAB_SIZE) {
        uint8_t* s = arena_slab_new();                // fresh slab
        if (!s) {                                     // mmap failed: callers see OOM,
            pthread_mutex_unlock(&g_lock);            // same as a failed malloc
            return NULL;
        }
        g_slab = s;
        g_slab_off = 0;
    }
    ArenaBlock* nb = (ArenaBlock*)(g_slab + g_slab_off);
    g_slab_off += need;
    pthread_mutex_unlock(&g_lock);
    nb->next = NULL;
    nb->klass = c;
    return (Value*)(nb + 1);
}

void apex_array_free(Value* block, int slots) {
    if (!block) return;
    if (slots < 1) return;                             // unsized: leak, never corrupt
    if (slots > ARENA_MAX_SLOTS) {                     // malloc fallback block
        free(block);
        return;
    }
    int c = arena_class_of(slots);
    size_t payload = (size_t)ARENA_MIN_SLOTS << c;
    pthread_mutex_lock(&g_lock);
    if (g_class[c].cached_bytes < ARENA_CACHE_BYTES) { // cache under cap: keep
        ArenaBlock* b = (ArenaBlock*)block - 1;
        b->next = g_class[c].head;
        b->klass = c;
        g_class[c].head = b;
        g_class[c].cached_bytes += payload * sizeof(Value);
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_unlock(&g_lock);
    // cache full: drop the block; its slab stays mapped for future bumps
}