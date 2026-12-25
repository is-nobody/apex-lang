// source/jit/x86-64/x86_64_pool.c
// Shared helper/constant pool for the x86-64 JIT backend
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>

// static slot contents; X86_POOL_VM_ADDR is patched per context
static uint64_t x86_pool_slot_value(int slot) {
    switch (slot) {
        case X86_POOL_VALUE_DECREF:       return (uint64_t)(uintptr_t)&value_decref;
        case X86_POOL_JIT_INCREF:         return (uint64_t)(uintptr_t)&jit_incref_value;
        case X86_POOL_PUSH_ARG_BASE:       return (uint64_t)(uintptr_t)&jit_push_arg_base;
        case X86_POOL_JIT_OP_CALL:        return (uint64_t)(uintptr_t)&jit_op_call;
        case X86_POOL_CALL_BUILTIN:       return (uint64_t)(uintptr_t)&jit_call_builtin_store;
        case X86_POOL_ASYNC_CALL_BUILTIN: return (uint64_t)(uintptr_t)&jit_async_call_builtin_store;
        case X86_POOL_SWITCH_STR:         return (uint64_t)(uintptr_t)&jit_switch_str;
        case X86_POOL_SWITCH_NUM:         return (uint64_t)(uintptr_t)&jit_switch_num;
        case X86_POOL_MOD_BASE:           return (uint64_t)(uintptr_t)&jit_mod_base;
        case X86_POOL_MOD_IMM_BASE:       return (uint64_t)(uintptr_t)&jit_mod_imm_base;
        case X86_POOL_CMP_EQ_BASE:        return (uint64_t)(uintptr_t)&jit_cmp_eq_base;
        case X86_POOL_CMP_NE_BASE:        return (uint64_t)(uintptr_t)&jit_cmp_ne_base;
        case X86_POOL_CMP_LT_BASE:        return (uint64_t)(uintptr_t)&jit_cmp_lt_base;
        case X86_POOL_CMP_GT_BASE:        return (uint64_t)(uintptr_t)&jit_cmp_gt_base;
        case X86_POOL_CMP_LTE_BASE:       return (uint64_t)(uintptr_t)&jit_cmp_lte_base;
        case X86_POOL_CMP_GTE_BASE:       return (uint64_t)(uintptr_t)&jit_cmp_gte_base;
        case X86_POOL_OP_MOVE:            return (uint64_t)(uintptr_t)&jit_op_move;
        case X86_POOL_OP_CONCAT:          return (uint64_t)(uintptr_t)&jit_op_concat;
        case X86_POOL_OP_NEW_TABLE:       return (uint64_t)(uintptr_t)&jit_op_new_table;
        case X86_POOL_OP_LOAD_TABLE:      return (uint64_t)(uintptr_t)&jit_op_load_table;
        case X86_POOL_OP_TABLE_GET:       return (uint64_t)(uintptr_t)&jit_op_table_get;
        case X86_POOL_OP_TABLE_GET_INT:    return (uint64_t)(uintptr_t)&jit_op_table_get_int;
        case X86_POOL_OP_TABLE_GET_NUM:    return (uint64_t)(uintptr_t)&jit_op_table_get_num;
        case X86_POOL_OP_TABLE_GET_CONST:  return (uint64_t)(uintptr_t)&jit_op_table_get_const;
        case X86_POOL_OP_TABLE_GET_KEY_STR: return (uint64_t)(uintptr_t)&jit_op_table_get_key_str;
        case X86_POOL_OP_TABLE_SET:       return (uint64_t)(uintptr_t)&jit_op_table_set;
        case X86_POOL_OP_TABLE_SET_INT:    return (uint64_t)(uintptr_t)&jit_op_table_set_int;
        case X86_POOL_OP_TABLE_SET_NUM:    return (uint64_t)(uintptr_t)&jit_op_table_set_num;
        case X86_POOL_OP_TABLE_SET_CONST:  return (uint64_t)(uintptr_t)&jit_op_table_set_const;
        case X86_POOL_OP_TABLE_SET_KEY_STR: return (uint64_t)(uintptr_t)&jit_op_table_set_key_str;
        case X86_POOL_OP_TABLE_APPEND:     return (uint64_t)(uintptr_t)&jit_op_table_append;
        case X86_POOL_OP_LOAD_GLOBAL:     return (uint64_t)(uintptr_t)&jit_op_load_global;
        case X86_POOL_OP_STORE_GLOBAL:    return (uint64_t)(uintptr_t)&jit_op_store_global;
        case X86_POOL_OP_FOR_INIT:         return (uint64_t)(uintptr_t)&jit_op_for_init;
        case X86_POOL_OP_FOR_NEXT:         return (uint64_t)(uintptr_t)&jit_op_for_next;
        case X86_POOL_OP_FOR_NEXT_LOOP:    return (uint64_t)(uintptr_t)&jit_op_for_next_loop;
        case X86_POOL_OP_POP_ITER:         return (uint64_t)(uintptr_t)&jit_op_pop_iter;
        case X86_POOL_OP_TABLE_ITER_INIT:  return (uint64_t)(uintptr_t)&jit_op_table_iter_init;
        case X86_POOL_OP_TABLE_ITER_NEXT:  return (uint64_t)(uintptr_t)&jit_op_table_iter_next;
        case X86_POOL_OP_TABLE_ITER_NEXT_KV: return (uint64_t)(uintptr_t)&jit_op_table_iter_next_kv;
        case X86_POOL_OP_POP_TABLE_ITER:   return (uint64_t)(uintptr_t)&jit_op_pop_table_iter;
        case X86_POOL_OP_CALL:             return (uint64_t)(uintptr_t)&jit_op_call;
        case X86_POOL_OP_ASYNC_CALL:       return (uint64_t)(uintptr_t)&jit_op_async_call;
        case X86_POOL_QNAN_MASK:           return X86_QNAN_MASK;
        case X86_POOL_NONE_BITS:           return X86_NONE_BITS;
        case X86_POOL_BOOL_BITS:           return X86_BOOL_BITS;
        case X86_POOL_NAN_BITS:            return X86_NAN_BITS;
        case X86_POOL_JIT_STORE_SLOT:      return (uint64_t)(uintptr_t)&jit_store_slot;
        case X86_POOL_JIT_WRITEBACK_OWNED: return (uint64_t)(uintptr_t)&jit_writeback_owned;
        case X86_POOL_JIT_PUSH_ARGS:       return (uint64_t)(uintptr_t)&jit_push_args_base;
        case X86_POOL_ADD_BASE:            return (uint64_t)(uintptr_t)&jit_add_base;
        case X86_POOL_SUB_BASE:            return (uint64_t)(uintptr_t)&jit_sub_base;
        case X86_POOL_MUL_BASE:            return (uint64_t)(uintptr_t)&jit_mul_base;
        case X86_POOL_DIV_BASE:            return (uint64_t)(uintptr_t)&jit_div_base;
        case X86_POOL_ADD_IMM_BASE:        return (uint64_t)(uintptr_t)&jit_add_imm_base;
        case X86_POOL_SUB_IMM_BASE:        return (uint64_t)(uintptr_t)&jit_sub_imm_base;
        case X86_POOL_MUL_IMM_BASE:        return (uint64_t)(uintptr_t)&jit_mul_imm_base;
        case X86_POOL_DIV_IMM_BASE:        return (uint64_t)(uintptr_t)&jit_div_imm_base;
        case X86_POOL_NEG_BASE:            return (uint64_t)(uintptr_t)&jit_neg_base;
        case X86_POOL_INC_BASE:            return (uint64_t)(uintptr_t)&jit_inc_base;
        case X86_POOL_DEC_BASE:            return (uint64_t)(uintptr_t)&jit_dec_base;
        case X86_POOL_STR_APPEND_UNIQ:     return (uint64_t)(uintptr_t)&jit_str_append_uniq;
        case X86_POOL_STR_CONCAT_NEW:      return (uint64_t)(uintptr_t)&jit_str_concat_new;
        case X86_POOL_TABLE_CREATE:        return (uint64_t)(uintptr_t)&table_create;
        case X86_POOL_MATERIALIZE_TABLE:   return (uint64_t)(uintptr_t)&vm_materialize_const_table;
        case X86_POOL_TAG_MASK:            return X86_TAG_MASK;
        case X86_POOL_STR_BITS:            return X86_QNAN_MASK | (TAG_STRING << 48);
        case X86_POOL_TABLE_BITS:          return X86_TABLE_BITS;
        case X86_POOL_SIGN_BITS:           return 0x8000000000000000ULL;  // double sign mask
        case X86_POOL_ONE_BITS:           return 0x3FF0000000000000ULL;  // 1.0 bits
        case X86_POOL_ZERO:                return 0;                 // 0.0 bit pattern
        case X86_POOL_JIT_TABLE_GET_KEY_STR: return (uint64_t)(uintptr_t)&jit_table_get_key_str;
        case X86_POOL_JIT_TABLE_SET_KEY_STR: return (uint64_t)(uintptr_t)&jit_table_set_key_str;
        case X86_POOL_TABLE_SET_INT:       return (uint64_t)(uintptr_t)&table_set_int;
        case X86_POOL_JIT_TABLE_GET_VIEW:  return (uint64_t)(uintptr_t)&jit_table_get_view;
        case X86_POOL_JIT_GET_CONST:       return (uint64_t)(uintptr_t)&jit_table_get_const;
        case X86_POOL_JIT_SET_CONST:       return (uint64_t)(uintptr_t)&jit_table_set_const;
        case X86_POOL_JIT_VALUES_EQUAL:    return (uint64_t)(uintptr_t)&jit_op_values_equal;
        case X86_POOL_JIT_STORE_NUMERIC:   return (uint64_t)(uintptr_t)&jit_store_numeric_slot;
        case X86_POOL_JIT_PUBLISH_SLOT:     return (uint64_t)(uintptr_t)&jit_publish_slot;
        default:                           return 0;
    }
}

// emits the shared pool at the current buffer position; recorded in the context
void x86_pool_emit(JITContext* ctx, CodeBuf* cb) {
    ctx->pool_off = cb->len;                                // where the pool starts
    for (int slot = 0; slot < X86_POOL__COUNT; slot++) {    // one qword per entry
        uint64_t v = (slot == X86_POOL_VM_ADDR)
            ? (uint64_t)(uintptr_t)&ctx->vm                 // per-context vm field address
            : x86_pool_slot_value(slot);
        emit_u64(cb, v);                                     // append the qword
    }
    ctx->pool_nslots = (size_t)X86_POOL__COUNT;             // pool is live now
}

// true when rip-relative pool addressing is valid for this buffer
static bool x86_pool_reachable(JITContext* ctx, CodeBuf* cb) {
    return ctx->pool_nslots != 0 && cb->buf == ctx->code;
}

// maps a helper address to its pool slot, or -1 when not pooled
static int x86_pool_slot_of(uint64_t fn) {
    for (int slot = 0; slot < X86_POOL__COUNT; slot++)      // linear scan, emit-time only
        if (slot != X86_POOL_VM_ADDR &&
            x86_pool_slot_value(slot) == fn)
            return slot;
    return -1;                                              // not pooled
}

// emits a call to a helper through the pool: call [rip+disp32]
void x86_pool_call_fn(CodeBuf* cb, JITContext* ctx, uint64_t fn) {
    int slot = x86_pool_reachable(ctx, cb) ? x86_pool_slot_of(fn) : -1;
    if (slot >= 0) {
        uint64_t target = ctx->pool_off + (size_t)slot * 8; // pool qword offset
        uint64_t next = cb->len + 6;                        // rip after the 6-byte call
        int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
        if (disp >= INT32_MIN && disp <= INT32_MAX) {       // same page: always fits
            x86_emit_call_rip(cb, (int32_t)disp);           // call [rip+disp32]
            return;
        }
    }
    x86_emit_movabs_rax(cb, fn);                             // fallback: movabs rax, fn
    emit_u8(cb, 0xFF); emit_u8(cb, 0xD0);                   // call rax
}

// emits mov r64, [pool slot] via rip-relative addressing when reachable
static void x86_pool_load_slot(CodeBuf* cb, JITContext* ctx, int dst, int slot) {
    uint64_t target = ctx->pool_off + (size_t)slot * 8;     // pool qword offset
    uint64_t next = cb->len + 7;                            // rip after the 7-byte mov
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)               // unreachable (cannot happen
        JIT_FATAL("pool load out of range in x86-64 backend");  // on a single page); bail
    x86_emit_mov_r64_rip(cb, dst, (int32_t)disp);           // mov dst, [rip+disp32]
}

// emits mov dst, [rip+pool] for a pooled constant
void x86_pool_load_const(CodeBuf* cb, JITContext* ctx, int dst, int pool_const) {
    if (!x86_pool_reachable(ctx, cb)) {                     // scratch buffer: keep movabs
        uint64_t v = (pool_const == X86_POOL_QNAN_MASK) ? X86_QNAN_MASK :
                     (pool_const == X86_POOL_NONE_BITS) ? X86_NONE_BITS :
                     (pool_const == X86_POOL_BOOL_BITS) ? X86_BOOL_BITS :
                     (pool_const == X86_POOL_NAN_BITS) ? X86_NAN_BITS :
                     (pool_const == X86_POOL_TAG_MASK) ? X86_TAG_MASK :
                     (pool_const == X86_POOL_STR_BITS) ? (X86_QNAN_MASK | (TAG_STRING << 48)) :
                     (pool_const == X86_POOL_TABLE_BITS) ? X86_TABLE_BITS :
                                                          X86_NAN_BITS;
        x86_emit_movabs_r64(cb, dst, v);                    // dst = constant bits
        return;
    }
    x86_pool_load_slot(cb, ctx, dst, pool_const);
}

// emits xorpd dst, [rip+pool sign mask] — the pure-tier sign flip (1 instruction, 10 bytes)
void x86_pool_xor_sign_mask(CodeBuf* cb, JITContext* ctx, int dst) {
    if (!x86_pool_reachable(ctx, cb)) {                     // scratch buffer: stage via gpr
        x86_emit_movabs_r11(cb, 0x8000000000000000ULL);      // r11 = sign mask
        emit_u8(cb, 0x66);                                   // packed prefix
        emit_u8(cb, 0x44);                                   // rex.r for XMM_SCRATCH
        emit_u8(cb, 0x0F); emit_u8(cb, 0x6E);                // movq xmm15, r11
        emit_u8(cb, 0xC3);                                   // modrm: xmm15, r11
        x86_emit_sse66_rr(cb, 0x57, dst, XMM_SCRATCH);       // xorpd dst, xmm15
        return;
    }
    // encode first (8 bytes with rex, 9 without measured below), then patch disp32
    emit_u8(cb, 0x66);                                        // packed-double prefix
    if (dst >= 8) emit_u8(cb, 0x44);                          // rex.r for xmm8-xmm15
    emit_u8(cb, 0x0F); emit_u8(cb, 0x57);                     // xorpd dst, m128
    emit_u8(cb, 0x05 | ((dst & 7) << 3));                     // modrm: mod=00, rm=101 (rip)
    size_t at = cb->len;                                       // disp32 field offset
    emit_i32(cb, 0);                                           // placeholder
    uint64_t target = ctx->pool_off + (size_t)X86_POOL_SIGN_BITS * 8;  // pool qword offset
    uint64_t next = cb->len;                                   // rip == end of instruction
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)
        JIT_FATAL("pool xor sign out of range in x86-64 backend");
    memcpy(cb->buf + at, &disp, 4);                            // patch disp32
}

// emits the two-instruction vm load without a hoisted slot
void x86_pool_load_vm(CodeBuf* cb, JITContext* ctx, int dst) {
    if (!x86_pool_reachable(ctx, cb)) {                     // scratch buffer: keep movabs
        x86_emit_movabs_rax(cb, (uint64_t)(uintptr_t)&ctx->vm);  // rax = &ctx->vm
        x86_emit_load_r64_base(cb, dst, X86_RAX, 0);        // dst = ctx->vm
        return;
    }
    x86_pool_load_slot(cb, ctx, dst, X86_POOL_VM_ADDR);     // dst = &ctx->vm
    x86_emit_load_r64_base(cb, dst, dst, 0);                // dst = ctx->vm
}

// emits <op>sd dst, [rip+pool one bits] — the strict-tier INC/DEC unit step
void x86_pool_arith_one(CodeBuf* cb, JITContext* ctx, uint8_t sse_op, int dst) {
    if (!x86_pool_reachable(ctx, cb)) {                     // scratch buffer: stage via gpr
        x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);      // rax = 1.0 bits
        x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);              // scratch = 1.0
        x86_emit_sse_arith_rr(cb, sse_op, dst, XMM_SCRATCH); // dst += / -= scratch
        return;
    }
    // encode <op>sd dst, [rip+disp32] (9 bytes with rex), then patch disp32
    emit_u8(cb, 0xF2);                                        // scalar-double prefix
    if (dst >= 8) emit_u8(cb, 0x44);                          // rex.r for xmm8-xmm15
    emit_u8(cb, 0x0F); emit_u8(cb, sse_op);                   // <op>sd dst, m64
    emit_u8(cb, 0x05 | ((dst & 7) << 3));                     // modrm: mod=00, rm=101 (rip)
    size_t at = cb->len;                                       // disp32 field offset
    emit_i32(cb, 0);                                           // placeholder
    uint64_t target = ctx->pool_off + (size_t)X86_POOL_ONE_BITS * 8;  // pool qword offset
    uint64_t next = cb->len;                                   // rip == end of instruction
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)
        JIT_FATAL("pool one arith out of range in x86-64 backend");
    memcpy(cb->buf + at, &disp, 4);                           // patch disp32
}

// emits or r64, [rip+pool const] — one instruction bool/nan box
void x86_pool_or_const(CodeBuf* cb, JITContext* ctx, int dst, int pool_const) {
    if (!x86_pool_reachable(ctx, cb)) {                          // scratch buffer: stage via r11
        x86_pool_load_const(cb, ctx, X86_R11, pool_const);       // r11 = constant bits
        emit_u8(cb, 0x4C); emit_u8(cb, 0x09);                    // or dst, r11 (rex.b + rex.r)
        emit_u8(cb, 0xC0 | ((X86_R11 & 7) << 3) | (dst & 7));    // modrm: r11, dst
        return;
    }
    emit_u8(cb, 0x48 | ((dst >= 8) ? 0x04 : 0));                 // rex.w (+ rex.r for r8-r15)
    emit_u8(cb, 0x0B);                                           // or r64, r/m64
    emit_u8(cb, 0x05 | ((dst & 7) << 3));                        // modrm: reg=dst, [rip+disp32]
    size_t at = cb->len;                                          // disp32 field offset
    emit_i32(cb, 0);                                             // placeholder
    uint64_t target = ctx->pool_off + (size_t)pool_const * 8;    // pool qword offset
    uint64_t next = cb->len;                                      // rip == end of instruction
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)                     // cannot happen on one page
        JIT_FATAL("pool or out of range in x86-64 backend");
    memcpy(cb->buf + at, &disp, 4);                               // patch disp32
}

// emits cmp r64, [rip+pool const] — one instruction instead of load + cmp
void x86_pool_cmp_const(CodeBuf* cb, JITContext* ctx, int reg, int pool_const) {
    if (!x86_pool_reachable(ctx, cb)) {                          // scratch buffer: stage via r11
        x86_pool_load_const(cb, ctx, X86_R11, pool_const);       // r11 = constant bits
        x86_emit_cmp_r64(cb, reg, X86_R11);                      // cmp reg, r11
        return;
    }
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x04 : 0));                 // rex.w (+ rex.r for r8-r15)
    emit_u8(cb, 0x3B);                                           // cmp r64, r/m64
    emit_u8(cb, 0x05 | ((reg & 7) << 3));                        // modrm: reg, [rip+disp32]
    size_t at = cb->len;                                          // disp32 field offset
    emit_i32(cb, 0);                                             // placeholder
    uint64_t target = ctx->pool_off + (size_t)pool_const * 8;    // pool qword offset
    uint64_t next = cb->len;                                      // rip == end of instruction
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)                     // cannot happen on one page
        JIT_FATAL("pool cmp out of range in x86-64 backend");
    memcpy(cb->buf + at, &disp, 4);                               // patch disp32
}

// emits ucomisd xmm_a, [rip+pool zero slot]; false when the pool is unreachable
bool x86_pool_ucomisd_zero(CodeBuf* cb, JITContext* ctx, int xmm_a) {
    if (!x86_pool_reachable(ctx, cb))                     // scratch buffer: caller falls back
        return false;
    size_t at = x86_emit_ucomisd_rip(cb, xmm_a);            // ucomisd xmm, [rip+disp32]
    uint64_t target = ctx->pool_off + (size_t)X86_POOL_ZERO * 8;  // zero slot address
    uint64_t next = at + 4;                                // rip lands right after disp32
    int64_t disp = (int64_t)(ctx->code + target) - (int64_t)(cb->buf + next);
    if (disp < INT32_MIN || disp > INT32_MAX)              // cannot happen on one page
        JIT_FATAL("pool ucomisd out of range in x86-64 backend");
    int32_t d = (int32_t)disp;
    memcpy(cb->buf + at, &d, 4);                           // patch immediately
    return true;
}