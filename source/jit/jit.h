// source/jit/jit.h
// Implementation of JIT public API for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_H
#define SINTER_JIT_H

#include "bytecode.h"
#include <stdbool.h>
#include <stdint.h>

// highest arity a native entry can accept (args arrive in xmm0..xmm7)
#define JIT_MAX_CALL_ARITY 8

// opaque JIT context holding all per-chunk JIT state
typedef struct JITContext JITContext;

// result of attempting to run a native loop at the current pc
typedef enum {
    JIT_LOOP_NOT_APPLICABLE = 0,  // not a native loop — interpreter should proceed
    JIT_LOOP_RAN_NORMAL,          // ran natively — continue at exit_pc
    JIT_LOOP_RAN_FOR_NEXT,        // ran natively — also pop iterator frame
    JIT_LOOP_RAN_TABLE_ITER,      // ran natively — also pop table iterator frame
} JitLoopResult;

// how a compiled function returns its value, so the VM can re-tag the raw double
typedef enum {
    JIT_RET_NUMBER = 0,  // plain number — MAKE_NUMBER(r)
    JIT_RET_BOOL,        // boolean — MAKE_BOOL(r != 0.0)
    JIT_RET_NONE,        // none — MAKE_NONE(), r is ignored
    JIT_RET_ANY,         // return type not provable; runtime tag check in jit_box_return
} JitReturnType;

// analyses the chunk and builds a JIT context, or returns NULL
JITContext* jit_create(BytecodeChunk* chunk);

// frees the JIT context and unloads its executable memory
void jit_destroy(JITContext* ctx);

// returns true if function `func_idx` has a native implementation
bool jit_has_native(JITContext* ctx, int func_idx);

// returns how function `func_idx` returns its value (number, bool, or none)
JitReturnType jit_return_type(JITContext* ctx, int func_idx);

// invokes a compiled function taking no arguments
double jit_call_0(JITContext* ctx, int func_idx);

// invokes a compiled function taking one double argument
double jit_call_1(JITContext* ctx, int func_idx, double a);

// invokes a compiled function taking two double arguments
double jit_call_2(JITContext* ctx, int func_idx, double a, double b);

// invokes a compiled function whose arity matches argc (3..8)
double jit_call_many(JITContext* ctx, int func_idx, uint64_t* args, int argc);

// true when the compiled entry consumes raw doubles only (unchecked arithmetic)
bool jit_strict_pure(JITContext* ctx, int func_idx);

// true when the function may suspend transitively
bool jit_can_suspend(JITContext* ctx, int func_idx);

// returns the number of functions that were successfully JIT-compiled
int jit_compiled_count(JITContext* ctx);

// runs a compiled loop natively when pc matches an entry and live-in slots are numbers
JitLoopResult jit_try_native_loop(JITContext* ctx, int pc, uint64_t* regs,
                                  int frame_size, int* exit_pc);

// sets a back-pointer to the owning VM; used for numeric-for reseed
void jit_set_vm(JITContext* ctx, void* vm);

// returns true when pc is a registered native-loop entry with compiled code
bool jit_loop_at(JITContext* ctx, int pc);

// prepares a table row for vectorized counter-keyed stores
struct Table;
bool jit_vec_row_store_prepare(struct Table* t, int64_t start, int64_t end,
                               int kernel_owns);

// jam-build row creation
struct Table* jit_vec_jam_build_row(struct Table* base, int64_t j0,
                                    int64_t k_start0, int64_t k_end);

#endif