// source/jit/x86-64/basic/x86_64_move_base.c
// Basic-tier moves: pooled literals and raw copies
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "x86_64_emit_base_internal.h"

bool func_emit_raw_pool_load(X86FuncEmitState* st, CodeBuf* cb, int x, uint64_t bits) {
    if (!st->basic_mode && st->is_pure) return false;                // strict tier keeps its shape
    for (int i = 0; i < st->func_n_raws; i++)                        // already pooled?
        if (st->func_raws[i] == bits) {
            size_t at = x86_emit_movsd_load_rip(cb, x);              // movsd x, [rip+pool]
            x86_func_raw_fixup(st, at, i);                           // patch once the pool exists
            return true;
        }
    return false;                                                   // pool full: keep movabs
}

// basic tier: raw copy for OP_MOVE when both the old destination value and the source value are proven non-refcounted
void x86_func_emit_move_plain(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->d == st->a) return;                                      // self-move is a no-op

    int xa = cache->slot_reg[st->a];                                 // source cached?
    if (xa >= 0 && cache->slot_dirty[st->a]) {                       // publish a dirty source first
        x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
        cache->slot_dirty[st->a] = false;
    }
    int xd = cache->slot_reg[st->d];                                 // dest cached: mapping goes stale
    if (xd >= 0) {
        cache->reg_slot[xd] = -1;
        cache->slot_reg[st->d] = -1;
        cache->slot_dirty[st->d] = false;
    }
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a));        // rax = frame[a]
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // frame[d] = rax
}

// emits OP_MOVE / OP_LOAD_* for a function body instruction
