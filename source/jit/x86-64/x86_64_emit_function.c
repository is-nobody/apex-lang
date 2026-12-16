// source/jit/x86-64/x86_64_emit_function.c
// Function emitter driver for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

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
static void emit_gpr_pocket_restores(CodeBuf* cb, int pocket_slot_base,
                                     int n_pockets) {
    for (int g = 0; g < n_pockets; g++) {                            // restore saved gprs
        int gpr = x86_gpr_pocket_regs[g];                            // pocket gpr number
        int disp = -8 * (pocket_slot_base + g + 1);                  // matching save slot
        x86_emit_load_r64_rbp(cb, gpr, disp);
    }
}

// returns the branch target of an opcode, or -1 when it is not a branch
static int branch_target_of(Instruction* inst) {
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
            return inst->operands[2];
        default:
            return -1;                                              // not a branch
    }
}

// true when the interpreter's handler decrefs the old destination value before overwriting it
static bool op_needs_pre_decref(Opcode op) {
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
static bool skippable_producer_op(Opcode op) {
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
static bool is_dead_skipped_store(BytecodeChunk* chunk, int pc, int end, Opcode op,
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
static uint64_t* compute_nonref_masks(BytecodeChunk* chunk, int start, int end,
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
static uint64_t* compute_mustref_masks(BytecodeChunk* chunk, int start, int end,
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
    if (st->basic_mode)                                            // basic tier: the exit walk may
        keep |= st->cleanup_keep_mask;                              // still release not-live slots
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
        case OP_PUSH_ARG:                                        // pushes d
            USE_BIT(d);
            break;
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:        // writes d, stack args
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
static uint64_t* compute_pure_live_out(BytecodeChunk* chunk, int start, int end) {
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
        case OP_TABLE_SET: case OP_TABLE_SET_NUM:                 // table + key
            USE_BIT(a); USE_BIT(b); DEF_BIT(d);
            break;
        case OP_TABLE_GET_INT:                                   // table in a, imm index
            USE_BIT(a); DEF_BIT(d);
            break;
        case OP_TABLE_SET_INT: case OP_TABLE_SET_CONST:          // table + value regs
            USE_BIT(a); USE_BIT(b);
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
static uint64_t* compute_basic_live_out(BytecodeChunk* chunk, int start, int end) {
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
static bool body_has_loop_opcodes(BytecodeChunk* chunk, int start, int end) {
    for (int pc = start; pc < end; pc++) {
        switch (chunk->code[pc].opcode) {
            case OP_FOR_INIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            case OP_POP_ITER:
            case OP_TABLE_ITER_INIT: case OP_TABLE_ITER_NEXT: case OP_POP_TABLE_ITER:
                return true;                                         // pushes / pops iterator frames
            default:
                break;                                               // callee-driven changes restore themselves
        }
    }
    return false;                                                    // depths cannot move in this body
}

// counts helper sites whose lowering needs the vm pointer
static int count_vm_sites(BytecodeChunk* chunk, int start, int end, bool basic_mode) {
    int n = 0;
    for (int pc = start; pc < end; pc++) {
        switch (chunk->code[pc].opcode) {
            case OP_LOAD_TABLE: case OP_TABLE_SET: case OP_TABLE_SET_INT:   // vm-arg helpers
            case OP_TABLE_SET_NUM: case OP_TABLE_SET_CONST: case OP_TABLE_SET_KEY_STR:
            case OP_TABLE_APPEND: case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:
            case OP_FOR_INIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
            case OP_POP_ITER: case OP_TABLE_ITER_INIT: case OP_TABLE_ITER_NEXT:
            case OP_POP_TABLE_ITER: case OP_CALL: case OP_ASYNC_CALL:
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

// emit one body instruction through the category dispatcher
static void x86_func_dispatch(X86FuncEmitState* st) {
    switch (st->op) {
        case OP_MOVE:                                                // reg-to-reg copy
        case OP_LOAD_NUM_IMM:                                        // small int literal
        case OP_LOAD_NUM:                                            // full double constant
        case OP_LOAD_BOOL:                                           // boolean literal
        case OP_LOAD_NONE:                                           // none literal
        case OP_LOAD_CONST:                                          // scalar constant incl. string
            if (st->op == OP_MOVE && st->basic_mode) {              // basic tier owns MOVE
                if (x86_slot_proved_nonref(st, st->d) && x86_slot_proved_nonref(st, st->a))
                    x86_func_emit_move_plain(st);                   // both ends non-ref: raw copy
                else
                    x86_func_emit_basic(st);                        // refcount-aware move
                break;
            }
            x86_func_emit_move(st);
            break;

        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:          // binary arithmetic
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:           // immediate arithmetic
        case OP_DIV_IMM: case OP_MOD_IMM: case OP_MOD:               // mod ops
        case OP_NEG: case OP_INC: case OP_DEC:                       // unary / in-place
        case OP_AND: case OP_OR:                                     // logical ops
            x86_func_emit_arith(st);
            break;

        case OP_CMP_EQ: case OP_CMP_EQ_NUM:                          // numeric compares
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT:
        case OP_CMP_LTE: case OP_CMP_GTE:
            x86_func_emit_cmp(st);
            break;

        case OP_JUMP:                                                // unconditional
        case OP_JUMP_IF_FALSE:                                       // falsy test
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:                     // reg-reg compare jumps
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:             // imm-compare jumps
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:              // none-test jumps
            x86_func_emit_jump(st);
            break;

        case OP_JUMP_MATCH_NUM: case OP_JUMP_MATCH_STR:              // match jumps
        case OP_JUMP_MATCH_BOOL: case OP_JUMP_MATCH_NONE:
        case OP_JUMP_TABLE:                                          // dense int dispatch
        case OP_SWITCH_STR: case OP_SWITCH_NUM:                      // perfect-hash dispatch
            x86_func_emit_match(st);
            break;

        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:              // direct calls
        case OP_PUSH_ARG:                                            // push arg onto vm args stack
        case OP_CALL_BUILTIN:                                        // builtin call dispatch
        case OP_ASYNC_CALL_BUILTIN:                                  // async builtin call dispatch
        case OP_RETURN: case OP_RETURN_NUM: case OP_RETURN_BOOL:     // returns
        case OP_RETURN_NUM_IMM: case OP_RETURN_NONE:
            x86_func_emit_call(st);
            break;

        case OP_CONCAT:                                              // string concatenation
        case OP_NEW_TABLE: case OP_LOAD_TABLE:                       // table construction
        case OP_TABLE_GET: case OP_TABLE_GET_CONST:                   // table reads
        case OP_TABLE_GET_INT: case OP_TABLE_GET_NUM:
        case OP_TABLE_GET_KEY_STR:
        case OP_TABLE_SET: case OP_TABLE_SET_CONST:                   // table writes
        case OP_TABLE_SET_INT: case OP_TABLE_SET_NUM:
        case OP_TABLE_SET_KEY_STR: case OP_TABLE_APPEND:
        case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:                    // globals
        case OP_FOR_INIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:    // numeric loops
        case OP_TABLE_ITER_INIT: case OP_TABLE_ITER_NEXT:             // table iteration
        case OP_POP_ITER: case OP_POP_TABLE_ITER:                     // iterator cleanup
        case OP_CALL: case OP_ASYNC_CALL:                             // coroutine-driven calls
            x86_func_emit_basic(st);                                 // standard-opcode helpers
            break;

        default:
            JIT_FATAL("unreachable opcode %d in pure function %d at pc=%d",
                      st->op, st->func_idx, st->pc);
    }
}

// fused CMP_* + JUMP_IF_FALSE: emit an inverted jcc and skip the branch when the comparison dest is dead
static bool try_emit_fused_cmp_jump(X86FuncEmitState* st) {
    if (st->pc + 1 >= st->end) return false;                         // no successor
    if (st->is_target[st->pc + 1 - st->start]) return false;         // pc+1 is a jump target
    if (st->chunk->code[st->pc + 1].opcode != OP_JUMP_IF_FALSE) return false;
    if (st->chunk->code[st->pc + 1].operands[1] != st->d) return false;  // branch not on our dest

    uint8_t fused_jcc = 0;                                           // inverted jcc for "jump on false"
    switch (st->op) {
        case OP_CMP_EQ:  case OP_CMP_EQ_NUM:  fused_jcc = 0x85; break;  // jne
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM: fused_jcc = 0x84; break;  // je
        case OP_CMP_LT:  fused_jcc = 0x83; break;                    // jae
        case OP_CMP_GT:  fused_jcc = 0x86; break;                    // jbe
        case OP_CMP_LTE: fused_jcc = 0x87; break;                    // ja
        case OP_CMP_GTE: fused_jcc = 0x82; break;                    // jb
        default: return false;
    }
    int fuse_target = st->chunk->code[st->pc + 1].operands[0];       // branch target pc
    bool d_dead = fuse_target >= 0 &&
                  !slot_read_before_write(st->chunk, st->pc + 2, st->end, st->d) &&
                  (fuse_target < st->pc + 2 ||
                   !slot_read_before_write(st->chunk, fuse_target, st->end, st->d));
    if (!d_dead) return false;                                       // dest not dead, no fusion

    XmmCache* cache = st->cache;
    CodeBuf* cb = st->cb;

    int xa = x86_cache_load(cache, cb, st->a);                       // load left operand
    if (xa < 0) JIT_FATAL("cache full: fused CMP a=%d (func=%d pc=%d)",
                          st->a, st->func_idx, st->pc);
    int xb = x86_cache_load_excl(cache, cb, st->b, xa, -1);          // load right, avoid xa
    if (xb < 0) JIT_FATAL("cache full: fused CMP b=%d (func=%d pc=%d)",
                          st->b, st->func_idx, st->pc);
    x86_emit_ucomisd_rr(cb, xa, xb);                                 // ucomisd a, b

    if (fuse_target >= st->start && fuse_target < st->end) {         // in-range target
        if (st->needs_flush[fuse_target - st->start])                // multi-pred: flush
            x86_cache_flush(cache, cb);
        else if (st->use_snap[fuse_target - st->start])              // unique forward: snapshot
            x86_cache_snap(&st->jump_snap[fuse_target - st->start], cache);
    } else {
        x86_cache_flush(cache, cb);                                  // out-of-range: safest
    }
    emit_u8(cb, 0x0F); emit_u8(cb, fused_jcc);                       // jcc rel32
    x86_func_jump_fixup(st, cb->len, fuse_target);                   // record placeholder
    emit_i32(cb, 0);                                                 // placeholder

    st->pc++;                                                        // skip the JUMP_IF_FALSE
    if (st->pc + 1 < st->end && st->needs_flush[st->pc + 1 - st->start])
        x86_cache_flush(cache, cb);                                  // fall-through merge flush
    st->did_flush = true;                                            // suppress main merge flush
    return true;
}

// emits native x86-64 code for a single numeric-pure function
bool x86_64_emit_function(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                          int func_idx, void** out_fn) {
    // volatile: these are stored after setjmp and must survive a jit_fatal longjmp
    int* volatile           pred_count  = NULL;                // predecessor counts per label
    uint8_t* volatile       needs_flush = NULL;                // labels needing empty cache
    uint8_t* volatile       use_snap    = NULL;                // labels restoring from snapshot
    JitCacheSnap* volatile  jump_snap   = NULL;                // per-label cache snapshots
    uint64_t* volatile      nonref_masks = NULL;               // per-pc NONREF dataflow bits
    uint64_t* volatile      mustref_masks = NULL;               // per-pc MUSTREF dataflow bits
    uint64_t* volatile      live_masks  = NULL;                // per-pc LIVE-OUT dataflow bits

    jmp_buf local_bail;                                              // local catch frame
    jmp_buf* prev_bail = jit_bail_jmp;                               // previous outer frame
    jit_bail_jmp = &local_bail;
    if (setjmp(local_bail) != 0) {                                   // on jit_fatal: unwind here
        jit_bail_jmp = prev_bail;
        free(pred_count);
        free(needs_flush);
        free(use_snap);
        free(jump_snap);
        free(nonref_masks);
        free(mustref_masks);
        free(live_masks);
        return false;
    }

    // basic tier scan must run after the bail frame exists: helpers below fatal on overflow
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int start = ctx->range_start[func_idx];                          // first bytecode pc
    int end   = ctx->range_end[func_idx];                            // one past the last pc
    int arity = chunk->functions[func_idx].arity;                    // parameter count
    int nregs = chunk->functions[func_idx].max_registers;            // frame slot count
    if (nregs < arity) nregs = arity;                                // params need slots too
    if (nregs < 1) nregs = 1;                                        // at least one slot
    if (nregs > JIT_MAX_SLOTS) return false;                         // cache can't track this

    int range_size = end - start;                                    // number of bytecodes
    if (range_size <= 0) return false;                               // empty body

    // the shared helper/constant pool precedes the first emitted function of the context
    if (ctx->pool_nslots == 0)                                       // first function of this context?
        x86_pool_emit(ctx, cb);                                      // append the pool once

    // tier selection
    bool basic_mode = !ctx->pure[func_idx] && ctx->basic[func_idx];  // standard-opcode tier
    bool needs_cleanup = basic_mode;                                 // walk slots at every exit
    if (!basic_mode) {                                              // pure tier may still hold refs
        for (int pc = start; pc < end; pc++) {
            Opcode op = chunk->code[pc].opcode;
            if (op == OP_CALL_0 || op == OP_CALL_1 || op == OP_CALL_2) {
                int target = chunk->code[pc].operands[1];             // callee index
                if (target >= 0 && target < ctx->func_count &&
                    ctx->return_type[target] == JIT_RET_ANY)
                    needs_cleanup = true;                            // callee may return a mortal ref
                if ((op == OP_CALL_1 || op == OP_CALL_2) &&
                    target >= 0 && target < ctx->func_count &&
                    !ctx->strict_pure[func_idx] && ctx->strict_pure[target])
                    needs_cleanup = true;                            // strict callee: checked slow path bails
            } else if (op == OP_CALL_BUILTIN || op == OP_ASYNC_CALL_BUILTIN) {
                needs_cleanup = true;                                // builtin results may be mortal
            }
        }
    }
    // the walk releases every slot, so it must never observe stale stack data
    bool needs_init = !ctx->strict_pure[func_idx] || needs_cleanup;   // uninit slots must read as none

    // feature prescan feeding the constant-register hoisting below
    bool has_concat = false, has_table_ctor = false;                  // per-function features
    for (int pc = start; pc < end; pc++) {
        Opcode op = chunk->code[pc].opcode;
        if (op == OP_CONCAT) has_concat = true;                       // needs tag mask + str bits
        else if (op == OP_NEW_TABLE || op == OP_LOAD_TABLE) has_table_ctor = true;
    }

    if (cb->len + (size_t)range_size * 320 + 512 + 256 + 1024
        + x86_builtin_site_budget(chunk, start, end) > cb->cap)        // capacity incl. many-arg stub;
        JIT_FATAL("code buffer too small for function %d", func_idx);  // 320/pc covers inline walks

    int32_t func_imms[16];                                           // distinct immediates
    int     func_n_imms = 0;                                         // number collected so far
    bool    func_imm_ok = true;                                      // all fit in the pool?
    bool    pure_tier_fn = !ctx->strict_pure[func_idx] && !basic_mode;// pure tier only below
    int     imm_cap = pure_tier_fn ? 16 : 8;                         // pool rows: pure tier doubles it
    for (int pc = start; pc < end; pc++) {
        Instruction* inst = &chunk->code[pc];                        // current instruction
        int32_t imm;                                                 // immediate operand
        switch (inst->opcode) {
            case OP_LOAD_NUM_IMM:
            case OP_RETURN_NUM_IMM: imm = inst->operands[1]; break;
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
            case OP_DIV_IMM: case OP_MOD_IMM:
            case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
            case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
            case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
                imm = inst->operands[2]; break;
            case OP_INC: case OP_DEC:
                // pure tier: INC/DEC pool 1.0 so the emit can read it as one
                // rip-relative memory operand instead of movabs+movq
                if (!pure_tier_fn) continue;
                imm = 1; break;
            default: continue;
        }
        bool found = false;                                          // already pooled?
        for (int i = 0; i < func_n_imms; i++)
            if (func_imms[i] == imm) { found = true; break; }
        if (found) continue;
        if (func_n_imms >= imm_cap) { func_imm_ok = false; break; } // pool full
        func_imms[func_n_imms++] = imm;
    }
    if (!func_imm_ok) func_n_imms = 0;                               // give up on pooling

    // pure tier: distinct non-integer double constants (OP_LOAD_NUM) get a pooled rip-relative materialization
    double  func_dbls[16];                                           // pooled double constants
    int     func_n_dbls = 0;                                          // distinct doubles so far
    bool    func_dbl_ok = true;                                       // all fit in the pool?
    if (pure_tier_fn) {
        for (int pc = start; pc < end; pc++) {
            Instruction* inst = &chunk->code[pc];                    // current instruction
            if (inst->opcode != OP_LOAD_NUM) continue;              // only numeric loads
            int idx = inst->operands[1];                             // constant pool index
            if (idx < 0 || idx >= chunk->const_count) continue;     // out of range
            if (chunk->constants[idx].type != CONST_NUMBER) continue;
            double v = chunk->constants[idx].number_value;           // constant value
            uint64_t bits; memcpy(&bits, &v, 8);                    // bit pattern key
            bool found = false;                                      // already pooled?
            for (int i = 0; i < func_n_dbls; i++) {
                uint64_t b2; memcpy(&b2, &func_dbls[i], 8);
                if (b2 == bits) { found = true; break; }
            }
            if (found) continue;
            if (func_n_dbls >= 16) { func_dbl_ok = false; break; } // pool full
            func_dbls[func_n_dbls++] = v;
        }
    }
    if (!func_dbl_ok) func_n_dbls = 0;                               // give up on pooling

    // basic tier: distinct raw-bits literals (LOAD_NUM/LOAD_CONST/LOAD_BOOL/LOAD_NONE)
    // get a pooled rip-relative movsd instead of a movabs rax + movq xmm pair
    uint64_t func_raws[16];                                          // pooled raw qwords
    int      func_n_raws = 0;                                        // distinct raws so far
    if (basic_mode) {
        for (int pc = start; pc < end; pc++) {
            Instruction* inst = &chunk->code[pc];                    // current instruction
            uint64_t bits;                                           // literal bit pattern
            switch (inst->opcode) {
                case OP_LOAD_NUM: {                                  // full double constant
                    int idx = inst->operands[1];                      // constant pool index
                    if (idx < 0 || idx >= chunk->const_count) continue;
                    if (chunk->constants[idx].type != CONST_NUMBER) continue;
                    double v = chunk->constants[idx].number_value;   // constant value
                    memcpy(&bits, &v, 8);                             // bit pattern key
                    break;
                }
                case OP_LOAD_BOOL:                                   // boolean literal
                    bits = X86_BOOL_BITS | (inst->operands[1] ? 1ULL : 0ULL);
                    break;
                case OP_LOAD_NONE:                                   // none literal
                    bits = X86_NONE_BITS;
                    break;
                case OP_LOAD_CONST: {                                // scalar constant
                    int idx = inst->operands[1];                      // constant pool index
                    if (idx < 0 || idx >= chunk->const_count) continue;
                    Constant* c = &chunk->constants[idx];            // fetch constant entry
                    switch (c->type) {
                        case CONST_NUMBER: {                          // numeric constant
                            double v = c->number_value;
                            memcpy(&bits, &v, 8);
                            break;
                        }
                        case CONST_BOOL:                              // bool constant
                            bits = X86_BOOL_BITS | (c->bool_value ? 1ULL : 0ULL);
                            break;
                        case CONST_NONE:                              // none constant
                            bits = X86_NONE_BITS;
                            break;
                        case CONST_STRING:                            // interned string pointer
                            bits = MAKE_STRING((StringObject*)c->cached_str);
                            break;
                        default:
                            continue;                                 // function refs stay movabs
                    }
                    break;
                }
                default:
                    continue;                                         // not a literal load
            }
            bool found = false;                                      // already pooled?
            for (int i = 0; i < func_n_raws; i++)
                if (func_raws[i] == bits) { found = true; break; }
            if (found) continue;
            if (func_n_raws >= 16) break;                            // pool full: rest stay movabs
            func_raws[func_n_raws++] = bits;
        }
    }

    int slot_pocket_gpr[JIT_MAX_SLOTS];                              // slot -> pocket gpr index, or -1
    int slot_to_pocket[X86_N_GPR_POCKETS];                           // pocket gpr index -> slot, or -1
    int n_pockets = 0;                                               // number of assigned pockets
    for (int s = 0; s < nregs; s++) slot_pocket_gpr[s] = -1;         // no pockets assigned
    for (int g = 0; g < X86_N_GPR_POCKETS; g++) slot_to_pocket[g] = -1;

    bool* is_target    = ctx->scratch_is_target;                     // shared jump-target marks
    int32_t* label_off = ctx->scratch_label_off;                     // shared label offset array
    JumpFixup* fixups  = ctx->scratch_fixups;                        // shared jump fixup array
    if (!is_target || !label_off || !fixups)                         // scratch arrays must exist
        JIT_FATAL("scratch arrays missing for function %d", func_idx);

    memset(is_target, 0, range_size * sizeof(bool));                 // clear jump-target marks

    pred_count  = (int*)         calloc(range_size, sizeof(int));    // per-label predecessor count
    needs_flush = (uint8_t*)     calloc(range_size, 1);              // per-label flush flag
    use_snap    = (uint8_t*)     calloc(range_size, 1);              // per-label snapshot flag
    jump_snap   = (JitCacheSnap*)calloc(range_size, sizeof(JitCacheSnap));  // per-label snapshots
    if (!pred_count || !needs_flush || !use_snap || !jump_snap)
        JIT_FATAL("scratch allocation failed for function %d", func_idx);

    for (int pc = start; pc < end; pc++) {                           // collect jump targets
        int t = branch_target_of(&chunk->code[pc]);                   // target per opcode shape
        if (t >= start && t < end) is_target[t - start] = true;      // mark as merge point
    }

    for (int pc = start + 1; pc < end; pc++) {                       // fall-through predecessors
        if (op_is_terminator(chunk->code[pc - 1].opcode)) continue;
        pred_count[pc - start]++;
    }
    for (int pc = start; pc < end; pc++) {                           // add jump predecessors
        int t = branch_target_of(&chunk->code[pc]);                   // target per opcode shape
        if (t < start || t >= end) continue;                         // out of range
        is_target[t - start] = true;                                 // mark as merge point
        pred_count[t - start]++;
    }

    for (int i = 0; i < range_size; i++) {                           // classify labels
        if (!is_target[i]) continue;                                 // pc is not a label
        int tgt = start + i;                                         // absolute target pc
        if (has_backward_jump(chunk, start, end, tgt) || pred_count[i] > 1)
            needs_flush[i] = 1;                                      // multi-pred / backward: flush
        else
            use_snap[i] = 1;                                         // unique forward jump: snapshot
    }

    for (int i = 0; i <= range_size; i++) label_off[i] = -1;         // incl. pc==end sentinel

    bool func_has_backward_jump = false;                             // dead-store elim gate
    for (int pc = start; pc < end; pc++) {
        Opcode op = chunk->code[pc].opcode;
        if (op == OP_JUMP ||
            (op >= OP_JUMP_IF_FALSE && op <= OP_JUMP_IF_GTE) ||
            (op >= OP_JUMP_IF_EQ_IMM && op <= OP_JUMP_IF_GTE_IMM) ||
            op == OP_JUMP_MATCH_NUM || op == OP_JUMP_MATCH_STR ||
            op == OP_JUMP_MATCH_BOOL || op == OP_JUMP_MATCH_NONE ||
            op == OP_FOR_NEXT_LOOP ||                                 // loop back edges
            op == OP_TABLE_ITER_NEXT) {                               // iter exit branches
            func_has_backward_jump = true; break;
        }
    }

    size_t mark = cb->len;                                           // rollback point

    // basic-tier NONREF + MUSTREF slot dataflows
    if (basic_mode && nregs <= 64) {
        nonref_masks = compute_nonref_masks(chunk, start, end, arity, nregs,
                                           func_has_backward_jump);
        mustref_masks = compute_mustref_masks(chunk, start, end,
                                              func_has_backward_jump);
    }

    // pure-tier LIVE-OUT dataflow: cfg-accurate liveness lets merge flushes
    if (pure_tier_fn && nregs <= 64 && range_size <= 4096)
        live_masks = compute_pure_live_out(chunk, start, end);

    // basic-tier LIVE-OUT dataflow: dead sources enable ownership-transfer moves
    if (basic_mode && nregs <= 64 && range_size <= 4096 && !live_masks)
        live_masks = compute_basic_live_out(chunk, start, end);

    // slots that may still hold a refcounted value at any return site
    uint64_t exit_ref_mask = 0;                                      // 0 without dataflow
    uint64_t exit_must_mask = 0;                                     // AND over return sites
    uint64_t walk_ref_mask = 0;                                     // union over every pc
    if (nonref_masks) {
        bool any_ret = false;                                       // saw a return site yet?
        for (int pc = start; pc < end; pc++) {
            Opcode op = chunk->code[pc].opcode;
            if (op != OP_RETURN && op != OP_RETURN_NUM && op != OP_RETURN_BOOL &&
                op != OP_RETURN_NUM_IMM && op != OP_RETURN_NONE)
                continue;                                             // not an exit site
            exit_ref_mask |= ~nonref_masks[pc - start];               // union of maybe-ref slots
            if (mustref_masks)                                        // intersect must-ref proofs
                exit_must_mask = any_ret ? (exit_must_mask & mustref_masks[pc - start])
                                         : mustref_masks[pc - start];
            any_ret = true;
        }
        for (int pc = start; pc < end; pc++)                          // bail-outs land anywhere
            walk_ref_mask |= ~nonref_masks[pc - start];               // union of maybe-ref states
        uint64_t slot_mask = (nregs >= 64) ? ~0ULL : ((1ULL << nregs) - 1ULL);
        exit_ref_mask &= slot_mask;                                   // walk range
        exit_must_mask &= slot_mask;                                   // must ⊆ ref range
        walk_ref_mask &= slot_mask;                                   // walk range
    }

    // slots whose returned reference transfers to the caller
    uint64_t ret_transfer_mask = 0;                                  // slots transferring to caller
    if (nonref_masks && needs_cleanup) {
        int ret_sites = 0;                                           // return sites seen
        int pass_slot = -1;                                          // the slot they all pass
        bool ret_uniform = true;                                     // one slot everywhere?
        for (int pc = start; pc < end; pc++) {
            Opcode op = chunk->code[pc].opcode;
            if (op != OP_RETURN && op != OP_RETURN_NUM && op != OP_RETURN_BOOL &&
                op != OP_RETURN_NUM_IMM && op != OP_RETURN_NONE)
                continue;                                            // not a return site
            ret_sites++;
            if (op != OP_RETURN) { ret_uniform = false; break; }     // only the pass-through form
            int slot = chunk->code[pc].operands[0];                  // slot passed at this site
            if (pass_slot < 0) pass_slot = slot;                     // first site fixes it
            else if (pass_slot != slot) { ret_uniform = false; break; }
        }
        if (ret_uniform && ret_sites > 0 && pass_slot >= 0 &&
            pass_slot < nregs && pass_slot < 64 &&
            ((exit_ref_mask >> pass_slot) & 1ULL))                   // a release exists to drop
            ret_transfer_mask |= 1ULL << pass_slot;                  // transfer instead of pair
    }

    XmmCache cache_local;
    XmmCache* cache = &cache_local;
    x86_cache_clear(cache);                                          // start empty

    int pocket_slot_base = nregs;                                    // first slot for gpr saves
    int extra_slots = 0;                                             // basic-tier scratch slots
    int ret_slot = -1, pair_slot = -1;                               // cleanup staging slots
    int vm_slot = -1;                                                // hoisted ctx->vm frame slot
    int iter_depth_slot = -1, titer_depth_slot = -1;                 // iterator depth saves
    if (basic_mode || needs_cleanup) {                               // tier needs the scratch area
        ret_slot        = pocket_slot_base + n_pockets + extra_slots++;
        pair_slot       = pocket_slot_base + n_pockets + extra_slots++;  // pair[1] (val), higher addr
        extra_slots++;                                               // pair[0] (num) at pair_slot+1
        if (body_has_loop_opcodes(chunk, start, end)) {              // only loop ops move the depths
            iter_depth_slot = pocket_slot_base + n_pockets + extra_slots++;
            titer_depth_slot = pocket_slot_base + n_pockets + extra_slots++;
        }
        if (count_vm_sites(chunk, start, end, basic_mode) >= 3)      // hoist pays for its entry cost
            vm_slot = pocket_slot_base + n_pockets + extra_slots++;  // one load instead of per-site
    }

    // callee-saved constant registers
    int const_save_base = -1;                                        // first const-reg save slot
    int const_regs[4];                                                // hoisted register numbers
    int const_pool[4];                                                // pool slot feeding each reg
    int n_const_regs = 0;                                             // count actually hoisted
    bool rbx_hoisted = false;                                        // qnan mask hoisted into rbx?
    if (needs_cleanup) {                                             // tag tests exist in this body
        // pure tier: the tag mask feeds only the eq ladder, the return
        // incref test and the rare NaN guard slow paths
        bool hoist_mask = true;                                       // default: keep rbx live
        if (pure_tier_fn) {
            int mask_uses = 0;                                       // per-call mask sites
            for (int pc = start; pc < end; pc++) {
                Opcode op = chunk->code[pc].opcode;
                if (op == OP_CMP_EQ || op == OP_CMP_NEQ ||            // eq ladder
                    op == OP_CMP_EQ_NUM || op == OP_CMP_NEQ_NUM)
                    mask_uses++;
                else if (op == OP_RETURN)                              // incref test
                    mask_uses++;
            }
            hoist_mask = mask_uses >= 3;                              // pays for its cost
        }
        if (hoist_mask) {
            const_regs[n_const_regs] = X86_RBX;                       // qnan tag mask, always live
            const_pool[n_const_regs++] = X86_POOL_QNAN_MASK;
            rbx_hoisted = true;                                     // mask lives in rbx
        }
        if (has_concat) {                                            // concat inline pair
            const_regs[n_const_regs] = X86_R12;                       // full tag mask
            const_pool[n_const_regs++] = X86_POOL_TAG_MASK;
            const_regs[n_const_regs] = X86_R13;                       // string tag bits
            const_pool[n_const_regs++] = X86_POOL_STR_BITS;
        }
        if (has_table_ctor) {                                        // table ctor re-tag
            const_regs[n_const_regs] = X86_R14;                       // table tag bits
            const_pool[n_const_regs++] = X86_POOL_TABLE_BITS;
        }
        const_save_base = pocket_slot_base + n_pockets + extra_slots; // after other scratch
        extra_slots += n_const_regs;                                 // one save slot per reg
    }
    int base_frame  = align16(8 * (nregs + n_pockets + extra_slots)); // incl. saves and scratch
    int frame_size  = base_frame + abi->frame_extra;                 // plus abi extras

    emit_prologue(cb, abi, frame_size, base_frame);                  // push rbp; mov rbp, rsp; sub rsp

    for (int g = 0; g < n_pockets; g++) {                            // save callee-saved gprs
        int gpr = x86_gpr_pocket_regs[g];                            // gpr to save
        int disp = -8 * (pocket_slot_base + g + 1);                  // matching stack slot
        x86_emit_store_r64_rbp(cb, gpr, disp);
    }

    for (int i = 0; i < n_const_regs; i++)                           // save caller's const regs
        x86_emit_store_r64_rbp(cb, const_regs[i],
                                x86_slot_disp(const_save_base + i));
    for (int i = 0; i < n_const_regs; i++)                           // load each constant once:
        x86_pool_load_const(cb, ctx, const_regs[i], const_pool[i]);   // live across all calls

    if (needs_init) {                                                // unassigned slots read as none
        // fill the walk-reachable frame slots with NONE
        int lo = arity;                                              // first unassigned slot
        int hi = nregs;                                              // one past the last
        if (basic_mode && nonref_masks) {
            int wh = walk_ref_mask ? 63 - __builtin_clzll(walk_ref_mask) : -1;
            if (wh + 1 < hi) hi = wh + 1;                            // above the walk: dead
        }
        uint64_t sparse_mask = 0;                                    // exact set when sparse
        bool sparse = false;
        if (basic_mode && nonref_masks) {                            // init exactly the walk bits:
            sparse_mask = walk_ref_mask & ~((arity >= 64) ? ~0ULL : ((1ULL << arity) - 1ULL));
            sparse = sparse_mask && hi - lo >= 2
                   && (int)__builtin_popcountll(sparse_mask) * 2 < (hi - lo);
        } else if (pure_tier_fn && nregs <= 64 && !needs_cleanup) {
            // pure tier without any cleanup-relevant body
            for (int s = arity; s < nregs; s++)
                if (slot_read_before_write(chunk, start, end, s))
                    sparse_mask |= 1ULL << s;
            sparse = true;                                          // exact set (may be empty)
        }
        if (sparse) {
            if (sparse_mask != 0) {
                x86_pool_load_const(cb, ctx, X86_RAX, X86_POOL_NONE_BITS);  // rax = none bits
                x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                   // xmm15 = none bits
                while (sparse_mask) {                                     // pair adjacent set bits
                    int s = __builtin_ctzll(sparse_mask);                 // lowest remaining slot
                    if ((sparse_mask >> (s + 1)) & 1ULL) {                // neighbour also in the set:
                        // movups [rbp+disp32], xmm15 — both qwords in one store
                        emit_u8(cb, 0x44); emit_u8(cb, 0x0F); emit_u8(cb, 0x11);
                        emit_u8(cb, 0x85 | ((XMM_SCRATCH & 7) << 3));     // modrm: xmm15, [rbp+disp32]
                        emit_i32(cb, x86_slot_disp(s + 1));               // base of the pair
                        sparse_mask &= ~((3ULL << s));                    // pair consumed
                        continue;                                          // (s+1 may be 64: shifted out)
                    }
                    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(s)); // frame[s] = none (single)
                    sparse_mask &= sparse_mask - 1;                        // bit consumed
                }
            }
        } else if (lo < hi) {
        x86_pool_load_const(cb, ctx, X86_RAX, X86_POOL_NONE_BITS);   // rax = none bits [rip+pool]
        if (hi - lo >= 2) {                                          // pair the leading slots
            x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                   // xmm15 = none bits
            while (hi - lo >= 2) {                                   // two qwords per store
                // movups [rbp+disp32], xmm15
                emit_u8(cb, 0x44); emit_u8(cb, 0x0F); emit_u8(cb, 0x11);   // movups m128, xmm15
                emit_u8(cb, 0x85 | ((XMM_SCRATCH & 7) << 3));       // modrm: xmm15, [rbp+disp32]
                emit_i32(cb, x86_slot_disp(lo) - 8);                 // base of the pair
                lo += 2;                                            // pair consumed
            }
        }
        for (int s = lo; s < hi; s++)                                // odd tail, if any
            x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(s));   // frame[s] = none
        }
    }

    if (vm_slot >= 0) {                                              // hoist the vm pointer once
        x86_pool_load_vm(cb, ctx, X86_RAX);                          // rax = &ctx->vm; rax = vm
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(vm_slot)); // frame[vm_slot] = vm
    }

    if (iter_depth_slot >= 0) {                                      // snapshot iterator depths
        x86_pool_load_vm(cb, ctx, X86_RAX);                          // rax = [rip+pool]; rax = vm
        x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                  // rcx = vm, loaded once
        emit_u8(cb, 0x8B); emit_u8(cb, 0x81);                        // mov eax, [rcx+disp32]
        emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));          // load iterator_depth
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(iter_depth_slot));
        emit_u8(cb, 0x8B); emit_u8(cb, 0x81);                        // mov eax, [rcx+disp32]
        emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));        // load table_iter_depth
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(titer_depth_slot));
    }

    int cached_args = arity < XMM_CACHE_REGS ? arity : XMM_CACHE_REGS;  // args fitting in cache
    if (needs_flush[0])                                             // entry label is a back-edge
        cached_args = 0;                                            // target (self tail call): its
    for (int i = 0; i < cached_args; i++)                            // code must load args from the
        x86_cache_put(cache, i, i);                                  // frame, so keep them in memory
    for (int i = cached_args; i < arity; i++)                        // instead of the arg registers
        x86_emit_movsd_store(cb, i, x86_slot_disp(i));               // xmm<i> -> slot i

    X86FuncEmitState st;                                             // one state for the whole fn
    memset(&st, 0, sizeof(st));
    st.abi = abi;  st.ctx = ctx;  st.cb = cb;  st.chunk = chunk;
    st.func_idx = func_idx;  st.start = start;  st.end = end;
    st.arity = arity;  st.nregs = nregs;  st.range_size = range_size;  st.mark = mark;
    st.is_pure = ctx->strict_pure[func_idx];                         // pick optimized vs checked emit path
    st.basic_mode = basic_mode;                                      // standard-opcode tier
    st.needs_cleanup = needs_cleanup;                                // walk slots at exits
    st.ret_slot = ret_slot;  st.pair_slot = pair_slot;               // scratch slot indices
    st.vm_slot = vm_slot;                                             // hoisted vm slot, or -1
    st.iter_depth_slot = iter_depth_slot;  st.titer_depth_slot = titer_depth_slot;
    st.n_bail_fixups = 0;                                            // no bail-outs yet
    st.bail_fixup_at = ctx->scratch_bail;                            // shared, one entry per pc
    st.n_ret_fixups = 0;                                            // no cleanup jumps yet
    st.ret_fixup_at = ctx->scratch_ret;                              // shared, one entry per pc
    st.is_target = is_target;  st.label_off = label_off;
    st.fixups = fixups;  st.fixup_count = 0;
    st.needs_flush = needs_flush;  st.use_snap = use_snap;  st.jump_snap = jump_snap;
    st.func_n_imms = func_n_imms;
    memcpy(st.func_imms, func_imms, sizeof(st.func_imms));
    st.func_n_dbls = func_n_dbls;                                   // pooled double constants
    memcpy(st.func_dbls, func_dbls, sizeof(st.func_dbls));
    st.func_n_raws = func_n_raws;                                   // pooled raw qwords
    memcpy(st.func_raws, func_raws, sizeof(st.func_raws));
    st.rip_fixup_count = 0;  st.tab_fixup_count = 0;  st.guard_pend_n = 0;
    st.cache = cache;
    st.slot_pocket_gpr = slot_pocket_gpr;  st.slot_to_pocket = slot_to_pocket;
    st.n_pockets = n_pockets;
    st.pocket_slot_base = pocket_slot_base;  st.base_frame = base_frame;
    st.func_has_backward_jump = func_has_backward_jump;
    st.nonref_masks = nonref_masks;                                   // per-pc NONREF proofs
    st.mustref_masks = mustref_masks;                                // per-pc MUSTREF proofs
    st.live_out_masks = live_masks;                                  // per-pc LIVE-OUT (pure tier)
    st.cleanup_keep_mask = walk_ref_mask | exit_ref_mask;            // slots the exit walk reads
    st.ret_transfer_mask = ret_transfer_mask;                         // returned refs transferring to caller
    st.mask_reg = rbx_hoisted ? X86_RBX : -1;                       // qnan mask home
    st.tagmask_reg = (has_concat && needs_cleanup) ? X86_R12 : -1;  // concat tag mask
    st.strtag_reg = (has_concat && needs_cleanup) ? X86_R13 : -1;    // string tag bits
    st.tabletag_reg = (has_table_ctor && needs_cleanup) ? X86_R14 : -1; // table tag bits
    st.const_save_base = const_save_base;  st.n_const_regs = n_const_regs;
    st.func_addr_count = 0;                                          // no pooled call literals yet

    for (int pc = start; pc < end; pc++) {                           // emit every bytecode
        label_off[pc - start] = (int32_t)cb->len;                    // record label address

        if (use_snap[pc - start])                                    // unique forward-jump label
            x86_cache_restore(cache, &jump_snap[pc - start]);        // restore snapshotted state

        Instruction* inst = &chunk->code[pc];                        // current instruction
        st.pc = pc;
        st.inst = inst;
        st.d = inst->operands[0];                                    // destination operand
        st.a = inst->operands[1];                                    // first source operand
        st.b = inst->operands[2];                                    // second source operand
        st.op = inst->opcode;                                        // opcode shorthand
        st.did_flush = false;                                        // no flush yet this step
        st.prefer_xmm0 = false;                                      // default: no xmm0 hint

        // dead-store elimination: pure tier uses the cfg-accurate liveness masks
        bool dead_store = false;
        if (live_masks)                                             // pure tier: liveness fixpoint
            dead_store = skippable_producer_op(st.op) && st.d >= 0 && st.d < 64 &&
                         !x86_slot_live_after(&st, pc, st.d);
        else
            dead_store = is_dead_skipped_store(chunk, pc, end, st.op, st.d,
                                              func_has_backward_jump);
        if (dead_store) {
            int xi = cache->slot_reg[st.d];                          // cached register?
            if (xi >= 0) {                                           // invalidate without spill
                cache->reg_slot[xi] = -1;
                cache->slot_reg[st.d]  = -1;
                cache->slot_dirty[st.d] = false;
            }
            continue;                                                // skip dead instruction
        }

        if (pc + 1 < end) {                                          // prefer xmm0 for next RETURN?
            Instruction* nx = &chunk->code[pc + 1];
            if ((nx->opcode == OP_RETURN || nx->opcode == OP_RETURN_NUM ||
                 nx->opcode == OP_RETURN_BOOL) &&
                nx->operands[0] == st.d) {
                st.prefer_xmm0 = true;                               // next op returns our dest
            }
        }

        if (st.is_pure &&                                            // only fused in strict-pure bodies
            (st.op == OP_CMP_EQ || st.op == OP_CMP_EQ_NUM ||         // try cmp+jump fusion
             st.op == OP_CMP_NEQ || st.op == OP_CMP_NEQ_NUM ||
             st.op == OP_CMP_LT || st.op == OP_CMP_GT ||
             st.op == OP_CMP_LTE || st.op == OP_CMP_GTE) &&
            try_emit_fused_cmp_jump(&st)) {
            pc = st.pc;                                              // fusion advanced pc
            continue;
        }

        if (st.basic_mode && op_needs_pre_decref(st.op) &&            // interpreter decrefs
            !x86_slot_proved_nonref(&st, st.d))                           // unless provably no-op
            x86_func_emit_pre_decref(&st);                           // old dest before storing

        x86_func_dispatch(&st);                                      // fan out to category handler

        if (!st.did_flush && pc + 1 < end && needs_flush[pc + 1 - start])
            x86_func_flush_live(&st);                                // merge-point flush
    }

    label_off[range_size] = (int32_t)cb->len;                        // pc==end target (fall through)

    if (needs_cleanup) {                                             // shared cleanup epilogue
        // bail / fallthrough stub: stage 0.0, then run the full walk
        size_t bail_stub = cb->len;                                  // bail-outs land here
        emit_u8(cb, 0x31); emit_u8(cb, 0xC0);                        // xor eax, eax (0.0 bits)
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(ret_slot)); // ret_slot = 0.0
        emit_u8(cb, 0xE9);                                           // jmp full_cleanup
        size_t bail_jmp_patch = cb->len;                             // forward jump placeholder
        emit_i32(cb, 0);
        size_t ret_jmp_patch = 0;                                    // ret-path jump, 0 = none

        // return path: release only the slots the dataflow could not prove plain
        size_t ret_cleanup = cb->len;                                // returns may land here
        if (exit_ref_mask != 0) {
            int m = x86_func_mask_reg(&st);                          // rbx (or r11 once)
            // slots PROVEN tagged at every return site
            for (int s = 0; s < nregs && s < 64; s++) {
                if (!((exit_must_mask >> s) & 1ULL)) continue;         // not proven tagged
                if ((ret_transfer_mask >> s) & 1ULL) continue;         // ref moved to the caller
                x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(s));  // arg0 = value
                x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);  // unconditional
            }
            // unknown slots: the runtime tag test still guards the rare call
            for (int s = 0; s < nregs && s < 64; s++) {
                if (!(((exit_ref_mask & ~exit_must_mask) >> s) & 1ULL)) continue;
                if ((ret_transfer_mask >> s) & 1ULL) continue;         // ref moved to the caller
                x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(s));  // arg0 = value (single load:
                x86_emit_mov_r64_r64(cb, X86_RAX, X86_RDI);             // rax = copy for the
                x86_emit_and_r64(cb, X86_RAX, m);                     // destructive and/cmp pair)
                x86_emit_cmp_r64(cb, X86_RAX, m);                     // (v & qnan) == qnan?
                emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                 // jne .skip (untagged)
                size_t skip_patch = cb->len;                           // rare release path
                emit_i32(cb, 0);
                x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);  // rdi already staged
                int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
                memcpy(cb->buf + skip_patch, &skip_rel, 4);            // patch skip jump
            }
            emit_u8(cb, 0xE9);                                       // jmp common_tail
            ret_jmp_patch = cb->len;
            emit_i32(cb, 0);
        }

        // full walk: every slot that can hold a ref anywhere
        int walk_hi = walk_ref_mask ? 63 - __builtin_clzll(walk_ref_mask) : -1;
        size_t full_cleanup = cb->len;                               // bail-outs reach here
        size_t common_tail;                                           // set below
        if (walk_hi >= 0) {                                          // anything to walk at all?
            // walk every reachable frame slot and release mortal references
            x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(pair_slot));  // save r12
            emit_u8(cb, 0x49); emit_u8(cb, 0x83); emit_u8(cb, 0xCC);   // or r12, -1 (rex.w:
            emit_u8(cb, 0xFF);                                       // imm8 sign-extends to 64 bits)
            int m = x86_func_mask_reg(&st);                          // rbx (or r11 once)
            size_t walk_top = cb->len;                               // walk loop head
            if (walk_hi + 1 <= 126) {                                // imm8 form is 3 bytes shorter
                emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xFC); // cmp r12d, -(walk_hi+1)
                emit_u8(cb, (uint8_t)-(walk_hi + 1));                 // imm8 sentinel
            } else {
                emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xFC); // cmp r12d, -(walk_hi+1)
                emit_i32(cb, -(walk_hi + 1));                         // imm32 sentinel
            }
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                    // je walk_done
            size_t walk_done_patch = cb->len;
            emit_i32(cb, 0);
            emit_u8(cb, 0x4A); emit_u8(cb, 0x8B); emit_u8(cb, 0x7C);   // mov rdi, [rbp + r12*8 + 0]
            emit_u8(cb, 0xE5); emit_u8(cb, 0x00);                     // sib: scale 8, index r12, base rbp
            emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xFE);   // mov rsi, rdi (single staging:
            x86_emit_and_r64(cb, X86_RSI, m);                        // rsi = v & mask, rdi kept
            x86_emit_cmp_r64(cb, X86_RSI, m);                         // (v & qnan) == qnan?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                    // jne skip (untagged)
            size_t walk_skip_patch = cb->len;
            emit_i32(cb, 0);
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);  // rdi already staged
            int32_t skip_rel = (int32_t)cb->len - (int32_t)(walk_skip_patch + 4);
            memcpy(cb->buf + walk_skip_patch, &skip_rel, 4);           // patch skip jump
            emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xCC);   // dec r12 (rex.w keeps sign)
            emit_u8(cb, 0xE9);                                       // jmp walk_top
            emit_i32(cb, (int32_t)walk_top - (int32_t)(cb->len + 4)); // back edge rel32
            int32_t done_rel = (int32_t)cb->len - (int32_t)(walk_done_patch + 4);
            memcpy(cb->buf + walk_done_patch, &done_rel, 4);           // patch done jump
            x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(pair_slot));  // restore r12
        }

        // common tail: iterator depth restore, return staging, epilogue
        common_tail = cb->len;                                       // both paths converge here
        if (iter_depth_slot >= 0) {                                  // restore iterator depths
            if (vm_slot >= 0)                                        // vm hoisted in the frame?
                x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(vm_slot)); // rax = vm
            else
                x86_pool_load_vm(cb, ctx, X86_RAX);                   // rax = [rip+pool]; rax = [rax]
            x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(iter_depth_slot));   // saved depth
            emit_u8(cb, 0x89); emit_u8(cb, 0x88);                    // mov [rax+disp32], ecx
            emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));     // store iterator_depth
            x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(titer_depth_slot));  // saved depth
            emit_u8(cb, 0x89); emit_u8(cb, 0x88);                    // mov [rax+disp32], ecx
            emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));   // store table_iter_depth
        }
        x86_emit_movq_xmem_rbp(cb, 0, x86_slot_disp(ret_slot));     // xmm0 = staged return value
        emit_gpr_pocket_restores(cb, pocket_slot_base, n_pockets);   // restore pockets before leaving
        for (int i = 0; i < n_const_regs; i++)                       // restore hoisted const regs
            x86_emit_load_r64_rbp(cb, const_regs[i],
                                  x86_slot_disp(const_save_base + i));
        emit_leave_ret(cb, abi, base_frame);                         // leave; ret

        // patch the stub's forward jump and every recorded bail-out / return
        int32_t stub_rel = (int32_t)full_cleanup - (int32_t)(bail_jmp_patch + 4);
        memcpy(cb->buf + bail_jmp_patch, &stub_rel, 4);              // stub jumps into the walk
        if (exit_ref_mask != 0) {                                    // unrolled path joins the tail
            int32_t ret_tail_rel = (int32_t)common_tail -
                                   (int32_t)(ret_jmp_patch + 4);
            memcpy(cb->buf + ret_jmp_patch, &ret_tail_rel, 4);       // patch ret-path jump
        }
        size_t ret_target =                                           // where returns land
            (nonref_masks && exit_ref_mask != 0) ? ret_cleanup :     // unrolled release checks
            (nonref_masks ? common_tail : full_cleanup);              // none: skip the walk
        for (int i = 0; i < st.n_bail_fixups; i++) {                 // point every bail-out at the stub
            int32_t rel = (int32_t)bail_stub - (int32_t)(st.bail_fixup_at[i] + 4);
            memcpy(cb->buf + st.bail_fixup_at[i], &rel, 4);          // je -> zero-return stub
        }
        for (int i = 0; i < st.n_ret_fixups; i++) {                  // returns jump to their cleanup
            int32_t rel = (int32_t)ret_target - (int32_t)(st.ret_fixup_at[i] + 4);
            memcpy(cb->buf + st.ret_fixup_at[i], &rel, 4);           // jmp -> cleanup target
        }
    } else {
        emit_gpr_pocket_restores(cb, pocket_slot_base, n_pockets);   // restore pockets before leaving
        for (int i = 0; i < n_const_regs; i++)                       // restore hoisted const regs
            x86_emit_load_r64_rbp(cb, const_regs[i],
                                  x86_slot_disp(const_save_base + i));
        emit_return_zero(abi, cb, base_frame);                       // safety fallthrough
    }

    x86_func_flush_guard_blocks(&st);                                // emit deferred guard blocks

    size_t pool_off = cb->len;                                       // constant pool starts here
    for (int i = 0; i < func_n_imms; i++) {                          // append double constants
        double dv = (double)func_imms[i];
        uint64_t bits; memcpy(&bits, &dv, 8);
        emit_u64(cb, bits);
    }
    for (int i = 0; i < st.func_addr_count; i++)                     // append call-site literals
        emit_u64(cb, st.func_addr_literal[i]);                       // &ctx->func_table[idx]
    for (int i = 0; i < func_n_dbls; i++) {                          // append pooled doubles
        uint64_t bits; memcpy(&bits, &func_dbls[i], 8);
        emit_u64(cb, bits);
    }
    for (int i = 0; i < func_n_raws; i++)                            // append pooled raw qwords
        emit_u64(cb, func_raws[i]);
    for (int i = 0; i < st.rip_fixup_count; i++) {                   // patch rip-relative disp32s
        size_t patch_at = st.rip_fixup_at[i];
        size_t imm_at;                                              // pool row to target
        if (st.rip_fixup_dbl[i])                                    // pooled double constant:
            imm_at = pool_off + 8 * (size_t)(func_n_imms
                        + st.func_addr_count + st.rip_fixup_imm[i]);
        else if (st.rip_fixup_raw[i])                                // pooled raw qword constant:
            imm_at = pool_off + 8 * (size_t)(func_n_imms
                        + st.func_addr_count + func_n_dbls + st.rip_fixup_imm[i]);
        else                                                        // int32-immediate row
            imm_at = pool_off + 8 * (size_t)st.rip_fixup_imm[i];
        int32_t rel = (int32_t)imm_at - (int32_t)(patch_at + 4);
        memcpy(cb->buf + patch_at, &rel, 4);
    }

    for (int i = 0; i < st.fixup_count; i++) {                       // patch every pending jump
        JumpFixup* fx = &fixups[i];
        int tidx = fx->target_pc - start;                            // index within range
        if (tidx < 0 || tidx > range_size || label_off[tidx] < 0)
            JIT_FATAL("jump fixup out of range: func=%d target_pc=%d",
                      func_idx, fx->target_pc);
        int32_t rel = (int32_t)label_off[tidx] - (int32_t)(fx->patch_at + 4);
        memcpy(cb->buf + fx->patch_at, &rel, 4);
    }

    for (int i = 0; i < st.tab_fixup_count; i++) {                   // patch every dispatch slot
        int tidx = st.tab_fixup_pc[i] - start;
        if (tidx < 0 || tidx > range_size || label_off[tidx] < 0)
            JIT_FATAL("jump-table slot out of range: func=%d target_pc=%d",
                      func_idx, st.tab_fixup_pc[i]);
        uint64_t addr = (uint64_t)(uintptr_t)(cb->buf + label_off[tidx]);
        memcpy(cb->buf + st.tab_fixup_at[i], &addr, 8);
    }

    free(pred_count); free(needs_flush); free(use_snap); free(jump_snap);
    free(nonref_masks);
    free(mustref_masks);
    free(live_masks);

    // many-arg entry stub: rdi (sysv) / rcx (win64) points at an array of raw
    // value bits whose references transfer to the callee
    if (arity <= JIT_MAX_CALL_ARITY) {                                 // stub only needed up to the cap
        size_t stub = cb->len;                                        // stub entry offset
#if defined(_WIN32) || defined(_WIN64)
        int arg_reg = X86_RCX;                                        // win64 first integer parameter
#else
        int arg_reg = X86_RDI;                                        // sysv first integer parameter
#endif
        for (int i = 0; i < arity; i++) {                             // stage every argument
            emit_u8(cb, 0xF3); emit_u8(cb, 0x0F); emit_u8(cb, 0x7E);  // movq xmm, m64 opcode
            emit_u8(cb, (uint8_t)(0x40 | (i << 3) | arg_reg));        // modrm: mod=01, xmm<i>, [arg_reg+disp8]
            emit_u8(cb, (uint8_t)(8 * i));                            // displacement byte
        }
        emit_u8(cb, 0xE9);                                           // jmp rel32 (5 bytes, no
        emit_i32(cb, (int32_t)mark - (int32_t)(cb->len + 4));       // movabs constant needed)
        ctx->many_table[func_idx] = (void*)(cb->buf + stub);          // publish many-arg entry
    }

    *out_fn = (void*)(cb->buf + mark);                               // publish general entry
    jit_bail_jmp = prev_bail;                                        // leave the TLS as we found it
    return true;
}