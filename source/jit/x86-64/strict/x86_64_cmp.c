// source/jit/x86-64/strict/x86_64_cmp.c
// Strict-tier comparisons: unchecked numeric compares
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "x86_64_emit_base_internal.h"

uint8_t setcc_for_cmp(Opcode op) {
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

    x86_emit_cmp_r64(cb, X86_RAX, X86_RDX);                          // bits fully equal?
    size_t p_bits_eq = x86_func_emit_jcc32(cb, 0x84);                // je .equal
    // rax/rdx are dead past the bit compare
    x86_emit_and_r64(cb, X86_RAX, m);                                 // rax &= qnan mask
    x86_emit_cmp_r64(cb, X86_RAX, m);                                 // left tagged?
    size_t p_l_num = x86_func_emit_jcc32(cb, 0x85);                  // jne .num (untagged)
    x86_emit_and_r64(cb, X86_RDX, m);                                 // rdx &= qnan mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                                 // right tagged?
    size_t p_r_num = x86_func_emit_jcc32(cb, 0x85);                  // jne .num (untagged)
    x86_emit_cmp_r64(cb, X86_RAX, X86_RDX);                           // same tag?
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
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_values_equal);  // call [rip+pool] (al = equal?)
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

void x86_func_emit_cmp(X86FuncEmitState* st) {
    // non-strict-pure: use base path for all non-num comparisons
    if (!st->is_pure && st->op != OP_CMP_EQ_NUM && st->op != OP_CMP_NEQ_NUM) {
        func_emit_cmp_base(st);
        return;
    }
    // strict tier, but the type flow could not prove the operands plain
    // numbers at this pc (globals, table reads, builtin results)
    if (st->is_pure && x86_tf_needs_check(st, TF_CHK_A | TF_CHK_B)) {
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
void x86_loop_emit_cmp(X86LoopBodyState* st) {
    // compare results are boolean bits overwriting the old slot content
    x86_loop_release_dst(st);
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
    x86_emit_cmp_box_result_pooled(cb, st->ctx, xd, setcc_for_cmp(st->op));  // pooled bool tag box
    x86_cache_put(cache, xd, st->d);
}
