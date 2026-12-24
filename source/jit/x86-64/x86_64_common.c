// source/jit/x86-64/x86_64_common.c
// Implementation of XmmCache state machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_common.h"

// returns a cache register to receive slot d's new value, preferring d's
// existing home so the fixpoint pass converges in a small number of steps
int x86_cache_dest_reg(XmmCache* c, CodeBuf* cb, int d, int excl1, int excl2) {
    int x = c->slot_reg[d];
    if (x >= 0 && x != excl1 && x != excl2) return x;   // reuse home
    return x86_cache_alloc_excl(c, cb, excl1, excl2);   // fresh / evict
}

// clears cache state without touching memory
void x86_cache_clear(XmmCache* c) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) c->reg_slot[i] = -1;
    for (int i = 0; i < JIT_MAX_SLOTS; i++) {
        c->slot_reg[i] = -1;
        c->slot_dirty[i] = false;
    }
}

// checks two cache states for structural equality
bool x86_cache_eq(const XmmCache* a, const XmmCache* b) {
    for (int i = 0; i < XMM_CACHE_REGS; i++)
        if (a->reg_slot[i] != b->reg_slot[i]) return false;
    for (int i = 0; i < JIT_MAX_SLOTS; i++) {
        if (a->slot_reg[i] != b->slot_reg[i]) return false;
        if (a->slot_dirty[i] != b->slot_dirty[i]) return false;
    }
    return true;
}

// finds or evicts an xmm register, avoiding two registers that are live
int x86_cache_alloc_excl(XmmCache* c, CodeBuf* cb, int excl1, int excl2) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {              // prefer free registers
        if (i == excl1 || i == excl2) continue;
        if (c->reg_slot[i] == -1) return i;
    }
    int victim = -1;                                        // otherwise evict
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        if (i == excl1 || i == excl2) continue;
        if (victim < 0) { victim = i; continue; }
        // prefer a clean occupant: eviction needs no spill store
        if (c->slot_dirty[c->reg_slot[victim]] && !c->slot_dirty[c->reg_slot[i]])
            victim = i;
    }
    if (victim < 0) return -1;                              // all excluded
    int s = c->reg_slot[victim];
    if (c->slot_dirty[s]) x86_emit_movsd_store(cb, victim, x86_slot_disp(s));
    c->reg_slot[victim] = -1;
    c->slot_reg[s] = -1;
    c->slot_dirty[s] = false;
    return victim;
}

// finds or evicts the preferred register for `slot`, spilling if it holds a dirty slot
int x86_cache_alloc_for(XmmCache* c, CodeBuf* cb, int slot, int excl1, int excl2) {
    int pref = (slot >= 0 && slot < JIT_MAX_SLOTS) ? (slot % XMM_CACHE_REGS) : -1;
    if (pref >= 0 && pref != excl1 && pref != excl2) {                 // preferred reg available?
        int s = c->reg_slot[pref];
        if (s == -1) return pref;                                       // free, use directly
        if (!c->slot_dirty[s]) {                                        // clean occupant: evict without a store
            c->reg_slot[pref] = -1;
            c->slot_reg[s] = -1;
            return pref;
        }
        for (int i = 0; i < XMM_CACHE_REGS; i++) {                      // dirty occupant: prefer any free reg
            if (i == excl1 || i == excl2 || i == pref) continue;       // over emitting a spill store
            if (c->reg_slot[i] == -1) return i;
        }
        x86_emit_movsd_store(cb, pref, x86_slot_disp(s));  // spill occupant
        c->reg_slot[pref] = -1;                                         // clear old mapping
        c->slot_reg[s] = -1;
        c->slot_dirty[s] = false;
        return pref;                                                    // return the freed preferred reg
    }
    return x86_cache_alloc_excl(c, cb, excl1, excl2);                   // fall back to any free reg
}

// returns an xmm holding slot s, loading from memory if needed
int x86_cache_load_excl(XmmCache* c, CodeBuf* cb, int s, int excl1, int excl2) {
    if (s < 0 || s >= JIT_MAX_SLOTS) return -1;
    if (c->slot_reg[s] >= 0) return c->slot_reg[s];         // cache hit
    int x = x86_cache_alloc_for(c, cb, s, excl1, excl2);    // preferred-register allocation
    if (x < 0) return -1;
    x86_emit_movsd_load(cb, x, x86_slot_disp(s));           // cache miss: load
    c->reg_slot[x] = s;
    c->slot_reg[s] = x;
    c->slot_dirty[s] = false;
    return x;
}

// convenience wrapper around x86_cache_load_excl with no exclusions
int x86_cache_load(XmmCache* c, CodeBuf* cb, int s) {
    return x86_cache_load_excl(c, cb, s, -1, -1);
}

// returns the xmm currently holding slot s, or -1 if not cached
int x86_cache_lookup(const XmmCache* c, int s) {
    if (s < 0 || s >= JIT_MAX_SLOTS) return -1;
    return c->slot_reg[s];
}

// marks xmm x as holding slot s (dirty), invalidating prior mappings
void x86_cache_put(XmmCache* c, int x, int s) {
    if (s < 0 || s >= JIT_MAX_SLOTS) return;
    int old = c->reg_slot[x];
    if (old >= 0 && old != s) c->slot_reg[old] = -1;        // x no longer holds old slot
    int prev = c->slot_reg[s];
    if (prev >= 0 && prev != x) c->reg_slot[prev] = -1;     // that xmm no longer holds s
    c->reg_slot[x] = s;
    c->slot_reg[s] = x;
    c->slot_dirty[s] = true;
}

// writes back all dirty slots to memory and clears the cache
void x86_cache_flush(XmmCache* c, CodeBuf* cb) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = c->reg_slot[i];
        if (s >= 0 && c->slot_dirty[s]) x86_emit_movsd_store(cb, i, x86_slot_disp(s));
    }
    x86_cache_clear(c);
}

// writes back only the dirty slots whose bit is set in `keep`
void x86_cache_flush_keep(XmmCache* c, CodeBuf* cb, uint64_t keep) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = c->reg_slot[i];
        if (s >= 0 && c->slot_dirty[s] &&
            s < 64 && ((keep >> s) & 1ULL))                // only live slots
            x86_emit_movsd_store(cb, i, x86_slot_disp(s));
    }
    x86_cache_clear(c);
}

// merge-point flush: spills the fall-through's dirty slots to memory and evicts only those
void x86_cache_flush_dirty_evict(XmmCache* c, CodeBuf* cb) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = c->reg_slot[i];
        if (s < 0) continue;
        if (!c->slot_dirty[s]) continue;                            // clean: stays valid
        x86_emit_movsd_store(cb, i, x86_slot_disp(s));              // spill divergent slot
        c->slot_reg[s] = -1;                                        // evict it: reload at use
        c->reg_slot[i] = -1;
        c->slot_dirty[s] = false;
    }
}