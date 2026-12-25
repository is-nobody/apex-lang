// source/jit/x86-64/basic/x86_64_basic_internal.h
// Shared declarations for the split basic units
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_BASIC_INTERNAL_H
#define SINTER_JIT_X86_64_BASIC_INTERNAL_H

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>

// argument registers for the first four integer parameters
#if defined(_WIN32) || defined(_WIN64)
#define BARG0 X86_RCX
#define BARG1 X86_RDX
#define BARG2 X86_R8
#define BARG3 X86_R9
#else
#define BARG0 X86_RDI
#define BARG1 X86_RSI
#define BARG2 X86_RDX
#define BARG3 X86_RCX
#endif

// helpers promoted across the split boundary
void emit_call_helper(X86FuncEmitState* st, uint64_t fn);
void emit_load_vm(X86FuncEmitState* st, int dst);
void emit_lea_frame(CodeBuf* cb, int dst, int slot);
void func_emit_running_check(X86FuncEmitState* st);
void loop_emit_running_check(X86LoopBodyState* st);
void func_emit_iter_branch(X86FuncEmitState* st, uint64_t fn, int var_slot, int target_pc, bool jump_on_true);
void func_emit_iter_branch_kv(X86FuncEmitState* st, uint64_t fn, int key_slot, int var_slot, int target_pc);
size_t func_emit_tagged_branch(X86FuncEmitState* st, int reg, uint8_t jcc);
void func_drop_slot_cache(X86FuncEmitState* st, int slot);
void func_emit_owned_store_body(X86FuncEmitState* st, int v_reg, int new_slot);
void func_emit_move_inline(X86FuncEmitState* st);
void func_emit_load_global_inline(X86FuncEmitState* st);
void func_emit_store_global_inline(X86FuncEmitState* st);
void func_emit_new_table_inline(X86FuncEmitState* st);
void func_emit_load_table_inline(X86FuncEmitState* st);
void func_emit_concat_inline(X86FuncEmitState* st);
void func_emit_for_init_inline(X86FuncEmitState* st);
void func_emit_pop_iter_inline(X86FuncEmitState* st);
void func_emit_table_iter_init_inline(X86FuncEmitState* st);
void func_emit_pop_table_iter_inline(X86FuncEmitState* st);
size_t func_emit_is_number_branch(X86FuncEmitState* st, int reg, int m, uint8_t jcc);
size_t emit_tagged_test_r11(X86FuncEmitState* st, int reg, bool from_memory, int32_t disp, uint8_t jcc);
void func_emit_table_get_int_inline(X86FuncEmitState* st);
void func_emit_table_set_int_inline(X86FuncEmitState* st);
void func_emit_dynkey_stage(X86FuncEmitState* st, int key_slot, size_t* tagged_at, size_t* frac_at, size_t* neg_at, size_t* big_at);
void func_emit_dynkey_table(X86FuncEmitState* st, int tbl_slot, size_t* not_table_at);
void func_emit_table_get_dyn_inline(X86FuncEmitState* st, uint64_t fn);
void func_emit_table_set_dyn_inline(X86FuncEmitState* st, uint64_t fn);
void func_emit_table_append_inline(X86FuncEmitState* st);
void loop_helper_prologue(X86LoopBodyState* st);
void loop_helper_epilogue(X86LoopBodyState* st, bool check_running);
size_t loop_emit_tagged_branch(CodeBuf* cb, JITContext* ctx, int reg, uint8_t jcc);
void loop_emit_move_inline(X86LoopBodyState* st);
void loop_emit_new_table_inline(X86LoopBodyState* st);
void loop_emit_load_global_inline(X86LoopBodyState* st);
void loop_emit_store_global_inline(X86LoopBodyState* st);
void loop_emit_concat_inline(X86LoopBodyState* st);

#endif