// source/jit/x86-64/x86_64_emit_vec.c
// Implementation of SIMD loop vectorization for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_vec.h"
#include "vm.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// runtime cpu dispatch, resolved lazily once per process
typedef struct {
    bool probed;              // cpuid/xgetbv already ran
    bool has_avx2;            // avx2 available and the os enables ymm state
} VecCpuCaps;

static VecCpuCaps vec_caps = { false, false };

// runs cpuid leaf `leaf` (subleaf 0) and stores eax..edx into out[4]
static void vec_cpuid(unsigned leaf, unsigned* out) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(0));
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
}

// probes avx2 support; ymm state must be os-enabled (xsave) or avx traps
static void vec_probe_cpu(void) {
    if (vec_caps.probed) return;
    vec_caps.probed = true;
    unsigned regs[4];
    vec_cpuid(1, regs);
    bool osxsave = (regs[2] & (1u << 27)) != 0;               // ecx bit 27: xsave enabled
    bool avx     = (regs[2] & (1u << 28)) != 0;               // ecx bit 28: avx
    if (osxsave && avx) {
        unsigned lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        if ((lo & 0x6) == 0x6) {                              // xcr0: xmm+ymm state on
            vec_cpuid(7, regs);
            vec_caps.has_avx2 = (regs[1] & (1u << 5)) != 0;  // ebx bit 5: avx2
        }
    }
}

// emits 66 0f <op> modrm — packed-double op dst <- dst op src
static void sse_pd_rr(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits cmppd dst, src, pred — packed compare into all-ones/all-zeros mask
static void sse_cmppd(CodeBuf* b, int dst, int src, uint8_t pred) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, 0xC2);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
    emit_u8(b, pred);
}

// emits movapd dst, src — full-width aligned register move
static void sse_movapd(CodeBuf* b, int dst, int src) {
    sse_pd_rr(b, 0x28, dst, src);
}

// emits movupd dst, [base+disp32] — unaligned packed load
static void sse_load_pd(CodeBuf* b, int dst, int base, int32_t disp) {
    emit_u8(b, 0x66);
    x86_rex_rb_gpr(b, dst, base);
    emit_u8(b, 0x0F); emit_u8(b, 0x10);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits movupd [base+disp32], src — unaligned packed store
static void sse_store_pd(CodeBuf* b, int src, int base, int32_t disp) {
    emit_u8(b, 0x66);
    x86_rex_rb_gpr(b, src, base);
    emit_u8(b, 0x0F); emit_u8(b, 0x11);
    emit_u8(b, 0x80 | ((src & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits movmskpd eax, src — sign bits of each lane into eax (returns lane count)
static int sse_movmskpd(CodeBuf* b, int src) {
    emit_u8(b, 0x66);
    x86_rex_r(b, src);
    emit_u8(b, 0x0F); emit_u8(b, 0x50);
    emit_u8(b, 0xC0 | (src & 7));                             // reg field = eax
    return 2;
}

// emits <op>sd dst, src — scalar-double op, register-register
static void sse_op_sd(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0xF2);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits shufpd dst, dst, 0 — broadcast the low lane to both positions
static void sse_shufpd_low(CodeBuf* b, int dst) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, dst);
    emit_u8(b, 0x0F); emit_u8(b, 0xC6);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (dst & 7));
    emit_u8(b, 0x00);
}

// emits a non-destructive packed op dst <- src1 op src2 (0f, no escape)
static void vex_pd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (1 << 2) | pp));
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}

// emits vcmppd dst, src1, src2, pred — packed compare with predicate imm8
static void vex_cmppd(CodeBuf* b, int dst, int s1, int s2, uint8_t pred) {
    vex_pd_rrr(b, 0xC2, dst, s1, s2, 0x01);
    emit_u8(b, pred);
}

// emits vmovupd dst, [base+disp32] — unaligned packed load (0f 10)
static void vex_load_pd(CodeBuf* b, int dst, int base, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));   // vvvv=1111
    emit_u8(b, 0x10);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovupd [base+disp32], src — unaligned packed store (0f 11)
static void vex_store_pd(CodeBuf* b, int src, int base, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x11);
    emit_u8(b, 0x80 | ((src & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovmskpd eax, src — lane sign bits into eax; lanes = 4
static void vex_movmskpd(CodeBuf* b, int src) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((1 << 7) | (1 << 6) | (((src >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));  // vvvv=1111
    emit_u8(b, 0x50);
    emit_u8(b, 0xC0 | (src & 7));                           // reg field = eax
}

// emits vbroadcastsd dst, [rip+disp32]; returns the disp32 patch site
static size_t vex_broadcast_rip(CodeBuf* b, int dst) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) | (1 << 5) | 0x02));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));  // m=0F38, pp=66
    emit_u8(b, 0x19);
    emit_u8(b, 0x05 | ((dst & 7) << 3));                    // mod=00 rm=101: rip
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

// emits vblendvpd dst, src1, src2, sel — variable blend (0f3a, pp=66, L=1)
static void vex_blendvpd(CodeBuf* b, int dst, int s1, int s2, int sel) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x03));   // m=0F3A
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x4B);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
    // selector register rides in imm8[7:4] as its plain 4-bit number
    // (validated against gas: ymm6 -> 0x60, ymm8 -> 0x80, ymm13 -> 0xd0)
    emit_u8(b, (uint8_t)((sel & 0xF) << 4));
}

// emits vzeroupper — required before returning to sse/interpreter code
static void vex_zero_upper(CodeBuf* b) {
    emit_u8(b, 0xC5); emit_u8(b, 0xF8); emit_u8(b, 0x77);
}

// emits a scalar-double vex op dst <- src1 op src2, 128-bit (pp=F3, L=0)
static void vex_sd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (0 << 2) | 0x03));
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}

// gpr assignment for the emitted loop body
enum {
    VG_DST   = X86_RBX,        // destination table array_part (callee-saved)
    VG_SRC0  = X86_R8,         // first source array_part
    VG_SRC1  = X86_R9,         // second source array_part
    VG_ACC   = X86_R14,        // scalar accumulator / trip counter
    VG_ITER  = X86_R15,        // 0-based element index of the chunk start
};

// xmm assignment for the chunk body
enum {
    VX_NODE0 = 0,              // dataflow temporaries (mapped via vec_node_xmm)
    VX_MASK = 6,                // running select/count mask
    VX_ACC  = 7,                // reduce accumulator (vector)
    VX_QNAN = 8,                // staged qnan tag mask broadcast
    VX_SRC0 = 9,                // spare: chunk of source 0 when needed
    VX_SRC1 = 10,               // spare: chunk of source 1
    VX_TMP  = 13,               // second scratch
    VX_DST_OLD = 11,            // old destination bits for masked stores
    VX_ACC_SCALAR = 14,          // reduce: live-in scalar half of the sum
    VX_LANES = 12,              // lane position vector for search
    VX_SCRATCH = XMM_SCRATCH,   // 15: shared scratch
};

#define VEC_MAX_FIXUPS 64
#define VEC_MAX_CONSTS 16

// pending rip-relative constant load to patch once the pool is staged
typedef struct {
    size_t at;                // disp32 field offset in the code buffer
    uint64_t bits;            // canonical lane value being splatted
} VecRipFixup;

// staged constants: qwords appended after the loop body, 32-byte spaced
typedef struct {
    uint64_t bits[VEC_MAX_CONSTS];
    int      count;
    size_t   data_off;         // buffer offset where constants begin
} VecConsts;

// registers a constant for splatting; returns its staged 32-byte-aligned slot
static int vec_stage_const(VecConsts* c, uint64_t bits) {
    for (int i = 0; i < c->count; i++)
        if (c->bits[i] == bits) return i;                    // already staged
    if (c->count >= VEC_MAX_CONSTS) return -1;                // staging full
    c->bits[c->count++] = bits;
    return c->count - 1;
}

// emits the constant staging area and patches every rip-relative splat site
static void vec_flush_consts(CodeBuf* cb, VecConsts* c, VecRipFixup* fx, int n_fx) {
    // pad to 32-byte alignment within the buffer (mmap pages are 4k aligned)
    while (cb->len & 31) emit_u8(cb, 0xCC);                   // int3 padding
    size_t base = cb->len;                                    // constants start here
    for (int i = 0; i < c->count; i++) {                      // stage each qword
        emit_u64(cb, c->bits[i]);
        for (int k = 0; k < 24; k++) emit_u8(cb, 0);          // pad to 32 bytes
    }
    for (int i = 0; i < n_fx; i++) {                          // patch splat sites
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
static const int kNodeXmm[JIT_VEC_MAX_NODES] = { 0, 1, 2, 3, 4, 5, 6, 9, 10, 12, 11, 13 };

// stores xmm `xr` to regs[slot] through the incoming frame pointer argument
static void vec_store_reg(CodeBuf* cb, const X86_64Abi* abi, int xr, int slot) {
    x86_emit_movsd_store_base(cb, abi->frame_reg, xr, slot * 8);
}

// width-parameterized packed move: dst <- src
static void vec_mov(CodeBuf* b, JitVecWidth w, int dst, int src) {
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
static void vec_op(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src) {
    if (w == JIT_VEC_AVX2) {
        vex_pd_rrr(b, op, dst, dst, src, 0x01);
    } else {
        sse_pd_rr(b, op, dst, src);
    }
}

// width-parameterized compare: dst <- s1 cmp s2 with cmppd predicate
static void vec_cmp(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2, uint8_t pred) {
    if (w == JIT_VEC_AVX2) {
        vex_cmppd(b, dst, s1, s2, pred);
    } else {
        sse_movapd(b, dst, s1);                               // destructive form
        sse_cmppd(b, dst, s2, pred);
    }
}

// width-parameterized packed load [base+disp] -> dst
static void vec_load(CodeBuf* b, JitVecWidth w, int dst, int base, int32_t disp) {
    if (w == JIT_VEC_AVX2) vex_load_pd(b, dst, base, disp);
    else                   sse_load_pd(b, dst, base, disp);
}

// width-parameterized packed store [base+disp] <- src
static void vec_store(CodeBuf* b, JitVecWidth w, int src, int base, int32_t disp) {
    if (w == JIT_VEC_AVX2) vex_store_pd(b, src, base, disp);
    else                   sse_store_pd(b, src, base, disp);
}

// width-parameterized movmskpd eax, src; returns the lane count
static int vec_movmsk(CodeBuf* b, JitVecWidth w, int src) {
    if (w == JIT_VEC_AVX2) { vex_movmskpd(b, src); return 4; }
    sse_movmskpd(b, src);
    return 2;
}

// width-parameterized scalar op: dst <- dst op src (addsd/subsd/...)
static void vec_op_sd(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src) {
    if (w == JIT_VEC_AVX2) {
        vex_sd_rrr(b, op, dst, dst, src);
    } else {
        sse_op_sd(b, op, dst, src);
    }
}

// folds the vector accumulator into the scalar one: scalar += sum(lanes)
static void vec_fold_reduce(CodeBuf* cb, JitVecWidth w, bool avx) {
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
static void vec_splat_const(CodeBuf* b, JitVecWidth w, int dst, uint64_t bits,
                            VecConsts* consts, VecRipFixup* fx, int* n_fx) {
    int slot = vec_stage_const(consts, bits);
    if (slot < 0) return;                                     // staging full; reject upstream
    if (w == JIT_VEC_AVX2) {
        size_t at = vex_broadcast_rip(b, dst);
        fx[(*n_fx)++] = (VecRipFixup){ at, bits };
    } else {
        // movsd dst, [rip+disp32]; shufpd dst, dst, 0
        emit_u8(b, 0xF2);
        x86_rex_r(b, dst);
        emit_u8(b, 0x0F); emit_u8(b, 0x10);
        emit_u8(b, 0x05 | ((dst & 7) << 3));
        size_t at = b->len;
        emit_i32(b, 0);
        fx[(*n_fx)++] = (VecRipFixup){ at, bits };
        sse_shufpd_low(b, dst);
    }
}

// jit-wide abi pointer so node helpers can reach the frame register
static const X86_64Abi* g_vec_abi = NULL;

// emits one dataflow node's vector computation
static void emit_vec_node(CodeBuf* cb, JitVecWidth w, JitVecPlan* plan,
                          int node, VecConsts* consts, VecRipFixup* fx, int* n_fx) {
    JitVecNode* n = &plan->nodes[node];
    int xd = kNodeXmm[node];                                  // this node's register
    if (n->is_livein) {                                       // live-in scalar
        // splat from regs[slot] once, before the chunk loop runs
        x86_emit_movsd_load_base(cb, g_vec_abi->frame_reg, xd, n->slot * 8);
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
    int lhs = n->lhs >= 0 ? kNodeXmm[n->lhs] : -1;             // operand registers
    int rhs = n->rhs >= 0 ? kNodeXmm[n->rhs] : -1;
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

// emits the fused tag test
static void emit_vec_tag_check(CodeBuf* cb, JitVecWidth w,
                               const int* tested, int n_tested, size_t* fail_at) {
    if (n_tested <= 0) return;                                // nothing to test
    // nan-boxing: non-numbers carry (x & QNAN_MASK) == QNAN_MASK exactly
    if (n_tested == 1) {
        // any lane still equal to the full mask means a nan-boxed non-number: bail
        vec_mov(cb, w, VX_TMP, VX_QNAN);                      // tmp = mask
        vec_op(cb, w, 0x54, VX_TMP, tested[0]);               // andpd tmp, tested
        vec_cmp(cb, w, VX_TMP, VX_TMP, VX_QNAN, 0);           // tmp = (t == mask)
        vec_movmsk(cb, w, VX_TMP);                            // eax = lane bits
        emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                  // test eax, eax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz fail
        *fail_at = cb->len;
        emit_i32(cb, 0);
        return;
    }
    if (w == JIT_VEC_AVX2 && n_tested == 1) {
        // vptest tested, qnanmask: ZF = (src & mask) == 0, one instruction
        // c4 e2/x 7d 17 /r (0F38), validated against gas
        int src = tested[0];
        // reg field = mask (VX_QNAN), rm field = tested; byte1 R bit tracks
        // the REG operand's extension, B bit the RM's — both inverted
        emit_u8(cb, 0xC4);
        emit_u8(cb, (uint8_t)((((VX_QNAN >> 3) ^ 1) << 7) | (1 << 6) |
                              (((src >> 3) ^ 1) << 5) | 0x02));
        emit_u8(cb, (uint8_t)((0xF << 3) | (1 << 2) | 0x01)); // vvvv=1111, pp=66
        emit_u8(cb, 0x17);                                     // vptest
        emit_u8(cb, 0xC0 | ((VX_QNAN & 7) << 3) | (src & 7));
        emit_u8(cb, 0x74);                                     // jz ok (no tags)
        emit_u8(cb, 0x06);                                     // skip the 6-byte bail
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz fail
        *fail_at = cb->len;
        emit_i32(cb, 0);
        return;
    }
    vec_mov(cb, w, VX_TMP, tested[0]);                        // accumulator reg
    for (int i = 1; i < n_tested; i++)
        vec_op(cb, w, 0x56, VX_TMP, tested[i]);               // orpd merges lanes
    vec_op(cb, w, 0x54, VX_TMP, VX_QNAN);                     // andpd keeps tag bits
    vec_cmp(cb, w, VX_TMP, VX_TMP, VX_QNAN, 0);               // lanes matching the mask
    vec_movmsk(cb, w, VX_TMP);                                // eax = lane bits
    emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                      // test eax, eax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                     // jnz fail
    *fail_at = cb->len;
    emit_i32(cb, 0);
}

// emits the complete vectorized loop variant for a validated plan
static void reverse_lanes(CodeBuf* b, JitVecWidth w, int xd) {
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
static void bool_mask_to_bool(CodeBuf* b, JitVecWidth w, int mask,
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
    size_t reduce_fail_ats[4];                             // reduce exactness bails
    int n_reduce_fails = 0;

    size_t mark = cb->len;                                    // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);

    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));

    // staged constants begin with the qnan tag mask every chunk reuses
    vec_splat_const(cb, w, VX_QNAN, X86_QNAN_MASK, &consts, fixups, &n_fx);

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

    // reduce accumulates in a zeroed vector and folds the horizontal sum into
    // the live-in scalar at exit, so no lane ever holds a partial sum alone
    if (plan.shape == JIT_VECSHAPE_REDUCE) {
        x86_emit_movsd_load_base(cb, abi->frame_reg, VX_ACC_SCALAR, plan.acc_slot * 8);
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
        x86_emit_movsd_load_base(cb, abi->frame_reg, VX_ACC, plan.acc_slot * 8);

    // trip count and element index; gate against the profitability minimum
    x86_emit_movsd_load_base(cb, abi->frame_reg, 0, end_reg * 8);   // xmm0 = end
    x86_emit_movsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);   // xmm1 = start
    if (!descending) x86_emit_sse_arith_rr(cb, 0x5C, 0, 1);   // subsd: end - start
    else             x86_emit_sse_arith_rr(cb, 0x5C, 1, 0);   // subsd: start - end
    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);           // bits of 1.0
    x86_emit_movq_xmm_rax(cb, 2);                              // xmm2 = 1.0
    x86_emit_sse_arith_rr(cb, 0x58, 0, 2);                    // + 1.0
    x86_emit_cvttsd2si_gpr64(cb, VG_ACC, 0);                  // r14 = (int64)n
    // iter = start - 1: computed before any bail
    x86_emit_movsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);
    x86_emit_sse_arith_rr(cb, 0x5C, 1, 2);                   // subsd xmm1, 1.0
    x86_emit_cvttsd2si_gpr64(cb, VG_ITER, 1);                // r15 = iter
    // a resumed loop (var > 1) must start at its first element
    {
        // rax = iter (mov rax, r15)
        emit_u8(cb, 0x4C); emit_u8(cb, 0x89); emit_u8(cb, 0xF8);   // mov rax, r15
        if (plan.dst_tbl >= 0) {                                   // rbx += rax*8
            emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x1C);
            emit_u8(cb, 0xC3);                                     // lea rbx, [rbx+rax*8]
        }
        for (int k = 0; k < plan.n_srcs; k++) {                    // srcs += rax*8
            int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
            uint8_t rex = (gpr >= 8 ? 0x49 : 0x48);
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
        x86_emit_movsd_load_base(cb, abi->frame_reg, 1, cmp_slot * 8);
        x86_emit_cvttsd2si_gpr64(cb, X86_RCX, 1);                  // rcx = bound
        emit_u8(cb, 0x48); emit_u8(cb, 0x39); emit_u8(cb, 0xC8);  // cmp rax, rcx
        emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                     // jl capacity bail
        cap_bail_at = cb->len;
        emit_i32(cb, 0);
    }
    x86_emit_mov_r64_imm32(cb, X86_RAX, (uint64_t)plan.n_min);
    emit_u8(cb, 0x49); emit_u8(cb, 0x39); emit_u8(cb, 0xC6);  // cmp r14, rax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                     // jl short_trips
    size_t gate_patch = cb->len;
    emit_i32(cb, 0);

    // hoisted nodes
    for (int i = 0; i < plan.n_nodes; i++) {
        if (plan.nodes[i].is_load) continue;
        if (plan.nodes[i].is_livein || plan.nodes[i].constant)
            emit_vec_node(cb, w, &plan, i, &consts, fixups, &n_fx);
    }

    // vector chunk loop: while (r14 >= vf)
    size_t loop_top = cb->len;
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFE);
    emit_u8(cb, (uint8_t)vf);                                  // cmp r14d, vf
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                      // jl chunks_done
    size_t chunks_done_patch = cb->len;
    emit_i32(cb, 0);

    // load lanes for the source tables
    int load_nodes[JIT_VEC_MAX_NODES];
    int n_loads = 0;
    for (int i = 0; i < plan.n_nodes; i++)
        if (plan.nodes[i].is_load) load_nodes[n_loads++] = i;
    for (int i = 0; i < n_loads; i++) {
        int node = load_nodes[i];
        int base = (plan.nodes[node].src_tbl == plan.src_tbls[0] && plan.n_srcs > 0)
                 ? VG_SRC0 : VG_SRC1;
        int xd = kNodeXmm[node];
        vec_load(cb, w, xd, base, 0);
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

    // fused tag test on every loaded chunk: one branch per chunk, not element
    emit_vec_tag_check(cb, w, load_nodes, n_loads, &tag_fail_at);

    // per-chunk compute: only non-hoisted nodes remain (loads re-read memory)
    for (int i = 0; i < plan.n_nodes; i++) {
        if (plan.nodes[i].is_load || plan.nodes[i].is_livein ||
            plan.nodes[i].constant) continue;
        emit_vec_node(cb, w, &plan, i, &consts, fixups, &n_fx);
    }

    // shape-specific effect
    if (plan.shape == JIT_VECSHAPE_MAP || plan.shape == JIT_VECSHAPE_ZIP ||
        plan.shape == JIT_VECSHAPE_FILL) {
        int v = plan.store_value_node >= 0 ? kNodeXmm[plan.store_value_node]
                                           : VX_SCRATCH;
        if (plan.store_value_node < 0) {
            if (plan.fill_const) {
                // folded pool constant: splat the literal directly
                uint64_t bits; double fv = plan.fill_const_value;
                memcpy(&bits, &fv, 8);
                vec_splat_const(cb, w, v, bits, &consts, fixups, &n_fx);
            } else {
                x86_emit_movsd_load_base(cb, abi->frame_reg, v, plan.fill_slot * 8);
            }
        }
        if (descending) reverse_lanes(cb, w, v);
        vec_store(cb, w, v, VG_DST, 0);
    } else if (plan.shape == JIT_VECSHAPE_SELECT) {
        vec_cmp(cb, w, VX_MASK,
                kNodeXmm[plan.g_lhs_node],
                plan.g_rhs_node >= 0 ? kNodeXmm[plan.g_rhs_node] : VX_SCRATCH,
                (uint8_t)plan.g_pred);
        int v = plan.store_value_node >= 0 ? kNodeXmm[plan.store_value_node]
                                           : VX_SCRATCH;
        if (plan.store_value_node < 0) {
            if (plan.fill_const) {
                uint64_t bits; double fv = plan.fill_const_value;
                memcpy(&bits, &fv, 8);
                vec_splat_const(cb, w, v, bits, &consts, fixups, &n_fx);
            } else {
                x86_emit_movsd_load_base(cb, abi->frame_reg, v, plan.fill_slot * 8);
            }
        }
        if (plan.store_bool) {
            // t[i] = cond: materialize MAKE_BOOL bit patterns per lane
            bool_mask_to_bool(cb, w, VX_MASK, VX_SCRATCH, &consts, fixups, &n_fx);
            v = VX_SCRATCH;
        }
        if (descending) reverse_lanes(cb, w, VX_MASK), reverse_lanes(cb, w, v);
        if (avx) {
            vec_load(cb, w, VX_DST_OLD, VG_DST, 0);           // old bits
            // sign(mask)=1 (guard true) must keep the NEW value
            vex_blendvpd(cb, VX_ACC, VX_DST_OLD, v, VX_MASK); // masked select
            vec_store(cb, w, VX_ACC, VG_DST, 0);
        } else {
            vec_load(cb, w, VX_DST_OLD, VG_DST, 0);           // old bits
            // acc = (new & mask) | (~mask & old)
            vec_mov(cb, w, VX_ACC, v);                        // acc = new
            vec_op(cb, w, 0x54, VX_ACC, VX_MASK);             // acc &= mask
            vec_mov(cb, w, VX_ACC_SCALAR, VX_MASK);           // acc2 = mask
            vec_op(cb, w, 0x55, VX_ACC_SCALAR, VX_DST_OLD);   // acc2 = ~mask & old
            vec_op(cb, w, 0x56, VX_ACC, VX_ACC_SCALAR);       // acc |= acc2
            vec_store(cb, w, VX_ACC, VG_DST, 0);              // store blended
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
        emit_u8(cb, 0xF2);
        x86_rex_r(cb, VX_TMP);                                 // extends the xmm dest
        emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);                  // cvtsi2sd tmp, eax
        emit_u8(cb, 0xC0 | ((VX_TMP & 7) << 3) | (X86_RAX & 7));  // reg=dst, rm=eax
        vec_op_sd(cb, w, 0x58, VX_ACC, VX_TMP);                // addsd acc, hits
    } else if (plan.shape == JIT_VECSHAPE_REDUCE) {
        // exact integer sum: vector accumulator plus a per-chunk term check
        int term = kNodeXmm[plan.red_term_node];
        // acc += term (packed); committed only after the checks below pass
        uint64_t max_int = 0x433FFFFFFFFFFFFFULL;              // 2^53-1
        vec_splat_const(cb, w, VX_TMP, max_int, &consts, fixups, &n_fx);
        vec_mov(cb, w, VX_SCRATCH, term);
        // abs: andpd with ~sign
        vec_splat_const(cb, w, VX_TMP, 0x7FFFFFFFFFFFFFFFULL,
                        &consts, fixups, &n_fx);
        vec_op(cb, w, 0x54, VX_SCRATCH, VX_TMP);                // |term| lanes
        vec_splat_const(cb, w, VX_TMP, max_int, &consts, fixups, &n_fx);
        vec_cmp(cb, w, VX_TMP, VX_SCRATCH, VX_TMP, 1);          // lt: |term| < 2^53-1
        // fails when any lane is NOT lt: cmp with predicate 5
        vec_movmsk(cb, w, VX_TMP);                             // eax
        int lanes_all = (1 << vf) - 1;
        emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)lanes_all);  // cmp eax, all-ones
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz scalar_fail
        reduce_fail_ats[n_reduce_fails++] = cb->len;
        emit_i32(cb, 0);
        // integer-ness per chunk: t = (term + 2^52) - 2^52 must equal term
        uint64_t magic = 0x4330000000000000ULL;                // 2^52
        vec_splat_const(cb, w, VX_TMP, magic, &consts, fixups, &n_fx);
        vec_mov(cb, w, VX_SCRATCH, term);
        vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);                // term + 2^52
        vec_splat_const(cb, w, VX_TMP, 0xC330000000000000ULL, &consts, fixups, &n_fx); // -2^52
        vec_op(cb, w, 0x58, VX_SCRATCH, VX_TMP);                // (t) - 2^52
        vec_cmp(cb, w, VX_TMP, VX_SCRATCH, term, 0);            // eq: rounded back?
        vec_movmsk(cb, w, VX_TMP);
        emit_u8(cb, 0x3D); emit_u32(cb, (uint32_t)lanes_all);
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jnz scalar_fail
        reduce_fail_ats[n_reduce_fails++] = cb->len;
        emit_i32(cb, 0);

        // checks passed for every lane: now the chunk may commit
        vec_op(cb, w, 0x58, VX_ACC, term);                      // acc += term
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
            emit_u8(cb, 0xF2); emit_u8(cb, 0x49);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
            emit_u8(cb, 0xC0 | (VX_ACC << 3) | 7);              // cvtsi2sd acc, r15
        } else if (plan.hit_kind == JIT_VECHIT_CONST) {
            uint64_t bits; double v = plan.hit_const; memcpy(&bits, &v, 8);
            x86_emit_movabs_rax(cb, bits);
            x86_emit_movq_xmm_rax(cb, VX_ACC);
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

    // advance: iter += vf; trip -= vf; table bases += vf elements
    size_t advance_label = cb->len;
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC7);
    emit_u8(cb, (uint8_t)vf);                                  // add r15, vf
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
    emit_u8(cb, (uint8_t)vf);                                  // sub r14, vf
    if (plan.dst_tbl >= 0) {                                   // dst base += vf*8
        emit_u8(cb, 0x48); emit_u8(cb, 0x81); emit_u8(cb, 0xC3);
        emit_i32(cb, vf * 8);
    }
    for (int k = 0; k < plan.n_srcs; k++) {                    // src bases += vf*8
        int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
        emit_u8(cb, gpr >= 8 ? 0x49 : 0x48);
        emit_u8(cb, 0x81); emit_u8(cb, 0xC0 | (gpr & 7));
        emit_i32(cb, vf * 8);
    }
    emit_u8(cb, 0xE9);                                         // jmp loop_top
    int32_t back_rel = (int32_t)loop_top - (int32_t)(cb->len + 4);
    emit_i32(cb, back_rel);

    // chunks-done: fewer than vf elements remain, or a guard tripped
    size_t slow_exit = cb->len;
    emit_u8(cb, 0x45); emit_u8(cb, 0x85); emit_u8(cb, 0xF6);   // test r14d, r14d
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                     // jnz real_bail
    exhausted_patch = cb->len;
    emit_i32(cb, 0);
    // exhausted: var = iter + 1 = end + 1, the value a finished loop leaves
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                          // cvtsi2sd xmm0, rax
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
    emit_u8(cb, 0x66); emit_u8(cb, 0x0F); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);                                          // xorpd xmm0, xmm0
    emit_leave_ret(cb, abi, base_frame);
    size_t real_bail = cb->len;
    // var = iter + 1: the counter value the scalar loop should resume at
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                          // cvtsi2sd xmm0, rax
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
    emit_u8(cb, 0xF2); emit_u8(cb, 0x0F); emit_u8(cb, 0x10);   // movsd xmm0, [rip+d32]
    emit_u8(cb, 0x05);
    // a rip-relative load of 1.0
    size_t one_at = cb->len;
    emit_i32(cb, 0);
    if (n_fx < VEC_MAX_FIXUPS) {
        uint64_t one_bits = 0x3FF0000000000000ULL;
        int slot = vec_stage_const(&consts, one_bits);
        if (slot >= 0) fixups[n_fx++] = (VecRipFixup){ one_at, one_bits };
    }
    emit_leave_ret(cb, abi, base_frame);

    // found exit (search): result in xmm7, element idx (+1) in r15
    size_t found_exit = cb->len;
    vec_store_reg(cb, abi, VX_ACC, plan.acc_slot);              // regs[hit] = result
    // var = last executed counter value
    emit_u8(cb, 0x48); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);  // inc rax
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                        // cvtsi2sd xmm0, rax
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
    emit_u8(cb, 0x4C); emit_u8(cb, 0x8D); emit_u8(cb, 0x04);
    emit_u8(cb, 0x37);                                        // lea rax, [r15+r14]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);  // inc rax
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                        // cvtsi2sd xmm0, rax
    vec_store_reg(cb, abi, 0, var_reg);
    // fall through to the shared restore below

    // shared restore/return: completed, so xmm0 = 0.0
    size_t shared_ret = cb->len;
    emit_u8(cb, 0x66); emit_u8(cb, 0x0F); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);                                          // xorpd xmm0, xmm0
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    if (avx) vex_zero_upper(cb);
    emit_leave_ret(cb, abi, base_frame);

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

    *out_fn = (void*)(cb->buf + mark);
    return true;
}