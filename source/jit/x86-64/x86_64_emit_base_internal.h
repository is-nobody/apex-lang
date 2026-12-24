// source/jit/x86-64/x86_64_emit_base_internal.h
// Declarations shared between tier base paths and fast paths
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_EMIT_BASE_INTERNAL_H
#define SINTER_JIT_X86_64_EMIT_BASE_INTERNAL_H

#include "x86_64_emit_internal.h"

void emit_nan_guard(X86FuncEmitState* st, int xd, int xa, int xb);
void emit_nan_guard_mem(X86FuncEmitState* st, int xd, int a_slot, int xb);
bool guard_dest_dead(X86FuncEmitState* st);
void func_emit_arith_base(X86FuncEmitState* st);
void loop_emit_arith_base(X86LoopBodyState* st);
bool slot_tagged_bit(X86LoopBodyState* st, int slot);
bool loop_nan_boxed_result(X86LoopBodyState* st);
void loop_nan_capture(X86LoopBodyState* st, int a_slot, int b_slot, int xa, int xb, bool cap_a, bool cap_b);
void loop_nan_guard_after(X86LoopBodyState* st, int xd, int a_slot, int xa, bool a_pre, int b_slot, int xb, bool b_pre);
uint8_t setcc_for_cmp(Opcode op);
void func_emit_cmp_base(X86FuncEmitState* st);
void loop_emit_cmp_base(X86LoopBodyState* st);
void emit_jcc_fixup(X86FuncEmitState* st, uint8_t jcc);
void prepare_jump_target(X86FuncEmitState* st, int target);
void load_cmp_operands(X86FuncEmitState* st, int* out_xa, int* out_xb);
void func_emit_jump_cmp_base(X86FuncEmitState* st);
bool func_emit_raw_pool_load(X86FuncEmitState* st, CodeBuf* cb, int x, uint64_t bits);
void emit_arg_incref(X86FuncEmitState* st, int src);
void emit_arg_incref_loop(CodeBuf* cb, JITContext* ctx, int src);
void spill_dirty_for_call(X86FuncEmitState* st);
bool call_targets_strict(X86FuncEmitState* st, int callee);
size_t emit_plain_number_test(X86FuncEmitState* st);
size_t emit_plain_number_test_loop(CodeBuf* cb, JITContext* ctx);
void patch_jump_here(CodeBuf* cb, size_t at);
size_t emit_jcc32(CodeBuf* cb, uint8_t jcc);
size_t emit_jmp32(CodeBuf* cb);
void emit_mov_r64_sib_disp(CodeBuf* cb, int dst, int base, int index, int32_t disp);
void emit_mov_sib_disp_r64(CodeBuf* cb, int base, int index, int src, int32_t disp);
void emit_lea_r64_sib_disp(CodeBuf* cb, int dst, int base, int index, int32_t disp);
void emit_load_r32_base(CodeBuf* cb, int dst, int base, int32_t disp);
void emit_store_r32_base(CodeBuf* cb, int base, int src, int32_t disp);
void emit_store_byte_imm(CodeBuf* cb, int base, int32_t disp, uint8_t imm);
void emit_cmp_r32_imm8(CodeBuf* cb, int reg, uint8_t imm);
void emit_sub_r32_imm8(CodeBuf* cb, int reg, uint8_t imm8);
void emit_inline_vm_load(CodeBuf* cb, JITContext* ctx, int vm_slot, int dst);
void emit_spill_dirty_only(CodeBuf* cb, const XmmCache* cache);
void emit_reload_mappings(CodeBuf* cb, const XmmCache* cache);
void emit_args_push_store(CodeBuf* cb, int vm_reg, int top_reg, int value_reg);
void emit_push_raw_arg(X86FuncEmitState* st, int value_reg);
void emit_push_args_from_frame(X86FuncEmitState* st, int first, int count);
void emit_checked_dispatch(CodeBuf* cb, JITContext* ctx, int callee, int argc, int d_slot, int vm_slot);
void emit_load_vm_sysv(CodeBuf* cb, JITContext* ctx);
void emit_load_vm_win(CodeBuf* cb, JITContext* ctx);
size_t emit_jcc32_placeholder(CodeBuf* cb, uint8_t op2);
size_t emit_jmp32_placeholder(CodeBuf* cb);
void patch_rel32(CodeBuf* cb, size_t at, size_t target);

#endif