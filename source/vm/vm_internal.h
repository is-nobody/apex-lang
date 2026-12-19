// source/vm/vm_internal.h
// Declarations shared between the vm_*.c implementation files; never included
// by code outside the vm directory
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef VM_INTERNAL_H
#define VM_INTERNAL_H

#include "vm.h"

// initial per-coroutine frame bookkeeping capacity; grown lazily on demand
#define FUTURE_FRAME_INITIAL 4

// snapshot of the vm's currently active pool pointers
typedef struct {
    Value* register_pool;   // active register pool
    int* frame_offset;      // frame start offsets
    int* frame_capacity;    // frame capacities
    int* frame_used;        // highest register used per frame
    int pool_capacity;      // total pool capacity
    int current_frame;      // active frame index
    ForIter* iterator_stack;// active numeric for-loop storage
    TableIterState* table_iters;// active table iterator storage
    int call_depth;         // call stack depth at save time
} SavedVMContext;

// thread-local current vm, set by vm_create
extern __thread VM* apex_tls_cycle_vm;
#define tls_cycle_vm apex_tls_cycle_vm

// two mutually exclusive interpreters selected at build time
#if defined(__x86_64__) || defined(_M_X64)
#ifndef APEX_ASM_MATH_KERNEL
#define APEX_ASM_MATH_KERNEL 1           // build-time toggle: 0 = C-only
#endif
#else
#define APEX_ASM_MATH_KERNEL 0           // non-x86-64 hosts: C interpreter
#endif

// vm_value.c

// converts a value to a C string for concatenation (used by the c loop's OP_CONCAT)
const char* value_to_cstr(Value v, char* buf, int buf_size);

// frees a coroutine's private register pool and frame arrays
void future_free_pool(FutureObject* fut);

// vm_string.c

// compares two strings by length, hash, and content
bool string_equal(StringObject* a, StringObject* b);

// vm_table.c

// compare two values for key equality
bool key_equal(Value a, Value b);

// grow the array part to fit needed_index, doubling until large enough
void array_part_grow(Table* table, int needed_index);

// convert a table to a heap-allocated string representation
char* table_to_string(Table* table);

// frees every table still on the vm's tracked list
void cycle_sweep(VM* vm);

// vm_core.c

// releases every table reference held by the per-pc inline cache
void const_ic_reset(VM* vm);

// materializes a CONST_TABLE constant into a fresh table (shared with the c loop)
Table* const_table_materialize(BytecodeChunk* chunk, Constant* c);

// vm_scheduler.c

// pops the next ready future, transfers queue reference to caller
FutureObject* scheduler_pop(VM* vm);

// saves the vm's currently active pool context into a stack-local snapshot
void vm_context_save(VM* vm, SavedVMContext* s);

// restores a previously saved pool context into the vm's active slot
void vm_context_restore(VM* vm, SavedVMContext* s);

// installs a coroutine's private pool as the vm's active execution context
void vm_context_enter(VM* vm, FutureObject* task);

// captures the vm's active pool state back into a coroutine after a slice
void vm_context_capture(VM* vm, FutureObject* task);

// fires all timers whose deadlines have passed
bool poll_timers(VM* vm);

// sleeps the thread until the earliest pending timer is due
void wait_for_next_timer(VM* vm);

// vm_jit_bridge.c

#if APEX_JIT_ENABLED
// wraps a raw jit return value into a tagged vm value based on the function's return kind
Value jit_box_return(struct JITContext* jit, int func_idx, double r);
#endif

#if APEX_JIT_ENABLED && APEX_ASM_MATH_KERNEL
// asm-vm jit bridges: the pure-asm dispatcher runs compiled code through
// these small C helpers instead of parking the whole program back to the c loop
Instruction* vm_asm_jit_loop_bridge(VM* vm, Instruction* ip);
bool vm_asm_jit_call_0(VM* vm, int func_idx, int dest_reg);
bool vm_asm_jit_call_1(VM* vm, int func_idx, int dest_reg, Value arg);
bool vm_asm_jit_call_2(VM* vm, int func_idx, int dest_reg, Value a1, Value a2);
bool vm_asm_jit_call_many(VM* vm, int func_idx, int dest_reg, int arg_count);
#endif

#if APEX_JIT_ENABLED && APEX_ASM_MATH_KERNEL
// swaps the asm dispatcher's gate-affected opcode slots
void vm_asm_set_jit_gates(bool jit_active);
#endif

// builds the per-chunk boxed-constant and interned-string mirrors (see vm.h)
void vm_fill_const_caches(VM* vm, BytecodeChunk* chunk);

// inline-cache miss handling for const-key table reads/writes
Value vm_asm_ic_get_slow(VM* vm, Table* table, StringObject* key_str, TableConstIC* ic);
void vm_asm_ic_set_slow(VM* vm, Table* table, StringObject* key_str, TableConstIC* ic, Value val);

// first call at a builtin call site: dispatch and remember the handler
bool vm_asm_builtin_slow(VM* vm, int pc, const char* name, int arg_count, Value* args, Value* result);

// lazy-init + growth path for positional append
void vm_asm_table_append(Table* table, Value val);

#endif // VM_INTERNAL_H