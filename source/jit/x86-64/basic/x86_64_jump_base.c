// source/jit/x86-64/basic/x86_64_jump_base.c
// Basic-tier jumps: checked comparison branches
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "x86_64_emit_base_internal.h"

void func_emit_jump_cmp_base(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    // ordering jumps on raw bits
    if (st->op == OP_JUMP_IF_LT || st->op == OP_JUMP_IF_GT ||
        st->op == OP_JUMP_IF_LTE || st->op == OP_JUMP_IF_GTE) {
        bool left_first = (st->op == OP_JUMP_IF_GT || st->op == OP_JUMP_IF_GTE);
        uint8_t jcc = (st->op == OP_JUMP_IF_LT || st->op == OP_JUMP_IF_GT) ? 0x87 : 0x83;
        int xa, xb;
        load_cmp_operands(st, &xa, &xb);                             // load both operands
        x86_emit_ucomisd_rr(cb, left_first ? xa : xb,                 // ucomisd (l, r)
                          left_first ? xb : xa);
        prepare_jump_target(st, st->d);                              // snapshot / flush cache
        emit_jcc_fixup(st, jcc);                                     // ja / jae rel32
        st->did_flush = true;
        return;
    }

    // equality jumps: inline ladder, helper only for same-tagged pairs
    uint64_t helper = 0;                                             // helper fn address
    switch (st->op) {
        case OP_JUMP_IF_EQ:  helper = (uint64_t)(uintptr_t)&jit_cmp_eq_base;  break;
        case OP_JUMP_IF_NEQ: helper = (uint64_t)(uintptr_t)&jit_cmp_ne_base;  break;
        default:
            JIT_FATAL("base jump-if: unexpected opcode %d (func=%d pc=%d)",
                      st->op, st->func_idx, st->pc);
    }
    (void)helper;                                                    // ladder inlines the call

    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: base jump-if load a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: base jump-if load b=%d (func=%d pc=%d)",
                          st->b, st->func_idx, st->pc);

    x86_func_flush_live(st);                                       // ladder helper may call
    x86_func_emit_eq_ladder(st, xa, xb);                             // al = (a == b)

    // capture the current (empty) cache state at the branch point
    prepare_jump_target(st, st->d);

    emit_u8(cb, 0xA8); emit_u8(cb, 0x01);                            // test al, 1 (bit 0 = bool value)
    emit_u8(cb, 0x0F); emit_u8(cb, (st->op == OP_JUMP_IF_EQ) ? 0x85 : 0x84);  // jne / je rel32
    x86_func_jump_fixup(st, cb->len, st->d);                         // record placeholder
    emit_i32(cb, 0);                                                 // rel32 placeholder

    st->did_flush = true;                                            // suppress merge flush
}

// function body dispatch for the jump category
