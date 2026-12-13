// source/jit/x86-64/x86_64_emit_cmp.c
// Comparison emitters for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"

// returns the setcc opcode for a comparison opcode
static uint8_t setcc_for_cmp(Opcode op) {
    switch (op) {
        case OP_CMP_EQ:  case OP_CMP_EQ_NUM:  return 0x94;           // sete
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM: return 0x95;           // setne
        case OP_CMP_LT: return 0x92;                                 // setb
        case OP_CMP_GT: return 0x97;                                 // seta
        case OP_CMP_LTE:return 0x96;                                 // setbe
        default:        return 0x93;                                 // setae (gte)
    }
}

// basic tier: shared inline equality ladder for EQ/NEQ
void x86_func_emit_eq_ladder(X86FuncEmitState* st, int xa, int xb) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    int m = x86_func_mask_reg(st);                                   // rbx in basic tier

    x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);                          // rax = left bits
    x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                          // rdx = right bits
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RAX);                       // r8 = left copy
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RDX);                       // r9 = right copy

    x86_emit_cmp_r64(cb, X86_RAX, X86_RDX);                          // bits fully equal?
    size_t p_bits_eq = x86_func_emit_jcc32(cb, 0x84);                // je .equal
    x86_emit_and_r64(cb, X86_R8, m);                                 // r8 &= qnan mask
    x86_emit_cmp_r64(cb, X86_R8, m);                                 // left tagged?
    size_t p_l_num = x86_func_emit_jcc32(cb, 0x85);                  // jne .num (untagged)
    x86_emit_and_r64(cb, X86_R9, m);                                 // r9 &= qnan mask
    x86_emit_cmp_r64(cb, X86_R9, m);                                 // right tagged?
    size_t p_r_num = x86_func_emit_jcc32(cb, 0x85);                  // jne .num (untagged)
    x86_emit_cmp_r64(cb, X86_R8, X86_R9);                            // same tag?
    size_t p_tag_neq = x86_func_emit_jcc32(cb, 0x85);                // jne .neq
    size_t p_helper = x86_func_emit_jmp32(cb);                       // jmp .helper

    size_t num_off = cb->len;                                        // .num: plain numbers
    x86_emit_ucomisd_rr(cb, xa, xb);                                 // compare as doubles
    size_t p_unord = x86_func_emit_jcc32(cb, 0x8A);                  // jp .neq (unordered)
    size_t p_num_eq = x86_func_emit_jcc32(cb, 0x84);                // je .equal
    size_t p_num_ne = x86_func_emit_jmp32(cb);                      // ordered but unequal

    size_t equal_off = cb->len;                                      // .equal:
    emit_u8(cb, 0xB0); emit_u8(cb, 0x01);                            // mov al, 1
    size_t p_eq_done = x86_func_emit_jmp32(cb);                      // jmp .done

    size_t neq_off = cb->len;                                        // .neq:
    emit_u8(cb, 0xB0); emit_u8(cb, 0x00);                            // mov al, 0

    size_t helper_off = cb->len;                                     // .helper: same-tag pair
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                          // win64: rcx = left
    x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                          // win64: rdx = right
#else
    x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                          // sysv: rdi = left
    x86_emit_movq_gpr_xmm(cb, X86_RSI, xb);                          // sysv: rsi = right
#endif
    x86_emit_movabs_rax(cb, (uint64_t)(uintptr_t)&jit_op_values_equal);
    emit_u8(cb, 0xFF); emit_u8(cb, 0xD0);                            // call rax (al = equal?)
    x86_cache_clear(st->cache);                                      // call clobbered all xmm

    size_t done_off = cb->len;                                       // .done:
    x86_func_emit_patch_jcc32_to(cb, p_bits_eq, equal_off);
    x86_func_emit_patch_jcc32_to(cb, p_l_num, num_off);
    x86_func_emit_patch_jcc32_to(cb, p_r_num, num_off);
    x86_func_emit_patch_jcc32_to(cb, p_tag_neq, neq_off);
    x86_func_emit_patch_jmp32_to(cb, p_helper, helper_off);
    x86_func_emit_patch_jcc32_to(cb, p_unord, neq_off);
    x86_func_emit_patch_jcc32_to(cb, p_num_eq, equal_off);
    x86_func_emit_patch_jmp32_to(cb, p_num_ne, neq_off);
    x86_func_emit_patch_jmp32_to(cb, p_eq_done, done_off);
    (void)helper_off; (void)done_off; (void)neq_off; (void)equal_off;
    emit_u8(cb, 0x84); emit_u8(cb, 0xC0);                            // test al, al (flags for setcc)
}

// base-path emit for comparisons when !is_pure: inline ordering + eq ladder
static void func_emit_cmp_base(X86FuncEmitState* st) {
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
        x86_emit_cmp_box_result(cb, xd, setcc);                      // boxed MAKE_BOOL into xd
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
    x86_cache_flush(cache, cb);                                      // ladder helper may call
    x86_func_emit_eq_ladder(st, xa, xb);                             // al = (a == b)
    int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);           // pick a destination xmm
    if (xd < 0) JIT_FATAL("cache full: base cmp dest=%d (func=%d pc=%d)",
                          st->d, st->func_idx, st->pc);
    x86_emit_cmp_box_result(cb, xd,                                  // al holds "equal";
                            (st->op == OP_CMP_EQ || st->op == OP_CMP_EQ_NUM)  // box !al for neq:
                            ? 0x95 : 0x94);                          // setne reads zf=0 when al!=0
    x86_cache_put(cache, xd, st->d);                                 // xd now holds the result
}

// function body dispatch for the compare category
void x86_func_emit_cmp(X86FuncEmitState* st) {
    // non-strict-pure: use base path for all non-num comparisons
    if (!st->is_pure && st->op != OP_CMP_EQ_NUM && st->op != OP_CMP_NEQ_NUM) {
        func_emit_cmp_base(st);
        return;
    }
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: CMP a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: CMP b=%d (func=%d pc=%d op=%d)",
                          st->b, st->func_idx, st->pc, st->op);
    x86_emit_ucomisd_rr(cb, xa, xb);                                 // ucomisd a, b
    int xd = x86_cache_alloc_excl(cache, cb, xa, xb);                // pick dest register
    if (xd < 0) JIT_FATAL("cache full: CMP dst=%d (func=%d pc=%d op=%d)",
                          st->d, st->func_idx, st->pc, st->op);
    x86_emit_cmp_box_result(cb, xd, setcc_for_cmp(st->op));          // boxed MAKE_BOOL into xd
    x86_cache_put(cache, xd, st->d);
}

// base-path emit for a loop body comparison
static void loop_emit_cmp_base(X86LoopBodyState* st) {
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
        x86_emit_cmp_box_result(cb, xd, setcc);                      // boxed MAKE_BOOL into xd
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
void x86_loop_emit_cmp(X86LoopBodyState* st) {
    if (!st->is_pure) {                                              // base path (checked comparison)
        loop_emit_cmp_base(st);
        return;
    }
    // equality on a slot that may hold a string must use the type-dispatched helper
    if ((st->op == OP_CMP_EQ || st->op == OP_CMP_NEQ) && st->info &&
        (((st->info->str_slots >> st->a) & 1ULL) ||
         ((st->info->str_slots >> st->b) & 1ULL))) {
        loop_emit_cmp_base(st);
        return;
    }
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: CMP a=%d (pc=%d op=%d)", st->a, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: CMP b=%d (pc=%d op=%d)", st->b, st->pc, st->op);
    x86_emit_ucomisd_rr(cb, xa, xb);                                 // ucomisd a, b
    int xd = x86_cache_lookup(cache, st->d);                         // reuse d's register if cached
    if (xd == xa || xd == xb) xd = -1;                               // dest aliases a source
    if (xd < 0) xd = x86_cache_dest_reg(cache, cb, st->d, xa, xb);   // prefer d's home
    if (xd < 0) JIT_FATAL("cache full: CMP dst=%d (pc=%d op=%d)", st->d, st->pc, st->op);
    x86_emit_cmp_box_result(cb, xd, setcc_for_cmp(st->op));          // boxed MAKE_BOOL into xd
    x86_cache_put(cache, xd, st->d);
}