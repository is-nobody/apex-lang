// source/jit/x86-64/strict/vector/x86_64_vec_jam_build.c
// Jam-build (row construction) kernel emitter
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

// jam-build kernel: the construction-phase analog of jam-reduce
enum {
    JB_SAVE_R13 = 0,       // callee-saved register homes
    JB_SAVE_R14,
    JB_SAVE_R15,
    JB_SAVE_R12,
    JB_SAVE_RBX,
    JB_KFIRST0,            // 0-based inner start
    JB_KTRIP0,             // inner trip count, clamped >= 0
    JB_KEND0,              // 0-based inner exclusive end (fill bound)
    JB_FRAME,              // incoming frame pointer across calls
    JB_ROW,                // current row Table*
    JB_SLOTS,
};

// vmovupd [base + idx*8], ymm — 256-bit unaligned store, scale 8
static void jb_vmovupd_store_idx8(CodeBuf* b, int src, int base, int idx) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) | (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x11);
    emit_u8(b, 0x04 | ((src & 7) << 3));                    // modrm: rm=SIB
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
}

// vmaskmovpd [base + idx*8], ymm, ymmask — masked store, scale 8
static void jb_vmaskmovpd_store_idx8(CodeBuf* b, int src, int mask, int base,
                                     int idx) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) | (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x02));  // m-mmmm: 0F38
    emit_u8(b, (uint8_t)(((~mask & 0xF) << 3) | (1 << 2) | 0x01)); // vvvv=mask
    emit_u8(b, 0x2F);
    emit_u8(b, 0x04 | ((src & 7) << 3));
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
}

// maps a jam-build node to its j-scalar home register, -1 when trivial
static int jb_home_of(const JitVecPlan* plan, int node) {
    for (int q = 0; q < plan->jb_n_jnodes; q++)
        if (plan->jb_jnode[q] == node) return q;
    return -1;
}

// materializes one operand value
static int jb_emit_operand(CodeBuf* cb, const JitVecPlan* plan,
                           const X86_64Abi* abi, int node, int tmp) {
    int home = jb_home_of(plan, node);
    if (home >= 0) return home;                              // j-scalar home
    const JitVecNode* n = &plan->nodes[node];
    if (n->constant) {                                       // splat a literal
        uint64_t bits;
        double v = n->const_value;
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        x86_emit_vmovq_xmm_gpr(cb, tmp, X86_RAX);              // VEX: no stall
        return tmp;
    }
    if (n->jb_is_j) {                                        // outer counter
        emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x47);
        emit_u8(cb, 0x01);                                    // lea rax, [r15+1]
        esc_cvtsi2sd(cb, tmp, X86_RAX);
        return tmp;
    }
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, tmp, n->slot * 8);  // live-in
    return tmp;
}

// emits one jam-build kernel; avx2 only
bool emit_jam_build_shape(const X86_64Abi* abi, JITContext* ctx,
                                 CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan,
                                 bool avx, void** out_fn) {
    if (!avx) return false;                                  // avx2 kernel only
    if (cb->len + 20480 > cb->cap)
        JIT_FATAL("code buffer too small for jam-build loop at pc=%d", info->entry_pc);

    // literal bounds must be whole numbers in range at compile time
    if (plan->jb_k_first_const &&
        (!(plan->jb_k_first_value == (double)(long long)plan->jb_k_first_value) ||
         plan->jb_k_first_value < 1.0 || plan->jb_k_first_value > 2147483647.0))
        return false;
    if (plan->jb_k_last_const &&
        (!(plan->jb_k_last_value == (double)(long long)plan->jb_k_last_value) ||
         plan->jb_k_last_value < -2147483647.0 ||
         plan->jb_k_last_value > 2147483647.0))
        return false;
    if (plan->jb_j_end_const &&
        (!(plan->jb_j_end_value == (double)(long long)plan->jb_j_end_value) ||
         plan->jb_j_end_value < -2147483647.0 ||
         plan->jb_j_end_value > 2147483647.0))
        return false;

    int base_frame = align16(8 * JB_SLOTS);
    int frame_size = align16(base_frame + abi->frame_extra);

    VecConsts consts = { 0 };
    Jr jr;
    jr.cb = cb;
    jr.nb = 0;
    jr.n_early = 0;
    jr.n_fx = 0;
    jr.consts = &consts;
    size_t mark = cb->len;                                     // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(JB_SAVE_R13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(JB_SAVE_R14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(JB_SAVE_R15));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(JB_SAVE_R12));
    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(JB_SAVE_RBX));
    x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(JB_FRAME));

    // outer bounds: r15 = j_start0, r12 = j_end0
    {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R15, 0);
        esc_cvtsi2sd(cb, 1, X86_R15);
        x86_emit_vucomisd_rr(cb, 1, 0);
        early_bail(&jr, jr_jcc(cb, 0x85));                    // jne: not whole
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFF); // cmp r15, 1
        emit_u8(cb, 0x01);
        early_bail(&jr, jr_jcc(cb, 0x8C));                    // jl
        emit_u8(cb, 0x49); emit_u8(cb, 0x81);
        emit_u8(cb, 0xFF); emit_u32(cb, 0x7FFFFFFFU);         // cmp r15, 0x7FFFFFFF
        early_bail(&jr, jr_jcc(cb, 0x8F));                    // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCF); // dec r15 (0-based)
    }
    if (plan->jb_j_end_const) {
        uint64_t bits;
        double v = plan->jb_j_end_value;                      // validated whole
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        x86_emit_vmovq_xmm_gpr(cb, 0, X86_RAX);                // VEX: no transition
        x86_emit_cvttsd2si_gpr64(cb, X86_R12, 0);
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jb_j_end_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R12, 0);
        esc_cvtsi2sd(cb, 1, X86_R12);
        x86_emit_vucomisd_rr(cb, 1, 0);
        jr_bail(&jr, jr_jcc(cb, 0x85));                      // jne: not whole
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFC);
    emit_u32(cb, 0x7FFFFFFFU);                                // cmp r12, 0x7FFFFFFF
    jr_bail(&jr, jr_jcc(cb, 0x8F));                          // jg
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCC);  // dec r12 (0-based incl.)

    // trip_j = j_end0 - j_start0 + 1; empty trips leave now
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x44);
    emit_u8(cb, 0x24); emit_u8(cb, 0x01);                     // lea rax,[r12+1] (SIB)
    emit_u8(cb, 0x49); emit_u8(cb, 0x2B); emit_u8(cb, 0xC7);   // sub rax, r15
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test rax, rax
    size_t empty_at = jr_jcc(cb, 0x8E);                       // jle → empty done

    // inner bounds: kfirst0 / ktrip0 / kend0
    if (plan->jb_k_first_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC2);
        emit_i32(cb, (int32_t)(long long)plan->jb_k_first_value); // mov r10, imm
    } else {
        jr_load_whole_slot(&jr, cb, abi->frame_reg, plan->jb_k_first_slot,
                           X86_R10, false);
    }
    if (plan->jb_k_last_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC3);
        emit_i32(cb, (int32_t)(long long)plan->jb_k_last_value); // mov r11, imm
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jb_k_last_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R11, 0);
        esc_cvtsi2sd(cb, 1, X86_R11);
        x86_emit_vucomisd_rr(cb, 1, 0);
        jr_bail(&jr, jr_jcc(cb, 0x85));                      // jne: not whole
        emit_u8(cb, 0x49); emit_u8(cb, 0x81);
        emit_u8(cb, 0xFB); emit_u32(cb, 0x7FFFFFFFU);        // cmp r11, 0x7FFFFFFF
        jr_bail(&jr, jr_jcc(cb, 0x8F));                      // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0x81);
        emit_u8(cb, 0xFB); emit_u32(cb, 0x80000001U);        // cmp r11, -2147483647
        jr_bail(&jr, jr_jcc(cb, 0x8C));                      // jl
    }
    // rax = k_last - k_first + 1 clamped >= 0; rcx = kend0 (exclusive)
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x43); emit_u8(cb, 0x01);
    emit_u8(cb, 0x49); emit_u8(cb, 0x2B); emit_u8(cb, 0xC2);  // lea rax,[r11+1]; sub rax,r10
    emit_u8(cb, 0x31); emit_u8(cb, 0xC9);                     // xor ecx, ecx
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test rax, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xC1);
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCA);  // cmovl rax, rcx; dec r10
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x0C); emit_u8(cb, 0x02);
    // lea rcx,[r10+rax]; mov [KFIRST0], r10; [KTRIP0], rax; [KEND0], rcx
    x86_emit_store_r64_rbp(cb, X86_R10, x86_slot_disp(JB_KFIRST0));
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(JB_KTRIP0));
    x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(JB_KEND0));

    // resolve the base: frame slot, then invariant-keyed hops
    if (plan->jb_n_hops > 0) {
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, plan->jb_hop[0].tbl * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1); // mov rcx, rax
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                          // jne: not a table
        jr_untag_rax(&jr, cb);                                   // rax = Table*
        for (int h = 0; h < plan->jb_n_hops; h++) {
            // whole 1-based key in [1, 2^31-1] -> r11 (0-based via dec)
            x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jb_hop[h].key * 8);
            x86_emit_cvttsd2si_gpr64(cb, X86_R11, 0);
            esc_cvtsi2sd(cb, 1, X86_R11);
            x86_emit_vucomisd_rr(cb, 1, 0);
            jr_bail(&jr, jr_jcc(cb, 0x85));                  // jne: not whole
            emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFB); emit_u8(cb, 0x01);
            jr_bail(&jr, jr_jcc(cb, 0x8C));                  // jl: key < 1
            emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
            emit_u32(cb, 0x7FFFFFFFU);
            jr_bail(&jr, jr_jcc(cb, 0x8F));                  // jg: key huge
            emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCB); // dec r11
            emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58); emit_u8(cb, 0x24);
            jr_bail(&jr, jr_jcc(cb, 0x83));                  // jae: > count
            emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
            emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
            jr_bail(&jr, jr_jcc(cb, 0x84));                  // jz: null part
            jr_load_r64_idx8(cb, X86_RDX, X86_RCX, X86_R11); // rdx = row Value
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
            emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
            jr_bail(&jr, jr_jcc(cb, 0x85));                  // jne: row not table
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD0); // mov rax, rdx
            jr_untag_rax(&jr, cb);                             // rax = row Table*
        }
    } else {
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, plan->jb_base_slot * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1); // mov rcx, rax
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                      // jne: not a table
        jr_untag_rax(&jr, cb);                                 // rax = Table*
    }
    // a hash part could shadow the counter keys of the creation store
    emit_u8(cb, 0x83); emit_u8(cb, 0x78); emit_u8(cb, 0x14); emit_u8(cb, 0x00);
    jr_bail(&jr, jr_jcc(cb, 0x85));                          // jne: hash entries
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC3); // mov rbx, rax (base)

    // grow the base once per entry: prepare(base, j_start0, j_end0+1)
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xDF);  // mov rdi, rbx
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xFE);  // mov rsi, r15
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x54);
    emit_u8(cb, 0x24); emit_u8(cb, 0x01);                     // lea rdx,[r12+1] (SIB)
    emit_u8(cb, 0xB9); emit_i32(cb, 1);                        // mov ecx, owns
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_vec_row_store_prepare);
    emit_u8(cb, 0x84); emit_u8(cb, 0xC0);                      // test al, al
    jr_bail(&jr, jr_jcc(cb, 0x84));                          // jz: prepare declined

    // stage the lane-offset blob and the three tail masks
    int lane_blob = -1, mask_blob[3] = { -1, -1, -1 };
    if (consts.raw_count + 4 > VEC_MAX_CONSTS) return false;   // pool exhausted
    {
        double lanes[4] = { 0.0, 1.0, 2.0, 3.0 };
        memcpy(consts.raw[consts.raw_count], lanes, 32);
        lane_blob = consts.raw_count++;
        uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
        for (int m = 0; m < 3; m++) {
            for (int k = 0; k < 4; k++)
                consts.raw[consts.raw_count][k] = (k <= m) ? ones : 0ULL;
            mask_blob[m] = consts.raw_count++;
        }
    }

    // the j loop: create the row, evaluate the dag, fill, sync
    size_t j_top = cb->len;
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xDF);  // mov rdi, rbx
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xFE);  // mov rsi, r15
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(JB_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(JB_KEND0));
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_vec_jam_build_row);
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test rax, rax
    jr_bail(&jr, jr_jcc(cb, 0x84));                          // jz: helper declined
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(JB_ROW));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JB_KTRIP0));
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);  // test r14d, r14d
    size_t k_empty_at = jr_jcc(cb, 0x84);                     // jz → j_advance

    // per-j scalar dag into xmm homes
    x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(JB_FRAME));
    for (int q = 0; q < plan->jb_n_jnodes; q++) {
        const JitVecNode* nd = &plan->nodes[plan->jb_jnode[q]];
        int home = q;                                          // xmm q
        int lreg = jb_emit_operand(cb, plan, abi, nd->lhs, 6);
        int rreg = -1;
        int itmp = (lreg == 6) ? 7 : 6;                        // free materializer
        switch (nd->op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: {
                rreg = jb_emit_operand(cb, plan, abi, nd->rhs, itmp);
                uint8_t op = nd->op == OP_ADD ? 0x58 : nd->op == OP_SUB ? 0x5C :
                            nd->op == OP_MUL ? 0x59 : 0x5E;
                vex_sd_rrr(cb, op, home, lreg, rreg);
                break;
            }
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM: {
                uint64_t bits;
                double v = (double)nd->imm;                     // fused immediate
                memcpy(&bits, &v, 8);
                x86_emit_movabs_rax(cb, bits);
                x86_emit_vmovq_xmm_gpr(cb, itmp, X86_RAX);
                uint8_t op = nd->op == OP_ADD_IMM ? 0x58 : nd->op == OP_SUB_IMM ? 0x5C :
                            nd->op == OP_MUL_IMM ? 0x59 : 0x5E;
                vex_sd_rrr(cb, op, home, lreg, itmp);
                break;
            }
            case OP_NEG: {                                      // 0 - x
                emit_u8(cb, 0xC5); emit_u8(cb, 0x41); emit_u8(cb, 0x57);
                emit_u8(cb, 0xFF);                              // vxorpd xmm7
                vex_sd_rrr(cb, 0x5C, home, 7, lreg);
                break;
            }
            default:
                return false;                                  // unreachable
        }
    }

    // the fill value: ymm8 = per-j scalar splat (forms 0 and 2)
    if (plan->jb_val_form != 1) {
        int r = jb_emit_operand(cb, plan, abi, plan->jb_inv_node, 6);
        vex_broadcast_sd_reg(cb, 8, r);                        // ymm8 = splat
    }

    // k chunk loop: r13 = 0-based chunk start, r14 = iterations remaining
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JB_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(JB_ROW));
    emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
    // mov rcx, [rax+0x18]: rcx = row->array_part (the fill store base)
    size_t k_top = cb->len;
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFE); emit_u8(cb, 0x04);
    size_t to_tail = jr_jcc(cb, 0x8C);                        // jl → tail
    // ymm9 = [k, k+1, k+2, k+3] lanes in exact scalar order
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x45); emit_u8(cb, 0x01);
    esc_cvtsi2sd(cb, 9, X86_RAX);                              // lea rax,[r13+1]
    vex_broadcast_sd_reg(cb, 9, 9);
    {
        size_t at = jr_vmovapd_rip(cb, 10);                    // lane offset blob
        if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
            jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, lane_blob };
    }
    vex_pd_rrr(cb, 0x58, 9, 9, 10, 0x01);                      // + [0,1,2,3]
    switch (plan->jb_val_form) {
        case 0: vec_mov(cb, JIT_VEC_AVX2, 0, 8); break;        // splat value
        case 1: vec_mov(cb, JIT_VEC_AVX2, 0, 9); break;        // k only
        default: {                                             // combine(j, k)
            uint8_t op = plan->nodes[plan->jb_knode].op == OP_ADD ? 0x58 :
                         plan->nodes[plan->jb_knode].op == OP_SUB ? 0x5C :
                         plan->nodes[plan->jb_knode].op == OP_DIV ? 0x5E : 0x59;
            if (plan->jb_k_on_lhs)
                vex_pd_rrr(cb, op, 0, 9, 8, 0x01);             // k op inv
            else
                vex_pd_rrr(cb, op, 0, 8, 9, 0x01);             // inv op k
            break;
        }
    }
    jb_vmovupd_store_idx8(cb, 0, X86_RCX, X86_R13);            // [part + k0*8]
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC5); emit_u8(cb, 0x04);
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xEE); emit_u8(cb, 0x04);
    {
        emit_u8(cb, 0xE9);                                     // jmp k_top
        emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
    }
    // masked tail: the final 1..3 lanes
    size_t k_tail = cb->len;
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);  // test r14d
    size_t k_done_at = jr_jcc(cb, 0x84);                      // jz → k done
    {
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFE); emit_u8(cb, 0x01);
        size_t m1 = jr_jcc(cb, 0x84);                          // r14 == 1
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFE); emit_u8(cb, 0x02);
        size_t m2 = jr_jcc(cb, 0x84);                          // r14 == 2
        {
            size_t at = jr_vmovapd_rip(cb, 15);                // 3 lanes
            if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, mask_blob[2] };
        }
        size_t mdone = jr_jmp(cb);
        jr_patch(cb, m2, cb->len);
        {
            size_t at = jr_vmovapd_rip(cb, 15);                // 2 lanes
            if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, mask_blob[1] };
        }
        size_t mdone2 = jr_jmp(cb);
        jr_patch(cb, m1, cb->len);
        {
            size_t at = jr_vmovapd_rip(cb, 15);                // 1 lane
            if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, mask_blob[0] };
        }
        jr_patch(cb, mdone, cb->len);
        jr_patch(cb, mdone2, cb->len);
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x45); emit_u8(cb, 0x01);
    esc_cvtsi2sd(cb, 9, X86_RAX);                              // lanes
    vex_broadcast_sd_reg(cb, 9, 9);
    {
        size_t at = jr_vmovapd_rip(cb, 10);
        if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
            jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, lane_blob };
    }
    vex_pd_rrr(cb, 0x58, 9, 9, 10, 0x01);
    switch (plan->jb_val_form) {
        case 0: vec_mov(cb, JIT_VEC_AVX2, 0, 8); break;
        case 1: vec_mov(cb, JIT_VEC_AVX2, 0, 9); break;
        default: {
            uint8_t op = plan->nodes[plan->jb_knode].op == OP_ADD ? 0x58 :
                         plan->nodes[plan->jb_knode].op == OP_SUB ? 0x5C :
                         plan->nodes[plan->jb_knode].op == OP_DIV ? 0x5E : 0x59;
            if (plan->jb_k_on_lhs)
                vex_pd_rrr(cb, op, 0, 9, 8, 0x01);
            else
                vex_pd_rrr(cb, op, 0, 8, 9, 0x01);
            break;
        }
    }
    jb_vmaskmovpd_store_idx8(cb, 0, 15, X86_RCX, X86_R13);     // masked store
    size_t k_done_lbl = cb->len;
    jr_patch(cb, k_done_at, k_done_lbl);
    // row->array_count = kend0: the window is fully written
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(JB_ROW));
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(JB_KEND0));
    emit_u8(cb, 0x89); emit_u8(cb, 0x50); emit_u8(cb, 0x24);   // mov [rax+36], edx

    size_t j_advance = cb->len;
    jr_patch(cb, k_empty_at, j_advance);
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC7);  // inc r15
    emit_u8(cb, 0x4D); emit_u8(cb, 0x39); emit_u8(cb, 0xE7);  // cmp r15, r12
    {
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8E);                 // jle j_top
        emit_i32(cb, (int32_t)j_top - (int32_t)(cb->len + 4));
    }

    // completion: publish the counters
    x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(JB_FRAME));
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x44);
    emit_u8(cb, 0x24); emit_u8(cb, 0x01);                     // lea rax,[r12+1] (SIB)
    esc_cvtsi2sd(cb, 0, X86_RAX);                              // j_end (1-based)
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
    // regs[k] = k_first0 + max(trip, 1): the last k the scalar body saw
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(JB_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(JB_KTRIP0));
    emit_u8(cb, 0xBA); emit_u32(cb, 1);                       // mov edx, 1
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xF9); emit_u8(cb, 0x01);
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xCA);
    emit_u8(cb, 0x48); emit_u8(cb, 0x01); emit_u8(cb, 0xC8);  // add rax, rcx
    esc_cvtsi2sd(cb, 0, X86_RAX);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, plan->jb_inner_var * 8);
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)

    // shared restore; the caller reads the double return from xmm0
    size_t restore_lbl = cb->len;
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(JB_SAVE_RBX));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(JB_SAVE_R12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JB_SAVE_R13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JB_SAVE_R14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(JB_SAVE_R15));
    vex_zero_upper(cb);
    emit_leave_ret(cb, abi, base_frame);

    // empty-trip completion: nothing observable happened; return 0.0
    size_t empty_stub = cb->len;
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)
    {
        emit_u8(cb, 0xE9);
        emit_i32(cb, (int32_t)restore_lbl - (int32_t)(cb->len + 4));
    }

    // resume bail: regs[j] = first uncommitted outer iteration (1-based)
    size_t bail_lbl = cb->len;
    x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(JB_FRAME));
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x47); emit_u8(cb, 0x01);
    esc_cvtsi2sd(cb, 0, X86_RAX);                              // lea rax, [r15+1]
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
    {
        size_t at = jr_movsd_rip(cb, 0);                        // xmm0 = 1.0
        if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0]))) {
            uint64_t one = 0x3FF0000000000000ULL;
            jr.fx[jr.n_fx++] = (VecRipFixup){ at, one, -1 };
            vec_stage_const(&consts, one);
        }
        emit_u8(cb, 0xE9);
        emit_i32(cb, (int32_t)restore_lbl - (int32_t)(cb->len + 4));
    }

    // raw bail: kernel state never settled, leave the frame untouched
    size_t raw_bail_lbl = cb->len;
    {
        size_t at = jr_movsd_rip(cb, 0);                        // xmm0 = 1.0
        if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0]))) {
            uint64_t one = 0x3FF0000000000000ULL;
            jr.fx[jr.n_fx++] = (VecRipFixup){ at, one, -1 };
            vec_stage_const(&consts, one);
        }
        emit_u8(cb, 0xE9);
        emit_i32(cb, (int32_t)restore_lbl - (int32_t)(cb->len + 4));
    }

    // patch the pending cross-region branches
    jr_patch(cb, empty_at, empty_stub);
    jr_patch(cb, to_tail, k_tail);
    for (int i = 0; i < jr.nb; i++)
        jr_patch(cb, jr.bails[i], bail_lbl);
    for (int i = 0; i < jr.n_early; i++)                        // pre-settlement
        jr_patch(cb, jr.early[i], raw_bail_lbl);                // failures

    vec_flush_consts(cb, &consts, jr.fx, jr.n_fx);

    info->vec_dst_tbl = -1;
    info->vec_store_grows = true;                              // base prepare
    info->vec_src_n = 0;                                        // dispatcher guards
    if (plan->jb_n_hops > 0) {
        info->vec_src_tbl[info->vec_src_n++] = plan->jb_hop[0].tbl;
    } else if (plan->jb_base_slot >= 0) {
        info->vec_src_tbl[info->vec_src_n++] = plan->jb_base_slot;
    }

    *out_fn = (void*)(cb->buf + mark);
    return true;
}