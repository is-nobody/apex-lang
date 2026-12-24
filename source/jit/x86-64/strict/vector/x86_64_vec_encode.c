// source/jit/x86-64/strict/vector/x86_64_vec_encode.c
// Runtime CPU probe and SSE/VEX instruction encoders
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_vec_internal.h"
#include "x86_64_emit_internal.h"
#include "jit_vec.h"
#include "vm_value.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

VecCpuCaps vec_caps = { false, false };

// runs cpuid leaf `leaf` (subleaf 0) and stores eax..edx into out[4]
static void vec_cpuid(unsigned leaf, unsigned* out) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(0));
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
}

// probes avx2 support; ymm state must be os-enabled (xsave) or avx traps
void vec_probe_cpu(void) {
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
void sse_pd_rr(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits cmppd dst, src, pred — packed compare into all-ones/all-zeros mask
void sse_cmppd(CodeBuf* b, int dst, int src, uint8_t pred) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, 0xC2);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
    emit_u8(b, pred);
}

// emits movapd dst, src — full-width aligned register move
void sse_movapd(CodeBuf* b, int dst, int src) {
    sse_pd_rr(b, 0x28, dst, src);
}

// emits movupd dst, [base+disp32] — unaligned packed load
void sse_load_pd(CodeBuf* b, int dst, int base, int32_t disp) {
    emit_u8(b, 0x66);
    x86_rex_rb_gpr(b, dst, base);
    emit_u8(b, 0x0F); emit_u8(b, 0x10);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits movupd [base+disp32], src — unaligned packed store
void sse_store_pd(CodeBuf* b, int src, int base, int32_t disp) {
    emit_u8(b, 0x66);
    x86_rex_rb_gpr(b, src, base);
    emit_u8(b, 0x0F); emit_u8(b, 0x11);
    emit_u8(b, 0x80 | ((src & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits movmskpd eax, src — sign bits of each lane into eax (returns lane count)
int sse_movmskpd(CodeBuf* b, int src) {
    emit_u8(b, 0x66);
    x86_rex_r(b, src);
    emit_u8(b, 0x0F); emit_u8(b, 0x50);
    emit_u8(b, 0xC0 | (src & 7));                             // reg field = eax
    return 2;
}

// emits <op>sd dst, src — scalar-double op, register-register
void sse_op_sd(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0xF2);
    x86_rex_rb(b, dst, src);
    emit_u8(b, 0x0F); emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits shufpd dst, dst, 0 — broadcast the low lane to both positions
void sse_shufpd_low(CodeBuf* b, int dst) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, dst, dst);
    emit_u8(b, 0x0F); emit_u8(b, 0xC6);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (dst & 7));
    emit_u8(b, 0x00);
}

// emits a non-destructive packed op dst <- src1 op src2 (0f, no escape)
void vex_pd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (1 << 2) | pp));
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}

// emits vcmppd dst, src1, src2, pred — packed compare with predicate imm8
void vex_cmppd(CodeBuf* b, int dst, int s1, int s2, uint8_t pred) {
    vex_pd_rrr(b, 0xC2, dst, s1, s2, 0x01);
    emit_u8(b, pred);
}

// emits vroundpd dst, src, imm8 — VEX.256.66.0F3A.W0 09 /r ib (sse4.1+)
void vex_roundpd(CodeBuf* b, int dst, int src, uint8_t imm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((src >> 3) ^ 1) << 5) | 0x03)); // m-mmmm: 0F3A
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));   // vvvv=1111, L=1, 66
    emit_u8(b, 0x09);                                     // roundpd opcode
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
    emit_u8(b, imm);
}

// emits vmovupd dst, [base+disp32] — unaligned packed load (0f 10)
void vex_load_pd(CodeBuf* b, int dst, int base, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));   // vvvv=1111
    emit_u8(b, 0x10);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovupd [base+disp32], src — unaligned packed store (0f 11)
void vex_store_pd(CodeBuf* b, int src, int base, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((src >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));
    emit_u8(b, 0x11);
    emit_u8(b, 0x80 | ((src & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovmskpd eax, src — lane sign bits into eax; lanes = 4
void vex_movmskpd(CodeBuf* b, int src) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((1 << 7) | (1 << 6) | (((src >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));  // vvvv=1111
    emit_u8(b, 0x50);
    emit_u8(b, 0xC0 | (src & 7));                           // reg field = eax
}

// emits vbroadcastsd dst, [rip+disp32]; returns the disp32 patch site
size_t vex_broadcast_rip(CodeBuf* b, int dst) {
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
void vex_broadcast_sd_reg(CodeBuf* b, int dst, int src) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((src >> 3) ^ 1) << 5) | 0x02));    // 0F38
    emit_u8(b, (uint8_t)((0xF << 3) | (1 << 2) | 0x01));     // vvvv=1111, L1, pp66, W0
    emit_u8(b, 0x19);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits vaddpd dst, dst, [rip+disp32]; returns the disp32 patch site
size_t vex_addpd_rip(CodeBuf* b, int dst) {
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
void vex_blendvpd(CodeBuf* b, int dst, int s1, int s2, int sel) {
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
void vex_zero_upper(CodeBuf* b) {
    emit_u8(b, 0xC5); emit_u8(b, 0xF8); emit_u8(b, 0x77);
}

// emits a scalar-double vex op dst <- src1 op src2, 128-bit (pp=F3, L=0)
void vex_sd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((s2 >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~s1 & 0xF) << 3) | (0 << 2) | 0x03));
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (s2 & 7));
}