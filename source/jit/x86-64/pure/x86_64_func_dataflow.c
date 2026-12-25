// source/jit/x86-64/pure/x86_64_func_dataflow.c
// Slot dataflow analyses: nonref/mustref/live-out fixpoints
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_func_internal.h"
#include "x86_64_emit_internal.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm.h"
#include <stddef.h>
#include <string.h>

// callee-saved gprs usable as slot pockets on all supported abis (exported for call handlers)
const int x86_gpr_pocket_regs[X86_N_GPR_POCKETS] = {
    X86_RBX, X86_R12, X86_R13, X86_R14, X86_R15
};

// emits load r64, [rbp+disp32] for each assigned pocket gpr before leave; ret
void emit_gpr_pocket_restores(CodeBuf* cb, int pocket_slot_base,
                                     int n_pockets) {
    for (int g = 0; g < n_pockets; g++) {                            // restore saved gprs
        int gpr = x86_gpr_pocket_regs[g];                            // pocket gpr number
        int disp = -8 * (pocket_slot_base + g + 1);                  // matching save slot
        x86_emit_load_r64_rbp(cb, gpr, disp);
    }
}

// returns the branch target of an opcode, or -1 when it is not a branch
int branch_target_of(Instruction* inst) {
    switch (inst->opcode) {
        case OP_JUMP: case OP_JUMP_IF_FALSE:                        // plain branches
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
        case OP_JUMP_MATCH_NUM: case OP_JUMP_MATCH_STR:
        case OP_JUMP_MATCH_BOOL: case OP_JUMP_MATCH_NONE:
            return inst->operands[0];                               // target in op1
        case OP_FOR_NEXT:                                           // exit address in op2
        case OP_FOR_NEXT_LOOP:                                      // body target in op2
            return inst->operands[1];
        case OP_TABLE_ITER_NEXT:                                    // exit address in op3
        case OP_TABLE_ITER_NEXT_KV:                                 // exit address in op3
            return inst->operands[2];
        default:
            return -1;                                              // not a branch
    }
}

// true when the interpreter's handler decrefs the old destination value before overwriting it
bool op_needs_pre_decref(Opcode op) {
    switch (op) {
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:                    // literal loads
        case OP_LOAD_BOOL: case OP_LOAD_NONE: case OP_LOAD_CONST:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:          // arithmetic
        case OP_DIV_IMM: case OP_MOD_IMM:
        case OP_NEG: case OP_INC: case OP_DEC:
        case OP_CMP_EQ: case OP_CMP_NEQ:                            // comparisons
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
            return true;                                            // handler releases old dest
        default:
            return false;                                           // helpers or no dest
    }
}

// producers whose emit may be dropped entirely when the result is never
// read: no calls, no helper ops, no observable effect - the exact set the
// dead-store skip below has always used
bool skippable_producer_op(Opcode op) {
    switch (op) {                                                    // skippable producer set
        case OP_MOVE: case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
        case OP_LOAD_BOOL: case OP_LOAD_NONE:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
        case OP_DIV_IMM: case OP_NEG: case OP_INC: case OP_DEC:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT:
        case OP_CMP_LTE: case OP_CMP_GTE:
            return true;                                             // candidate
        default:
            return false;                                            // never skipped
    }
}

// true when the emitter will skip this instruction entirely as a dead store
bool is_dead_skipped_store(BytecodeChunk* chunk, int pc, int end, Opcode op,
                                  int d, bool func_has_backward_jump) {
    if (!skippable_producer_op(op)) return false;                     // never skipped
    return !func_has_backward_jump &&                                // straight-line code only
           op_writes_dest(op) &&
           d >= 0 && d < JIT_MAX_SLOTS &&
           !slot_read_before_write(chunk, pc + 1, end, d);          // overwritten before any read
}

// forward dataflow over basic-tier frame slots
static uint64_t nonref_transfer(BytecodeChunk* chunk, int pc, int end, uint64_t in,
                                bool func_has_backward_jump) {
    Instruction* inst = &chunk->code[pc];                            // current instruction
    Opcode op = inst->opcode;
    int d = inst->operands[0];                                       // destination slot
    if (d < 0 || d >= 64) return in;                                 // untracked dest

    if (is_dead_skipped_store(chunk, pc, end, op, d, func_has_backward_jump))
        return in;                                                    // store never emitted: old value stays

    switch (op) {
        // results provably number/NaN/none or bool: decref-free for the slot
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_BOOL: case OP_LOAD_NONE:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM: case OP_MOD_IMM:
        case OP_NEG: case OP_INC: case OP_DEC:
        case OP_CMP_EQ: case OP_CMP_NEQ: case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_AND: case OP_OR:
            return in | (1ULL << d);
        case OP_LOAD_CONST: {                                        // depends on the pooled constant
            int idx = inst->operands[1];                             // constant pool index
            if (idx < 0 || idx >= chunk->const_count)                // malformed index: unknown
                return in & ~(1ULL << d);
            ConstantType t = chunk->constants[idx].type;
            if (t == CONST_NUMBER || t == CONST_BOOL || t == CONST_NONE)
                return in | (1ULL << d);                             // scalar: decref-free
            return in & ~(1ULL << d);                                // string/function: may be refcounted
        }
        case OP_MOVE: {                                              // dest inherits source's proof
            int a = inst->operands[1];                               // source slot
            if (a < 0 || a >= 64) return in & ~(1ULL << d);          // untracked source
            uint64_t bit = (in >> a) & 1ULL;
            return (in & ~(1ULL << d)) | (bit << d);
        }
        // unknown-result producers: the slot may hold a refcounted value
        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
        case OP_CALL: case OP_ASYNC_CALL:
        case OP_CONCAT: case OP_NEW_TABLE: case OP_LOAD_TABLE:
        case OP_TABLE_GET: case OP_TABLE_GET_INT: case OP_TABLE_GET_NUM:
        case OP_TABLE_GET_CONST: case OP_TABLE_GET_KEY_STR:
        case OP_LOAD_GLOBAL:
        case OP_TABLE_ITER_NEXT:                                     // element unknown; exit keeps old
        case OP_TABLE_ITER_NEXT_KV:                                  // key slot unknown; exit keeps old
            return in & ~(1ULL << d);
        case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            return in;                                               // number on entry, old value on zero-trip exit
        default:
            return in;                                               // reads only / branches / stores
    }
}

// forward dataflow over basic-tier frame slots: bits PROVEN to hold tagged refs
static uint64_t mustref_transfer(BytecodeChunk* chunk, int pc, int end, uint64_t in,
                                 bool func_has_backward_jump) {
    Instruction* inst = &chunk->code[pc];                            // current instruction
    Opcode op = inst->opcode;
    int d = inst->operands[0];                                       // destination slot
    if (d < 0 || d >= 64) return in;                                 // untracked dest

    if (is_dead_skipped_store(chunk, pc, end, op, d, func_has_backward_jump))
        return in;                                                    // store never emitted: old value stays

    switch (op) {
        // proven plain producers: the slot can never hold a ref afterwards
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_BOOL: case OP_LOAD_NONE:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM: case OP_MOD_IMM:
        case OP_NEG: case OP_INC: case OP_DEC:
        case OP_CMP_EQ: case OP_CMP_NEQ: case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_AND: case OP_OR:
            return in & ~(1ULL << d);
        case OP_LOAD_CONST:                                          // string/function consts:
            return in & ~(1ULL << d);                                // ownership unknown
        case OP_MOVE: {                                              // dest inherits source's proof
            int a = inst->operands[1];                               // source slot
            if (a < 0 || a >= 64) return in & ~(1ULL << d);          // untracked source
            uint64_t bit = (in >> a) & 1ULL;
            return (in & ~(1ULL << d)) | (bit << d);
        }
        // always-tagged producers: strings and tables are refcounted objects
        case OP_CONCAT: case OP_NEW_TABLE: case OP_LOAD_TABLE:
            return in | (1ULL << d);
        // unknown-result producers: the slot may or may not hold a ref
        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
        case OP_CALL: case OP_ASYNC_CALL:
        case OP_TABLE_GET: case OP_TABLE_GET_INT: case OP_TABLE_GET_NUM:
        case OP_TABLE_GET_CONST: case OP_TABLE_GET_KEY_STR:
        case OP_LOAD_GLOBAL:
        case OP_TABLE_ITER_NEXT:
        case OP_TABLE_ITER_NEXT_KV:
        case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            return in & ~(1ULL << d);
        default:
            return in;                                               // reads only / branches / stores
    }
}

// meets `out` into every successor of an OP_SWITCH_* / OP_JUMP_TABLE dispatch
static void nonref_meet_dispatch(BytecodeChunk* chunk, Instruction* inst,
                                 uint64_t* in, int start, int end, uint64_t out,
                                 bool* changed) {
    Opcode op = inst->opcode;
    int idx = (op == OP_JUMP_TABLE) ? inst->operands[2] : inst->operands[1];
    if (idx < 0 || idx >= chunk->const_count) {                     // bad index: poison all
        for (int i = 0; i < end - start; i++)
            if ((in[i] & out) != in[i]) { in[i] &= out; *changed = true; }
        return;
    }
    Constant* c = &chunk->constants[idx];
    int n = end - start;
    if (op == OP_JUMP_TABLE) {                                       // dense int dispatch
        if (c->type != CONST_JUMP_TABLE || !c->jump_table.addresses) {
            for (int i = 0; i < n; i++)
                if ((in[i] & out) != in[i]) { in[i] &= out; *changed = true; }
            return;
        }
        for (int i = 0; i < c->jump_table.count; i++) {              // one successor per slot
            int t = c->jump_table.addresses[i];
            if (t < start || t >= end) continue;                     // emitter rejects it later
            if ((in[t - start] & out) != in[t - start]) {
                in[t - start] &= out; *changed = true;
            }
        }
        return;
    }
    // OP_SWITCH_STR / OP_SWITCH_NUM: perfect-hash case targets plus default
    bool bad = op == OP_SWITCH_STR ? c->type != CONST_STR_SWITCH
                                   : c->type != CONST_NUM_SWITCH;
    int mask = op == OP_SWITCH_STR ? c->str_switch.mask : c->num_switch.mask;
    if (bad || mask < 0 ||
        (op == OP_SWITCH_STR ? !c->str_switch.entries : !c->num_switch.entries)) {
        for (int i = 0; i < n; i++)
            if ((in[i] & out) != in[i]) { in[i] &= out; *changed = true; }
        return;
    }
    for (int i = 0; i <= mask; i++) {                                // entries sized mask + 1
        int t = op == OP_SWITCH_STR ? c->str_switch.entries[i].target
                                    : c->num_switch.entries[i].target;
        if (t < 0 || t < start || t >= end) continue;                // empty slot or rejected later
        if ((in[t - start] & out) != in[t - start]) {
            in[t - start] &= out; *changed = true;
        }
    }
    int def = op == OP_SWITCH_STR ? c->str_switch.default_pc : c->num_switch.default_pc;
    if (def >= start && def < end &&
        (in[def - start] & out) != in[def - start]) {
        in[def - start] &= out; *changed = true;
    }
}

// computes the per-pc NONREF bitmask for a basic-tier function body, or NULL
uint64_t* compute_nonref_masks(BytecodeChunk* chunk, int start, int end,
                                      int arity, int nregs,
                                      bool func_has_backward_jump) {
    int n = end - start;
    uint64_t* in = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    if (!in) return NULL;                                            // oom: keep every gate

    uint64_t entry = 0;                                              // state at function entry
    for (int s = arity; s < nregs && s < 64; s++)                    // NONE-initialized slots
        entry |= 1ULL << s;
    in[0] = entry;
    for (int i = 1; i < n; i++) in[i] = ~0ULL;                        // optimistic: all NONREF

    bool changed = true;                                             // iterate to the fixpoint
    while (changed) {
        changed = false;
        for (int i = 0; i < n; i++) {
            int pc = start + i;
            Instruction* inst = &chunk->code[pc];
            Opcode op = inst->opcode;
            uint64_t out = nonref_transfer(chunk, pc, end, in[i],
                                           func_has_backward_jump);
            if (pc + 1 < end && !op_is_terminator(op)) {             // fall-through edge
                if ((in[i + 1] & out) != in[i + 1]) {
                    in[i + 1] &= out; changed = true;
                }
            }
            int t = branch_target_of(inst);                          // explicit branch edge
            if (t >= start && t < end &&
                (in[t - start] & out) != in[t - start]) {
                in[t - start] &= out; changed = true;
            }
            if (op == OP_JUMP_TABLE || op == OP_SWITCH_STR || op == OP_SWITCH_NUM)
                nonref_meet_dispatch(chunk, inst, in, start, end, out, &changed);
        }
    }
    return in;
}

// computes the per-pc MUSTREF bitmask (slots proven to hold tagged refs)
uint64_t* compute_mustref_masks(BytecodeChunk* chunk, int start, int end,
                                       bool func_has_backward_jump) {
    int n = end - start;
    uint64_t* in = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    if (!in) return NULL;                                            // oom: no mustref proof

    in[0] = 0;                                                       // args are unknown at entry
    for (int i = 1; i < n; i++) in[i] = ~0ULL;                       // optimistic: all MUST-REF

    bool changed = true;                                             // iterate to the fixpoint
    while (changed) {
        changed = false;
        for (int i = 0; i < n; i++) {
            int pc = start + i;
            Instruction* inst = &chunk->code[pc];
            Opcode op = inst->opcode;
            uint64_t out = mustref_transfer(chunk, pc, end, in[i],
                                            func_has_backward_jump);
            if (pc + 1 < end && !op_is_terminator(op)) {             // fall-through edge
                if ((in[i + 1] & out) != in[i + 1]) {
                    in[i + 1] &= out; changed = true;
                }
            }
            int t = branch_target_of(inst);                          // explicit branch edge
            if (t >= start && t < end &&
                (in[t - start] & out) != in[t - start]) {
                in[t - start] &= out; changed = true;
            }
            if (op == OP_JUMP_TABLE || op == OP_SWITCH_STR || op == OP_SWITCH_NUM)
                nonref_meet_dispatch(chunk, inst, in, start, end, out, &changed);
        }
    }
    return in;
}

// true when the dataflow proved frame[slot] holds a non-refcounted value at st->pc
bool x86_slot_proved_nonref(const X86FuncEmitState* st, int slot) {
    return st->nonref_masks && slot >= 0 && slot < 64 &&
           ((st->nonref_masks[st->pc - st->start] >> slot) & 1ULL) != 0;
}

// true when the dataflow proved frame[slot] holds a tagged (refcounted) value at st->pc
bool x86_slot_proved_mustref(const X86FuncEmitState* st, int slot) {
    return st->mustref_masks && slot >= 0 && slot < 64 &&
           ((st->mustref_masks[st->pc - st->start] >> slot) & 1ULL) != 0;
}

// merge/call-site cache flush that only publishes slots somebody still reads
void x86_func_flush_live(X86FuncEmitState* st) {
    if (!st->live_out_masks) {                                     // no liveness: exact old behaviour
        x86_cache_flush(st->cache, st->cb);
        return;
    }
    uint64_t keep = st->live_out_masks[st->pc - st->start];        // live-out at the site
    if (st->needs_cleanup)                                         // exit walk may still release
        keep |= st->cleanup_keep_mask;                             // not-live slots it can read
    x86_cache_flush_keep(st->cache, st->cb, keep);                 // store dirty & kept only
}

// fills the use/def slot masks for one instruction of a pure-tier body
static void pure_use_def_masks(Instruction* inst, uint64_t* use, uint64_t* def) {
    int d = inst->operands[0];
    int a = inst->operands[1];
    int b = inst->operands[2];
    *use = 0;
    *def = 0;
#define USE_BIT(r) do { if ((r) >= 0 && (r) < 64) *use |= (1ULL << (r)); } while (0)
#define DEF_BIT(r) do { if ((r) >= 0 && (r) < 64) *def |= (1ULL << (r)); } while (0)
    switch (inst->opcode) {
        case OP_MOVE:                                            // reads a, writes d
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:                  // pure producers
        case OP_LOAD_BOOL: case OP_LOAD_NONE: case OP_LOAD_CONST:
            DEF_BIT(d);
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_AND: case OP_OR:
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:       // b is an immediate
        case OP_DIV_IMM: case OP_MOD_IMM: case OP_NEG:
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_INC: case OP_DEC:                                // read-modify-write of d
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_RETURN: case OP_RETURN_NUM: case OP_RETURN_BOOL: // reads d
            USE_BIT(d);
            break;
        case OP_RETURN_NUM_IMM: case OP_RETURN_NONE:             // constant exits
            break;
        case OP_JUMP_IF_FALSE:                                   // reads a
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
            USE_BIT(a);
            break;
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:                 // reads a, b
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
            USE_BIT(a); USE_BIT(b);
            break;
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:         // reads a, b is imm
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
            USE_BIT(a);
            break;
        case OP_JUMP_MATCH_NUM: case OP_JUMP_MATCH_STR:          // subject in op1
        case OP_JUMP_MATCH_BOOL: case OP_JUMP_MATCH_NONE:
            USE_BIT(a);
            break;
        case OP_JUMP_TABLE:                                      // subject in op0
        case OP_SWITCH_STR: case OP_SWITCH_NUM:
            USE_BIT(d);
            break;
        case OP_CALL_0:                                          // writes d
            DEF_BIT(d);
            break;
        case OP_CALL_1:                                          // arg in b
            USE_BIT(b); DEF_BIT(d);
            break;
        case OP_CALL_2:                                          // args in b, b+1
            USE_BIT(b); USE_BIT(b + 1); DEF_BIT(d);
            break;
        case OP_FOR_INIT:                                        // reads start/end/step slots
            USE_BIT(d); USE_BIT(a); USE_BIT(b);
            break;
        case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:                 // counter slot rewritten
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_TABLE_ITER_INIT:                                 // table reg read, no write
            USE_BIT(d);
            break;
        case OP_POP_ITER: case OP_POP_TABLE_ITER:                // depth bookkeeping only
            break;
        case OP_PUSH_ARG:                                        // pushes d
            USE_BIT(d);
            break;
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:        // writes d, stack args
            DEF_BIT(d);
            break;
        // helper-lowered value ops
        case OP_CONCAT:                                          // reads both, writes d
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_TABLE_GET: case OP_TABLE_GET_NUM:                // table + key, writes d
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_TABLE_SET: case OP_TABLE_SET_NUM:                // table + key + value:
            USE_BIT(d); USE_BIT(a); USE_BIT(b);                   // d is read, not written
            break;
        case OP_TABLE_GET_INT:                                   // table in a, imm index
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_TABLE_SET_INT: case OP_TABLE_SET_CONST:          // table in d, value in b:
            USE_BIT(d); USE_BIT(b);                              // d is read, not written
            break;
        case OP_TABLE_GET_CONST:                                 // table in a, imm key
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_TABLE_GET_KEY_STR: {                             // table and packed number
            int num_reg = b & 0xFFFF;                             // packed number register
            USE_BIT(a); USE_BIT(num_reg); DEF_BIT(d);
            break;
        }
        case OP_TABLE_SET_KEY_STR: {                             // table, value, packed number
            int num_reg = b & 0xFFFF;                             // packed number register
            USE_BIT(d); USE_BIT(a); USE_BIT(num_reg);
            break;
        }
        case OP_TABLE_APPEND:                                    // table + value regs
            USE_BIT(d); USE_BIT(a);
            break;
        case OP_NEW_TABLE: case OP_LOAD_TABLE:                   // producers
            DEF_BIT(d);
            break;
        case OP_LOAD_GLOBAL:                                     // reads none, writes d
            DEF_BIT(d);
            break;
        case OP_STORE_GLOBAL:                                    // reads d (the source slot)
            USE_BIT(d);
            break;
        case OP_TABLE_ITER_NEXT:                                 // var reg rewritten
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_TABLE_ITER_NEXT_KV: {                            // key and value regs rewritten
            int kv = inst->operands[1];                          // value register (op1)
            USE_BIT(d); DEF_BIT(d);                              // key register (op0)
            USE_BIT(kv); DEF_BIT(kv);
            break;
        }
        case OP_CALL: case OP_ASYNC_CALL:                        // coroutine calls: args staged
            DEF_BIT(d);
            break;
        case OP_JUMP:                                            // no operands
        case OP_HALT:
            break;
        default:                                                 // unhandled: assume all live
            *use = ~0ULL;
            break;
    }
#undef USE_BIT
#undef DEF_BIT
}

// computes per-pc LIVE-OUT bitmasks for a pure-tier function body, or NULL
uint64_t* compute_pure_live_out(BytecodeChunk* chunk, int start, int end) {
    int n = end - start;
    if (n <= 0) return NULL;

    uint64_t* live_in  = (uint64_t*)calloc((size_t)n, sizeof(uint64_t));   // dead at exits
    uint64_t* live_out = (uint64_t*)calloc((size_t)n, sizeof(uint64_t));
    uint64_t* use      = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    uint64_t* def      = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    if (!live_in || !live_out || !use || !def) {
        free(live_in); free(live_out); free(use); free(def);
        return NULL;                                              // oom: caller keeps full flushes
    }

    for (int i = 0; i < n; i++)                                   // per-pc use/def once
        pure_use_def_masks(&chunk->code[start + i], &use[i], &def[i]);

    bool changed = true;                                          // iterate to fixpoint
    while (changed) {
        changed = false;
        for (int i = n - 1; i >= 0; i--) {                        // backward order converges fast
            int pc = start + i;
            Instruction* inst = &chunk->code[pc];
            uint64_t out = 0;                                     // union over successors

            int t = branch_target_of(inst);                       // classic branch target
            if (t >= 0) {                                         // includes match jumps (op0)
                if (t >= start && t < end)
                    out |= live_in[t - start];                    // target edge
                if (!op_is_terminator(inst->opcode) && pc + 1 < end)
                    out |= live_in[pc + 1 - start];               // fall-through edge
            } else if (!op_is_terminator(inst->opcode) && pc + 1 < end) {
                out |= live_in[pc + 1 - start];                   // plain fall-through
            }

            // dispatch opcodes: every case target is a successor
            if (inst->opcode == OP_JUMP_TABLE) {
                int idx = inst->operands[2];
                if (idx >= 0 && idx < chunk->const_count &&
                    chunk->constants[idx].type == CONST_JUMP_TABLE) {
                    for (int k = 0; k < chunk->constants[idx].jump_table.count; k++) {
                        int kt = chunk->constants[idx].jump_table.addresses[k];
                        if (kt >= start && kt < end) out |= live_in[kt - start];
                    }
                }
            } else if (inst->opcode == OP_SWITCH_STR || inst->opcode == OP_SWITCH_NUM) {
                int idx = inst->operands[1];
                if (idx >= 0 && idx < chunk->const_count) {
                    Constant* c = &chunk->constants[idx];
                    if (inst->opcode == OP_SWITCH_STR && c->type == CONST_STR_SWITCH) {
                        for (int k = 0; k <= c->str_switch.mask; k++) {
                            int kt = c->str_switch.entries[k].target;
                            if (kt >= start && kt < end) out |= live_in[kt - start];
                        }
                        int dt = c->str_switch.default_pc;        // default arm
                        if (dt >= start && dt < end) out |= live_in[dt - start];
                    } else if (inst->opcode == OP_SWITCH_NUM && c->type == CONST_NUM_SWITCH) {
                        for (int k = 0; k <= c->num_switch.mask; k++) {
                            int kt = c->num_switch.entries[k].target;
                            if (kt >= start && kt < end) out |= live_in[kt - start];
                        }
                        int dt = c->num_switch.default_pc;
                        if (dt >= start && dt < end) out |= live_in[dt - start];
                    }
                }
            }

            if (out != live_out[i]) {                             // state grew
                live_out[i] = out;
                changed = true;
            }
            uint64_t in = use[i] | (live_out[i] & ~def[i]);       // standard liveness transfer
            if (in != live_in[i]) {
                live_in[i] = in;
                changed = true;
            }
        }
    }

    free(live_in);
    free(use);
    free(def);
    return live_out;                                              // caller frees
}

// fills the use/def slot masks for one instruction of a basic-tier body
static void basic_use_def_masks(Instruction* inst, uint64_t* use, uint64_t* def) {
    int d = inst->operands[0];
    int a = inst->operands[1];
    int b = inst->operands[2];
    *use = 0;
    *def = 0;
#define USE_BIT(r) do { if ((r) >= 0 && (r) < 64) *use |= (1ULL << (r)); } while (0)
#define DEF_BIT(r) do { if ((r) >= 0 && (r) < 64) *def |= (1ULL << (r)); } while (0)
    switch (inst->opcode) {
        // pure-tier shapes shared with the basic tier
        case OP_MOVE:                                            // reads a, writes d
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:                  // pure producers
        case OP_LOAD_BOOL: case OP_LOAD_NONE: case OP_LOAD_CONST:
            DEF_BIT(d);
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_AND: case OP_OR:
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:       // b is an immediate
        case OP_DIV_IMM: case OP_MOD_IMM: case OP_NEG:
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_INC: case OP_DEC:                                // read-modify-write of d
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_RETURN: case OP_RETURN_NUM: case OP_RETURN_BOOL: // reads d
            USE_BIT(d);
            break;
        case OP_RETURN_NUM_IMM: case OP_RETURN_NONE:             // constant exits
            break;
        case OP_JUMP_IF_FALSE:                                   // reads a
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
            USE_BIT(a);
            break;
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:                 // reads a, b
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
            USE_BIT(a); USE_BIT(b);
            break;
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:         // reads a, b is imm
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
            USE_BIT(a);
            break;
        case OP_JUMP_MATCH_NUM: case OP_JUMP_MATCH_STR:          // subject in op1
        case OP_JUMP_MATCH_BOOL: case OP_JUMP_MATCH_NONE:
            USE_BIT(a);
            break;
        case OP_JUMP_TABLE:                                      // subject in op0
        case OP_SWITCH_STR: case OP_SWITCH_NUM:
            USE_BIT(d);
            break;
        // basic-tier-only shapes
        case OP_CONCAT:                                          // reads both, writes d
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_TABLE_GET: case OP_TABLE_GET_NUM:                // table + key, writes d
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_TABLE_SET: case OP_TABLE_SET_NUM:                 // table + key + value:
            USE_BIT(d); USE_BIT(a); USE_BIT(b);                   // d is read, not written
            break;
        case OP_TABLE_GET_INT:                                   // table in a, imm index
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_TABLE_SET_INT: case OP_TABLE_SET_CONST:          // table in d, value in b:
            USE_BIT(d); USE_BIT(b);                              // d is read, not written
            break;
        case OP_TABLE_GET_CONST:                                 // table in a, imm key
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_TABLE_GET_KEY_STR: {                             // table and packed number
            int num_reg = b & 0xFFFF;                             // packed number register
            USE_BIT(a); USE_BIT(num_reg); DEF_BIT(d);
            break;
        }
        case OP_TABLE_SET_KEY_STR: {                             // table, value, packed number
            int num_reg = b & 0xFFFF;                             // packed number register
            USE_BIT(d); USE_BIT(a); USE_BIT(num_reg);
            break;
        }
        case OP_TABLE_APPEND:                                    // table + value regs
            USE_BIT(d); USE_BIT(a);
            break;
        case OP_NEW_TABLE: case OP_LOAD_TABLE:                   // producers
            DEF_BIT(d);
            break;
        case OP_LOAD_GLOBAL:                                     // reads none, writes d
            DEF_BIT(d);
            break;
        case OP_STORE_GLOBAL:                                    // reads d (the source slot)
            USE_BIT(d);
            break;
        case OP_FOR_INIT:                                        // start/end/step regs
            USE_BIT(d); USE_BIT(a); USE_BIT(b);
            break;
        case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:                 // counter slot is rewritten
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_TABLE_ITER_INIT:                                 // table reg in d
            USE_BIT(d);
            break;
        case OP_TABLE_ITER_NEXT:                                 // var reg rewritten
            USE_BIT(d); DEF_BIT(d);
            break;
        case OP_TABLE_ITER_NEXT_KV: {                            // key and value regs rewritten
            int kv = inst->operands[1];                          // value register (op1)
            USE_BIT(d); DEF_BIT(d);                              // key register (op0)
            USE_BIT(kv); DEF_BIT(kv);
            break;
        }
        case OP_POP_ITER: case OP_POP_TABLE_ITER:                // depth bookkeeping only
            break;
        case OP_CALL_0:                                          // writes d
            DEF_BIT(d);
            break;
        case OP_CALL_1:                                          // arg in b
            USE_BIT(b); DEF_BIT(d);
            break;
        case OP_CALL_2:                                          // args in b, b+1
            USE_BIT(b); USE_BIT(b + 1); DEF_BIT(d);
            break;
        case OP_PUSH_ARG:                                        // pushes d
            USE_BIT(d);
            break;
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:        // writes d, stack args
            DEF_BIT(d);
            break;
        case OP_CALL: case OP_ASYNC_CALL:                        // coroutine calls: args already staged
            DEF_BIT(d);
            break;
        case OP_JUMP:                                            // no operands
        case OP_HALT:
            break;
        default:                                                 // unhandled: assume all live
            *use = ~0ULL;
            break;
    }
#undef USE_BIT
#undef DEF_BIT
}

// computes per-pc LIVE-OUT bitmasks for a basic-tier function body, or NULL
uint64_t* compute_basic_live_out(BytecodeChunk* chunk, int start, int end) {
    int n = end - start;
    if (n <= 0) return NULL;

    uint64_t* live_in  = (uint64_t*)calloc((size_t)n, sizeof(uint64_t));   // dead at exits
    uint64_t* live_out = (uint64_t*)calloc((size_t)n, sizeof(uint64_t));
    uint64_t* use      = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    uint64_t* def      = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    if (!live_in || !live_out || !use || !def) {
        free(live_in); free(live_out); free(use); free(def);
        return NULL;                                              // oom: caller keeps full flushes
    }

    for (int i = 0; i < n; i++)                                   // per-pc use/def once
        basic_use_def_masks(&chunk->code[start + i], &use[i], &def[i]);

    bool changed = true;                                          // iterate to fixpoint
    while (changed) {
        changed = false;
        for (int i = n - 1; i >= 0; i--) {                        // backward order converges fast
            int pc = start + i;
            Instruction* inst = &chunk->code[pc];
            uint64_t out = 0;                                     // union over successors

            int t = branch_target_of(inst);                       // classic branch target
            if (t >= 0) {                                         // includes match jumps (op0)
                if (t >= start && t < end)
                    out |= live_in[t - start];                    // target edge
                if (!op_is_terminator(inst->opcode) && pc + 1 < end)
                    out |= live_in[pc + 1 - start];               // fall-through edge
            } else if (!op_is_terminator(inst->opcode) && pc + 1 < end) {
                out |= live_in[pc + 1 - start];                   // plain fall-through
            }

            // dispatch opcodes: every case target is a successor
            if (inst->opcode == OP_JUMP_TABLE) {
                int idx = inst->operands[2];
                if (idx >= 0 && idx < chunk->const_count &&
                    chunk->constants[idx].type == CONST_JUMP_TABLE) {
                    for (int k = 0; k < chunk->constants[idx].jump_table.count; k++) {
                        int kt = chunk->constants[idx].jump_table.addresses[k];
                        if (kt >= start && kt < end) out |= live_in[kt - start];
                    }
                }
            } else if (inst->opcode == OP_SWITCH_STR || inst->opcode == OP_SWITCH_NUM) {
                int idx = inst->operands[1];
                if (idx >= 0 && idx < chunk->const_count) {
                    Constant* c = &chunk->constants[idx];
                    if (inst->opcode == OP_SWITCH_STR && c->type == CONST_STR_SWITCH) {
                        for (int k = 0; k <= c->str_switch.mask; k++) {
                            int kt = c->str_switch.entries[k].target;
                            if (kt >= start && kt < end) out |= live_in[kt - start];
                        }
                        int dt = c->str_switch.default_pc;        // default arm
                        if (dt >= start && dt < end) out |= live_in[dt - start];
                    } else if (inst->opcode == OP_SWITCH_NUM && c->type == CONST_NUM_SWITCH) {
                        for (int k = 0; k <= c->num_switch.mask; k++) {
                            int kt = c->num_switch.entries[k].target;
                            if (kt >= start && kt < end) out |= live_in[kt - start];
                        }
                        int dt = c->num_switch.default_pc;
                        if (dt >= start && dt < end) out |= live_in[dt - start];
                    }
                }
            }

            if (out != live_out[i]) {                             // state grew
                live_out[i] = out;
                changed = true;
            }
            uint64_t in = use[i] | (live_out[i] & ~def[i]);       // standard liveness transfer
            if (in != live_in[i]) {
                live_in[i] = in;
                changed = true;
            }
        }
    }

    free(live_in);
    free(use);
    free(def);
    return live_out;                                              // caller frees
}

// true when the body contains an opcode whose helper can change vm->iterator_depth or vm->table_iter_depth
bool body_has_loop_opcodes(BytecodeChunk* chunk, int start, int end) {
    for (int pc = start; pc < end; pc++) {
        switch (chunk->code[pc].opcode) {
            case OP_FOR_INIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            case OP_POP_ITER:
            case OP_TABLE_ITER_INIT: case OP_TABLE_ITER_NEXT: case OP_TABLE_ITER_NEXT_KV:
            case OP_POP_TABLE_ITER:
                return true;                                         // pushes / pops iterator frames
            default:
                break;                                               // callee-driven changes restore themselves
        }
    }
    return false;                                                    // depths cannot move in this body
}

// counts helper sites whose lowering needs the vm pointer
int count_vm_sites(BytecodeChunk* chunk, int start, int end, bool basic_mode) {
    int n = 0;
    for (int pc = start; pc < end; pc++) {
        switch (chunk->code[pc].opcode) {
            case OP_LOAD_TABLE: case OP_TABLE_SET: case OP_TABLE_SET_INT:   // vm-arg helpers
            case OP_TABLE_SET_NUM: case OP_TABLE_SET_CONST: case OP_TABLE_SET_KEY_STR:
            case OP_TABLE_APPEND: case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:
            case OP_FOR_INIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            case OP_POP_ITER: case OP_TABLE_ITER_INIT: case OP_TABLE_ITER_NEXT:
            case OP_TABLE_ITER_NEXT_KV: case OP_POP_TABLE_ITER:
            case OP_CALL: case OP_ASYNC_CALL:
            case OP_PUSH_ARG: case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
                n++;                                                 // basic lowering passes the vm
                break;
            case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
                if (basic_mode) n++;                                  // post-call running check
                break;
            default:
                break;
        }
    }
    return n;
}
