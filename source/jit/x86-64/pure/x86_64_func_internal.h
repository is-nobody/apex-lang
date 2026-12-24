// source/jit/x86-64/pure/x86_64_func_internal.h
// Shared declarations for the split pure units
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_FUNC_INTERNAL_H
#define SINTER_JIT_X86_64_FUNC_INTERNAL_H

#include "x86_64_emit_internal.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm.h"
#include <stddef.h>
#include <string.h>

// helpers promoted across the split boundary
void emit_gpr_pocket_restores(CodeBuf* cb, int pocket_slot_base, int n_pockets);
int branch_target_of(Instruction* inst);
bool op_needs_pre_decref(Opcode op);
bool skippable_producer_op(Opcode op);
bool is_dead_skipped_store(BytecodeChunk* chunk, int pc, int end, Opcode op, int d, bool func_has_backward_jump);
uint64_t* compute_nonref_masks(BytecodeChunk* chunk, int start, int end, int arity, int nregs, bool func_has_backward_jump);
uint64_t* compute_mustref_masks(BytecodeChunk* chunk, int start, int end, bool func_has_backward_jump);
uint64_t* compute_pure_live_out(BytecodeChunk* chunk, int start, int end);
uint64_t* compute_basic_live_out(BytecodeChunk* chunk, int start, int end);
bool body_has_loop_opcodes(BytecodeChunk* chunk, int start, int end);
int count_vm_sites(BytecodeChunk* chunk, int start, int end, bool basic_mode);

#endif