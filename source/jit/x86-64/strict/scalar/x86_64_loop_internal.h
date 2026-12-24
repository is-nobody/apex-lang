// source/jit/x86-64/strict/scalar/x86_64_loop_internal.h
// Shared declarations for the split strict/scalar units
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_LOOP_INTERNAL_H
#define SINTER_JIT_X86_64_LOOP_INTERNAL_H

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm.h"
#include <stddef.h>
#include <string.h>

// helpers promoted across the split boundary
void assign_table_caches(JITContext* ctx, JitLoopInfo* info);
void align_loop_entry(CodeBuf* cb);
void x86_cache_flush_back_edge(XmmCache* c, CodeBuf* cb, BytecodeChunk* chunk, int body_start, int back_edge, uint64_t writeback_mask);
void emit_writeback_slot(CodeBuf* cb, const X86_64Abi* abi, JITContext* ctx, JitLoopInfo* info, int s, int save_slot, bool* saved);
void emit_unseeded_none_fill(CodeBuf* cb, int nregs, uint64_t seeded);

#endif