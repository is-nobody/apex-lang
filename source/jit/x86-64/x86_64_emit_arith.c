// source/jit/x86-64/x86_64_emit_arith.c
// Arithmetic emitters for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

#include "x86_64_emit_internal.h"

// emits OP_ADD/SUB/MUL/DIV for a function body instruction
static void func_emit_bin_arith(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: arith a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: arith b=%d (func=%d pc=%d op=%d)",
                          st->b, st->func_idx, st->pc, st->op);
    uint8_t arith_op;                                                // sse opcode
    switch (st->op) {
        case OP_ADD: arith_op = 0x58; break;                         // addsd
        case OP_SUB: arith_op = 0x5C; break;                         // subsd
        case OP_MUL: arith_op = 0x59; break;                         // mulsd
        default:     arith_op = 0x5E; break;                         // divsd
    }
    bool commutative = (st->op == OP_ADD || st->op == OP_MUL);       // swap-safe op?
    if (st->prefer_xmm0 && commutative && xb == 0 && xa != 0) {      // xmm0 already holds b
        if (st->d != st->b && cache->slot_dirty[st->b] &&
            slot_read_before_write(st->chunk, st->pc + 1, st->end, st->b)) {
            x86_emit_movsd_store(cb, 0, x86_slot_disp(st->b));       // preserve b
            cache->slot_dirty[st->b] = false;
        }
        x86_emit_sse_arith_rr(cb, arith_op, 0, xa);                  // xmm0 = xmm0 op xa
        x86_cache_put(cache, 0, st->d);                              // relabel xmm0 as dest
    } else {
        if (st->d != st->a && cache->slot_dirty[st->a] &&
            slot_read_before_write(st->chunk, st->pc + 1, st->end, st->a)) {
            x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));      // preserve a
            cache->slot_dirty[st->a] = false;
        }
        x86_emit_sse_arith_rr(cb, arith_op, xa, xb);                 // xa op= xb
        x86_cache_put(cache, xa, st->d);
    }
}

// emits OP_ADD_IMM/SUB_IMM/MUL_IMM/DIV_IMM for a function body instruction
static void func_emit_imm_arith(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: arith_imm a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);
    uint8_t arith_op;                                                // sse opcode
    switch (st->op) {
        case OP_ADD_IMM: arith_op = 0x58; break;                     // addsd
        case OP_SUB_IMM: arith_op = 0x5C; break;                     // subsd
        case OP_MUL_IMM: arith_op = 0x59; break;                     // mulsd
        default:         arith_op = 0x5E; break;                     // divsd
    }
    int imm_idx = -1;                                                // index into the rip pool
    for (int i = 0; i < st->func_n_imms; i++)
        if (st->func_imms[i] == st->b) { imm_idx = i; break; }
    bool preserve = (st->d != st->a) &&
        slot_read_before_write(st->chunk, st->pc + 1, st->end, st->a);
    if (imm_idx >= 0) {                                              // pooled: rip-relative op
        if (preserve) {
            int xd = x86_cache_alloc_excl(cache, cb, xa, -1);        // fresh dest register
            if (xd >= 0) {
                x86_emit_sse66_rr(cb, 0x28, xd, xa);                 // movapd xd, xa
                size_t at = x86_emit_sse_arith_rip(cb, arith_op, xd);
                x86_func_rip_fixup(st, at, imm_idx);
                x86_cache_put(cache, xd, st->d);
                return;
            }
        }
        size_t at = x86_emit_sse_arith_rip(cb, arith_op, xa);
        x86_func_rip_fixup(st, at, imm_idx);
        x86_cache_put(cache, xa, st->d);
        return;
    }
    x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);                // not pooled: build from imm
    if (preserve) {
        int xd = x86_cache_alloc_excl(cache, cb, xa, XMM_SCRATCH);   // fresh dest, keep scratch
        if (xd >= 0) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);
            x86_emit_sse_arith_rr(cb, arith_op, xd, XMM_SCRATCH);
            x86_cache_put(cache, xd, st->d);
            return;
        }
    }
    x86_emit_sse_arith_rr(cb, arith_op, xa, XMM_SCRATCH);
    x86_cache_put(cache, xa, st->d);
}

// emits OP_MOD_IMM: a - trunc(a/imm)*imm
static void func_emit_mod_imm(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load a
    if (xa < 0) JIT_FATAL("cache full: MOD_IMM a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);                // xmm15 = (double)b
    int xt = x86_cache_alloc_excl(cache, cb, xa, XMM_SCRATCH);       // temp for a/imm
    if (xt < 0) JIT_FATAL("cache full: MOD_IMM temp (func=%d pc=%d)",
                          st->func_idx, st->pc);
    x86_emit_sse66_rr(cb, 0x28, xt, xa);                             // xt = a
    x86_emit_sse_arith_rr(cb, 0x5E, xt, XMM_SCRATCH);                // xt = a / imm
    emit_u8(cb, 0x66);                                               // roundsd legacy prefix
    x86_rex_rb(cb, xt, xt);                                          // rex.r/rex.b
    emit_u8(cb, 0x0F); emit_u8(cb, 0x3A);
    emit_u8(cb, 0x0B);                                               // roundsd opcode
    emit_u8(cb, 0xC0 | ((xt & 7) << 3) | (xt & 7));                  // round xt, xt
    emit_u8(cb, 0x03);                                               // round mode: truncate
    x86_emit_sse_arith_rr(cb, 0x59, xt, XMM_SCRATCH);                // xt = trunc(a/imm) * imm
    if (st->d != st->a && cache->slot_dirty[st->a] &&
        slot_read_before_write(st->chunk, st->pc + 1, st->end, st->a)) {
        x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));          // preserve a's value
        cache->slot_dirty[st->a] = false;
    }
    x86_emit_sse_arith_rr(cb, 0x5C, xa, xt);                         // a = a - xt
    x86_cache_put(cache, xa, st->d);
}

// emits OP_MOD: x - trunc(x/y)*y
static void func_emit_mod(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load a
    if (xa < 0) JIT_FATAL("cache full: MOD a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load b, avoid xa
    if (xb < 0) JIT_FATAL("cache full: MOD b=%d (func=%d pc=%d)",
                          st->b, st->func_idx, st->pc);
    x86_emit_sse66_rr(cb, 0x28, XMM_SCRATCH, xa);                    // movapd scratch, a
    x86_emit_sse_arith_rr(cb, 0x5E, XMM_SCRATCH, xb);                // divsd scratch, b
    emit_u8(cb, 0x66);
    x86_rex_rb(cb, XMM_SCRATCH, XMM_SCRATCH);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x3A);
    emit_u8(cb, 0x0B);
    emit_u8(cb, 0xC0 | ((XMM_SCRATCH & 7) << 3) | (XMM_SCRATCH & 7));
    emit_u8(cb, 0x03);                                               // truncate
    x86_emit_sse_arith_rr(cb, 0x59, XMM_SCRATCH, xb);                // mulsd scratch, b
    if (st->d != st->a && cache->slot_dirty[st->a] &&
        slot_read_before_write(st->chunk, st->pc + 1, st->end, st->a)) {
        x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));          // preserve a's value
        cache->slot_dirty[st->a] = false;
    }
    x86_emit_sse_arith_rr(cb, 0x5C, xa, XMM_SCRATCH);                // subsd a, scratch
    x86_cache_put(cache, xa, st->d);
}

// emits OP_NEG
static void func_emit_neg(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load operand
    if (xa < 0) JIT_FATAL("cache full: NEG a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    int xd;                                                          // destination register
    if (st->d == st->a) {
        xd = xa;                                                     // in-place: flip directly
    } else {
        xd = x86_cache_dest_reg(cache, cb, st->d, xa, -1);           // separate dest
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));  // preserve a's value
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;                                                 // reuse xa
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        }
    }
    // sign flip via xorpd with the pooled 0x8000.. mask
    x86_pool_xor_sign_mask(cb, st->ctx, xd);
    x86_cache_put(cache, xd, st->d);
}

// emits OP_INC / OP_DEC
static void func_emit_incdec(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xd = x86_cache_load(cache, cb, st->d);                       // load dest
    if (xd < 0) JIT_FATAL("cache full: INC/DEC dst=%d (func=%d pc=%d)",
                          st->d, st->func_idx, st->pc);
    uint8_t arith_op = (st->op == OP_INC) ? 0x58 : 0x5C;             // addsd / subsd
    x86_pool_arith_one(cb, st->ctx, arith_op, xd);                  // xd += / -= 1.0 [rip+pool]
    x86_cache_put(cache, xd, st->d);                                 // mark dest dirty
}

// emits jcc rel8 with a placeholder; returns the offset of the rel8 field
static inline size_t emit_jcc8(CodeBuf* cb, uint8_t op) {
    emit_u8(cb, op);                                             // short-jump opcode
    size_t at = cb->len;                                         // placeholder offset
    emit_u8(cb, 0);                                              // rel8 placeholder
    return at;
}

// patches a jcc rel8 placeholder to the given target offset
static inline void patch_jcc8(CodeBuf* cb, size_t at, size_t target) {
    int64_t rel = (int64_t)target - (int64_t)(at + 1);          // rel8 distance
    if (rel < -128 || rel > 127)
        JIT_FATAL("nan guard rel8 out of range (rel=%lld)", (long long)rel);
    cb->buf[at] = (uint8_t)rel;                                 // write rel8
}

// boxes a real IEEE 754 NaN: xd = TAG_NAN | sign bit
static void guard_box_real_nan(CodeBuf* cb, JITContext* ctx, int xd) {
    x86_emit_movq_gpr_xmm(cb, X86_RDX, xd);                      // rdx = raw NaN
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xEA);    // shr rdx, 63
    emit_u8(cb, 0x3F);
    x86_pool_load_const(cb, ctx, X86_RAX, X86_POOL_NAN_BITS);   // rax = TAG_NAN bits
    emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);    // or rax, rdx
    x86_emit_movq_xmm_rax(cb, xd);                              // xd = boxed NaN
}

// true when the guard's dest slot is dead: overwritten before any read
static bool guard_dest_dead(X86FuncEmitState* st) {
    if (st->live_out_masks)                                         // cfg-accurate liveness
        return st->d >= 0 && st->d < 64 &&
               !x86_slot_live_after(st, st->pc, st->d);
    if (st->func_has_backward_jump) return false;                    // a back edge may re-read it
    return !slot_read_before_write(st->chunk, st->pc + 1, st->end, st->d);
}

// emits the result guard
static void emit_nan_guard(X86FuncEmitState* st, int xd, int xa, int xb) {
    CodeBuf* cb = st->cb;
    if (guard_dest_dead(st)) return;                                  // dead dest: skip the
                                                                      // ucomisd/jp + cold block
    if (st->guard_pend_n >= 256)                                // deferred blocks full:
        JIT_FATAL("guard block overflow in function %d", st->func_idx);
    x86_emit_ucomisd_rr(cb, xd, xd);                            // result NaN?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                       // jp .cold (hot: not taken)
    st->guard_pend_at[st->guard_pend_n] = cb->len;              // rel32 placeholder
    st->guard_pend_xd[st->guard_pend_n] = (int16_t)xd;          // result register
    st->guard_pend_xa[st->guard_pend_n] = (int16_t)xa;          // operand register
    st->guard_pend_xb[st->guard_pend_n] = (int16_t)xb;          // right operand
    st->guard_pend_mem[st->guard_pend_n] = -1;                  // no memory operand
    st->guard_pend_n++;
    emit_i32(cb, 0);                                            // rel32 placeholder
}

// guard flavour for in-place arithmetic
static void emit_nan_guard_mem(X86FuncEmitState* st, int xd, int a_slot, int xb) {
    CodeBuf* cb = st->cb;
    if (guard_dest_dead(st)) return;                                  // dead dest: skip
    if (st->guard_pend_n >= 256)
        JIT_FATAL("guard block overflow in function %d", st->func_idx);
    x86_emit_ucomisd_rr(cb, xd, xd);                            // result NaN?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                       // jp .cold (hot: not taken)
    st->guard_pend_at[st->guard_pend_n] = cb->len;              // rel32 placeholder
    st->guard_pend_xd[st->guard_pend_n] = (int16_t)xd;          // result register
    st->guard_pend_xa[st->guard_pend_n] = -1;                   // bits come from memory
    st->guard_pend_xb[st->guard_pend_n] = (int16_t)xb;          // right operand
    st->guard_pend_mem[st->guard_pend_n] = (int16_t)a_slot;     // frame slot of the operand
    st->guard_pend_n++;
    emit_i32(cb, 0);                                            // rel32 placeholder
}

// emits every deferred guard cold block
void x86_func_flush_guard_blocks(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    for (int i = 0; i < st->guard_pend_n; i++) {
        int xd = st->guard_pend_xd[i];                          // result register
        int xa = st->guard_pend_xa[i];                          // operand register
        int xb = st->guard_pend_xb[i];                          // right operand
        int amem = st->guard_pend_mem[i];                       // memory operand slot
        size_t at = st->guard_pend_at[i];                       // jp rel32 field
        size_t done = at + 4;                                   // fall-through target
        int32_t rel = (int32_t)cb->len - (int32_t)(at + 4);     // .cold:
        memcpy(cb->buf + at, &rel, 4);                          // patch the branch
        if (xa >= 0)                                            // operand still live:
            x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);             // rax = a bits (lazy)
        else if (amem >= 0)                                     // in-place flavour:
            x86_emit_load_r64_rbp(cb, X86_RAX,                   // rax = a bits from the
                                   x86_slot_disp(amem));        // frame copy (lazy, cold only)
        if (xb >= 0) {                                          // right operand bits
            x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);             // rdx = b bits
            emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);// or rax, rdx
        }
        int m = x86_func_mask_reg(st);                          // rbx or r11 once
        x86_emit_and_r64(cb, X86_RAX, m);                       // rax &= qnan mask
        x86_emit_cmp_r64(cb, X86_RAX, m);                       // (a|b) & qnan == qnan?
        size_t rn_at = emit_jcc8(cb, 0x75);                     // jne .real_nan (short form)
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);// none propagates
        x86_emit_movq_xmm_rax(cb, xd);                          // xd = NONE
        emit_u8(cb, 0xE9);                                      // jmp .done (backward rel32)
        int32_t drel = (int32_t)done - (int32_t)(cb->len + 4);  // back to the body
        emit_i32(cb, drel);
        size_t real_nan_off = cb->len;                          // .real_nan:
        patch_jcc8(cb, rn_at, real_nan_off);                    // plain operands
        guard_box_real_nan(cb, st->ctx, xd);                    // box raw NaN
        emit_u8(cb, 0xE9);                                      // jmp .done (backward rel32)
        int32_t drel2 = (int32_t)done - (int32_t)(cb->len + 4); // back to the body
        emit_i32(cb, drel2);
    }
    st->guard_pend_n = 0;                                       // blocks are spent
}

// base-path emit for arithmetic when !is_pure
static void func_emit_arith_base(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    uint64_t helper = 0;                                             // helper fn address
    bool is_imm = false;                                             // immediate variant?
    int32_t imm_val = 0;                                             // immediate operand value
    bool is_one_arg = false;                                         // NEG/INC/DEC: one operand
    int read_reg = st->a;                                            // register holding first operand

    switch (st->op) {
        case OP_ADD:     helper = (uint64_t)(uintptr_t)&jit_add_base; break;
        case OP_SUB:     helper = (uint64_t)(uintptr_t)&jit_sub_base; break;
        case OP_MUL:     helper = (uint64_t)(uintptr_t)&jit_mul_base; break;
        case OP_DIV:     helper = (uint64_t)(uintptr_t)&jit_div_base; break;
        case OP_MOD:     helper = (uint64_t)(uintptr_t)&jit_mod_base; break;
        case OP_ADD_IMM: helper = (uint64_t)(uintptr_t)&jit_add_imm_base; is_imm = true; imm_val = st->b; break;
        case OP_SUB_IMM: helper = (uint64_t)(uintptr_t)&jit_sub_imm_base; is_imm = true; imm_val = st->b; break;
        case OP_MUL_IMM: helper = (uint64_t)(uintptr_t)&jit_mul_imm_base; is_imm = true; imm_val = st->b; break;
        case OP_DIV_IMM: helper = (uint64_t)(uintptr_t)&jit_div_imm_base; is_imm = true; imm_val = st->b; break;
        case OP_MOD_IMM: helper = (uint64_t)(uintptr_t)&jit_mod_imm_base; is_imm = true; imm_val = st->b; break;
        case OP_NEG:     helper = (uint64_t)(uintptr_t)&jit_neg_base; is_one_arg = true; break;
        case OP_INC:     helper = (uint64_t)(uintptr_t)&jit_inc_base; is_one_arg = true; read_reg = st->d; break;
        case OP_DEC:     helper = (uint64_t)(uintptr_t)&jit_dec_base; is_one_arg = true; read_reg = st->d; break;
        default:
            JIT_FATAL("base arith: unexpected opcode %d (func=%d pc=%d)",
                      st->op, st->func_idx, st->pc);
    }

    // MOD/MOD_IMM still need fmod, which has no single-instruction lowering
    if (st->op == OP_MOD || st->op == OP_MOD_IMM) {
        int xa = x86_cache_load(cache, cb, read_reg);                // load first operand
        if (xa < 0) JIT_FATAL("cache full: base arith load=%d (func=%d pc=%d op=%d)",
                              read_reg, st->func_idx, st->pc, st->op);

        if (is_one_arg) {
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                  // win64 arg0 = rcx
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                  // sysv arg0 = rdi
#endif
        } else if (is_imm) {
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                   // win64 arg0 = rcx
            emit_u8(cb, 0x48); emit_u8(cb, 0xC7); emit_u8(cb, 0xC2); // win64: mov rdx, imm32
            emit_i32(cb, imm_val);
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                  // sysv arg0 = rdi
            emit_u8(cb, 0x48); emit_u8(cb, 0xC7); emit_u8(cb, 0xC6); // sysv: mov rsi, imm32
            emit_i32(cb, imm_val);
#endif
        } else {
            int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);   // load second operand
            if (xb < 0) JIT_FATAL("cache full: base arith load b=%d (func=%d pc=%d)",
                                  st->b, st->func_idx, st->pc);
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                  // win64 arg0 = rcx
            x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                  // win64 arg1 = rdx
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                  // sysv arg0 = rdi
            x86_emit_movq_gpr_xmm(cb, X86_RSI, xb);                  // sysv arg1 = rsi
#endif
        }

        x86_func_flush_live(st);                                  // flush live slots before the call
        x86_pool_call_fn(cb, st->ctx, helper);                       // call [rip+pool] (result in rax)

        int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);        // pick a destination xmm
        if (xd < 0) JIT_FATAL("cache full: base arith dest=%d (func=%d pc=%d)",
                              st->d, st->func_idx, st->pc);
        x86_emit_movq_xmm_rax(cb, xd);                               // xd = raw rax bits
        x86_cache_put(cache, xd, st->d);                             // xd now holds the result
        return;
    }

    // inline path: ADD/SUB/MUL/DIV, *_IMM, NEG/INC/DEC
    if (st->op == OP_NEG || st->op == OP_INC || st->op == OP_DEC) {
        int xd = x86_cache_load(cache, cb, read_reg);                // operand's home
        if (xd < 0) JIT_FATAL("cache full: base arith 1op=%d (func=%d pc=%d)",
                              read_reg, st->func_idx, st->pc);
        if (st->d != read_reg && cache->slot_dirty[read_reg] &&
            x86_slot_live_after(st, st->pc, read_reg)) {
            x86_emit_movsd_store(cb, xd, x86_slot_disp(read_reg));  // preserve operand's value
            cache->slot_dirty[read_reg] = false;
        }
        // frame copy current (clean, or just preserved)? the guard can then
        // read the operand bits lazily from memory
        bool opnd_mem_current = !cache->slot_dirty[read_reg];
        if (st->op == OP_NEG) {
            if (!opnd_mem_current)
                x86_emit_movq_rax_xmm(cb, xd);                      // rax = operand bits (hot)
            x86_emit_sse66_rr(cb, 0x57, XMM_SCRATCH, XMM_SCRATCH);   // xorpd scratch, scratch
            x86_emit_sse_arith_rr(cb, 0x5C, XMM_SCRATCH, xd);       // subsd scratch, xd (0 - a)
            x86_emit_sse66_rr(cb, 0x28, xd, XMM_SCRATCH);           // xd = -a
        } else {
            uint8_t aop = (st->op == OP_INC) ? 0x58 : 0x5C;         // addsd / subsd
            int imm_idx = -1;                                       // pooled 1.0 constant
            if (!st->is_pure && !st->basic_mode)                    // pure tier only
                for (int i = 0; i < st->func_n_imms; i++)
                    if (st->func_imms[i] == 1) { imm_idx = i; break; }
            if (imm_idx >= 0) {                                     // rip-relative 1.0
                if (!opnd_mem_current)
                    x86_emit_movq_rax_xmm(cb, xd);                  // rax = operand bits (hot)
                size_t at = x86_emit_sse_arith_rip(cb, aop, xd);    // xd += / -= [rip+pool]
                x86_func_rip_fixup(st, at, imm_idx);
            } else {
                x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);      // rax = 1.0 bits
                x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);              // scratch = 1.0
                if (!opnd_mem_current)
                    x86_emit_movq_rax_xmm(cb, xd);                  // rax = operand bits (hot)
                x86_emit_sse_arith_rr(cb, aop, xd, XMM_SCRATCH);    // xd += / -= 1.0
            }
        }
        if (opnd_mem_current)                                      // cold block: [rbp+operand]
            emit_nan_guard_mem(st, xd, read_reg, -1);               // NaN -> NONE / TAG_NAN
        else                                                       // rax staged eagerly
            emit_nan_guard(st, xd, -1, -1);                        // NaN -> NONE / TAG_NAN
        x86_cache_put(cache, xd, st->d);
        return;
    }

    uint8_t arith_op;                                                // sse opcode
    switch (st->op) {
        case OP_ADD: case OP_ADD_IMM: arith_op = 0x58; break;        // addsd
        case OP_SUB: case OP_SUB_IMM: arith_op = 0x5C; break;        // subsd
        case OP_MUL: case OP_MUL_IMM: arith_op = 0x59; break;        // mulsd
        default:                      arith_op = 0x5E; break;        // divsd
    }

    int xa = x86_cache_load(cache, cb, read_reg);                    // load left operand
    if (xa < 0) JIT_FATAL("cache full: base arith a=%d (func=%d pc=%d op=%d)",
                          read_reg, st->func_idx, st->pc, st->op);

    if (is_imm) {
        // the immediate is provably a plain number
        int imm_idx = -1;                                            // index into the rip pool
        for (int i = 0; i < st->func_n_imms; i++)
            if (st->func_imms[i] == st->b) { imm_idx = i; break; }

        // pure tier: operand whose frame copy is current and that nobody reads again
        if (st->live_out_masks && st->a >= 0 && st->a < 64 &&
            !cache->slot_dirty[st->a] &&
            (st->d == st->a || !x86_slot_live_after(st, st->pc, st->a))) {
            if (imm_idx >= 0) {                                      // pooled: memory operand form
                size_t at = x86_emit_sse_arith_rip(cb, arith_op, xa);
                x86_func_rip_fixup(st, at, imm_idx);
            } else {                                                 // unpooled: build on scratch
                x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);
                x86_emit_sse_arith_rr(cb, arith_op, xa, XMM_SCRATCH);
            }
            emit_nan_guard_mem(st, xa, st->a, -1);                   // cold: bits from [rbp+a]
            x86_cache_put(cache, xa, st->d);                         // relabel: a's copy is dead
            return;
        }

        // compute into a register distinct from the operand whenever one is free
        int xd;                                                      // destination register
        if (st->d == st->a) {                                        // in-place shape:
            xd = x86_cache_alloc_excl(cache, cb, xa, -1);           // try to keep a alive
            if (xd >= 0) x86_emit_sse66_rr(cb, 0x28, xd, xa);       // movapd xd, xa
            else xd = xa;                                            // fallback: destroy a
        } else {
            xd = x86_cache_dest_reg(cache, cb, st->d, xa, -1);      // prefer d's own home
            if (xd >= 0) {
                x86_emit_sse66_rr(cb, 0x28, xd, xa);                // movapd xd, xa
            } else {                                                 // no register at all:
                if (cache->slot_dirty[st->a]) {                      // spill a, reuse xa
                    x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                    cache->slot_dirty[st->a] = false;
                }
                xd = xa;
            }
        }
        if (imm_idx >= 0) {                                          // pooled: rip-relative op
            if (xd == xa && !guard_dest_dead(st))                    // capture only when
                x86_emit_movq_rax_xmm(cb, xa);                       // the guard needs it
            size_t at = x86_emit_sse_arith_rip(cb, arith_op, xd);    // xd op= [rip+pool]
            x86_func_rip_fixup(st, at, imm_idx);
        } else {
            x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);        // build imm (clobbers rax)
            if (xd == xa && !guard_dest_dead(st))                    // capture only when
                x86_emit_movq_rax_xmm(cb, xa);                       // the guard needs it
            x86_emit_sse_arith_rr(cb, arith_op, xd, XMM_SCRATCH);    // xd op= imm
        }
        if (xd == xa) emit_nan_guard(st, xd, -1, -1);                // one-operand bit test
        else          emit_nan_guard(st, xd, xa, -1);                // lazy operand bits
        x86_cache_put(cache, xd, st->d);
        return;
    }

    // two-operand ADD/SUB/MUL/DIV
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: base arith b=%d (func=%d pc=%d)",
                          st->b, st->func_idx, st->pc);

    // pure tier: operand with a current frame copy that nobody reads again computes in place
    if (st->live_out_masks && st->a >= 0 && st->a < 64 &&
        !cache->slot_dirty[st->a] &&
        (st->d == st->a || !x86_slot_live_after(st, st->pc, st->a))) {
        x86_emit_sse_arith_rr(cb, arith_op, xa, xb);                 // xa op= xb, in place
        emit_nan_guard_mem(st, xa, st->a, xb);                       // cold: bits from [rbp+a]
        x86_cache_put(cache, xa, st->d);                             // relabel: a's copy is dead
        return;
    }

    // same shape policy as the immediate path
    int xd;                                                          // destination register
    if (st->d == st->a) {                                            // in-place shape
        xd = x86_cache_alloc_excl(cache, cb, xa, xb);               // try to keep a alive
        if (xd >= 0) x86_emit_sse66_rr(cb, 0x28, xd, xa);           // movapd xd, xa
        else xd = xa;                                                // fallback: destroy a
    } else {
        xd = x86_cache_dest_reg(cache, cb, st->d, xa, xb);          // prefer d's own home
        if (xd >= 0) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        } else {                                                     // no register: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        }
    }
    if (xd == xa && !guard_dest_dead(st))                           // guard needs a's bits:
        x86_emit_movq_rax_xmm(cb, xa);                              // capture only when guarded
    x86_emit_sse_arith_rr(cb, arith_op, xd, xb);                     // xd = a op b
    if (xd == xa) emit_nan_guard(st, xd, -1, xb);                    // exact bit test (no-op when dead)
    else          emit_nan_guard(st, xd, xa, xb);                    // lazy bits + bit test
    x86_cache_put(cache, xd, st->d);                                 // xd now holds the result
}

// emits OP_AND/OP_OR: MAKE_BOOL((bool)a && (bool)b) / MAKE_BOOL((bool)a || (bool)b)
static void func_emit_logical(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    XmmCache* cache = st->cache;
    int xa = x86_cache_load(cache, cb, st->a);
    if (xa < 0) JIT_FATAL("cache full: logical a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);
    if (xb < 0) JIT_FATAL("cache full: logical b=%d (func=%d pc=%d op=%d)",
                          st->b, st->func_idx, st->pc, st->op);

    x86_emit_movq_rax_xmm(cb, xa);                          // rax = raw bits of a
    x86_emit_movq_gpr_xmm(cb, X86_R11, xb);                 // r11 = raw bits of b
    emit_u8(cb, 0x83); emit_u8(cb, 0xE0); emit_u8(cb, 0x01);                // and eax, 1
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xE3); emit_u8(cb, 0x01); // and r11d, 1
    if (st->op == OP_AND) {
        emit_u8(cb, 0x44); emit_u8(cb, 0x21); emit_u8(cb, 0xD8);            // and eax, r11d
    } else {
        emit_u8(cb, 0x44); emit_u8(cb, 0x09); emit_u8(cb, 0xD8);            // or  eax, r11d
    }
    x86_emit_movabs_r11(cb, X86_BOOL_BITS);                 // r11 = QNAN|TAG_BOOL
    emit_u8(cb, 0x4C); emit_u8(cb, 0x09); emit_u8(cb, 0xD8);                // or rax, r11

    int xd = x86_cache_dest_reg(cache, cb, st->d, xa, xb);
    if (xd < 0) JIT_FATAL("cache full: logical dst=%d (func=%d pc=%d op=%d)",
                          st->d, st->func_idx, st->pc, st->op);
    x86_emit_movq_xmm_rax(cb, xd);
    x86_cache_put(cache, xd, st->d);
}

// loop-body counterpart of func_emit_logical
static void loop_emit_logical(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    XmmCache* cache = st->cache;
    int xa = x86_cache_load(cache, cb, st->a);
    if (xa < 0) JIT_FATAL("cache full: logical a=%d (pc=%d op=%d)", st->a, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);
    if (xb < 0) JIT_FATAL("cache full: logical b=%d (pc=%d op=%d)", st->b, st->pc, st->op);

    x86_emit_movq_rax_xmm(cb, xa);
    x86_emit_movq_gpr_xmm(cb, X86_R11, xb);
    emit_u8(cb, 0x83); emit_u8(cb, 0xE0); emit_u8(cb, 0x01);                // and eax, 1
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xE3); emit_u8(cb, 0x01); // and r11d, 1
    if (st->op == OP_AND) {
        emit_u8(cb, 0x44); emit_u8(cb, 0x21); emit_u8(cb, 0xD8);
    } else {
        emit_u8(cb, 0x44); emit_u8(cb, 0x09); emit_u8(cb, 0xD8);
    }
    x86_emit_movabs_r11(cb, X86_BOOL_BITS);
    emit_u8(cb, 0x4C); emit_u8(cb, 0x09); emit_u8(cb, 0xD8);

    int xd = x86_cache_dest_reg(cache, cb, st->d, xa, xb);
    if (xd < 0) JIT_FATAL("cache full: logical dst=%d (pc=%d op=%d)", st->d, st->pc, st->op);
    x86_emit_movq_xmm_rax(cb, xd);
    x86_cache_put(cache, xd, st->d);
}

// function body dispatch for the arithmetic category
void x86_func_emit_arith(X86FuncEmitState* st) {
    if (st->op == OP_AND || st->op == OP_OR) {                       // bit-0 ops: no type check needed
        func_emit_logical(st);
        return;
    }
    if (!st->is_pure) {                                              // non-strict-pure: checked base path
        func_emit_arith_base(st);
        return;
    }
    switch (st->op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            func_emit_bin_arith(st); break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            func_emit_imm_arith(st); break;
        case OP_MOD_IMM: func_emit_mod_imm(st); break;
        case OP_MOD:     func_emit_mod(st); break;
        case OP_NEG:     func_emit_neg(st); break;
        case OP_INC: case OP_DEC: func_emit_incdec(st); break;
        default:
            JIT_FATAL("arith category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}

// none-propagating nan guard for pure-loop arithmetic
static bool slot_tagged_bit(X86LoopBodyState* st, int slot) {
    return slot >= 0 && slot < 64 && ((st->info->tagged_slots >> slot) & 1) != 0;
}

// box immediately only when a raw result crosses a boundary inside the loop
static bool loop_nan_boxed_result(X86LoopBodyState* st) {
    if (st->d < 0 || st->d >= 64) return false;
    uint64_t bit = 1ULL << st->d;
    return (st->info->escape_slots & bit) != 0 ||
           ((st->info->live_out & bit) != 0 &&
            (st->info->tagged_slots & bit) != 0);
}

static void loop_nan_capture(X86LoopBodyState* st, int a_slot, int b_slot,
                              int xa, int xb, bool cap_a, bool cap_b) {
    CodeBuf* cb = st->cb;
    bool ta = a_slot >= 0 && a_slot < 64 && ((st->info->tagged_slots >> a_slot) & 1);
    bool tb = b_slot >= 0 && b_slot < 64 && ((st->info->tagged_slots >> b_slot) & 1);
    // only operands whose register the arithmetic destroys need a pre-capture
    if (cap_a) {
        if (ta) x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);              // rax = a bits
        else    { emit_u8(cb, 0x31); emit_u8(cb, 0xC0); }            // xor eax, eax
    }
    if (cap_b) {
        if (tb) x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);              // rdx = b bits
        else    { emit_u8(cb, 0x31); emit_u8(cb, 0xD2); }            // xor edx, edx
    }
}

// emits the none/tag_nan boxing for a NaN arithmetic result xa/xb
static void loop_nan_guard_after(X86LoopBodyState* st, int xd,
                                 int a_slot, int xa, bool a_pre,
                                 int b_slot, int xb, bool b_pre) {
    CodeBuf* cb = st->cb;
    bool ta = a_slot >= 0 && a_slot < 64 && ((st->info->tagged_slots >> a_slot) & 1);
    bool tb = b_slot >= 0 && b_slot < 64 && ((st->info->tagged_slots >> b_slot) & 1);
    x86_emit_ucomisd_rr(cb, xd, xd);                                  // NaN result?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8B);                            // jnp .done
    size_t done_at = cb->len; emit_i32(cb, 0);
    if (ta || tb) {                                                   // which NaN is it?
        if (ta && tb) {                                               // both: or the bits
            if (!a_pre) x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);       // a survived: cold capture
            if (!b_pre) x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);       // b survived: cold capture
            emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0); // or rax, rdx
        } else if (ta) {                                              // only a can be tagged
            if (!a_pre) x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);       // cold capture from reg
            // a_pre: bits already in rax
        } else {                                                     // only b can be tagged
            if (!b_pre) x86_emit_movq_gpr_xmm(cb, X86_RAX, xb);       // cold capture into rax
            else x86_emit_mov_r64_r64(cb, X86_RAX, X86_RDX);         // bits were in rdx
        }
        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK); // r11 = tag mask
        x86_emit_and_r64(cb, X86_RAX, X86_R11);                       // rax &= mask
        x86_emit_cmp_r64(cb, X86_RAX, X86_R11);                        // an operand tagged?
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                        // jne .real_nan
        size_t real_nan_at = cb->len; emit_i32(cb, 0);
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS); // none propagates
        x86_emit_movq_xmm_rax(cb, xd);
        emit_u8(cb, 0xE9);                                            // jmp .done
        size_t skip_at = cb->len; emit_i32(cb, 0);
        int32_t rel = (int32_t)cb->len - (int32_t)(real_nan_at + 4);  // .real_nan:
        memcpy(cb->buf + real_nan_at, &rel, 4);
        x86_emit_movq_gpr_xmm(cb, X86_RDX, xd);                      // rdx = raw NaN
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xEA);      // shr rdx, 63
        emit_u8(cb, 0x3F);
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NAN_BITS); // TAG_NAN | sign
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);      // or rax, rdx
        x86_emit_movq_xmm_rax(cb, xd);
        rel = (int32_t)cb->len - (int32_t)(skip_at + 4);              // .done:
        memcpy(cb->buf + skip_at, &rel, 4);
    } else {
        // operands provably plain
        x86_emit_movq_gpr_xmm(cb, X86_RDX, xd);                      // rdx = raw NaN
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xEA);      // shr rdx, 63
        emit_u8(cb, 0x3F);
        x86_emit_movabs_rax(cb, X86_NAN_BITS);                       // TAG_NAN | sign
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);      // or rax, rdx
        x86_emit_movq_xmm_rax(cb, xd);
    }
    int32_t rel = (int32_t)cb->len - (int32_t)(done_at + 4);          // .done:
    memcpy(cb->buf + done_at, &rel, 4);
}

// emits OP_ADD/SUB/MUL/DIV for a loop body instruction
static void loop_emit_bin_arith(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: arith a=%d (pc=%d op=%d)", st->a, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: arith b=%d (pc=%d op=%d)", st->b, st->pc, st->op);
    uint8_t op;                                                      // sse opcode
    switch (st->op) {
        case OP_ADD: op = 0x58; break;                               // addsd
        case OP_SUB: op = 0x5C; break;                               // subsd
        case OP_MUL: op = 0x59; break;                               // mulsd
        default:     op = 0x5E; break;                               // divsd
    }
    int xd = xa;                                                     // result in xa by default
    if (st->d != st->a) {
        xd = x86_cache_dest_reg(cache, cb, st->d, xa, xb);           // separate dest
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        }
    }
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool ta = nan_boxed && slot_tagged_bit(st, st->a);              // operand may be tagged?
    bool tb = nan_boxed && slot_tagged_bit(st, st->b);              // operand may be tagged?
    bool a_pre = ta && (xd == xa);                                // arith destroys a's register?
    bool b_pre = tb && (xd == xb);                                // arith destroys b's register?
    if (a_pre || b_pre)
        loop_nan_capture(st, st->a, st->b, xa, xb, a_pre, b_pre);  // hot-path captures only
    x86_emit_sse_arith_rr(cb, op, xd, xb);                           // xd op= xb
    x86_cache_put(cache, xd, st->d);
    if (nan_boxed)                                                  // NaN -> none / TAG_NAN;
        loop_nan_guard_after(st, xd, st->a, a_pre ? -1 : xa, a_pre,  // surviving operands
                             st->b, b_pre ? -1 : xb, b_pre);       // capture in the cold path
}

// emits OP_ADD_IMM/SUB_IMM/MUL_IMM/DIV_IMM for a loop body instruction
static void loop_emit_imm_arith(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: arith_imm a=%d (pc=%d op=%d)", st->a, st->pc, st->op);
    uint8_t op;                                                      // sse opcode
    switch (st->op) {
        case OP_ADD_IMM: op = 0x58; break;                           // addsd
        case OP_SUB_IMM: op = 0x5C; break;                           // subsd
        case OP_MUL_IMM: op = 0x59; break;                           // mulsd
        default:         op = 0x5E; break;                           // divsd
    }
    int slot = -1;                                                   // pooled immediate slot
    if (st->info->imm_opt_ok) {
        for (int i = 0; i < st->info->n_imms; i++)
            if (st->info->imms[i].value == st->b) { slot = st->info->imms[i].slot; break; }
    }
    int xd = xa;                                                     // result in xa by default
    if (st->d != st->a) {
        xd = x86_cache_dest_reg(cache, cb, st->d, xa, XMM_SCRATCH);  // separate dest
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        }
    }
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool tagged_ops = nan_boxed && slot_tagged_bit(st, st->a);
    bool a_pre = tagged_ops && (xd == xa);                        // arith destroys a's register?
    if (a_pre) loop_nan_capture(st, st->a, -1, xa, -1, true, false);
    if (slot >= 0) {                                                 // pooled: memory operand
        x86_emit_sse_arith_mem(cb, op, xd, x86_slot_disp(slot));
    } else {
        x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);            // not pooled
        x86_emit_sse_arith_rr(cb, op, xd, XMM_SCRATCH);
    }
    x86_cache_put(cache, xd, st->d);
    if (nan_boxed)                                                  // NaN -> none / TAG_NAN
        loop_nan_guard_after(st, xd, st->a, a_pre ? -1 : xa, a_pre, -1, -1, false);
}

// emits OP_MOD_IMM for a loop body instruction
static void loop_emit_mod_imm(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load a
    if (xa < 0) JIT_FATAL("cache full: MOD_IMM a=%d (pc=%d)", st->a, st->pc);
    int slot = -1;                                                   // pooled immediate slot
    if (st->info->imm_opt_ok) {
        for (int i = 0; i < st->info->n_imms; i++)
            if (st->info->imms[i].value == st->b) { slot = st->info->imms[i].slot; break; }
    }
    int xt;                                                          // temp for a/imm
    if (slot >= 0) {                                                 // pooled: memory operand
        xt = x86_cache_alloc_excl(cache, cb, xa, -1);
        if (xt < 0) JIT_FATAL("cache full: MOD_IMM temp (pc=%d a=%d)", st->pc, st->a);
        x86_emit_sse66_rr(cb, 0x28, xt, xa);                         // xt = a
        x86_emit_sse_arith_mem(cb, 0x5E, xt, x86_slot_disp(slot));   // xt = a / imm
        emit_u8(cb, 0x66);                                           // roundsd prefix
        x86_rex_rb(cb, xt, xt);
        emit_u8(cb, 0x0F); emit_u8(cb, 0x3A); emit_u8(cb, 0x0B);
        emit_u8(cb, 0xC0 | ((xt & 7) << 3) | (xt & 7));
        emit_u8(cb, 0x03);                                           // truncate
        x86_emit_sse_arith_mem(cb, 0x59, xt, x86_slot_disp(slot));   // xt *= imm
    } else {
        x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);            // not pooled
        xt = x86_cache_alloc_excl(cache, cb, xa, XMM_SCRATCH);
        if (xt < 0) JIT_FATAL("cache full: MOD_IMM temp scratch (pc=%d a=%d)", st->pc, st->a);
        x86_emit_sse66_rr(cb, 0x28, xt, xa);
        x86_emit_sse_arith_rr(cb, 0x5E, xt, XMM_SCRATCH);
        emit_u8(cb, 0x66);
        x86_rex_rb(cb, xt, xt);
        emit_u8(cb, 0x0F); emit_u8(cb, 0x3A); emit_u8(cb, 0x0B);
        emit_u8(cb, 0xC0 | ((xt & 7) << 3) | (xt & 7));
        emit_u8(cb, 0x03);
        x86_emit_sse_arith_rr(cb, 0x59, xt, XMM_SCRATCH);
    }
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool ta = nan_boxed && slot_tagged_bit(st, st->a);
    if (st->d == st->a) {                                            // dest == source
        if (ta) loop_nan_capture(st, st->a, -1, xa, -1, true, false); // arith destroys a
        x86_emit_sse_arith_rr(cb, 0x5C, xa, xt);                     // a = a - xt
        x86_cache_put(cache, xa, st->d);
        if (nan_boxed)
            loop_nan_guard_after(st, xa, st->a, ta ? -1 : xa, ta, -1, -1, false);
    } else {                                                         // dest != source
        int xd = x86_cache_dest_reg(cache, cb, st->d, xa, xt);
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        }
        bool a_pre = ta && (xd == xa);                             // arith destroys a's register?
        if (a_pre) loop_nan_capture(st, st->a, -1, xa, -1, true, false);
        x86_emit_sse_arith_rr(cb, 0x5C, xd, xt);                     // xd = xd - xt
        x86_cache_put(cache, xd, st->d);
        if (nan_boxed)
            loop_nan_guard_after(st, xd, st->a, a_pre ? -1 : xa, a_pre, -1, -1, false);
    }
}

// emits OP_MOD for a loop body instruction
static void loop_emit_mod(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load a
    if (xa < 0) JIT_FATAL("cache full: MOD a=%d (pc=%d)", st->a, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load b, avoid xa
    if (xb < 0) JIT_FATAL("cache full: MOD b=%d (pc=%d)", st->b, st->pc);
    x86_emit_sse66_rr(cb, 0x28, XMM_SCRATCH, xa);                    // scratch = a
    x86_emit_sse_arith_rr(cb, 0x5E, XMM_SCRATCH, xb);                // scratch = a / b
    emit_u8(cb, 0x66);
    x86_rex_rb(cb, XMM_SCRATCH, XMM_SCRATCH);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x3A); emit_u8(cb, 0x0B);
    emit_u8(cb, 0xC0 | ((XMM_SCRATCH & 7) << 3) | (XMM_SCRATCH & 7));
    emit_u8(cb, 0x03);
    x86_emit_sse_arith_rr(cb, 0x59, XMM_SCRATCH, xb);                // scratch = trunc(a/b) * b
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool ta = nan_boxed && slot_tagged_bit(st, st->a);
    bool tb = nan_boxed && slot_tagged_bit(st, st->b);
    if (st->d == st->a) {                                            // dest == source
        bool a_pre = ta, b_pre = tb && (xa == xb);                 // a destroyed by the arith
        if (a_pre || b_pre) loop_nan_capture(st, st->a, st->b, xa, xb, a_pre, b_pre);
        x86_emit_sse_arith_rr(cb, 0x5C, xa, XMM_SCRATCH);            // a = a - scratch
        x86_cache_put(cache, xa, st->d);
        if (nan_boxed)
            loop_nan_guard_after(st, xa, st->a, a_pre ? -1 : xa, a_pre,
                                 st->b, b_pre ? -1 : xb, b_pre);
    } else {                                                         // dest != source
        int xd = x86_cache_dest_reg(cache, cb, st->d, xa, -1);
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);
        }
        bool a_pre = ta && (xd == xa);                             // arith destroys a's register?
        bool b_pre = tb && (xd == xb);
        if (a_pre || b_pre) loop_nan_capture(st, st->a, st->b, xa, xb, a_pre, b_pre);
        x86_emit_sse_arith_rr(cb, 0x5C, xd, XMM_SCRATCH);
        x86_cache_put(cache, xd, st->d);
        if (nan_boxed)
            loop_nan_guard_after(st, xd, st->a, a_pre ? -1 : xa, a_pre,
                                 st->b, b_pre ? -1 : xb, b_pre);
    }
}

// emits OP_NEG for a loop body instruction
static void loop_emit_neg(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load operand
    if (xa < 0) JIT_FATAL("cache full: NEG a=%d (pc=%d)", st->a, st->pc);
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool ta = nan_boxed && slot_tagged_bit(st, st->a);
    int xd;                                                          // destination register
    if (st->d == st->a) {                                            // dest == source
        xd = xa;                                                     // flip in place
    } else {                                                         // dest != source
        xd = x86_cache_dest_reg(cache, cb, st->d, xa, -1);
        if (xd < 0) {                                                // no room: spill a
            if (cache->slot_dirty[st->a]) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));
                cache->slot_dirty[st->a] = false;
            }
            xd = xa;
        } else if (xd != xa) {
            x86_emit_sse66_rr(cb, 0x28, xd, xa);                     // movapd xd, xa
        }
    }
    bool a_pre = ta && (xd == xa);                                 // flip destroys a's register?
    if (a_pre) loop_nan_capture(st, st->a, -1, xa, -1, true, false);
    // one-instruction sign flip: bit-exact -(x) incl. -0.0 and NaN payloads
    x86_pool_xor_sign_mask(cb, st->ctx, xd);
    x86_cache_put(cache, xd, st->d);
    if (nan_boxed)                                                  // NaN -> none / TAG_NAN
        loop_nan_guard_after(st, xd, st->a, a_pre ? -1 : xa, a_pre, -1, -1, false);
}

// emits OP_INC / OP_DEC for a loop body instruction
static void loop_emit_incdec(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xd = x86_cache_load(cache, cb, st->d);                       // load dest
    if (xd < 0) JIT_FATAL("cache full: INC/DEC dst=%d (pc=%d)", st->d, st->pc);
    uint8_t op = (st->op == OP_INC) ? 0x58 : 0x5C;                   // addsd / subsd
    bool nan_boxed = loop_nan_boxed_result(st);               // result crosses a boxing boundary
    bool ta = nan_boxed && slot_tagged_bit(st, st->d);
    if (ta) loop_nan_capture(st, st->d, -1, xd, -1, true, false);  // in-place arith destroys it
    x86_emit_sse_arith_mem(cb, op, xd, x86_slot_disp(st->const_slot));  // xd op= 1.0 (from slot)
    x86_cache_put(cache, xd, st->d);
    if (nan_boxed)                                                  // NaN -> none / TAG_NAN
        loop_nan_guard_after(st, xd, st->d, ta ? -1 : xd, ta, -1, -1, false);
}

// loop-tier guard macros (loop slow-path arith; unchanged semantics)
#define LOOP_NAN_GUARD_TWO(cb, xd, xb) do {                          \
        x86_emit_ucomisd_rr(cb, xd, xd);                             /* ucomisd xd, xd */      \
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8B);                        /* jnp .done */           \
        size_t _done = cb->len; emit_i32(cb, 0);                                               \
        x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                      /* rdx = b bits */         \
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);     /* or rax, rdx */          \
        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK); /* r11 = tag mask [rip+pool] */ \
        x86_emit_and_r64(cb, X86_RAX, X86_R11);                      /* rax &= mask */          \
        x86_emit_cmp_r64(cb, X86_RAX, X86_R11);                      /* all operands plain? */  \
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                        /* jne .real_nan */        \
        size_t _rn = cb->len; emit_i32(cb, 0);                                                 \
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS); /* rax = NONE bits [rip+pool] */ \
        x86_emit_movq_xmm_rax(cb, xd);                               /* xd = NONE */            \
        emit_u8(cb, 0xE9);                                           /* jmp .done */            \
        size_t _jmp = cb->len; emit_i32(cb, 0);                                                 \
        int32_t _rn_rel = (int32_t)cb->len - (int32_t)(_rn + 4);                                \
        memcpy(cb->buf + _rn, &_rn_rel, 4);                          /* .real_nan: */           \
        x86_emit_movq_gpr_xmm(cb, X86_RDX, xd);                      /* rdx = raw NaN */        \
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xEA);     /* shr rdx, 63 */          \
        emit_u8(cb, 0x3F);                                                                      \
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NAN_BITS);  /* rax = TAG_NAN bits [rip+pool] */ \
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);     /* or rax, rdx */          \
        x86_emit_movq_xmm_rax(cb, xd);                               /* xd = boxed NaN */       \
        int32_t _jmp_rel = (int32_t)cb->len - (int32_t)(_jmp + 4);                              \
        memcpy(cb->buf + _jmp, &_jmp_rel, 4);                                                  \
        int32_t _done_rel = (int32_t)cb->len - (int32_t)(_done + 4);                            \
        memcpy(cb->buf + _done, &_done_rel, 4);                       /* .done: */              \
    } while (0)

#define LOOP_NAN_GUARD_ONE(cb, xd) do {                              \
        x86_emit_ucomisd_rr(cb, xd, xd);                             /* ucomisd xd, xd */      \
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8B);                        /* jnp .done */           \
        size_t _done = cb->len; emit_i32(cb, 0);                                               \
        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK); /* r11 = tag mask [rip+pool] */ \
        x86_emit_and_r64(cb, X86_RAX, X86_R11);                      /* rax &= mask */          \
        x86_emit_cmp_r64(cb, X86_RAX, X86_R11);                      /* operand plain? */      \
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                        /* jne .real_nan */        \
        size_t _rn = cb->len; emit_i32(cb, 0);                                                 \
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS); /* rax = NONE bits [rip+pool] */ \
        x86_emit_movq_xmm_rax(cb, xd);                               /* xd = NONE */            \
        emit_u8(cb, 0xE9);                                           /* jmp .done */            \
        size_t _jmp = cb->len; emit_i32(cb, 0);                                                 \
        int32_t _rn_rel = (int32_t)cb->len - (int32_t)(_rn + 4);                                \
        memcpy(cb->buf + _rn, &_rn_rel, 4);                          /* .real_nan: */           \
        x86_emit_movq_gpr_xmm(cb, X86_RDX, xd);                      /* rdx = raw NaN */        \
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xEA);     /* shr rdx, 63 */          \
        emit_u8(cb, 0x3F);                                                                      \
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NAN_BITS);  /* rax = TAG_NAN bits [rip+pool] */ \
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xD0);     /* or rax, rdx */          \
        x86_emit_movq_xmm_rax(cb, xd);                               /* xd = boxed NaN */       \
        int32_t _jmp_rel = (int32_t)cb->len - (int32_t)(_jmp + 4);                              \
        memcpy(cb->buf + _jmp, &_jmp_rel, 4);                                                  \
        int32_t _done_rel = (int32_t)cb->len - (int32_t)(_done + 4);                            \
        memcpy(cb->buf + _done, &_done_rel, 4);                       /* .done: */              \
    } while (0)

// base-path emit for a loop body arithmetic instruction
static void loop_emit_arith_base(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    if (st->save_slot < 0 &&                                         // fmod helper path needs a
        (st->op == OP_MOD || st->op == OP_MOD_IMM))                 // spill slot for frame_reg
        JIT_FATAL("no save slot for MOD helper (pc=%d)", st->pc);

    bool is_imm = false;                                             // immediate variant?
    bool is_one_arg = false;                                         // NEG/INC/DEC
    int32_t imm_val = 0;                                             // immediate operand value
    int read_reg = st->a;                                            // register holding the operand

    switch (st->op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            break;                                                   // two-operand: inline below
        case OP_MOD:
            break;                                                   // fmod has no lowering: helper
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
        case OP_DIV_IMM: case OP_MOD_IMM:
            is_imm = true; imm_val = st->b; break;
        case OP_NEG: case OP_INC: case OP_DEC:
            is_one_arg = true; break;
        default:
            JIT_FATAL("loop base arith: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
    if (st->op == OP_INC || st->op == OP_DEC) read_reg = st->d;      // in-place forms read dest

    // fmod keeps its helper call: no single-instruction lowering exists
    if (st->op == OP_MOD || st->op == OP_MOD_IMM) {
        uint64_t helper = (st->op == OP_MOD)
            ? (uint64_t)(uintptr_t)&jit_mod_base
            : (uint64_t)(uintptr_t)&jit_mod_imm_base;
        int xa = x86_cache_load(cache, cb, read_reg);                // load first operand
        if (xa < 0) JIT_FATAL("cache full: loop base arith load=%d (pc=%d)", read_reg, st->pc);

        // sysv arg0 shares the register with the loop's frame base
        x86_cache_flush(cache, cb);                                  // flush dirty slots before the call
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
        if (st->op == OP_MOD_IMM) {
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                  // win64 arg0 = rcx
            emit_u8(cb, 0x48); emit_u8(cb, 0xC7); emit_u8(cb, 0xC2); // mov rdx, imm32
            emit_i32(cb, imm_val);
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                  // sysv arg0 = rdi
            emit_u8(cb, 0x48); emit_u8(cb, 0xC7); emit_u8(cb, 0xC6); // mov rsi, imm32
            emit_i32(cb, imm_val);
#endif
        } else {
            int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);
            if (xb < 0) JIT_FATAL("cache full: loop base arith b=%d (pc=%d)", st->b, st->pc);
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                  // win64 arg0 = rcx
            x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                  // win64 arg1 = rdx
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                  // sysv arg0 = rdi
            x86_emit_movq_gpr_xmm(cb, X86_RSI, xb);                  // sysv arg1 = rsi
#endif
        }

        x86_pool_call_fn(cb, st->ctx, helper);                       // call [rip+pool] (fmod in rax)
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg

        int xd = x86_cache_dest_reg(cache, cb, st->d, -1, -1);       // pick a destination xmm
        if (xd < 0) JIT_FATAL("cache full: loop base arith dest=%d (pc=%d)", st->d, st->pc);
        x86_emit_movq_xmm_rax(cb, xd);                               // xd = raw result bits
        x86_cache_put(cache, xd, st->d);                             // xd now holds the result
        (void)0;                                                       // NaN handled in-emitter now
        return;
    }

    // inline path: ADD/SUB/MUL/DIV, *_IMM, NEG/INC/DEC
    uint8_t arith_op;                                                // sse opcode
    switch (st->op) {
        case OP_ADD: case OP_ADD_IMM: arith_op = 0x58; break;        // addsd
        case OP_SUB: case OP_SUB_IMM: arith_op = 0x5C; break;        // subsd
        case OP_MUL: case OP_MUL_IMM: arith_op = 0x59; break;        // mulsd
        default:                      arith_op = 0x5E; break;        // divsd
    }

    int xd = x86_cache_load(cache, cb, read_reg);                    // load (or reuse) operand
    if (xd < 0) JIT_FATAL("cache full: loop base arith 1op=%d (pc=%d)", read_reg, st->pc);
    if (st->d != read_reg && cache->slot_dirty[read_reg] &&
        slot_read_before_write(st->chunk, st->pc + 1, st->info->back_edge_pc, read_reg)) {
        x86_emit_movsd_store(cb, xd, x86_slot_disp(read_reg));       // preserve operand's value
        cache->slot_dirty[read_reg] = false;
    }

    x86_emit_movq_rax_xmm(cb, xd);                                   // rax = operand bits (for the guard)

    if (st->op == OP_NEG) {                                          // 0 - a via scratch
        x86_emit_sse66_rr(cb, 0x57, XMM_SCRATCH, XMM_SCRATCH);       // xorpd scratch, scratch
        x86_emit_sse_arith_rr(cb, 0x5C, XMM_SCRATCH, xd);            // subsd scratch, xd
        x86_emit_sse66_rr(cb, 0x28, xd, XMM_SCRATCH);                // xd = -a
    } else if (is_one_arg) {                                         // INC/DEC with the 1.0 slot
        uint8_t aop = (st->op == OP_INC) ? 0x58 : 0x5C;              // addsd / subsd
        x86_emit_sse_arith_mem(cb, aop, xd, x86_slot_disp(st->const_slot));  // xd op= 1.0
    } else if (is_imm) {                                             // a op imm
        int slot = -1;                                               // pooled immediate slot?
        if (st->info->imm_opt_ok)
            for (int i = 0; i < st->info->n_imms; i++)
                if (st->info->imms[i].value == imm_val) { slot = st->info->imms[i].slot; break; }
        if (slot >= 0) x86_emit_sse_arith_mem(cb, arith_op, xd, x86_slot_disp(slot));
        else {
            x86_emit_load_double_imm(cb, XMM_SCRATCH, imm_val);      // not pooled: build imm
            x86_emit_sse_arith_rr(cb, arith_op, xd, XMM_SCRATCH);
        }
        LOOP_NAN_GUARD_ONE(cb, xd);                                  // imm is plain: test a only
    } else {                                                         // two-operand ADD/SUB/MUL/DIV
        int xb = x86_cache_load_excl(cache, cb, st->b, xd, -1);      // load right, avoid xd
        if (xb < 0) JIT_FATAL("cache full: loop base arith b=%d (pc=%d)", st->b, st->pc);
        x86_emit_sse_arith_rr(cb, arith_op, xd, xb);                 // xd = a op b
        LOOP_NAN_GUARD_TWO(cb, xd, xb);                              // helper's tagging rule
    }
    if (is_one_arg || st->op == OP_NEG)
        LOOP_NAN_GUARD_ONE(cb, xd);                                  // single-operand tagging rule

    x86_cache_put(cache, xd, st->d);                                 // xd now holds the result
    (void)0;                                                       // NaN handled in-emitter now
}

// loop body dispatch for the arithmetic category
void x86_loop_emit_arith(X86LoopBodyState* st) {
    if (st->op == OP_AND || st->op == OP_OR) {                       // bit-0 ops: no type check needed
        loop_emit_logical(st);
        return;
    }
    if (!st->is_pure) {                                              // base path (checked arithmetic)
        loop_emit_arith_base(st);
        return;
    }
    switch (st->op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            loop_emit_bin_arith(st); break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            loop_emit_imm_arith(st); break;
        case OP_MOD_IMM: loop_emit_mod_imm(st); break;
        case OP_MOD:     loop_emit_mod(st); break;
        case OP_NEG:     loop_emit_neg(st); break;
        case OP_INC: case OP_DEC: loop_emit_incdec(st); break;
        default:
            JIT_FATAL("loop arith category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}