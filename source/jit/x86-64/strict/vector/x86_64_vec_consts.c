// source/jit/x86-64/strict/vector/x86_64_vec_consts.c
// Vector constant pool staging and dataflow node emitters
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

// stages a [v,v,v,v] double splat blob; returns the raw slot or -1 when full
int stage_dbl_splat_blob(VecConsts* c, double v) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    for (int i = 0; i < c->raw_count; i++)
        if (c->raw[i][0] == bits && c->raw[i][1] == bits &&
            c->raw[i][2] == bits && c->raw[i][3] == bits)
            return i;                                         // already staged
    if (c->raw_count >= VEC_MAX_CONSTS) return -1;
    for (int k = 0; k < 4; k++) c->raw[c->raw_count][k] = bits;
    return c->raw_count++;
}

// registers a constant for splatting; returns its staged 32-byte-aligned slot
int vec_stage_const(VecConsts* c, uint64_t bits) {
    for (int i = 0; i < c->count; i++)
        if (c->bits[i] == bits) return i;                    // already staged
    if (c->count >= VEC_MAX_CONSTS) return -1;                // staging full
    c->bits[c->count++] = bits;
    return c->count - 1;
}

// emits the constant staging area and patches every rip-relative splat site
void vec_flush_consts(CodeBuf* cb, VecConsts* c, VecRipFixup* fx, int n_fx) {
    // pad to 32-byte alignment within the buffer (mmap pages are 4k aligned)
    while (cb->len & 31) emit_u8(cb, 0xCC);                   // int3 padding
    size_t base = cb->len;                                    // constants start here
    for (int i = 0; i < c->count; i++) {                      // stage each qword
        emit_u64(cb, c->bits[i]);
        for (int k = 0; k < 24; k++) emit_u8(cb, 0);          // pad to 32 bytes
    }
    size_t raw_base = base + (size_t)c->count * 32;           // blobs after splats
    for (int i = 0; i < c->raw_count; i++)                   // contiguous 32-byte blobs
        for (int k = 0; k < 4; k++) emit_u64(cb, c->raw[i][k]);
    for (int i = 0; i < n_fx; i++) {                          // patch splat sites
        if (fx[i].raw_slot >= 0) {                            // raw blob reference:
            int32_t rrel = (int32_t)(raw_base + (size_t)fx[i].raw_slot * 32) -
                           (int32_t)(fx[i].at + 4);           // rip = end of disp32
            memcpy(cb->buf + fx[i].at, &rrel, 4);
            continue;
        }
        // the disp32 targets the first qword of the slot holding these bits
        int slot = -1;
        for (int k = 0; k < c->count; k++)
            if (c->bits[k] == fx[i].bits) { slot = k; break; }
        if (slot < 0) continue;                              // never staged; ignore
        int32_t rel = (int32_t)(base + (size_t)slot * 32) -
                      (int32_t)(fx[i].at + 4);                // rip = end of disp32
        memcpy(cb->buf + fx[i].at, &rel, 4);
    }
}

// node index -> xmm register map
const int kNodeXmm[JIT_VEC_MAX_NODES] = { 0, 1, 2, 3, 4, 5, 6, 9, 10, 12, 11, 13 };

// stores xmm `xr` to regs[slot] through the incoming frame pointer argument
void vec_store_reg(CodeBuf* cb, const X86_64Abi* abi, int xr, int slot) {
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, xr, slot * 8);
}

// width-parameterized packed move: dst <- src
void vec_mov(CodeBuf* b, JitVecWidth w, int dst, int src) {
    if (w == JIT_VEC_AVX2) {
        emit_u8(b, 0xC4);
        emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                             (((src >> 3) ^ 1) << 5) | 0x01));
        emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
        emit_u8(b, 0x28);                                     // vmovapd
        emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
    } else {
        sse_movapd(b, dst, src);
    }
}

// width-parameterized packed op: dst <- dst op src (0f opcode `op`, pp=66)
void vec_op(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src) {
    if (w == JIT_VEC_AVX2) {
        vex_pd_rrr(b, op, dst, dst, src, 0x01);
    } else {
        sse_pd_rr(b, op, dst, src);
    }
}

// width-parameterized compare: dst <- s1 cmp s2 with cmppd predicate
void vec_cmp(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2, uint8_t pred) {
    if (w == JIT_VEC_AVX2) {
        vex_cmppd(b, dst, s1, s2, pred);
    } else {
        sse_movapd(b, dst, s1);                               // destructive form
        sse_cmppd(b, dst, s2, pred);
    }
}

// width-parameterized packed load [base+disp] -> dst
void vec_load(CodeBuf* b, JitVecWidth w, int dst, int base, int32_t disp) {
    if (w == JIT_VEC_AVX2) vex_load_pd(b, dst, base, disp);
    else                   sse_load_pd(b, dst, base, disp);
}

// width-parameterized packed store [base+disp] <- src
void vec_store(CodeBuf* b, JitVecWidth w, int src, int base, int32_t disp) {
    if (w == JIT_VEC_AVX2) vex_store_pd(b, src, base, disp);
    else                   sse_store_pd(b, src, base, disp);
}

// width-parameterized movmskpd eax, src; returns the lane count
int vec_movmsk(CodeBuf* b, JitVecWidth w, int src) {
    if (w == JIT_VEC_AVX2) { vex_movmskpd(b, src); return 4; }
    sse_movmskpd(b, src);
    return 2;
}

// width-parameterized scalar op: dst <- dst op src (addsd/subsd/...)
void vec_op_sd(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src) {
    if (w == JIT_VEC_AVX2) {
        vex_sd_rrr(b, op, dst, dst, src);
    } else {
        sse_op_sd(b, op, dst, src);
    }
}

// folds the vector accumulator into the scalar one: scalar += sum(lanes)
void vec_fold_reduce(CodeBuf* cb, JitVecWidth w, bool avx) {
    if (avx) {
        // vhaddpd acc, acc: low lane = a0+a1, high half = a2+a3
        emit_u8(cb, 0xC5);
        emit_u8(cb, (uint8_t)((((VX_ACC >> 3) ^ 1) << 7) | ((~VX_ACC & 0xF) << 3) |
                             (1 << 2) | 0x01));
        emit_u8(cb, 0x7C);                                     // vhaddpd
        emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (VX_ACC & 7));
        vec_op_sd(cb, w, 0x58, VX_ACC_SCALAR, VX_ACC);         // scalar += a0+a1
        // vextractf128 xmm0, acc, 1: xmm0.low = a2+a3
        emit_u8(cb, 0xC4);
        emit_u8(cb, (uint8_t)((1 << 7) | (1 << 6) | (((VX_ACC >> 3) ^ 1) << 5) | 0x03));
        emit_u8(cb, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));  // vvvv=1111, L=1, pp=66
        emit_u8(cb, 0x19);                                     // vextractf128
        // note operand layout: REG field = ymm source, RM field = xmm dest
        emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (0 & 7));      // src=acc, dst=xmm0
        emit_u8(cb, 0x01);
        vec_op_sd(cb, w, 0x58, VX_ACC_SCALAR, 0);              // scalar += a2+a3
    } else {
        // sse2: shufpd acc, acc, 1 -> lane0 = a1; addsd twice
        emit_u8(cb, 0x66);
        x86_rex_rb(cb, VX_ACC, VX_ACC);
        emit_u8(cb, 0x0F); emit_u8(cb, 0xC6);
        emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (VX_ACC & 7));
        emit_u8(cb, 0x01);
        vec_op_sd(cb, w, 0x58, VX_ACC_SCALAR, VX_ACC);         // scalar += a0
        // swap back: lane0 = a1 again via shufpd 1
        emit_u8(cb, 0x66);
        x86_rex_rb(cb, VX_ACC, VX_ACC);
        emit_u8(cb, 0x0F); emit_u8(cb, 0xC6);
        emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (VX_ACC & 7));
        emit_u8(cb, 0x01);
        vec_op_sd(cb, w, 0x58, VX_ACC_SCALAR, VX_ACC);         // scalar += a1
    }
}

// emits a rip-relative splat of `bits' into dst for the active width
void vec_splat_const(CodeBuf* b, JitVecWidth w, int dst, uint64_t bits,
                            VecConsts* consts, VecRipFixup* fx, int* n_fx) {
    int slot = vec_stage_const(consts, bits);
    if (slot < 0) return;                                     // staging full; reject upstream
    if (w == JIT_VEC_AVX2) {
        size_t at = vex_broadcast_rip(b, dst);
        fx[(*n_fx)++] = (VecRipFixup){ at, bits, -1 };
    } else {
        // movsd dst, [rip+disp32]; shufpd dst, dst, 0
        emit_u8(b, 0xF2);
        x86_rex_r(b, dst);
        emit_u8(b, 0x0F); emit_u8(b, 0x10);
        emit_u8(b, 0x05 | ((dst & 7) << 3));
        size_t at = b->len;
        emit_i32(b, 0);
        fx[(*n_fx)++] = (VecRipFixup){ at, bits, -1 };
        sse_shufpd_low(b, dst);
    }
}

// jit-wide abi pointer so node helpers can reach the frame register
const X86_64Abi* g_vec_abi = NULL;

// VEX cvtsi2sd (avoids avx<->sse transition stalls); defined later
void esc_cvtsi2sd(CodeBuf* b, int xmm, int gpr);

// staged [0..vf) lane-offset blob for counter induction, -1 when absent
int g_counter_blob = -1;

// per-node register: default mapping, optionally overridden per chunk group
int vec_node_reg(int node, const int* regmap) {
    if (node < 0 || node >= JIT_VEC_MAX_NODES) return -1;    // no such node
    if (regmap && regmap[node] >= 0)
        return regmap[node];                                 // group-specific home
    return kNodeXmm[node];                                   // default home
}

// loads a staged 32-byte lane blob rip-relatively into dst
void vec_load_rip_raw(CodeBuf* b, JitVecWidth w, int dst, int raw_slot,
                             VecRipFixup* fx, int* n_fx) {
    if (w == JIT_VEC_AVX2) {
        emit_u8(b, 0xC5);
        emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (0xF << 3) | (1 << 2) | 0x01));
        emit_u8(b, 0x28);                                    // vmovapd ymm
        emit_u8(b, 0x05 | ((dst & 7) << 3));                 // [rip+disp32]
    } else {
        emit_u8(b, 0x66);
        x86_rex_r(b, dst);
        emit_u8(b, 0x0F); emit_u8(b, 0x28);                  // movapd xmm
        emit_u8(b, 0x05 | ((dst & 7) << 3));                 // [rip+disp32]
    }
    size_t at = b->len;
    emit_i32(b, 0);
    fx[(*n_fx)++] = (VecRipFixup){ at, 0, raw_slot };
}

// emits one dataflow node's vector computation
void emit_vec_node(CodeBuf* cb, JitVecWidth w, JitVecPlan* plan,
                          int node, const int* regmap, int iter_off,
                          VecConsts* consts, VecRipFixup* fx, int* n_fx) {
    JitVecNode* n = &plan->nodes[node];
    int xd = vec_node_reg(node, regmap);                     // this node's register
    if (n->is_counter) {                                       // induction lanes
        // rax = iter + off + 1: the 1-based counter value of lane 0
        emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x47);
        emit_u8(cb, (uint8_t)(iter_off + 1));                  // lea rax, [r15+ib]
        esc_cvtsi2sd(cb, xd, X86_RAX);                    // VEX: no stall
        if (w == JIT_VEC_AVX2) {
            vex_broadcast_sd_reg(cb, xd, xd);                  // splat lane 0
            vec_load_rip_raw(cb, w, VX_SCRATCH, g_counter_blob, fx, n_fx);
            vex_pd_rrr(cb, 0x58, xd, xd, VX_SCRATCH, 0x01);     // + [0,1,2,3]
        } else {
            sse_shufpd_low(cb, xd);                            // splat lane 0
            vec_load_rip_raw(cb, w, VX_SCRATCH, g_counter_blob, fx, n_fx);
            vec_op(cb, w, 0x58, xd, VX_SCRATCH);               // + [0,1]
        }
        return;
    }
    if (n->is_livein) {                                       // live-in scalar
        // splat from regs[slot] once, before the chunk loop runs
        x86_emit_vmovsd_load_base(cb, g_vec_abi->frame_reg, xd, n->slot * 8);
        if (w == JIT_VEC_AVX2) {
            // lane0 to lanes 0,1 and lanes 2,3
            emit_u8(cb, 0xC4);
            emit_u8(cb, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) |
                                 (((xd >> 3) ^ 1) << 5) | 0x01));
            emit_u8(cb, (uint8_t)(((~xd & 0xF) << 3) | (1 << 2) | 0x01));
            emit_u8(cb, 0xC6);                                 // vshufpd
            emit_u8(cb, 0xC0 | ((xd & 7) << 3) | (xd & 7));
            emit_u8(cb, 0x00);
            // vperm2f128 xd, xd, xd, 0 (66 0F 3A 06: m-mapping 00011)
            emit_u8(cb, 0xC4);
            emit_u8(cb, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) |
                                 (((xd >> 3) ^ 1) << 5) | 0x03));
            emit_u8(cb, (uint8_t)(((~xd & 0xF) << 3) | (1 << 2) | 0x01));
            emit_u8(cb, 0x06);                                 // vperm2f128
            emit_u8(cb, 0xC0 | ((xd & 7) << 3) | (xd & 7));
            emit_u8(cb, 0x00);
        } else {
            // sse2: shufpd low broadcast
            sse_shufpd_low(cb, xd);
        }
        return;
    }
    if (n->is_load) {                                          // t[i] read
        int base = (n->src_tbl == plan->src_tbls[0] && plan->n_srcs > 0)
                 ? VG_SRC0 : VG_SRC1;
        vec_load(cb, w, xd, base, 0);
        return;
    }
    if (n->constant) {                                         // splat a literal
        uint64_t bits;
        double v = n->const_value;
        memcpy(&bits, &v, 8);
        vec_splat_const(cb, w, xd, bits, consts, fx, n_fx);
        return;
    }
    int lhs = n->lhs >= 0 ? vec_node_reg(n->lhs, regmap) : -1;  // operand registers
    int rhs = n->rhs >= 0 ? vec_node_reg(n->rhs, regmap) : -1;
    double imm = (double)n->imm;                                // immediate payload
    int folded = -1;                                            // folded pool-const register
    if (n->lhs_const && lhs < 0) {
        uint64_t bits; double v = n->lhs_const_v; memcpy(&bits, &v, 8);
        vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
        lhs = VX_SCRATCH;
        folded = VX_SCRATCH;
    }
    if (n->rhs_const && rhs < 0) {
        uint64_t bits; double v = n->rhs_const_v; memcpy(&bits, &v, 8);
        vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
        rhs = VX_SCRATCH;
        folded = VX_SCRATCH;
    }
    (void)folded;
    switch (n->op) {
        case OP_MOVE:                                          // copy through
            vec_mov(cb, w, xd, lhs);
            break;
        case OP_ADD: case OP_ADD_IMM:
            if (n->has_imm) {                                  // xd = lhs + imm
                vec_mov(cb, w, xd, lhs);                        // xd = lhs first
                uint64_t bits; double v = imm; memcpy(&bits, &v, 8);
                vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
                vec_op(cb, w, 0x58, xd, VX_SCRATCH);            // addpd
            } else if (lhs != xd) { vec_mov(cb, w, xd, lhs); vec_op(cb, w, 0x58, xd, rhs); }
            else { vec_op(cb, w, 0x58, xd, rhs); }
            break;
        case OP_SUB: case OP_SUB_IMM:
            if (n->has_imm) {                                  // xd = lhs - imm
                vec_mov(cb, w, xd, lhs);                        // xd = lhs first
                uint64_t bits; double v = imm; memcpy(&bits, &v, 8);
                vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
                vec_op(cb, w, 0x5C, xd, VX_SCRATCH);            // subpd
            } else if (lhs != xd) { vec_mov(cb, w, xd, lhs); vec_op(cb, w, 0x5C, xd, rhs); }
            else { vec_op(cb, w, 0x5C, xd, rhs); }
            break;
        case OP_MUL: case OP_MUL_IMM:
            if (n->has_imm) {                                  // xd = lhs * imm
                vec_mov(cb, w, xd, lhs);                        // xd = lhs first
                uint64_t bits; double v = imm; memcpy(&bits, &v, 8);
                vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
                vec_op(cb, w, 0x59, xd, VX_SCRATCH);            // mulpd
            } else if (lhs != xd) { vec_mov(cb, w, xd, lhs); vec_op(cb, w, 0x59, xd, rhs); }
            else { vec_op(cb, w, 0x59, xd, rhs); }
            break;
        case OP_DIV: case OP_DIV_IMM:
            if (n->has_imm) {                                  // xd = lhs / imm
                vec_mov(cb, w, xd, lhs);                        // xd = lhs first
                uint64_t bits; double v = imm; memcpy(&bits, &v, 8);
                vec_splat_const(cb, w, VX_SCRATCH, bits, consts, fx, n_fx);
                vec_op(cb, w, 0x5E, xd, VX_SCRATCH);            // divpd
            } else if (lhs != xd) { vec_mov(cb, w, xd, lhs); vec_op(cb, w, 0x5E, xd, rhs); }
            else { vec_op(cb, w, 0x5E, xd, rhs); }
            break;
        case OP_NEG: {                                          // xor sign bit
            vec_mov(cb, w, xd, lhs);
            uint64_t sbits = 0x8000000000000000ULL;             // sign mask lane
            vec_splat_const(cb, w, VX_SCRATCH, sbits, consts, fx, n_fx);
            vec_op(cb, w, 0x57, xd, VX_SCRATCH);                // xorpd flips sign
            break;
        }
        default:
            break;                                             // unreachable; vetted upstream
    }
}

// width-generic three-operand packed op: dst = s1 op s2
void vec_op_rrr(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int s1, int s2) {
    if (w == JIT_VEC_AVX2) {
        vex_pd_rrr(b, op, dst, s1, s2, 0x01);
    } else {
        vec_mov(b, w, dst, s1);                                 // sse2: two-op form
        vec_op(b, w, op, dst, s2);
    }
}

// width-generic three-operand andpd: dst = s1 & s2
void vec_and_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2) {
    vec_op_rrr(b, w, 0x54, dst, s1, s2);                        // vandpd
}

// width-generic three-operand orpd: dst = s1 | s2
void vec_or_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2) {
    vec_op_rrr(b, w, 0x56, dst, s1, s2);                        // vorpd
}

// emits the fused tag test
void emit_vec_tag_check(CodeBuf* cb, JitVecWidth w,
                               const int* tested, int n_tested, size_t* fail_at) {
    if (n_tested <= 0) return;                                // nothing to test
    vec_cmp(cb, w, VX_SCRATCH, tested[0], tested[0], 3);      // unord: lane NaN?
    for (int i = 1; i < n_tested; i++) {                      // fold verdicts in
        vec_cmp(cb, w, VX_TMP, tested[i], tested[i], 3);
        vec_or_rrr(cb, w, VX_SCRATCH, VX_SCRATCH, VX_TMP);
    }
    vec_movmsk(cb, w, VX_SCRATCH);                            // eax = lane bits
    emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                       // test eax, eax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                      // jnz fail
    *fail_at = cb->len;
    emit_i32(cb, 0);
}

// emits the complete vectorized loop variant for a validated plan
void reverse_lanes(CodeBuf* b, JitVecWidth w, int xd) {
    if (w == JIT_VEC_AVX2) {
        // vperm2f128 xd, xd, xd, 01h: swap halves (66 0F3A 06)
        emit_u8(b, 0xC4);
        emit_u8(b, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) |
                            (((xd >> 3) ^ 1) << 5) | 0x03));
        emit_u8(b, (uint8_t)(((~xd & 0xF) << 3) | (1 << 2) | 0x01));
        emit_u8(b, 0x06);                                     // vperm2f128
        emit_u8(b, 0xC0 | ((xd & 7) << 3) | (xd & 7));
        emit_u8(b, 0x01);
        // vpermilpd xd, xd, 05h: swap lanes inside each half (66 0F3A 05)
        emit_u8(b, 0xC4);
        emit_u8(b, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) |
                            (((xd >> 3) ^ 1) << 5) | 0x03));
        emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));  // vvvv=1111
        emit_u8(b, 0x05);                                     // vpermilpd
        emit_u8(b, 0xC0 | ((xd & 7) << 3) | (xd & 7));
        emit_u8(b, 0x05);
    } else {
        emit_u8(b, 0x66);
        x86_rex_rb(b, xd, xd);
        emit_u8(b, 0x0F); emit_u8(b, 0xC6);
        emit_u8(b, 0xC0 | ((xd & 7) << 3) | (xd & 7));
        emit_u8(b, 0x01);                                     // shufpd imm: swap
    }
}

// converts a 0/-1 mask to nan-boxed bool bit patterns (MAKE_BOOL(0) or (1))
void bool_mask_to_bool(CodeBuf* b, JitVecWidth w, int mask,
                              int dst, VecConsts* consts,
                              VecRipFixup* fx, int* n_fx) {
    // base = X86_BOOL_BITS (QNAN|TAG_BOOL), plus lane adds bit0 for true
    vec_splat_const(b, w, dst, X86_BOOL_BITS, consts, fx, n_fx);
    // andpd mask with 1.0-bit lanes
    uint64_t one_bits = 0x3FF0000000000000ULL;
    vec_splat_const(b, w, VX_TMP, one_bits, consts, fx, n_fx);
    vec_op(b, w, 0x54, mask, VX_TMP);                        // mask &= 1.0 lanes
    vec_op(b, w, 0x56, dst, mask);                            // base |= true bits
}