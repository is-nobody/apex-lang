// source/jit/x86-64/strict/vector/x86_64_vec_loop.c
// Vectorized-loop driver: prologue, hot loop, tails
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

// records a row-chain check failure as a rel32 bail to the loop's slow exit
static void vec_chain_jcc(CodeBuf* cb, uint8_t op, size_t* fails, int* n_fails) {
    emit_u8(cb, 0x0F); emit_u8(cb, op);
    if (*n_fails < 16) fails[(*n_fails)++] = cb->len;
    emit_i32(cb, 0);
}

// loads a chain root table from its frame slot into rax with a tag check
static void vec_emit_chain_root(CodeBuf* cb, const X86_64Abi* abi, int slot,
                                size_t* fails, int* n_fails) {
    x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, slot * 8);  // raw Value
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);        // mov rcx, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
    emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
    vec_chain_jcc(cb, 0x85, fails, n_fails);                        // jne: not a table
    x86_emit_clear_high16_rax(cb);                                  // rax = Table*
}

// resolves one row-chain hop: rax = base Table*, key in `key_slot` -> rax =
// row Table*; whole-key, bounds, part and table-tag checks bail to scalar
static void vec_emit_chain_hop(CodeBuf* cb, const X86_64Abi* abi, int frame_reg,
                               int key_slot, size_t* fails, int* n_fails) {
    (void)abi;                                        // abi is not consulted here yet
    // whole 1-based key in [1, 2^31-1] -> r11 (index = key-1 via disp8)
    x86_emit_vmovsd_load_base(cb, frame_reg, 0, key_slot * 8);      // xmm0 = key
    x86_emit_cvttsd2si_gpr64(cb, X86_R11, 0);
    esc_cvtsi2sd(cb, 1, X86_R11);                                   // xmm1 = (double)v
    x86_emit_vucomisd_rr(cb, 1, 0);
    vec_chain_jcc(cb, 0x85, fails, n_fails);                        // jne: not whole
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xFB); emit_u8(cb, 0x01);
    vec_chain_jcc(cb, 0x8C, fails, n_fails);                        // jl: key < 1
    emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
    emit_u32(cb, 0x7FFFFFFFU);
    vec_chain_jcc(cb, 0x8F, fails, n_fails);                        // jg: key huge
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCB);  // dec r11 (0-based)
    emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58); emit_u8(cb, 0x24);
    vec_chain_jcc(cb, 0x83, fails, n_fails);                        // jae: > count
    emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);        // part; test
    vec_chain_jcc(cb, 0x84, fails, n_fails);                        // jz: null part
    emit_u8(cb, 0x4A); emit_u8(cb, 0x8B); emit_u8(cb, 0x14);       // mov rdx, [rcx
    emit_u8(cb, 0xD9);                                             //  + r11*8]
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1);        // mov rcx, rdx
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
    emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
    vec_chain_jcc(cb, 0x85, fails, n_fails);                        // jne: not table
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD0);        // mov rax, rdx
    x86_emit_clear_high16_rax(cb);                                  // rax = Table*
}

// picks the base gpr serving one load node: frame sources first, then chains
static int vec_src_base_gpr(const JitVecPlan* plan, int node) {
    const JitVecNode* n = &plan->nodes[node];
    if (n->rb_base_node >= 0 && plan->n_rb_loads > 0)
        for (int k = 0; k < plan->n_rb_loads; k++)
            if (n->rb_base_node == plan->rb_load_node[k])
                return (plan->n_srcs + k) == 0 ? VG_SRC0 : VG_SRC1;
    return (n->src_tbl == plan->src_tbls[0] && plan->n_srcs > 0) ? VG_SRC0 : VG_SRC1;
}

// syncs a chain store row's array_count to ecx when smaller
static void vec_emit_count_sync(CodeBuf* cb, int row_slot) {
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(row_slot));    // Table*
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);       // test rax, rax
    emit_u8(cb, 0x74);                                           // jz skip
    size_t jz_at = cb->len;
    emit_u8(cb, 0);                                               // patched below
    emit_u8(cb, 0x8B); emit_u8(cb, 0x50); emit_u8(cb, 0x24);      // mov edx, count
    emit_u8(cb, 0x39); emit_u8(cb, 0xCA);                         // cmp edx, ecx
    emit_u8(cb, 0x7D); emit_u8(cb, 0x03);                        // jge +3
    emit_u8(cb, 0x89); emit_u8(cb, 0x48); emit_u8(cb, 0x24);    // count = ecx
    cb->buf[jz_at] = (uint8_t)(cb->len - (jz_at + 1));           // rel8
}

bool x86_64_emit_vectorized_loop(const X86_64Abi* abi, JITContext* ctx,
                                  CodeBuf* cb, JitLoopInfo* info, void** out_fn) {
    JitVecPlan plan;
    vec_analyze_loop(ctx->chunk, info->entry_pc, info->back_edge_pc,
                     info->exit_pc, info->for_var_reg, info->for_step_value, &plan);
    if (!plan.ok) return false;                              // shape not recognized

    vec_probe_cpu();
    g_vec_abi = abi;                                    // for node helpers
    JitVecWidth w = vec_caps.has_avx2 ? JIT_VEC_AVX2 : JIT_VEC_SSE2;
    int vf = (w == JIT_VEC_AVX2) ? 4 : 2;
    bool avx = (w == JIT_VEC_AVX2);

    // the escape kernel is a standalone lowering: hand it the plan directly
    if (plan.shape == JIT_VECSHAPE_ESCAPE)
        return emit_escape_shape(abi, ctx, cb, info, &plan, avx, out_fn);

    // so is the jam-reduce nest: it covers the whole (outer, inner) pair
    if (plan.shape == JIT_VECSHAPE_JAM_REDUCE)
        return emit_jam_reduce_shape(abi, ctx, cb, info, &plan, avx, out_fn);

    // so is the nest-reduce variant: a carried-accumulator row walk
    if (plan.shape == JIT_VECSHAPE_NEST_REDUCE)
        return emit_nest_reduce_shape(abi, ctx, cb, info, &plan, avx, out_fn);

    // so is the jam-build nest: row creation plus the inner store
    if (plan.shape == JIT_VECSHAPE_JAM_BUILD)
        return emit_jam_build_shape(abi, ctx, cb, info, &plan, avx, out_fn);

    int nregs = info->nregs;
    int var_reg = info->for_var_reg;
    int end_reg = info->for_end_reg;
    bool descending = (info->for_step_value == -1);

    // frame layout: seeded slots [0..nregs), then vector bookkeeping
    int save_rbx = nregs;                                     // caller's rbx
    int save_r12 = nregs + 1;                                 // caller's r12
    int save_r13 = nregs + 2;                                 // caller's r13
    int save_r14 = nregs + 3;                                 // caller's r14
    int save_r15 = nregs + 4;                                 // caller's r15
    int frame_slots = nregs + 5;
    // row-chain homes: one spill per resolved row Table* + the call temp
    int rb_home[JIT_VEC_MAX_NODES];
    for (int i = 0; i < JIT_VEC_MAX_NODES; i++) rb_home[i] = -1;
    for (int i = 0; i < plan.n_nodes; i++)
        if (plan.nodes[i].is_rowbase) rb_home[i] = frame_slots++;
    int chain_freg_home = -1;                          // frame reg across the call
    if (plan.store_rowbase >= 0 || plan.n_rb_loads > 0)
        chain_freg_home = frame_slots++;
    int base_frame = align16(8 * frame_slots);
    int frame_size = align16(base_frame + abi->frame_extra);

    if (cb->len + 8192 > cb->cap)
        JIT_FATAL("code buffer too small for vectorized loop at pc=%d", info->entry_pc);

    VecConsts consts = { 0 };
    VecRipFixup fixups[VEC_MAX_FIXUPS];
    int n_fx = 0;
    size_t found_patch = (size_t)-1;                     // search hit jump site
    size_t search_no_hit_at = (size_t)-1;                 // jz to the advance code
    size_t tag_fail_at = (size_t)-1;                      // tagged-lane chunk bail
    size_t exhausted_patch = (size_t)-1;                  // chunks-done exhaustion split
    size_t reduce_fail_ats[8];                             // reduce exactness bails
    int n_reduce_fails = 0;
    size_t chain_fail_ats[16];                             // row-chain check bails
    int n_chain_fails = 0;

    // stage the [0..vf) lane-offset blob when counter induction appears
    g_counter_blob = -1;
    for (int i = 0; i < plan.n_nodes; i++) {
        if (!plan.nodes[i].is_counter) continue;
        if (consts.raw_count >= VEC_MAX_CONSTS) return false;   // pool exhausted
        double lanes[4] = { 0.0, 1.0, 2.0, 3.0 };
        memcpy(consts.raw[consts.raw_count], lanes, 32);
        g_counter_blob = consts.raw_count++;
        break;
    }

    size_t mark = cb->len;                                    // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);

    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));

    // a pure-store FILL plan that finishes natively
    bool store_row_atomic =
        plan.store_rowbase >= 0 && plan.shape == JIT_VECSHAPE_FILL &&
        plan.n_rb_loads == 0 && plan.n_srcs == 0 && avx && !descending;
    if (store_row_atomic)
        for (int i = 0; i < plan.n_nodes; i++)
            if (plan.nodes[i].is_load) { store_row_atomic = false; break; }
    // the masked tail's lane-mask blobs must never fail to stage for such a plan
    int atomic_full_blob = -1, atomic_lane_blob[3] = { -1, -1, -1 };
    if (store_row_atomic) {
        if (consts.raw_count + 4 > VEC_MAX_CONSTS) {
            store_row_atomic = false;                // no headroom: fill fully
        } else {
            uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
            for (int k = 0; k < 4; k++)
                consts.raw[consts.raw_count][k] = ones;      // full mask
            atomic_full_blob = consts.raw_count++;
            for (int m = 0; m < 3; m++) {                    // 1..3 active lanes
                for (int k = 0; k < 4; k++)
                    consts.raw[consts.raw_count][k] = (k <= m) ? ones : 0ULL;
                atomic_lane_blob[m] = consts.raw_count++;
            }
        }
    }

    // resolve row chains first: fetched rows feeding loads or the store
    if (plan.store_rowbase >= 0 || plan.n_rb_loads > 0) {
        if (plan.store_rowbase >= 0) {                   // null row = no sync
            emit_u8(cb, 0x48); emit_u8(cb, 0xC7); emit_u8(cb, 0x85);
            emit_i32(cb, x86_slot_disp(rb_home[plan.store_rowbase]));
            emit_i32(cb, 0);                             // mov qword [slot], 0
        }
        bool need[JIT_VEC_MAX_NODES];
        for (int i = 0; i < JIT_VEC_MAX_NODES; i++) need[i] = false;
        for (int k = 0; k < plan.n_rb_loads; k++)           // load-row ancestors
            for (int i = plan.rb_load_node[k]; i >= 0; ) {
                need[i] = true;
                i = plan.nodes[i].rb_base_node;
            }
        if (plan.store_rowbase >= 0)                        // store-row ancestors
            for (int i = plan.store_rowbase; i >= 0; ) {
                need[i] = true;
                i = plan.nodes[i].rb_base_node;
            }
        for (int i = 0; i < plan.n_nodes; i++) {             // bytecode order
            if (!plan.nodes[i].is_rowbase || !need[i]) continue;
            if (plan.nodes[i].rb_base_node < 0)               // root: frame table
                vec_emit_chain_root(cb, abi, plan.nodes[i].src_tbl,
                                    chain_fail_ats, &n_chain_fails);
            else
                x86_emit_load_r64_rbp(cb, X86_RAX,           // prior hop
                        x86_slot_disp(rb_home[plan.nodes[i].rb_base_node]));
            vec_emit_chain_hop(cb, abi, abi->frame_reg, plan.nodes[i].rb_key_slot,
                               chain_fail_ats, &n_chain_fails);
            x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(rb_home[i]));
        }
        if (plan.store_rowbase >= 0) {                      // grow the store row
            int cmp_slot = descending ? var_reg : end_reg;
            x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, cmp_slot * 8);
            x86_emit_cvttsd2si_gpr64(cb, X86_RCX, 1);        // rcx = bound
            // iter0 = var - 1 (0-based store start), locally computed
            x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);  // 1.0
            if (avx) x86_emit_vmovq_xmm_gpr(cb, 0, X86_RAX);  // VEX: keep
            else     x86_emit_movq_xmm_rax(cb, 0);            // upper state clean
            x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);
            x86_emit_vsse_arith_rr(cb, 0x5C, 1, 0);           // subsd xmm1, 1.0
            x86_emit_cvttsd2si_gpr64(cb, X86_RDX, 1);       // rdx = iter0
            x86_emit_load_r64_rbp(cb, X86_RAX,
                    x86_slot_disp(rb_home[plan.store_rowbase]));
            size_t grow_jmp[2];
            emit_u8(cb, 0x39); emit_u8(cb, 0x48); emit_u8(cb, 0x20);
            // cmp [rax+32], ecx (capacity); jl -> grow
            emit_u8(cb, 0x0F); emit_u8(cb, 0x8C); grow_jmp[0] = cb->len; emit_i32(cb, 0);
            emit_u8(cb, 0x39); emit_u8(cb, 0x50); emit_u8(cb, 0x24);
            // cmp [rax+36], edx (count vs iter0); jg -> scan needed
            emit_u8(cb, 0x0F); emit_u8(cb, 0x8F); grow_jmp[1] = cb->len; emit_i32(cb, 0);
            emit_u8(cb, 0xE9);                               // jmp past the call
            size_t grow_skip = cb->len; emit_i32(cb, 0);
            size_t grow_at = cb->len;
            // spill the frame reg; rdi = row, rsi = iter0, rdx = bound
            x86_emit_store_r64_rbp(cb, X86_RDI, x86_slot_disp(chain_freg_home));
            x86_emit_load_r64_rbp(cb, X86_RDI,
                    x86_slot_disp(rb_home[plan.store_rowbase]));
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD6);  // mov rsi, rdx
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xCA);  // mov rdx, rcx
            emit_u8(cb, 0xB9);                                       // mov ecx, owns
            emit_i32(cb, store_row_atomic ? 1 : 0);
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_vec_row_store_prepare);
            x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(chain_freg_home));
            emit_u8(cb, 0x84); emit_u8(cb, 0xC0);            // test al, al
            vec_chain_jcc(cb, 0x84, chain_fail_ats, &n_chain_fails); // jz: reject
            int32_t rel;
            rel = (int32_t)grow_at - (int32_t)(grow_jmp[0] + 4);
            memcpy(cb->buf + grow_jmp[0], &rel, 4);
            rel = (int32_t)grow_at - (int32_t)(grow_jmp[1] + 4);
            memcpy(cb->buf + grow_jmp[1], &rel, 4);
            rel = (int32_t)cb->len - (int32_t)(grow_skip + 4);
            memcpy(cb->buf + grow_skip, &rel, 4);
        }
        // chain load rows: part into their base gprs, bounds-checked
        if (plan.n_rb_loads > 0) {
            int cmp_slot = descending ? var_reg : end_reg;
            for (int k = 0; k < plan.n_rb_loads; k++) {
                int node = plan.rb_load_node[k];
                x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, cmp_slot * 8);
                x86_emit_cvttsd2si_gpr64(cb, X86_RCX, 1);    // rcx = bound
                x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(rb_home[node]));
                emit_u8(cb, 0x3B); emit_u8(cb, 0x48); emit_u8(cb, 0x24);
                // cmp ecx, [rax+36]: bound vs count
                vec_chain_jcc(cb, 0x87, chain_fail_ats, &n_chain_fails); // ja
                emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48);
                emit_u8(cb, 0x18);                            // rcx = array_part
                emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
                vec_chain_jcc(cb, 0x84, chain_fail_ats, &n_chain_fails);
                int gpr = (plan.n_srcs + k) == 0 ? VG_SRC0 : VG_SRC1;
                emit_u8(cb, gpr >= 8 ? 0x49 : 0x48);         // mov gpr, rcx
                emit_u8(cb, 0x89); emit_u8(cb, 0xC0 | (1 << 3) | (gpr & 7));
            }
        }
        // store row's array_part into the destination base
        if (plan.store_rowbase >= 0) {
            x86_emit_load_r64_rbp(cb, X86_RAX,
                    x86_slot_disp(rb_home[plan.store_rowbase]));
            x86_emit_load_r64_base(cb, VG_DST, X86_RAX,
                                    (int32_t)offsetof(Table, array_part));
        }
    }

    // resolve the array_part pointers from the incoming frame
    size_t cap_bail_at = (size_t)-1;
    int cap_field = -1;
    if (plan.dst_tbl >= 0) {
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, plan.dst_tbl * 8);
        x86_emit_clear_high16_rax(cb);
        x86_emit_load_r64_base(cb, VG_DST, X86_RAX, (int32_t)offsetof(Table, array_part));
    }
    for (int k = 0; k < plan.n_srcs; k++) {
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, plan.src_tbls[k] * 8);
        x86_emit_clear_high16_rax(cb);
        int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
        x86_emit_load_r64_base(cb, gpr, X86_RAX, (int32_t)offsetof(Table, array_part));
    }

    // reduce accumulates in a zeroed vector and folds the horizontal sum into the live-in scalar at exit
    if (plan.shape == JIT_VECSHAPE_REDUCE) {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, VX_ACC_SCALAR, plan.acc_slot * 8);
        if (avx) {
            // vpxor acc, acc, acc zero-loads all 4 lanes
            emit_u8(cb, 0xC4);
            emit_u8(cb, (uint8_t)((((VX_ACC >> 3) ^ 1) << 7) | (1 << 6) |
                                 (((VX_ACC >> 3) ^ 1) << 5) | 0x01));
            emit_u8(cb, (uint8_t)(((~VX_ACC & 0xF) << 3) | (1 << 2) | 0x01));
            emit_u8(cb, 0xEF);                                  // vpxor
            emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (VX_ACC & 7));
        } else {
            // sse2: xorpd zero
            emit_u8(cb, 0x66);
            x86_rex_rb(cb, VX_ACC, VX_ACC);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x57);
            emit_u8(cb, 0xC0 | ((VX_ACC & 7) << 3) | (VX_ACC & 7));
        }
    }
    if (plan.shape == JIT_VECSHAPE_COUNT)
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, VX_ACC, plan.acc_slot * 8);

    // trip count and element index; gate against the profitability minimum
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, end_reg * 8);   // xmm0 = end
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);   // xmm1 = start
    if (!descending) x86_emit_vsse_arith_rr(cb, 0x5C, 0, 1);   // subsd: end - start
    else             x86_emit_vsse_arith_rr(cb, 0x5C, 1, 0);   // subsd: start - end
    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);           // bits of 1.0
    x86_emit_vmovq_xmm_gpr(cb, 2, X86_RAX);                              // xmm2 = 1.0
    x86_emit_vsse_arith_rr(cb, 0x58, 0, 2);                    // + 1.0
    x86_emit_vcvttsd2si_gpr64(cb, VG_ACC, 0);                  // r14 = (int64)n
    // iter = start - 1: computed before any bail
    x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);
    x86_emit_vsse_arith_rr(cb, 0x5C, 1, 2);                   // subsd xmm1, 1.0
    x86_emit_vcvttsd2si_gpr64(cb, VG_ITER, 1);                // r15 = iter
    // a resumed loop (var > 1) must start at its first element
    {
        // rax = iter (mov rax, r15)
        emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF8);   // mov rax, r15
        if (plan.dst_tbl >= 0 || plan.store_rowbase >= 0) {        // rbx += rax*8
            emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x1C);
            emit_u8(cb, 0xC3);                                     // lea rbx, [rbx+rax*8]
        }
        int n_bases = plan.n_srcs + plan.n_rb_loads;               // frame + chains
        for (int k = 0; k < n_bases; k++) {                        // srcs += rax*8
            int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
            // lea gpr, [gpr + rax*8]: dest and base both extend (R+B bits),
            // so the resume offset lands in the iterating base itself
            uint8_t rex = (gpr >= 8 ? 0x4D : 0x48);
            emit_u8(cb, rex); emit_u8(cb, 0x8D);
            emit_u8(cb, 0x04 | ((gpr & 7) << 3));                  // modrm: reg=gpr, rm=SIB
            emit_u8(cb, 0xC0 | (gpr & 7));                          // sib: scale=8, idx=rax, base=gpr
        }
        // the leas above compute src+iter*8 into gpr itself (reg field = gpr)
    }
    // destination must already have capacity for every element the loop writes
    if (plan.dst_tbl >= 0) {
        int cmp_slot = descending ? var_reg : end_reg;
        cap_field = (int)offsetof(Table, array_capacity);
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, plan.dst_tbl * 8);
        x86_emit_clear_high16_rax(cb);
        x86_emit_load_r64_base(cb, X86_RAX, X86_RAX, cap_field);  // rax = capacity
        emit_u8(cb, 0x48); emit_u8(cb, 0x63); emit_u8(cb, 0xC0);  // movsxd rax, eax
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 1, cmp_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_RCX, 1);                  // rcx = bound
        emit_u8(cb, 0x48); emit_u8(cb, 0x39); emit_u8(cb, 0xC8);  // cmp rax, rcx
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                     // jl capacity bail
        cap_bail_at = cb->len;
        emit_i32(cb, 0);
    }
    // hoisted nodes: emitted before the trip gate so masked tails
    for (int i = 0; i < plan.n_nodes; i++) {
        if (plan.nodes[i].is_load || plan.nodes[i].is_counter) continue;
        if (plan.nodes[i].is_livein || plan.nodes[i].constant)
            emit_vec_node(cb, w, &plan, i, NULL, 0, &consts, fixups, &n_fx);
    }

    x86_emit_mov_r64_imm32(cb, X86_RAX, (uint64_t)plan.n_min);
    emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC6);  // cmp r14, rax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                     // jl short_trips
    size_t gate_patch = cb->len;
    emit_i32(cb, 0);

    // load lanes for the source tables
    int load_nodes[JIT_VEC_MAX_NODES];
    int n_loads = 0;
    for (int i = 0; i < plan.n_nodes; i++)
        if (plan.nodes[i].is_load) load_nodes[n_loads++] = i;

    // reduce 4x path
    int red_home[5] = { -1, -1, -1, -1, -1 };
    bool red_batched = avx && plan.shape == JIT_VECSHAPE_REDUCE &&
                       !descending && n_loads == 1 &&
                       plan.n_rb_loads == 0 &&
                       plan.red_term_node >= 0 &&
                       plan.nodes[plan.red_term_node].is_load;
    if (red_batched) {
        bool used[16] = { false };
        for (int i = 0; i < plan.n_nodes; i++) {
            if (kNodeXmm[i] >= 6) { red_batched = false; break; }  // low homes only
            if (plan.nodes[i].is_livein || plan.nodes[i].constant)
                used[kNodeXmm[i]] = true;                       // hoisted claims a home
        }
        int cand[6] = { 1, 2, 3, 4, 5, 6 };
        int n_free = 0;
        for (int c = 0; c < 6 && red_batched; c++)
            if (!used[cand[c]] && n_free < 5) red_home[n_free++] = cand[c];
        if (n_free < 5) red_batched = false;
    }

    // unroll decision: map/zip/fill/select try four chunks per pass with one fused tag test
    int unroll = 1;
    if (avx && (plan.shape == JIT_VECSHAPE_MAP || plan.shape == JIT_VECSHAPE_ZIP ||
                plan.shape == JIT_VECSHAPE_FILL ||
                (plan.shape == JIT_VECSHAPE_SELECT &&
                 plan.g_rhs_node >= 0 && plan.nodes[plan.g_rhs_node].constant)))
        unroll = 4;
    else if (red_batched)
        unroll = 4;
    int alt_map[3][JIT_VEC_MAX_NODES];                      // per-node group 1..3 homes
    for (int g = 0; g < 3; g++)
        for (int i = 0; i < JIT_VEC_MAX_NODES; i++) alt_map[g][i] = -1;
    if (unroll > 1) {
        // alt-pool candidates, shape-aware: the tag check owns tmp(13)/qnan(8)/scratch(15)
        int pool[11]; int n_pool = 0;
        int cand[11] = { 9, 10, 11, 12, 14, 2, 3, 4, 5, 6, 7 };
        int n_cand = 11;
        if (plan.shape == JIT_VECSHAPE_SELECT) {
            cand[0] = 9; cand[1] = 10; cand[2] = 12; cand[3] = 14;
            cand[4] = 2; cand[5] = 3; cand[6] = 4; cand[7] = 5;
            n_cand = 8;                                       // drop 6, 7, 11
        }
        if (plan.shape == JIT_VECSHAPE_REDUCE) {
            cand[0] = 9; cand[1] = 10; cand[2] = 11;         // loads only; the
            n_cand = 3;                                      // splats sit low
        }
        int needed = 0;                                      // loads + computed nodes
        for (int i = 0; i < plan.n_nodes; i++) {
            if (plan.nodes[i].is_load) needed++;
            else if (!plan.nodes[i].is_livein && !plan.nodes[i].constant) needed++;
        }
        bool regs_fit = true;                                // default homes must be low
        for (int i = 0; i < plan.n_nodes; i++)
            if (kNodeXmm[i] >= 7) regs_fit = false;         // high nodes: collision risk
        for (int c = 0; regs_fit && c < n_cand; c++) {       // skip g0's own homes
            bool used = false;
            for (int i = 0; i < plan.n_nodes; i++) {
                // hoisted live-in/constant nodes keep their home register across the whole chunk loop
                if (kNodeXmm[i] == cand[c]) { used = true; break; }
            }
            if (!used) pool[n_pool++] = cand[c];
        }
        if (!regs_fit || needed * (unroll - 1) > n_pool) {
            if (!regs_fit || needed > n_pool) unroll = 1;     // 4x won't fit; try 2x
            else unroll = 2;
        }
        if (unroll == 2 && needed > n_pool) unroll = 1;
        while (unroll > 1 && needed * (unroll - 1) > n_pool) unroll--;
        if (unroll > 1) {
            int next = 0;
            for (int g = 1; g < unroll; g++) {                // group-major homes
                for (int i = 0; i < plan.n_nodes; i++) {
                    if (plan.nodes[i].is_livein || plan.nodes[i].constant) continue;
                    alt_map[g - 1][i] = pool[next++];         // loads and computes
                }
            }
        }
    }

    // reduce: splat the exactness constants once, before the chunk loop
    if (red_batched) {
        vec_splat_const(cb, w, red_home[0], 0x7FFFFFFFFFFFFFFFULL,
                        &consts, fixups, &n_fx);              // |term| mask
        vec_splat_const(cb, w, red_home[1], 0x433FFFFFFFFFFFFFULL,
                        &consts, fixups, &n_fx);              // 2^53-1 term bound
        vec_splat_const(cb, w, red_home[2], 0x4330000000000000ULL,
                        &consts, fixups, &n_fx);              // +2^52
        vec_splat_const(cb, w, red_home[3], 0xC330000000000000ULL,
                        &consts, fixups, &n_fx);              // -2^52
        vec_splat_const(cb, w, red_home[4], 0x431FFFFFFFFFFFFFULL,
                        &consts, fixups, &n_fx);              // 2^51-1 partial bound
    }

    // strength-reduced induction lanes: the base lanes are built once here
    bool has_counter = false;
    for (int i = 0; i < plan.n_nodes; i++)
        if (plan.nodes[i].is_counter) { has_counter = true; break; }
    bool counter_sr = (w == JIT_VEC_AVX2) && !descending && has_counter;
    int sr_advance_blob = -1;
    int sr_off_blob[3] = { -1, -1, -1 };
    if (counter_sr) {
        for (int g = 1; g < unroll && g <= 3; g++) {
            sr_off_blob[g - 1] = stage_dbl_splat_blob(&consts, (double)(g * vf));
            if (sr_off_blob[g - 1] < 0) { counter_sr = false; break; }
        }
        if (counter_sr) {
            sr_advance_blob = stage_dbl_splat_blob(&consts, (double)(unroll * vf));
            if (sr_advance_blob < 0) counter_sr = false;
        }
    }
    if (counter_sr)
        for (int i = 0; i < plan.n_nodes; i++) {
            if (!plan.nodes[i].is_counter) continue;
            emit_vec_node(cb, w, &plan, i, NULL, 0, &consts, fixups, &n_fx);
        }

    // vector chunk loop: while (r14 >= unroll * vf)
    size_t loop_top = cb->len;
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
    emit_u8(cb, (uint8_t)(unroll * vf));                       // cmp r14d, unroll*vf
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                      // jl chunks_done
    size_t chunks_done_patch = cb->len;
    emit_i32(cb, 0);

    // load lanes for every group before any store commits the region
    for (int g = 0; g < unroll; g++) {
        const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
        for (int i = 0; i < n_loads; i++) {
            int node = load_nodes[i];
            int base = vec_src_base_gpr(&plan, node);
            int xd = vec_node_reg(node, regmap);
            vec_load(cb, w, xd, base, g * vf * 8);
            if (descending) {
                // reverse lanes: element k of the chunk serves index iter+vf-1-k
                if (avx) {
                    // vperm2f128 swap halves then vpermilpd within halves
                    emit_u8(cb, 0xC4);
                    emit_u8(cb, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) | (1 << 5) | 0x03));
                    emit_u8(cb, (uint8_t)(((~(xd) & 0xF) << 3) | (1 << 2) | 0x01));
                    emit_u8(cb, 0x06);                             // vperm2f128
                    emit_u8(cb, 0xC0 | ((xd & 7) << 3) | (xd & 7));
                    emit_u8(cb, 0x01);                             // swap halves
                    // vpermilpd: swap within each 128 half
                    emit_u8(cb, 0xC4);
                    emit_u8(cb, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) | (1 << 5) | 0x02));
                    emit_u8(cb, (uint8_t)(((~(xd) & 0xF) << 3) | (1 << 2) | 0x01));
                    emit_u8(cb, 0x0D);                             // vpermilpd reg,reg
                    emit_u8(cb, 0xC0 | ((xd & 7) << 3) | (xd & 7));
                    emit_u8(cb, 0x05);                             // swap lanes 1<->0, 3<->2
                } else {
                    // shufpd xd, xd, 1 reverses the two lanes
                    emit_u8(cb, 0x66);
                    x86_rex_rb(cb, xd, xd);
                    emit_u8(cb, 0x0F); emit_u8(cb, 0xC6);
                    emit_u8(cb, 0xC0 | ((xd & 7) << 3) | (xd & 7));
                    emit_u8(cb, 0x01);
                }
            }
        }
    }

    // fused tag test across every loaded group: one branch per pass, not chunk
    if (unroll > 1) {
        int tag_regs[4 * JIT_VEC_MAX_NODES];
        int n_tag = 0;
        for (int g = 0; g < unroll; g++) {
            for (int i = 0; i < n_loads; i++) {
                if (g == 0) tag_regs[n_tag++] = kNodeXmm[load_nodes[i]];
                else       tag_regs[n_tag++] = alt_map[g - 1][load_nodes[i]];
            }
        }
        emit_vec_tag_check(cb, w, tag_regs, n_tag, &tag_fail_at);
    } else {
        emit_vec_tag_check(cb, w, load_nodes, n_loads, &tag_fail_at);
    }

    // per-group compute: only non-hoisted nodes remain (loads pre-read above)
    for (int g = 0; g < unroll; g++) {
        const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
        for (int i = 0; i < plan.n_nodes; i++) {
            if (!plan.nodes[i].is_counter) continue;             // induction first
            if (counter_sr) {
                if (g == 0) continue;       // the home register already holds the base
                vec_load_rip_raw(cb, w, VX_SCRATCH, sr_off_blob[g - 1], fixups, &n_fx);
                vex_pd_rrr(cb, 0x58, vec_node_reg(i, regmap), kNodeXmm[i],
                           VX_SCRATCH, 0x01);   // alt = base + [g*vf] lanes
                continue;
            }
            emit_vec_node(cb, w, &plan, i, regmap, g * vf, &consts, fixups, &n_fx);
        }
        for (int i = 0; i < plan.n_nodes; i++) {
            if (plan.nodes[i].is_load || plan.nodes[i].is_livein ||
                plan.nodes[i].constant || plan.nodes[i].is_counter) continue;
            emit_vec_node(cb, w, &plan, i, regmap, g * vf, &consts, fixups, &n_fx);
        }
    }

    // shape-specific effect, once per group; unrolled shapes commit per group
    if (plan.shape == JIT_VECSHAPE_MAP || plan.shape == JIT_VECSHAPE_ZIP ||
        plan.shape == JIT_VECSHAPE_FILL) {
        if (plan.store_value_node < 0) {                        // one value, both groups
            int v = VX_SCRATCH;
            if (plan.fill_const) {
                // folded pool constant: splat the literal directly
                uint64_t bits; double fv = plan.fill_const_value;
                memcpy(&bits, &fv, 8);
                vec_splat_const(cb, w, v, bits, &consts, fixups, &n_fx);
            } else {
                x86_emit_vmovsd_load_base(cb, abi->frame_reg, v, plan.fill_slot * 8);
            }
            if (descending) reverse_lanes(cb, w, v);
            for (int g = 0; g < unroll; g++)
                vec_store(cb, w, v, VG_DST, g * vf * 8);
        } else {
            for (int g = 0; g < unroll; g++) {
                const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
                int v = vec_node_reg(plan.store_value_node, regmap);
                if (descending) reverse_lanes(cb, w, v);
                vec_store(cb, w, v, VG_DST, g * vf * 8);
            }
        }
    } else if (plan.shape == JIT_VECSHAPE_SELECT) {
        // the fill value is group-invariant: build it once per pass
        bool hoisted_fill = plan.store_value_node < 0 && !plan.store_bool;
        if (hoisted_fill) {
            if (plan.fill_const) {
                uint64_t bits; double fv = plan.fill_const_value;
                memcpy(&bits, &fv, 8);
                vec_splat_const(cb, w, VX_SCRATCH, bits, &consts, fixups, &n_fx);
            } else {
                x86_emit_vmovsd_load_base(cb, abi->frame_reg, VX_SCRATCH,
                                         plan.fill_slot * 8);
            }
            if (descending) reverse_lanes(cb, w, VX_SCRATCH);
        }
        for (int g = 0; g < unroll; g++) {
            const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
            vec_cmp(cb, w, VX_MASK,
                    vec_node_reg(plan.g_lhs_node, regmap),
                    plan.g_rhs_node >= 0 ? kNodeXmm[plan.g_rhs_node] : VX_SCRATCH,
                    (uint8_t)plan.g_pred);
            int v = plan.store_value_node >= 0
                      ? vec_node_reg(plan.store_value_node, regmap)
                      : VX_SCRATCH;
            if (!hoisted_fill && plan.store_value_node < 0) {    // per-group fill
                if (plan.fill_const) {
                    uint64_t bits; double fv = plan.fill_const_value;
                    memcpy(&bits, &fv, 8);
                    vec_splat_const(cb, w, v, bits, &consts, fixups, &n_fx);
                } else {
                    x86_emit_vmovsd_load_base(cb, abi->frame_reg, v,
                                             plan.fill_slot * 8);
                }
                if (descending) reverse_lanes(cb, w, v);
            }
            if (plan.store_bool) {
                // t[i] = cond: materialize MAKE_BOOL bit patterns per lane
                bool_mask_to_bool(cb, w, VX_MASK, VX_SCRATCH, &consts, fixups, &n_fx);
                v = VX_SCRATCH;
                if (descending) reverse_lanes(cb, w, v);
            }
            if (descending && !plan.store_bool) reverse_lanes(cb, w, VX_MASK);
            int dst_disp = g * vf * 8;
            if (avx) {
                vec_load(cb, w, VX_DST_OLD, VG_DST, dst_disp);  // old bits
                // sign(mask)=1 (guard true) must keep the NEW value
                vex_blendvpd(cb, VX_ACC, VX_DST_OLD, v, VX_MASK); // masked select
                vec_store(cb, w, VX_ACC, VG_DST, dst_disp);
            } else {
                vec_load(cb, w, VX_DST_OLD, VG_DST, dst_disp);  // old bits
                // acc = (new & mask) | (~mask & old)
                vec_mov(cb, w, VX_ACC, v);                        // acc = new
                vec_op(cb, w, 0x54, VX_ACC, VX_MASK);             // acc &= mask
                vec_mov(cb, w, VX_ACC_SCALAR, VX_MASK);           // acc2 = mask
                vec_op(cb, w, 0x55, VX_ACC_SCALAR, VX_DST_OLD);   // acc2 = ~mask & old
                vec_op(cb, w, 0x56, VX_ACC, VX_ACC_SCALAR);       // acc |= acc2
                vec_store(cb, w, VX_ACC, VG_DST, dst_disp);      // store blended
            }
        }
    } else if (plan.shape == JIT_VECSHAPE_COUNT) {
        vec_cmp(cb, w, VX_MASK,
                kNodeXmm[plan.g_lhs_node],
                plan.g_rhs_node >= 0 ? kNodeXmm[plan.g_rhs_node] : VX_SCRATCH,
                (uint8_t)plan.g_pred);
        vec_movmsk(cb, w, VX_MASK);                           // eax = lane bits
        // edx accumulates one per set lane; eax <= 0xF so 4 tests suffice
        emit_u8(cb, 0x31); emit_u8(cb, 0xD2);                 // xor edx, edx
        for (int lane = 0; lane < 4; lane++) {
            emit_u8(cb, 0xA9);                                 // test eax, 1<<lane
            emit_u32(cb, 1u << lane);
            emit_u8(cb, 0x74); emit_u8(cb, 0x02);              // jz +2 (inc edx is 2 bytes)
            emit_u8(cb, 0xFF); emit_u8(cb, 0xC2);              // inc edx
        }
        // fold edx into the double accumulator: tmp = (double)edx; acc += tmp
        emit_u8(cb, 0x89); emit_u8(cb, 0xD0);                  // mov eax, edx
        if (avx) {
            esc_cvtsi2sd(cb, VX_TMP, X86_RAX);                // VEX cvtsi2sd
        } else {
            emit_u8(cb, 0xF2);
            x86_rex_r(cb, VX_TMP);                             // extends the xmm dest
            emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);              // cvtsi2sd tmp, eax
            emit_u8(cb, 0xC0 | ((VX_TMP & 7) << 3) | (X86_RAX & 7));  // reg=dst, rm=eax
        }
        vec_op_sd(cb, w, 0x58, VX_ACC, VX_TMP);                // addsd acc, hits
    } else if (plan.shape == JIT_VECSHAPE_REDUCE) {
        if (red_batched) {
            // batched exactness: one combined verdict for all four chunks
            int h_abs = red_home[0], h_max = red_home[1];
            int h_p52 = red_home[2], h_n52 = red_home[3];
            int term0 = kNodeXmm[plan.red_term_node];
            // magnitude: |term| < 2^53-1 on every lane (nlt = bad)
            vec_and_rrr(cb, w, VX_SCRATCH, term0, h_abs);       // |t0| lanes
            vec_cmp(cb, w, VX_LANES, VX_SCRATCH, h_max, 5);      // bad lanes
            for (int g = 1; g < unroll; g++) {
                int term = alt_map[g - 1][plan.red_term_node];
                vec_and_rrr(cb, w, VX_SCRATCH, term, h_abs);
                vec_cmp(cb, w, VX_TMP, VX_SCRATCH, h_max, 5);
                vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            }
            // integer-ness: (t + 2^52) - 2^52 == t on every lane (neq = bad)
            for (int g = 0; g < unroll; g++) {
                int term = (g == 0) ? term0 : alt_map[g - 1][plan.red_term_node];
                vec_op_rrr(cb, w, 0x58, VX_SCRATCH, term, h_p52);   // t + 2^52
                vec_op_rrr(cb, w, 0x58, VX_SCRATCH, VX_SCRATCH, h_n52); // - 2^52
                vec_cmp(cb, w, VX_TMP, VX_SCRATCH, term, 4);     // roundtrip neq t
                vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            }
            vec_movmsk(cb, w, VX_LANES);                          // eax = bad bits
            emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                  // test eax, eax
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz scalar_fail
            reduce_fail_ats[n_reduce_fails++] = cb->len;
            emit_i32(cb, 0);

            // fold the four chunks and commit into the lane accumulator
            int h_bound = red_home[4];
            int term1 = alt_map[0][plan.red_term_node];
            int term2 = alt_map[1][plan.red_term_node];
            int term3 = alt_map[2][plan.red_term_node];
            vec_op_rrr(cb, w, 0x58, VX_SCRATCH, term0, term1);     // p = t0 + t1
            vec_and_rrr(cb, w, VX_TMP, VX_SCRATCH, h_abs);        // |p|
            vec_cmp(cb, w, VX_TMP, VX_TMP, h_bound, 5);           // nlt: bad
            vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            vec_op_rrr(cb, w, 0x58, VX_SCRATCH, VX_SCRATCH, term2);  // p += t2
            vec_and_rrr(cb, w, VX_TMP, VX_SCRATCH, h_abs);
            vec_cmp(cb, w, VX_TMP, VX_TMP, h_bound, 5);
            vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            vec_op_rrr(cb, w, 0x58, VX_SCRATCH, VX_SCRATCH, term3);  // p += t3
            vec_and_rrr(cb, w, VX_TMP, VX_SCRATCH, h_abs);
            vec_cmp(cb, w, VX_TMP, VX_TMP, h_bound, 5);
            vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            vec_op_rrr(cb, w, 0x58, VX_SCRATCH, VX_ACC, VX_SCRATCH);  // p = acc + p
            vec_and_rrr(cb, w, VX_TMP, VX_SCRATCH, h_abs);
            vec_cmp(cb, w, VX_TMP, VX_TMP, h_bound, 5);
            vec_or_rrr(cb, w, VX_LANES, VX_LANES, VX_TMP);
            vec_movmsk(cb, w, VX_LANES);                          // final verdict
            emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                  // test eax, eax
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz scalar_fail
            reduce_fail_ats[n_reduce_fails++] = cb->len;
            emit_i32(cb, 0);
            vec_mov(cb, w, VX_ACC, VX_SCRATCH);                  // acc = bounded
        } else {
        // exact integer sum: both groups' terms checked, then committed together
        uint64_t max_int = 0x433FFFFFFFFFFFFFULL;              // 2^53-1
        int lanes_all = (1 << vf) - 1;
        for (int g = 0; g < unroll; g++) {
            const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
            int term = vec_node_reg(plan.red_term_node, regmap);
            vec_splat_const(cb, w, VX_TMP, 0x7FFFFFFFFFFFFFFFULL, &consts, fixups, &n_fx);
            vec_mov(cb, w, VX_SCRATCH, term);
            vec_op(cb, w, 0x54, VX_SCRATCH, VX_TMP);            // |term| lanes
            vec_splat_const(cb, w, VX_TMP, max_int, &consts, fixups, &n_fx);
            vec_cmp(cb, w, VX_TMP, VX_SCRATCH, VX_TMP, 1);      // lt: |term| < 2^53-1
            vec_movmsk(cb, w, VX_TMP);                          // eax
            emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)lanes_all);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz scalar_fail
            reduce_fail_ats[n_reduce_fails++] = cb->len;
            emit_i32(cb, 0);
            // integer-ness: t = (term + 2^52) - 2^52 must equal term
            uint64_t magic = 0x4330000000000000ULL;              // 2^52
            vec_splat_const(cb, w, VX_TMP, magic, &consts, fixups, &n_fx);
            vec_mov(cb, w, VX_SCRATCH, term);
            vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);            // term + 2^52
            vec_splat_const(cb, w, VX_TMP, 0xC330000000000000ULL, &consts, fixups, &n_fx);
            vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);            // (t) - 2^52
            vec_cmp(cb, w, VX_TMP, VX_SCRATCH, term, 0);        // eq: rounded back?
            vec_movmsk(cb, w, VX_TMP);
            emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)lanes_all);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz scalar_fail
            reduce_fail_ats[n_reduce_fails++] = cb->len;
            emit_i32(cb, 0);
        }

        // checks passed for every lane of every group: the pass may commit
        for (int g = 0; g < unroll; g++) {
            const int* regmap = (g == 0) ? NULL : alt_map[g - 1];
            int term = vec_node_reg(plan.red_term_node, regmap);
            // lane-bound: |acc + term| < 2^51-1 keeps the exit fold exact
            vec_splat_const(cb, w, VX_TMP, 0x7FFFFFFFFFFFFFFFULL, &consts, fixups, &n_fx);
            vec_mov(cb, w, VX_SCRATCH, term);
            vec_op(cb, w, 0x58, VX_SCRATCH, VX_ACC);            // term + acc
            vec_op(cb, w, 0x54, VX_SCRATCH, VX_TMP);            // |term + acc|
            vec_splat_const(cb, w, VX_TMP, 0x431FFFFFFFFFFFFFULL, &consts, fixups, &n_fx);
            vec_cmp(cb, w, VX_TMP, VX_SCRATCH, VX_TMP, 1);      // lt: good lanes
            vec_movmsk(cb, w, VX_TMP);
            emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)lanes_all);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz scalar_fail
            reduce_fail_ats[n_reduce_fails++] = cb->len;
            emit_i32(cb, 0);
            vec_op(cb, w, 0x58, VX_ACC, term);                  // acc += term
        }
        }
    } else if (plan.shape == JIT_VECSHAPE_SEARCH) {
        vec_cmp(cb, w, VX_MASK,
                kNodeXmm[plan.g_lhs_node],
                plan.g_rhs_node >= 0 ? kNodeXmm[plan.g_rhs_node] : VX_SCRATCH,
                (uint8_t)plan.g_pred);
        vec_movmsk(cb, w, VX_MASK);                           // eax = hit bits
        emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                  // test eax, eax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                  // jz advance
        size_t no_hit_at = cb->len;
        emit_i32(cb, 0);
        // first hit in iteration order
        emit_u8(cb, 0x0F); emit_u8(cb, 0xBC); emit_u8(cb, 0xC0);  // bsf eax, eax
        // element index = iter + lane; r15 is the 0-based element base
        emit_u8(cb, 0x48); emit_u8(cb, 0x63); emit_u8(cb, 0xC8);  // movsxd rcx, eax
        emit_u8(cb, 0x4C); emit_u8(cb, 0x03); emit_u8(cb, 0xF9);  // add r15, rcx
        if (plan.hit_kind == JIT_VECHIT_COUNTER) {
            // res = (double)(idx + 1): the 1-based counter value at the hit
            emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC7);  // inc r15
            if (avx) {
                esc_cvtsi2sd(cb, VX_ACC, X86_R15);              // VEX cvtsi2sd
            } else {
                emit_u8(cb, 0xF2); emit_u8(cb, 0x49);
                emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
                emit_u8(cb, 0xC0 | (VX_ACC << 3) | 7);          // cvtsi2sd acc, r15
            }
        } else if (plan.hit_kind == JIT_VECHIT_CONST) {
            uint64_t bits; double v = plan.hit_const; memcpy(&bits, &v, 8);
            x86_emit_movabs_rax(cb, bits);
            if (avx) x86_emit_vmovq_xmm_gpr(cb, VX_ACC, X86_RAX); // VEX: clean
            else     x86_emit_movq_xmm_rax(cb, VX_ACC);
        } else {
            // res = src[idx]: the element that triggered the hit
            int base = (plan.hit_tbl == plan.src_tbls[0] && plan.n_srcs > 0)
                     ? VG_SRC0 : VG_SRC1;
            // lea rax, [base + r15*8]: 48/49 8D 44 FD 00 needs care for r12+ bases
            uint8_t rex = (base >= 8 ? 0x49 : 0x48) | 0x02;    // rex.x for r15
            emit_u8(cb, rex); emit_u8(cb, 0x8D);
            emit_u8(cb, 0x04 | (0xFD & 0xFF));                  // modrm: rm=SIB
            emit_u8(cb, (3 << 6) | (7 << 3) | (base & 7));      // sib scale=8, idx=r15
            // load through rax: vmovsd/movsd acc, [rax]
            if (avx) {
                emit_u8(cb, 0xC5);
                emit_u8(cb, (uint8_t)(0xF8 | (((~(VX_ACC >> 3)) & 1) << 7) | 0x03));
                emit_u8(cb, 0x10);
                emit_u8(cb, 0x00 | ((VX_ACC & 7) << 3));
            } else {
                emit_u8(cb, 0xF2);
                x86_rex_r(cb, VX_ACC);
                emit_u8(cb, 0x0F); emit_u8(cb, 0x10);
                emit_u8(cb, 0x00 | ((VX_ACC & 7) << 3));
            }
        }
        // jump to the found exit with idx in r15
        emit_u8(cb, 0xE9);
        found_patch = cb->len;
        emit_i32(cb, 0);
        // no-hit path continues to the advance code below
        search_no_hit_at = no_hit_at;                     // patch to advance label
    }

    // advance: iter += unroll*vf; trip -= unroll*vf; table bases += unroll*vf
    size_t advance_label = cb->len;
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC7);
    emit_u8(cb, (uint8_t)(unroll * vf));                       // add r15, unroll*vf
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
    emit_u8(cb, (uint8_t)(unroll * vf));                       // sub r14, unroll*vf
    if (plan.dst_tbl >= 0 || plan.store_rowbase >= 0) {         // dst base += u*vf*8
        emit_u8(cb, 0x48); emit_u8(cb, 0x81); emit_u8(cb, 0xC3);
        emit_i32(cb, unroll * vf * 8);
    }
    for (int k = 0; k < plan.n_srcs + plan.n_rb_loads; k++) {    // src bases
        int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
        emit_u8(cb, gpr >= 8 ? 0x49 : 0x48);
        emit_u8(cb, 0x81); emit_u8(cb, 0xC0 | (gpr & 7));
        emit_i32(cb, unroll * vf * 8);
    }
    if (counter_sr) {                                          // induction lanes
        for (int i = 0; i < plan.n_nodes; i++) {
            if (!plan.nodes[i].is_counter) continue;
            vec_load_rip_raw(cb, w, VX_SCRATCH, sr_advance_blob, fixups, &n_fx);
            vex_pd_rrr(cb, 0x58, kNodeXmm[i], kNodeXmm[i],
                       VX_SCRATCH, 0x01);   // base += [unroll*vf] lanes
        }
    }
    emit_u8(cb, 0xE9);                                         // jmp loop_top
    int32_t back_rel = (int32_t)loop_top - (int32_t)(cb->len + 4);
    emit_i32(cb, back_rel);

    // chunks-done: fewer than unroll*vf elements remain, or a guard tripped
    size_t slow_exit = cb->len;
    bool tail_native = avx && !descending &&
                       (plan.shape == JIT_VECSHAPE_MAP ||
                        plan.shape == JIT_VECSHAPE_ZIP ||
                        plan.shape == JIT_VECSHAPE_FILL ||
                        plan.shape == JIT_VECSHAPE_REDUCE);
    size_t tail_tag_at = (size_t)-1;                 // tagged tail lane -> resume
    size_t tail_red_fails[8];                        // tail exactness -> resume
    int n_tail_red_fails = 0;
    size_t tail_exhausted_patch = (size_t)-1;
    if (tail_native) {
        // stage the lane masks: full plus 1..vf-1 active lanes
        int full_blob = atomic_full_blob;
        int blob[3] = { atomic_lane_blob[0], atomic_lane_blob[1],
                        atomic_lane_blob[2] };
        if (full_blob < 0 && consts.raw_count + 4 <= VEC_MAX_CONSTS) {
            uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
            for (int k = 0; k < 4; k++) consts.raw[consts.raw_count][k] = ones;
            full_blob = consts.raw_count++;
            for (int m = 0; m < 3 && vf > m + 1; m++) {
                for (int k = 0; k < 4; k++)
                    consts.raw[consts.raw_count][k] = (k <= m) ? ones : 0ULL;
                blob[m] = consts.raw_count++;
            }
        }
        if (full_blob >= 0 && (vf < 2 || (blob[0] >= 0 && blob[1] >= 0 && blob[2] >= 0))) {
            // ymm8 holds the tail lane mask
            size_t tail_top = cb->len;
            emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6); // test r14d
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                   // jz exhausted
            tail_exhausted_patch = cb->len;
            emit_i32(cb, 0);
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
            emit_u8(cb, (uint8_t)vf);                                // cmp r14d, vf
            emit_u8(cb, 0x0F); emit_u8(cb, 0x8D);                    // jge full
            size_t m_full = cb->len; emit_i32(cb, 0);
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
            emit_u8(cb, 0x01);                                       // cmp r14d, 1
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                    // je one
            size_t m1 = cb->len; emit_i32(cb, 0);
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
            emit_u8(cb, 0x02);                                       // cmp r14d, 2
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                    // je two
            size_t m2 = cb->len; emit_i32(cb, 0);
            vec_load_rip_raw(cb, w, 8, blob[2], fixups, &n_fx);     // 3 lanes
            emit_u8(cb, 0xE9);                                       // jmp done
            size_t j3 = cb->len; emit_i32(cb, 0);
            size_t m1_at = cb->len;
            vec_load_rip_raw(cb, w, 8, blob[0], fixups, &n_fx);      // 1 lane
            emit_u8(cb, 0xE9);
            size_t j1 = cb->len; emit_i32(cb, 0);
            size_t m2_at = cb->len;
            vec_load_rip_raw(cb, w, 8, blob[1], fixups, &n_fx);     // 2 lanes
            emit_u8(cb, 0xE9);
            size_t j2 = cb->len; emit_i32(cb, 0);
            size_t full_at = cb->len;
            vec_load_rip_raw(cb, w, 8, full_blob, fixups, &n_fx);
            size_t mdone = cb->len;                                  // done:
            {
                int32_t r;
                r = (int32_t)mdone - (int32_t)(j3 + 4); memcpy(cb->buf + j3, &r, 4);
                r = (int32_t)mdone - (int32_t)(j1 + 4); memcpy(cb->buf + j1, &r, 4);
                r = (int32_t)mdone - (int32_t)(j2 + 4); memcpy(cb->buf + j2, &r, 4);
                r = (int32_t)full_at - (int32_t)(m_full + 4);
                memcpy(cb->buf + m_full, &r, 4);
                r = (int32_t)m1_at - (int32_t)(m1 + 4);
                memcpy(cb->buf + m1, &r, 4);
                r = (int32_t)m2_at - (int32_t)(m2 + 4);
                memcpy(cb->buf + m2, &r, 4);
            }
            // masked chunk: load lanes with the mask in place
            for (int i = 0; i < n_loads; i++) {
                int node = load_nodes[i];
                int base = vec_src_base_gpr(&plan, node);
                int xd = vec_node_reg(node, NULL);
                // vmaskmovpd xd, ymm8, [base]
                emit_u8(cb, 0xC4);
                emit_u8(cb, (uint8_t)((((xd >> 3) ^ 1) << 7) | (1 << 6) |
                                     (((base >> 3) ^ 1) << 5) | 0x02));
                emit_u8(cb, (uint8_t)((~8 & 0xF) << 3) | (1 << 2) | 0x01);
                emit_u8(cb, 0x2D);
                emit_u8(cb, 0x00 | ((xd & 7) << 3) | (base & 7));
            }
            emit_vec_tag_check(cb, w, load_nodes, n_loads, &tail_tag_at);
            for (int i = 0; i < plan.n_nodes; i++) {                 // graph
                if (!plan.nodes[i].is_counter) continue;
                emit_vec_node(cb, w, &plan, i, NULL, 0, &consts, fixups, &n_fx);
            }
            for (int i = 0; i < plan.n_nodes; i++) {
                if (plan.nodes[i].is_load || plan.nodes[i].is_livein ||
                    plan.nodes[i].constant || plan.nodes[i].is_counter) continue;
                emit_vec_node(cb, w, &plan, i, NULL, 0, &consts, fixups, &n_fx);
            }
            // effect: masked store, or the checked reduce commit
            if (plan.shape == JIT_VECSHAPE_REDUCE) {
                int term = vec_node_reg(plan.red_term_node, NULL);
                uint64_t max_int = 0x433FFFFFFFFFFFFFULL;
                vec_splat_const(cb, w, VX_TMP, 0x7FFFFFFFFFFFFFFFULL,
                                &consts, fixups, &n_fx);
                vec_mov(cb, w, VX_SCRATCH, term);
                vec_op(cb, w, 0x54, VX_SCRATCH, VX_TMP);            // |term|
                vec_splat_const(cb, w, VX_TMP, max_int, &consts, fixups, &n_fx);
                vec_cmp(cb, w, VX_TMP, VX_SCRATCH, VX_TMP, 1);      // lt: good
                vec_movmsk(cb, w, VX_TMP);
                emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)((1 << vf) - 1));
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz resume
                tail_red_fails[n_tail_red_fails++] = cb->len;
                emit_i32(cb, 0);
                vec_splat_const(cb, w, VX_TMP, 0x4330000000000000ULL,
                                &consts, fixups, &n_fx);
                vec_mov(cb, w, VX_SCRATCH, term);
                vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);            // t + 2^52
                vec_splat_const(cb, w, VX_TMP, 0xC330000000000000ULL,
                                &consts, fixups, &n_fx);
                vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);            // - 2^52
                vec_cmp(cb, w, VX_TMP, VX_SCRATCH, term, 0);        // eq: rounded
                vec_movmsk(cb, w, VX_TMP);
                emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)((1 << vf) - 1));
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz resume
                tail_red_fails[n_tail_red_fails++] = cb->len;
                emit_i32(cb, 0);
                vec_splat_const(cb, w, VX_TMP, 0x7FFFFFFFFFFFFFFFULL,
                                &consts, fixups, &n_fx);
                vec_mov(cb, w, VX_SCRATCH, term);
                vec_op(cb, w, 0x58, VX_SCRATCH, VX_ACC);            // t + acc
                vec_op(cb, w, 0x54, VX_SCRATCH, VX_TMP);            // |t + acc|
                vec_splat_const(cb, w, VX_TMP, 0x431FFFFFFFFFFFFFULL,
                                &consts, fixups, &n_fx);
                vec_cmp(cb, w, VX_TMP, VX_SCRATCH, VX_TMP, 1);      // lt: good
                vec_movmsk(cb, w, VX_TMP);
                emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)((1 << vf) - 1));
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);               // jnz resume
                tail_red_fails[n_tail_red_fails++] = cb->len;
                emit_i32(cb, 0);
                vec_op(cb, w, 0x58, VX_ACC, term);                  // acc += t
            } else {
                int v = VX_SCRATCH;
                if (plan.store_value_node < 0) {
                    if (plan.fill_const) {
                        uint64_t bits; double fv = plan.fill_const_value;
                        memcpy(&bits, &fv, 8);
                        vec_splat_const(cb, w, v, bits, &consts, fixups, &n_fx);
                    } else {
                        x86_emit_vmovsd_load_base(cb, abi->frame_reg, v,
                                                  plan.fill_slot * 8);
                    }
                } else {
                    v = vec_node_reg(plan.store_value_node, NULL);
                }
                // vmaskmovpd [rbx], ymm8, v — masked store
                emit_u8(cb, 0xC4);
                emit_u8(cb, (uint8_t)((((v >> 3) ^ 1) << 7) | (1 << 6) |
                                     (((VG_DST >> 3) ^ 1) << 5) | 0x02));
                emit_u8(cb, (uint8_t)(((~8 & 0xF) << 3) | (1 << 2) | 0x01));
                emit_u8(cb, 0x2F);
                emit_u8(cb, 0x00 | ((v & 7) << 3) | (VG_DST & 7));
            }
            // advance by min(r14d, vf) and loop
            emit_u8(cb, 0x44); emit_u8(cb, 0x89); emit_u8(cb, 0xF1); // mov ecx, r14d
            emit_u8(cb, 0x83); emit_u8(cb, 0xF9); emit_u8(cb, (uint8_t)vf);
            emit_u8(cb, 0x7E); emit_u8(cb, 0x05);                    // jle +5
            emit_u8(cb, 0xB9); emit_u32(cb, (uint32_t)vf);          // mov ecx, vf
            emit_u8(cb, 0x49); emit_u8(cb, 0x01); emit_u8(cb, 0xCF); // r15 += rcx
            emit_u8(cb, 0x49); emit_u8(cb, 0x29); emit_u8(cb, 0xCE); // r14 -= rcx
            if (plan.dst_tbl >= 0 || plan.store_rowbase >= 0) {
                emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x1C);
                emit_u8(cb, 0xCB);                                   // lea rbx,[rbx+rcx*8]
            }
            for (int k = 0; k < plan.n_srcs + plan.n_rb_loads; k++) {
                int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
                emit_u8(cb, gpr >= 8 ? 0x4D : 0x48);   // lea gpr,[gpr+rcx*8]
                emit_u8(cb, 0x8D);
                emit_u8(cb, 0x04 | ((gpr & 7) << 3));
                emit_u8(cb, 0xC0 | (1 << 3) | (gpr & 7));
            }
            emit_u8(cb, 0xE9);                                       // jmp tail_top
            {
                int32_t r = (int32_t)tail_top - (int32_t)(cb->len + 4);
                emit_i32(cb, r);
            }
        } else {
            tail_native = false;
        }
    }
    if (!tail_native) {
        emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);   // test r14d, r14d
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                     // jnz real_bail
        exhausted_patch = cb->len;
        emit_i32(cb, 0);
    }
    size_t exhausted_pos = cb->len;
    // exhausted: var = iter + 1 = end + 1, the value a finished loop leaves
    if (plan.store_rowbase >= 0) {                             // row count sync
        emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF9);  // mov ecx, r15
        vec_emit_count_sync(cb, rb_home[plan.store_rowbase]);
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = final counter
    if (plan.shape == JIT_VECSHAPE_REDUCE) {
        vec_fold_reduce(cb, w, avx);                            // scalar += lanes
        vec_store_reg(cb, abi, VX_ACC_SCALAR, plan.acc_slot);   // regs[acc] = total
    } else if (plan.shape == JIT_VECSHAPE_COUNT) {
        vec_store_reg(cb, abi, VX_ACC, plan.acc_slot);         // regs[acc] = total
    }
    // completed: restore and return 0.0 (no fallback)
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    if (avx) vex_zero_upper(cb);
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)
    emit_leave_ret(cb, abi, base_frame);
    size_t real_bail = cb->len;
    // var = iter + 1: the counter value the scalar loop should resume at
    if (plan.store_rowbase >= 0) {                             // row count sync
        emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF9);  // mov ecx, r15
        vec_emit_count_sync(cb, rb_home[plan.store_rowbase]);
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = resume point
    if (plan.shape == JIT_VECSHAPE_REDUCE) {
        vec_fold_reduce(cb, w, avx);                            // scalar += lanes
        vec_store_reg(cb, abi, VX_ACC_SCALAR, plan.acc_slot);   // regs[acc] partial
    } else if (plan.shape == JIT_VECSHAPE_COUNT) {
        vec_store_reg(cb, abi, VX_ACC, plan.acc_slot);         // regs[acc] partial
    }
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    if (avx) vex_zero_upper(cb);                               // avoid avx-sse traps
    // a rip-relative load of 1.0
    size_t one_at = x86_emit_vmovsd_load_rip(cb, 0);              // vmovsd xmm0, [rip+d32]
    if (n_fx < VEC_MAX_FIXUPS) {
        uint64_t one_bits = 0x3FF0000000000000ULL;
        int slot = vec_stage_const(&consts, one_bits);
        if (slot >= 0) fixups[n_fx++] = (VecRipFixup){ one_at, one_bits, -1 };
    }
    emit_leave_ret(cb, abi, base_frame);

    // found exit (search): result in xmm7, element idx (+1) in r15
    size_t found_exit = cb->len;
    vec_store_reg(cb, abi, VX_ACC, plan.acc_slot);              // regs[hit] = result
    // var = last executed counter value
    emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);  // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);
    // jump to the shared restore sequence
    emit_u8(cb, 0xE9);
    size_t found_to_ret = cb->len;
    emit_i32(cb, 0);

    // normal exit: loop exhausted; accumulators and var go back to the frame
    if (plan.shape == JIT_VECSHAPE_REDUCE) {
        vec_fold_reduce(cb, w, avx);                            // scalar += lanes
        vec_store_reg(cb, abi, VX_ACC_SCALAR, plan.acc_slot);   // regs[acc] = total
    } else if (plan.shape == JIT_VECSHAPE_COUNT) {
        vec_store_reg(cb, abi, VX_ACC, plan.acc_slot);
    }
    // var = iter + trip_left + 1: end + 1 on full exhaustion
    if (plan.store_rowbase >= 0) {                            // row count sync
        emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x0C);
        emit_u8(cb, 0x37);                                   // lea rcx, [r15+r14]
        vec_emit_count_sync(cb, rb_home[plan.store_rowbase]);
    }
    emit_u8(cb, 0x4C); emit_u8(cb, 0x8D); emit_u8(cb, 0x04);
    emit_u8(cb, 0x37);                                        // lea rax, [r15+r14]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);  // inc rax
    esc_cvtsi2sd(cb, 0, X86_RAX);                               // vcvtsi2sd (no sse stall)
    vec_store_reg(cb, abi, 0, var_reg);

    // shared restore/return: completed, so xmm0 = 0.0
    size_t shared_ret = cb->len;
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    if (avx) vex_zero_upper(cb);
    emit_leave_ret(cb, abi, base_frame);

    // chain-fail stub
    size_t chain_bail_stub = cb->len;
    if (n_chain_fails > 0) {
        x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
        x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
        x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
        x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
        x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
        if (avx) vex_zero_upper(cb);
        emit_u8(cb, 0xF2); emit_u8(cb, 0x0F); emit_u8(cb, 0x10);   // movsd xmm0,[rip]
        emit_u8(cb, 0x05);
        size_t one_at2 = cb->len;
        emit_i32(cb, 0);
        if (n_fx < VEC_MAX_FIXUPS) {
            uint64_t one_bits = 0x3FF0000000000000ULL;
            vec_stage_const(&consts, one_bits);
            fixups[n_fx++] = (VecRipFixup){ one_at2, one_bits, -1 };
        }
        emit_leave_ret(cb, abi, base_frame);
    }

    // patch all pending branches
    {
        int32_t rel;
        rel = (int32_t)slow_exit - (int32_t)(gate_patch + 4);
        memcpy(cb->buf + gate_patch, &rel, 4);                // n < n_min -> scalar
        rel = (int32_t)slow_exit - (int32_t)(chunks_done_patch + 4);
        memcpy(cb->buf + chunks_done_patch, &rel, 4);         // r14 < vf -> scalar
        if (tag_fail_at != (size_t)-1) {                      // tagged lanes -> scalar
            rel = (int32_t)slow_exit - (int32_t)(tag_fail_at + 4);
            memcpy(cb->buf + tag_fail_at, &rel, 4);
        }
        if (cap_bail_at != (size_t)-1) {                      // insufficient capacity -> scalar
            rel = (int32_t)slow_exit - (int32_t)(cap_bail_at + 4);
            memcpy(cb->buf + cap_bail_at, &rel, 4);
        }
        if (exhausted_patch != (size_t)-1) {                  // r14 != 0: real remainder
            rel = (int32_t)real_bail - (int32_t)(exhausted_patch + 4);
            memcpy(cb->buf + exhausted_patch, &rel, 4);
        }
        for (int k = 0; k < n_reduce_fails; k++) {            // non-integer sum -> scalar
            rel = (int32_t)slow_exit - (int32_t)(reduce_fail_ats[k] + 4);
            memcpy(cb->buf + reduce_fail_ats[k], &rel, 4);
        }
        for (int k = 0; k < n_chain_fails; k++) {              // row-chain check
            rel = (int32_t)chain_bail_stub - (int32_t)(chain_fail_ats[k] + 4);
            memcpy(cb->buf + chain_fail_ats[k], &rel, 4);
        }
        if (tail_exhausted_patch != (size_t)-1) {              // tail drained
            rel = (int32_t)exhausted_pos - (int32_t)(tail_exhausted_patch + 4);
            memcpy(cb->buf + tail_exhausted_patch, &rel, 4);
        }
        if (tail_tag_at != (size_t)-1) {                       // tagged tail lane
            rel = (int32_t)real_bail - (int32_t)(tail_tag_at + 4);
            memcpy(cb->buf + tail_tag_at, &rel, 4);
        }
        for (int k = 0; k < n_tail_red_fails; k++) {            // tail exactness
            rel = (int32_t)real_bail - (int32_t)(tail_red_fails[k] + 4);
            memcpy(cb->buf + tail_red_fails[k], &rel, 4);
        }
        if (found_patch != (size_t)-1) {                       // search hit -> found
            rel = (int32_t)found_exit - (int32_t)(found_patch + 4);
            memcpy(cb->buf + found_patch, &rel, 4);
        }
        if (search_no_hit_at != (size_t)-1) {                  // no hit -> advance
            rel = (int32_t)advance_label - (int32_t)(search_no_hit_at + 4);
            memcpy(cb->buf + search_no_hit_at, &rel, 4);
        }
        rel = (int32_t)shared_ret - (int32_t)(found_to_ret + 4);
        memcpy(cb->buf + found_to_ret, &rel, 4);              // found -> restore
    }
    (void)advance_label;

    // staged constants and rip fixups
    vec_flush_consts(cb, &consts, fixups, n_fx);

    // the dispatcher's counter-write sync needs the store target
    info->vec_dst_tbl = plan.dst_tbl;
    info->vec_store_grows = plan.store_rowbase >= 0;      // kernel grows the row
    // the dispatcher proves the array part is the whole story
    info->vec_src_n = 0;
    for (int k = 0; k < plan.n_srcs && k < 3; k++) {
        info->vec_src_tbl[k] = plan.src_tbls[k];
        info->vec_src_n++;
    }
    if (plan.dst_tbl >= 0) {                                // writes need it too:
        bool listed = false;                                // shadowed stores vanish
        for (int k = 0; k < info->vec_src_n; k++)
            if (info->vec_src_tbl[k] == plan.dst_tbl) { listed = true; break; }
        if (!listed && info->vec_src_n < 3)
            info->vec_src_tbl[info->vec_src_n++] = plan.dst_tbl;
    }
    if (plan.store_rowbase >= 0 || plan.n_rb_loads > 0) {    // chain roots guard
        for (int i = 0; i < plan.n_nodes && info->vec_src_n < 6; i++) {
            if (!plan.nodes[i].is_rowbase || plan.nodes[i].rb_base_node >= 0)
                continue;                                    // root hops only
            int slot = plan.nodes[i].src_tbl;
            bool listed = false;
            for (int k = 0; k < info->vec_src_n; k++)
                if (info->vec_src_tbl[k] == slot) { listed = true; break; }
            if (!listed) info->vec_src_tbl[info->vec_src_n++] = slot;
        }
    }

    *out_fn = (void*)(cb->buf + mark);
    return true;
}