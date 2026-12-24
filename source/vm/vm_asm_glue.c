// source/vm/vm_asm_glue.c
// SysV-ABI shims between the pure-asm x86-64 kernel and the C runtime
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"

#if defined(_WIN32) && SINTER_ASM_VM

// gcc and clang both support sysv_abi on Windows x86-64
#define ASMABI __attribute__((sysv_abi))

ASMABI void sinter_asm_value_incref(Value v)                    { value_incref(v); }
ASMABI void sinter_asm_value_decref(Value v)                    { value_decref(v); }
ASMABI Value sinter_asm_vm_concat_values(Value l, Value r)      { return vm_concat_values(l, r); }
ASMABI bool sinter_asm_vm_call_builtin(VM* vm, const char* name,
                                      int argc, Value* args, Value* result) {
    return vm_call_builtin(vm, name, argc, args, result);
}
ASMABI bool sinter_asm_vm_asm_builtin_slow(VM* vm, int pc, const char* name,
                                         int argc, Value* args, Value* result) {
    return vm_asm_builtin_slow(vm, pc, name, argc, args, result);
}
ASMABI Table* sinter_asm_vm_materialize_const_table(BytecodeChunk* chunk, Constant* c) {
    return vm_materialize_const_table(chunk, c);
}
ASMABI bool sinter_asm_vm_ensure_frame_capacity(VM* vm, int frame_idx, int needed) {
    return vm_ensure_frame_capacity(vm, frame_idx, needed);
}
ASMABI Table* sinter_asm_table_create(int capacity)              { return table_create(capacity); }
ASMABI void sinter_asm_table_destroy(Table* t)                   { table_destroy(t); }
ASMABI bool sinter_asm_table_set(Table* t, Value key, Value val) { return table_set(t, key, val); }
ASMABI bool sinter_asm_table_set_int(Table* t, int index, Value val) {
    return table_set_int(t, index, val);
}
ASMABI bool sinter_asm_table_get_concat_key(Table* t, StringObject* prefix,
                                          const char* tail, int tail_len, Value* out) {
    return table_get_concat_key(t, prefix, tail, tail_len, out);
}
ASMABI bool sinter_asm_table_set_concat_key(Table* t, StringObject* prefix,
                                          const char* tail, int tail_len, Value val) {
    return table_set_concat_key(t, prefix, tail, tail_len, val);
}
ASMABI bool sinter_asm_table_equal(Table* a, Table* b, int depth) {
    return table_equal(a, b, depth);
}
ASMABI bool sinter_asm_vm_asm_ic_get_slow(VM* vm, Table* table,
                                        StringObject* key_str, TableConstIC* ic) {
    return vm_asm_ic_get_slow(vm, table, key_str, ic);
}
ASMABI void sinter_asm_vm_asm_ic_set_slow(VM* vm, Table* table, StringObject* key_str,
                                        TableConstIC* ic, Value val) {
    vm_asm_ic_set_slow(vm, table, key_str, ic, val);
}
ASMABI void sinter_asm_future_start(VM* vm, FutureObject* fut)   { future_start(vm, fut); }
ASMABI void sinter_asm_future_resolve(VM* vm, FutureObject* fut, Value v) {
    future_resolve(vm, fut, v);
}
ASMABI bool sinter_asm_vm_drive_until(VM* vm, Value target, Value* out) {
    return vm_drive_until(vm, target, out);
}

// libc shims: the C library keeps its native Win64 ABI
ASMABI void* sinter_asm_malloc(size_t n)                         { return malloc(n); }
ASMABI void* sinter_asm_realloc(void* p, size_t n)                { return realloc(p, n); }
ASMABI void  sinter_asm_free(void* p)                            { free(p); }
ASMABI int   sinter_asm_memcmp(const void* a, const void* b, size_t n) {
    return memcmp(a, b, n);
}

#if SINTER_JIT_ENABLED
// jit bridges live in vm_jit_bridge.c; declared in vm_internal.h
ASMABI Instruction* sinter_asm_vm_asm_jit_loop_bridge(VM* vm, Instruction* ip) {
    return vm_asm_jit_loop_bridge(vm, ip);
}
ASMABI bool sinter_asm_vm_asm_jit_call_0(VM* vm, int func_idx, int dest_reg) {
    return vm_asm_jit_call_0(vm, func_idx, dest_reg);
}
ASMABI bool sinter_asm_vm_asm_jit_call_1(VM* vm, int func_idx, int dest_reg, Value arg) {
    return vm_asm_jit_call_1(vm, func_idx, dest_reg, arg);
}
ASMABI bool sinter_asm_vm_asm_jit_call_2(VM* vm, int func_idx, int dest_reg, Value a1, Value a2) {
    return vm_asm_jit_call_2(vm, func_idx, dest_reg, a1, a2);
}
ASMABI bool sinter_asm_vm_asm_jit_call_many(VM* vm, int func_idx, int dest_reg, int arg_count) {
    return vm_asm_jit_call_many(vm, func_idx, dest_reg, arg_count);
}
#endif

// indirect builtin dispatch: the kernel holds a native-ABI function pointer
ASMABI bool sinter_asm_builtin_indirect(BuiltinFn fn, VM* vm, const char* name,
                                      int argc, Value* args, Value* result) {
    return fn(vm, name, argc, args, result);
}

#endif // _WIN32 && SINTER_ASM_VM && __clang__