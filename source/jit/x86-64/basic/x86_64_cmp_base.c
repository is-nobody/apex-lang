// source/jit/x86-64/basic/x86_64_cmp_base.c
// Basic-tier comparisons: checked base paths
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "x86_64_emit_base_internal.h"

// base-path emit for comparisons when !is_pure: inline ordering + eq ladder
void func_emit_cmp_base(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    // ordering comparisons on raw bits
    if (st->op == OP_CMP_LT || st->op == OP_CMP_GT ||
        st->op == OP_CMP_LTE || st->op == OP_CMP_GTE) {
        bool left_first = (st->op == OP_CMP_GT || st->op == OP_CMP_GTE);
        uint8_t setcc = (st->op == OP_CMP_LT || st->op == OP_CMP_GT) ? 0x97 : 0x93;
        int xa = x86_cache_load(cache, cb, st->a);                   // load left operand
        if (xa < 0) JIT_FATAL("cache full: base cmp a=%d (func=%d pc=%d)",
                              st->a, st->func_idx, st->pc);
        int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);      // load right, avoid xa
        if (xb < 0) JIT_FATAL("cache full: base cmp b=%d (func=%d pc=%d)",
                              st->b, st->func_idx, st->pc);
        x86_emit_ucomisd_rr(cb, left_first ? xa : xb,                 // ucomisd (l, r)
                          left_first ? xb : xa);
        int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);       // prefer d's home
        if (xd < 0) JIT_FATAL("cache full: base cmp dest=%d (func=%d pc=%d)",
                              st->d, st->func_idx, st->pc);
        x86_emit_cmp_box_result_pooled(cb, st->ctx, xd, setcc);      // pooled MAKE_BOOL into xd
        x86_cache_put(cache, xd, st->d);                             // xd now holds the result
        return;
    }

    // equality: inline ladder, helper only for same-tagged pairs
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: base cmp load a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: base cmp load b=%d (func=%d pc=%d)",
                          st->b, st->func_idx, st->pc);
    x86_func_flush_live(st);                                       // ladder helper may call
    x86_func_emit_eq_ladder(st, xa, xb);                             // al = (a == b)
    int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);           // pick a destination xmm
    if (xd < 0) JIT_FATAL("cache full: base cmp dest=%d (func=%d pc=%d)",
                          st->d, st->func_idx, st->pc);
    x86_emit_cmp_box_result_pooled(cb, st->ctx, xd,                  // al holds "equal";
                            (st->op == OP_CMP_EQ || st->op == OP_CMP_EQ_NUM)  // box !al for neq:
                            ? 0x95 : 0x94);                          // setne reads zf=0 when al!=0
    x86_cache_put(cache, xd, st->d);                                 // xd now holds the result
}

// function body dispatch for the compare category
void loop_emit_cmp_base(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->save_slot < 0)                                           // helper path needs a slot
        JIT_FATAL("no save slot for CMP helper (pc=%d)", st->pc);   // scan/emitter mismatch

    // ordering comparisons on raw bits: ucomisd + swapped-operand setcc
    if (st->op == OP_CMP_LT || st->op == OP_CMP_GT ||
        st->op == OP_CMP_LTE || st->op == OP_CMP_GTE) {
        uint8_t setcc;                                               // swapped-operand setcc
        switch (st->op) {
            case OP_CMP_LT:  setcc = 0x97; break;                    // b >  a  (seta)
            case OP_CMP_LTE: setcc = 0x93; break;                    // b >= a  (setae)
            case OP_CMP_GT:  setcc = 0x92; break;                    // b <  a  (setb)
            default:         setcc = 0x96; break;                    // b <= a  (setbe)
        }
        int xa = x86_cache_load(cache, cb, st->a);                   // load left operand
        if (xa < 0) JIT_FATAL("cache full: loop base cmp a=%d (pc=%d)", st->a, st->pc);
        int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);      // load right, avoid xa
        if (xb < 0) JIT_FATAL("cache full: loop base cmp b=%d (pc=%d)", st->b, st->pc);
        x86_emit_ucomisd_rr(cb, xb, xa);                             // ucomisd b, a
        int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);       // prefer d's home
        if (xd < 0) JIT_FATAL("cache full: loop base cmp dst=%d (pc=%d)", st->d, st->pc);
        x86_emit_cmp_box_result_pooled(cb, st->ctx, xd, setcc);      // boxed MAKE_BOOL into xd
        x86_cache_put(cache, xd, st->d);                             // xd now holds the result
        return;
    }

    // EQ/NEQ (and the _NUM aliases): keep the type-dispatched helper call
    uint64_t helper = 0;                                             // helper fn address
    switch (st->op) {
        case OP_CMP_EQ:  case OP_CMP_EQ_NUM:  helper = (uint64_t)(uintptr_t)&jit_cmp_eq_base; break;
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM: helper = (uint64_t)(uintptr_t)&jit_cmp_ne_base; break;
        default:
            JIT_FATAL("loop base cmp: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }

    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: loop base cmp a=%d (pc=%d)", st->a, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: loop base cmp b=%d (pc=%d)", st->b, st->pc);
    // sysv arg0 shares the register with the loop's frame base
    x86_cache_flush(cache, cb);                                      // flush dirty slots before the call
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                          // win64 arg0 = rcx
    x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                          // win64 arg1 = rdx
#else
    x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                          // sysv arg0 = rdi
    x86_emit_movq_gpr_xmm(cb, X86_RSI, xb);                          // sysv arg1 = rsi
#endif
    x86_pool_call_fn(cb, st->ctx, helper);                          // call [rip+pool]
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg

    int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);           // pick a destination xmm
    if (xd < 0) JIT_FATAL("cache full: loop base cmp dst=%d (pc=%d)", st->d, st->pc);
    x86_emit_movq_xmm_rax(cb, xd);                                   // xd = raw result bits
    x86_cache_put(cache, xd, st->d);                                 // xd now holds the result
}

// loop body dispatch for the compare category
