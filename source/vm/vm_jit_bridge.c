// source/vm/vm_jit_bridge.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#if SINTER_JIT_ENABLED
#include "jit.h"
#include "jit_ops.h"
#endif

#if SINTER_JIT_ENABLED
// wraps a raw jit return value into a tagged vm value based on the function's return kind
Value jit_box_return(struct JITContext* jit, int func_idx, double r) {
    return jit_box_value(jit, func_idx, r);                     // shared with the basic-tier helpers
}
#endif

#if SINTER_JIT_ENABLED && SINTER_ASM_VM
// asm-vm jit bridges: the pure-asm dispatcher runs compiled code through
// these small C helpers instead of parking the whole program back to the c loop
Instruction* vm_asm_jit_loop_bridge(VM* vm, Instruction* ip) {
    if (!sinter_jit_runtime_enabled || vm->jit == NULL) return NULL;
    int pc = (int)(ip - vm->code);
    if (!jit_loop_at(vm->jit, pc)) return NULL;
    int exit_pc;
    JitLoopResult r = jit_try_native_loop(vm->jit, pc, (uint64_t*)vm->registers,
                                          vm->frame_capacity[vm->current_frame],
                                          &exit_pc);
    if (r == JIT_LOOP_NOT_APPLICABLE) return NULL;         // gate failed: scalar
    if (r == JIT_LOOP_RAN_FOR_NEXT) { vm->iterator_depth--; VM_SYNC_ITER_TOP(vm); }  // native loop popped it
    if (r == JIT_LOOP_RAN_TABLE_ITER) vm->table_iter_depth--;
    return &vm->code[exit_pc];
}

// runs a natively-compiled zero-arg callee and boxes the result into regs[dest]
bool vm_asm_jit_call_0(VM* vm, int func_idx, int dest_reg) {
    if (vm->jit == NULL || !jit_has_native(vm->jit, func_idx)) return false;
    double r = jit_call_0(vm->jit, func_idx);
    value_decref(vm->registers[dest_reg]);
    vm->registers[dest_reg] = jit_box_return(vm->jit, func_idx, r);
    return true;
}

// runs a natively-compiled one-arg callee; the raw-double abi needs a number
bool vm_asm_jit_call_1(VM* vm, int func_idx, int dest_reg, Value arg) {
    if (vm->jit == NULL || !jit_has_native(vm->jit, func_idx)) return false;
    if (!IS_NUMBER(arg)) return false;
    double r = jit_call_1(vm->jit, func_idx, AS_NUMBER(arg));
    value_decref(vm->registers[dest_reg]);
    vm->registers[dest_reg] = jit_box_return(vm->jit, func_idx, r);
    return true;
}

// runs a natively-compiled two-arg callee; args ride in adjacent registers
bool vm_asm_jit_call_2(VM* vm, int func_idx, int dest_reg, Value a1, Value a2) {
    if (vm->jit == NULL || !jit_has_native(vm->jit, func_idx)) return false;
    if (!IS_NUMBER(a1) || !IS_NUMBER(a2)) return false;
    double r = jit_call_2(vm->jit, func_idx, AS_NUMBER(a1), AS_NUMBER(a2));
    value_decref(vm->registers[dest_reg]);
    vm->registers[dest_reg] = jit_box_return(vm->jit, func_idx, r);
    return true;
}

// runs a natively-compiled callee whose args were pushed onto vm->args_stack by OP_PUSH_ARG
bool vm_asm_jit_call_many(VM* vm, int func_idx, int dest_reg, int arg_count) {
    if (vm->jit == NULL || arg_count > JIT_MAX_CALL_ARITY) return false;
    if (!jit_has_native(vm->jit, func_idx)) return false;
    if (vm->chunk->functions[func_idx].arity != arg_count) return false;
    bool args_ok = true;
    if (jit_strict_pure(vm->jit, func_idx)) {              // strict callee wants raw doubles
        for (int i = 0; i < arg_count; i++) {
            if (!IS_NUMBER(vm->args_stack[vm->args_top - arg_count + i])) {
                args_ok = false;
                break;
            }
        }
    }
    if (!args_ok) return false;
    double r = jit_call_many(vm->jit, func_idx,
                             (uint64_t*)&vm->args_stack[vm->args_top - arg_count],
                             arg_count);
    vm->args_top -= arg_count;                             // refs transferred to the callee
    value_decref(vm->registers[dest_reg]);
    vm->registers[dest_reg] = jit_box_return(vm->jit, func_idx, r);
    return true;
}
#endif