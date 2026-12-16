// source/jit/x86-64/x86_64_common.h
// Implementation of shared x86-64 SSE emitters and XmmCache for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef APEX_JIT_X86_64_COMMON_H
#define APEX_JIT_X86_64_COMMON_H

#include "jit_internal.h"

// modrm base register indices
#define X86_RAX 0
#define X86_RCX 1
#define X86_RDX 2
#define X86_RBX 3
#define X86_RSP 4
#define X86_RBP 5
#define X86_RSI 6
#define X86_RDI 7
#define X86_R8  8
#define X86_R9  9
#define X86_R10 10
#define X86_R11 11
#define X86_R12 12
#define X86_R13 13
#define X86_R14 14
#define X86_R15 15

// xmm0..xmm14 used as slot cache, xmm15 reserved as scratch
#define XMM_CACHE_REGS 15
#define XMM_SCRATCH    15

// nan-boxed NONE bit pattern (QNAN | TAG_NONE<<48)
#define X86_NONE_BITS  0x7FF8000000000000ULL

// nan-box QNAN mask; `(v & X86_QNAN_MASK) == X86_QNAN_MASK` means v is not a plain number
#define X86_QNAN_MASK  0x7FF8000000000000ULL

// nan-boxed MAKE_BOOL base pattern (QNAN | TAG_BOOL<<48); bit 0 carries the value
#define X86_BOOL_BITS  0x7FFA000000000000ULL

// nan-boxed TAG_NAN base pattern (QNAN | TAG_NAN<<48); bit 63 carries the sign
#define X86_NAN_BITS   0x7FFE000000000000ULL

// nan-box tag check for IS_TABLE: (v & X86_TAG_MASK) == X86_TABLE_BITS
#define X86_TAG_MASK    0x7FFF000000000000ULL   // QNAN | (TAG_MASK << 48)
#define X86_TABLE_BITS  0x7FFC000000000000ULL   // QNAN | (TAG_TABLE  << 48)

// emits a rex prefix byte with rex.r set when the sse reg field needs xmm8-xmm15
static inline void x86_rex_r(CodeBuf* b, int xmm) {
    if (xmm >= 8) emit_u8(b, 0x44);
}

// emits a rex prefix byte with rex.r/rex.b set for a register-register sse form
static inline void x86_rex_rb(CodeBuf* b, int dst, int src) {
    if (dst >= 8 || src >= 8)
        emit_u8(b, 0x40 | (dst >= 8 ? 0x04 : 0) | (src >= 8 ? 0x01 : 0));
}

// emits a rex prefix byte with rex.b set when the sse rm field needs xmm8-xmm15
// rex.r + rex.b where the rm field is a GPR base (disp32 modrm form)
static inline void x86_rex_rb_gpr(CodeBuf* b, int reg, int base) {
    if (reg >= 8 || base >= 8)
        emit_u8(b, 0x40 | (reg >= 8 ? 0x04 : 0) | (base >= 8 ? 0x01 : 0));
}

static inline void x86_rex_b(CodeBuf* b, int xmm) {
    if (xmm >= 8) emit_u8(b, 0x41);
}

// emits ucomisd xmm_a, xmm_b — scalar-double unordered compare, register-register
static inline void x86_emit_ucomisd_rr(CodeBuf* b, int a, int bb) {
    emit_u8(b, 0x66);
    x86_rex_rb(b, a, bb);                                  // rex.r/rex.b for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x2E);                    // ucomisd opcode
    emit_u8(b, 0xC0 | ((a & 7) << 3) | (bb & 7));          // modrm, register-register
}

// emits ucomisd xmm_a, [rbp+disp32] — scalar-double unordered compare, memory source
static inline void x86_emit_ucomisd_mem(CodeBuf* b, int a, int32_t disp) {
    emit_u8(b, 0x66);
    x86_rex_r(b, a);                                       // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x2E);                    // ucomisd opcode
    emit_u8(b, 0x85 | ((a & 7) << 3));                     // modrm with rbp base
    emit_i32(b, disp);                                     // displacement
}

// register cache state: which slot lives in which xmm, and which slots have been written since they were last flushed to memory
typedef struct {
    int  reg_slot[XMM_CACHE_REGS];  // xmm[i] holds slot reg_slot[i], or -1
    int  slot_reg[JIT_MAX_SLOTS];   // slot -> xmm index, or -1
    bool slot_dirty[JIT_MAX_SLOTS]; // slot written but not yet spilled
} XmmCache;

// converts register index to rbp-relative slot displacement
static inline int32_t x86_slot_disp(int reg) { return -8 * (reg + 1); }

// emits movsd xmm<N>, [rbp+disp32] — load slot into sse register
static inline void x86_emit_movsd_load(CodeBuf* b, int xmm, int32_t disp) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_r(b, xmm);                                     // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x10);                    // movsd opcode
    emit_u8(b, 0x85 | ((xmm & 7) << 3));                   // modrm with rbp base
    emit_i32(b, disp);                                     // displacement
}

// emits movsd [rbp+disp32], xmm<N> — store sse register into slot
static inline void x86_emit_movsd_store(CodeBuf* b, int xmm, int32_t disp) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_r(b, xmm);                                     // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x11);                    // movsd store opcode
    emit_u8(b, 0x85 | ((xmm & 7) << 3));                   // modrm with rbp base
    emit_i32(b, disp);                                     // displacement
}

// emits movsd xmm<N>, [base+disp32] — load from arbitrary base register (rdi/rcx/rbx)
static inline void x86_emit_movsd_load_base(CodeBuf* b, int base, int xmm, int32_t disp) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_rb_gpr(b, xmm, base);                          // rex.r/rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x10);                    // movsd opcode
    emit_u8(b, 0x80 | ((xmm & 7) << 3) | (base & 7));      // modrm with base register
    emit_i32(b, disp);                                     // displacement
}

// emits movsd [base+disp32], xmm<N> — store to arbitrary base register
static inline void x86_emit_movsd_store_base(CodeBuf* b, int base, int xmm, int32_t disp) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_rb_gpr(b, xmm, base);                          // rex.r/rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x11);                    // movsd store opcode
    emit_u8(b, 0x80 | ((xmm & 7) << 3) | (base & 7));      // modrm with base register
    emit_i32(b, disp);                                     // displacement
}

// emits movsd [base + index*8], xmm — SIB addressing with scale=8
static inline void x86_emit_movsd_store_idx8(CodeBuf* b, int base, int index, int xmm) {
    emit_u8(b, 0xF2);                                       // movsd legacy prefix
    x86_rex_r(b, xmm);                                      // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x11);                     // movsd store opcode
    emit_u8(b, ((xmm & 7) << 3) | 0x04);                    // modrm: mod=00, rm=SIB
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | (base & 7)); // sib: scale=8
}

// emits movsd [base + index*8], xmm — SIB scale=8 with full rex.b support
static inline void x86_emit_movsd_store_idx8_bx(CodeBuf* b, int base, int index, int xmm) {
    uint8_t rex = 0x40;
    if (xmm   >= 8) rex |= 0x04;                          // rex.r for xmm8-xmm15
    if (base  >= 8) rex |= 0x01;                          // rex.b for r8-r15 base
    if (index >= 8) rex |= 0x02;                          // rex.x for r8-r15 index
    int base_low  = base & 7;                             // low 3 bits of base
    int need_disp = (base_low == 5);                      // rbp/r13 base needs disp8=0
    emit_u8(b, 0xF2);                                     // movsd legacy prefix
    if (rex != 0x40) emit_u8(b, rex);                     // rex when any extension is set
    emit_u8(b, 0x0F); emit_u8(b, 0x11);                   // movsd store opcode
    emit_u8(b, (need_disp ? 0x40 : 0) | ((xmm & 7) << 3) | 0x04);  // modrm, rm=SIB
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | base_low); // sib: scale=8
    if (need_disp) emit_u8(b, 0);                         // disp8=0 for rbp/r13 base
}

// emits movsd xmm, [base + index*8] — SIB scale=8 with full rex.b support
static inline void x86_emit_movsd_load_idx8_bx(CodeBuf* b, int xmm, int base, int index) {
    uint8_t rex = 0x40;
    if (xmm   >= 8) rex |= 0x04;
    if (base  >= 8) rex |= 0x01;
    if (index >= 8) rex |= 0x02;
    int base_low  = base & 7;
    int need_disp = (base_low == 5);
    emit_u8(b, 0xF2);
    if (rex != 0x40) emit_u8(b, rex);
    emit_u8(b, 0x0F); emit_u8(b, 0x10);
    emit_u8(b, (need_disp ? 0x40 : 0) | ((xmm & 7) << 3) | 0x04);
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | base_low);
    if (need_disp) emit_u8(b, 0);
}

// emits vmovsd [base+disp32], xmm — store scalar double (VEX.128.F2.0F.W0 11 /r)
static inline void x86_emit_vmovsd_store_base(CodeBuf* b, int base, int xmm, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x7B);                                      // W0, vvvv=1111, L0, pp=F2
    emit_u8(b, 0x11);
    emit_u8(b, 0x80 | ((xmm & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovsd xmm, [base+disp32] — load scalar double (VEX.128.F2.0F.W0 10 /r)
static inline void x86_emit_vmovsd_load_base(CodeBuf* b, int base, int xmm, int32_t disp) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((base >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x7B);                                      // W0, vvvv=1111, L0, pp=F2
    emit_u8(b, 0x10);
    emit_u8(b, 0x80 | ((xmm & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits vmovsd xmm, [rip+disp32]; returns the disp32 patch site
static inline size_t x86_emit_vmovsd_load_rip(CodeBuf* b, int xmm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) | (1 << 5) | 0x01));
    emit_u8(b, 0x7B);
    emit_u8(b, 0x10);
    emit_u8(b, 0x05 | ((xmm & 7) << 3));
    size_t at = b->len;
    emit_i32(b, 0);
    return at;
}

// emits vmovq gpr64, xmm — move scalar bits out of the sse domain (VEX.128.66.0F.W1 7E)
static inline void x86_emit_vmovq_gpr_xmm(CodeBuf* b, int gpr, int xmm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((gpr >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x80 | (0xF << 3) | 0x01);                 // W1, vvvv=1111, L0, pp=66
    emit_u8(b, 0x7E);
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));
}

// emits vmovq xmm, gpr64 — move scalar bits into the sse domain (VEX.128.66.0F.W1 6E)
static inline void x86_emit_vmovq_xmm_gpr(CodeBuf* b, int xmm, int gpr) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((xmm >> 3) ^ 1) << 7) | (1 << 6) |
                         (((gpr >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x80 | (0xF << 3) | 0x01);                 // W1, vvvv=1111, L0, pp=66
    emit_u8(b, 0x6E);
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));
}

// emits vsubsd/vaddsd/vmulsd xmm_dst, xmm_dst, xmm_src (VEX.128.F2.0F.W0, in place)
static inline void x86_emit_vsse_arith_rr(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((dst >> 3) ^ 1) << 7) | (1 << 6) |
                         (((src >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, (uint8_t)(((~dst & 0xF) << 3) | 0x03));     // W0, vvvv=~dst, L0, pp=F2
    emit_u8(b, op);
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));
}

// emits vcvttsd2si gpr64, xmm (VEX.128.F2.0F.W1 2C /r)
static inline void x86_emit_vcvttsd2si_gpr64(CodeBuf* b, int gpr, int xmm) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((gpr >> 3) ^ 1) << 7) | (1 << 6) |
                         (((xmm >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x80 | (0xF << 3) | 0x03);                 // W1, vvvv=1111, L0, pp=F2
    emit_u8(b, 0x2C);
    emit_u8(b, 0xC0 | ((gpr & 7) << 3) | (xmm & 7));
}

// emits vucomisd xmm_a, xmm_b — same flag semantics as the legacy form
static inline void x86_emit_vucomisd_rr(CodeBuf* b, int a, int bb) {
    emit_u8(b, 0xC4);
    emit_u8(b, (uint8_t)((((a >> 3) ^ 1) << 7) | (1 << 6) |
                         (((bb >> 3) ^ 1) << 5) | 0x01));
    emit_u8(b, 0x79);                                      // W0, vvvv=1111, L0, pp=66
    emit_u8(b, 0x2E);
    emit_u8(b, 0xC0 | ((a & 7) << 3) | (bb & 7));
}

// emits <op>sd xmm_dst, [rbp+disp32] — scalar-double op with memory source
static inline void x86_emit_sse_arith_mem(CodeBuf* b, uint8_t op,
                                           int xmm_dst, int32_t disp) {
    emit_u8(b, 0xF2);                                      // scalar-double legacy prefix
    x86_rex_r(b, xmm_dst);                                 // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, op);                      // scalar-double opcode
    emit_u8(b, 0x85 | ((xmm_dst & 7) << 3));               // modrm with rbp base
    emit_i32(b, disp);                                     // displacement
}

// emits <op>sd xmm_dst, [rip+disp32]; returns the offset of the disp32 field
static inline size_t x86_emit_sse_arith_rip(CodeBuf* b, uint8_t op, int xmm_dst) {
    emit_u8(b, 0xF2);                                      // scalar-double legacy prefix
    x86_rex_r(b, xmm_dst);                                 // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, op);                      // scalar-double opcode
    emit_u8(b, 0x05 | ((xmm_dst & 7) << 3));               // modrm: mod=00, rm=101 (rip-relative)
    size_t at = b->len;                                    // offset of the disp32 field
    emit_i32(b, 0);                                        // placeholder, patched later
    return at;                                             // caller stores it in the fixup list
}

// emits movsd xmm<N>, [rip+disp32]; returns the offset of the disp32 field
static inline size_t x86_emit_movsd_load_rip(CodeBuf* b, int xmm) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_r(b, xmm);                                     // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x10);                    // movsd load opcode
    emit_u8(b, 0x05 | ((xmm & 7) << 3));                   // modrm: mod=00, rm=101 (rip-relative)
    size_t at = b->len;                                    // offset of the disp32 field
    emit_i32(b, 0);                                        // placeholder, patched later
    return at;                                             // caller stores it in the fixup list
}

// emits ucomisd xmm_a, [rip+disp32]; returns the offset of the disp32 field
static inline size_t x86_emit_ucomisd_rip(CodeBuf* b, int xmm_a) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    x86_rex_r(b, xmm_a);                                   // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x2E);                    // ucomisd opcode
    emit_u8(b, 0x05 | ((xmm_a & 7) << 3));                 // modrm: mod=00, rm=101 (rip-relative)
    size_t at = b->len;                                    // offset of the disp32 field
    emit_i32(b, 0);                                        // placeholder, patched later
    return at;                                             // caller stores it in the fixup list
}

// emits <op>sd xmm_dst, xmm_src — scalar-double op, register-register
static inline void x86_emit_sse_arith_rr(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0xF2);                                      // scalar-double legacy prefix
    x86_rex_rb(b, dst, src);                               // rex.r/rex.b for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, op);                      // scalar-double opcode
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));       // modrm, register-register
}

// emits packed-double register-register op (movapd, xorpd, etc)
static inline void x86_emit_sse66_rr(CodeBuf* b, uint8_t op, int dst, int src) {
    emit_u8(b, 0x66);                                      // packed-double legacy prefix
    x86_rex_rb(b, dst, src);                               // rex.r/rex.b for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, op);                      // packed-double opcode
    emit_u8(b, 0xC0 | ((dst & 7) << 3) | (src & 7));       // modrm, register-register
}

// emits movabs rax, imm64 — load 64-bit immediate into rax
static inline void x86_emit_movabs_rax(CodeBuf* b, uint64_t v) {
    emit_u8(b, 0x48); emit_u8(b, 0xB8);                    // rex.w + movabs opcode
    emit_u64(b, v);                                        // 64-bit immediate
}

// emits movabs r64, imm64 — load 64-bit immediate into any gpr
static inline void x86_emit_movabs_r64(CodeBuf* b, int reg, uint64_t v) {
    emit_u8(b, reg >= 8 ? 0x49 : 0x48);                    // rex.w + rex.b for r8-r15
    emit_u8(b, (uint8_t)(0xB8 | (reg & 7)));                // movabs opcode + register
    emit_u64(b, v);                                        // 64-bit immediate
}

// emits call qword [rip+disp32] — indirect call through a nearby pool slot
static inline void x86_emit_call_rip(CodeBuf* b, int32_t disp) {
    emit_u8(b, 0xFF);                                      // group: inc/dec/call/jmp/push
    emit_u8(b, 0x15);                                      // modrm: /2 (call), [rip+disp32]
    emit_i32(b, disp);                                     // displacement from the next instr
}

// emits mov r64, qword [rip+disp32] — load a pool qword into any gpr
static inline void x86_emit_mov_r64_rip(CodeBuf* b, int dst, int32_t disp) {
    emit_u8(b, 0x48 | ((dst >= 8) ? 0x04 : 0));            // rex.w + rex.r (dst is the reg field)
    emit_u8(b, 0x8B);                                      // mov r64, r/m64
    emit_u8(b, 0x05 | ((dst & 7) << 3));                   // modrm: mod=00, rm=101 (rip-relative)
    emit_i32(b, disp);                                     // displacement from the next instr
}

// emits movabs r8, imm64 — load 64-bit immediate into r8
static inline void x86_emit_movabs_r8(CodeBuf* b, uint64_t v) {
    emit_u8(b, 0x49); emit_u8(b, 0xB8);                    // rex.wb + movabs r8
    emit_u64(b, v);
}

// emits movabs r11, imm64 — load 64-bit immediate into r11 (caller-saved scratch)
static inline void x86_emit_movabs_r11(CodeBuf* b, uint64_t v) {
    emit_u8(b, 0x49); emit_u8(b, 0xBB);                    // rex.wb + movabs r11
    emit_u64(b, v);
}

// emits movq xmm<N>, rax — move rax into sse register
static inline void x86_emit_movq_xmm_rax(CodeBuf* b, int xmm) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    emit_u8(b, xmm >= 8 ? 0x4C : 0x48);                    // rex.w (+rex.r for xmm8-xmm15)
    emit_u8(b, 0x0F); emit_u8(b, 0x6E);                    // movq xmm, r/m64
    emit_u8(b, 0xC0 | ((xmm & 7) << 3));                   // modrm, rm=rax
}

// emits movq xmm<N>, [rbp+disp32] — load slot bits into sse register, one instruction
static inline void x86_emit_movq_xmem_rbp(CodeBuf* b, int xmm, int32_t disp) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    emit_u8(b, xmm >= 8 ? 0x4C : 0x48);                    // rex.w (+rex.r for xmm8-xmm15)
    emit_u8(b, 0x0F); emit_u8(b, 0x6E);                    // movq xmm, r/m64
    emit_u8(b, 0x85 | ((xmm & 7) << 3));                   // modrm with rbp base
    emit_i32(b, disp);                                     // displacement
}

// emits movq rax, xmm<N> — move sse register into rax (bit-exact)
static inline void x86_emit_movq_rax_xmm(CodeBuf* b, int xmm) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    emit_u8(b, xmm >= 8 ? 0x4C : 0x48);                    // rex.w (+rex.r for xmm8-xmm15)
    emit_u8(b, 0x0F); emit_u8(b, 0x7E);                    // movq r/m64, xmm
    emit_u8(b, 0xC0 | ((xmm & 7) << 3));                   // modrm, reg=xmm, rm=rax
}

// emits movq gpr, xmm<N> — copy an sse register into any gpr, bit-exact
static inline void x86_emit_movq_gpr_xmm(CodeBuf* b, int gpr, int xmm) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    uint8_t rex = 0x48 | ((xmm >= 8) ? 0x04 : 0) | ((gpr >= 8) ? 0x01 : 0);
    emit_u8(b, rex);                                       // rex.w + rex.r + rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x7E);                    // movq r/m64, xmm
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));       // modrm, reg=xmm, rm=gpr
}

// emits movq xmm<N>, gpr — copy a gpr into any sse register, bit-exact
static inline void x86_emit_movq_xmm_gpr(CodeBuf* b, int xmm, int gpr) {
    emit_u8(b, 0x66);                                      // operand-size prefix
    uint8_t rex = 0x48 | ((xmm >= 8) ? 0x04 : 0) | ((gpr >= 8) ? 0x01 : 0);
    emit_u8(b, rex);                                       // rex.w + rex.r + rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x6E);                    // movq xmm, r/m64
    emit_u8(b, 0xC0 | ((xmm & 7) << 3) | (gpr & 7));       // modrm, reg=xmm, rm=gpr
}

// emits mov [rbp+disp32], r64 — store callee-saved gpr into stack slot
static inline void x86_emit_store_r64_rbp(CodeBuf* b, int reg, int32_t disp) {
    uint8_t rex = 0x48 | ((reg >= 8) ? 0x04 : 0);          // rex.w + rex.r
    emit_u8(b, rex); emit_u8(b, 0x89);                     // mov r/m64, r64
    emit_u8(b, 0x80 | ((reg & 7) << 3) | 5);               // modrm: mod=10, rm=rbp
    emit_i32(b, disp);
}

// emits mov r64, [rbp+disp32] — load callee-saved gpr from stack slot
static inline void x86_emit_load_r64_rbp(CodeBuf* b, int reg, int32_t disp) {
    uint8_t rex = 0x48 | ((reg >= 8) ? 0x04 : 0);
    emit_u8(b, rex); emit_u8(b, 0x8B);                     // mov r64, r/m64
    emit_u8(b, 0x80 | ((reg & 7) << 3) | 5);
    emit_i32(b, disp);
}

// emits mov [base+disp32], r64 — store gpr to arbitrary base
static inline void x86_emit_store_r64_base(CodeBuf* b, int base, int reg, int32_t disp) {
    uint8_t rex = 0x48 | ((reg >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    emit_u8(b, rex); emit_u8(b, 0x89);                          // mov r/m64, r64
    emit_u8(b, 0x80 | ((reg & 7) << 3) | (base & 7));           // modrm: mod=10, base
    emit_i32(b, disp);
}

// emits mov r64, [base+disp32] — load 64-bit gpr from arbitrary base
static inline void x86_emit_load_r64_base(CodeBuf* b, int dst, int base, int32_t disp) {
    uint8_t rex = 0x48 | ((dst  >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    emit_u8(b, rex); emit_u8(b, 0x8B);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// emits cvttsd2si eax, xmm — double to int32 truncation (upper 32 bits of rax zeroed)
static inline void x86_emit_cvttsd2si_eax(CodeBuf* b, int xmm) {
    emit_u8(b, 0xF2);                                      // cvttsd2si legacy prefix
    x86_rex_b(b, xmm);                                     // rex.b: xmm is in the rm field
    emit_u8(b, 0x0F); emit_u8(b, 0x2C);                    // cvttsd2si r32, xmm
    emit_u8(b, 0xC0 | (xmm & 7));                          // modrm: reg=eax(000), rm=xmm
}

// emits cvttsd2si gpr, xmm — 64-bit double to int64 truncation into any gpr
static inline void x86_emit_cvttsd2si_gpr64(CodeBuf* b, int gpr, int xmm) {
    emit_u8(b, 0xF2);                                      // cvttsd2si legacy prefix
    uint8_t rex = 0x48 | ((gpr >= 8) ? 0x04 : 0) | ((xmm >= 8) ? 0x01 : 0);
    emit_u8(b, rex);                                       // rex.w + rex.r + rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x2C);                    // cvttsd2si r64, xmm
    emit_u8(b, 0xC0 | ((gpr & 7) << 3) | (xmm & 7));       // modrm
}

// emits cvttsd2si edx, xmm — double to int32 truncation into edx
static inline void x86_emit_cvttsd2si_edx(CodeBuf* b, int xmm) {
    emit_u8(b, 0xF2);                                       // cvttsd2si legacy prefix
    x86_rex_b(b, xmm);                                      // rex.b: xmm is in the rm field
    emit_u8(b, 0x0F); emit_u8(b, 0x2C);                     // cvttsd2si r32, xmm
    emit_u8(b, 0xC0 | (2 << 3) | (xmm & 7));                // modrm: reg=edx(010), rm=xmm
}

// emits cvttsd2si ecx, xmm — double to int32 truncation into ecx
static inline void x86_emit_cvttsd2si_ecx(CodeBuf* b, int xmm) {
    emit_u8(b, 0xF2);                                       // cvttsd2si legacy prefix
    x86_rex_b(b, xmm);                                      // rex.b: xmm is in the rm field
    emit_u8(b, 0x0F); emit_u8(b, 0x2C);                     // cvttsd2si r32, xmm
    emit_u8(b, 0xC0 | (1 << 3) | (xmm & 7));                // modrm: reg=ecx(001), rm=xmm
}

// mov r64, sign-extended imm32
static inline void x86_emit_mov_r64_imm32(CodeBuf* b, int dst, uint64_t v) {
    uint8_t rex = 0x48 | ((dst >= 8) ? 0x01 : 0);           // rex.w + rex.b
    emit_u8(b, rex); emit_u8(b, 0xC7);
    emit_u8(b, 0xC0 | (dst & 7));
    emit_u32(b, (uint32_t)v);
}

// mov r64, imm32: shortest form for the value
static inline void x86_emit_mov_r64_imm_short(CodeBuf* b, int dst, int64_t v) {
    if (v == 0) {                                             // zero: xor reg, reg (2-3 bytes)
        uint8_t rex = ((dst >= 8) ? 0x41 : 0);                // rex.b for r8-r15
        if (rex) emit_u8(b, rex);
        emit_u8(b, 0x31);                                     // xor r32, r32
        emit_u8(b, 0xC0 | ((dst & 7) << 3) | (dst & 7));
        return;
    }
    if (v >= 0 && v <= 0x7FFFFFFFLL) {                        // zero-extends: 5-6 bytes
        if (dst >= 8) emit_u8(b, 0x41);                        // rex.b for r8-r15
        emit_u8(b, 0xB8 | (dst & 7));                         // mov r32, imm32
        emit_u32(b, (uint32_t)v);
        return;
    }
    x86_emit_mov_r64_imm32(b, dst, (uint64_t)v);              // negative / large: rex.w form
}

// emits the shortest sequence that loads (double)imm into xmm<N>
static inline void x86_emit_load_double_imm(CodeBuf* b, int xmm, int32_t imm) {
    if (imm >= 0 && imm <= 255) {
        emit_u8(b, 0x31); emit_u8(b, 0xC0);              // xor eax, eax
        emit_u8(b, 0xB0); emit_u8(b, (uint8_t)imm);      // mov al, imm8
    } else {
        emit_u8(b, 0xB8); emit_u32(b, (uint32_t)imm);    // mov eax, imm32
    }
    emit_u8(b, 0xF2);                                      // cvtsi2sd legacy prefix
    x86_rex_r(b, xmm);                                     // rex.r for xmm8-xmm15
    emit_u8(b, 0x0F); emit_u8(b, 0x2A);                    // cvtsi2sd opcode
    emit_u8(b, 0xC0 | ((xmm & 7) << 3));                   // modrm: reg=xmm, rm=eax
}

// emits dec edx — edx -= 1
static inline void x86_emit_dec_edx(CodeBuf* b) {
    emit_u8(b, 0xFF); emit_u8(b, 0xCA);                     // dec edx
}

// emits sub eax, imm8 — eax -= small immediate
static inline void x86_emit_sub_eax_imm8(CodeBuf* b, int8_t imm) {
    emit_u8(b, 0x83); emit_u8(b, 0xE8); emit_u8(b, (uint8_t)imm);
}

// emits dec eax — eax -= 1
static inline void x86_emit_dec_eax(CodeBuf* b) {
    emit_u8(b, 0xFF); emit_u8(b, 0xC8);
}

// emits shl rax, 16; shr rax, 16 — clear high 16 bits (nan-box pointer unpack)
static inline void x86_emit_clear_high16_rax(CodeBuf* b) {
    emit_u8(b, 0x48); emit_u8(b, 0xC1); emit_u8(b, 0xE0); emit_u8(b, 16);
    emit_u8(b, 0x48); emit_u8(b, 0xC1); emit_u8(b, 0xE8); emit_u8(b, 16);
}

// emits shl reg, 16; shr reg, 16 — clear the tag bits of any register in place
static inline void x86_emit_clear_high16_reg(CodeBuf* b, int reg) {
    uint8_t rex = 0x48 | ((reg >= 8) ? 0x01 : 0);              // rex.w (+b for r8-r15)
    emit_u8(b, rex); emit_u8(b, 0xC1); emit_u8(b, 0xE0 | (reg & 7)); emit_u8(b, 16);   // shl reg, 16
    emit_u8(b, rex); emit_u8(b, 0xC1); emit_u8(b, 0xE8 | (reg & 7)); emit_u8(b, 16);   // shr reg, 16
}

// emits movsd xmm, [base + index*8] — SIB addressing with scale=8
static inline void x86_emit_movsd_load_idx8(CodeBuf* b, int xmm, int base, int index) {
    emit_u8(b, 0xF2);                                      // movsd legacy prefix
    x86_rex_rb_gpr(b, xmm, base);                          // rex.r/rex.b
    emit_u8(b, 0x0F); emit_u8(b, 0x10);                    // movsd opcode
    emit_u8(b, ((xmm & 7) << 3) | 0x04);                   // modrm: mod=00, rm=SIB
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | (base & 7));// sib: scale=8
}

// emits mov rax, [base + index*8] — 64-bit load via SIB scale=8
static inline void x86_emit_load_rax_idx8(CodeBuf* b, int base, int index) {
    emit_u8(b, 0x48); emit_u8(b, 0x8B);                    // mov rax, r/m64
    emit_u8(b, 0x04);                                       // modrm: reg=rax, rm=SIB
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | (base & 7));
}

// emits cmp rax, r8
static inline void x86_emit_cmp_rax_r8(CodeBuf* b) {
    emit_u8(b, 0x4C); emit_u8(b, 0x39); emit_u8(b, 0xC0);
}

// emits cmp rax, rdx
static inline void x86_emit_cmp_rax_rdx(CodeBuf* b) {
    emit_u8(b, 0x48); emit_u8(b, 0x39); emit_u8(b, 0xD0);
}

// emits cmp rdx, r12 (r12 in reg field, rdx in r/m field)
static inline void x86_emit_cmp_rdx_r12d(CodeBuf* b) {
    emit_u8(b, 0x4C); emit_u8(b, 0x39); emit_u8(b, 0xE2);
}

// finishes a comparison: movabs rax, BOOL_BITS
static inline void x86_emit_cmp_box_result(CodeBuf* b, int xmm_dst, uint8_t setcc_op) {
    x86_emit_movabs_rax(b, X86_BOOL_BITS);                         // rax = QNAN|TAG_BOOL (al = 0)
    emit_u8(b, 0x0F); emit_u8(b, setcc_op); emit_u8(b, 0xC0);      // setcc al: 0/1 into bit 0
    x86_emit_movq_xmm_rax(b, xmm_dst);                             // xmm_dst = nan-boxed bool
}

// mov r/m64, r64
static inline void x86_emit_mov_r64_r64(CodeBuf* b, int dst, int src) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0) | ((dst >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x89);
    emit_u8(b, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// and r32, r32
static inline void x86_emit_and_r32(CodeBuf* b, int dst, int src) {
    uint8_t rex = ((dst >= 8) ? 0x04 : 0) | ((src >= 8) ? 0x01 : 0);
    if (rex) emit_u8(b, 0x40 | rex);
    emit_u8(b, 0x21);
    emit_u8(b, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// test a, bb — a is the r/m operand, bb is the reg operand
static inline void x86_emit_test_r32(CodeBuf* b, int a, int bb) {
    uint8_t rex = ((bb >= 8) ? 0x04 : 0) | ((a >= 8) ? 0x01 : 0);
    if (rex) emit_u8(b, 0x40 | rex);
    emit_u8(b, 0x85);
    emit_u8(b, 0xC0 | ((bb & 7) << 3) | (a & 7));
}

// test a, bb — a is the r/m operand, bb is the reg operand
static inline void x86_emit_test_r64(CodeBuf* b, int a, int bb) {
    uint8_t rex = 0x48 | ((bb >= 8) ? 0x04 : 0) | ((a >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x85);
    emit_u8(b, 0xC0 | ((bb & 7) << 3) | (a & 7));
}

// cmp a, bb — a is the r/m operand, bb is the reg operand
static inline void x86_emit_cmp_r32(CodeBuf* b, int a, int bb) {
    uint8_t rex = ((bb >= 8) ? 0x04 : 0) | ((a >= 8) ? 0x01 : 0);
    if (rex) emit_u8(b, 0x40 | rex);
    emit_u8(b, 0x39);
    emit_u8(b, 0xC0 | ((bb & 7) << 3) | (a & 7));
}

// cmp a, bb — a is the r/m operand, bb is the reg operand
static inline void x86_emit_cmp_r64(CodeBuf* b, int a, int bb) {
    uint8_t rex = 0x48 | ((bb >= 8) ? 0x04 : 0) | ((a >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x39);
    emit_u8(b, 0xC0 | ((bb & 7) << 3) | (a & 7));
}

// and dst, src (dst &= src) — 21 /r: rm=dst, reg=src (same shape as cmp)
static inline void x86_emit_and_r64(CodeBuf* b, int dst, int src) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0) | ((dst >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x21);
    emit_u8(b, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// emits or r64, r64 (dst |= src)
static inline void x86_emit_or_r64_r64(CodeBuf* b, int dst, int src) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0) | ((dst >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x09);
    emit_u8(b, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// movzx r32, byte [base + disp32]
static inline void x86_emit_movzx_r32_m8(CodeBuf* b, int dst, int base, int32_t disp) {
    uint8_t rex = 0x40 | ((dst >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x0F); emit_u8(b, 0xB6);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// mov r32, [base + disp32]
static inline void x86_emit_load_r32_base(CodeBuf* b, int dst, int base, int32_t disp) {
    uint8_t rex = ((dst >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    if (rex) emit_u8(b, 0x40 | rex);
    emit_u8(b, 0x8B);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// lea r64, [base + disp32]
static inline void x86_emit_lea_r64_base(CodeBuf* b, int dst, int base, int32_t disp) {
    uint8_t rex = 0x48 | ((dst >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x8D);
    emit_u8(b, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(b, disp);
}

// mov r64, [base + index*8] — SIB scale=8, full rex extensions
static inline void x86_emit_load_r64_idx8(CodeBuf* b, int dst, int base, int index) {
    uint8_t rex = 0x48 | ((dst >= 8) ? 0x04 : 0)
                       | ((index >= 8) ? 0x02 : 0)
                       | ((base  >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x8B);
    emit_u8(b, ((dst & 7) << 3) | 0x04);
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | (base & 7));
}

// mov [base + index*8], r64 — SIB scale=8, full rex extensions
static inline void x86_emit_store_r64_idx8(CodeBuf* b, int base, int index, int src_reg) {
    uint8_t rex = 0x48 | ((src_reg >= 8) ? 0x04 : 0)
                       | ((index >= 8) ? 0x02 : 0)
                       | ((base  >= 8) ? 0x01 : 0);
    emit_u8(b, rex);
    emit_u8(b, 0x89);
    emit_u8(b, ((src_reg & 7) << 3) | 0x04);
    emit_u8(b, (3 << 6) | ((index & 7) << 3) | (base & 7));
}
// shl rsi, 16; shr rsi, 16 — clear high 16 bits (nan-box pointer unpack)
static inline void x86_emit_clear_high16_rsi(CodeBuf* b) {
    emit_u8(b, 0x48); emit_u8(b, 0xC1); emit_u8(b, 0xE6); emit_u8(b, 16);
    emit_u8(b, 0x48); emit_u8(b, 0xC1); emit_u8(b, 0xEE); emit_u8(b, 16);
}

// cmp rax, r11 — used for exact-bit compares against the none pattern
static inline void x86_emit_cmp_rax_r11(CodeBuf* b) {
    emit_u8(b, 0x4C); emit_u8(b, 0x39); emit_u8(b, 0xD8);
}

// returns a cache register to receive slot d's new value, preferring d's
// existing home so the fixpoint pass converges in a small number of steps
int  x86_cache_dest_reg(XmmCache* c, CodeBuf* cb, int d, int excl1, int excl2);

// clears cache state without touching memory
void x86_cache_clear(XmmCache* c);

// checks two cache states for structural equality
bool x86_cache_eq(const XmmCache* a, const XmmCache* b);

// finds or evicts an xmm register, avoiding two registers that are live
int  x86_cache_alloc_excl(XmmCache* c, CodeBuf* cb, int excl1, int excl2);

// finds or evicts the preferred register for `slot`, spilling if it holds a dirty slot
int  x86_cache_alloc_for(XmmCache* c, CodeBuf* cb, int slot, int excl1, int excl2);

// returns an xmm holding slot s, loading from memory if needed
int  x86_cache_load_excl(XmmCache* c, CodeBuf* cb, int s, int excl1, int excl2);

// convenience wrapper around x86_cache_load_excl with no exclusions
int  x86_cache_load(XmmCache* c, CodeBuf* cb, int s);

// returns the xmm currently holding slot s, or -1 if not cached
int  x86_cache_lookup(const XmmCache* c, int s);

// marks xmm x as holding slot s (dirty), invalidating prior mappings
void x86_cache_put(XmmCache* c, int x, int s);

// writes back all dirty slots to memory and clears the cache
void x86_cache_flush(XmmCache* c, CodeBuf* cb);

// writes back only the dirty slots whose bit is set in `keep`
void x86_cache_flush_keep(XmmCache* c, CodeBuf* cb, uint64_t keep);

// merge-point flush: spills and evicts only the dirty (divergent) slots
void x86_cache_flush_dirty_evict(XmmCache* c, CodeBuf* cb);

#endif // APEX_JIT_X86_64_COMMON_H