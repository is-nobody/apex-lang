// source/jit/x86-64/x86_64_emit_common.c
// Shared helpers for the split x86-64 emit translation units
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "os_module.h"
#include "sys_module.h"
#include "math_module.h"
#include "string_module.h"
#include "table_module.h"
#include "random_module.h"
#include "json_module.h"
#include "xml_module.h"
#include "csv_module.h"
#include "base_module.h"
#include "regex_module.h"
#include "crypto_module.h"
#include "zip_module.h"
#include "datetime_module.h"
#include "network_module.h"
#include "ui_module.h"
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

// rounds n up to the next multiple of 16
int align16(int n) { return (n + 15) & ~15; }

// the inline args_stack pushes and direct builtin calls emit far more bytes per site than the 256-per-pc baseline
size_t x86_builtin_site_budget(BytecodeChunk* chunk, int start, int end) {
    size_t extra = 0;                                                // bytes beyond the baseline
    for (int pc = start; pc < end && pc < chunk->code_count; pc++) { // every instruction
        switch (chunk->code[pc].opcode) {
            case OP_PUSH_ARG:                                         // inline push + cold helper
                extra += 384;                                        // + mapping spill/reload loops
                break;
            case OP_CALL_BUILTIN:                                    // fast + fail + wrapper paths
            case OP_ASYNC_CALL_BUILTIN:                              // + per-arg pop decrefs
                extra += 512 + 64 * (size_t)chunk->code[pc].operands[2];
                break;
            case OP_FOR_INIT:                                        // inline tag tests + zero path
                extra += 384;                                        // + transient mask loads
                break;
            default:
                break;
        }
    }
    return extra;
}

// emit-time router mirroring vm_call_builtin's module dispatch
JitBuiltinEntryFn jit_builtin_module_entry(const char* name) {
    switch (name[0]) {                                               // first letter, as in the vm router
        case 'o':                                                    // os
            if (strncmp(name, "os.", 3) == 0) return &os_call_builtin;
            break;
        case 's':                                                    // sys, string
            if (strncmp(name, "sys.", 4) == 0) return &sys_call_builtin;
            if (strncmp(name, "string.", 7) == 0) return &string_call_builtin;
            break;
        case 'm':                                                    // math
            if (strncmp(name, "math.", 5) == 0) return &math_call_builtin;
            break;
        case 't':                                                    // table
            if (strncmp(name, "table.", 6) == 0) return &table_call_builtin;
            break;
        case 'r':                                                    // random, regex
            if (strncmp(name, "random.", 7) == 0) return &random_call_builtin;
            if (strncmp(name, "regex.", 6) == 0) return &regex_call_builtin;
            break;
        case 'j':                                                    // json
            if (strncmp(name, "json.", 5) == 0) return &json_call_builtin;
            break;
        case 'x':                                                    // xml
            if (strncmp(name, "xml.", 4) == 0) return &xml_call_builtin;
            break;
        case 'c':                                                    // csv, crypto
            if (strncmp(name, "csv.", 4) == 0) return &csv_call_builtin;
            if (strncmp(name, "crypto.", 7) == 0) return &crypto_call_builtin;
            break;
        case 'b':                                                    // base
            if (strncmp(name, "base.", 5) == 0) return &base_call_builtin;
            break;
        case 'z':                                                    // zip
            if (strncmp(name, "zip.", 4) == 0) return &zip_call_builtin;
            break;
        case 'd':                                                    // datetime
            if (strncmp(name, "datetime.", 9) == 0) return &datetime_call_builtin;
            break;
        case 'n':                                                    // network
            if (strncmp(name, "network.", 8) == 0) return &network_call_builtin;
            break;
        case 'u':                                                    // ui
            if (strncmp(name, "ui.", 3) == 0) return &ui_call_builtin;
            break;
        default:                                                      // no module starts with this letter
            break;
    }
    return NULL;                                                     // plain builtin name
}

// win64 fast-path shim: sysv keeps the full five-register form
bool jit_call_builtin_inplace(VM* vm, const char* name, int arg_count, Value* result) {
    Value* args = &vm->args_stack[vm->args_top - arg_count];         // args stay in place
    return vm_call_builtin(vm, name, arg_count, args, result);       // dispatch, hook honoured
}

// checks if an opcode ends a basic block (no fall-through to the next pc)
bool op_is_terminator(Opcode op) {
    return op == OP_JUMP ||
           op == OP_RETURN || op == OP_RETURN_NUM ||
           op == OP_RETURN_BOOL || op == OP_RETURN_NONE ||
           op == OP_RETURN_NUM_IMM ||
           op == OP_SWITCH_STR ||                            // always jumps (case or default)
           op == OP_SWITCH_NUM;                              // always jumps (case or default)
}

// captures the current cache into a compact snapshot
void x86_cache_snap(JitCacheSnap* snap, const XmmCache* c) {
    memset(snap, 0, sizeof(*snap));
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = c->reg_slot[i];
        snap->reg_slot[i] = (int16_t)s;
        if (s >= 0 && c->slot_dirty[s]) snap->dirty_mask |= (uint16_t)(1u << i);
    }
}

// rebuilds the xmm cache from a compact snapshot, clearing prior state
void x86_cache_restore(XmmCache* c, const JitCacheSnap* snap) {
    x86_cache_clear(c);
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = snap->reg_slot[i];
        if (s < 0) continue;
        c->reg_slot[i] = s;
        c->slot_reg[s] = i;
        c->slot_dirty[s] = (snap->dirty_mask >> i) & 1;
    }
}

// checks whether any backward jump in [start,end) targets `target`
bool has_backward_jump(BytecodeChunk* chunk, int start, int end, int target) {
    (void)start;                                             // start is unused, kept for symmetry
    for (int pc = target + 1; pc < end; pc++) {
        Opcode op = chunk->code[pc].opcode;
        if (op == OP_JUMP || op == OP_JUMP_IF_FALSE ||
            op == OP_JUMP_IF_EQ || op == OP_JUMP_IF_NEQ ||
            op == OP_JUMP_IF_EQ_NUM || op == OP_JUMP_IF_NEQ_NUM ||
            op == OP_JUMP_IF_LT || op == OP_JUMP_IF_GT ||
            op == OP_JUMP_IF_LTE || op == OP_JUMP_IF_GTE ||
            op == OP_JUMP_IF_EQ_IMM || op == OP_JUMP_IF_NEQ_IMM ||
            op == OP_JUMP_IF_LT_IMM || op == OP_JUMP_IF_GT_IMM ||
            op == OP_JUMP_IF_LTE_IMM || op == OP_JUMP_IF_GTE_IMM ||
            op == OP_JUMP_MATCH_NUM || op == OP_JUMP_MATCH_STR ||
            op == OP_JUMP_MATCH_BOOL || op == OP_JUMP_MATCH_NONE) {
            if (chunk->code[pc].operands[0] == target) return true;
        }
    }
    return false;
}

// helper for OP_JUMP_MATCH_STR: returns 1 if the subject is a string whose
int jit_match_str(Value subj, StringObject* case_str) {
    if (!IS_STRING(subj)) return 0;                          // non-strings never match
    StringObject* s = AS_STRING(subj);                       // unwrap subject pointer
    if (s == case_str) return 1;                             // same interned pointer
    if (!s || !case_str) return 0;
    if (s->length != case_str->length) return 0;             // different lengths
    return memcmp(s->chars, case_str->chars, s->length) == 0;
}

// returns the target bytecode pc for a string switch dispatch, or -1 on miss/default
int jit_switch_str(Value subj, BytecodeChunk* chunk, int table_idx) {
    if (!IS_STRING(subj)) return -1;                         // non-string subject -> default
    StringObject* s = AS_STRING(subj);                       // unwrap the interned string
    uint32_t h = s->hash;
    if (!s->hash_computed) {                                 // lazy hash (matches interpreter)
        h = 5381;
        for (int i = 0; i < s->length; i++)
            h = ((h << 5) + h) + (uint8_t)s->chars[i];
        s->hash = h;
        s->hash_computed = true;
    }
    Constant* c = &chunk->constants[table_idx];              // CONST_STR_SWITCH entry
    int idx = (int)((h ^ c->str_switch.addend) & (uint32_t)c->str_switch.mask);
    StringSwitchEntry* e = &c->str_switch.entries[idx];      // slot lookup
    if (e->target < 0 || e->hash != h) return -1;            // empty slot or hash mismatch
    StringObject* cs =
        (StringObject*)chunk->constants[e->case_const_idx].cached_str;
    if (cs == s) return e->target;                           // pointer-identity fast path
    if (cs->length != s->length) return -1;                  // length mismatch
    if (memcmp(cs->chars, s->chars, s->length) == 0)         // content match
        return e->target;
    return -1;                                               // hash collision, contents differ
}

// returns the target bytecode pc for a numeric switch dispatch, or -1 on miss/default
int jit_switch_num(Value subj, BytecodeChunk* chunk, int table_idx) {
    if (!IS_NUMBER(subj)) return -1;                         // non-number subject -> default
    double n = AS_NUMBER(subj);                              // unbox
    if (n != n) return -1;                                   // NaN never matches a case
    if (n == 0.0) n = 0.0;                                   // canonicalize -0.0 -> +0.0
    uint64_t bits;
    memcpy(&bits, &n, 8);                                    // raw IEEE-754 bit pattern
    uint32_t h = 2166136261u;                                // FNV-1a (must match codegen)
    h ^= (uint32_t)bits;             h *= 16777619u;
    h ^= (uint32_t)(bits >> 32);     h *= 16777619u;
    h ^= h >> 15;                                            // avalanche (must match num_sw_hash)
    h *= 2246822519u;
    h ^= h >> 13;
    Constant* c = &chunk->constants[table_idx];
    int idx = (int)((h ^ c->num_switch.addend) & (uint32_t)c->num_switch.mask);
    NumSwitchEntry* e = &c->num_switch.entries[idx];
    if (e->target < 0 || e->bits != bits) return -1;         // empty slot or bits mismatch
    return e->target;
}

// replace *dst with new_val
void jit_store_slot(Value* dst, Value new_val) {
    Value old = *dst;
    if ((new_val & QNAN) == QNAN) value_incref(new_val);
    if ((old & QNAN) == QNAN)     value_decref(old);
    *dst = new_val;
}

// numeric-only loop outputs stay as raw doubles in the xmm cache
void jit_store_numeric_slot(Value* dst, Value new_val) {
    jit_store_slot(dst, MAKE_NUMBER(AS_NUMBER(new_val)));
}

// tbl["field"] with an interned key
Value jit_table_get_const(Table* t, StringObject* key) {
    if (!t || !key) return MAKE_NONE();
    Value k = MAKE_STRING(key);
    Value v = MAKE_NONE();
    table_get(t, k, &v);
    if ((v & QNAN) == QNAN) value_decref(v);   // hand back a borrowed view
    return v;
}

// tbl["field"] = val, doing the full insert-or-update.
void jit_table_set_const(Table* t, StringObject* key, Value val) {
    if (!t || !key) return;
    Value k = MAKE_STRING(key);
    table_set(t, k, val);
}

// two-operand arithmetic base helpers (interpreter: numeric op, else NONE)
Value jit_add_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_NUMBER(AS_NUMBER(a) + AS_NUMBER(b));
    return MAKE_NONE();
}
Value jit_sub_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_NUMBER(AS_NUMBER(a) - AS_NUMBER(b));
    return MAKE_NONE();
}
Value jit_mul_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_NUMBER(AS_NUMBER(a) * AS_NUMBER(b));
    return MAKE_NONE();
}
Value jit_div_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_NUMBER(AS_NUMBER(a) / AS_NUMBER(b));
    return MAKE_NONE();
}
Value jit_mod_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_NUMBER(fmod(AS_NUMBER(a), AS_NUMBER(b)));
    return MAKE_NONE();
}

// immediate arithmetic base helpers
Value jit_add_imm_base(Value a, int64_t imm) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) + (double)imm);
    return MAKE_NONE();
}
Value jit_sub_imm_base(Value a, int64_t imm) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) - (double)imm);
    return MAKE_NONE();
}
Value jit_mul_imm_base(Value a, int64_t imm) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) * (double)imm);
    return MAKE_NONE();
}
Value jit_div_imm_base(Value a, int64_t imm) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) / (double)imm);
    return MAKE_NONE();
}
Value jit_mod_imm_base(Value a, int64_t imm) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(fmod(AS_NUMBER(a), (double)imm));
    return MAKE_NONE();
}

// one-operand arithmetic base helpers
Value jit_neg_base(Value a) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(-AS_NUMBER(a));
    return MAKE_NONE();
}
Value jit_inc_base(Value a) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) + 1.0);
    return MAKE_NONE();
}
Value jit_dec_base(Value a) {
    if (IS_NUMBER(a)) return MAKE_NUMBER(AS_NUMBER(a) - 1.0);
    return MAKE_NONE();
}

// type-dispatched equality matching the interpreter's CMP_EQ/CMP_NEQ semantics
Value jit_cmp_eq_base(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) return MAKE_BOOL(AS_NUMBER(a) == AS_NUMBER(b));
    if (IS_BOOL(a)   && IS_BOOL(b))   return MAKE_BOOL(AS_BOOL(a) == AS_BOOL(b));
    if (IS_NONE(a)   && IS_NONE(b))   return MAKE_BOOL(1);
    if (IS_STRING(a) && IS_STRING(b)) {
        StringObject* sa = AS_STRING(a);
        StringObject* sb = AS_STRING(b);
        if (sa == sb) return MAKE_BOOL(1);                   // interned fast path
        if (sa->length != sb->length) return MAKE_BOOL(0);
        return MAKE_BOOL(memcmp(sa->chars, sb->chars, sa->length) == 0);
    }
    if (IS_TABLE(a) && IS_TABLE(b)) {
        return MAKE_BOOL(table_equal(AS_TABLE(a), AS_TABLE(b), 0) ? 1 : 0);
    }
    return MAKE_BOOL(0);                                     // mixed types: not equal
}
Value jit_cmp_ne_base(Value a, Value b) {
    Value eq = jit_cmp_eq_base(a, b);
    return MAKE_BOOL(AS_BOOL(eq) ? 0 : 1);
}

// ordering comparisons: interpreter does raw bit-pattern compare as doubles
static inline double raw_bits_to_double(Value v) {
    double d;
    memcpy(&d, &v, 8);
    return d;
}
Value jit_cmp_lt_base(Value a, Value b) {
    return MAKE_BOOL(raw_bits_to_double(a) <  raw_bits_to_double(b));
}
Value jit_cmp_gt_base(Value a, Value b) {
    return MAKE_BOOL(raw_bits_to_double(a) >  raw_bits_to_double(b));
}
Value jit_cmp_lte_base(Value a, Value b) {
    return MAKE_BOOL(raw_bits_to_double(a) <= raw_bits_to_double(b));
}
Value jit_cmp_gte_base(Value a, Value b) {
    return MAKE_BOOL(raw_bits_to_double(a) >= raw_bits_to_double(b));
}

// two-digit lookup, eliminates one div per digit
static const char jit_digit_pairs[200] = {
    '0','0','0','1','0','2','0','3','0','4','0','5','0','6','0','7','0','8','0','9',
    '1','0','1','1','1','2','1','3','1','4','1','5','1','6','1','7','1','8','1','9',
    '2','0','2','1','2','2','2','3','2','4','2','5','2','6','2','7','2','8','2','9',
    '3','0','3','1','3','2','3','3','3','4','3','5','3','6','3','7','3','8','3','9',
    '4','0','4','1','4','2','4','3','4','4','4','5','4','6','4','7','4','8','4','9',
    '5','0','5','1','5','2','5','3','5','4','5','5','5','6','5','7','5','8','5','9',
    '6','0','6','1','6','2','6','3','6','4','6','5','6','6','6','7','6','8','6','9',
    '7','0','7','1','7','2','7','3','7','4','7','5','7','6','7','7','7','8','7','9',
    '8','0','8','1','8','2','8','3','8','4','8','5','8','6','8','7','8','8','8','9',
    '9','0','9','1','9','2','9','3','9','4','9','5','9','6','9','7','9','8','9','9',
};

// fast unsigned decimal itoa; returns digits written, no null terminator
static int jit_uitoa(char* buf, unsigned long long n) {
    if (n < 10) { buf[0] = (char)('0' + (unsigned)n); return 1; }     // single digit fast path
    char tmp[24];                                                     // scratch, reversed
    int i = 0;                                                        // digits written into tmp
    while (n >= 100) {
        unsigned r = (unsigned)(n % 100);                             // last two digits
        n /= 100;                                                     // shift right by two
        tmp[i]     = jit_digit_pairs[r * 2 + 1];                      // low digit first (reversed)
        tmp[i + 1] = jit_digit_pairs[r * 2];                          // then the high digit
        i += 2;                                                       // two digits written
    }
    if (n >= 10) {                                                    // one two-digit group left
        tmp[i]     = (char)n;                                         // low digit of the pair
        tmp[i + 1] = '0' + (char)(n / 10);                            // high digit of the pair
        i += 2;
    } else {
        tmp[i++] = (char)('0' + (unsigned)n);                         // single trailing digit
    }
    for (int j = 0; j < i; j++) buf[j] = tmp[i - 1 - j];              // reverse into buf
    return i;                                                         // number of digits produced
}

// fast signed decimal itoa; handles INT64_MIN without overflow
static int jit_itoa(char* buf, long long n) {
    if (n < 0) {
        buf[0] = '-';                                                 // leading minus
        unsigned long long u = (unsigned long long)(-(n + 1)) + 1ULL; // negate without overflow
        return 1 + jit_uitoa(buf + 1, u);                             // sign + magnitude digits
    }
    return jit_uitoa(buf, (unsigned long long)n);                     // non-negative fast path
}

// tbl["prefix" .. num] with a synthetic key
Value jit_table_get_key_str(Table* t, StringObject* prefix, double num) {
    char nbuf[24];                                                    // tail buffer on the stack
    int nlen;                                                         // tail length in digits
    long long inum = (long long)num;                                  // truncate to integer
    if ((double)inum == num && inum > -1000000000000000LL && inum < 1000000000000000LL)
        nlen = jit_itoa(nbuf, inum);                                  // whole number: custom itoa
    else
        nlen = snprintf(nbuf, sizeof(nbuf), "%.15g", num);            // fractional/huge: snprintf

    Value val = MAKE_NONE();                                          // default = key not found
    table_get_concat_key(t, prefix, nbuf, nlen, &val);                // lookup without allocating key
    return val;                                                       // incref'd by the helper on hit
}

// tbl["prefix" .. num] = val, hash computed once
void jit_table_set_key_str(Table* t, StringObject* prefix, double num, Value val) {
    char nbuf[24];                                                    // tail buffer on the stack
    int nlen;                                                         // tail length in digits
    long long inum = (long long)num;                                  // truncate to integer
    if ((double)inum == num && inum > -1000000000000000LL && inum < 1000000000000000LL)
        nlen = jit_itoa(nbuf, inum);                                  // whole number: custom itoa
    else
        nlen = snprintf(nbuf, sizeof(nbuf), "%.15g", num);            // fractional/huge: snprintf

    table_set_concat_key(t, prefix, nbuf, nlen, val);                 // insert/update, alloc only if new
}

// jit helper for OP_PUSH_ARG
void jit_push_arg_base(VM* vm, Value src) {
    if (!vm) return;
    if (vm->args_top >= VM_MAX_ARGS_STACK) {                          // arg stack overflow
        vm->had_error = true;                                         // mirror interpreter error flag
        vm->running   = false;
        return;
    }
    vm->args_stack[vm->args_top] = src;                               // store argument
    value_incref(src);                                                // args stack holds a reference
    vm->args_top++;                                                   // advance stack pointer
}

// jit helper: pushes count contiguous frame slots onto the vm args stack in one call
void jit_push_args_base(VM* vm, Value* srcs, int count) {
    if (!vm) return;
    for (int i = 0; i < count; i++) {                                 // one overflow check per value,
        Value v = *(Value*)((char*)srcs - (size_t)i * sizeof(Value)); // argument i's slot
        if (vm->args_top >= VM_MAX_ARGS_STACK) {                      // exactly like the per-value
            vm->had_error = true;                                     // form
            vm->running   = false;
            return;
        }
        vm->args_stack[vm->args_top] = v;                             // store argument
        value_incref(v);                                              // args stack holds a reference
        vm->args_top++;                                               // advance stack pointer
    }
}

// jit helper for OP_CALL_BUILTIN
void jit_call_builtin_store(VM* vm, int name_idx, int arg_count, Value* dst) {
    if (!vm || !vm->chunk || !dst) { if (dst) *dst = MAKE_NONE(); return; }
    BytecodeChunk* chunk = vm->chunk;                                 // current chunk
    Value args[VM_MAX_ARGS_STACK];                                    // local args buffer
    // builtins only read args[0..arg_count-1]
    for (int i = 0; i < arg_count && i < VM_MAX_ARGS_STACK; i++) {
        args[i] = vm->args_stack[vm->args_top - arg_count + i];       // copy args from stack
    }
    Value result;                                                     // builtin result
    bool ok = vm_call_builtin(vm, chunk->constants[name_idx].string_value,
                              arg_count, args, &result);              // dispatch
    for (int i = 0; i < arg_count; i++) {
        value_decref(vm->args_stack[vm->args_top - arg_count + i]);   // release args from stack
    }
    vm->args_top -= arg_count;                                        // pop args
    Value old = *dst;                                                 // old dst value
    if ((old & QNAN) == QNAN) value_decref(old);                      // release old dst
    *dst = ok ? result : MAKE_NONE();                                 // publish result
}

// jit helper for OP_ASYNC_CALL_BUILTIN
void jit_async_call_builtin_store(VM* vm, int name_idx, int arg_count, Value* dst) {
    if (!vm || !vm->chunk || !dst) { if (dst) *dst = MAKE_NONE(); return; }
    BytecodeChunk* chunk = vm->chunk;
    Value args[VM_MAX_ARGS_STACK];
    for (int i = 0; i < arg_count && i < VM_MAX_ARGS_STACK; i++) {
        args[i] = vm->args_stack[vm->args_top - arg_count + i];
    }
    Value result;
    vm->builtin_async = true;                                         // signal async intent
    bool ok = vm_call_builtin(vm, chunk->constants[name_idx].string_value,
                              arg_count, args, &result);
    vm->builtin_async = false;                                        // clear signal
    for (int i = 0; i < arg_count; i++) {
        value_decref(vm->args_stack[vm->args_top - arg_count + i]);
    }
    vm->args_top -= arg_count;
    Value old = *dst;
    if ((old & QNAN) == QNAN) value_decref(old);
    *dst = ok ? result : MAKE_NONE();
}

// emits the shared prologue then any abi-specific callee-saved register saves
void emit_prologue(CodeBuf* cb, const X86_64Abi* abi,
                   int frame_size, int base_frame) {
    emit_u8(cb, 0x55);                                       // push rbp
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xE5); // mov rbp, rsp
    emit_u8(cb, 0x48); emit_u8(cb, 0x81); emit_u8(cb, 0xEC); // sub rsp, imm32
    emit_i32(cb, frame_size);                                // frame size immediate
    if (abi->emit_prologue_saves) abi->emit_prologue_saves(cb, base_frame);
}

// emits abi-specific restores, then leave; ret
void emit_leave_ret(CodeBuf* cb, const X86_64Abi* abi, int base_frame) {
    if (abi->emit_epilogue_restores) abi->emit_epilogue_restores(cb, base_frame);
    emit_u8(cb, 0xC9);                                       // leave
    emit_u8(cb, 0xC3);                                       // ret
}

// fallback epilogue: returns xmm0 = 0.0
void emit_return_zero(const X86_64Abi* abi, CodeBuf* cb, int base_frame) {
    emit_u8(cb, 0x66); emit_u8(cb, 0x0F);
    emit_u8(cb, 0x57); emit_u8(cb, 0xC0);                    // xorpd xmm0, xmm0
    emit_leave_ret(cb, abi, base_frame);
}

// emits indirect call through func_table[func_idx] (args in xmm0/xmm1, result in xmm0)
void emit_call_func(CodeBuf* cb, JITContext* ctx, int func_idx) {
    if (func_idx >= 0 && func_idx < ctx->func_count &&
        ctx->func_table[func_idx]) {                             // callee entry known?
        uint8_t* target = (uint8_t*)ctx->func_table[func_idx];    // same code page
        emit_u8(cb, 0xE8);                                       // call rel32
        int32_t rel = (int32_t)(target - (cb->buf + cb->len + 4)); // len is past E8
        emit_i32(cb, rel);                                        // direct call, 5 bytes
        return;
    }
    uint64_t slot_addr = (uint64_t)(uintptr_t)&ctx->func_table[func_idx];  // address of the slot
    x86_emit_movabs_r11(cb, slot_addr);                      // r11 = &func_table[idx]
    emit_u8(cb, 0x41); emit_u8(cb, 0xFF); emit_u8(cb, 0x13); // call [r11]
}

// emits a call to `callee` from a function body
void emit_call_or_self(X86FuncEmitState* st, int callee) {
    CodeBuf* cb = st->cb;
    JITContext* ctx = st->ctx;
    if (callee == st->func_idx) {
        emit_u8(cb, 0xE8);                                   // call rel32
        int32_t back = (int32_t)st->mark - (int32_t)(cb->len + 4);
        emit_i32(cb, back);                                  // rel32 to function entry
        return;
    }
    if (callee >= 0 && callee < ctx->func_count &&
        ctx->func_table[callee]) {                           // backward ref: entry known
        emit_call_func(cb, ctx, callee);                     // direct call rel32
        return;
    }
    if (callee >= 0 && callee < ctx->func_count) {          // forward ref: pool it
        int lit = -1;                                        // dedupe against earlier sites
        for (int i = 0; i < st->func_addr_count; i++)
            if (st->func_addr_target[i] == callee) { lit = i; break; }
        if (lit >= 0 || st->func_addr_count < X86_FUNC_ADDR_LITERALS) {
            if (lit < 0) {                                   // new literal slot
                lit = st->func_addr_count;
                st->func_addr_literal[lit] =
                    (uint64_t)(uintptr_t)&ctx->func_table[callee];
                st->func_addr_target[lit] = callee;
                st->func_addr_count++;
            }
            // two-level dereference: the literal holds &ctx->func_table[callee]
            emit_u8(cb, 0x4C); emit_u8(cb, 0x8B); emit_u8(cb, 0x1D); // mov r11, [rip+disp32]
            size_t at = cb->len;                             // placeholder offset
            emit_i32(cb, 0);
            x86_func_rip_fixup(st, at, st->func_n_imms + lit); // patch after pool append
            emit_u8(cb, 0x41); emit_u8(cb, 0xFF); emit_u8(cb, 0x13); // call [r11]
            return;
        }
    }
    emit_call_func(cb, ctx, callee);                        // fallback: movabs + call
}

// returns the jcc opcode that exits the loop when the entry condition is met
uint8_t jcc_for_entry_op(Opcode op) {
    // below/below-equal relations must test the swapped operands (b vs a) with ja/jae
    switch (op) {
        case OP_JUMP_IF_EQ:     case OP_JUMP_IF_EQ_NUM:  return 0x84;
        case OP_JUMP_IF_NEQ:    case OP_JUMP_IF_NEQ_NUM: return 0x85;
        case OP_JUMP_IF_LT:  return 0x87;                         // ja: b >  a
        case OP_JUMP_IF_GT:  return 0x87;                         // ja: a >  b
        case OP_JUMP_IF_LTE: return 0x83;                         // jae: b >= a
        case OP_JUMP_IF_GTE: return 0x83;                         // jae: a >= b
        case OP_JUMP_IF_EQ_IMM:  return 0x84;   // same jcc, different operand form
        case OP_JUMP_IF_NEQ_IMM: return 0x85;
        case OP_JUMP_IF_LT_IMM:  return 0x87;                      // ja: imm >  a
        case OP_JUMP_IF_GT_IMM:  return 0x87;                      // ja: a >  imm
        case OP_JUMP_IF_LTE_IMM: return 0x83;                      // jae: imm >= a
        case OP_JUMP_IF_GTE_IMM: return 0x83;                      // jae: a >= imm
        case OP_JUMP_IF_NONE:     return 0x84;   // je: exit when the register is none
        case OP_JUMP_IF_NOT_NONE: return 0x85;   // jne: exit when the register is not none
        default:             return 0x84;
    }
}

// true when the compare wants its operands swapped
bool entry_op_swaps_cmp(Opcode op) {
    switch (op) {
        case OP_JUMP_IF_LT: case OP_JUMP_IF_LTE:
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_LTE_IMM:
            return true;
        default:
            return false;
    }
}

// checks if slot s is read between pc_after and the first write to s (inclusive scan, stops at write)
bool slot_read_before_write(BytecodeChunk* chunk, int pc_after, int end, int s) {
    for (int pc = pc_after; pc < end; pc++) {                    // scan forward
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];                               // destination register
        int a = inst->operands[1];                               // first source register
        int b = inst->operands[2];                               // second source register

        bool reads = false;                                      // does this read s?
        switch (inst->opcode) {
            case OP_MOVE: case OP_NEG:                           // reads a
                reads = (a == s);
                break;
            case OP_INC: case OP_DEC:                            // reads d
                reads = (d == s);
                break;
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            case OP_CMP_EQ: case OP_CMP_NEQ:
            case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
            case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
            case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
            case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
            case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
            case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:            // reads a, b
                reads = (a == s || b == s);
                break;
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:   // reads a only, b is an immediate
            case OP_DIV_IMM: case OP_MOD_IMM:
            case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
            case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
            case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
                reads = (a == s);
                break;
            case OP_JUMP_IF_FALSE:                               // reads a
            case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:       // none-bit tests read a
                reads = (a == s);
                break;
            case OP_JUMP_MATCH_NUM: case OP_JUMP_MATCH_STR:      // reads subject in a
            case OP_JUMP_MATCH_BOOL: case OP_JUMP_MATCH_NONE:
                reads = (a == s);
                break;
            case OP_SWITCH_STR: case OP_SWITCH_NUM:              // reads subject in operands[0]
                reads = (d == s);
                break;
            case OP_CONCAT:                                      // reads both operands
                reads = (a == s || b == s);
                break;
            case OP_TABLE_GET: case OP_TABLE_GET_NUM:            // table and key registers
            case OP_TABLE_SET: case OP_TABLE_SET_NUM:            // table, key, and value
                reads = (a == s || b == s || d == s);
                break;
            case OP_TABLE_GET_INT:                               // table register
            case OP_TABLE_SET_INT: case OP_TABLE_SET_CONST:      // table and value registers
            case OP_TABLE_GET_CONST:                             // table register
                reads = (a == s || b == s || d == s);
                break;
            case OP_TABLE_GET_KEY_STR: {                         // table and packed number reg
                int num_reg = b & 0xFFFF;                        // packed number register
                reads = (a == s || num_reg == s);
                break;
            }
            case OP_TABLE_SET_KEY_STR: {                         // table, value, packed number
                int num_reg = b & 0xFFFF;                        // packed number register
                reads = (d == s || a == s || num_reg == s);
                break;
            }
            case OP_TABLE_APPEND:                                // table and value registers
                reads = (d == s || a == s);
                break;
            case OP_FOR_INIT:                                    // start, end, step registers
                reads = (d == s || a == s || b == s);
                break;
            case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:             // counter slot is rewritten
            case OP_TABLE_ITER_NEXT:                             // old var value is released
                reads = (d == s);
                break;
            case OP_TABLE_ITER_NEXT_KV:                          // old key and value released
                reads = (d == s || a == s);
                break;
            case OP_STORE_GLOBAL:                                // source value register
                reads = (d == s);
                break;
            case OP_PUSH_ARG:                                      // argument source register
                reads = (d == s);
                break;
            case OP_TABLE_ITER_INIT:                               // iterated table register
                reads = (d == s);
                break;
            case OP_RETURN: case OP_RETURN_NUM:                  // reads d
            case OP_RETURN_BOOL:                                 // incl. boolean
                reads = (d == s);
                break;
            case OP_CALL_1:                                      // arg in b
                reads = (b == s);
                break;
            case OP_CALL_2:                                      // args in b, b+1
                reads = (b == s || b + 1 == s);
                break;
            default:                                             // no register reads
                break;
        }
        if (reads) return true;                                  // slot live — read before write

        bool writes = false;                                     // does this write s?
        switch (inst->opcode) {
            case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
            case OP_LOAD_BOOL: case OP_LOAD_NONE:
            case OP_LOAD_CONST:                                  // writes d
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:   // writes d
            case OP_DIV_IMM: case OP_MOD_IMM:
            case OP_CMP_EQ: case OP_CMP_NEQ:
            case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
            case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
            case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:      // writes d
                writes = (d == s);
                break;
            default:                                             // no register writes
                break;
        }
        if (writes) return false;                                // overwritten before read — dead
    }
    return false;                                                // never read in range — dead
}

// checks whether slot s is live at pc inside a loop body: true if s is read
bool slot_live_in_loop(BytecodeChunk* chunk, int entry, int back_edge,
                       int pc, int s) {
    if (pc + 1 < back_edge &&
        slot_read_before_write(chunk, pc + 1, back_edge, s)) return true;
    if (entry + 1 < pc &&
        slot_read_before_write(chunk, entry + 1, pc, s)) return true;
    return false;
}

// publishes a native-frame value into a vm register slot
void jit_publish_slot(uint64_t* regs, int slot, uint64_t new_val) {
    uint64_t old = regs[slot];                                  // current (possibly stale) value
    if ((old & QNAN) == QNAN) value_decref(old);                // heap object: release it
    regs[slot] = new_val;                                        // interpreter-visible copy
}

// rewrites xmm_d to the NONE bit pattern on NaN; matches interpreter semantics
void emit_nan_check(CodeBuf* cb, int xmm_d) {
    x86_emit_ucomisd_rr(cb, xmm_d, xmm_d);                        // ucomisd xmm_d, xmm_d
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8B);                          // jnp +rel32
    size_t patch_at = cb->len;                                     // record jump placeholder
    emit_i32(cb, 0);
    x86_emit_movabs_rax(cb, X86_NONE_BITS);                        // rax = NONE bits
    x86_emit_movq_xmm_rax(cb, xmm_d);                              // xmm_d = NONE bits
    int32_t rel = (int32_t)cb->len - (int32_t)(patch_at + 4);      // rel32 to skip
    memcpy(cb->buf + patch_at, &rel, 4);
}

// finishes a comparison with the bool tag bits from the rip pool: 1 load, no movabs
void x86_emit_cmp_box_result_pooled(CodeBuf* cb, JITContext* ctx, int xmm_dst,
                                     uint8_t setcc_op) {
    x86_pool_load_const(cb, ctx, X86_RAX, X86_POOL_BOOL_BITS);     // rax = QNAN|TAG_BOOL (al = 0)
    emit_u8(cb, 0x0F); emit_u8(cb, setcc_op); emit_u8(cb, 0xC0);  // setcc al: 0/1 into bit 0
    x86_emit_movq_xmm_rax(cb, xmm_dst);                           // xmm_dst = nan-boxed bool
}

// checks whether an opcode writes to its operands[0] destination
bool op_writes_dest(Opcode op) {
    switch (op) {
        case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
        case OP_LOAD_BOOL: case OP_LOAD_NONE:
        case OP_LOAD_CONST:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_TABLE_GET: case OP_TABLE_GET_INT: case OP_TABLE_GET_NUM:
        case OP_TABLE_GET_KEY_STR:
        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
            return true;                                     // d is written by these ops
        default:
            return false;                                    // d is untouched
    }
}

// returns true when an opcode is an immediate-comparison jump entry
bool entry_op_is_imm(Opcode op) {
    return op == OP_JUMP_IF_EQ_IMM || op == OP_JUMP_IF_NEQ_IMM ||
           op == OP_JUMP_IF_LT_IMM || op == OP_JUMP_IF_GT_IMM ||
           op == OP_JUMP_IF_LTE_IMM || op == OP_JUMP_IF_GTE_IMM;
}