// source/jit/x86-64/strict/x86_64_table.c
// Strict-tier table ops: fast array_part paths and inline walkers
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>
#include "x86_64_emit_base_internal.h"
#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>

#define SINTER_SO_HASH_COMPUTED ((int32_t)offsetof(StringObject, hash_computed))
#define SINTER_SO_HASH          ((int32_t)offsetof(StringObject, hash))
#define SINTER_TBL_CAPACITY     ((int32_t)offsetof(Table, capacity))
#define SINTER_TBL_ENTRIES      ((int32_t)offsetof(Table, entries))
#define SINTER_TE_HASH          ((int32_t)offsetof(TableEntry, hash))
#define SINTER_TE_KEY           ((int32_t)offsetof(TableEntry, key))
#define SINTER_TE_VALUE         ((int32_t)offsetof(TableEntry, value))
#define SINTER_TE_NEXT          ((int32_t)offsetof(TableEntry, next))

#if !defined(_WIN32) && !defined(_WIN64)                            // only sysv call sites use this
// loads the vm pointer into an argument register (sysv flavour)
void emit_load_vm_sysv(CodeBuf* cb, JITContext* ctx) {
    x86_emit_movabs_rax(cb, (uint64_t)(uintptr_t)&ctx->vm);         // rax = &ctx->vm
    x86_emit_load_r64_base(cb, X86_RDI, X86_RAX, 0);                // rdi = ctx->vm
}
#endif

#if defined(_WIN32) || defined(_WIN64)                              // only win64 call sites use this
// loads the vm pointer into an argument register (win64 flavour)
void emit_load_vm_win(CodeBuf* cb, JITContext* ctx) {
    x86_emit_movabs_rax(cb, (uint64_t)(uintptr_t)&ctx->vm);         // rax = &ctx->vm
    x86_emit_load_r64_base(cb, X86_RCX, X86_RAX, 0);                // rcx = ctx->vm
}
#endif

// emit jcc rel32 with a placeholder; returns the offset of the rel32 field
size_t emit_jcc32_placeholder(CodeBuf* cb, uint8_t op2) {
    emit_u8(cb, 0x0F); emit_u8(cb, op2);                             // jcc rel32 opcode
    size_t at = cb->len;                                             // offset of the rel32 field
    emit_i32(cb, 0);                                                 // placeholder, patched later
    return at;
}

// emit jmp rel32 with a placeholder; returns the offset of the rel32 field
size_t emit_jmp32_placeholder(CodeBuf* cb) {
    emit_u8(cb, 0xE9);                                               // jmp rel32 opcode
    size_t at = cb->len;                                             // offset of the rel32 field
    emit_i32(cb, 0);                                                 // placeholder, patched later
    return at;
}

// patch a previously emitted rel32 placeholder to point at `target`
void patch_rel32(CodeBuf* cb, size_t at, size_t target) {
    int32_t rel = (int32_t)target - (int32_t)(at + 4);               // rel32 distance
    memcpy(cb->buf + at, &rel, 4);                                   // write rel32
}

// OP_TABLE_GET_KEY_STR: d = tbl["prefix" .. num]
static void loop_table_get_key_str(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_GET_KEY_STR (pc=%d)", st->pc);
    x86_cache_flush(st->cache, cb);                                  // spill before the helper call

    int table_reg  = st->a;                                          // table register slot
    int prefix_idx = (int)((uint32_t)st->b >> 16);                   // packed prefix constant index
    int num_reg    = st->b & 0xFFFF;                                 // packed number register

    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save caller frame pointer
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg));    // rax = regs[table_reg]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
#if defined(_WIN32) || defined(_WIN64)
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // win64: rcx = table*
#else
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC7);         // sysv: rdi = table*
#endif
    uint64_t prefix_addr = (uint64_t)(uintptr_t)st->chunk->constants[prefix_idx].cached_str;
#if defined(_WIN32) || defined(_WIN64)
    x86_loop_mov_imm64(st, X86_RDX, prefix_addr);                   // win64: rdx = prefix (staged?)
#else
    x86_loop_mov_imm64(st, X86_RSI, prefix_addr);                   // sysv: rsi = prefix (staged?)
#endif
    x86_emit_movsd_load(cb, 0, x86_slot_disp(num_reg));              // xmm0 = num (sysv position)
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_sse66_rr(cb, 0x28, 2, 0);                               // win64: xmm2 = num
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_table_get_key_str);  // call [rip+pool]
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // regs[d] = returned value
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                      // callee clobbered all xmm
}

// OP_TABLE_SET_KEY_STR: tbl["prefix" .. num] = val
static void loop_table_set_key_str(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_SET_KEY_STR (pc=%d)", st->pc);
    x86_cache_flush(st->cache, cb);                                  // spill before the helper call

    int table_reg  = st->d;                                          // table register slot
    int val_reg    = st->a;                                          // value register slot
    int prefix_idx = (int)((uint32_t)st->b >> 16);                   // packed prefix constant index
    int num_reg    = st->b & 0xFFFF;                                 // packed number register

    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save caller frame pointer
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg));    // rax = regs[table_reg]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
#if defined(_WIN32) || defined(_WIN64)
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // win64: rcx = table*
#else
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC7);         // sysv: rdi = table*
#endif
    uint64_t prefix_addr = (uint64_t)(uintptr_t)st->chunk->constants[prefix_idx].cached_str;
#if defined(_WIN32) || defined(_WIN64)
    x86_loop_mov_imm64(st, X86_RDX, prefix_addr);                   // win64: rdx = prefix (staged?)
#else
    x86_loop_mov_imm64(st, X86_RSI, prefix_addr);                   // sysv: rsi = prefix (staged?)
#endif
    x86_emit_movsd_load(cb, 0, x86_slot_disp(num_reg));              // xmm0 = num (sysv position)
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_sse66_rr(cb, 0x28, 2, 0);                               // win64: xmm2 = num
#endif
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(val_reg));      // rax = regs[val_reg]
#if defined(_WIN32) || defined(_WIN64)
    emit_u8(cb, 0x49); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // win64: r9 = value
#else
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC2);         // sysv: rdx = value
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_table_set_key_str);  // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                      // callee clobbered all xmm
}

// generic helper tail for OP_TABLE_GET
static void loop_table_get_helper(X86LoopBodyState* st, int table_reg, int key_reg) {
    CodeBuf* cb = st->cb;
    XmmCache* cache = st->cache;
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_GET (pc=%d)", st->pc);
    x86_cache_flush(cache, cb);                                      // spill dirty slots
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_lea_r64_base(cb, X86_RCX, X86_RBP, x86_slot_disp(st->d));  // rcx = &frame[d]
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(table_reg)); // rdx = table value
    x86_emit_load_r64_rbp(cb, X86_R8, x86_slot_disp(key_reg));   // r8 = key value
#else
    x86_emit_lea_r64_base(cb, X86_RDI, X86_RBP, x86_slot_disp(st->d));  // rdi = &frame[d]
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(table_reg)); // rsi = table value
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(key_reg));  // rdx = key value
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_table_get_view);  // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(cache);                                      // callee clobbered all xmm
}

// OP_TABLE_GET / OP_TABLE_GET_NUM
static void loop_table_get(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    JitLoopInfo* info = st->info;                                    // loop being emitted
    int table_reg = st->a;                                           // table register slot
    int key_reg   = st->b;                                           // key register slot

    int cg = -1;                                                     // cached array_part gpr
    for (int ci = 0; ci < info->n_cached_tables; ci++)               // direct cached-table hit?
        if (info->cached_table_slot[ci] == table_reg) {
            cg = info->cached_table_gpr[ci]; break;
        }
    if (cg < 0) {                                                    // derived-invariant table base?
        for (int ci = 0; ci < info->n_derived_caches; ci++)
            if (info->derived_slot[ci] == table_reg) {
                cg = info->derived_gpr[ci]; break;
            }
    }
    if (cg >= 0) {                                                   // cached-table fast path
        if (key_reg == info->for_var_reg && info->for_var_gpr >= 0 &&
            !info->for_var_body_written) {                           // body writes diverge from the gpr
            int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);   // use gpr counter directly
            if (xd < 0) JIT_FATAL("cache full: TABLE_GET(gpr-key) d=%d (pc=%d)", st->d, st->pc);
            x86_emit_movsd_load_idx8_bx(cb, xd, cg, info->for_var_gpr);
            x86_cache_put(cache, xd, st->d);
            return;
        }
        if (key_reg == info->for_var_reg &&
            !info->for_var_body_written) {                         // counter-keyed read: the
            int xk = cache->slot_reg[key_reg];                      // loop entry guard proved
            if (xk < 0) {                                            // 1 <= counter <= array_count
                xk = x86_cache_load(cache, cb, key_reg);
                if (xk < 0) JIT_FATAL("cache full: TABLE_GET(cached) key=%d (pc=%d)", key_reg, st->pc);
            }
            x86_emit_cvttsd2si_eax(cb, xk);                          // eax = (int)key
            x86_emit_dec_eax(cb);                                  // 1-based -> 0-based
            int xd = x86_cache_dest_reg(cache, cb, st->d, xk, -1);   // prefer d's home
            if (xd < 0) JIT_FATAL("cache full: TABLE_GET(cached) d=%d (pc=%d)", st->d, st->pc);
            x86_emit_movsd_load_idx8_bx(cb, xd, cg, X86_RAX);        // xd = array_part[rax]
            x86_cache_put(cache, xd, st->d);
            return;
        }
    }

    // counter fast path is only sound when the primary table is loop-invariant
    if (key_reg == info->for_var_reg && table_reg == info->table.slot &&
        !info->table.volatile_slot && !info->for_var_body_written) {  // counter-key + primary table
        if (info->for_var_gpr >= 0) {                                // counter lives in gpr, already 0-based
            int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);
            if (xd < 0) JIT_FATAL("cache full: TABLE_GET(gpr) d=%d (pc=%d)", st->d, st->pc);
            x86_emit_movsd_load_idx8_bx(cb, xd, X86_RBX, info->for_var_gpr);
            x86_cache_put(cache, xd, st->d);
            return;
        }
        int xk = cache->slot_reg[key_reg];                           // key already in cache?
        if (xk < 0) {
            xk = x86_cache_load(cache, cb, key_reg);
            if (xk < 0) JIT_FATAL("cache full: TABLE_GET(counter) key=%d (pc=%d)", key_reg, st->pc);
        }
        x86_emit_cvttsd2si_eax(cb, xk);                              // eax = (int)key
        x86_emit_dec_eax(cb);                                        // 1-based -> 0-based
        int xd = x86_cache_dest_reg(cache, cb, st->d, xk, -1);
        if (xd < 0) JIT_FATAL("cache full: TABLE_GET(counter) d=%d (pc=%d)", st->d, st->pc);
        x86_emit_movsd_load_idx8(cb, xd, X86_RBX, X86_RAX);          // xd = array_part[rax]
        x86_cache_put(cache, xd, st->d);
        return;
    }

    int hoist = -1;                                                  // hoisted invariant key?
    if (st->info)
        for (int k = 0; k < st->info->n_hoisted_keys; k++)
            if (st->info->hoisted_key_slot[k] == key_reg) { hoist = k; break; }
    if (hoist < 0) {                                                 // the guard reads the key:
        int xk = cache->slot_reg[key_reg];                          // cache it only then; the
        if (xk < 0) {                                                // hoisted path never does
            xk = x86_cache_load(cache, cb, key_reg);
            if (xk < 0) JIT_FATAL("cache full: TABLE_GET key=%d (pc=%d)", key_reg, st->pc);
        }
    }
    if (!st->is_pure) {                                              // slow variant: keys may be
        loop_table_get_helper(st, table_reg, key_reg);               // tagged; use the generic helper
        return;                                                      // frame[d] holds the view
    }
    // computed key: the interpreter serves an array read only for an exact 1-based integer
    int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);            // dest home (may evict)
    if (xd < 0) JIT_FATAL("cache full: TABLE_GET d=%d (pc=%d)", st->d, st->pc);
    int xk_src = cache->slot_reg[key_reg];                           // key cached in an xmm?
    int xk2 = -1, xg = -1;                                           // scratch regs, hoist needs none
    if (hoist < 0) {
        xk2 = (xk_src >= 0 && xk_src != xd) ? xk_src                  // guard never writes it:
              : x86_cache_alloc_excl(cache, cb, xd, -1);            // use the home directly
        xg = x86_cache_alloc_excl(cache, cb, xd, xk2);               // round-trip scratch
        if (xk2 < 0 || xg < 0)
            JIT_FATAL("cache full: TABLE_GET scratch (pc=%d)", st->pc);
        if (xk_src < 0)
            x86_emit_movsd_load(cb, xk2, x86_slot_disp(key_reg));    // key from frame
    }
    bool pinned = (table_reg == info->table.slot && !info->table.volatile_slot);
    if (pinned) {
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg)); // rax = table bits (count)
        x86_emit_clear_high16_rax(cb);                                // strip nan-box tag
    } else {
        int xtb = cache->slot_reg[table_reg];                        // table bits cached?
        if (xtb >= 0 && xtb != xk2)
            x86_emit_movq_rax_xmm(cb, xtb);                           // rax = table bits from reg
        else
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg)); // rax = table bits
        x86_emit_clear_high16_rax(cb);                                // strip nan-box tag
        x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                                (int32_t)offsetof(Table, array_part)); // rdx = array_part
    }
    int ap_reg = pinned ? X86_RBX : X86_RDX;                         // array_part register

    size_t miss_nan = 0, miss_frac = 0, miss_oob = 0;
    size_t done_jmp = 0;
    if (hoist >= 0) {                                                // key truncated once in the
        int idx = st->info->hoisted_key_gpr[hoist];                  // prologue: bounds check only
        if (idx < 0) {                                               // frame-slot stash: load it
            x86_emit_load_r64_rbp(cb, X86_RCX,
                                   x86_slot_disp(st->info->hoisted_key_fslot[hoist]));
            idx = X86_RCX;
        }
        // cmp idx_d, [rax+array_count]: 3B /r with rm=rax (no sib, no index)
        emit_u8(cb, (idx >= 8) ? 0x44 : 0x40);                       // rex.r for r8-r15
        emit_u8(cb, 0x3B);                                           // cmp r32, r/m32
        emit_u8(cb, 0x80 | ((idx & 7) << 3) | 0x00);                 // modrm: mod=10, reg=idx, rm=rax
        emit_i32(cb, (int32_t)offsetof(Table, array_count));         // array_count
        miss_oob = emit_jcc32_placeholder(cb, 0x83);                // jae: 0-based >= count
        x86_emit_movsd_load_idx8_bx(cb, xd, ap_reg, idx);           // xd = array_part[idx]
        done_jmp = emit_jmp32_placeholder(cb);                      // jmp .done
    } else {
    x86_emit_cvttsd2si_ecx(cb, xk2);                                 // ecx = (int)key
    // cvtsi2sd xmm(xg), rcx — round-trip for the integrality test
    emit_u8(cb, 0xF2);
    emit_u8(cb, (xg >= 8) ? 0x4C : 0x48);                            // rex.w (+rex.r for xmm8-15)
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0 | ((xg & 7) << 3) | (X86_RCX & 7));
    x86_emit_ucomisd_rr(cb, xk2, xg);                                // key vs (double)(int)key
    miss_nan = emit_jcc32_placeholder(cb, 0x8A);                    // jp: unordered (NaN key)
    miss_frac = emit_jcc32_placeholder(cb, 0x85);                   // jne: fractional / huge
    emit_u8(cb, 0xFF); emit_u8(cb, 0xC9);                            // dec ecx (1-based -> 0-based)
    emit_u8(cb, 0x3B);                                               // cmp ecx, [rax+disp32]
    emit_u8(cb, 0x88);                                               // modrm: ecx vs [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(Table, array_count));            // array_count
    miss_oob = emit_jcc32_placeholder(cb, 0x83);                    // jae: 0-based >= count

    x86_emit_movsd_load_idx8(cb, xd, ap_reg, X86_RCX);              // xd = array_part[rcx]
    done_jmp = emit_jmp32_placeholder(cb);                          // jmp .done
    }

    size_t miss_at = cb->len;                                        // .miss: spill, helper, rebuild
    XmmCache miss_model = *cache;                                    // snapshot of the join state
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                       // spill dirty model slots;
        int s = miss_model.reg_slot[i];                              // the helper clobbers all xmm
        if (s >= 0 && miss_model.slot_dirty[s])
            x86_emit_movsd_store(cb, i, x86_slot_disp(s));
    }
    x86_cache_clear(cache);                                          // helper's own flush: no-op
    if (st->info && st->info->iter_live_xmm)                         // iterator lives in xmm15:
        x86_emit_movsd_store(cb, XMM_SCRATCH,                        // spill it across the call
                              x86_slot_disp(st->info->nregs));
    loop_table_get_helper(st, table_reg, key_reg);                   // frame[d] = view
    if (st->info && st->info->iter_live_xmm)                         // restore the advanced
        x86_emit_movsd_load(cb, XMM_SCRATCH,                        // iterator for the loop top
                             x86_slot_disp(st->info->nregs));
    x86_emit_movsd_load(cb, xd, x86_slot_disp(st->d));                // mirror fast path's dest home
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                       // rebuild the model state
        int s = miss_model.reg_slot[i];                              // so the join is consistent
        if (s >= 0) x86_emit_movsd_load(cb, i, x86_slot_disp(s));
    }
    *cache = miss_model;                                             // model state at the join
    patch_rel32(cb, done_jmp, cb->len);                              // .done:
    x86_cache_put(cache, xd, st->d);                                  // d is dirty in xd both ways
    if (miss_nan) patch_rel32(cb, miss_nan, miss_at);                // NaN key -> helper
    if (miss_frac) patch_rel32(cb, miss_frac, miss_at);              // fractional key -> helper
    patch_rel32(cb, miss_oob, miss_at);                              // out of range -> helper
}

// OP_TABLE_GET_INT: constant integer index into array_part
static void loop_table_get_int(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);           // prefer d's home
    if (xd < 0) JIT_FATAL("cache full: TABLE_GET_INT d=%d (pc=%d)", st->d, st->pc);
    x86_emit_movsd_load_base(cb, X86_RBX, xd, (st->b - 1) * 8);      // xd = array_part[b-1]
    x86_cache_put(cache, xd, st->d);
}

// OP_TABLE_GET_CONST: d = tbl[const_str]; inline tier-0 walk + helper fallback
static void loop_table_get_const(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_GET_CONST (pc=%d)", st->pc);
    if (cb->len + 2048 > cb->cap)                                    // buffer overflow guard
        JIT_FATAL("code buffer too small for TABLE_GET_CONST (pc=%d)", st->pc);

    int d = st->d;                                                   // dest slot
    int a = st->a;                                                   // table slot
    int b = st->b;                                                   // key constant index
    StringObject* key_str = (StringObject*)st->chunk->constants[b].cached_str;

    int xt = cache->slot_reg[a];                                     // table already cached?
    if (xt >= 0) x86_emit_movq_rax_xmm(cb, xt);                      // rax = raw table value
    else         x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(a));

    x86_loop_mov_imm64(st, X86_R11, X86_TAG_MASK);                   // r11 = tag mask (staged?)
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw value
    emit_u8(cb, 0x4C); emit_u8(cb, 0x21); emit_u8(cb, 0xDA);         // and rdx, r11
    x86_loop_mov_imm64(st, X86_R11, X86_TABLE_BITS);                 // r11 = table tag (staged?)
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                          // is it a table?
    size_t jne_not_table = emit_jcc32_placeholder(cb, 0x85);         // jne .not_table

    x86_emit_clear_high16_rax(cb);                                   // strip tag: rax = Table*
    x86_loop_mov_imm64(st, X86_R11, (uint64_t)(uintptr_t)key_str);   // r11 = key pointer (staged?)
    x86_emit_movzx_r32_m8(cb, X86_RDX, X86_R11, SINTER_SO_HASH_COMPUTED);  // rdx = key->hash_computed
    x86_emit_test_r32(cb, X86_RDX, X86_RDX);                         // hash already computed?
    size_t jz_slow_hash = emit_jcc32_placeholder(cb, 0x84);          // jz .slow
    x86_emit_load_r32_base(cb, X86_R8, X86_R11, SINTER_SO_HASH);       // r8d = key->hash
    x86_emit_load_r32_base(cb, X86_RDX, X86_RAX, SINTER_TBL_CAPACITY); // edx = capacity
    emit_u8(cb, 0x8D); emit_u8(cb, 0x72); emit_u8(cb, 0xFF);         // lea esi, [rdx-1]
    x86_emit_test_r32(cb, X86_RSI, X86_RDX);                         // capacity power-of-two?
    size_t jnz_slow_cap = emit_jcc32_placeholder(cb, 0x85);          // jnz .slow
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R8);                       // rdx = hash
    x86_emit_and_r32(cb, X86_RDX, X86_RSI);                          // bucket = hash & (cap-1)
    x86_emit_load_r64_base(cb, X86_R9, X86_RAX, SINTER_TBL_ENTRIES);   // r9 = entries
    x86_emit_test_r64(cb, X86_R9, X86_R9);                           // entries non-null?
    size_t jz_slow_nohash = emit_jcc32_placeholder(cb, 0x84);        // jz .slow
    x86_emit_load_r64_idx8(cb, X86_R10, X86_R9, X86_RDX);            // r10 = entries[bucket]
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // bucket non-empty?
    size_t jz_slow_empty = emit_jcc32_placeholder(cb, 0x84);         // jz .slow

    size_t walk_off = cb->len;                                       // .walk label
    x86_emit_load_r32_base(cb, X86_RDX, X86_R10, SINTER_TE_HASH);      // rdx = entry->hash
    x86_emit_cmp_r32(cb, X86_RDX, X86_R8);                           // hash match?
    size_t jne_next = emit_jcc32_placeholder(cb, 0x85);              // jne .next
    x86_emit_load_r64_base(cb, X86_RSI, X86_R10, SINTER_TE_KEY);       // rsi = entry->key
    x86_emit_clear_high16_rsi(cb);                                   // strip tag
    x86_emit_cmp_r64(cb, X86_RSI, X86_R11);                          // pointer match?
    size_t je_hit = emit_jcc32_placeholder(cb, 0x84);                // je .hit

    patch_rel32(cb, jne_next, cb->len);                              // .next:
    x86_emit_load_r64_base(cb, X86_R10, X86_R10, SINTER_TE_NEXT);      // r10 = entry->next
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // next non-null?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jnz .walk
    { int32_t rel = (int32_t)walk_off - (int32_t)(cb->len + 4);
      emit_i32(cb, rel); }

    size_t slow_off = cb->len;                                       // .slow label
    patch_rel32(cb, jz_slow_hash,   slow_off);
    patch_rel32(cb, jnz_slow_cap,   slow_off);
    patch_rel32(cb, jz_slow_nohash, slow_off);
    patch_rel32(cb, jz_slow_empty,  slow_off);

    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                      // win64: rcx = table
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R11);                      // win64: rdx = key
#else
    x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);                      // sysv: rdi = table
    x86_emit_mov_r64_r64(cb, X86_RSI, X86_R11);                      // sysv: rsi = key
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_table_get_const);  // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    size_t jmp_store_from_slow = emit_jmp32_placeholder(cb);         // jmp .store

    size_t not_table_off = cb->len;                                  // .not_table:
    patch_rel32(cb, jne_not_table, not_table_off);
    x86_emit_movabs_rax(cb, X86_NONE_BITS);                          // rax = none
    size_t jmp_store_from_none = emit_jmp32_placeholder(cb);         // jmp .store

    size_t hit_off = cb->len;                                        // .hit:
    patch_rel32(cb, je_hit, hit_off);
    x86_emit_load_r64_base(cb, X86_RAX, X86_R10, SINTER_TE_VALUE);     // rax = entry->value
    // fall through to .store

    size_t store_off = cb->len;                                      // .store:
    patch_rel32(cb, jmp_store_from_slow, store_off);
    patch_rel32(cb, jmp_store_from_none, store_off);

    // borrowed view: ref_writes slots are seeded without a reference and skipped by the writeback
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(d));           // frame[d] = value

    {                                                                // drop any stale xmm entry
        int dx = cache->slot_reg[d];
        if (dx >= 0) {
            cache->reg_slot[dx] = -1;
            cache->slot_reg[d]  = -1;
            cache->slot_dirty[d] = false;
        }
    }
}

// OP_TABLE_SET / OP_TABLE_SET_NUM
static void loop_table_set(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    JitLoopInfo* info = st->info;                                    // loop being emitted
    int table_reg = st->d;                                           // table register slot
    int key_reg   = st->a;                                           // key register slot
    int val_reg   = st->b;                                           // value register slot

    // same soundness rule as TABLE_GET, plus the value must be provably plain
    if (key_reg == info->for_var_reg && table_reg == info->table.slot &&
        !info->table.volatile_slot && !info->for_var_body_written &&
        val_reg >= 0 && val_reg < 64 &&
        !((info->tagged_slots >> val_reg) & 1ULL)) {  // counter-key + primary table
        if (info->for_var_gpr >= 0) {                                // counter lives in gpr, already 0-based
            int xv = x86_cache_load_excl(cache, cb, val_reg, -1, -1);
            if (xv < 0) JIT_FATAL("cache full: TABLE_SET(gpr) val=%d (pc=%d)", val_reg, st->pc);
            x86_emit_movsd_store_idx8_bx(cb, X86_RBX, info->for_var_gpr, xv);
            return;
        }
        int xk = cache->slot_reg[key_reg];                           // key already in cache?
        if (xk < 0) {
            xk = x86_cache_load(cache, cb, key_reg);
            if (xk < 0) JIT_FATAL("cache full: TABLE_SET(counter) key=%d (pc=%d)", key_reg, st->pc);
        }
        x86_emit_cvttsd2si_eax(cb, xk);                              // eax = (int)key
        x86_emit_dec_eax(cb);                                        // 1-based -> 0-based
        int xv = x86_cache_load_excl(cache, cb, val_reg, xk, -1);    // load value, keep key
        if (xv < 0) JIT_FATAL("cache full: TABLE_SET(counter) val=%d (pc=%d)", val_reg, st->pc);
        x86_emit_movsd_store_idx8(cb, X86_RBX, X86_RAX, xv);         // array_part[rax] = xv
        return;
    }

    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_SET (pc=%d)", st->pc);
    if (!st->is_pure) {                                              // slow variant: keys may be
        x86_cache_flush(cache, cb);                                  // tagged; use the generic helper
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
        emit_load_vm_win(cb, st->ctx);                               // rcx = vm
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(table_reg)); // rdx = table value
        x86_emit_load_r64_rbp(cb, X86_R8, x86_slot_disp(key_reg));   // r8 = key value
        x86_emit_load_r64_rbp(cb, X86_R9, x86_slot_disp(val_reg));   // r9 = value
#else
        emit_load_vm_sysv(cb, st->ctx);                              // rdi = vm
        x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(table_reg)); // rsi = table value
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(key_reg));  // rdx = key value
        x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(val_reg));  // rcx = value
#endif
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_table_set);  // call [rip+pool]
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
        x86_cache_clear(cache);                                      // callee clobbered all xmm
        return;                                                      // store is complete
    }
    // fast path guard: table_set_int only serves exact 1-based integers from a computed key
    x86_cache_flush(cache, cb);                                      // spill everything first
    int hoist = -1;                                                  // hoisted invariant key?
    if (st->info)
        for (int k = 0; k < st->info->n_hoisted_keys; k++)
            if (st->info->hoisted_key_slot[k] == key_reg) { hoist = k; break; }
    int xk2 = -1, xg = -1;
    size_t miss_nan = 0, miss_frac = 0;
    if (hoist < 0) {                                                 // per-use integrality check
        xk2 = x86_cache_alloc_excl(cache, cb, -1, -1);                // untracked key scratch
        xg = x86_cache_alloc_excl(cache, cb, xk2, -1);                // round-trip scratch
        if (xk2 < 0 || xg < 0)
            JIT_FATAL("cache full: TABLE_SET guard (pc=%d)", st->pc);
        x86_emit_movsd_load(cb, xk2, x86_slot_disp(key_reg));             // key from frame (fresh)
        x86_emit_cvttsd2si_edx(cb, xk2);                                  // edx = (int)key
        // cvtsi2sd xmm(xg), rdx — integrality round-trip
        emit_u8(cb, 0xF2);
        emit_u8(cb, (xg >= 8) ? 0x4C : 0x48);                            // rex.w (+rex.r for xmm8-15)
        emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
        emit_u8(cb, 0xC0 | ((xg & 7) << 3) | (X86_RDX & 7));
        x86_emit_ucomisd_rr(cb, xk2, xg);                                 // key vs (double)(int)key
        miss_nan = emit_jcc32_placeholder(cb, 0x8A);              // jp: unordered (NaN key)
        miss_frac = emit_jcc32_placeholder(cb, 0x85);             // jne: fractional / huge
    }

    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg

#if defined(_WIN32) || defined(_WIN64)
    if (hoist >= 0) {                                                // key truncated once already
        int hg = st->info->hoisted_key_gpr[hoist];
        if (hg >= 0) {
            emit_u8(cb, (hg >= 8) ? 0x44 : 0x40);                   // rex.r for r8-r15
            emit_u8(cb, 0x8B);                                      // mov edx, hg_d
            emit_u8(cb, 0xC0 | ((X86_RDX & 7) << 3) | (hg & 7));
        } else {
            x86_emit_load_r64_rbp(cb, X86_RDX,
                                   x86_slot_disp(st->info->hoisted_key_fslot[hoist]));
        }
    } else {
        x86_emit_cvttsd2si_edx(cb, xk2);                                 // edx = (int)key
        x86_emit_dec_edx(cb);                                        // 1-based -> 0-based
    }
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg));    // rax = regs[table_reg]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // win64: rcx = table
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(val_reg));       // rax = value bits
    emit_u8(cb, 0x49); emit_u8(cb, 0x89); emit_u8(cb, 0xC0);         // win64: r8 = value
#else
    if (hoist >= 0) {                                                // key truncated once already
        int hg = st->info->hoisted_key_gpr[hoist];
        if (hg >= 0) {
            emit_u8(cb, (hg >= 8) ? 0x44 : 0x40);                   // rex.r for r8-r15
            emit_u8(cb, 0x8B);                                      // mov edx, hg_d
            emit_u8(cb, 0xC0 | ((X86_RDX & 7) << 3) | (hg & 7));
        } else {
            x86_emit_load_r64_rbp(cb, X86_RDX,
                                   x86_slot_disp(st->info->hoisted_key_fslot[hoist]));
        }
    } else {
        x86_emit_cvttsd2si_edx(cb, xk2);                                 // edx = (int)key
        x86_emit_dec_edx(cb);                                        // 1-based -> 0-based
    }
    emit_u8(cb, 0x89); emit_u8(cb, 0xD6);                            // sysv: esi = edx
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(table_reg));    // rax = regs[table_reg]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC7);         // sysv: rdi = table
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(val_reg));       // rax = value bits
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC2);         // sysv: rdx = value
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&table_set_int);  // call [rip+pool] (grows array_part)
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(cache);                                          // the call clobbers all xmm
    size_t done_jmp = emit_jmp32_placeholder(cb);                    // jmp .done (helper emits E9)

    size_t miss_at = cb->len;                                        // .miss: full table_set
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_SET (pc=%d)", st->pc);
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
    emit_load_vm_win(cb, st->ctx);                                   // rcx = vm
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(table_reg));    // rdx = table value
    x86_emit_load_r64_rbp(cb, X86_R8, x86_slot_disp(key_reg));       // r8 = key value
    x86_emit_load_r64_rbp(cb, X86_R9, x86_slot_disp(val_reg));       // r9 = value
#else
    emit_load_vm_sysv(cb, st->ctx);                                  // rdi = vm
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(table_reg));    // rsi = table value
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(key_reg));      // rdx = key value
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(val_reg));      // rcx = value
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_table_set);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(cache);                                          // the call clobbers all xmm
    patch_rel32(cb, done_jmp, cb->len);                              // .done:
    patch_rel32(cb, miss_nan, miss_at);                              // NaN key -> helper
    patch_rel32(cb, miss_frac, miss_at);                             // fractional key -> helper
}

// OP_TABLE_SET_INT: constant integer index into array_part
static void loop_table_set_int(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xv = x86_cache_load(cache, cb, st->b);                       // load value to store
    if (xv < 0) JIT_FATAL("cache full: TABLE_SET_INT val=%d (pc=%d)", st->b, st->pc);
    x86_emit_movsd_store_base(cb, X86_RBX, xv, (st->a - 1) * 8);     // array_part[a-1] = xv
}

// OP_TABLE_SET_CONST: tbl[const_str] = val; inline tier-0 walk + helper fallback
static void loop_table_set_const(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for TABLE_SET_CONST (pc=%d)", st->pc);
    if (cb->len + 2048 > cb->cap)                                    // buffer overflow guard
        JIT_FATAL("code buffer too small for TABLE_SET_CONST (pc=%d)", st->pc);

    int d = st->d;                                                   // table register slot
    int a = st->a;                                                   // key constant index
    int b = st->b;                                                   // value register slot
    StringObject* key_str = (StringObject*)st->chunk->constants[a].cached_str;

    int xt = cache->slot_reg[d];                                     // table already cached?
    if (xt >= 0) x86_emit_movq_rax_xmm(cb, xt);                      // rax = raw table value
    else         x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(d));

    x86_loop_mov_imm64(st, X86_R11, X86_TAG_MASK);                   // r11 = tag mask (staged?)
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw value
    emit_u8(cb, 0x4C); emit_u8(cb, 0x21); emit_u8(cb, 0xDA);         // and rdx, r11
    x86_loop_mov_imm64(st, X86_R11, X86_TABLE_BITS);                 // r11 = table tag (staged?)
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                          // is it a table?
    size_t jne_not_table = emit_jcc32_placeholder(cb, 0x85);         // jne .not_table

    x86_emit_clear_high16_rax(cb);                                   // strip tag: rax = Table*
    x86_loop_mov_imm64(st, X86_R11, (uint64_t)(uintptr_t)key_str);   // r11 = key pointer (staged?)
    x86_emit_movzx_r32_m8(cb, X86_RDX, X86_R11, SINTER_SO_HASH_COMPUTED);  // rdx = key->hash_computed
    x86_emit_test_r32(cb, X86_RDX, X86_RDX);                         // hash already computed?
    size_t jz_slow_hash = emit_jcc32_placeholder(cb, 0x84);          // jz .slow
    x86_emit_load_r32_base(cb, X86_R8, X86_R11, SINTER_SO_HASH);       // r8d = key->hash
    x86_emit_load_r32_base(cb, X86_RDX, X86_RAX, SINTER_TBL_CAPACITY); // edx = capacity
    emit_u8(cb, 0x8D); emit_u8(cb, 0x72); emit_u8(cb, 0xFF);         // lea esi, [rdx-1]
    x86_emit_test_r32(cb, X86_RSI, X86_RDX);                         // capacity power-of-two?
    size_t jnz_slow_cap = emit_jcc32_placeholder(cb, 0x85);          // jnz .slow
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R8);                       // rdx = hash
    x86_emit_and_r32(cb, X86_RDX, X86_RSI);                          // bucket = hash & (cap-1)
    x86_emit_load_r64_base(cb, X86_R9, X86_RAX, SINTER_TBL_ENTRIES);   // r9 = entries
    x86_emit_test_r64(cb, X86_R9, X86_R9);                           // entries non-null?
    size_t jz_slow_nohash = emit_jcc32_placeholder(cb, 0x84);        // jz .slow
    x86_emit_load_r64_idx8(cb, X86_R10, X86_R9, X86_RDX);            // r10 = entries[bucket]
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // bucket non-empty?
    size_t jz_slow_empty = emit_jcc32_placeholder(cb, 0x84);         // jz .slow

    size_t walk_off = cb->len;                                       // .walk label
    x86_emit_load_r32_base(cb, X86_RDX, X86_R10, SINTER_TE_HASH);      // rdx = entry->hash
    x86_emit_cmp_r32(cb, X86_RDX, X86_R8);                           // hash match?
    size_t jne_next = emit_jcc32_placeholder(cb, 0x85);              // jne .next
    x86_emit_load_r64_base(cb, X86_RSI, X86_R10, SINTER_TE_KEY);       // rsi = entry->key
    x86_emit_clear_high16_rsi(cb);                                   // strip tag
    x86_emit_cmp_r64(cb, X86_RSI, X86_R11);                          // pointer match?
    size_t je_hit = emit_jcc32_placeholder(cb, 0x84);                // je .hit

    patch_rel32(cb, jne_next, cb->len);                              // .next:
    x86_emit_load_r64_base(cb, X86_R10, X86_R10, SINTER_TE_NEXT);      // r10 = entry->next
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // next non-null?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jnz .walk
    { int32_t rel = (int32_t)walk_off - (int32_t)(cb->len + 4);
      emit_i32(cb, rel); }

    size_t slow_off = cb->len;                                       // .slow label
    patch_rel32(cb, jz_slow_hash,   slow_off);
    patch_rel32(cb, jnz_slow_cap,   slow_off);
    patch_rel32(cb, jz_slow_nohash, slow_off);
    patch_rel32(cb, jz_slow_empty,  slow_off);

    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                      // win64: rcx = table
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R11);                      // win64: rdx = key
#else
    x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);                      // sysv: rdi = table
    x86_emit_mov_r64_r64(cb, X86_RSI, X86_R11);                      // sysv: rsi = key
#endif
    {
        int xv = cache->slot_reg[b];                                 // value in cache?
#if defined(_WIN32) || defined(_WIN64)
        if (xv >= 0) x86_emit_movq_gpr_xmm(cb, X86_R8, xv);          // win64: r8 = value
        else         x86_emit_load_r64_rbp(cb, X86_R8, x86_slot_disp(b));
#else
        if (xv >= 0) x86_emit_movq_gpr_xmm(cb, X86_RDX, xv);         // sysv: rdx = value
        else         x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(b));
#endif
    }
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_table_set_const);  // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    size_t jmp_done_from_slow = emit_jmp32_placeholder(cb);          // jmp .done

    size_t not_table_off = cb->len;                                  // .not_table:
    patch_rel32(cb, jne_not_table, not_table_off);
    size_t jmp_done_from_none = emit_jmp32_placeholder(cb);          // jmp .done

    size_t hit_off = cb->len;                                        // .hit:
    patch_rel32(cb, je_hit, hit_off);
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_lea_r64_base(cb, X86_RCX, X86_R10, SINTER_TE_VALUE);      // win64: rcx = &entry->value
#else
    x86_emit_lea_r64_base(cb, X86_RDI, X86_R10, SINTER_TE_VALUE);      // sysv: rdi = &entry->value
#endif
    {
        int xv = cache->slot_reg[b];                                 // value in cache?
#if defined(_WIN32) || defined(_WIN64)
        if (xv >= 0) x86_emit_movq_gpr_xmm(cb, X86_RDX, xv);         // win64: rdx = value
        else         x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(b));
#else
        if (xv >= 0) x86_emit_movq_gpr_xmm(cb, X86_RSI, xv);         // sysv: rsi = value
        else         x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(b));
#endif
    }
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_store_slot);  // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    size_t jmp_done_from_hit = emit_jmp32_placeholder(cb);           // jmp .done

    size_t done_off = cb->len;                                       // .done:
    patch_rel32(cb, jmp_done_from_slow, done_off);
    patch_rel32(cb, jmp_done_from_none, done_off);
    patch_rel32(cb, jmp_done_from_hit,  done_off);
}

// basic tier: OP_TABLE_GET_CONST lowered inline
bool x86_func_emit_table_get_const_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->mask_reg < 0) return false;                              // qnan mask not hoisted:
    if (cb->len + 1024 > cb->cap)                                    // rare tier shape, stay
        JIT_FATAL("code buffer too small for GET_CONST (func=%d pc=%d)",  // with the helper
                  st->func_idx, st->pc);

    int d = st->d;                                                   // dest slot
    int a = st->a;                                                   // table slot
    StringObject* key = (StringObject*)st->chunk->constants[st->b].cached_str;
    if (st->pair_slot < 0) return false;                             // scratch staging slot

    x86_cache_flush(cache, cb);                                      // helper paths read memory

    int xt = (a >= 0 && a < JIT_MAX_SLOTS) ? cache->slot_reg[a] : -1;
    if (xt >= 0) x86_emit_movq_rax_xmm(cb, xt);                      // rax = cached table bits
    else         x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(a));

    x86_emit_movabs_r64(cb, X86_R11, X86_TAG_MASK);                  // r11 = full tag mask
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw value
    x86_emit_and_r64(cb, X86_RDX, X86_R11);                          // rdx &= mask
    x86_emit_movabs_r64(cb, X86_R11, X86_TABLE_BITS);                // r11 = table tag bits
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                          // is it a table?
    size_t jne_not_table = emit_jcc32_placeholder(cb, 0x85);         // jne .not_table

    x86_emit_clear_high16_rax(cb);                                   // rax = Table*
    x86_emit_movabs_r64(cb, X86_R11, (uint64_t)(uintptr_t)key);      // r11 = interned key
    x86_emit_movzx_r32_m8(cb, X86_RDX, X86_R11, SINTER_SO_HASH_COMPUTED);
    x86_emit_test_r32(cb, X86_RDX, X86_RDX);                         // hash already computed?
    size_t jz_slow_hash = emit_jcc32_placeholder(cb, 0x84);          // jz .slow
    x86_emit_load_r32_base(cb, X86_R8, X86_R11, SINTER_SO_HASH);       // r8d = key->hash
    x86_emit_load_r32_base(cb, X86_RDX, X86_RAX, SINTER_TBL_CAPACITY); // edx = capacity
    emit_u8(cb, 0x8D); emit_u8(cb, 0x72); emit_u8(cb, 0xFF);         // lea esi, [rdx-1]
    x86_emit_test_r32(cb, X86_RSI, X86_RDX);                         // capacity power-of-two?
    size_t jnz_slow_cap = emit_jcc32_placeholder(cb, 0x85);          // jnz .slow
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R8);                       // rdx = hash
    x86_emit_and_r32(cb, X86_RDX, X86_RSI);                          // bucket = hash & (cap-1)
    x86_emit_load_r64_base(cb, X86_R9, X86_RAX, SINTER_TBL_ENTRIES);   // r9 = entries
    x86_emit_test_r64(cb, X86_R9, X86_R9);                           // entries non-null?
    size_t jz_slow_nohash = emit_jcc32_placeholder(cb, 0x84);        // jz .slow
    x86_emit_load_r64_idx8(cb, X86_R10, X86_R9, X86_RDX);            // r10 = entries[bucket]
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // bucket non-empty?
    size_t jz_slow_empty = emit_jcc32_placeholder(cb, 0x84);         // jz .slow

    size_t walk_off = cb->len;                                       // .walk label
    x86_emit_load_r32_base(cb, X86_RDX, X86_R10, SINTER_TE_HASH);      // edx = entry->hash
    x86_emit_cmp_r32(cb, X86_RDX, X86_R8);                           // hash match?
    size_t jne_next = emit_jcc32_placeholder(cb, 0x85);               // jne .next
    x86_emit_load_r64_base(cb, X86_RSI, X86_R10, SINTER_TE_KEY);       // rsi = entry->key
    x86_emit_clear_high16_rsi(cb);                                   // strip tag
    x86_emit_cmp_r64(cb, X86_RSI, X86_R11);                          // pointer match?
    size_t je_hit = emit_jcc32_placeholder(cb, 0x84);                // je .hit

    patch_rel32(cb, jne_next, cb->len);                              // .next:
    x86_emit_load_r64_base(cb, X86_R10, X86_R10, SINTER_TE_NEXT);      // r10 = entry->next
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // next non-null?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jnz .walk
    { int32_t rel = (int32_t)walk_off - (int32_t)(cb->len + 4);
      emit_i32(cb, rel); }

    size_t slow_off = cb->len;                                       // .slow: full helper
    patch_rel32(cb, jz_slow_hash,   slow_off);
    patch_rel32(cb, jnz_slow_cap,   slow_off);
    patch_rel32(cb, jz_slow_nohash, slow_off);
    patch_rel32(cb, jz_slow_empty,  slow_off);
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_lea_r64_base(cb, X86_RCX, X86_RBP, x86_slot_disp(d));    // win64: rcx = &frame[d]
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(a));            // win64: rdx = table
    x86_emit_movabs_r64(cb, X86_R8, (uint64_t)(uintptr_t)key);       // win64: r8 = key
#else
    x86_emit_lea_r64_base(cb, X86_RDI, X86_RBP, x86_slot_disp(d));    // sysv: rdi = &frame[d]
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(a));            // sysv: rsi = table
    x86_emit_movabs_r64(cb, X86_RDX, (uint64_t)(uintptr_t)key);      // sysv: rdx = key
#endif
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&jit_op_table_get_const);  // call [rip+pool]
    size_t jmp_done_from_slow = emit_jmp32_placeholder(cb);          // jmp .done

    // .store: rax = the new value on entry
    size_t not_table_off = cb->len;                                  // .not_table: none
    patch_rel32(cb, jne_not_table, not_table_off);
    x86_emit_movabs_rax(cb, X86_NONE_BITS);                          // rax = none result
    emit_u8(cb, 0xE9);                                               // jmp .store_rax
    size_t jmp_store_from_none = cb->len;
    emit_i32(cb, 0);

    size_t hit_off = cb->len;                                         // .hit:
    patch_rel32(cb, je_hit, hit_off);
    x86_emit_load_r64_base(cb, X86_RAX, X86_R10, SINTER_TE_VALUE);     // rax = entry->value
    emit_u8(cb, 0xE9);                                               // jmp .store_rax
    size_t jmp_store_from_hit = cb->len;
    emit_i32(cb, 0);

    size_t store_off = cb->len;                                      // .store_rax:
    { int32_t rel = (int32_t)store_off - (int32_t)(jmp_store_from_none + 4);
      memcpy(cb->buf + jmp_store_from_none, &rel, 4); }
    { int32_t rel = (int32_t)store_off - (int32_t)(jmp_store_from_hit + 4);
      memcpy(cb->buf + jmp_store_from_hit, &rel, 4); }
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(d));            // rsi = old dest value
    x86_emit_store_r64_rbp(cb, X86_RSI, x86_slot_disp(st->pair_slot));  // scratch = old
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(d));           // frame[d] = new (early)
    int m = x86_func_mask_reg(st);                                   // rbx live across calls
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(d));            // win64: rcx = new value
#else
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(d));            // sysv: rdi = new value
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RDI);                      // rdx = copy for the
    x86_emit_and_r64(cb, X86_RDX, m);                                 // destructive test
    x86_emit_cmp_r64(cb, X86_RDX, m);                                 // (new & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne .no_inc (untagged)
    size_t jne_no_inc = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&jit_incref_value);        // slot owns the hit ref
    int32_t no_inc_rel = (int32_t)cb->len - (int32_t)(jne_no_inc + 4);
    memcpy(cb->buf + jne_no_inc, &no_inc_rel, 4);                    // patch skip jump
    size_t no_inc_off = cb->len;                                     // .no_inc:

#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->pair_slot)); // win64: rcx = old
#else
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->pair_slot)); // sysv: rdi = old
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RDI);                      // rdx = copy for the
    x86_emit_and_r64(cb, X86_RDX, m);                                 // destructive test
    x86_emit_cmp_r64(cb, X86_RDX, m);                                 // (old & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne .done (untagged)
    size_t jne_done = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&value_decref);            // release old heap ref
    int32_t done_rel = (int32_t)cb->len - (int32_t)(jne_done + 4);
    memcpy(cb->buf + jne_done, &done_rel, 4);                        // patch done jump

    size_t done_off = cb->len;                                       // .done:
    (void)no_inc_off;
    patch_rel32(cb, jmp_done_from_slow, done_off);
    x86_cache_clear(cache);                                          // calls clobbered all xmm
    st->did_flush = true;                                            // emit loop must not flush
    return true;                                                     // inline lowering emitted
}

// basic tier: OP_TABLE_SET_CONST lowered inline; false = emit the legacy helper
bool x86_func_emit_table_set_const_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->mask_reg < 0) return false;                              // qnan mask not hoisted:
    if (cb->len + 1024 > cb->cap)                                    // rare tier shape, stay
        JIT_FATAL("code buffer too small for SET_CONST (func=%d pc=%d)",  // with the helper
                  st->func_idx, st->pc);

    int d = st->d;                                                   // table slot
    int b = st->b;                                                   // value slot
    StringObject* key = (StringObject*)st->chunk->constants[st->a].cached_str;
    if (st->pair_slot < 0) return false;                             // scratch staging slot

    x86_cache_flush(cache, cb);                                      // helper paths read memory

    int xt = (d >= 0 && d < JIT_MAX_SLOTS) ? cache->slot_reg[d] : -1;
    if (xt >= 0) x86_emit_movq_rax_xmm(cb, xt);                      // rax = cached table bits
    else         x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(d));

    x86_emit_movabs_r64(cb, X86_R11, X86_TAG_MASK);                  // r11 = full tag mask
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw value
    x86_emit_and_r64(cb, X86_RDX, X86_R11);                          // rdx &= mask
    x86_emit_movabs_r64(cb, X86_R11, X86_TABLE_BITS);                // r11 = table tag bits
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                          // is it a table?
    size_t jne_not_table = emit_jcc32_placeholder(cb, 0x85);         // jne .not_table

    x86_emit_clear_high16_rax(cb);                                   // rax = Table*
    x86_emit_movabs_r64(cb, X86_R11, (uint64_t)(uintptr_t)key);      // r11 = interned key
    x86_emit_movzx_r32_m8(cb, X86_RDX, X86_R11, SINTER_SO_HASH_COMPUTED);
    x86_emit_test_r32(cb, X86_RDX, X86_RDX);                         // hash already computed?
    size_t jz_slow_hash = emit_jcc32_placeholder(cb, 0x84);          // jz .slow
    x86_emit_load_r32_base(cb, X86_R8, X86_R11, SINTER_SO_HASH);       // r8d = key->hash
    x86_emit_load_r32_base(cb, X86_RDX, X86_RAX, SINTER_TBL_CAPACITY); // edx = capacity
    emit_u8(cb, 0x8D); emit_u8(cb, 0x72); emit_u8(cb, 0xFF);         // lea esi, [rdx-1]
    x86_emit_test_r32(cb, X86_RSI, X86_RDX);                         // capacity power-of-two?
    size_t jnz_slow_cap = emit_jcc32_placeholder(cb, 0x85);          // jnz .slow
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_R8);                       // rdx = hash
    x86_emit_and_r32(cb, X86_RDX, X86_RSI);                          // bucket = hash & (cap-1)
    x86_emit_load_r64_base(cb, X86_R9, X86_RAX, SINTER_TBL_ENTRIES);   // r9 = entries
    x86_emit_test_r64(cb, X86_R9, X86_R9);                           // entries non-null?
    size_t jz_slow_nohash = emit_jcc32_placeholder(cb, 0x84);        // jz .slow
    x86_emit_load_r64_idx8(cb, X86_R10, X86_R9, X86_RDX);            // r10 = entries[bucket]
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // bucket non-empty?
    size_t jz_slow_empty = emit_jcc32_placeholder(cb, 0x84);         // jz .slow

    size_t walk_off = cb->len;                                       // .walk label
    x86_emit_load_r32_base(cb, X86_RDX, X86_R10, SINTER_TE_HASH);      // edx = entry->hash
    x86_emit_cmp_r32(cb, X86_RDX, X86_R8);                           // hash match?
    size_t jne_next = emit_jcc32_placeholder(cb, 0x85);               // jne .next
    x86_emit_load_r64_base(cb, X86_RSI, X86_R10, SINTER_TE_KEY);       // rsi = entry->key
    x86_emit_clear_high16_rsi(cb);                                   // strip tag
    x86_emit_cmp_r64(cb, X86_RSI, X86_R11);                          // pointer match?
    size_t je_hit = emit_jcc32_placeholder(cb, 0x84);                // je .hit

    patch_rel32(cb, jne_next, cb->len);                              // .next:
    x86_emit_load_r64_base(cb, X86_R10, X86_R10, SINTER_TE_NEXT);      // r10 = entry->next
    x86_emit_test_r64(cb, X86_R10, X86_R10);                         // next non-null?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jnz .walk
    { int32_t rel = (int32_t)walk_off - (int32_t)(cb->len + 4);
      emit_i32(cb, rel); }

    size_t slow_off = cb->len;                                       // .slow: insert path
    patch_rel32(cb, jz_slow_hash,   slow_off);
    patch_rel32(cb, jnz_slow_cap,   slow_off);
    patch_rel32(cb, jz_slow_nohash, slow_off);
    patch_rel32(cb, jz_slow_empty,  slow_off);
#if defined(_WIN32) || defined(_WIN64)
    if (st->vm_slot >= 0)
        x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->vm_slot));
    else
        x86_pool_load_vm(cb, st->ctx, X86_RCX);                      // win64: rcx = vm
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(d));            // win64: rdx = table
    x86_emit_movabs_r64(cb, X86_R8, (uint64_t)(uintptr_t)key);       // win64: r8 = key
    x86_emit_load_r64_rbp(cb, X86_R9, x86_slot_disp(b));            // win64: r9 = value
#else
    if (st->vm_slot >= 0)
        x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->vm_slot));
    else
        x86_pool_load_vm(cb, st->ctx, X86_RDI);                      // sysv: rdi = vm
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(d));            // sysv: rsi = table
    x86_emit_movabs_r64(cb, X86_RDX, (uint64_t)(uintptr_t)key);      // sysv: rdx = key
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(b));            // sysv: rcx = value
#endif
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&jit_op_table_set_const);  // full insert-or-update
    size_t jmp_done_from_slow = emit_jmp32_placeholder(cb);          // jmp .done

    size_t not_table_off = cb->len;                                  // .not_table: skip
    patch_rel32(cb, jne_not_table, not_table_off);
    size_t jmp_done_from_none = emit_jmp32_placeholder(cb);          // defensive: no store

    size_t hit_off = cb->len;                                        // .hit: update in place
    patch_rel32(cb, je_hit, hit_off);
    // the incref/decref calls below clobber every volatile register
    x86_emit_load_r64_base(cb, X86_RAX, X86_R10, SINTER_TE_VALUE);    // rax = old entry value
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->pair_slot));  // scratch = old
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(b));            // rax = new (frame[b])
    x86_emit_store_r64_base(cb, X86_R10, X86_RAX, SINTER_TE_VALUE);   // entry->value = new
    int m = x86_func_mask_reg(st);                                   // rbx lives across calls
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(b));            // win64: rcx = new value
#else
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(b));            // sysv: rdi = new value
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RDI);                      // rdx = copy for the
    x86_emit_and_r64(cb, X86_RDX, m);                                 // destructive test
    x86_emit_cmp_r64(cb, X86_RDX, m);                                 // (new & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne .no_inc (untagged)
    size_t jne_no_inc = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&jit_incref_value);        // entry takes a reference
    int32_t no_inc_rel = (int32_t)cb->len - (int32_t)(jne_no_inc + 4);
    memcpy(cb->buf + jne_no_inc, &no_inc_rel, 4);                    // patch skip jump
    size_t no_inc_off = cb->len;                                     // .no_inc:

#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->pair_slot)); // win64: rcx = old
#else
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->pair_slot)); // sysv: rdi = old
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RDI);                      // rdx = copy for the
    x86_emit_and_r64(cb, X86_RDX, m);                                 // destructive test
    x86_emit_cmp_r64(cb, X86_RDX, m);                                 // (old & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne .done (untagged)
    size_t jne_done = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx,
                     (uint64_t)(uintptr_t)&value_decref);            // release replaced ref
    int32_t done_rel = (int32_t)cb->len - (int32_t)(jne_done + 4);
    memcpy(cb->buf + jne_done, &done_rel, 4);                        // patch done jump

    size_t done_off = cb->len;                                       // .done:
    (void)no_inc_off;
    patch_rel32(cb, jmp_done_from_slow, done_off);
    patch_rel32(cb, jmp_done_from_none, done_off);
    x86_cache_clear(cache);                                          // calls clobbered all xmm
    st->did_flush = true;                                            // emit loop must not flush
    return true;                                                     // inline lowering emitted
}

// loop body dispatch for the table category
void x86_loop_emit_table(X86LoopBodyState* st) {
    // literal-index stores share the raw-store hazard
    if (st->op == OP_TABLE_SET_INT &&
        (st->b < 0 || st->b >= 64 ||
         ((st->info->tagged_slots >> st->b) & 1ULL))) {
        CodeBuf* cb = st->cb;                                        // destination code buffer
        if (st->save_slot < 0)
            JIT_FATAL("no save slot for TABLE_SET_INT (pc=%d)", st->pc);
        x86_cache_flush(st->cache, cb);                              // helper reads memory
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg,
                              x86_slot_disp(st->save_slot));         // save frame_reg (arg reg)
#if defined(_WIN32) || defined(_WIN64)
        emit_load_vm_win(cb, st->ctx);                               // rcx = vm
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d));   // rdx = table value
        emit_u8(cb, 0x41); emit_u8(cb, 0xB8); emit_u32(cb, (uint32_t)st->a);  // r8d = 1-based idx
        x86_emit_load_r64_rbp(cb, X86_R9, x86_slot_disp(st->b));    // r9 = value
#else
        emit_load_vm_sysv(cb, st->ctx);                              // rdi = vm
        x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(st->d));   // rsi = table value
        emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->a);           // edx = 1-based idx
        x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->b));   // rcx = value
#endif
        x86_pool_call_fn(cb, st->ctx,
                         (uint64_t)(uintptr_t)&jit_op_table_set_int);
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg,
                              x86_slot_disp(st->save_slot));         // restore frame_reg
        x86_cache_clear(st->cache);                                  // call clobbered all xmm
        return;
    }
    switch (st->op) {
        case OP_TABLE_GET: case OP_TABLE_GET_NUM: loop_table_get(st);       break;
        case OP_TABLE_GET_INT:                    loop_table_get_int(st);   break;
        case OP_TABLE_GET_CONST:                  loop_table_get_const(st); break;
        case OP_TABLE_SET: case OP_TABLE_SET_NUM: loop_table_set(st);       break;
        case OP_TABLE_SET_INT:                    loop_table_set_int(st);   break;
        case OP_TABLE_SET_CONST:                  loop_table_set_const(st); break;
        case OP_TABLE_GET_KEY_STR:                loop_table_get_key_str(st); break;
        case OP_TABLE_SET_KEY_STR:                loop_table_set_key_str(st); break;
        default:
            JIT_FATAL("loop table category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}
