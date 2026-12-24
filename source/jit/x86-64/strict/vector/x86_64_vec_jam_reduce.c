// source/jit/x86-64/strict/vector/x86_64_vec_jam_reduce.c
// Jam-reduce (nested block reduce) kernel emitter
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"

// emits a near jcc and records its patch site; 0F 8x rel32
size_t jr_jcc(CodeBuf* b, uint8_t op) {
    emit_u8(b, 0x0F);
    emit_u8(b, op);
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

void jr_bail(Jr* j, size_t at) {
    if (j->nb < JR_MAX_BAILS) j->bails[j->nb++] = at;
}

// records a bail from before the kernel state settled
void early_bail(Jr* j, size_t at) {
    if (j->n_early < 8) j->early[j->n_early++] = at;
}

void jr_patch(CodeBuf* b, size_t at, size_t target) {
    int32_t rel = (int32_t)target - (int32_t)(at + 4);
    memcpy(b->buf + at, &rel, 4);
}

// emits a near jmp; returns the rel32 patch site
size_t jr_jmp(CodeBuf* b) {
    emit_u8(b, 0xE9);
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

// vpxor dst, dst, dst — zero all 256 bits
void jr_vpxor(CodeBuf* b, int dst) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((dst >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~dst & 0xF) << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0xEF);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (dst & 7));
}

// vmovupd dst, [base + idx*1 + disp32] — unaligned 256-bit load
void jr_vmovupd_load(CodeBuf* b, int dst, int base, int idx, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) |      // R: reg field
                         (((idx >> 3) ^ 1) << 6) |        // X: SIB index
                         (((base >> 3) ^ 1) << 5) |        // B: SIB base
                         0x01));                            // m-mmmm: 0F
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));   // vvvv=1111, L=1, pp=66
    emit_u8(b, 0x10);
    emit_u8(b, 0x84 | ((dst & 7) << 3) | 0x04);            // mod=10, rm=SIB
    emit_u8(b, (uint8_t)((idx & 7) << 3) | (base & 7));    // scale 1
    emit_i32(b, disp);
}

// vmovupd [base + idx*1 + disp32], src — unaligned 256-bit store
void jr_vmovupd_store(CodeBuf* b, int src, int base, int idx, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) |
                         (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) |
                         0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x11);
    emit_u8(b, 0x84 | ((src & 7) << 3) | 0x04);
    emit_u8(b, (uint8_t)((idx & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// vmaskmovpd dst, mask, [base + idx*1 + disp32] — masked load (0F38.W0 2D):
// faulting is suppressed for masked-out lanes and they read as 0.0
void jr_vmaskmovpd_load(CodeBuf* b, int dst, int mask, int base, int idx,
                               int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) |
                         (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x02)); // m-mmmm: 0F38
    emit_u8(b, (uint8_t)(((~mask & 0xF) << 3) | (1 << 2) | 0x01)); // vvvv=mask
    emit_u8(b, 0x2D);
    emit_u8(b, 0x84 | ((dst & 7) << 3) | 0x04);
    emit_u8(b, (uint8_t)((idx & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// vmaskmovpd [base + idx*1 + disp32], src, mask — masked store (0F38.W0 2F):
// only lanes selected by the mask are written
void jr_vmaskmovpd_store(CodeBuf* b, int src, int mask, int base, int idx,
                                int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) |
                         (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x02)); // m-mmmm: 0F38
    emit_u8(b, (uint8_t)(((~mask & 0xF) << 3) | (1 << 2) | 0x01)); // vvvv=mask
    emit_u8(b, 0x2F);
    emit_u8(b, 0x84 | ((src & 7) << 3) | 0x04);
    emit_u8(b, (uint8_t)((idx & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// vptest a, a — ZF set when the operand is all zeroes
void jr_vptest(CodeBuf* b, int a) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((a >> 3) ^ 1) << 7) | (1 << 6) |
                         (((a >> 3) ^ 1) << 5) | 0x02));    // m=0F38
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x17);
    emit_u8(b, 0xC0 | ((a & 7) << 3) | (a & 7));
}

// mov dst, [base + idx*8]
void jr_load_r64_idx8(CodeBuf* b, int dst, int base, int idx) {
    uint8_t rex = (uint8_t)(0x48 | (dst >= 8 ? 0x04 : 0) |
                            (idx >= 8 ? 0x02 : 0) | (base >= 8 ? 0x01 : 0));
    emit_u8(b, rex);
    emit_u8(b, 0x8B);
    emit_u8(b, (uint8_t)(0x04 | ((dst & 7) << 3)));        // mod=00, rm=SIB
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
}

// vmovsd xmm, [base + idx*8] — the vex form zero-extends the upper half, so
// the 256-bit kernel never pays a legacy-sse dirty-upper transition stall
void jr_vmovsd_idx8(CodeBuf* b, int xmm, int base, int idx) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (((idx >> 3) ^ 1) << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | 0x03));               // vvvv=1111, L=0, pp=F2
    emit_u8(b, 0x10);
    emit_u8(b, (uint8_t)(0x04 | ((xmm & 7) << 3)));        // mod=00, rm=SIB
    emit_u8(b, (uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
}

// and rax, [rip + disp32]; returns the disp32 patch site (pointer untag)
size_t jr_and_rax_rip(CodeBuf* b) {
    emit_u8(b, 0x48); emit_u8(b, 0x23);
    emit_u8(b, 0x05);                                       // modrm: rip-relative
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

// emits `and rax, [rip+mask48]` staged through the kernel's const pool
void jr_untag_rax(Jr* j, CodeBuf* b) {
    size_t at = jr_and_rax_rip(b);
    if (j->n_fx < (int)(sizeof(j->fx) / sizeof(j->fx[0]))) {
        j->fx[j->n_fx++] = (VecRipFixup){ at, JR_MASK48, -1 };
        vec_stage_const(j->consts, JR_MASK48);
    }
}

// emits `and rdx, [rip+mask48]`: the rdx variant for row-value untagging
void jr_untag_rdx(Jr* j, CodeBuf* b) {
    emit_u8(b, 0x48); emit_u8(b, 0x23);
    emit_u8(b, 0x15);                                       // modrm: rip, reg=rdx
    size_t at = b->len;
    emit_i32(b, 0);
    if (j->n_fx < (int)(sizeof(j->fx) / sizeof(j->fx[0]))) {
        j->fx[j->n_fx++] = (VecRipFixup){ at, JR_MASK48, -1 };
        vec_stage_const(j->consts, JR_MASK48);
    }
}

// vmovapd dst, [rip + disp32] — 256-bit aligned const blob load
size_t jr_vmovapd_rip(CodeBuf* b, int dst) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) | (1 << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));    // vvvv=1111, L=1, pp=66
    emit_u8(b, 0x28);
    emit_u8(b, 0x05 | ((dst & 7) << 3));                    // mod=00 rm=101: rip
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

// vmovsd xmm, [rip + disp32]; returns the patch site (VEX: no sse transition)
size_t jr_movsd_rip(CodeBuf* b, int dst) {
    return x86_emit_vmovsd_load_rip(b, dst);
}

// mov [frame_reg + slot*8], gpr — writeback into the value frame
void jr_store_gpr_frame(CodeBuf* b, int frame_reg, int slot, int gpr) {
    uint8_t rex = (uint8_t)(0x48 | (gpr >= 8 ? 0x04 : 0) | (frame_reg >= 8 ? 0x01 : 0));
    emit_u8(b, rex);
    emit_u8(b, 0x89);
    emit_u8(b, (uint8_t)(0x80 | ((gpr & 7) << 3) | (frame_reg & 7))); // mod=10
    emit_i32(b, slot * 8);
}

// loads frame slot `slot` as a whole number in [1, 2^31-1] into gpr, made
// 0-based when `dec`; bails on anything else (the interpreter keeps the
// semantics)
void jr_load_whole_slot(Jr* j, CodeBuf* b, int frame_reg, int slot,
                               int gpr, bool dec) {
    x86_emit_vmovsd_load_base(b, frame_reg, 0, slot * 8);       // xmm0 = raw
    x86_emit_cvttsd2si_gpr64(b, gpr, 0);
    esc_cvtsi2sd(b, 1, gpr);                                    // xmm1 = (double)v
    x86_emit_vucomisd_rr(b, 1, 0);
    jr_bail(j, jr_jcc(b, 0x85));                               // jne: not whole
    emit_u8(b, gpr >= 8 ? 0x49 : 0x48);                        // cmp gpr, 1
    emit_u8(b, 0x83); emit_u8(b, 0xC0 | 7 << 3 | (gpr & 7)); emit_u8(b, 0x01);
    jr_bail(j, jr_jcc(b, 0x8C));                               // jl
    emit_u8(b, gpr >= 8 ? 0x49 : 0x48);                        // cmp gpr, 0x7FFFFFFF
    emit_u8(b, 0x81); emit_u8(b, 0xC0 | 7 << 3 | (gpr & 7)); emit_u32(b, 0x7FFFFFFFU);
    jr_bail(j, jr_jcc(b, 0x8F));                               // jg
    if (dec) {
        emit_u8(b, gpr >= 8 ? 0x49 : 0x48);                    // dec gpr (0-based)
        emit_u8(b, 0xFF); emit_u8(b, 0xC8 | (gpr & 7));
    }
}

// register allocation for the jam dag: invariant nodes (evaluated once per
// k) map to ymm8..10, varying nodes (evaluated per chunk) to ymm12..14;
// both freed after their last consumer. nodes needing a splatted immediate
// or sign mask take a transient second register
typedef struct {
    bool varying[JIT_VEC_MAX_NODES];
    int  inv_reg[JIT_VEC_MAX_NODES];      // -1: not emitted / no reg
    int  inv_tmp[JIT_VEC_MAX_NODES];      // transient reg for imm/neg, -1
    int  var_reg[JIT_VEC_MAX_NODES];
    int  var_tmp[JIT_VEC_MAX_NODES];
} JamAlloc;

// computes the varying classification and both register assignments;
// returns false when the dag needs more registers than the kernel has
static bool jam_alloc(JitVecPlan* plan, JamAlloc* A) {
    int n = plan->n_nodes;
    for (int i = 0; i < n; i++) {
        A->varying[i] = plan->nodes[i].jam_lane_j;
        A->inv_reg[i] = -1; A->inv_tmp[i] = -1;
        A->var_reg[i] = -1; A->var_tmp[i] = -1;
    }
    bool changed = true;                                     // fixpoint: a node
    while (changed) {                                        // is varying when
        changed = false;                                     // any operand is
        for (int i = 0; i < n; i++) {
            if (A->varying[i]) continue;
            JitVecNode* nd = &plan->nodes[i];
            if (nd->jam_row_k) continue;                      // rows: no reg
            bool v = false;
            if (nd->lhs >= 0 && A->varying[nd->lhs]) v = true;
            if (nd->rhs >= 0 && A->varying[nd->rhs]) v = true;
            if (v) { A->varying[i] = true; changed = true; }
        }
    }
    // last use of each node: consumers with higher order, or the chunk
    // loop itself for nodes the accumulator update reads
    int last[JIT_VEC_MAX_NODES];
    for (int i = 0; i < n; i++) last[i] = i;
    if (plan->jam_term_node >= 0 && plan->jam_term_node < n)
        last[plan->jam_term_node] = n;                        // lives through chunks
    for (int i = 0; i < n; i++) {
        JitVecNode* nd = &plan->nodes[i];
        if (nd->lhs >= 0 && nd->lhs < n && last[nd->lhs] < i) last[nd->lhs] = i;
        if (nd->rhs >= 0 && nd->rhs < n && last[nd->rhs] < i) last[nd->rhs] = i;
        // invariant nodes consumed by varying nodes live through the chunks
        if (A->varying[i]) {
            if (nd->lhs >= 0 && !A->varying[nd->lhs]) last[nd->lhs] = n;
            if (nd->rhs >= 0 && !A->varying[nd->rhs]) last[nd->rhs] = n;
        }
    }
    // invariant pass over ymm8..10
    {
        const int pool[3] = { 8, 9, 10 };
        bool used[3] = { false, false, false };
        for (int i = 0; i < n; i++) {
            JitVecNode* nd = &plan->nodes[i];
            if (A->varying[i] || nd->jam_row_k) continue;      // not emitted here
            int free = -1;
            for (int r = 0; r < 3 && free < 0; r++) {
                if (used[r]) {
                    // free when the owning node's last use has passed
                    int owner = -1;
                    for (int q = 0; q < n; q++)
                        if (A->inv_reg[q] == pool[r]) owner = q;
                    if (owner >= 0 && last[owner] < i) { used[r] = false; }
                }
                if (!used[r] && free < 0) free = r;
            }
            if (free < 0) return false;                        // too many live
            A->inv_reg[i] = pool[free];
            used[free] = true;
            bool needs_tmp = (nd->op == OP_SUB_IMM || nd->op == OP_DIV_IMM ||
                              nd->op == OP_NEG);
            if (needs_tmp) {                                   // transient reg
                int tfree = -1;
                for (int r = 0; r < 3 && tfree < 0; r++) {
                    if (used[r]) {
                        int owner = -1;
                        for (int q = 0; q < n; q++)
                            if (A->inv_reg[q] == pool[r]) owner = q;
                        if (owner >= 0 && last[owner] < i) used[r] = false;
                    }
                    if (!used[r] && tfree < 0) tfree = r;
                }
                if (tfree < 0) return false;
                A->inv_tmp[i] = pool[tfree];
            }
        }
    }
    // varying pass over ymm12..14
    {
        const int pool[3] = { 12, 13, 14 };
        bool used[3] = { false, false, false };
        for (int i = 0; i < n; i++) {
            JitVecNode* nd = &plan->nodes[i];
            if (!A->varying[i]) continue;
            int free = -1;
            for (int r = 0; r < 3 && free < 0; r++) {
                if (used[r]) {
                    int owner = -1;
                    for (int q = 0; q < n; q++)
                        if (A->var_reg[q] == pool[r]) owner = q;
                    if (owner >= 0 && last[owner] < i) used[r] = false;
                }
                if (!used[r] && free < 0) free = r;
            }
            if (free < 0) return false;
            A->var_reg[i] = pool[free];
            used[free] = true;
            bool needs_tmp = (nd->op == OP_SUB_IMM || nd->op == OP_DIV_IMM ||
                              nd->op == OP_NEG);
            if (needs_tmp) {
                int tfree = -1;
                for (int r = 0; r < 3 && tfree < 0; r++) {
                    if (used[r]) {
                        int owner = -1;
                        for (int q = 0; q < n; q++)
                            if (A->var_reg[q] == pool[r]) owner = q;
                        if (owner >= 0 && last[owner] < i) used[r] = false;
                    }
                    if (!used[r] && tfree < 0) tfree = r;
                }
                if (tfree < 0) return false;
                A->var_tmp[i] = pool[tfree];
            }
        }
    }
    return true;
}

// emits one node's computation into `reg`
static void jam_emit_node(CodeBuf* cb, const JitVecPlan* plan, const JamAlloc* A,
                          int n, int reg, int frame_reg) {
    const JitVecNode* nd = &plan->nodes[n];
    if (nd->constant) {                                       // splat a literal
        uint64_t bits;
        double v = nd->const_value;
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        // VEX vmovq: the legacy form writes xmm and forces an avx<->sse
        // transition stall against the 256-bit chunk code around this node
        x86_emit_vmovq_xmm_gpr(cb, reg, X86_RAX);
        vex_broadcast_sd_reg(cb, reg, reg);
        return;
    }
    if (nd->is_livein) {                                      // splat a frame scalar
        x86_emit_vmovsd_load_base(cb, frame_reg, reg, nd->slot * 8);
        vex_broadcast_sd_reg(cb, reg, reg);
        return;
    }
    if (nd->jam_k_load) {                                     // row_base[k] load
        // caller placed the base's array_part in a spill slot
        return;                                                // handled in k_step
    }
    // arithmetic: operand registers (invariant or varying homes)
    int lr = nd->lhs >= 0 ? (A->varying[nd->lhs] ? A->var_reg[nd->lhs]
                                                 : A->inv_reg[nd->lhs]) : -1;
    int rr = nd->rhs >= 0 ? (A->varying[nd->rhs] ? A->var_reg[nd->rhs]
                                                 : A->inv_reg[nd->rhs]) : -1;
    uint8_t op;
    switch (nd->op) {
        case OP_ADD: case OP_ADD_IMM: op = 0x58; break;       // addpd
        case OP_SUB: case OP_SUB_IMM: op = 0x5C; break;       // subpd
        case OP_MUL: case OP_MUL_IMM: op = 0x59; break;       // mulpd
        case OP_DIV: case OP_DIV_IMM: op = 0x5E; break;       // divpd
        case OP_NEG: {                                          // xor sign bit
            int t = A->varying[n] ? A->var_tmp[n] : A->inv_tmp[n];
            uint64_t sbits = 0x8000000000000000ULL;
            x86_emit_movabs_rax(cb, sbits);
            x86_emit_vmovq_xmm_gpr(cb, t, X86_RAX);  // VEX: no sse transition
            vex_broadcast_sd_reg(cb, t, t);
            vex_pd_rrr(cb, 0x57, reg, lr, t, 0x01);            // vxorpd
            return;
        }
        default: op = 0x58; break;
    }
    if (nd->has_imm) {
        // fused immediate form: splat the immediate, then combine
        bool commutative = (op == 0x58 || op == 0x59);         // add/mul
        if (commutative) {                                      // reg = imm, op lhs
            double v = (double)nd->imm;
            uint64_t bits; memcpy(&bits, &v, 8);
            x86_emit_movabs_rax(cb, bits);
            x86_emit_vmovq_xmm_gpr(cb, reg, X86_RAX); // VEX: no sse transition
            vex_broadcast_sd_reg(cb, reg, reg);
            vex_pd_rrr(cb, op, reg, reg, lr, 0x01);
        } else {                                                // sub/div: reg=lhs
            int t = A->varying[n] ? A->var_tmp[n] : A->inv_tmp[n];
            double v = (double)nd->imm;
            uint64_t bits; memcpy(&bits, &v, 8);
            x86_emit_movabs_rax(cb, bits);
            x86_emit_vmovq_xmm_gpr(cb, t, X86_RAX);  // VEX: no sse transition
            vex_broadcast_sd_reg(cb, t, t);
            vex_pd_rrr(cb, op, reg, lr, t, 0x01);
        }
        return;
    }
    vex_pd_rrr(cb, op, reg, lr, rr, 0x01);                     // three-operand
}

// emits the per-k invariant work
static void jam_k_step(CodeBuf* cb, const JitVecPlan* plan, const JamAlloc* A,
                      Jr* j, int frame_reg, const int* vt_part_slot,
                      const int* vt_rowpart_slot, const int* base_part_slot,
                      int vtab_rcx, int kbase_rbx) {
    for (int v = 0; v < plan->jam_n_vtabs; v++) {             // rows tbl[k]
        CodeBuf* b = cb;
        x86_emit_load_r64_rbp(b, X86_RAX, x86_slot_disp(vt_part_slot[v]));
        jr_load_r64_idx8(b, X86_RAX, X86_RAX, JR_KIDX);        // rax = row Value
        emit_u8(b, 0x49); emit_u8(b, 0x89); emit_u8(b, 0xC3); // mov r11, rax
        emit_u8(b, 0x49); emit_u8(b, 0xC1); emit_u8(b, 0xEB); emit_u8(b, 0x30);
        emit_u8(b, 0x41); emit_u8(b, 0x81); emit_u8(b, 0xFB);
        emit_u32(b, 0x7FFCU);                                  // cmp r11d, TAG
        jr_bail(j, jr_jcc(b, 0x85));                           // jne: not a table
        jr_untag_rax(j, b);                                    // rax = Table*
        emit_u8(b, 0x44); emit_u8(b, 0x3B); emit_u8(b, 0x50); emit_u8(b, 0x24);
        jr_bail(j, jr_jcc(b, 0x83));                           // jae: j_hi out of range
        emit_u8(b, 0x48); emit_u8(b, 0x8B); emit_u8(b, 0x48); emit_u8(b, 0x18);
        emit_u8(b, 0x48); emit_u8(b, 0x85); emit_u8(b, 0xC9);  // test rcx, rcx
        jr_bail(j, jr_jcc(b, 0x84));                           // jz: null part
        if (v != vtab_rcx)                                    // rides in rcx
            x86_emit_store_r64_rbp(b, X86_RCX, x86_slot_disp(vt_rowpart_slot[v]));
    }
    for (int n = 0; n < plan->n_nodes; n++) {                 // invariant work
        const JitVecNode* nd = &plan->nodes[n];
        if (A->varying[n] || nd->jam_row_k) continue;
        int reg = A->inv_reg[n];
        if (nd->jam_k_load) {                                   // row_base[k]
            CodeBuf* b = cb;
            int bi = -1;                                        // base part slot
            for (int q = 0; q < plan->jam_n_bases; q++)
                if (plan->jam_base[q].slot == nd->src_tbl) bi = q;
            if (bi < 0) continue;                               // unreachable
            if (bi == kbase_rbx) {                              // rbx-resident
                jr_vmovsd_idx8(b, reg, X86_RBX, JR_KIDX);       // elem = part[k]
            } else {
                x86_emit_load_r64_rbp(b, X86_RAX, x86_slot_disp(base_part_slot[bi]));
                jr_vmovsd_idx8(b, reg, X86_RAX, JR_KIDX);       // elem = part[k]
            }
            x86_emit_vucomisd_rr(b, reg, reg);
            jr_bail(j, jr_jcc(b, 0x8A));                        // jp: nan / tagged
            vex_broadcast_sd_reg(b, reg, reg);                 // all lanes
            continue;
        }
        jam_emit_node(cb, plan, A, n, reg, frame_reg);       // arith/const/livein
    }
}

// emits the varying dag for one chunk
static void jam_chunk_eval(CodeBuf* cb, const JitVecPlan* plan, const JamAlloc* A,
                           int frame_reg, int c, bool masked,
                           const int* vt_rowpart_slot, const int* base_part_slot,
                           int vtab_rcx) {
    CodeBuf* b = cb;
    int32_t off = c * 32;                                       // byte offset
    for (int n = 0; n < plan->n_nodes; n++) {
        const JitVecNode* nd = &plan->nodes[n];
        if (!A->varying[n] || nd->jam_row_k) continue;
        int reg = A->var_reg[n];
        if (nd->jam_lane_j) {
            // the row part: per-k vtab row (register-resident when there is
            // only one) or a stable base row
            if (nd->jam_row_node >= 0) {
                for (int v = 0; v < plan->jam_n_vtabs; v++)
                    if (plan->jam_vtab[v].row_node == nd->jam_row_node) {
                        if (v != vtab_rcx)                       // else rcx holds it
                            x86_emit_load_r64_rbp(b, X86_RCX,
                                    x86_slot_disp(vt_rowpart_slot[v]));
                    }
            } else {
                for (int q = 0; q < plan->jam_n_bases; q++)
                    if (plan->jam_base[q].slot == nd->src_tbl)
                        x86_emit_load_r64_rbp(b, X86_RCX,
                                    x86_slot_disp(base_part_slot[q]));
            }
            if (masked)
                jr_vmaskmovpd_load(b, reg, 15, X86_RCX, JR_JOFF, off);
            else
                jr_vmovupd_load(b, reg, X86_RCX, JR_JOFF, off);
            continue;
        }
        jam_emit_node(cb, plan, A, n, reg, frame_reg);        // arith/const
    }
    // accumulator update: acc_c = acc_c ± term
    int tr = plan->nodes[plan->jam_term_node].jam_row_k
        ? -1
        : (A->varying[plan->jam_term_node] ? A->var_reg[plan->jam_term_node]
                                           : A->inv_reg[plan->jam_term_node]);
    if (tr >= 0)
        vex_pd_rrr(b, plan->jam_sub ? 0x5C : 0x58, c, c, tr, 0x01);
}

// block commit for one chunk
static void jam_commit_chunk(CodeBuf* cb, Jr* j, int crow_part_slot, int c,
                             bool masked) {
    CodeBuf* b = cb;
    int32_t off = c * 32;
    vex_cmppd(b, 8, c, c, 3);                                   // unord mask of acc
    if (masked) {
        vex_pd_rrr(b, 0x54, 8, 8, 15, 0x01);                    // andpd with lanes
    }
    jr_vptest(b, 8);
    jr_bail(j, jr_jcc(b, 0x85));                                // jnz: nan lane
    x86_emit_load_r64_rbp(b, X86_RCX, x86_slot_disp(crow_part_slot));
    if (masked) {
        jr_vmaskmovpd_load(b, 9, 15, X86_RCX, JR_JOFF, off);    // old values
        vex_cmppd(b, 8, 9, 9, 3);
        jr_vptest(b, 8);
        jr_bail(j, jr_jcc(b, 0x85));                            // jnz: tagged old
        jr_vmaskmovpd_store(b, c, 15, X86_RCX, JR_JOFF, off);   // masked store
    } else {
        jr_vmovupd_load(b, 9, X86_RCX, JR_JOFF, off);           // old values
        vex_cmppd(b, 8, 9, 9, 3);
        jr_vptest(b, 8);
        jr_bail(j, jr_jcc(b, 0x85));                            // jnz: tagged old
        jr_vmovupd_store(b, c, X86_RCX, JR_JOFF, off);          // full store
    }
}

// refcount-aware writeback of a fetched row value into its frame slot
static void jam_writeback_slot(CodeBuf* cb, JITContext* ctx,
                               int val_slot, int dst_slot) {
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(val_slot));   // r13 = new
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(JR_WB_FRAME)); // rdi = frame
    x86_emit_load_r64_base(cb, X86_R14, X86_RDI, dst_slot * 8);    // r14 = old
    jr_store_gpr_frame(cb, X86_RDI, dst_slot, X86_R13);            // slot = new
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xEF);       // mov rdi, r13
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_incref);
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF0);       // mov rax, r14
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8); emit_u8(cb, 0x34);
    emit_u8(cb, 0x3D); emit_u32(cb, 0x7FFU);                       // tagged?
    size_t skip = jr_jcc(cb, 0x85);                                // jne: plain old
    emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF7);       // mov rdi, r14
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);
    jr_patch(cb, skip, cb->len);
}

// emits the complete jam-reduce nest variant; avx2 only
bool emit_jam_reduce_shape(const X86_64Abi* abi, JITContext* ctx,
                                  CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan,
                                  bool avx, void** out_fn) {
    if (!avx) return false;                                  // avx2 kernel only
    (void)ctx;
    if (cb->len + 20480 > cb->cap)
        JIT_FATAL("code buffer too small for jam loop at pc=%d", info->entry_pc);

    // literal bounds must be whole numbers in range at compile time
    if (plan->jam_k_first_const &&
        (!(plan->jam_k_first_value == (double)(long long)plan->jam_k_first_value) ||
         plan->jam_k_first_value < 1.0 || plan->jam_k_first_value > 2147483647.0))
        return false;
    if (plan->jam_k_last_const &&
        (!(plan->jam_k_last_value == (double)(long long)plan->jam_k_last_value) ||
         plan->jam_k_last_value < -2147483647.0 ||
         plan->jam_k_last_value > 2147483647.0))
        return false;

    JamAlloc A;
    if (!jam_alloc(plan, &A)) return false;                   // dag too wide

    // frame slot layout (below rbp)
    int slot = JR_SAVE_RBX + 1;                                 // fixed slots first
    int rf_val[JIT_VEC_JAM_BASES];
    for (int q = 0; q < plan->jam_rowfetch_n; q++) rf_val[q] = slot++;
    int vt_part[JIT_VEC_JAM_VTABS], vt_val[JIT_VEC_JAM_VTABS],
        vt_rowpart[JIT_VEC_JAM_VTABS];
    for (int v = 0; v < plan->jam_n_vtabs; v++) {
        vt_part[v] = slot++; vt_val[v] = slot++; vt_rowpart[v] = slot++;
    }
    int base_part[JIT_VEC_JAM_BASES];
    for (int b = 0; b < plan->jam_n_bases; b++) base_part[b] = slot++;
    int crow_val = slot++;
    int crow_part = slot++;
    int total_slots = slot;
    int base_frame = align16(8 * total_slots);
    int frame_size = align16(base_frame + abi->frame_extra);

    // register fast paths
    int kbase_rbx = -1;
    for (int b = 0; b < plan->jam_n_bases; b++)
        if (plan->jam_base[b].need_k) { kbase_rbx = b; break; }
    int vtab_rcx = (plan->jam_n_vtabs == 1) ? 0 : -1;

    VecConsts consts = { 0 };
    Jr jr;
    jr.cb = cb;
    jr.nb = 0;
    jr.n_early = 0;
    jr.n_fx = 0;
    jr.consts = &consts;
    size_t mark = cb->len;                                     // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(JR_SAVE_R13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(JR_SAVE_R14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(JR_SAVE_R15));
    if (kbase_rbx >= 0)
        x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(JR_SAVE_RBX));

    // outer bounds: r15 = j_start0, r9 = j_end0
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
        emit_u8(cb, 0xFF); emit_u32(cb, 0x7FFFFFFFU);        // cmp r15, 0x7FFFFFFF
        early_bail(&jr, jr_jcc(cb, 0x8F));                    // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCF); // dec r15 (0-based)
    }
    if (plan->jam_j_end_const) {
        uint64_t bits;
        double v = plan->jam_j_end_value;                    // validated whole
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        x86_emit_vmovq_xmm_gpr(cb, 0, X86_RAX);       // VEX: no sse transition
        x86_emit_cvttsd2si_gpr64(cb, X86_R9, 0);
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jam_j_end_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R9, 0);
        esc_cvtsi2sd(cb, 1, X86_R9);
        x86_emit_vucomisd_rr(cb, 1, 0);
        jr_bail(&jr, jr_jcc(cb, 0x85));                      // jne: not whole
    }
    emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);
    emit_u32(cb, 0x7FFFFFFFU);                                // cmp r9, 0x7FFFFFFF
    jr_bail(&jr, jr_jcc(cb, 0x8F));                          // jg

    // trip_j = j_end0 - j_start0 + 1 → r8; empty or tiny trips leave now
    emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x41); emit_u8(cb, 0x01);
    emit_u8(cb, 0x4D); emit_u8(cb, 0x2B); emit_u8(cb, 0xC7); // sub r8, r15
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xC0); // test r8d, r8d
    size_t empty_at = jr_jcc(cb, 0x8E);                      // jle → empty done
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x08);
    jr_bail(&jr, jr_jcc(cb, 0x8C));                          // jl: tiny → resume

    // inner bounds: kfirst0 / ktrip0 spilled
    if (plan->jam_k_first_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC2);
        emit_i32(cb, (int32_t)(long long)plan->jam_k_first_value); // mov r10, imm
    } else {
        jr_load_whole_slot(&jr, cb, abi->frame_reg, plan->jam_k_first_slot,
                           X86_R10, false);
    }
    if (plan->jam_k_last_const) {
        emit_u8(cb, 0x49); emit_u8(cb, 0xC7); emit_u8(cb, 0xC3);
        emit_i32(cb, (int32_t)(long long)plan->jam_k_last_value); // mov r11, imm
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 0, plan->jam_k_last_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_R11, 0);
        esc_cvtsi2sd(cb, 1, X86_R11);
        x86_emit_vucomisd_rr(cb, 1, 0);
        jr_bail(&jr, jr_jcc(cb, 0x85));                      // jne: not whole
        emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
        emit_u32(cb, 0x7FFFFFFFU);                           // cmp r11, 0x7FFFFFFF
        jr_bail(&jr, jr_jcc(cb, 0x8F));                      // jg
        emit_u8(cb, 0x49); emit_u8(cb, 0x81); emit_u8(cb, 0xFB);
        emit_u32(cb, 0x80000001U);                           // cmp r11, -2147483647
        jr_bail(&jr, jr_jcc(cb, 0x8C));                      // jl
    }
    // rax = k_last - k_first + 1, clamped to >= 0
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x43); emit_u8(cb, 0x01);
    emit_u8(cb, 0x49); emit_u8(cb, 0x2B); emit_u8(cb, 0xC2); // sub rax, r10
    emit_u8(cb, 0x31); emit_u8(cb, 0xD2);                    // xor edx, edx
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);  // test rax, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xC2);
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x52); emit_u8(cb, 0xFF);
    x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(JR_KFIRST0));
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(JR_KTRIP0));

    // resolve the invariant row fetches: row = tbl[key]
    for (int q = 0; q < plan->jam_rowfetch_n; q++) {
        int tbl = plan->jam_rowfetch[q].tbl;
        int key = plan->jam_rowfetch[q].key;
        bool is_store = (plan->jam_store_fetch_idx == q);
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, tbl * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1); // mov rcx, rax
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // jne: not a table
        jr_untag_rax(&jr, cb);                                 // rax = Table*
        jr_load_whole_slot(&jr, cb, abi->frame_reg, key, X86_R11, true);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58); emit_u8(cb, 0x24);
        jr_bail(&jr, jr_jcc(cb, 0x83));                        // jae: key out of range
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9); // test rcx, rcx
        jr_bail(&jr, jr_jcc(cb, 0x84));                       // jz: null part
        jr_load_r64_idx8(cb, X86_RDX, X86_RCX, X86_R11);       // rdx = row Value
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // jne: row not table
        x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(rf_val[q]));
        if (is_store)                                          // store-row value
            x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(crow_val));
        jr_untag_rdx(&jr, cb);                                 // rdx = row Table*

        // bounds per role: row[k] loads need count ≥ k_last
        bool need_k = false, need_j = false;
        for (int b = 0; b < plan->jam_n_bases; b++) {
            if (plan->jam_base[b].fetch_idx != q) continue;
            if (plan->jam_base[b].need_k) need_k = true;
            if (plan->jam_base[b].need_j) need_j = true;
        }
        if (need_k) {                                         // count ≥ k_last
            x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(JR_KFIRST0));
            x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(JR_KTRIP0));
            emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x14); emit_u8(cb, 0x1A);
            emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x24);
            jr_bail(&jr, jr_jcc(cb, 0x87));                   // ja: row too short
        }
        if (need_j || is_store) {                             // count/capacity ≥ j_end0+1
            emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x51); emit_u8(cb, 0x01);
            emit_u8(cb, 0x44); emit_u8(cb, 0x39);
            emit_u8(cb, 0x52);
            emit_u8(cb, is_store ? 0x20 : 0x24);              // +32 capacity / +36 count
            if (is_store && need_j) {                          // both checks
                jr_bail(&jr, jr_jcc(cb, 0x87));               // ja capacity
                emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x24);
            }
            jr_bail(&jr, jr_jcc(cb, 0x87));                    // ja
        }
        // the row's array_part goes to its base
        int target = -1;
        int target_base = -1;
        for (int b = 0; b < plan->jam_n_bases; b++)
            if (plan->jam_base[b].fetch_idx == q) {
                target = base_part[b];
                target_base = b;
            }
        if (target >= 0 || is_store) {
            emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x4A); emit_u8(cb, 0x18);
            emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
            jr_bail(&jr, jr_jcc(cb, 0x84));                    // jz: null part
            if (target >= 0)
                x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(target));
            if (target_base == kbase_rbx) {
                emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xCB); // rbx = part
            }
            if (is_store)
                x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(crow_part));
        }
    }

    // resolve the k-indexed row tables (tbl[k] sources)
    for (int v = 0; v < plan->jam_n_vtabs; v++) {
        int tslot = plan->jam_vtab[v].slot;
        x86_emit_load_r64_base(cb, X86_RDX, abi->frame_reg, tslot * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // jne: not a table
        x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(vt_val[v]));
        jr_untag_rdx(&jr, cb);                                 // rdx = Table*
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x4A); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));                        // jz: null part
        x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(vt_part[v]));
        // rows up to the inner end must exist
        x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(JR_KFIRST0));
        x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(JR_KTRIP0));
        emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x14); emit_u8(cb, 0x1A);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x24);
        jr_bail(&jr, jr_jcc(cb, 0x87));                       // ja: too few rows
    }

    // resolve the live-in row bases
    for (int b = 0; b < plan->jam_n_bases; b++) {
        if (plan->jam_base[b].fetch_idx >= 0) continue;        // done above
        int bslot = plan->jam_base[b].slot;
        x86_emit_load_r64_base(cb, X86_RDX, abi->frame_reg, bslot * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // jne: not a table
        jr_untag_rdx(&jr, cb);                                 // rdx = Table*
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x4A); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));                        // jz: null part
        x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(base_part[b]));
        if (b == kbase_rbx) {
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xCB); // rbx = part
        }
        if (plan->jam_base[b].need_k) {                        // count ≥ k_last
            x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(JR_KFIRST0));
            x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(JR_KTRIP0));
            emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x14); emit_u8(cb, 0x1A);
            emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x24);
            jr_bail(&jr, jr_jcc(cb, 0x87));
        }
        if (plan->jam_base[b].need_j) {                        // count ≥ j_end0+1
            emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x51); emit_u8(cb, 0x01);
            emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x24);
            jr_bail(&jr, jr_jcc(cb, 0x87));
        }
    }

    // resolve the store row
    if (plan->jam_store_fetch) {
        int tbl = plan->jam_store_tbl;
        int key = plan->jam_store_key;
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, tbl * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));
        jr_untag_rax(&jr, cb);
        jr_load_whole_slot(&jr, cb, abi->frame_reg, key, X86_R11, true);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x58); emit_u8(cb, 0x24);
        jr_bail(&jr, jr_jcc(cb, 0x83));                       // key out of range
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x48); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));
        jr_load_r64_idx8(cb, X86_RDX, X86_RCX, X86_R11);       // rdx = row Value
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));                       // row not a table
        x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(crow_val));
        jr_untag_rdx(&jr, cb);                                 // rdx = row Table*
        emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x51); emit_u8(cb, 0x01);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x20);
        jr_bail(&jr, jr_jcc(cb, 0x87));                       // ja: would grow
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x4A); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));
        x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(crow_part));
    } else if (plan->jam_store_fetch_idx >= 0) {
        // crow comes from a prologue row fetch: the value and part are set
    } else {
        // live-in row slot: guard it, then take its part
        int rslot = plan->jam_store_row_slot;
        x86_emit_load_r64_base(cb, X86_RDX, abi->frame_reg, rslot * 8);
        emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xD1); // mov rcx, rdx
        emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9); emit_u8(cb, 0x30);
        emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_u32(cb, 0x7FFCU);
        jr_bail(&jr, jr_jcc(cb, 0x85));
        x86_emit_store_r64_rbp(cb, X86_RDX, x86_slot_disp(crow_val));
        jr_untag_rdx(&jr, cb);                                 // rdx = row Table*
        emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x51); emit_u8(cb, 0x01);
        emit_u8(cb, 0x44); emit_u8(cb, 0x3B); emit_u8(cb, 0x52); emit_u8(cb, 0x20);
        jr_bail(&jr, jr_jcc(cb, 0x87));                       // ja: would grow
        emit_u8(cb, 0x48); emit_u8(cb, 0x8B); emit_u8(cb, 0x4A); emit_u8(cb, 0x18);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC9);
        jr_bail(&jr, jr_jcc(cb, 0x84));
        x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(crow_part));
    }

    // alias checks: the store row must not be any load row or table
    {
        x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(crow_val));
        for (int q = 0; q < plan->jam_rowfetch_n; q++) {       // fetched rows
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(rf_val[q]));
            emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC3);
            jr_bail(&jr, jr_jcc(cb, 0x84));                    // je: aliased
        }
        for (int v = 0; v < plan->jam_n_vtabs; v++) {          // k-indexed tables
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(vt_val[v]));
            emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC3);
            jr_bail(&jr, jr_jcc(cb, 0x84));
        }
        for (int b = 0; b < plan->jam_n_bases; b++) {         // live-in rows
            if (plan->jam_base[b].fetch_idx >= 0) continue;
            x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg,
                                    plan->jam_base[b].slot * 8);
            emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC3);
            jr_bail(&jr, jr_jcc(cb, 0x84));
        }
        // the store row must not appear among the k-indexed rows of any lane-varying table
        for (int v = 0; v < plan->jam_n_vtabs; v++) {
            x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(crow_val));
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(vt_part[v]));
            x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(JR_KFIRST0));
            x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(JR_KTRIP0));
            emit_u8(cb, 0x4D); emit_u8(cb, 0x85); emit_u8(cb, 0xDB); // test r11
            size_t skip = jr_jcc(cb, 0x84);                     // jz: nothing to scan
            size_t scan_top = cb->len;
            jr_load_r64_idx8(cb, X86_RDX, X86_RAX, X86_RCX);    // rdx = row Value
            emit_u8(cb, 0x49); emit_u8(cb, 0x89); emit_u8(cb, 0xD0); // mov r8, rdx
            emit_u8(cb, 0x49); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8); emit_u8(cb, 0x30);
            emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF8);
            emit_u32(cb, 0x7FFCU);                              // cmp r8d, TAG_TABLE
            size_t not_table = jr_jcc(cb, 0x85);               // jne: skip compare
            emit_u8(cb, 0x4C); emit_u8(cb, 0x39); emit_u8(cb, 0xD2);
            jr_bail(&jr, jr_jcc(cb, 0x84));                    // je: aliased row
            jr_patch(cb, not_table, cb->len);
            emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC1); // inc rcx
            emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCB); // dec r11
            {
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);          // jnz scan_top
                emit_i32(cb, (int32_t)scan_top - (int32_t)(cb->len + 4));
            }
            jr_patch(cb, skip, cb->len);
        }
    }

    // seed splat into ymm11
    if (plan->jam_seed_const && plan->jam_seed_value == 0.0) {
        jr_vpxor(cb, 11);
    } else if (plan->jam_seed_const) {
        uint64_t bits;
        double v = plan->jam_seed_value;
        memcpy(&bits, &v, 8);
        x86_emit_movabs_rax(cb, bits);
        x86_emit_vmovq_xmm_gpr(cb, 11, X86_RAX);      // VEX: no sse transition
        vex_broadcast_sd_reg(cb, 11, 11);
    } else {
        x86_emit_vmovsd_load_base(cb, abi->frame_reg, 11, plan->jam_seed_slot * 8);
        vex_broadcast_sd_reg(cb, 11, 11);
    }

    // main block loop: full 32-lane blocks
    size_t main_top = cb->len;
    emit_u8(cb, 0x4D); emit_u8(cb, 0x8D); emit_u8(cb, 0x41); emit_u8(cb, 0x01);
    emit_u8(cb, 0x4D); emit_u8(cb, 0x2B); emit_u8(cb, 0xC7);  // r8 = remaining
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x20);
    size_t to_tail = jr_jcc(cb, 0x8C);                        // jl → tail chunks
    emit_u8(cb, 0x45); emit_u8(cb, 0x8D); emit_u8(cb, 0x57); emit_u8(cb, 0x1F);
    emit_u8(cb, 0x49); emit_u8(cb, 0x8B); emit_u8(cb, 0xD7); // mov rdx, r15
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE2); emit_u8(cb, 0x03);
    for (int c = 0; c < 8; c++) vec_mov(cb, JIT_VEC_AVX2, c, 11); // acc = seed
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JR_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JR_KTRIP0));
    {
        size_t k_top = cb->len;
        emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6); // test r14d
        size_t k_done = jr_jcc(cb, 0x84);
        jam_k_step(cb, plan, &A, &jr, abi->frame_reg, vt_part, vt_rowpart,
                   base_part, vtab_rcx, kbase_rbx);
        for (int c = 0; c < 8; c++)
            jam_chunk_eval(cb, plan, &A, abi->frame_reg, c, false,
                           vt_rowpart, base_part, vtab_rcx);
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC5); // inc r13
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCE); // dec r14
        {
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);             // jnz k_top
            emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
        }
        jr_patch(cb, k_done, cb->len);
    }
    for (int c = 0; c < 8; c++)
        jam_commit_chunk(cb, &jr, crow_part, c, false);
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC7); emit_u8(cb, 0x20);
    {
        emit_u8(cb, 0xE9);                                     // jmp main_top
        emit_i32(cb, (int32_t)main_top - (int32_t)(cb->len + 4));
    }

    // tail chunk segment: 8..31 lanes in guarded 4-lane chunks
    size_t tail_entry = cb->len;
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x04);
    size_t to_masked = jr_jcc(cb, 0x8C);                      // jl → masked chunk
    emit_u8(cb, 0x41); emit_u8(cb, 0xC1); emit_u8(cb, 0xE8); emit_u8(cb, 0x02);
    emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x14); emit_u8(cb, 0x87);
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCA);  // dec r10 (j_hi)
    emit_u8(cb, 0x49); emit_u8(cb, 0x8B); emit_u8(cb, 0xD7);  // mov rdx, r15
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE2); emit_u8(cb, 0x03);
    for (int c = 0; c < 8; c++) vec_mov(cb, JIT_VEC_AVX2, c, 11);
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JR_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JR_KTRIP0));
    {
        size_t k_top = cb->len;
        emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);
        size_t k_done = jr_jcc(cb, 0x84);
        jam_k_step(cb, plan, &A, &jr, abi->frame_reg, vt_part, vt_rowpart,
                   base_part, vtab_rcx, kbase_rbx);
        jam_chunk_eval(cb, plan, &A, abi->frame_reg, 0, false,
                       vt_rowpart, base_part, vtab_rcx);                 // chunk 0 always
        for (int c = 1; c < 8; c++) {
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8);
            emit_u8(cb, (uint8_t)c);                           // cmp r8, c
            size_t skip = jr_jcc(cb, 0x8E);                   // jle: chunk inactive
            jam_chunk_eval(cb, plan, &A, abi->frame_reg, c, false,
                           vt_rowpart, base_part, vtab_rcx);
            jr_patch(cb, skip, cb->len);
        }
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC5);
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCE);
        {
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);
            emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
        }
        jr_patch(cb, k_done, cb->len);
    }
    jam_commit_chunk(cb, &jr, crow_part, 0, false);
    for (int c = 1; c < 8; c++) {
        emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, (uint8_t)c);
        size_t skip = jr_jcc(cb, 0x8E);
        jam_commit_chunk(cb, &jr, crow_part, c, false);
        jr_patch(cb, skip, cb->len);
    }
    emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x3C); emit_u8(cb, 0x87); // lea r15,[r15+r8*4]

    // masked chunk: the final 1..3 lanes
    size_t masked_entry = cb->len;
    emit_u8(cb, 0x4D); emit_u8(cb, 0x89); emit_u8(cb, 0xC8);  // mov %r9,%r8
    emit_u8(cb, 0x4D); emit_u8(cb, 0x2B); emit_u8(cb, 0xC7);  // sub %r15,%r8
    size_t to_complete = jr_jcc(cb, 0x84);                    // jz → complete
    // j_hi covers the active lanes only
    emit_u8(cb, 0x4F); emit_u8(cb, 0x8D); emit_u8(cb, 0x14); emit_u8(cb, 0x07);
    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCA);  // lea r10,[r15+r8]; dec
    emit_u8(cb, 0x49); emit_u8(cb, 0x8B); emit_u8(cb, 0xD7);  // mov rdx, r15
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE2); emit_u8(cb, 0x03);
    // lane mask blob by the remaining lane count (r8 ∈ {1,2,3})
    {
        int blob[3] = { -1, -1, -1 };                          // staged lane masks
        for (int m = 0; m < 3; m++) {
            if (consts.raw_count >= VEC_MAX_CONSTS) break;
            uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
            for (int k = 0; k < 4; k++)
                consts.raw[consts.raw_count][k] = (k <= m) ? ones : 0ULL;
            blob[m] = consts.raw_count++;
        }
        if (blob[0] >= 0 && blob[1] >= 0 && blob[2] >= 0) {
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x01);
            size_t m1 = jr_jcc(cb, 0x84);                      // r8 == 1
            emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8); emit_u8(cb, 0x02);
            size_t m2 = jr_jcc(cb, 0x84);                      // r8 == 2
            {
                size_t at = jr_vmovapd_rip(cb, 15);            // 3 lanes
                if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                    jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, blob[2] };
            }
            size_t mdone = jr_jmp(cb);
            jr_patch(cb, m2, cb->len);
            {
                size_t at = jr_vmovapd_rip(cb, 15);            // 2 lanes
                if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                    jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, blob[1] };
            }
            size_t mdone2 = jr_jmp(cb);
            jr_patch(cb, m1, cb->len);
            {
                size_t at = jr_vmovapd_rip(cb, 15);            // 1 lane
                if (jr.n_fx < (int)(sizeof(jr.fx) / sizeof(jr.fx[0])))
                    jr.fx[jr.n_fx++] = (VecRipFixup){ at, 0, blob[0] };
            }
            jr_patch(cb, mdone, cb->len);
            jr_patch(cb, mdone2, cb->len);
        } else {
            return false;                                      // pool exhausted
        }
    }
    vec_mov(cb, JIT_VEC_AVX2, 0, 11);                          // acc = seed
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JR_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JR_KTRIP0));
    {
        size_t k_top = cb->len;
        emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);
        size_t k_done = jr_jcc(cb, 0x84);
        jam_k_step(cb, plan, &A, &jr, abi->frame_reg, vt_part, vt_rowpart,
                   base_part, vtab_rcx, kbase_rbx);
        jam_chunk_eval(cb, plan, &A, abi->frame_reg, 0, true,
                       vt_rowpart, base_part, vtab_rcx);                 // masked chunk
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC5);
        emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCE);
        {
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);
            emit_i32(cb, (int32_t)k_top - (int32_t)(cb->len + 4));
        }
        jr_patch(cb, k_done, cb->len);
    }
    jam_commit_chunk(cb, &jr, crow_part, 0, true);

    // ---- completion: sync counts, publish observable slots ----------------
    size_t complete_lbl = cb->len;
    // crow->array_count = max(count, j_end0 + 1)
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(crow_val));
    jr_untag_rax(&jr, cb);                                     // rax = Table*
    emit_u8(cb, 0x8B); emit_u8(cb, 0x50); emit_u8(cb, 0x24);    // mov edx, [rax+36]
    emit_u8(cb, 0x41); emit_u8(cb, 0x8D); emit_u8(cb, 0x49); emit_u8(cb, 0x01);
    emit_u8(cb, 0x39); emit_u8(cb, 0xCA);                      // cmp edx, ecx
    size_t sync_done = jr_jcc(cb, 0x8D);                       // jge → no sync
    emit_u8(cb, 0x89); emit_u8(cb, 0x48); emit_u8(cb, 0x24);   // count = j_end0+1
    jr_patch(cb, sync_done, cb->len);
    // regs[j] = j_end (the last value the scalar body would see)
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x41); emit_u8(cb, 0x01);
    esc_cvtsi2sd(cb, 0, X86_RAX);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, info->for_var_reg * 8);
    // regs[k] = k_first0 + max(trip, 1): the last k the scalar body saw
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(JR_KFIRST0));
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(JR_KTRIP0));
    emit_u8(cb, 0xBA); emit_u32(cb, 1);                       // mov edx, 1
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xF9); emit_u8(cb, 0x01);
    emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x4C); emit_u8(cb, 0xCA);
    emit_u8(cb, 0x48); emit_u8(cb, 0x01); emit_u8(cb, 0xC8);  // add rax, rcx
    esc_cvtsi2sd(cb, 0, X86_RAX);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, plan->jam_inner_var * 8);
    // regs[acc] = the last lane's sum, read back from the committed row
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(crow_part));
    jr_vmovsd_idx8(cb, 0, X86_RCX, X86_R9);
    x86_emit_vmovsd_store_base(cb, abi->frame_reg, 0, plan->jam_acc_slot * 8);
    // the per-iteration row fetches publish their row values
    if (plan->jam_rowfetch_n > 0 || plan->jam_store_fetch)
        x86_emit_store_r64_rbp(cb, X86_RDI, x86_slot_disp(JR_WB_FRAME));
    for (int q = 0; q < plan->jam_rowfetch_n; q++)
        jam_writeback_slot(cb, ctx, rf_val[q], plan->jam_rowfetch[q].dst);
    if (plan->jam_store_fetch)
        jam_writeback_slot(cb, ctx, crow_val, plan->jam_store_row_slot);
    if (plan->jam_rowfetch_n > 0 || plan->jam_store_fetch)
        x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(JR_WB_FRAME));
    emit_u8(cb, 0xC5); emit_u8(cb, 0xF9); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);  // vxorpd (VEX)

    // shared restore; the caller reads the double return from xmm0
    size_t restore_lbl = cb->len;
    if (kbase_rbx >= 0)
        x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(JR_SAVE_RBX));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(JR_SAVE_R13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(JR_SAVE_R14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(JR_SAVE_R15));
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
    jr_patch(cb, to_tail, tail_entry);
    jr_patch(cb, to_masked, masked_entry);
    jr_patch(cb, to_complete, complete_lbl);
    for (int i = 0; i < jr.nb; i++)
        jr_patch(cb, jr.bails[i], bail_lbl);
    for (int i = 0; i < jr.n_early; i++)                        // pre-settlement
        jr_patch(cb, jr.early[i], raw_bail_lbl);                // failures

    vec_flush_consts(cb, &consts, jr.fx, jr.n_fx);

    info->vec_dst_tbl = -1;
    info->vec_src_n = plan->jam_n_tables;                      // dispatcher guards
    for (int i = 0; i < plan->jam_n_tables && i < 6; i++)
        info->vec_src_tbl[i] = plan->jam_table[i];

    *out_fn = (void*)(cb->buf + mark);
    return true;
}