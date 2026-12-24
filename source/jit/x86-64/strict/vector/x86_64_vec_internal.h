// source/jit/x86-64/strict/vector/x86_64_vec_internal.h
// Shared declarations for the split strict/vector units
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_VEC_INTERNAL_H
#define SINTER_JIT_X86_64_VEC_INTERNAL_H

#include "x86_64_emit_internal.h"
#include "jit_vec.h"
#include "vm_value.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// runtime cpu dispatch, resolved lazily once per process
typedef struct {
    bool probed;              // cpuid/xgetbv already ran
    bool has_avx2;            // avx2 available and the os enables ymm state
} VecCpuCaps;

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

// gpr assignment inside the kernel
enum {
    JR_JIDX  = X86_R15,     // 0-based outer index of the current block start
    JR_KTRIP = X86_R14,     // inner iterations remaining (restarted per block)
    JR_KIDX  = X86_R13,     // 0-based inner index of the current pass
    JR_JEND  = X86_R9,      // 0-based outer end (inclusive)
    JR_JHI   = X86_R10,     // 0-based highest ACTIVE outer lane in the segment
    JR_REM   = X86_R8,      // remaining outer iterations / active chunks
    JR_JOFF  = X86_RDX,     // byte offset of the segment's first lane
};

// ymm assignment
#define JR_MAX_BAILS 160
#define JR_MASK48 0x0000FFFFFFFFFFFFULL

// kernel spill slots, addressed at [rbp - 8*(slot+1)]
enum {
    JR_SAVE_R13 = 0,       // callee-saved register homes
    JR_SAVE_R14,
    JR_SAVE_R15,
    JR_KFIRST0,            // 0-based inner start
    JR_KTRIP0,             // inner trip count, clamped >= 0
    JR_WB_FRAME,           // frame pointer saved across writeback calls
    JR_SAVE_RBX,           // rbx home when a k-base rides in it
};

typedef struct {
    CodeBuf*    cb;
    size_t      bails[JR_MAX_BAILS];   // jcc sites that bail to the resume path
    int         nb;
    size_t      early[8];              // pre-settlement bails: leave the frame alone
    int         n_early;
    VecRipFixup fx[24];                // rip-relative const loads
    int         n_fx;
    VecConsts*  consts;
} Jr;

// helpers promoted across the split boundary
void vec_probe_cpu(void);
void sse_pd_rr(CodeBuf* b, uint8_t op, int dst, int src);
void sse_cmppd(CodeBuf* b, int dst, int src, uint8_t pred);
void sse_movapd(CodeBuf* b, int dst, int src);
void sse_load_pd(CodeBuf* b, int dst, int base, int32_t disp);
void sse_store_pd(CodeBuf* b, int src, int base, int32_t disp);
int sse_movmskpd(CodeBuf* b, int src);
void sse_op_sd(CodeBuf* b, uint8_t op, int dst, int src);
void sse_shufpd_low(CodeBuf* b, int dst);
void vex_pd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp);
void vex_cmppd(CodeBuf* b, int dst, int s1, int s2, uint8_t pred);
void vex_roundpd(CodeBuf* b, int dst, int src, uint8_t imm);
void vex_load_pd(CodeBuf* b, int dst, int base, int32_t disp);
void vex_store_pd(CodeBuf* b, int src, int base, int32_t disp);
void vex_movmskpd(CodeBuf* b, int src);
size_t vex_broadcast_rip(CodeBuf* b, int dst);
void vex_broadcast_sd_reg(CodeBuf* b, int dst, int src);
size_t vex_addpd_rip(CodeBuf* b, int dst);
void vex_blendvpd(CodeBuf* b, int dst, int s1, int s2, int sel);
void vex_zero_upper(CodeBuf* b);
void vex_sd_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2);
int stage_dbl_splat_blob(VecConsts* c, double v);
int vec_stage_const(VecConsts* c, uint64_t bits);
void vec_flush_consts(CodeBuf* cb, VecConsts* c, VecRipFixup* fx, int n_fx);
void vec_store_reg(CodeBuf* cb, const X86_64Abi* abi, int xr, int slot);
void vec_mov(CodeBuf* b, JitVecWidth w, int dst, int src);
void vec_op(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src);
void vec_cmp(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2, uint8_t pred);
void vec_load(CodeBuf* b, JitVecWidth w, int dst, int base, int32_t disp);
void vec_store(CodeBuf* b, JitVecWidth w, int src, int base, int32_t disp);
int vec_movmsk(CodeBuf* b, JitVecWidth w, int src);
void vec_op_sd(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int src);
void vec_fold_reduce(CodeBuf* cb, JitVecWidth w, bool avx);
void vec_splat_const(CodeBuf* b, JitVecWidth w, int dst, uint64_t bits, VecConsts* consts, VecRipFixup* fx, int* n_fx);
int vec_node_reg(int node, const int* regmap);
void vec_load_rip_raw(CodeBuf* b, JitVecWidth w, int dst, int raw_slot, VecRipFixup* fx, int* n_fx);
void emit_vec_node(CodeBuf* cb, JitVecWidth w, JitVecPlan* plan, int node, const int* regmap, int iter_off, VecConsts* consts, VecRipFixup* fx, int* n_fx);
void vec_op_rrr(CodeBuf* b, JitVecWidth w, uint8_t op, int dst, int s1, int s2);
void vec_and_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2);
void vec_or_rrr(CodeBuf* b, JitVecWidth w, int dst, int s1, int s2);
void emit_vec_tag_check(CodeBuf* cb, JitVecWidth w, const int* tested, int n_tested, size_t* fail_at);
void reverse_lanes(CodeBuf* b, JitVecWidth w, int xd);
void bool_mask_to_bool(CodeBuf* b, JitVecWidth w, int mask, int dst, VecConsts* consts, VecRipFixup* fx, int* n_fx);
void vex128_rrr(CodeBuf* b, uint8_t op, int dst, int s1, int s2, uint8_t pp);
void vex128_unpcklpd(CodeBuf* b, int dst, int s1, int s2);
void vex_insertf128(CodeBuf* b, int dst, int s1, int s2, uint8_t imm);
void esc_cvtsi2sd(CodeBuf* b, int xmm, int gpr);  // staged [0..vf) lane-offset blob for counter induction, -1 when absent static int g_counter_blob = -1;  // per-node register: default mapping, optionally overridden per chunk group static int vec_node_reg(int node, const int* regmap);
void esc_broadcast_frame(CodeBuf* cb, const X86_64Abi* abi, int dst, int slot);
bool emit_escape_shape(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan, bool avx, void** out_fn);
bool emit_jam_reduce_shape(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan, bool avx, void** out_fn);
bool emit_jam_build_shape(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan, bool avx, void** out_fn);
bool emit_nest_reduce_shape(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb, JitLoopInfo* info, JitVecPlan* plan, bool avx, void** out_fn);
size_t jr_jcc(CodeBuf* b, uint8_t op);
void jr_bail(Jr* j, size_t at);
void early_bail(Jr* j, size_t at);
void jr_patch(CodeBuf* b, size_t at, size_t target);
size_t jr_jmp(CodeBuf* b);
void jr_vpxor(CodeBuf* b, int dst);
void jr_vmovupd_load(CodeBuf* b, int dst, int base, int idx, int32_t disp);
void jr_vmovupd_store(CodeBuf* b, int src, int base, int idx, int32_t disp);
void jr_vmaskmovpd_load(CodeBuf* b, int dst, int mask, int base, int idx, int32_t disp);
void jr_vmaskmovpd_store(CodeBuf* b, int src, int mask, int base, int idx, int32_t disp);
void jr_vptest(CodeBuf* b, int a);
void jr_load_r64_idx8(CodeBuf* b, int dst, int base, int idx);
void jr_vmovsd_idx8(CodeBuf* b, int xmm, int base, int idx);
size_t jr_and_rax_rip(CodeBuf* b);
void jr_untag_rax(Jr* j, CodeBuf* b);
void jr_untag_rdx(Jr* j, CodeBuf* b);
size_t jr_vmovapd_rip(CodeBuf* b, int dst);
size_t jr_movsd_rip(CodeBuf* b, int dst);
void jr_store_gpr_frame(CodeBuf* b, int frame_reg, int slot, int gpr);
void jr_load_whole_slot(Jr* j, CodeBuf* b, int frame_reg, int slot, int gpr, bool dec);

extern VecCpuCaps vec_caps;
extern const int kNodeXmm[JIT_VEC_MAX_NODES];
extern const X86_64Abi* g_vec_abi;
extern int g_counter_blob;

#endif