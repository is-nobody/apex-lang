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

// emits vbroadcastsd dst, src (register form: low qword fills all lanes)
static void vex_broadcast_sd_reg(CodeBuf* b, int dst, int src) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((src >> 3) ^ 1) << 5) | 0x02));    // 0F38
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));     // vvvv=1111, L1, pp66, W0
    emit_u8(b, 0x19);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits vaddpd dst, dst, [rip+disp32]; returns the disp32 patch site
static size_t vex_addpd_rip(CodeBuf* b, int dst) {
    emit_u8(b, 0xC5);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | ((~dst & 0xF) << 3) |
                         (1 << 2) | 0x01));                   // VEX2: s1 = dst, L1, pp66
    emit_u8(b, 0x58);                                        // addpd
    emit_u8(b, 0x05 | ((dst & 7) << 3));                      // modrm: rip, reg = dst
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
    int raw_slot;             // >= 0: contiguous 32-byte blob id instead
} VecRipFixup;

// staged constants: qwords appended after the loop body, 32-byte spaced,
// followed by contiguous 32-byte lane blobs
typedef struct {
    uint64_t bits[VEC_MAX_CONSTS];
    int      count;
    size_t   data_off;         // buffer offset where constants begin
    uint64_t raw[VEC_MAX_CONSTS][4];  // 32-byte contiguous blobs (lane offsets)
    int      raw_count;         // blobs staged so far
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
static const X86_64Abi* g_vec_abi = NULL;

// per-node register: default mapping, optionally overridden per chunk group
static int vec_node_reg(int node, const int* regmap) {
    if (node < 0 || node >= JIT_VEC_MAX_NODES) return -1;    // no such node
    if (regmap && regmap[node] >= 0)
        return regmap[node];                                 // group-specific home
    return kNodeXmm[node];                                   // default home
}

// emits one dataflow node's vector computation
static void emit_vec_node(CodeBuf* cb, JitVecWidth w, JitVecPlan* plan,
                          int node, const int* regmap, VecConsts* consts,
                          VecRipFixup* fx, int* n_fx) {
    JitVecNode* n = &plan->nodes[node];
    int xd = vec_node_reg(node, regmap);                     // this node's register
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
static void vec_op_rrr(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int s1, int s2) {
    if (w == JIT_VEC_AVX2) {
        vex_pd_rrr(b, op, dst, s1, s2, 0x01);
    } else {
        vec_mov(b, w, dst, s1);                                 // sse2: two-op form
        vec_op(b, w, op, dst, s2);
    }
}

// width-generic three-operand andpd: dst = s1 & s2
static void vec_and_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2) {
    vec_op_rrr(b, w, 0x54, dst, s1, s2);                        // vandpd
}

// width-generic three-operand orpd: dst = s1 | s2
static void vec_or_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2) {
    vec_op_rrr(b, w, 0x56, dst, s1, s2);                        // vorpd
}

// emits the fused tag test
static void emit_vec_tag_check(CodeBuf* cb, JitVecWidth w,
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
static void vex128_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));   // m-mmmmm = 0F
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | pp));         // W=0, L=0
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}

// emits vunpcklpd dst, s1, s2 (128-bit): [s1.low, s2.low]
static void vex128_unpcklpd(CodeBuf* b, int dst, int s1, int s2) {
    vex128_rrr(b, 0x14, dst, s1, s2, 0x01);                  // pp=66, 0F 14 = unpcklpd
}

// emits vinsertf128 dst, s1, xmm_s2, imm (256-bit): halves per imm
static void vex_insertf128(CodeBuf* b, int dst, int s1, int s2, uint8_t imm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x03));    // m-mmmmm = 0F3A
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (1 << 2) | 0x01));  // L=1, pp=66
    emit_u8(b, 0x18);                                        // vinsertf128 (0F3A 18)
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
    emit_u8(b, imm);
}

// emits cvtsi2sd xmm_dst, gpr64 (signed 64-bit int -> double)
static void esc_cvtsi2sd(CodeBuf* b, int xmm, int gpr) {
    // vcvtsi2sd (VEX-encoded): the legacy sse form mixed into the 256-bit chunk loop
    // triggers an avx<->sse transition stall of hundreds of cycles per call on many cpus
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((gpr >> 3) ^ 1) << 5) | 0x01));    // 0F, no index
    emit_u8(b, (uint8_t)(0x80 | ((~xmm & 0xF) << 3) | 0x03)); // W1, src1=xmm, F2
    emit_u8(b, 0x2A);
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));
}

// broadcasts a live-in scalar from the frame into a 256-bit register
static void esc_broadcast_frame(CodeBuf* cb, const X86_64Abi* abi, int dst, int slot) {
    x86_emit_movsd_load_base(cb, abi->frame_reg, dst, slot * 8);  // lane 0 = value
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
static bool emit_escape_shape(const X86_64Abi* abi, JITContext* ctx,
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
    x86_emit_movsd_load_base(cb, abi->frame_reg, VE_CNT, plan->esc_count_slot * 8);

    // trip count (r14) and 0-based element index (r15); ascending only
    x86_emit_movsd_load_base(cb, abi->frame_reg, 0, end_reg * 8);   // xmm0 = end
    x86_emit_movsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);   // xmm1 = start
    x86_emit_sse_arith_rr(cb, 0x5C, 0, 1);                    // subsd: end - start
    x86_emit_movabs_rax(cb, one_bits);                        // rax = bits of 1.0
    x86_emit_movq_xmm_rax(cb, 2);                             // xmm2 = 1.0
    x86_emit_sse_arith_rr(cb, 0x58, 0, 2);                    // + 1.0 -> n
    x86_emit_cvttsd2si_gpr64(cb, VG_ACC, 0);                  // r14 = (int64)n
    x86_emit_movsd_load_base(cb, abi->frame_reg, 1, var_reg * 8);
    x86_emit_sse_arith_rr(cb, 0x5C, 1, 2);                    // subsd start, 1.0
    x86_emit_cvttsd2si_gpr64(cb, VG_ITER, 1);                 // r15 = start - 1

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

    // fast lockstep variant: with a whole-number iteration bound the per-lane iteration counters fold away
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
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                         // cvtsi2sd xmm0, rax
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = final
    vec_store_reg(cb, abi, VE_CNT, plan->esc_count_slot);      // regs[count] = total
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    vex_zero_upper(cb);
    emit_u8(cb, 0x66); emit_u8(cb, 0x0F); emit_u8(cb, 0x57);
    emit_u8(cb, 0xC0);                                         // xorpd xmm0, xmm0
    emit_leave_ret(cb, abi, base_frame);
    size_t real_bail = cb->len;
    // bail: var = iter + 1 (resume point); publish the partial counter; 1.0
    emit_u8(cb, 0x49); emit_u8(cb, 0x8D); emit_u8(cb, 0x07);   // lea rax, [r15]
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);   // inc rax
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0);                                         // cvtsi2sd xmm0, rax
    vec_store_reg(cb, abi, 0, var_reg);                        // regs[var] = resume
    vec_store_reg(cb, abi, VE_CNT, plan->esc_count_slot);      // regs[count] partial
    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));
    vex_zero_upper(cb);
    emit_u8(cb, 0xF2); emit_u8(cb, 0x0F); emit_u8(cb, 0x10);   // movsd xmm0, [rip+d32]
    emit_u8(cb, 0x05);
    size_t one_at = cb->len;
    emit_i32(cb, 0);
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
    size_t reduce_fail_ats[8];                             // reduce exactness bails
    int n_reduce_fails = 0;

    size_t mark = cb->len;                                    // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);

    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(save_rbx));
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(save_r12));
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(save_r13));
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(save_r14));
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(save_r15));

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
            emit_vec_node(cb, w, &plan, i, NULL, &consts, fixups, &n_fx);
    }

    // load lanes for the source tables
    int load_nodes[JIT_VEC_MAX_NODES];
    int n_loads = 0;
    for (int i = 0; i < plan.n_nodes; i++)
        if (plan.nodes[i].is_load) load_nodes[n_loads++] = i;

    // reduce 4x path
    int red_home[5] = { -1, -1, -1, -1, -1 };
    bool red_batched = avx && plan.shape == JIT_VECSHAPE_REDUCE &&
                       !descending && n_loads == 1 &&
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
                if (plan.nodes[i].is_livein || plan.nodes[i].constant) continue;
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
            int base = (plan.nodes[node].src_tbl == plan.src_tbls[0] && plan.n_srcs > 0)
                     ? VG_SRC0 : VG_SRC1;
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
            if (plan.nodes[i].is_load || plan.nodes[i].is_livein ||
                plan.nodes[i].constant) continue;
            emit_vec_node(cb, w, &plan, i, regmap, &consts, fixups, &n_fx);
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
                x86_emit_movsd_load_base(cb, abi->frame_reg, v, plan.fill_slot * 8);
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
                x86_emit_movsd_load_base(cb, abi->frame_reg, VX_SCRATCH,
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
                    x86_emit_movsd_load_base(cb, abi->frame_reg, v,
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
        emit_u8(cb, 0xF2);
        x86_rex_r(cb, VX_TMP);                                 // extends the xmm dest
        emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);                  // cvtsi2sd tmp, eax
        emit_u8(cb, 0xC0 | ((VX_TMP & 7) << 3) | (X86_RAX & 7));  // reg=dst, rm=eax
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

    // advance: iter += unroll*vf; trip -= unroll*vf; table bases += unroll*vf
    size_t advance_label = cb->len;
    emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xC7);
    emit_u8(cb, (uint8_t)(unroll * vf));                       // add r15, unroll*vf
    emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xEE);
    emit_u8(cb, (uint8_t)(unroll * vf));                       // sub r14, unroll*vf
    if (plan.dst_tbl >= 0) {                                   // dst base += unroll*vf*8
        emit_u8(cb, 0x48); emit_u8(cb, 0x81); emit_u8(cb, 0xC3);
        emit_i32(cb, unroll * vf * 8);
    }
    for (int k = 0; k < plan.n_srcs; k++) {                    // src bases += unroll*vf*8
        int gpr = k == 0 ? VG_SRC0 : VG_SRC1;
        emit_u8(cb, gpr >= 8 ? 0x49 : 0x48);
        emit_u8(cb, 0x81); emit_u8(cb, 0xC0 | (gpr & 7));
        emit_i32(cb, unroll * vf * 8);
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
        if (slot >= 0) fixups[n_fx++] = (VecRipFixup){ one_at, one_bits, -1 };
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

    *out_fn = (void*)(cb->buf + mark);
    return true;
}