// source/jit/x86-64/strict/vector/x86_64_vec_escape.c
// Escape-shape (iteration count) kernel emitter
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

// escape-shape register map; avx2 only (vblendvpd / 4-wide movmsk required)
enum {
    VE_X    = 0,   // x state lanes (persistent)
    VE_Y    = 1,   // y state lanes (persistent)
    VE_IT   = 2,   // per-lane iteration count (persistent)
    VE_C    = 3,   // per-lane seed c = x0 (persistent)
    VE_Y0   = 4,   // broadcast row seed (persistent)
    VE_CNT  = 5,   // scalar set counter, lane 0 (persistent)
    VE_R    = 6,   // splat radius^2 (persistent)
    VE_MAX  = 7,   // splat max iterations (persistent)
    VE_ROT  = 8,   // splat rotation factor (persistent)
    VE_ONE  = 9,   // splat 1.0 (persistent)
    VE_T1   = 10,  // scratch a
    VE_T2   = 11,  // scratch b
    VE_T3   = 12,  // scratch c
    VE_M1   = 13,  // active mask / popcount mask
    VE_M2   = 14,  // secondary mask
    VE_SCR  = XMM_SCRATCH,  // 15: shared scratch
};

// emits a 128-bit three-operand vex op: dst <- s1 op s2 (L=0)
void vex128_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));   // m-mmmmm = 0F
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | pp));         // W=0, L=0
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}

// emits vunpcklpd dst, s1, s2 (128-bit): [s1.low, s2.low]
void vex128_unpcklpd(CodeBuf* b, int dst, int s1, int s2) {
    vex128_rrr(b, 0x14, dst, s1, s2, 0x01);                  // pp=66, 0F 14 = unpcklpd
}

// emits vinsertf128 dst, s1, xmm_s2, imm (256-bit): halves per imm
void vex_insertf128(CodeBuf* b, int dst, int s1, int s2, uint8_t imm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x03));    // m-mmmmm = 0F3A
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (1 << 2) | 0x01));  // L=1, pp=66
    emit_u8(b, 0x18);                                        // vinsertf128 (0F3A 18)
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
    emit_u8(b, imm);
}

// emits cvtsi2sd xmm_dst, gpr64 (signed 64-bit int -> double)
void esc_cvtsi2sd(CodeBuf* b, int xmm, int gpr) {
    // vcvtsi2sd (VEX-encoded): the legacy sse form mixed into the 256-bit
    // chunk loop triggers an avx<->sse transition stall of hundreds of cycles
    // per call on many cpus; the vex form keeps the upper state clean
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((gpr >> 3) ^ 1) << 5) | 0x01));    // 0F, no index
    emit_u8(b, (uint8_t)(0x80 | ((~xmm & 0xF) << 3) | 0x03)); // W1, src1=xmm, F2
    emit_u8(b, 0x2A);
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));
}

// broadcasts a live-in scalar from the frame into a 256-bit register
void esc_broadcast_frame(CodeBuf* cb, const X86_64Abi* abi, int dst, int slot) {
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, dst, slot * 8);  // lane 0 = value
    // vshufpd dst, dst, dst, 0: low lane to lanes 0,1
    emit_u8(cb, 0xC4);
    emit_u8(cb, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                          (((dst >> 3) ^ 1) << 5) | 0x01));
    emit_u8(cb, (uint8_t)(((~dst & 0xF) << 3) | (1 << 2) | 0x01));
    emit_u8(cb, 0xC6);                                         // vshufpd
    emit_u8(cb, 0xC0 | ((dst & 7) << 3) | (dst & 7));
    emit_u8(cb, 0x00);
    // vperm2f128 dst, dst, dst, 0: copy low half to high half
    emit_u8(cb, 0xC4);
    emit_u8(cb, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                          (((dst >> 3) ^ 1) << 5) | 0x03));
    emit_u8(cb, (uint8_t)(((~dst & 0xF) << 3) | (1 << 2) | 0x01));
    emit_u8(cb, 0x06);                                         // vperm2f128
    emit_u8(cb, 0xC0 | ((dst & 7) << 3) | (dst & 7));
    emit_u8(cb, 0x00);
}

// emits the complete escape-shape loop variant; avx2 only
bool emit_escape_shape(const X86_64Abi* abi, JITContext* ctx,
                              CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan,
                              bool avx, void** out_fn) {
    if (!avx) return false;                               // blendvpd needs avx2
    (void)ctx;                                             // debugging hooks may use it
    int nregs = info->nregs;
    int var_reg = info->for_var_reg;
    int end_reg = info->for_end_reg;

    // frame layout: seeded slots [0..nregs), then vector bookkeeping
    int save_rbx = nregs;
    int save_r12 = nregs + 1;
    int save_r13 = nregs + 2;
    int save_r14 = nregs + 3;
    int save_r15 = nregs + 4;
    int frame_slots = nregs + 5;
    int base_frame = align16(8 * frame_slots);
    int frame_size = align16(base_frame + abi->frame_extra);

    if (cb->len + 12288 > cb->cap)
        JIT_FATAL("code buffer too small for escape loop at pc=%d", info->entry_pc);

    VecConsts consts = { 0 };
    VecRipFixup fixups[VEC_MAX_FIXUPS];
    int n_fx = 0;
    size_t mark = cb->len;                                // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);
    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));

    // persistent splats for the kernel: radius², max, rotation factor, 1.0
    double rad_v = plan->esc_radius_sq;
    uint64_t rad_bits; memcpy(&rad_bits, &rad_v, 8);
    vec_splat_const(cb, JIT_VEC_AVX2, VE_R, rad_bits, &consts, fixups, &n_fx);
    double max_v = plan->esc_max_value;
    uint64_t max_bits; memcpy(&max_bits, &max_v, 8);
    vec_splat_const(cb, JIT_VEC_AVX2, VE_MAX, max_bits, &consts, fixups, &n_fx);
    double rot_v = plan->esc_rot_factor;
    uint64_t rot_bits; memcpy(&rot_bits, &rot_v, 8);
    vec_splat_const(cb, JIT_VEC_AVX2, VE_ROT, rot_bits, &consts, fixups, &n_fx);
    uint64_t one_bits = 0x3FF0000000000000ULL;
    vec_splat_const(cb, JIT_VEC_AVX2, VE_ONE, one_bits, &consts, fixups, &n_fx);

    // row seed and counter fold out of the frame once
    esc_broadcast_frame(cb, abi, VE_Y0, plan->esc_y0_slot);
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, VE_CNT, plan->esc_count_slot * 8);

    // trip count (r14) and 0-based element index (r15); ascending only
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, end_reg * 8);   // xmm0 = end
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);   // xmm1 = start
    x86_emit_vsse_arith_rr(cb, 0x5C, 0, 1);                    // subsd: end - start
    x86_emit_movabs_rax(cb, one_bits);                        // rax = bits of 1.0
    x86_emit_vmovq_xmm_gpr(cb, 2, X86_RAX);                             // xmm2 = 1.0
    x86_emit_vsse_arith_rr(cb, 0x58, 0, 2);                    // + 1.0 -> n
    x86_emit_vcvttsd2si_gpr64(cb, VG_ACC, 0);                  // r14 = (int64)n
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);
    x86_emit_vsse_arith_rr(cb, 0x5C, 1, 2);                    // subsd start, 1.0
    x86_emit_vcvttsd2si_gpr64(cb, VG_ITER, 1);                 // r15 = start - 1

    // profitability gate: short rows stay on the scalar path
    x86_emit_mov_r64_imm32(cb, X86_RAX, (uint64_t)plan->n_min);
    emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC6);  // cmp r14, rax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                    // jl slow_exit
    size_t gate_patch = cb->len;
    emit_i32(cb, 0);

    // -- chunk loop: 4 elements per iteration
    size_t loop_top = cb->len;
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
    emit_u8(cb, 4);                                           // cmp r14d, 4
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                     // jl chunks_done
    size_t chunks_done_patch = cb->len;
    emit_i32(cb, 0);

    // lane counters: broadcast(iter+1) + [0,1,2,3]
    int lane_blob = -1;                                       // pool blob id
    if (consts.raw_count < VEC_MAX_CONSTS) {                  // stage [0,1,2,3]
        uint64_t off[4] = { 0x0ULL, 0x3FF0000000000000ULL,
                            0x4000000000000000ULL, 0x4008000000000000ULL };
        for (int k = 0; k < 4; k++)
            consts.raw[consts.raw_count][k] = off[k];         // contiguous 32B
        lane_blob = consts.raw_count++;
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x47);  // lea rax, [r15+1]
    emit_u8(cb, 0x01);
    if (lane_blob >= 0) {                                      // cheap lanes
        esc_cvtsi2sd(cb, VE_SCR, X86_RAX);                     // scalar iter+1
        vex_broadcast_sd_reg(cb, VE_T1, VE_SCR);                // [v,v,v,v]
        size_t lane_at = vex_addpd_rip(cb, VE_T1);              // += [0,1,2,3]
        if (n_fx < VEC_MAX_FIXUPS)
            fixups[n_fx++] = (VecRipFixup){ lane_at, 0, lane_blob };
    } else {                                                   // pool exhausted:
        esc_cvtsi2sd(cb, VE_T1, X86_RAX);                     // fall back to the
        emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);  // four-lane build
        esc_cvtsi2sd(cb, VE_T2, X86_RAX);
        emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);
        esc_cvtsi2sd(cb, VE_T3, X86_RAX);
        emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);
        esc_cvtsi2sd(cb, VE_M1, X86_RAX);
        vex128_unpcklpd(cb, VE_T1, VE_T1, VE_T2);
        vex128_unpcklpd(cb, VE_T2, VE_T3, VE_M1);
        vex_insertf128(cb, VE_T1, VE_T1, VE_T2, 1);
    }

    // seed preamble: replay the linear imm-arith chain over the lane counters
    {
        for (int k = 0; k < plan->esc_preamble_n; k++) {
            int sreg;
            if (plan->esc_preamble[k].src_is_counter) {
                sreg = VE_T1;                                // the counter lanes
            } else if (plan->esc_preamble[k].src_is_const) {
                double cv = plan->esc_preamble[k].src_const;  // leaf literal
                uint64_t cbits; memcpy(&cbits, &cv, 8);
                vec_splat_const(cb, JIT_VEC_AVX2, VE_T2, cbits, &consts, fixups, &n_fx);
                sreg = VE_T2;
            } else {
                sreg = VE_T2;                                // previous op's result
            }
            int dreg = (k + 1 < plan->esc_preamble_n) ? VE_T2 : VE_C;
            double iv = (double)plan->esc_preamble[k].imm;    // the immediate
            uint64_t ibits; memcpy(&ibits, &iv, 8);
            vec_splat_const(cb, JIT_VEC_AVX2, VE_M1, ibits, &consts, fixups, &n_fx);
            uint8_t aop = (plan->esc_preamble[k].op == OP_ADD_IMM) ? 0x58 :
                          (plan->esc_preamble[k].op == OP_SUB_IMM) ? 0x5C :
                          (plan->esc_preamble[k].op == OP_MUL_IMM) ? 0x59 : 0x5E;
            vex_pd_rrr(cb, aop, dreg, sreg, VE_M1, 0x01);    // dst = src op imm
        }
    }

    // fast lockstep variant
    int32_t esc_max_i = (int32_t)max_v;
    bool esc_fast_lock = (max_v == (double)esc_max_i && esc_max_i >= 1);

    // state init: x = y = 0; the escape latch starts clear (all lanes)
    emit_u8(cb, 0xC4);                                        // vpxor vx, vx, vx
    emit_u8(cb, (uint8_t)((((VE_X >> 3) ^ 1) << 7) | (1 << 6) |
                          (((VE_X >> 3) ^ 1) << 5) | 0x01));
    emit_u8(cb, (uint8_t)(((~VE_X & 0xF) << 3) | (1 << 2) | 0x01));
    emit_u8(cb, 0xEF);
    emit_u8(cb, 0xC0 | ((VE_X & 7) << 3) | (VE_X & 7));
    vec_mov(cb, JIT_VEC_AVX2, VE_Y, VE_X);                     // vy = 0
    vec_mov(cb, JIT_VEC_AVX2, VE_M2, VE_X);                    // latch = 0
    if (!esc_fast_lock)
        vec_mov(cb, JIT_VEC_AVX2, VE_IT, VE_X);                // vit = 0 (slow path only)

    uint8_t esc_pred = plan->esc_radius_lte ? 6 : 5;           // escaped-now predicate
    size_t lock_done_patch;
    if (esc_fast_lock) {
        emit_u8(cb, 0x45); emit_u8(cb, 0x31); emit_u8(cb, 0xE4);  // xor r12d, r12d (n)
    }
    size_t lock_top = cb->len;
    if (esc_fast_lock) {
        // lock_top:
        vex_pd_rrr(cb, 0x59, VE_T2, VE_Y, VE_Y, 0x01);         // t2 = y*y
        vex_pd_rrr(cb, 0x59, VE_T1, VE_X, VE_X, 0x01);         // t1 = x*x
        vex_pd_rrr(cb, 0x58, VE_T3, VE_T1, VE_T2, 0x01);       // r2 = t1 + t2
        vex_cmppd(cb, VE_T3, VE_T3, VE_R, esc_pred);            // t3 = escaped now
        vex_pd_rrr(cb, 0x56, VE_M2, VE_M2, VE_T3, 0x01);       // latch |= escnow
        vex_pd_rrr(cb, 0x59, VE_T3, VE_X, VE_ROT, 0x01);       // k = rot * x (old x)
        vex_pd_rrr(cb, 0x5C, VE_X, VE_T1, VE_T2, 0x01);        // x = t1 - t2
        vex_pd_rrr(cb, 0x58, VE_X, VE_X, VE_C, 0x01);          // x += c
        vex_pd_rrr(cb, 0x59, VE_T2, VE_T3, VE_Y, 0x01);        // ny = k * y (old y)
        vex_pd_rrr(cb, 0x58, VE_Y, VE_T2, VE_Y0, 0x01);        // y = ny + y0
        vex_movmskpd(cb, VE_M2);                               // eax = latch bits
        emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x0F);  // cmp eax, 0xF
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                  // je lock_done (all escaped)
        lock_done_patch = cb->len;
        emit_i32(cb, 0);
        emit_u8(cb, 0x41); emit_u8(cb, 0xFF); emit_u8(cb, 0xC4);  // inc r12d
        emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xFC);  // cmp r12d, imm32
        emit_i32(cb, esc_max_i);
        emit_u8(cb, 0x0F); emit_u8(cb, 0x82);                  // jb lock_top
        {
            int32_t rel = (int32_t)lock_top - (int32_t)(cb->len + 4);
            emit_i32(cb, rel);
        }
        {
            size_t lock_done = cb->len;
            int32_t rel = (int32_t)lock_done - (int32_t)(lock_done_patch + 4);
            memcpy(cb->buf + lock_done_patch, &rel, 4);
        }
        // in-set lanes = not latched: eax still holds the latch movmsk bits
        emit_u8(cb, 0x83); emit_u8(cb, 0xF0); emit_u8(cb, 0x0F);  // xor eax, 0xF
        emit_u8(cb, 0xF3); emit_u8(cb, 0x0F); emit_u8(cb, 0xB8);  // popcnt eax, eax
        emit_u8(cb, 0xC0);
        esc_cvtsi2sd(cb, VE_T1, X86_RAX);                      // t1 = (double)hits
        vec_op_sd(cb, JIT_VEC_AVX2, 0x58, VE_CNT, VE_T1);      // addsd cnt, hits
    } else {
        // lockstep escape loop (blend-free, bit-exact), per-lane counters
        vex_pd_rrr(cb, 0x59, VE_T2, VE_Y, VE_Y, 0x01);         // t2 = y*y
        vex_pd_rrr(cb, 0x59, VE_T1, VE_X, VE_X, 0x01);         // t1 = x*x
        vex_pd_rrr(cb, 0x58, VE_T3, VE_T1, VE_T2, 0x01);       // r2 = t1 + t2
        {
            uint8_t rad_pred = plan->esc_radius_lte ? 2 : 1;   // inside: r2 cmp R2
            vex_cmppd(cb, VE_M1, VE_T3, VE_R, rad_pred);
            vex_cmppd(cb, VE_T3, VE_T3, VE_R, esc_pred);       // escaped now
        }
        vex_pd_rrr(cb, 0x56, VE_M2, VE_M2, VE_T3, 0x01);       // latch |= escnow
        vex_cmppd(cb, VE_T3, VE_IT, VE_MAX, 1);                // under = it < max
        vex_pd_rrr(cb, 0x54, VE_M1, VE_M1, VE_T3, 0x01);       // act = inside & under
        vex_pd_rrr(cb, 0x55, VE_M1, VE_M2, VE_M1, 0x01);       // act = ~latch & act
        vex_pd_rrr(cb, 0x54, VE_T3, VE_M1, VE_ONE, 0x01);      // one = act & 1.0
        vex_pd_rrr(cb, 0x58, VE_IT, VE_IT, VE_T3, 0x01);       // it += one
        vex_pd_rrr(cb, 0x59, VE_T3, VE_X, VE_ROT, 0x01);       // k = rot * x (old x)
        vex_pd_rrr(cb, 0x5C, VE_X, VE_T1, VE_T2, 0x01);        // x = t1 - t2
        vex_pd_rrr(cb, 0x58, VE_X, VE_X, VE_C, 0x01);          // x += c
        vex_pd_rrr(cb, 0x59, VE_T2, VE_T3, VE_Y, 0x01);        // ny = k * y (old y)
        vex_pd_rrr(cb, 0x58, VE_Y, VE_T2, VE_Y0, 0x01);        // y = ny + y0
        vex_movmskpd(cb, VE_M1);                               // eax = active bits
        emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                  // test eax, eax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                  // jz lock_done
        lock_done_patch = cb->len;
        emit_i32(cb, 0);
        emit_u8(cb, 0xE9);                                    // jmp lock_top
        {
            int32_t rel = (int32_t)lock_top - (int32_t)(cb->len + 4);
            emit_i32(cb, rel);
        }
        {
            size_t lock_done = cb->len;
            int32_t rel = (int32_t)lock_done - (int32_t)(lock_done_patch + 4);
            memcpy(cb->buf + lock_done_patch, &rel, 4);
        }

        // count lanes whose iteration count reached max (never escaped)
        vex_cmppd(cb, VE_M1, VE_IT, VE_MAX, 0);                // m1 = (it == max)
        vex_movmskpd(cb, VE_M1);                               // eax = lane bits
        emit_u8(cb, 0xF3); emit_u8(cb, 0x0F); emit_u8(cb, 0xB8);  // popcnt eax, eax
        emit_u8(cb, 0xC0);                                     // (f3 0f b8 c0)
        esc_cvtsi2sd(cb, VE_T1, X86_RAX);                      // t1 = (double)hits
        vec_op_sd(cb, JIT_VEC_AVX2, 0x58, VE_CNT, VE_T1);      // addsd cnt, hits
    }

    // advance: iter += 4; trip -= 4
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC7);
    emit_u8(cb, 4);                                            // add r15, 4
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
    emit_u8(cb, 4);                                            // sub r14, 4
    emit_u8(cb, 0xE9);                                         // jmp loop_top
    {
        int32_t rel = (int32_t)loop_top - (int32_t)(cb->len + 4);
        emit_i32(cb, rel);
    }

    // chunks done: fewer than 4 remain
    size_t slow_exit = cb->len;
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);   // test r14d, r14d
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                      // jnz real_bail
    size_t exhausted_patch = cb->len;
    emit_i32(cb, 0);
    // exhausted: var = iter + 1 = end + 1; publish the counter; return 0.0
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = final
    vec_store_reg(cb, abi, VE_CNT, plan->esc_count_slot);      // regs[count] = total
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    vex_zero_upper(cb);
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)
    emit_leave_ret(cb, abi, base_frame);
    size_t real_bail = cb->len;
    // bail: var = iter + 1 (resume point); publish the partial counter; 1.0
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = resume
    vec_store_reg(cb, abi, VE_CNT, plan->esc_count_slot);      // regs[count] partial
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    vex_zero_upper(cb);
    size_t one_at = x86_emit_vmovsd_load_rip(cb, 0);              // vmovsd xmm0, [rip+d32]
    if (n_fx < VEC_MAX_FIXUPS)
        fixups[n_fx++] = (VecRipFixup){ one_at, one_bits, -1 };    // 1.0 = bail marker
    emit_leave_ret(cb, abi, base_frame);

    // patch pending branches
    {
        int32_t rel;
        rel = (int32_t)slow_exit - (int32_t)(gate_patch + 4);
        memcpy(cb->buf + gate_patch, &rel, 4);                 // n < n_min -> scalar
        rel = (int32_t)slow_exit - (int32_t)(chunks_done_patch + 4);
        memcpy(cb->buf + chunks_done_patch, &rel, 4);          // r14 < 4 -> scalar
        rel = (int32_t)real_bail - (int32_t)(exhausted_patch + 4);
        memcpy(cb->buf + exhausted_patch, &rel, 4);            // remainder -> bail
    }

    vec_flush_consts(cb, &consts, fixups, n_fx);

    info->vec_dst_tbl = -1;                                    // no store target
    *out_fn = (void*)(cb->buf + mark);
    return true;
}