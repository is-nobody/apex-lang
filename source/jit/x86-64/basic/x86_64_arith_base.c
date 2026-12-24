// source/jit/x86-64/basic/x86_64_arith_base.c
// Basic-tier arithmetic: checked base paths with NaN guards
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "x86_64_emit_base_internal.h"
void func_emit_arith_base(X86FuncEmitState* st) {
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
        if (!opnd_mem_current && !guard_dest_dead(st))               // guard's cold block
            x86_emit_movq_rax_xmm(cb, xd);                         // reads rax: stage it (hot)
        if (st->op == OP_NEG) {
            // one-instruction sign flip straight from the pool
            x86_pool_xor_sign_mask(cb, st->ctx, xd);
        } else {
            uint8_t aop = (st->op == OP_INC) ? 0x58 : 0x5C;         // addsd / subsd
            x86_pool_arith_one(cb, st->ctx, aop, xd);                // xd += / -= [rip+pool 1.0]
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
