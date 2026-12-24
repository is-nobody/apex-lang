// source/jit/x86-64/strict/vector/x86_64_vec_nest_reduce.c
// Nest-reduce (row walk) kernel emitter
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

static void nest_vmovupd_idx8(CodeBuf* b, int dst, int base, int idx) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x10);
    emit_u8(b, 0x04 | ((dst & 7) << 3));                  // modrm: rm=SIB
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
}

// vmovupd dst, [base + idx*8 + disp32] — as above, with a byte displacement
static void nest_vmovupd_idx8_d32(CodeBuf* b, int dst, int base, int idx,
                                 int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x10);                                     // vmovupd opcode
    emit_u8(b, 0x80 | ((dst & 7) << 3) | 0x04);           // mod=10, reg, rm=SIB
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
    emit_i32(b, disp);
}

// nest-reduce kernel register map; avx2 only
enum {
    NR_JIDX  = X86_R15,     // 0-based outer index (j) of the current row
    NR_KTRIP = X86_R14,     // inner iterations remaining
    NR_KIDX  = X86_R13,     // 0-based inner index of the current chunk
    NR_JREM  = X86_R9,      // outer iterations remaining
    NR_KBOUND = X86_R10,    // 0-based exclusive inner end (count needed)
};
#define NR_ACC      0       // ymm: inner vector accumulator (first of the pair)
#define NR_LOAD     1       // ymm: the row[k] load
#define NR_S        11      // xmm: the carried scalar accumulator
#define NR_TAIL     14      // xmm: scalar k-tail partial
#define NR_ABS      8       // ymm: |x| mask splat
#define NR_MAX      9       // ymm: term bound splat (trip budget or 2^53-1)
#define NR_P52      10      // ymm: +2^52 splat
#define NR_N52      12      // ymm: -2^52 splat
#define NR_BOUND    13      // ymm: 2^50-1 lane bound splat (dynamic trips only)
#define NR_H0       6       // ymm: first hoisted splat home
#define NR_H1       7       // ymm: second hoisted splat home
#define NR_LOAD2    4       // ymm: second raw load, grouped dual-chunk loop only
#define NR_ACC1     5       // ymm: second accumulator, grouped dual-chunk loop only

// grouped fast path: the row parts for four j-iterations ride in these gprs,
#define NRG_P0      X86_RCX
#define NRG_P1      X86_RDX
#define NRG_P2      X86_RBX
#define NRG_P3      X86_R12

// emits the complete nest-reduce variant
bool emit_nest_reduce_shape(const X86_64Abi* abi, JITContext* ctx,
                                   CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan,
                                   bool avx, void** out_fn) {
    if (!avx) return false;                                  // avx2 kernel only
    (void)ctx;
    if (cb->len + 20480 > cb->cap)
        JIT_FATAL("code buffer too small for nest loop at pc=%d", info->entry_pc);

    // dag budget: the load plus at most four varying ops, two hoisted splats
    int var_reg[JIT_VEC_MAX_NODES];
    int home_reg[JIT_VEC_MAX_NODES];
    int n_hoist = 0, next_var = 2;
    for (int i = 0; i < plan->n_nodes; i++) {
        var_reg[i] = -1;
        home_reg[i] = -1;
        JitVecNode* n = &plan->nodes[i];
        if (n->is_load) { var_reg[i] = NR_LOAD; continue; }
        if (n->is_livein || n->constant) {                   // hoisted splat
            if (n_hoist >= 2) return false;                  // too wide
            home_reg[i] = NR_H0 + n_hoist++;
            continue;
        }
        if (next_var > 5) return false;                      // too many temps
        var_reg[i] = next_var++;
    }
    if (plan->jam_term_node < 0 || plan->jam_term_node >= plan->n_nodes)
        return false;
    int term = plan->nodes[plan->jam_term_node].is_livein ||
               plan->nodes[plan->jam_term_node].constant
        ? home_reg[plan->jam_term_node] : var_reg[plan->jam_term_node];
    if (term < 0) return false;                              // unresolvable term

    // frame slots: saves, inner bounds, lane part, post keys
    enum { NS_SAVE_R13 = 0, NS_SAVE_R14, NS_SAVE_R15, NS_SAVE_RBX, NS_SAVE_R12,
           NS_KFIRST0, NS_KTRIP0, NS_LANE_PART, NS_POST0 };
    int total_slots = NS_POST0 + plan->nr_lane_post_n;
    int base_frame = align16(8 * total_slots);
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
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(NS_SAVE_R13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(NS_SAVE_R14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(NS_SAVE_R15));
    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(NS_SAVE_RBX));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(NS_SAVE_R12));

    // the carried accumulator rides in xmm11 from the very start
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, NR_S, plan->jam_acc_slot * 8);

    // outer bounds: r15 = j_start0, r9 = j_end0 (whole numbers)
    {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
        x86_emit_cvttsd2si_gpr64(cb, NR_JIDX, 0);
        esc_cvtsi2sd(cb, 1, NR_JIDX);
        x86_emit_vucomisd_rr(cb, 1, 0);
        early_bail(&jr, jr_jcc(cb, 0x85));                    // jne: not whole
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFF);
        emit_u8(cb, 0x01);                                     // cmp r15, 1
        early_bail(&jr, jr_jcc(cb, 0x8C));                     // jl
        emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFF);
        emit_u32(cb, 0x7FFFFFFFU);                             // cmp r15, max
        early_bail(&jr, jr_jcc(cb, 0x8F));                     // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCF); // dec (0-based)
    }
    if (plan->jam_j_end_const) {
        uint64_t bits;
        double v = plan->jam_j_end_value;                    // validated whole
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        x86_emit_vmovq_xmm_gpr(cb, 0, X86_RAX);       // VEX: no sse transition
        x86_emit_cvttsd2si_gpr64(cb, NR_JREM, 0);
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jam_j_end_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, NR_JREM, 0);
        esc_cvtsi2sd(cb, 1, NR_JREM);
        x86_emit_vucomisd_rr(cb, 1, 0);
        early_bail(&jr, jr_jcc(cb, 0x85));                    // jne: not whole
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);
    emit_u32(cb, 0x7FFFFFFFU);                                // cmp r9, max
    early_bail(&jr, jr_jcc(cb, 0x8F));                        // jg
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC9);  // dec r9 (0-based)

    // trip_j = j_end0 - j_start0 + 1; empty or tiny trips leave now
    emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x41); emit_u8(cb, 0x01);
    emit_u8(cb, 0x4D); emit_u8(cb, 0x2B); emit_u8(cb, 0xC7); // r8 = r9-r15+1
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test r8d, r8d
    size_t empty_at = jr_jcc(cb, 0x8E);                      // jle -> empty done
    emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF8);
    emit_u32(cb, (uint32_t)plan->n_min);                      // cmp r8d, n_min
    size_t tiny_at = jr_jcc(cb, 0x8C);                       // jl: tiny -> resume

    // the carried accumulator rides in xmm11 for the whole kernel
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, NR_S, plan->jam_acc_slot * 8);

    // inner bounds: kfirst0 / ktrip0 resolved and spilled
    if (plan->jam_k_first_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC2);
        emit_i32(cb, (int32_t)(long long)plan->jam_k_first_value); // mov r10, imm
    } else {
        jr_load_whole_slot(&jr, cb, abi->frame_reg, plan->jam_k_first_slot,
                           X86_R10, true);                   // 0-based
    }
    if (plan->jam_k_last_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC3);
        emit_i32(cb, (int32_t)(long long)plan->jam_k_last_value); // mov r11, imm
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jam_k_last_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R11, 0);
        esc_cvtsi2sd(cb, 1, X86_R11);
        x86_emit_vucomisd_rr(cb, 1, 0);
        early_bail(&jr, jr_jcc(cb, 0x85));                    // jne: not whole
        emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
        emit_u32(cb, 0x7FFFFFFFU);                            // cmp r11, max
        early_bail(&jr, jr_jcc(cb, 0x8F));                    // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
        emit_u32(cb, 0x80000001U);                            // cmp r11, min
        early_bail(&jr, jr_jcc(cb, 0x8C));                    // jl
    }
    // rax = k_last0 - k_first0 + 1 clamped to >= 0; r10 = k_first0
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x43); emit_u8(cb, 0x01);
    emit_u8(cb, 0x49); emit_u8(cb, 0x2B); emit_u8(cb, 0xC2); // sub rax, r10
    emit_u8(cb, 0x31); emit_u8(cb, 0xD2);                    // xor edx, edx
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test rax, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xC2);
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCA);  // dec r10 (0-based)
    x86_emit_store_r64_rbp(cb, X86_R10, x86_slot_disp(NS_KFIRST0));
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(NS_KTRIP0));
    // kbound = k_first0 + ktrip0 (0-based exclusive end): rows must cover it
    emit_u8(cb, 0x49); emit_u8(cb, 0x01); emit_u8(cb, 0xC2); // add r10, rax

    // resolve the invariant prefix fetches in chain order; rax ends holding
    // the final fetched row's Table* (untagged)
    for (int q = 0; q < plan->jam_rowfetch_n; q++) {
        int tbl = plan->jam_rowfetch[q].tbl;
        int key = plan->jam_rowfetch[q].key;
        if (q == 0) {                                        // root from the frame
            x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, tbl * 8);
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
            emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
            early_bail(&jr, jr_jcc(cb, 0x85));                // not a table
            jr_untag_rax(&jr, cb);                             // rax = Table*
        }
        // hop: row = tbl[key] for every fetch, including the first
        jr_load_whole_slot(&jr, cb, abi->frame_reg, key, X86_R11, true);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58);
        emit_u8(cb, 0x24);                                // cmp r11d, [rax+36]
        early_bail(&jr, jr_jcc(cb, 0x83));                // jae: out of range
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        early_bail(&jr, jr_jcc(cb, 0x84));                // jz: null part
        jr_load_r64_idx8(cb, X86_RDX, X86_RCX, X86_R11);  // row Value
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1);
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        early_bail(&jr, jr_jcc(cb, 0x85));                // row not a table
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD0); // rax = value
        jr_untag_rax(&jr, cb);                             // rax = Table*
    }

    // the lane base: the fetched row above, or a live-in table slot
    if (plan->nr_lane_base_live) {
        int slot = plan->nr_lane_base_slot;
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, slot * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        early_bail(&jr, jr_jcc(cb, 0x85));                    // not a table
        jr_untag_rax(&jr, cb);                                 // rax = Table*
    }
    // rows for every j must exist: count >= j_end0 + 1, then part -> spill
    emit_u8(cb, 0x44); emit_u8(cb, 0x39); emit_u8(cb, 0x48);
    emit_u8(cb, 0x24);                                         // cmp [rax+36], r9d
    early_bail(&jr, jr_jcc(cb, 0x8E));                        // jle: too few rows
    emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
    early_bail(&jr, jr_jcc(cb, 0x84));                        // jz: null part
    x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(NS_LANE_PART));

    // stable post hops: resolve their invariant keys once, 0-based
    for (int q = 0; q < plan->nr_lane_post_n; q++) {
        jr_load_whole_slot(&jr, cb, abi->frame_reg, plan->nr_lane_post_key[q],
                           X86_RAX, true);                   // 0-based index
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(NS_POST0 + q));
    }

    // hoisted dag splats: live-in scalars and folded constants
    for (int i = 0; i < plan->n_nodes; i++) {
        JitVecNode* n = &plan->nodes[i];
        if (home_reg[i] < 0) continue;
        if (n->is_livein) {
            x86_emit_vmovsd_load_base(cb, abi->frame_reg, home_reg[i], n->slot * 8);
            vex_broadcast_sd_reg(cb, home_reg[i], home_reg[i]);
        } else {
            uint64_t bits;
            double v = n->const_value;
            memcpy(&bits, &v, 8);
            x86_emit_movabs_rax(cb, bits);
            x86_emit_vmovq_xmm_gpr(cb, home_reg[i], X86_RAX); // VEX: no transition
            vex_broadcast_sd_reg(cb, home_reg[i], home_reg[i]);
        }
    }

    // static inner trip (both bounds literal)
    bool nr_static_trip = plan->jam_k_first_const && plan->jam_k_last_const;
    double nr_bterm = 0.0;
    if (nr_static_trip) {
        double trip = plan->jam_k_last_value - plan->jam_k_first_value + 1.0;
        nr_bterm = 9007199254740990.0 / (trip + 4.0);   // (2^53-2)/(trip+4)
        if (!(trip >= 1.0 && trip <= 1.0e9) || !(nr_bterm >= 2.0))
            nr_static_trip = false;                    // insane trip: dynamic path
    }
    uint64_t nr_tbound_bits;                           // term bound bits
    if (nr_static_trip) {
        memcpy(&nr_tbound_bits, &nr_bterm, 8);
    } else {
        nr_tbound_bits = 0x433FFFFFFFFFFFFFULL;        // 2^53-1
    }
    uint64_t nr_tail_acc_bits;                        // tail partial bound
    if (nr_static_trip) {
        double tb4 = 4.0 * nr_bterm;                   // tail holds < 3 terms
        memcpy(&nr_tail_acc_bits, &tb4, 8);
    } else {
        nr_tail_acc_bits = 0x431FFFFFFFFFFFFFULL;      // 2^51-1
    }

    // exactness splats for the inner reduction
    vec_splat_const(cb, JIT_VEC_AVX2, NR_ABS, 0x7FFFFFFFFFFFFFFFULL,
                    &consts, jr.fx, &jr.n_fx);
    vec_splat_const(cb, JIT_VEC_AVX2, NR_MAX, nr_tbound_bits,
                    &consts, jr.fx, &jr.n_fx);
    vec_splat_const(cb, JIT_VEC_AVX2, NR_P52, 0x4330000000000000ULL,
                    &consts, jr.fx, &jr.n_fx);
    vec_splat_const(cb, JIT_VEC_AVX2, NR_N52, 0xC330000000000000ULL,
                    &consts, jr.fx, &jr.n_fx);
    if (!nr_static_trip) {          // per-block lane bound needed only then
        vec_splat_const(cb, JIT_VEC_AVX2, NR_BOUND, 0x432FFFFFFFFFFFFFULL,
                        &consts, jr.fx, &jr.n_fx);   // 2^50-1: fold stays exact
    }

    // the carried accumulator must be a whole number
    {
        vex_sd_rrr(cb, 0x58, 2, NR_S, NR_P52);        // s + 2^52
        vex_sd_rrr(cb, 0x58, 2, 2, NR_N52);           // - 2^52
        x86_emit_vucomisd_rr(cb, 2, NR_S);            // round trip == s?
        early_bail(&jr, jr_jcc(cb, 0x85));             // jne: not whole
    }

    // grouped fast path: four rows share one interleaved k-loop
    size_t grp_to_rows = 0;
    bool nr_group = plan->nodes[plan->jam_term_node].is_load &&
                    n_hoist == 0 && next_var == 2 &&
                    plan->nr_lane_post_n == 0 && nr_static_trip;
    if (nr_group) {
        static const int gpart[4] = { NRG_P0, NRG_P1, NRG_P2, NRG_P3 };
        size_t grp_top = cb->len;
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xF8);
        emit_u8(cb, 0x04);                                     // cmp r8d, 4
        grp_to_rows = jr_jcc(cb, 0x8C);                         // jl -> per-row
        // fetch the four rows
        x86_emit_load_r64_rbp(cb, X86_R9, x86_slot_disp(NS_LANE_PART));
        for (int q = 0; q < 4; q++) {
            if (q == 0) {
                jr_load_r64_idx8(cb, X86_RAX, X86_R9, NR_JIDX);   // part[j]
            } else {
                emit_u8(cb, 0x4D); emit_u8(cb, 0x8D);             // lea r11, [r15+q]
                emit_u8(cb, 0x5F); emit_u8(cb, (uint8_t)q);
                jr_load_r64_idx8(cb, X86_RAX, X86_R9, X86_R11);  // part[j+q]
            }
            // tag check through r11
            emit_u8(cb, 0x49); emit_u8(cb, 0x89); emit_u8(cb, 0xC3);
            emit_u8(cb, 0x49); emit_u8(cb, 0xC1); emit_u8(cb, 0xEB); emit_u8(cb, 0x30);
            emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
            emit_u32(cb, 0x7FFCU);                                 // cmp r11d, tag
            jr_bail(&jr, jr_jcc(cb, 0x85));                      // not a table
            jr_untag_rax(&jr, cb);                                // rax = Table*
            emit_u8(cb, 0x44); emit_u8(cb, 0x39); emit_u8(cb, 0x50);
            emit_u8(cb, 0x24);                                    // cmp [rax+36], r10d
            jr_bail(&jr, jr_jcc(cb, 0x82));                      // jb: row too short
            x86_emit_load_r64_base(cb, gpart[q], X86_RAX, 0x18); // row part
            emit_u8(cb, gpart[q] >= 8 ? 0x4D : 0x48);             // test part, part
            emit_u8(cb, 0x85);
            emit_u8(cb, (uint8_t)(0xC0 | ((gpart[q] & 7) << 3) | (gpart[q] & 7)));
            jr_bail(&jr, jr_jcc(cb, 0x84));                       // jz: null part
        }
        // four rows, one at a time, from the batched part pointers
        for (int q = 0; q < 4; q++) {
            if (q > 0) {                                         // r15 = row q
                emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC7); // inc r15
            }
            // inner chunk loop for this row
            static int dualacc_state = -1;             // -1 = not yet resolved
            if (dualacc_state < 0) {
                const char* e = getenv("SINTER_DUALACC");
                dualacc_state = (e && e[0] >= '0' && e[0] <= '2' && e[1] == '\0')
                                   ? e[0] - '0' : 0;   // 0 legacy, 1 dual+rpd, 2 dual+rtrip
            }
            bool dualacc = dualacc_state != 0;
            if (!dualacc) {
                jr_vpxor(cb, NR_ACC);
                x86_emit_load_r64_rbp(cb, NR_KIDX, x86_slot_disp(NS_KFIRST0));
                x86_emit_load_r64_rbp(cb, NR_KTRIP, x86_slot_disp(NS_KTRIP0));
                {
                    size_t k_top = cb->len;
                    emit_u8(cb, 0x45); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
                    emit_u8(cb, 0x04);                           // cmp r14d, 4
                    size_t k_tail_at = jr_jcc(cb, 0x8C);         // jl -> tail
                    nest_vmovupd_idx8(cb, NR_LOAD, gpart[q], NR_KIDX); // t = row[k]
                    vex_pd_rrr(cb, 0x54, 2, NR_LOAD, NR_ABS, 0x01);  // |t|
                    vex_cmppd(cb, 3, 2, NR_MAX, 5);              // nlt bound
                    vex_pd_rrr(cb, 0x58, 2, NR_LOAD, NR_P52, 0x01);  // t + 2^52
                    vex_pd_rrr(cb, 0x58, 2, 2, NR_N52, 0x01);    // - 2^52
                    vex_cmppd(cb, 2, 2, NR_LOAD, 4);             // != t
                    vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);         // verdict
                    vex_movmskpd(cb, 3);
                    emit_u8(cb, 0x85); emit_u8(cb, 0xC0);
                    jr_bail(&jr, jr_jcc(cb, 0x85));
                    vex_pd_rrr(cb, plan->jam_sub ? 0x5C : 0x58,
                               NR_ACC, NR_ACC, NR_LOAD, 0x01);   // commit
                    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC5);
                    emit_u8(cb, 0x04);                           // add r13, 4
                    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
                    emit_u8(cb, 0x04);                           // sub r14, 4
                    {
                        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);    // jnz k_top
                        emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
                    }
                    jr_patch(cb, k_tail_at, cb->len);             // r13/r14 leftover
                }
            } else {
            jr_vpxor(cb, NR_ACC);
            jr_vpxor(cb, NR_ACC1);
            x86_emit_load_r64_rbp(cb, NR_KIDX, x86_slot_disp(NS_KFIRST0));
            x86_emit_load_r64_rbp(cb, NR_KTRIP, x86_slot_disp(NS_KTRIP0));
            {
                size_t k_top = cb->len;
                emit_u8(cb, 0x45); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
                emit_u8(cb, 0x08);                               // cmp r14d, 8
                size_t k_tail8_at = jr_jcc(cb, 0x8C);            // jl -> 4-chunk
                nest_vmovupd_idx8(cb, NR_LOAD, gpart[q], NR_KIDX);    // t0 = row[k]
                nest_vmovupd_idx8_d32(cb, NR_LOAD2, gpart[q], NR_KIDX, 32); // t1 = row[k+4]
                // exactness verdict for t0: |t| < bound and whole
                vex_pd_rrr(cb, 0x54, 2, NR_LOAD, NR_ABS, 0x01);  // |t0|
                vex_cmppd(cb, 3, 2, NR_MAX, 5);                  // nlt bound
                if (dualacc_state != 2)
                    vex_roundpd(cb, 2, NR_LOAD, 0x0B);          // trunc(t0)
                else {
                    vex_pd_rrr(cb, 0x58, 2, NR_LOAD, NR_P52, 0x01);  // t0 + 2^52
                    vex_pd_rrr(cb, 0x58, 2, 2, NR_N52, 0x01);        // - 2^52
                }
                vex_cmppd(cb, 2, 2, NR_LOAD, 4);                 // != t0
                vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);             // verdict |=
                // exactness verdict for t1, folded into the same ymm3
                vex_pd_rrr(cb, 0x54, 2, NR_LOAD2, NR_ABS, 0x01); // |t1|
                vex_cmppd(cb, 2, 2, NR_MAX, 5);                  // nlt bound
                vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);             // verdict |=
                if (dualacc_state != 2)
                    vex_roundpd(cb, 2, NR_LOAD2, 0x0B);         // trunc(t1)
                else {
                    vex_pd_rrr(cb, 0x58, 2, NR_LOAD2, NR_P52, 0x01); // t1 + 2^52
                    vex_pd_rrr(cb, 0x58, 2, 2, NR_N52, 0x01);        // - 2^52
                }
                vex_cmppd(cb, 2, 2, NR_LOAD2, 4);                // != t1
                vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);             // verdict |=
                vex_movmskpd(cb, 3);                             // one branch for 8
                emit_u8(cb, 0x85); emit_u8(cb, 0xC0);
                jr_bail(&jr, jr_jcc(cb, 0x85));
                vex_pd_rrr(cb, plan->jam_sub ? 0x5C : 0x58,
                           NR_ACC, NR_ACC, NR_LOAD, 0x01);        // acc0 ± t0
                vex_pd_rrr(cb, plan->jam_sub ? 0x5C : 0x58,
                           NR_ACC1, NR_ACC1, NR_LOAD2, 0x01);    // acc1 ± t1
                emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC5);
                emit_u8(cb, 0x08);                               // add r13, 8
                emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
                emit_u8(cb, 0x08);                               // sub r14, 8
                {
                    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);        // jnz k_top
                    emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
                }
                jr_patch(cb, k_tail8_at, cb->len);                // 4..7 left over
                // leftover 4-chunk (at most one after the 8-loop)
                emit_u8(cb, 0x45); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
                emit_u8(cb, 0x04);                               // cmp r14d, 4
                size_t k_tail_at = jr_jcc(cb, 0x8C);             // jl -> tail
                nest_vmovupd_idx8(cb, NR_LOAD, gpart[q], NR_KIDX); // t = row[k]
                vex_pd_rrr(cb, 0x54, 2, NR_LOAD, NR_ABS, 0x01);  // |t|
                vex_cmppd(cb, 3, 2, NR_MAX, 5);                  // nlt bound
                vex_roundpd(cb, 2, NR_LOAD, 0x0B);              // trunc(t)
                vex_cmppd(cb, 2, 2, NR_LOAD, 4);                 // != t
                vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);             // verdict
                vex_movmskpd(cb, 3);
                emit_u8(cb, 0x85); emit_u8(cb, 0xC0);
                jr_bail(&jr, jr_jcc(cb, 0x85));
                vex_pd_rrr(cb, plan->jam_sub ? 0x5C : 0x58,
                           NR_ACC, NR_ACC, NR_LOAD, 0x01);       // commit
                emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC5);
                emit_u8(cb, 0x04);                               // add r13, 4
                emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
                emit_u8(cb, 0x04);                               // sub r14, 4
                jr_patch(cb, k_tail_at, cb->len);                 // r13/r14 leftover
            }
                // merge the pair: acc0 = acc0 + acc1
                vex_pd_rrr(cb, 0x58, NR_ACC, NR_ACC, NR_ACC1, 0x01);
            }
            // scalar k-tail: r13/r14 sit at the leftover window already
            jr_vpxor(cb, NR_TAIL);
            {
                emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6); // test r14d
                size_t tail_done = jr_jcc(cb, 0x84);              // jz -> fold
                {
                    size_t elem_top = cb->len;
                    jr_vmovsd_idx8(cb, XMM_SCRATCH, gpart[q], NR_KIDX); // t
                    x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 15);
                    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0);
                    emit_u8(cb, 0x01);                            // shl rax, 1
                    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8);
                    emit_u8(cb, 0x01);                            // shr rax, 1
                    emit_u8(cb, 0x49); emit_u8(cb, 0xBB);         // movabs r11, bound
                    emit_u64(cb, nr_tbound_bits);
                    emit_u8(cb, 0x4C); emit_u8(cb, 0x39); emit_u8(cb, 0xD8);
                    jr_bail(&jr, jr_jcc(cb, 0x83));               // jae: bad term
                    vex_sd_rrr(cb, 0x58, 2, XMM_SCRATCH, NR_P52); // + 2^52
                    vex_sd_rrr(cb, 0x58, 2, 2, NR_N52);           // - 2^52
                    x86_emit_vucomisd_rr(cb, 2, XMM_SCRATCH);     // == t?
                    jr_bail(&jr, jr_jcc(cb, 0x85));               // jne: not whole
                    vex_sd_rrr(cb, 0x58, 2, NR_TAIL, XMM_SCRATCH);// tail + t
                    x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 2);
                    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0);
                    emit_u8(cb, 0x01);
                    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8);
                    emit_u8(cb, 0x01);
                    emit_u8(cb, 0x49); emit_u8(cb, 0xBB);         // movabs r11
                    emit_u64(cb, nr_tail_acc_bits);
                    emit_u8(cb, 0x4C); emit_u8(cb, 0x39); emit_u8(cb, 0xD8);
                    jr_bail(&jr, jr_jcc(cb, 0x83));               // jae: bad sum
                    vex_sd_rrr(cb, plan->jam_sub ? 0x5C : 0x58, NR_TAIL,
                               NR_TAIL, XMM_SCRATCH);            // tail ±= t
                    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC5); // inc r13
                    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCE); // dec r14
                    {
                        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);     // jnz elem_top
                        emit_i32(cb, (int32_t)elem_top - (int32_t)(cb->len + 4));
                    }
                    jr_patch(cb, tail_done, cb->len);
                }
            }
            // fold the lane and commit
            vex_pd_rrr(cb, 0x7C, 2, NR_ACC, NR_ACC, 0x01);      // vhaddpd
            emit_u8(cb, 0xC4);
            emit_u8(cb, (uint8_t)((1 << 7) | (1 << 6) | 1 << 5 | 0x03));
            emit_u8(cb, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
            emit_u8(cb, 0x19);                                    // vextractf128
            emit_u8(cb, 0xC0 | ((2 & 7) << 3) | (3 & 7));
            emit_u8(cb, 0x01);
            vex_sd_rrr(cb, 0x58, 2, 2, 3);                        // (a0+a1)+(a2+a3)
            vex_sd_rrr(cb, 0x58, 2, 2, NR_TAIL);                  // + tail
            vex_sd_rrr(cb, 0x58, 2, NR_S, 2);                     // s + r
            x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 2);               // rax = bits
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0); emit_u8(cb, 0x01);
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8); emit_u8(cb, 0x01);
            emit_u8(cb, 0x49); emit_u8(cb, 0xBB);                  // movabs r11
            emit_u64(cb, 0x433FFFFFFFFFFFFEULL);                  // bits(2^53-2)
            emit_u8(cb, 0x4C); emit_u8(cb, 0x39); emit_u8(cb, 0xD8);
            jr_bail(&jr, jr_jcc(cb, 0x83));                       // jae: would round
            vex_sd_rrr(cb, 0x10, NR_S, NR_S, 2);                  // s = s + r
        }
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC7);  // inc r15
        emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC0);
        emit_u8(cb, 0xFC);                                       // sub r8, 4
        {
            emit_u8(cb, 0xE9);                                   // jmp grp_top
            emit_i32(cb, (int32_t)grp_top - (int32_t)(cb->len + 4));
        }
    }

    // outer loop: one row per j, reduced with contiguous vector loads
    size_t j_top = cb->len;
    size_t rows_done_at = 0;
    if (nr_group) {
        // the grouped loop lands here with r8 possibly zero
        emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test r8d, r8d
        rows_done_at = jr_jcc(cb, 0x84);                       // jz -> complete
        jr_patch(cb, grp_to_rows, j_top);      // rows below 4 land here
    }
    {
        // fetch the lane row: rdx = part; rax = part[j] Value
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(NS_LANE_PART));
        jr_load_r64_idx8(cb, X86_RAX, X86_RDX, NR_JIDX);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // row not a table
        jr_untag_rax(&jr, cb);                                 // rax = Table*
        // post hops chained on the lane row
        for (int q = 0; q < plan->nr_lane_post_n; q++) {
            x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(NS_POST0 + q));
            emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58);
            emit_u8(cb, 0x24);                                 // cmp r11d, count
            jr_bail(&jr, jr_jcc(cb, 0x83));                   // jae: out of range
            emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
            emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
            jr_bail(&jr, jr_jcc(cb, 0x84));                   // jz: null part
            jr_load_r64_idx8(cb, X86_RDX, X86_RCX, X86_R11);   // next row Value
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
            emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
            jr_bail(&jr, jr_jcc(cb, 0x85));                   // not a table
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD0); // rax = value
            jr_untag_rax(&jr, cb);                             // rax = Table*
        }
        // the row must cover the whole inner range, then rcx = its part
        emit_u8(cb, 0x44); emit_u8(cb, 0x39); emit_u8(cb, 0x50); emit_u8(cb, 0x24);
        //                                              cmp [rax+36], r10d
        jr_bail(&jr, jr_jcc(cb, 0x82));                       // jb: row too short
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));                       // jz: null part

        // inner vector loop: whole 4-chunks of row[k]
        jr_vpxor(cb, NR_ACC);
        x86_emit_load_r64_rbp(cb, NR_KIDX, x86_slot_disp(NS_KFIRST0));
        x86_emit_load_r64_rbp(cb, NR_KTRIP, x86_slot_disp(NS_KTRIP0));
        {
            size_t k_top = cb->len;
            emit_u8(cb, 0x45); emit_u8(cb, 0x83); emit_u8(cb, 0xFE); emit_u8(cb, 0x04);
            size_t k_tail_at = jr_jcc(cb, 0x8C);               // jl -> scalar tail
            // the term dag: load then varying arith
            nest_vmovupd_idx8(cb, NR_LOAD, X86_RCX, NR_KIDX);
            for (int i = 0; i < plan->n_nodes; i++) {
                JitVecNode* n = &plan->nodes[i];
                if (var_reg[i] <= 0 || n->is_load) continue;   // load already read
                int lr = n->lhs >= 0 ? (plan->nodes[n->lhs].is_livein ||
                                       plan->nodes[n->lhs].constant
                                       ? home_reg[n->lhs] : var_reg[n->lhs]) : -1;
                int rr = n->rhs >= 0 ? (plan->nodes[n->rhs].is_livein ||
                                        plan->nodes[n->rhs].constant
                                        ? home_reg[n->rhs] : var_reg[n->rhs]) : -1;
                uint8_t op;
                switch (n->op) {
                    case OP_ADD: case OP_ADD_IMM: op = 0x58; break;
                    case OP_SUB: case OP_SUB_IMM: op = 0x5C; break;
                    case OP_MUL: case OP_MUL_IMM: op = 0x59; break;
                    case OP_DIV: case OP_DIV_IMM: op = 0x5E; break;
                    case OP_NEG: {
                        vec_splat_const(cb, JIT_VEC_AVX2, XMM_SCRATCH,
                                        0x8000000000000000ULL, &consts, jr.fx, &jr.n_fx);
                        vex_pd_rrr(cb, 0x57, var_reg[i], lr, XMM_SCRATCH, 0x01);
                        continue;                              // vxorpd sign flip
                    }
                    default: op = 0x58; break;
                }
                if (n->has_imm) {                              // splat the imm
                    double v = (double)n->imm;
                    uint64_t bits; memcpy(&bits, &v, 8);
                    vec_splat_const(cb, JIT_VEC_AVX2, XMM_SCRATCH, bits,
                                    &consts, jr.fx, &jr.n_fx);
                    vex_pd_rrr(cb, op, var_reg[i], lr, XMM_SCRATCH, 0x01);
                } else {
                    vex_pd_rrr(cb, op, var_reg[i], lr, rr, 0x01);
                }
            }
            // exactness: |term| < bound and trunc(term) == term
            vex_pd_rrr(cb, 0x54, 2, term, NR_ABS, 0x01);        // |term|
            vex_cmppd(cb, 3, 2, NR_MAX, 5);                     // bad: nlt bound
            vex_roundpd(cb, 2, term, 0x0B);                    // trunc(term)
            vex_cmppd(cb, 2, 2, term, 4);                       // bad: neq term
            vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);               // fold verdicts
            if (!nr_static_trip) {
                // dynamic trip: lane bound |acc + term| < 2^50-1 keeps every
                // lane, the fold, and the tail commit exact
                vex_pd_rrr(cb, 0x58, 2, NR_ACC, term, 0x01);
                vex_pd_rrr(cb, 0x54, 2, 2, NR_ABS, 0x01);
                vex_cmppd(cb, 2, 2, NR_BOUND, 5);               // bad: nlt
                vex_pd_rrr(cb, 0x56, 3, 3, 2, 0x01);
            }
            vex_movmskpd(cb, 3);                                // eax = bad bits
            emit_u8(cb, 0x85); emit_u8(cb, 0xC0);               // test eax, eax
            jr_bail(&jr, jr_jcc(cb, 0x85));                     // jnz: drop lane
            // commit: acc = acc ± term
            vex_pd_rrr(cb, plan->jam_sub ? 0x5C : 0x58, NR_ACC, NR_ACC, term, 0x01);
            emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC5); emit_u8(cb, 0x04);
            emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xEE); emit_u8(cb, 0x04);
            {
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);          // jnz k_top
                emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
            }
            jr_patch(cb, k_tail_at, cb->len);
        }
        // scalar k-tail: at most 3 leftover elements fold into NR_TAIL
        {
            // zero every row, before the skip test
            jr_vpxor(cb, NR_TAIL);
            emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6); // test r14d
            size_t tail_done = jr_jcc(cb, 0x84);                // jz -> fold
            {
                size_t elem_top = cb->len;
                jr_vmovsd_idx8(cb, XMM_SCRATCH, X86_RCX, NR_KIDX); // t = row[k]
                // magnitude + tagged: |bits(t)| < bits(2^53-1)
                x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 15);         // vmovq rax, xmm15
                emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0);
                emit_u8(cb, 0x01);                               // shl rax, 1
                emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8);
                emit_u8(cb, 0x01);                               // shr rax, 1
                emit_u8(cb, 0x48); emit_u8(cb, 0xBA);           // movabs rdx, bound
                emit_u64(cb, nr_tbound_bits);
                emit_u8(cb, 0x48); emit_u8(cb, 0x39); emit_u8(cb, 0xD0);
                jr_bail(&jr, jr_jcc(cb, 0x83));                  // jae: bad term
                // integer-ness: (t + 2^52) - 2^52 == t
                vex_sd_rrr(cb, 0x58, 2, XMM_SCRATCH, NR_P52);   // t + 2^52
                vex_sd_rrr(cb, 0x58, 2, 2, NR_N52);            // + (-2^52)
                x86_emit_vucomisd_rr(cb, 2, XMM_SCRATCH);        // == t?
                jr_bail(&jr, jr_jcc(cb, 0x85));                 // jne: not whole
                // tail bound: |tail + t| < 2^51-1 via bit magnitude
                vex_sd_rrr(cb, 0x58, 2, NR_TAIL, XMM_SCRATCH); // tail + t
                x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 2);          // vmovq rax, xmm2
                emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0);
                emit_u8(cb, 0x01);                               // shl rax, 1
                emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8);
                emit_u8(cb, 0x01);                               // shr rax, 1
                emit_u8(cb, 0x48); emit_u8(cb, 0xBA);
                emit_u64(cb, nr_tail_acc_bits);
                emit_u8(cb, 0x48); emit_u8(cb, 0x39); emit_u8(cb, 0xD0);
                jr_bail(&jr, jr_jcc(cb, 0x83));                  // jae: bad sum
                // tail ±= t: the fold adds the tail partial to s
                vex_sd_rrr(cb, plan->jam_sub ? 0x5C : 0x58, NR_TAIL, NR_TAIL,
                           XMM_SCRATCH);
                emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC5); // inc r13
                emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCE); // dec r14
                {
                    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);       // jnz elem_top
                    emit_i32(cb, (int32_t)elem_top - (int32_t)(cb->len + 4));
                }
                jr_patch(cb, tail_done, cb->len);
            }
        }
        {
            // vhaddpd ymm2, ymm0, ymm0: [a0+a1, _, a2+a3, _]
            vex_pd_rrr(cb, 0x7C, 2, NR_ACC, NR_ACC, 0x01);
            // vextractf128 xmm3, ymm2, 1: low = a2+a3
            emit_u8(cb, 0xC4);
            emit_u8(cb, (uint8_t)((1 << 7) | (1 << 6) | (((NR_ACC >> 3) ^ 1) << 5) | 0x03));
            emit_u8(cb, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
            emit_u8(cb, 0x19);
            emit_u8(cb, 0xC0 | ((2 & 7) << 3) | (3 & 7));       // src ymm2 -> xmm3
            emit_u8(cb, 0x01);
            vex_sd_rrr(cb, 0x58, 2, 2, 3);                      // r = (a0+a1)+(a2+a3)
            vex_sd_rrr(cb, 0x58, 2, 2, NR_TAIL);                // r += tail
            vex_sd_rrr(cb, 0x58, 2, NR_S, 2);                   // s2 = s + r
            x86_emit_vmovq_gpr_xmm(cb, X86_RAX, 2);             // rax = s2 bits
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE0); emit_u8(cb, 0x01);
            emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8); emit_u8(cb, 0x01);
            emit_u8(cb, 0x48); emit_u8(cb, 0xBA);
            emit_u64(cb, 0x433FFFFFFFFFFFFEULL);                // bits(2^53-2)
            emit_u8(cb, 0x48); emit_u8(cb, 0x39); emit_u8(cb, 0xD0);
            jr_bail(&jr, jr_jcc(cb, 0x83));                     // jae: would round
            vex_sd_rrr(cb, 0x10, NR_S, NR_S, 2);               // s = s2 (guarded sum)
        }
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC7);  // inc r15
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC8);  // dec r8
        {
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz j_top
            emit_i32(cb, (int32_t)j_top - (int32_t)(cb->len + 4));
        }
    }

    // completion: publish the carried accumulator and both counters
    size_t complete_lbl = cb->len;
    if (rows_done_at) jr_patch(cb, rows_done_at, complete_lbl);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, NR_S, plan->jam_acc_slot * 8);
    // regs[j] = the last executed j (1-based)
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF8);    // mov rax, r15
    esc_cvtsi2sd(cb, 0, X86_RAX);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
    // regs[k] = k_first0 + max(trip, 1): the last k the scalar body saw
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(NS_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(NS_KTRIP0));
    emit_u8(cb, 0xBA); emit_u32(cb, 1);                       // mov edx, 1
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xF9); emit_u8(cb, 0x01);
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xCA);
    emit_u8(cb, 0x48); emit_u8(cb, 0x01); emit_u8(cb, 0xC8);  // add rax, rcx
    esc_cvtsi2sd(cb, 0, X86_RAX);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, plan->jam_inner_var * 8);
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)

    // shared restore; the caller reads the double return from xmm0
    size_t restore_lbl = cb->len;
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(NS_SAVE_R13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(NS_SAVE_R14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(NS_SAVE_R15));
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(NS_SAVE_RBX));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(NS_SAVE_R12));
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

    // resume bail: s holds the committed part; regs[j] = first uncommitted j
    size_t bail_lbl = cb->len;
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, NR_S, plan->jam_acc_slot * 8);
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x47); emit_u8(cb, 0x01);
    esc_cvtsi2sd(cb, 0, X86_RAX);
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
    jr_patch(cb, tiny_at, bail_lbl);
    for (int i = 0; i < jr.nb; i++)
        jr_patch(cb, jr.bails[i], bail_lbl);
    for (int i = 0; i < jr.n_early; i++)                        // pre-settlement
        jr_patch(cb, jr.early[i], raw_bail_lbl);                // failures

    vec_flush_consts(cb, &consts, jr.fx, jr.n_fx);

    info->vec_dst_tbl = -1;
    info->vec_store_grows = false;
    // dispatcher guards: rowfetch sources and the live-in lane base
    info->vec_src_n = 0;
    for (int q = 0; q < plan->jam_rowfetch_n && info->vec_src_n < 6; q++) {
        bool listed = false;
        for (int k = 0; k < info->vec_src_n; k++)
            if (info->vec_src_tbl[k] == plan->jam_rowfetch[q].tbl) listed = true;
        if (!listed) info->vec_src_tbl[info->vec_src_n++] = plan->jam_rowfetch[q].tbl;
    }
    if (plan->nr_lane_base_live && info->vec_src_n < 6) {
        bool listed = false;
        for (int k = 0; k < info->vec_src_n; k++)
            if (info->vec_src_tbl[k] == plan->nr_lane_base_slot) listed = true;
        if (!listed) info->vec_src_tbl[info->vec_src_n++] = plan->nr_lane_base_slot;
    }

    *out_fn = (void*)(cb->buf + mark);
    return true;
}
