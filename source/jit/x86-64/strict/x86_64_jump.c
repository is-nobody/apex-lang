// source/jit/x86-64/strict/x86_64_jump.c
// Strict-tier jumps: unchecked numeric branches
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "x86_64_emit_base_internal.h"

void emit_jcc_fixup(X86FuncEmitState* st, uint8_t jcc) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                             // jcc rel32 opcode
    x86_func_jump_fixup(st, cb->len, st->d);                         // record placeholder offset
    emit_i32(cb, 0);                                                 // rel32 placeholder
}

// pre-branch cache flush / snap for a forward or backward jump target
void prepare_jump_target(X86FuncEmitState* st, int target) {
    if (target >= st->start && target < st->end) {                   // in-range target
        if (st->needs_flush[target - st->start])                     // multi-pred / backward
            x86_func_flush_live(st);                                // only slots live past here
        else if (st->use_snap[target - st->start])                   // unique forward: snapshot
            x86_cache_snap(&st->jump_snap[target - st->start], st->cache);
    } else {
        x86_cache_flush(st->cache, st->cb);                          // out-of-range: safest
    }
}

// loads st->a into xa and st->b into xb for a compare jump
void load_cmp_operands(X86FuncEmitState* st, int* out_xa, int* out_xb) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: JUMP_IF a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: JUMP_IF b=%d (func=%d pc=%d op=%d)",
                          st->b, st->func_idx, st->pc, st->op);
    *out_xa = xa; *out_xb = xb;
}

// checked flavour for raw-double compare jumps when the operand's plain-number proof is missing
static void func_emit_jump_raw_checked(X86FuncEmitState* st, bool imm_form) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    int xa = x86_cache_load(cache, cb, st->a);                       // load the subject operand
    if (xa < 0) JIT_FATAL("cache full: JUMP_IF chk a=%d (func=%d pc=%d op=%d)",
                          st->a, st->func_idx, st->pc, st->op);

    bool eq_family;                                                  // equality or ordering?
    uint8_t jcc;                                                     // flags-based branch
    switch (st->op) {
        case OP_JUMP_IF_EQ_NUM:  eq_family = true;  jcc = 0x84; break;  // je
        case OP_JUMP_IF_NEQ_NUM: eq_family = true;  jcc = 0x85; break;  // jne
        case OP_JUMP_IF_EQ_IMM:  eq_family = true;  jcc = 0x84; break;  // je
        case OP_JUMP_IF_NEQ_IMM: eq_family = true;  jcc = 0x85; break;  // jne
        case OP_JUMP_IF_LT_IMM:  eq_family = false; jcc = 0x82; break;  // jb
        case OP_JUMP_IF_GT_IMM:  eq_family = false; jcc = 0x87; break;  // ja
        case OP_JUMP_IF_LTE_IMM: eq_family = false; jcc = 0x86; break;  // jbe
        case OP_JUMP_IF_GTE_IMM: eq_family = false; jcc = 0x83; break;  // jae
        default:
            JIT_FATAL("checked raw jump: unexpected opcode %d (func=%d pc=%d)",
                      st->op, st->func_idx, st->pc);
    }

    if (imm_form) {                                                  // compare against the immediate
        int imm_idx = -1;                                            // pooled immediate index
        for (int i = 0; i < st->func_n_imms; i++)
            if (st->func_imms[i] == st->b) { imm_idx = i; break; }
        if (imm_idx >= 0) {
            size_t at = x86_emit_ucomisd_rip(cb, xa);                // ucomisd xa, [rip+pool]
            x86_func_rip_fixup(st, at, imm_idx);
        } else {
            x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);        // build imm on scratch
            x86_emit_ucomisd_rr(cb, xa, XMM_SCRATCH);
        }
    } else {                                                         // compare against operand b
        int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);
        if (xb < 0) JIT_FATAL("cache full: JUMP_IF chk b=%d (func=%d pc=%d op=%d)",
                              st->b, st->func_idx, st->pc, st->op);
        x86_emit_ucomisd_rr(cb, xa, xb);
    }

    prepare_jump_target(st, st->d);                                  // snapshot / flush cache
    if (eq_family && jcc == 0x85) {
        // neq: both unordered (NaN != anything) and ordered-unequal take
        // the branch; only ordered-equal falls through
        emit_jcc_fixup(st, 0x8A);                                    // jp target (NaN != anything)
        emit_jcc_fixup(st, 0x85);                                    // jne target (ordered, unequal)
    } else {
        // eq and ordered compares: unordered means "no match / false"
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                        // jp .skip (unordered)
        size_t skip_patch = cb->len;                                 // skip placeholder
        emit_i32(cb, 0);
        emit_jcc_fixup(st, jcc);                                     // flags-based branch
        int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
        memcpy(cb->buf + skip_patch, &skip_rel, 4);                  // patch .skip:
    }
    st->did_flush = true;
}

// base-path emit for reg-reg comparison jumps when !is_pure
void x86_func_emit_jump(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    // non-strict-pure: use base path for reg-reg non-num comparison jumps
    if (!st->is_pure &&
        (st->op == OP_JUMP_IF_EQ || st->op == OP_JUMP_IF_NEQ ||
         st->op == OP_JUMP_IF_LT || st->op == OP_JUMP_IF_GT ||
         st->op == OP_JUMP_IF_LTE || st->op == OP_JUMP_IF_GTE)) {
        func_emit_jump_cmp_base(st);
        return;
    }

    // strict tier with an unproven operand: fall back to the checked paths
    if (st->is_pure && x86_tf_needs_check(st, TF_CHK_A | TF_CHK_B)) {
        switch (st->op) {
            case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:                 // full equality semantics
            case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
            case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
                func_emit_jump_cmp_base(st);                         // ladder / swap trick
                return;
            case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:         // raw compare + NaN guard
                func_emit_jump_raw_checked(st, false);
                return;
            case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:         // raw imm compare + NaN guard
            case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
            case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
                func_emit_jump_raw_checked(st, true);
                return;
            default:                                                 // bit tests never carry marks
                break;
        }
    }

    switch (st->op) {
        case OP_JUMP: {                                              // unconditional jump
            prepare_jump_target(st, st->d);                          // snapshot / flush cache
            emit_u8(cb, 0xE9);                                       // jmp rel32 opcode
            x86_func_jump_fixup(st, cb->len, st->d);                 // record placeholder offset
            emit_i32(cb, 0);                                         // rel32 placeholder
            st->did_flush = true;                                    // suppress merge flush
            break;
        }
        case OP_JUMP_IF_FALSE: {                                     // branch when cond is falsy
            int xa = x86_cache_load(cache, cb, st->a);               // load condition
            if (xa < 0) JIT_FATAL("cache full: JUMP_IF_FALSE cond=%d (func=%d pc=%d)",
                                  st->a, st->func_idx, st->pc);
            x86_emit_movq_rax_xmm(cb, xa);                           // rax = raw 64-bit slot
            emit_u8(cb, 0xA8); emit_u8(cb, 0x01);                    // test al, 1
            prepare_jump_target(st, st->d);                          // snapshot / flush cache
            emit_jcc_fixup(st, 0x84);                                // je rel32 (bit0 == 0 -> false)
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_EQ:                                          // branch if a == b
        case OP_JUMP_IF_EQ_NUM: {
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);                         // load both operands
            x86_emit_ucomisd_rr(cb, xa, xb);                         // ucomisd a, b
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x84);                                // je rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_NEQ:                                         // branch if a != b
        case OP_JUMP_IF_NEQ_NUM: {
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);
            x86_emit_ucomisd_rr(cb, xa, xb);
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x85);                                // jne rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_LT: {                                        // branch if a < b
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);
            x86_emit_ucomisd_rr(cb, xa, xb);
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x82);                                // jb rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_GT: {                                        // branch if a > b
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);
            x86_emit_ucomisd_rr(cb, xa, xb);
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x87);                                // ja rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_LTE: {                                       // branch if a <= b
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);
            x86_emit_ucomisd_rr(cb, xa, xb);
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x86);                                // jbe rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_GTE: {                                       // branch if a >= b
            int xa, xb;
            load_cmp_operands(st, &xa, &xb);
            x86_emit_ucomisd_rr(cb, xa, xb);
            prepare_jump_target(st, st->d);
            emit_jcc_fixup(st, 0x83);                                // jae rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_EQ_IMM:                                      // branch if a == imm
        case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_LT_IMM:
        case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM:
        case OP_JUMP_IF_GTE_IMM: {                                   // imm-jump variants share the pattern
            int xa = x86_cache_load(cache, cb, st->a);               // load left operand
            if (xa < 0) JIT_FATAL("cache full: JUMP_IF_IMM a=%d (func=%d pc=%d op=%d)",
                                  st->a, st->func_idx, st->pc, st->op);
            int imm_idx = -1;                                        // index into the rip pool
            for (int i = 0; i < st->func_n_imms; i++)
                if (st->func_imms[i] == st->b) { imm_idx = i; break; }
            if (imm_idx >= 0) {
                size_t at = x86_emit_ucomisd_rip(cb, xa);            // ucomisd xa, [rip+disp32]
                x86_func_rip_fixup(st, at, imm_idx);
            } else {
                x86_emit_load_double_imm(cb, XMM_SCRATCH, st->b);    // not pooled
                x86_emit_ucomisd_rr(cb, xa, XMM_SCRATCH);
            }
            prepare_jump_target(st, st->d);
            uint8_t jcc;                                             // exit-condition jcc
            switch (st->op) {
                case OP_JUMP_IF_EQ_IMM:  jcc = 0x84; break;          // je
                case OP_JUMP_IF_NEQ_IMM: jcc = 0x85; break;          // jne
                case OP_JUMP_IF_LT_IMM:  jcc = 0x82; break;          // jb
                case OP_JUMP_IF_GT_IMM:  jcc = 0x87; break;          // ja
                case OP_JUMP_IF_LTE_IMM: jcc = 0x86; break;          // jbe
                default:                 jcc = 0x83; break;          // jae (gte)
            }
            emit_jcc_fixup(st, jcc);
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_NONE: {                                      // branch if a is none
            int xa = x86_cache_load(cache, cb, st->a);
            if (xa < 0) JIT_FATAL("cache full: JUMP_IF_NONE a=%d (pc=%d)", st->a, st->pc);
            x86_emit_movq_rax_xmm(cb, xa);                           // rax = raw 64-bit value
            prepare_jump_target(st, st->d);                          // snapshot / flush cache
            x86_pool_cmp_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);  // cmp rax, [rip+none]
            emit_jcc_fixup(st, 0x84);                                // je rel32
            st->did_flush = true;
            break;
        }
        case OP_JUMP_IF_NOT_NONE: {                                  // branch if a is not none
            int xa = x86_cache_load(cache, cb, st->a);
            if (xa < 0) JIT_FATAL("cache full: JUMP_IF_NOT_NONE a=%d (pc=%d)", st->a, st->pc);
            x86_emit_movq_rax_xmm(cb, xa);
            prepare_jump_target(st, st->d);                          // snapshot / flush cache
            x86_pool_cmp_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);  // cmp rax, [rip+none]
            emit_jcc_fixup(st, 0x85);                                // jne rel32
            st->did_flush = true;
            break;
        }
        default:
            JIT_FATAL("jump category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}
