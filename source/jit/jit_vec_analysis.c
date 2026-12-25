// source/jit/jit_vec_analysis.c
// Implementation of auto-vectorization pattern analysis for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "jit_vec.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

// opcodes whose result is a lane-exact double given plain-double inputs;
// fmod is excluded because there is no packed form
static bool op_is_vec_arith(Opcode op) {
    switch (op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
        case OP_NEG:
            return true;                                   // ieee arithmetic, lane-exact
        default:
            return false;                                  // fmod has no packed form
    }
}

// maps a comparison opcode to its cmppd predicate for the TRUE sense of the
// condition; eq/neq keep the unordered rules the interpreter's raw doubles give
static bool op_cmp_pred_true(Opcode op, uint8_t* pred) {
    switch (op) {
        case OP_CMP_LT:  *pred = 1; return true;  // lt: NaN gives false both ways
        case OP_CMP_LTE: *pred = 2; return true;  // le
        case OP_CMP_GT:  *pred = 6; return true;  // gt
        case OP_CMP_GTE: *pred = 5; return true;  // ge
        case OP_CMP_EQ:  case OP_CMP_EQ_NUM: *pred = 0; return true;   // eq: NaN false both ways
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM: *pred = 4; return true;  // neq: true on NaN
        default: return false;                                    // generic compares stay scalar
    }
}

// true when the jump tests a bool produced by the given compare slot
// true for the compare producers the select/count/search shapes key on
static bool op_is_cmp(Opcode op) {
    switch (op) {
        case OP_CMP_LT: case OP_CMP_LTE: case OP_CMP_GT: case OP_CMP_GTE:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
            return true;
        default:
            return false;
    }
}

// maps a fused compare-jump to the predicate its BODY executes under (the
// branch-sense inverse); imm forms compare against operands[2] as a literal
static bool op_fused_pred_body(Opcode op, uint8_t* pred) {
    switch (op) {
        case OP_JUMP_IF_LT:   case OP_JUMP_IF_LT_IMM:  *pred = 5; return true; // body: ge
        case OP_JUMP_IF_LTE:  case OP_JUMP_IF_LTE_IMM: *pred = 6; return true; // body: gt
        case OP_JUMP_IF_GT:   case OP_JUMP_IF_GT_IMM:  *pred = 2; return true; // body: le
        case OP_JUMP_IF_GTE:  case OP_JUMP_IF_GTE_IMM: *pred = 1; return true; // body: lt
        case OP_JUMP_IF_EQ:   case OP_JUMP_IF_EQ_IMM:
        case OP_JUMP_IF_EQ_NUM:                        *pred = 4; return true; // body: neq
        case OP_JUMP_IF_NEQ:  case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_NEQ_NUM:                       *pred = 0; return true; // body: eq
        default: return false;                                 // no fused form
    }
}

static bool op_is_cond_jump(Opcode op) {
    switch (op) {
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
            return true;                                    // conditional branch
        default:
            return false;                                   // not a guard
    }
}

// weighted scalar cost of one opcode in the fast tier; load/store = 1, tag
// test = 3, arithmetic = 1, division = 8, branch = 1 — mirrors the emitters
static int scalar_opcode_cost(Opcode op) {
    switch (op) {
        case OP_TABLE_GET: case OP_TABLE_GET_NUM:
        case OP_TABLE_SET: case OP_TABLE_SET_NUM:
        case OP_ADD: case OP_SUB: case OP_MUL:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
        case OP_NEG: case OP_INC: case OP_DEC:
        case OP_MOVE: case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
        case OP_LOAD_CONST: case OP_LOAD_BOOL: case OP_LOAD_NONE:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_AND: case OP_OR:
        case OP_JUMP_IF_FALSE:
            return 1;                                       // single sse op or flat access
        case OP_DIV: case OP_DIV_IMM:
            return 8;                                       // heavily penalized
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
            return 1;                                       // branch on condition
        default:
            return 3;                                       // conservatively mid-cost
    }
}

// appends a dataflow node; returns its index or -1 when the graph is full
static int add_node(JitVecPlan* p, int slot, Opcode op) {
    if (p->n_nodes >= JIT_VEC_MAX_NODES) return -1;
    JitVecNode* n = &p->nodes[p->n_nodes];
    memset(n, 0, sizeof(*n));
    n->slot = slot;
    n->op = op;
    n->lhs = n->rhs = n->src_tbl = -1;
    return p->n_nodes++;
}

// finds the node computing `slot`, or -1 when no producer exists
static int find_node(const JitVecPlan* p, int slot) {
    if (slot < 0) return -1;
    for (int i = 0; i < p->n_nodes; i++)
        if (p->nodes[i].slot == slot) return i;
    return -1;
}


// materializes a node for `slot` when no in-body producer exists
static int g_ensure_var_reg = -1000;            // counter slot, set per analysis

static int ensure_operand(JitVecPlan* p, int slot) {
    int n = find_node(p, slot);
    if (n >= 0) return n;                     // in-body producer exists
    if (slot < 0) return -1;
    if (slot == g_ensure_var_reg) {           // counter as a lane value:
        n = add_node(p, slot, OP_MOVE);       // an induction vector whose
        if (n < 0) return -1;                 // lanes advance with the loop
        p->nodes[n].is_counter = true;
        return n;
    }
    n = add_node(p, slot, OP_MOVE);
    if (n < 0) return -1;
    p->nodes[n].is_livein = true;             // broadcast from the frame once
    return n;
}

// opcodes that can define a register slot inside an accepted body
static bool vec_slot_defines(Opcode op) {
    switch (op) {
        case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
        case OP_CMP_LT: case OP_CMP_LTE: case OP_CMP_GT: case OP_CMP_GTE:
        case OP_CMP_EQ: case OP_CMP_NEQ: case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_TABLE_GET: case OP_TABLE_GET_NUM:
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
            return true;                                   // writes operands[0]
        default:
            return false;                                  // not a slot writer
    }
}

// value a literal-producing load writes, when it stores a plain number
static bool vec_literal_value(BytecodeChunk* chunk, Instruction* inst,
                              double* out) {
    if (inst->opcode == OP_LOAD_NUM_IMM) {                 // inline immediate
        *out = (double)(int32_t)inst->operands[1];
        return true;
    }
    if (inst->opcode == OP_LOAD_NUM || inst->opcode == OP_LOAD_CONST) {
        int cidx = inst->operands[1];                      // constant pool index
        if (cidx < 0 || cidx >= chunk->const_count) return false;
        Constant* c = &chunk->constants[cidx];
        if (c->type != CONST_NUMBER) return false;         // bools/none stay scalar
        *out = c->number_value;
        return true;
    }
    return false;                                          // not a literal load
}

// true when `slot` is produced by an in-body pool-constant load
static bool pool_const_for_slot(BytecodeChunk* chunk, int entry_pc, int before_pc,
                                int slot, double* out) {
    int writer = -1;                                        // last literal writer
    for (int pc = entry_pc + 1; pc < before_pc; pc++) {      // before the consumer
        Instruction* inst = &chunk->code[pc];
        if ((inst->opcode == OP_LOAD_NUM || inst->opcode == OP_LOAD_CONST ||
             inst->opcode == OP_LOAD_NUM_IMM) &&
            inst->operands[0] == slot)
            writer = pc;
    }
    if (writer < 0) return false;
    return vec_literal_value(chunk, &chunk->code[writer], out);
}

// resolves a compare/guard operand the way the body sees it at use_pc
static int cmp_operand(JitVecPlan* p, BytecodeChunk* chunk, int entry_pc,
                       int use_pc, int slot, bool* ok) {
    *ok = true;
    int writer = -1;                                        // last in-body writer
    for (int q = entry_pc + 1; q < use_pc; q++) {
        Instruction* qi = &chunk->code[q];
        if (vec_slot_defines(qi->opcode) && qi->operands[0] == slot) writer = q;
    }
    if (writer < 0)                                         // never written inside:
        return ensure_operand(p, slot);                     // true live-in
    int n = find_node(p, slot);
    double cv;
    if (n < 0 && vec_literal_value(chunk, &chunk->code[writer], &cv)) {
        n = add_node(p, slot, chunk->code[writer].opcode);    // literal: const node
        if (n >= 0) {
            p->nodes[n].constant = true;
            p->nodes[n].const_value = cv;
        }
    }
    if (n < 0) *ok = false;                                 // unmodelable writer
    return n;
}

// rejects a comparison the emitter cannot lower
static int add_cmp_node(JitVecPlan* p, BytecodeChunk* chunk, int entry_pc,
                        int use_pc, Instruction* inst) {
    Opcode op = inst->opcode;
    bool imm = false;                                        // compares have no imm form
    int d = inst->operands[0];
    int a = inst->operands[1];
    int b = inst->operands[2];
    int i = add_node(p, d, op);
    if (i < 0) return -1;
    JitVecNode* n = &p->nodes[i];
    n->has_imm = imm;
    n->imm = imm ? b : 0;
    bool ok = true;
    n->lhs = cmp_operand(p, chunk, entry_pc, use_pc, a, &ok);  // body-order aware
    if (ok && !imm)
        n->rhs = cmp_operand(p, chunk, entry_pc, use_pc, b, &ok);
    else
        n->rhs = -1;
    if (!ok || n->lhs < 0) return -1;                       // left operand missing
    if (!imm && n->rhs < 0) return -1;                      // right operand missing
    return i;
}

// true when the instruction loads a plain numeric literal
static bool esc_literal_load(BytecodeChunk* chunk, Instruction* inst, double* out) {
    switch (inst->opcode) {
        case OP_LOAD_NUM_IMM:                             // inline small-int literal
            *out = (double)(int32_t)inst->operands[1];
            return true;
        case OP_LOAD_NUM: case OP_LOAD_CONST: {           // constant-pool literal
            int cidx = inst->operands[1];
            if (cidx < 0 || cidx >= chunk->const_count) return false;
            Constant* c = &chunk->constants[cidx];
            if (c->type != CONST_NUMBER) return false;    // bools/none are tagged
            *out = c->number_value;
            return true;
        }
        default:
            return false;                                 // not a literal load
    }
}

// true when the opcode writes a value into operands[0]
static bool esc_writes_dest(Opcode op) {
    switch (op) {
        case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
        case OP_DIV_IMM: case OP_MOD_IMM:
        case OP_CMP_EQ: case OP_CMP_NEQ:
        case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
        case OP_AND: case OP_OR:
        case OP_CONCAT:
        case OP_TABLE_GET: case OP_TABLE_GET_NUM: case OP_TABLE_GET_INT:
        case OP_TABLE_GET_KEY_STR: case OP_TABLE_GET_CONST:
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
        case OP_LOAD_BOOL: case OP_LOAD_NONE: case OP_LOAD_CONST:
        case OP_LOAD_GLOBAL: case OP_LOAD_TABLE: case OP_NEW_TABLE:
        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
        case OP_CALL: case OP_ASYNC_CALL:
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
        case OP_AWAIT: case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:
        case OP_TABLE_ITER_NEXT: case OP_TABLE_ITER_NEXT_KV:
            return true;                                   // operands[0] is a writer
        default:
            return false;                                  // branches / stores read
    }
}

// resolves the single literal value written to `slot` before `entry_pc`
static int esc_region_start(BytecodeChunk* chunk, int entry_pc) {
    int best = 0;                                          // top-level region starts at 0
    for (int i = 0; i < chunk->func_count; i++) {
        int a = chunk->functions[i].address;
        if (a >= 0 && a <= entry_pc && a > best) best = a;
    }
    return best;
}

// one past the last pc of the function containing entry_pc
static int esc_region_end(BytecodeChunk* chunk, int entry_pc) {
    int start = esc_region_start(chunk, entry_pc);
    int end = chunk->code_count;
    for (int i = 0; i < chunk->func_count; i++) {
        int a = chunk->functions[i].address;
        if (a > start && a < end) end = a;                // next function begins here
    }
    return end;
}

// declines on a second writer, a non-literal writer, or any branch that targets the writer
static bool esc_prefix_literal(BytecodeChunk* chunk, int entry_pc, int slot,
                               double* out) {
    int region_lo = esc_region_start(chunk, entry_pc);
    int region_hi = esc_region_end(chunk, entry_pc);
    int writer_pc = -1;
    double value = 0.0;
    for (int pc = region_lo; pc < entry_pc; pc++) {       // same frame only:
        Instruction* inst = &chunk->code[pc];
        if (!esc_writes_dest(inst->opcode)) continue;      // not a slot writer
        if (inst->operands[0] != slot) continue;           // not this slot
        double v;
        if (!esc_literal_load(chunk, inst, &v)) return false;  // unprovable writer
        if (writer_pc >= 0) return false;                 // two literal writes
        writer_pc = pc;
        value = v;
    }
    if (writer_pc < 0) return false;                       // never written: unknown
    for (int pc = region_lo; pc < region_hi; pc++) {      // any branch to it?
        Instruction* inst = &chunk->code[pc];
        int tgt = -1;
        switch (inst->opcode) {
            case OP_JUMP: case OP_JUMP_IF_FALSE:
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
                tgt = inst->operands[0];                   // target in op1
                break;
            case OP_FOR_NEXT:                              // exit in op2
            case OP_FOR_NEXT_LOOP:                         // body target in op2
                tgt = inst->operands[1];
                break;
            default:
                break;
        }
        if (tgt == writer_pc) return false;                // reachable again: bail
    }
    *out = value;
    return true;
}

// tries the escape-shape match; fills plan and returns true on success
static bool vec_match_escape(BytecodeChunk* chunk, int entry_pc, int back_edge_pc,
                             int exit_pc, int for_var_reg, int for_step_value,
                             JitVecPlan* plan) {
    if (for_step_value != 1) return false;                 // ascending counters only
    if (back_edge_pc <= entry_pc + 1) return false;        // empty body
    if (chunk->code[entry_pc].opcode != OP_FOR_NEXT) return false;  // numeric entry
    if (chunk->code[back_edge_pc].opcode != OP_FOR_NEXT_LOOP) return false;

    Instruction* inst;
    int pc = entry_pc + 1;

    // phase 1: per-lane seed preamble — a chain of imm-arith ops rooted at the counter
    int   n_pre = 0;
    int   lit_slots[8];                                    // literal-loaded slots
    double lit_vals[8];
    int   n_lit = 0;
    int   c_slot = -1;                                     // seed slot produced
    while (pc < back_edge_pc) {
        if (pc + 2 < back_edge_pc) {                       // init triple starts here?
            double d0, d1, d2;
            if (esc_literal_load(chunk, &chunk->code[pc], &d0) && d0 == 0.0 &&
                esc_literal_load(chunk, &chunk->code[pc + 1], &d1) && d1 == 0.0 &&
                esc_literal_load(chunk, &chunk->code[pc + 2], &d2) && d2 == 0.0)
                break;                                     // phase 2 consumes them
        }
        inst = &chunk->code[pc];
        Opcode op = inst->opcode;
        double litv;
        if (op == OP_LOAD_NUM_IMM || op == OP_LOAD_NUM ||   // literal leaf slot
            op == OP_LOAD_CONST) {
            if (!esc_literal_load(chunk, inst, &litv)) return false;
            if (n_lit >= 8) return false;                   // leaf table full
            lit_slots[n_lit] = inst->operands[0];
            lit_vals[n_lit] = litv;
            n_lit++;
            pc++;
            continue;
        }
        if (op != OP_ADD_IMM && op != OP_SUB_IMM &&
            op != OP_MUL_IMM && op != OP_DIV_IMM) return false;  // chain must be dense
        if (n_pre >= JIT_VEC_ESCAPE_PREAMBLE) return false; // chain too long
        int src = inst->operands[1];
        bool src_ok = (src == for_var_reg);                // counter root
        bool src_const = false;
        double src_const_v = 0.0;
        if (!src_ok) {                                      // literal leaf?
            for (int k = 0; k < n_lit; k++)
                if (lit_slots[k] == src) { src_const = true; src_const_v = lit_vals[k]; break; }
        }
        if (!src_ok && !src_const) {                        // must chain off the tip
            if (n_pre < 1 || plan->esc_preamble[n_pre - 1].dst != src)
                return false;                               // linear chain only
            src_ok = true;
        }
        if (!src_ok && !src_const) return false;            // unknown source
        plan->esc_preamble[n_pre].op = op;
        plan->esc_preamble[n_pre].dst = inst->operands[0];
        plan->esc_preamble[n_pre].src = src;
        plan->esc_preamble[n_pre].imm = inst->operands[2];
        plan->esc_preamble[n_pre].src_is_counter = (src == for_var_reg);
        plan->esc_preamble[n_pre].src_is_const = src_const;
        plan->esc_preamble[n_pre].src_const = src_const_v;
        n_pre++;
        pc++;
        c_slot = plan->esc_preamble[n_pre - 1].dst;         // chain tip = seed
    }
    plan->esc_preamble_n = n_pre;
    if (c_slot < 0) return false;                          // no seed computed

    // phase 2: state inits — three consecutive literal-zero loads (x, y, it)
    double init_v;
    int x_slot, y_slot, it_slot;
    if (pc + 2 >= back_edge_pc) return false;               // not enough room
    inst = &chunk->code[pc];
    if (!esc_literal_load(chunk, inst, &init_v) || init_v != 0.0) return false;
    x_slot = inst->operands[0]; pc++;
    inst = &chunk->code[pc];
    if (!esc_literal_load(chunk, inst, &init_v) || init_v != 0.0) return false;
    y_slot = inst->operands[0]; pc++;
    inst = &chunk->code[pc];
    if (!esc_literal_load(chunk, inst, &init_v) || init_v != 0.0) return false;
    it_slot = inst->operands[0]; pc++;

    // phase 3: condition header — while (x*x + y*y <= R) and (it < max)
    int cond_entry = pc;                                    // back-edge target
    inst = &chunk->code[pc];                                 // t1 = x*x
    if (inst->opcode != OP_MUL || inst->operands[1] != x_slot ||
        inst->operands[2] != x_slot) return false;
    int t1 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // t2 = y*y
    if (inst->opcode != OP_MUL || inst->operands[1] != y_slot ||
        inst->operands[2] != y_slot) return false;
    int t2 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // t3 = t1 + t2
    if (inst->opcode != OP_ADD || inst->operands[1] != t1 ||
        inst->operands[2] != t2) return false;
    int t3 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // rad = literal
    double radius;
    if (!esc_literal_load(chunk, inst, &radius)) return false;
    int rad_slot = inst->operands[0]; pc++;
    if (!(radius > 0.0)) return false;                      // nonpositive radius
    inst = &chunk->code[pc];                                 // b1 = t3 <= rad
    bool radius_lte;
    if (inst->opcode == OP_CMP_LTE) radius_lte = true;
    else if (inst->opcode == OP_CMP_LT) radius_lte = false;
    else return false;
    if (inst->operands[1] != t3 || inst->operands[2] != rad_slot) return false;
    int b1 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // short-circuit skip
    // the "and" lowering jumps over the second compare to its own re-test
    if (inst->opcode != OP_JUMP_IF_FALSE || inst->operands[1] != b1 ||
        inst->operands[0] != pc + 2) return false;
    pc++;
    inst = &chunk->code[pc];                                 // b2 = it < max
    if (inst->opcode != OP_CMP_LT || inst->operands[1] != it_slot) return false;
    int max_slot = inst->operands[2];                       // live-in max bound
    int b2 = inst->operands[0];
    if (b2 != b1) return false;                            // same bool slot reused
    pc++;
    inst = &chunk->code[pc];                                 // exit test
    if (inst->opcode != OP_JUMP_IF_FALSE || inst->operands[1] != b2) return false;
    int inner_exit = inst->operands[0];
    if (inner_exit <= pc || inner_exit >= back_edge_pc) return false;  // forward, inside
    pc++;

    // phase 4: iteration body — x,y = x*x - y*y + c, 2*x*y + y0; it++
    inst = &chunk->code[pc];                                 // u1 = x*x
    if (inst->opcode != OP_MUL || inst->operands[1] != x_slot ||
        inst->operands[2] != x_slot) return false;
    int u1 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // u2 = y*y
    if (inst->opcode != OP_MUL || inst->operands[1] != y_slot ||
        inst->operands[2] != y_slot) return false;
    int u2 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // u3 = u1 - u2
    if (inst->opcode != OP_SUB || inst->operands[1] != u1 ||
        inst->operands[2] != u2) return false;
    int u3 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // nx = u3 + c
    if (inst->opcode != OP_ADD || inst->operands[1] != u3 ||
        inst->operands[2] != c_slot) return false;
    int nx = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // k = x * rot
    if (inst->opcode != OP_MUL_IMM || inst->operands[1] != x_slot) return false;
    double rot = (double)inst->operands[2];
    int k = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // k2 = k * y
    if (inst->opcode != OP_MUL || inst->operands[1] != k ||
        inst->operands[2] != y_slot) return false;
    int k2 = inst->operands[0]; pc++;
    inst = &chunk->code[pc];                                 // y = k2 + y0 (direct)
    if (inst->opcode != OP_ADD || inst->operands[1] != k2) return false;
    int y0_slot = inst->operands[2];                        // live-in row seed
    int ny = inst->operands[0];
    if (ny != y_slot) return false;                        // y is written in place
    pc++;
    inst = &chunk->code[pc];                                 // x = tmp (nx)
    if (inst->opcode != OP_MOVE || inst->operands[0] != x_slot ||
        inst->operands[1] != nx) return false;
    pc++;
    inst = &chunk->code[pc];                                 // it = it + 1
    if (inst->opcode != OP_INC || inst->operands[0] != it_slot) return false;
    pc++;
    inst = &chunk->code[pc];                                 // back to cond entry
    if (inst->opcode != OP_JUMP || inst->operands[0] != cond_entry) return false;
    pc++;

    // phase 5: post loop — if it == max: count++
    if (pc != inner_exit) return false;                     // fall out where tested
    inst = &chunk->code[pc];                                 // skip when it != max
    if (inst->opcode != OP_JUMP_IF_NEQ_IMM || inst->operands[1] != it_slot ||
        inst->operands[0] != back_edge_pc) return false;
    double max_imm = (double)inst->operands[2];
    pc++;
    inst = &chunk->code[pc];                                 // count++
    if (inst->opcode != OP_INC) return false;
    int count_slot = inst->operands[0];
    pc++;
    if (pc != back_edge_pc) return false;                    // post ends at back edge

    // max must be a provably constant slot whose literal equals the compare imm
    double max_value;
    if (!esc_prefix_literal(chunk, entry_pc, max_slot, &max_value)) return false;
    if (max_value != max_imm || max_value < 1.0) return false;
    if (y0_slot == x_slot || y0_slot == it_slot || y0_slot == c_slot ||
        max_slot == x_slot || max_slot == y_slot || max_slot == it_slot ||
        count_slot == x_slot || count_slot == y_slot || count_slot == it_slot ||
        count_slot == c_slot || count_slot == max_slot || count_slot == y0_slot)
        return false;                                       // roles must be distinct
    if (y0_slot == for_var_reg || max_slot == for_var_reg ||
        count_slot == for_var_reg) return false;            // counter is private

    // committed: fill the escape fields and publish the plan
    plan->shape = JIT_VECSHAPE_ESCAPE;
    plan->esc_x_slot = x_slot;
    plan->esc_y_slot = y_slot;
    plan->esc_it_slot = it_slot;
    plan->esc_c_slot = c_slot;
    plan->esc_y0_slot = y0_slot;
    plan->esc_max_slot = max_slot;
    plan->esc_count_slot = count_slot;
    plan->esc_max_value = max_value;
    plan->esc_radius_sq = radius;
    plan->esc_radius_lte = radius_lte;
    plan->esc_rot_factor = rot;
    plan->dst_tbl = -1;                                     // no table involved
    plan->acc_slot = count_slot;                            // dispatcher sync slot
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->n_srcs = 0;
    plan->scalar_cost = 20;                                 // body cost model (advisory)
    plan->vector_cost = 24;
    plan->n_min = 32;                                       // short rows stay scalar
    plan->ok = true;
    (void)exit_pc;
    return true;
}

// true when `slot` has no writer inside the inclusive range [lo, hi]
static bool jam_slot_stable(BytecodeChunk* chunk, int lo, int hi, int slot) {
    for (int pc = lo; pc <= hi; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (!esc_writes_dest(inst->opcode)) continue;         // not a slot writer
        if (inst->operands[0] == slot) return false;           // written: unstable
    }
    return true;                                               // never written
}

// resolves the value source of a for-bound temp
static bool jam_resolve_bound(BytecodeChunk* chunk, int region_lo, int before_pc,
                              int slot, bool* is_const, double* val, int* src) {
    *is_const = false;
    *src = -1;
    for (int pc = before_pc - 1; pc >= region_lo; pc--) {      // nearest writer wins
        Instruction* inst = &chunk->code[pc];
        if (!esc_writes_dest(inst->opcode)) continue;          // not a slot writer
        if (inst->operands[0] != slot) continue;               // not this slot
        double v;
        if (vec_literal_value(chunk, inst, &v)) {                // literal leaf
            *is_const = true;
            *val = v;
            return true;
        }
        if (inst->opcode == OP_MOVE) {                          // move from a slot
            *src = inst->operands[1];
            return true;
        }
        return false;                                           // unprovable writer
    }
    return false;                                               // never written
}

// registers `slot` once in the hash-guard table list
static bool jam_note_table(JitVecPlan* p, int slot) {
    if (slot < 0) return true;                                  // nothing to register
    for (int i = 0; i < p->jam_n_tables; i++)
        if (p->jam_table[i] == slot) return true;               // already noted
    if (p->jam_n_tables >= JIT_VEC_JAM_TABLES) return false;    // guard list full
    p->jam_table[p->jam_n_tables++] = slot;
    return true;
}

// resolves an inner-body operand slot to a node
static int jam_operand(JitVecPlan* p, BytecodeChunk* chunk, int entry_pc,
                       int back_edge_pc, int prologue_end, int slot) {
    int n = find_node(p, slot);                                 // in-body producer?
    if (n >= 0) return n;
    if (slot < 0) return -1;
    // scan the prologue for the single writer of this slot
    for (int pc = entry_pc + 1; pc < prologue_end; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (!esc_writes_dest(inst->opcode)) continue;
        if (inst->operands[0] != slot) continue;
        double v;
        if (vec_literal_value(chunk, inst, &v)) {                // literal leaf
            n = add_node(p, slot, inst->opcode);
            if (n < 0) return -1;
            p->nodes[n].constant = true;
            p->nodes[n].const_value = v;
            return n;
        }
        if (inst->opcode == OP_MOVE) {                          // move: follow to source
            int src = inst->operands[1];
            if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, src))
                return -1;                                      // source rewritten
            if (find_node(p, src) >= 0) return -1;               // body-written: not invariant
            n = add_node(p, src, OP_MOVE);
            if (n < 0) return -1;
            p->nodes[n].is_livein = true;                        // broadcast the source
            p->nodes[n].slot = src;
            return n;
        }
        return -1;                                              // unprovable writer
    }
    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, slot))
        return -1;                                              // written by the loop
    n = add_node(p, slot, OP_MOVE);                             // true live-in
    if (n < 0) return -1;
    p->nodes[n].is_livein = true;
    return n;
}

// resets the shared plan
static void vec_plan_reset(JitVecPlan* plan) {
    memset(plan, 0, sizeof(*plan));
    plan->ok = false;
    plan->dst_tbl = -1;
    plan->acc_slot = -1;
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->store_rowbase = -1;
    plan->g_lhs_node = plan->g_rhs_node = -1;
}

// tries the jam-reduce shape on the OUTER loop; fills plan and returns true
static bool vec_match_jam_reduce(BytecodeChunk* chunk, int entry_pc,
                                int back_edge_pc, int exit_pc, int for_var_reg,
                                int for_step_value, JitVecPlan* plan) {
    if (for_step_value != 1) return false;                      // ascending unit step
    if (back_edge_pc - entry_pc < 10) return false;              // too small to be the nest
    if (chunk->code[entry_pc].opcode != OP_FOR_NEXT) return false;
    if (chunk->code[entry_pc].operands[0] != for_var_reg) return false;
    if (chunk->code[entry_pc].operands[2] != 0) return false;    // numeric form
    if (chunk->code[back_edge_pc].opcode != OP_FOR_NEXT_LOOP) return false;
    if (chunk->code[back_edge_pc].operands[0] != for_var_reg) return false;

    int j_var = for_var_reg;
    int region_lo = esc_region_start(chunk, entry_pc);          // function start

    // locate the inner loop's FOR_INIT: the first one inside the body
    int fi_pc = -1;
    for (int pc = entry_pc + 1; pc < back_edge_pc; pc++) {
        if (chunk->code[pc].opcode == OP_FOR_INIT) { fi_pc = pc; break; }
    }
    if (fi_pc < 0) return false;                                 // no inner loop
    if (fi_pc - entry_pc - 1 > JIT_VEC_JAM_MAX_PRE) return false; // busy prologue

    int k_var   = chunk->code[fi_pc].operands[0];                // inner counter slot
    int kend_t  = chunk->code[fi_pc].operands[1];                // inner end temp
    int kstep_t = chunk->code[fi_pc].operands[2];                // inner step temp
    if (k_var == j_var || k_var < 0) return false;               // roles must be distinct

    // prologue: classify the ops before the inner loop
    int pre_dst[JIT_VEC_JAM_MAX_PRE];
    int n_pre = 0;
    bool kf_const = false, kl_const = false;
    double kf_val = 0.0, kl_val = 0.0;
    int kf_src = -1, kl_src = -1;
    for (int pc = entry_pc + 1; pc < fi_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        switch (inst->opcode) {
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
            case OP_MOVE:
            case OP_TABLE_GET: case OP_TABLE_GET_NUM:
                break;                                          // acceptable shapes
            default:
                return false;                                   // anything else bails
        }
        for (int q = 0; q < n_pre; q++)
            if (pre_dst[q] == d) return false;                  // slot written twice
        if (n_pre >= JIT_VEC_JAM_MAX_PRE) return false;
        pre_dst[n_pre++] = d;

        // the inner-loop control triple resolves immediately
        if (d == k_var || d == kend_t || d == kstep_t) {
            if (d == kstep_t) {                                  // step must be literal 1
                double v;
                if (!vec_literal_value(chunk, inst, &v) || v != 1.0) return false;
            } else if (d == k_var) {                             // inner start
                double v;
                if (vec_literal_value(chunk, inst, &v)) {
                    kf_const = true; kf_val = v;
                } else if (inst->opcode == OP_MOVE) {
                    kf_src = inst->operands[1];
                } else return false;
            } else {                                             // inner end
                double v;
                if (vec_literal_value(chunk, inst, &v)) {
                    kl_const = true; kl_val = v;
                } else if (inst->opcode == OP_MOVE) {
                    kl_src = inst->operands[1];
                } else return false;
            }
        } else if (inst->opcode == OP_TABLE_GET ||
                   inst->opcode == OP_TABLE_GET_NUM) {
            // invariant row fetch: row = tbl[key]; roles checked further down
            if (plan->jam_rowfetch_n >= JIT_VEC_JAM_BASES) return false;
            plan->jam_rowfetch[plan->jam_rowfetch_n].dst  = d;
            plan->jam_rowfetch[plan->jam_rowfetch_n].tbl  = inst->operands[1];
            plan->jam_rowfetch[plan->jam_rowfetch_n].key = inst->operands[2];
            plan->jam_rowfetch_n++;
        }
    }
    if (kf_const &&
        (!(kf_val == (double)(long long)kf_val) ||
         kf_val < 1.0 || kf_val > 2147483647.0)) return false;    // bad literal start
    if (kl_const &&
        (!(kl_val == (double)(long long)kl_val) ||
         kl_val < -2147483647.0 || kl_val > 2147483647.0)) return false;
    if (!kf_const) {
        if (kf_src < 0) return false;                           // unresolved start
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kf_src)) return false;
    }
    if (!kl_const) {
        if (kl_src < 0) return false;                           // unresolved end
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kl_src)) return false;
    }
    if (kstep_t >= 0) {                                          // step temp resolved?
        bool has_step = false;
        for (int q = 0; q < n_pre; q++)
            if (pre_dst[q] == kstep_t) has_step = true;
        if (!has_step) return false;                            // FOR_INIT needs its step
    }

    // inner header: FOR_NEXT k, exits forward into the tail
    int pc = fi_pc + 1;
    if (pc >= back_edge_pc) return false;
    if (chunk->code[pc].opcode != OP_FOR_NEXT) return false;
    if (chunk->code[pc].operands[0] != k_var) return false;
    if (chunk->code[pc].operands[2] != 0) return false;          // numeric form
    int kexit_pc = chunk->code[pc].operands[1];                  // tail begins here
    if (kexit_pc <= pc || kexit_pc >= back_edge_pc) return false;
    pc++;

    // inner body: a straight-line dag ending in the reduction
    int acc_slot = -1;                                          // reduction accumulator
    int term_node = -1;                                         // summed dag tip
    bool jam_sub = false;                                       // acc = acc - term
    int body_end = kexit_pc - 1;                                // FOR_NEXT_LOOP position
    if (chunk->code[body_end].opcode != OP_FOR_NEXT_LOOP ||
        chunk->code[body_end].operands[0] != k_var) return false;
    for (; pc < body_end; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        switch (inst->opcode) {
            case OP_TABLE_GET: case OP_TABLE_GET_NUM: {
                if (b == k_var) {                               // k-indexed access
                    // base: a prologue row-fetch destination or a stable slot
                    bool fetch_base = false;
                    for (int q = 0; q < plan->jam_rowfetch_n; q++)
                        if (plan->jam_rowfetch[q].dst == a) fetch_base = true;
                    if (!fetch_base &&
                        !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a))
                        return false;                           // base not invariant
                    int n = add_node(plan, d, inst->opcode);
                    if (n < 0) return false;
                    plan->nodes[n].src_tbl = a;                 // base slot
                    plan->nodes[n].jam_k_load = true;            // row_base[k] element
                    break;                                      // role fixed on use
                }
                if (b == j_var) {                               // lane-varying access
                    int row_node = find_node(plan, a);
                    if (row_node >= 0) {
                        // the base is a prior k-indexed load
                        if (plan->nodes[row_node].jam_k_load) {
                            plan->nodes[row_node].jam_k_load = false;
                            plan->nodes[row_node].jam_row_k = true;
                        } else if (!plan->nodes[row_node].jam_row_k) {
                            return false;                       // base is not a load
                        }
                    } else {
                        // direct base: a stable row slot (or row-fetch dst)
                        row_node = -1;
                        bool fetch_base = false;
                        for (int q = 0; q < plan->jam_rowfetch_n; q++)
                            if (plan->jam_rowfetch[q].dst == a) fetch_base = true;
                        if (!fetch_base &&
                            !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a))
                            return false;
                    }
                    int n = add_node(plan, d, inst->opcode);
                    if (n < 0) return false;
                    plan->nodes[n].jam_lane_j = true;
                    plan->nodes[n].jam_row_node = row_node;
                    if (row_node < 0) plan->nodes[n].src_tbl = a; // stable row slot
                    break;
                }
                return false;                                    // key is not a counter
            }
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST: {
                double v;
                if (!vec_literal_value(chunk, inst, &v)) return false;
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) return false;
                plan->nodes[n].constant = true;
                plan->nodes[n].const_value = v;
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            case OP_NEG: {
                // the reduction update: dest feeds back one of its operands
                if (acc_slot < 0 && (d == a || d == b)) {
                    if (pc != body_end - 1) return false;        // must be last op
                    if (inst->opcode != OP_ADD && inst->opcode != OP_SUB &&
                        inst->opcode != OP_ADD_IMM && inst->opcode != OP_SUB_IMM)
                        return false;                            // additive only
                    if (d == b && inst->opcode == OP_SUB) return false; // term - acc
                    acc_slot = d;
                    jam_sub = (inst->opcode == OP_SUB || inst->opcode == OP_SUB_IMM);
                    // the term is the other operand
                    bool imm_term = (inst->opcode == OP_ADD_IMM ||
                                     inst->opcode == OP_SUB_IMM);
                    if (imm_term) {
                        term_node = add_node(plan, -1, OP_MOVE);
                        if (term_node < 0) return false;
                        plan->nodes[term_node].constant = true;
                        plan->nodes[term_node].const_value = (double)b;
                    } else {
                        int other = (d == a) ? b : a;
                        term_node = find_node(plan, other);
                        if (term_node < 0)
                            term_node = jam_operand(plan, chunk, entry_pc,
                                                    back_edge_pc, fi_pc, other);
                        if (term_node < 0) return false;          // term unresolvable
                    }
                    break;
                }
                if (acc_slot >= 0) return false;                 // op after the update
                // plain arithmetic node over resolvable operands
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) return false;
                JitVecNode* node = &plan->nodes[n];
                node->has_imm = (inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM ||
                                 inst->opcode == OP_MUL_IMM || inst->opcode == OP_DIV_IMM);
                node->imm = node->has_imm ? b : 0;
                if (inst->opcode != OP_NEG) {
                    node->lhs = jam_operand(plan, chunk, entry_pc, back_edge_pc,
                                             fi_pc, a);
                    if (!node->has_imm)
                        node->rhs = jam_operand(plan, chunk, entry_pc, back_edge_pc,
                                                 fi_pc, b);
                    if (node->lhs < 0 || (!node->has_imm && node->rhs < 0))
                        return false;                            // operand unresolvable
                } else {
                    node->lhs = jam_operand(plan, chunk, entry_pc, back_edge_pc,
                                            fi_pc, a);
                    if (node->lhs < 0) return false;
                }
                break;
            }
            default:
                return false;                                    // keep the scalar tiers
        }
    }
    if (acc_slot < 0 || term_node < 0) return false;             // no reduction found
    if (acc_slot == j_var || acc_slot == k_var) return false;

    // the accumulator must be reseeded inside the prologue
    {
        bool seeded = false;
        for (int q = 0; q < n_pre; q++) {
            if (pre_dst[q] != acc_slot) continue;                // not the seed writer
            Instruction* inst = &chunk->code[entry_pc + 1 + q];
            if (inst->operands[0] != acc_slot) continue;
            double v;
            if (vec_literal_value(chunk, inst, &v)) {
                plan->jam_seed_const = true;
                plan->jam_seed_value = v;
            } else if (inst->opcode == OP_MOVE) {
                int src = inst->operands[1];
                if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, src))
                    return false;                                // seed source rewritten
                if (find_node(plan, src) >= 0) return false;     // body-written source
                plan->jam_seed_slot = src;
            } else {
                return false;                                    // unprovable seed
            }
            seeded = true;
            break;
        }
        if (!seeded) return false;                                // runs across j: no jam
    }

    // tail: optional store-row fetch, the store, the back edge
    int crow_slot = -1;
    bool store_fetch = false;
    int store_tbl = -1, store_key = -1;
    pc = kexit_pc;
    for (; pc < back_edge_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        if (inst->opcode == OP_TABLE_GET || inst->opcode == OP_TABLE_GET_NUM) {
            if (store_fetch) return false;                      // second fetch
            store_fetch = true;
            crow_slot = d;
            store_tbl = a;
            store_key = b;
            if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a) ||
                !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, b))
                return false;                                    // fetch not invariant
            continue;
        }
        if (inst->opcode == OP_TABLE_SET || inst->opcode == OP_TABLE_SET_NUM) {
            if (d == j_var || a != j_var || b != acc_slot) return false;
            if (crow_slot >= 0 && d != crow_slot) return false;  // store base mismatch
            if (crow_slot < 0) crow_slot = d;                    // store base slot
            if (crow_slot == j_var || crow_slot == k_var) return false;
            // the store base must be invariant
            if (!store_fetch) {
                bool pf = false;                                 // prologue fetch dst?
                for (int q = 0; q < plan->jam_rowfetch_n; q++)
                    if (plan->jam_rowfetch[q].dst == crow_slot) pf = true;
                if (!pf &&
                    !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, crow_slot))
                    return false;                                // base not invariant
            }
            continue;
        }
        return false;                                            // stray tail op
    }
    if (crow_slot < 0) return false;                             // no store at all
    int store_fetch_idx = -1;                                     // prologue-fetched crow?
    if (!store_fetch)
        for (int q = 0; q < plan->jam_rowfetch_n; q++)
            if (plan->jam_rowfetch[q].dst == crow_slot) store_fetch_idx = q;

    // outer end bound: trace the j FOR_INIT end temp to its writer
    int jfi_pc = -1;
    for (int p = entry_pc - 1; p >= region_lo; p--) {
        if (chunk->code[p].opcode == OP_FOR_INIT &&
            chunk->code[p].operands[0] == j_var) { jfi_pc = p; break; }
    }
    if (jfi_pc < 0) return false;
    int jend_t = chunk->code[jfi_pc].operands[1];
    bool jend_const;
    double jend_val = 0.0;
    int jend_src;
    if (!jam_resolve_bound(chunk, region_lo, jfi_pc, jend_t,
                           &jend_const, &jend_val, &jend_src))
        return false;                                            // unstable end bound
    if (jend_const &&
        (!(jend_val == (double)(long long)jend_val) ||
         jend_val < -2147483647.0 || jend_val > 2147483647.0)) return false;
    if (!jend_const &&
        !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, jend_src))
        return false;                                            // end source clobbered

    // classify the loads into bases and row tables
    for (int n = 0; n < plan->n_nodes; n++) {
        JitVecNode* node = &plan->nodes[n];
        if (node->lhs >= 0 && plan->nodes[node->lhs].jam_row_k) return false;
        if (node->rhs >= 0 && plan->nodes[node->rhs].jam_row_k) return false;
    }
    if (plan->nodes[term_node].jam_row_k) return false;

    for (int n = 0; n < plan->n_nodes; n++) {
        JitVecNode* node = &plan->nodes[n];
        if (node->jam_k_load) {                                  // stable-row element
            int bi = -1;                                         // existing base?
            for (int q = 0; q < plan->jam_n_bases; q++)
                if (plan->jam_base[q].slot == node->src_tbl) bi = q;
            if (bi < 0) {
                if (plan->jam_n_bases >= JIT_VEC_JAM_BASES) return false;
                bi = plan->jam_n_bases++;
                plan->jam_base[bi].slot = node->src_tbl;
                plan->jam_base[bi].need_k = false;
                plan->jam_base[bi].need_j = false;
                plan->jam_base[bi].fetch_idx = -1;
                for (int q = 0; q < plan->jam_rowfetch_n; q++)    // prologue fetch dst?
                    if (plan->jam_rowfetch[q].dst == node->src_tbl)
                        plan->jam_base[bi].fetch_idx = q;
                if (plan->jam_base[bi].fetch_idx < 0) {          // live-in row slot
                    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc,
                                         node->src_tbl)) return false;
                    if (!jam_note_table(plan, node->src_tbl)) return false;
                }
            }
            plan->jam_base[bi].need_k = true;                    // row[k] loads
        } else if (node->jam_row_k) {                            // tbl[k] row fetch
            bool dup = false;
            for (int q = 0; q < plan->jam_n_vtabs; q++)
                if (plan->jam_vtab[q].slot == node->src_tbl) dup = true;
            if (!dup) {
                if (plan->jam_n_vtabs >= JIT_VEC_JAM_VTABS) return false;
                if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc,
                                     node->src_tbl)) return false;
                plan->jam_vtab[plan->jam_n_vtabs].slot = node->src_tbl;
                plan->jam_vtab[plan->jam_n_vtabs].row_node = n;
                plan->jam_n_vtabs++;
                if (!jam_note_table(plan, node->src_tbl)) return false;
            }
        } else if (node->jam_lane_j && node->jam_row_node < 0) {
            // lane load on a stable row: register the base (dedup with k-loads)
            int bi = -1;
            for (int q = 0; q < plan->jam_n_bases; q++)
                if (plan->jam_base[q].slot == node->src_tbl) bi = q;
            if (bi < 0) {
                if (plan->jam_n_bases >= JIT_VEC_JAM_BASES) return false;
                bool fetch_idx_found = false;
                for (int q = 0; q < plan->jam_rowfetch_n; q++)
                    if (plan->jam_rowfetch[q].dst == node->src_tbl) fetch_idx_found = true;
                if (!fetch_idx_found &&
                    !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc,
                                     node->src_tbl)) return false;
                plan->jam_base[plan->jam_n_bases].slot = node->src_tbl;
                plan->jam_base[plan->jam_n_bases].need_k = false;
                plan->jam_base[plan->jam_n_bases].need_j = true;
                plan->jam_base[plan->jam_n_bases].fetch_idx = -1;
                plan->jam_n_bases++;
                if (!fetch_idx_found &&
                    !jam_note_table(plan, node->src_tbl)) return false;
            } else {
                plan->jam_base[bi].need_j = true;                // row[j] loads
            }
        }
    }
    // the store-row fetch also participates: its table feeds the guard list
    for (int q = 0; q < plan->jam_rowfetch_n; q++)
        if (!jam_note_table(plan, plan->jam_rowfetch[q].tbl)) return false;
    if (store_fetch) {
        if (!jam_note_table(plan, store_tbl)) return false;
    } else {
        if (!jam_note_table(plan, crow_slot)) return false;
    }

    // roles must stay distinct: the row-fetch keys and tables are invariant
    for (int q = 0; q < plan->jam_rowfetch_n; q++) {
        int kt = plan->jam_rowfetch[q].tbl;
        int kk = plan->jam_rowfetch[q].key;
        if (kt == j_var || kt == k_var || kk == j_var || kk == k_var ||
            kt == acc_slot || kk == acc_slot) return false;
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kt) ||
            !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kk))
            return false;                                        // fetch not invariant
    }
    if (store_fetch &&
        (store_key == j_var || store_key == k_var || store_key == acc_slot ||
         store_tbl == j_var || store_tbl == k_var || store_tbl == acc_slot))
        return false;

    // committed: publish the jam plan
    plan->shape = JIT_VECSHAPE_JAM_REDUCE;
    plan->jam_inner_var = k_var;
    plan->jam_k_first_const = kf_const;
    plan->jam_k_first_value = kf_val;
    plan->jam_k_first_slot = kf_src;
    plan->jam_k_last_const = kl_const;
    plan->jam_k_last_value = kl_val;
    plan->jam_k_last_slot = kl_src;
    plan->jam_acc_slot = acc_slot;
    plan->jam_sub = jam_sub;
    plan->jam_term_node = term_node;
    plan->jam_store_fetch = store_fetch;
    plan->jam_store_tbl = store_tbl;
    plan->jam_store_key = store_key;
    plan->jam_store_row_slot = crow_slot;
    plan->jam_store_fetch_idx = store_fetch_idx;
    plan->jam_j_end_const = jend_const;
    plan->jam_j_end_value = jend_val;
    plan->jam_j_end_slot = jend_src;
    plan->dst_tbl = -1;
    plan->acc_slot = acc_slot;                                   // dispatcher sync slot
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->n_srcs = 0;
    plan->scalar_cost = 20;                                     // body cost model
    plan->vector_cost = 24;
    plan->n_min = 8;                                            // short nests stay scalar
    plan->ok = true;
    (void)exit_pc;
    return true;
}

// resolves a nest-body arithmetic operand
static int nest_operand(JitVecPlan* p, BytecodeChunk* chunk, int entry_pc,
                        int prologue_end, int back_edge_pc, int j_var,
                        int k_var, int slot) {
    int q = find_node(p, slot);
    if (q >= 0) return q;                                     // in-body producer
    if (slot < 0) return -1;
    double cv;
    if (pool_const_for_slot(chunk, entry_pc, prologue_end, slot, &cv)) {
        q = add_node(p, slot, OP_MOVE);                      // folded literal
        if (q < 0) return -1;
        p->nodes[q].constant = true;
        p->nodes[q].const_value = cv;
        return q;
    }
    if (slot == k_var || slot == j_var) return -1;           // counters reject
    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, slot))
        return -1;                                            // rewritten inside
    q = add_node(p, slot, OP_MOVE);
    if (q < 0) return -1;
    p->nodes[q].is_livein = true;                             // broadcast
    return q;
}

// tries the nest-reduce shape on the OUTER loop
static bool vec_match_nest_reduce(BytecodeChunk* chunk, int entry_pc,
                                  int back_edge_pc, int exit_pc, int for_var_reg,
                                  int for_step_value, JitVecPlan* plan) {
    if (for_step_value != 1) return false;                      // ascending unit step
    if (back_edge_pc - entry_pc < 10) return false;              // too small to be the nest
    if (chunk->code[entry_pc].opcode != OP_FOR_NEXT) return false;
    if (chunk->code[entry_pc].operands[0] != for_var_reg) return false;
    if (chunk->code[entry_pc].operands[2] != 0) return false;    // numeric form
    if (chunk->code[back_edge_pc].opcode != OP_FOR_NEXT_LOOP) return false;
    if (chunk->code[back_edge_pc].operands[0] != for_var_reg) return false;

    int j_var = for_var_reg;
    int region_lo = esc_region_start(chunk, entry_pc);          // function start

    // locate the inner loop's FOR_INIT: the first one inside the body
    int fi_pc = -1;
    for (int pc = entry_pc + 1; pc < back_edge_pc; pc++) {
        if (chunk->code[pc].opcode == OP_FOR_INIT) { fi_pc = pc; break; }
    }
    if (fi_pc < 0) return false;                                 // no inner loop
    if (fi_pc - entry_pc - 1 > JIT_VEC_JAM_MAX_PRE) return false; // busy prologue

    int k_var   = chunk->code[fi_pc].operands[0];                // inner counter slot
    int kend_t  = chunk->code[fi_pc].operands[1];                // inner end temp
    int kstep_t = chunk->code[fi_pc].operands[2];                // inner step temp
    if (k_var == j_var || k_var < 0) return false;               // roles must be distinct

    // prologue: k-control triple, invariant prefix fetches, the lane hop and
    // any stable hops chained after it — each slot written at most once
    int pre_dst[JIT_VEC_JAM_MAX_PRE];
    int n_pre = 0;
    bool kf_const = false, kl_const = false;
    double kf_val = 0.0, kl_val = 0.0;
    int kf_src = -1, kl_src = -1;
    int rf_dst[JIT_VEC_JAM_BASES], rf_tbl[JIT_VEC_JAM_BASES],
        rf_key[JIT_VEC_JAM_BASES];
    int n_rf = 0;
    int lane_dst = -1;                                          // the j-keyed hop's dst
    int lane_base_slot = -1;                                    // its base slot
    bool lane_base_live = false;                                // base is a live-in
    int post_key[JIT_VEC_ROWCHAIN_HOPS];                       // stable hops after
    int post_dst[JIT_VEC_ROWCHAIN_HOPS];                        // the lane hop
    int post_n = 0;
    for (int pc = entry_pc + 1; pc < fi_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        if (inst->opcode != OP_LOAD_NUM_IMM && inst->opcode != OP_LOAD_NUM &&
            inst->opcode != OP_LOAD_CONST && inst->opcode != OP_MOVE &&
            inst->opcode != OP_TABLE_GET && inst->opcode != OP_TABLE_GET_NUM)
            return false;                                       // anything else bails
        for (int q = 0; q < n_pre; q++)
            if (pre_dst[q] == d) return false;                  // slot written twice
        if (n_pre >= JIT_VEC_JAM_MAX_PRE) return false;
        pre_dst[n_pre++] = d;

        // the inner-loop control triple resolves immediately
        if (d == k_var || d == kend_t || d == kstep_t) {
            if (d == kstep_t) {                                  // step must be literal 1
                double v;
                if (!vec_literal_value(chunk, inst, &v) || v != 1.0) return false;
            } else if (d == k_var) {                             // inner start
                double v;
                if (vec_literal_value(chunk, inst, &v)) {
                    kf_const = true; kf_val = v;
                } else if (inst->opcode == OP_MOVE) {
                    kf_src = inst->operands[1];
                } else return false;
            } else {                                             // inner end
                double v;
                if (vec_literal_value(chunk, inst, &v)) {
                    kl_const = true; kl_val = v;
                } else if (inst->opcode == OP_MOVE) {
                    kl_src = inst->operands[1];
                } else return false;
            }
            continue;
        }
        if (inst->opcode == OP_MOVE) return false;               // non-control copy
        if (inst->opcode != OP_TABLE_GET && inst->opcode != OP_TABLE_GET_NUM)
            return false;                                        // stray literal temp

        // a fetch: lane hop, post hop, or invariant prefix fetch
        if (b == j_var) {                                        // outer-keyed: lane
            if (lane_dst >= 0) return false;                     // only one lane hop
            if (b == k_var) return false;                        // distinct roles
            bool prior = false;                                  // base fetched here?
            for (int q = 0; q < n_rf; q++)
                if (rf_dst[q] == a) prior = true;
            if (!prior && !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a))
                return false;                                    // base not resolvable
            lane_dst = d;
            lane_base_slot = a;
            lane_base_live = !prior;                             // live-in or fetched
            continue;
        }
        if (b == k_var) return false;                            // key is inner counter
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, b))
            return false;                                        // key not invariant
        bool on_lane = (lane_dst >= 0 && a == lane_dst);         // chained on row_j?
        int post_idx = -1;
        for (int q = 0; q < post_n; q++)
            if (post_dst[q] == a) post_idx = q;
        if (on_lane || post_idx >= 0) {                          // a post hop
            if (lane_dst < 0) return false;                      // before the lane hop
            if (post_n >= JIT_VEC_ROWCHAIN_HOPS) return false;
            post_key[post_n] = b;
            post_dst[post_n] = d;
            post_n++;
            continue;
        }
        // invariant prefix fetch, rooted at a prior fetch or a stable slot
        bool prior = false;
        for (int q = 0; q < n_rf; q++)
            if (rf_dst[q] == a) prior = true;
        if (!prior && !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a))
            return false;                                        // base not resolvable
        if (n_rf >= JIT_VEC_JAM_BASES) return false;
        rf_dst[n_rf] = d; rf_tbl[n_rf] = a; rf_key[n_rf] = b;
        n_rf++;
    }
    if (lane_dst < 0) return false;                              // not a row-walk nest
    if (lane_dst == k_var || lane_dst == j_var) return false;
    if (kf_const &&
        (!(kf_val == (double)(long long)kf_val) ||
         kf_val < 1.0 || kf_val > 2147483647.0)) return false;   // bad literal start
    if (kl_const &&
        (!(kl_val == (double)(long long)kl_val) ||
         kl_val < -2147483647.0 || kl_val > 2147483647.0)) return false;
    if (!kf_const) {
        if (kf_src < 0) return false;
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kf_src)) return false;
    }
    if (!kl_const) {
        if (kl_src < 0) return false;
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kl_src)) return false;
    }
    if (kstep_t >= 0) {                                          // step temp resolved?
        bool has_step = false;
        for (int q = 0; q < n_pre; q++)
            if (pre_dst[q] == kstep_t) has_step = true;
        if (!has_step) return false;
    }
    for (int q = 0; q < n_rf; q++) {                             // fetches invariant
        if (rf_tbl[q] == j_var || rf_tbl[q] == k_var ||
            rf_key[q] == j_var || rf_key[q] == k_var) return false;
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, rf_tbl[q]) ||
            !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, rf_key[q]))
            return false;
    }

    // inner header: FOR_NEXT k, exiting into the (empty) outer tail
    int pc = fi_pc + 1;
    if (pc >= back_edge_pc) return false;
    if (chunk->code[pc].opcode != OP_FOR_NEXT) return false;
    if (chunk->code[pc].operands[0] != k_var) return false;
    if (chunk->code[pc].operands[2] != 0) return false;          // numeric form
    int kexit_pc = chunk->code[pc].operands[1];                  // tail begins here
    if (kexit_pc <= pc || kexit_pc > back_edge_pc) return false;
    if (kexit_pc != back_edge_pc) return false;                  // tail must be empty
    pc++;

    // inner body: a straight-line dag ending in the carried reduction
    int acc_slot = -1;                                          // carried accumulator
    int term_node = -1;                                         // summed dag tip
    bool jam_sub = false;                                       // acc = acc - term
    int body_end = kexit_pc - 1;                                // FOR_NEXT_LOOP k
    if (chunk->code[body_end].opcode != OP_FOR_NEXT_LOOP ||
        chunk->code[body_end].operands[0] != k_var) return false;
    int row_slot = post_n > 0 ? post_dst[post_n - 1] : lane_dst;
    int load_slot = -1;                                         // the k-load's dst
    for (; pc < body_end; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        switch (inst->opcode) {
            case OP_TABLE_GET: case OP_TABLE_GET_NUM: {
                if (b != k_var) return false;                   // k-indexed only
                if (a != row_slot) return false;                // reads the lane row
                if (load_slot >= 0) return false;               // only one load
                load_slot = d;
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) return false;
                plan->nodes[n].is_load = true;                   // row[k] element
                plan->nodes[n].src_tbl = a;                      // base slot
                break;
            }
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST: {
                double v;
                if (!vec_literal_value(chunk, inst, &v)) return false;
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) return false;
                plan->nodes[n].constant = true;
                plan->nodes[n].const_value = v;
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            case OP_NEG: {
                // the carried update: dest feeds back one of its operands
                if (acc_slot < 0 && (d == a || d == b)) {
                    if (pc != body_end - 1) return false;        // must be last op
                    if (inst->opcode != OP_ADD && inst->opcode != OP_SUB &&
                        inst->opcode != OP_ADD_IMM && inst->opcode != OP_SUB_IMM)
                        return false;                             // additive only
                    if (d == b && inst->opcode == OP_SUB) return false; // term-acc
                    acc_slot = d;
                    jam_sub = (inst->opcode == OP_SUB || inst->opcode == OP_SUB_IMM);
                    bool imm_term = (inst->opcode == OP_ADD_IMM ||
                                     inst->opcode == OP_SUB_IMM);
                    if (imm_term) {
                        term_node = add_node(plan, -1, OP_MOVE);
                        if (term_node < 0) return false;
                        plan->nodes[term_node].constant = true;
                        plan->nodes[term_node].const_value = (double)b;
                    } else {
                        int other = (d == a) ? b : a;             // the term slot
                        term_node = find_node(plan, other);
                        if (term_node < 0) return false;          // term unresolvable
                    }
                    break;
                }
                if (acc_slot >= 0) return false;                  // op after update
                if (d == k_var || d == j_var) return false;
                // plain arithmetic over a load/literal/stable operand
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) return false;
                JitVecNode* node = &plan->nodes[n];
                node->has_imm = (inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM ||
                                 inst->opcode == OP_MUL_IMM || inst->opcode == OP_DIV_IMM);
                node->imm = node->has_imm ? b : 0;
                if (inst->opcode != OP_NEG) {
                    node->lhs = nest_operand(plan, chunk, entry_pc, fi_pc,
                                             back_edge_pc, j_var, k_var, a);
                    if (!node->has_imm)
                        node->rhs = nest_operand(plan, chunk, entry_pc, fi_pc,
                                                 back_edge_pc, j_var, k_var, b);
                    if (node->lhs < 0 ||
                        (!node->has_imm && node->rhs < 0)) return false;
                } else {
                    node->lhs = nest_operand(plan, chunk, entry_pc, fi_pc,
                                             back_edge_pc, j_var, k_var, a);
                    if (node->lhs < 0) return false;
                }
                break;
            }
            default:
                return false;                                    // keep the scalar tiers
        }
    }
    if (acc_slot < 0 || term_node < 0 || load_slot < 0) return false;
    if (acc_slot == j_var || acc_slot == k_var || acc_slot == lane_dst) return false;

    // the accumulator must be CARRIED: never reseeded inside the prologue
    for (int q = 0; q < n_pre; q++)
        if (pre_dst[q] == acc_slot) return false;                // reseeded: jam instead

    // outer end bound: trace the j FOR_INIT end temp to its writer
    int jfi_pc = -1;
    for (int p = entry_pc - 1; p >= region_lo; p--) {
        if (chunk->code[p].opcode == OP_FOR_INIT &&
            chunk->code[p].operands[0] == j_var) { jfi_pc = p; break; }
    }
    if (jfi_pc < 0) return false;
    int jend_t = chunk->code[jfi_pc].operands[1];
    bool jend_const;
    double jend_val = 0.0;
    int jend_src;
    if (!jam_resolve_bound(chunk, region_lo, jfi_pc, jend_t,
                           &jend_const, &jend_val, &jend_src))
        return false;                                            // unstable end bound
    if (jend_const &&
        (!(jend_val == (double)(long long)jend_val) ||
         jend_val < -2147483647.0 || jend_val > 2147483647.0)) return false;
    if (!jend_const &&
        !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, jend_src))
        return false;                                            // end source clobbered

    // committed: publish the nest-reduce plan
    plan->shape = JIT_VECSHAPE_NEST_REDUCE;
    plan->jam_inner_var = k_var;
    plan->jam_k_first_const = kf_const;
    plan->jam_k_first_value = kf_val;
    plan->jam_k_first_slot = kf_src;
    plan->jam_k_last_const = kl_const;
    plan->jam_k_last_value = kl_val;
    plan->jam_k_last_slot = kl_src;
    plan->jam_acc_slot = acc_slot;
    plan->jam_sub = jam_sub;
    plan->jam_term_node = term_node;
    plan->jam_j_end_const = jend_const;
    plan->jam_j_end_value = jend_val;
    plan->jam_j_end_slot = jend_src;
    plan->jam_rowfetch_n = n_rf;
    for (int q = 0; q < n_rf; q++) {
        plan->jam_rowfetch[q].dst = rf_dst[q];
        plan->jam_rowfetch[q].tbl = rf_tbl[q];
        plan->jam_rowfetch[q].key = rf_key[q];
    }
    plan->nr_lane_base_live = lane_base_live;
    plan->nr_lane_base_slot = lane_base_slot;
    plan->nr_lane_dst = lane_dst;
    plan->nr_lane_post_n = post_n;
    for (int q = 0; q < post_n; q++)
        plan->nr_lane_post_key[q] = post_key[q];
    plan->nr_lane_row_slot = row_slot;
    plan->nr_term_slot = load_slot;
    plan->dst_tbl = -1;
    plan->acc_slot = acc_slot;                                   // dispatcher sync slot
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->store_rowbase = -1;
    plan->n_srcs = 0;
    plan->scalar_cost = 20;                                     // body cost model
    plan->vector_cost = 24;
    plan->n_min = 8;                                            // short nests stay scalar
    plan->ok = true;
    (void)exit_pc;
    return true;
}

// jam-build: the construction-phase analog of jam-reduce
#define JB_MAX_PRE 16
#define JB_MAX_JNODES 6

// true when the op encodes a branch or loop control
static bool jb_is_branch_op(Opcode op) {
    if (op == OP_JUMP || op == OP_JUMP_IF_FALSE || op == OP_FOR_NEXT ||
        op == OP_FOR_NEXT_LOOP || op == OP_TABLE_ITER_NEXT || op == OP_TABLE_ITER_NEXT_KV ||
        op == OP_JUMP_MATCH_NUM || op == OP_JUMP_MATCH_STR ||
        op == OP_JUMP_MATCH_BOOL || op == OP_JUMP_MATCH_NONE)
        return true;
    return op >= OP_JUMP_IF_EQ && op <= OP_JUMP_IF_GTE_IMM;
}

// true when `slot` is read after the loop exits
static bool jb_slot_read_after(BytecodeChunk* chunk, int exit_pc, int region_hi,
                               int slot) {
    for (int pc = exit_pc; pc < region_hi && pc < chunk->code_count; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0], a = inst->operands[1], b = inst->operands[2];
        if (jb_is_branch_op(inst->opcode)) {
            // match guards read their subject register even though they are control flow
            if ((inst->opcode == OP_JUMP_MATCH_NUM ||
                 inst->opcode == OP_JUMP_MATCH_STR ||
                 inst->opcode == OP_JUMP_MATCH_BOOL) &&
                a == slot)
                return true;
            continue;                                            // pcs, not slots
        }
        switch (inst->opcode) {
            case OP_FOR_INIT:            // counter write; end/step temps read
                if (a == slot || b == slot) return true;         // bounds read it
                if (d == slot) return false;                    // counter rewritten
                break;
            case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
                // builtin args travel the args stack (PUSH_ARG handles reads)
                if (d == slot) return false;                    // result rewrite
                break;
            case OP_AWAIT:               // dest write; source read
                if (a == slot) return true;                      // awaited value
                if (d == slot) return false;                     // result rewrite
                break;
            case OP_SWITCH_STR: case OP_SWITCH_NUM:
                if (d == slot) return true;                      // subject read
                break;
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_BOOL:
            case OP_LOAD_NONE: case OP_LOAD_CONST: case OP_NEW_TABLE:
            case OP_LOAD_TABLE: case OP_LOAD_GLOBAL:
                if (d == slot) return false;                    // rewritten first
                break;
            case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
            case OP_CONCAT: case OP_TABLE_APPEND:
            case OP_CALL: case OP_ASYNC_CALL:
                if (a == slot || b == slot) return true;         // read as source
                if (d == slot) return false;                     // rewritten
                break;
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
                if (a == slot || b == slot) return true;
                if (d == slot) return false;
                break;
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
            case OP_DIV_IMM: case OP_MOD_IMM:
                if (a == slot) return true;                      // b is an imm
                if (d == slot) return false;
                break;
            case OP_TABLE_GET: case OP_TABLE_GET_NUM:
            case OP_TABLE_GET_KEY_STR:
                if (a == slot || b == slot) return true;         // table/key read
                if (d == slot) return false;
                break;
            case OP_TABLE_GET_INT: case OP_TABLE_GET_CONST:
                if (a == slot) return true;                     // b is imm/pool
                if (d == slot) return false;
                break;
            case OP_TABLE_SET: case OP_TABLE_SET_NUM:
                if (d == slot || a == slot || b == slot) return true;
                break;
            case OP_TABLE_SET_INT: case OP_TABLE_SET_CONST:
                if (d == slot || b == slot) return true;         // a is imm/pool
                break;
            case OP_PUSH_ARG:
                if (d == slot) return true;                      // call argument
                break;
            case OP_RETURN:
                if (d == slot) return true;                      // return value
                break;
            case OP_STORE_GLOBAL:
                if (d == slot) return true;                      // global init
                break;
            default:
                if (d == slot || a == slot || b == slot) return true;
                break;                                          // conservative read
        }
    }
    return false;                                               // never read
}

// resolves a jam-build dag operand to a node
static int jb_operand(JitVecPlan* p, BytecodeChunk* chunk, int entry_pc,
                      int back_edge_pc, int j_var, const int* slot_owner,
                      const bool* lit_ok, const double* lit_val, int slot) {
    if (slot < 0 || slot >= 64) return -1;
    if (slot_owner[slot] >= 0) return slot_owner[slot];          // dag producer
    if (slot == j_var) {                                         // the outer counter
        int n = add_node(p, slot, OP_MOVE);
        if (n < 0) return -1;
        p->nodes[n].jb_is_j = true;
        return n;
    }
    if (lit_ok[slot]) {                                          // literal temp
        int n = add_node(p, slot, OP_MOVE);
        if (n < 0) return -1;
        p->nodes[n].constant = true;
        p->nodes[n].const_value = lit_val[slot];
        return n;
    }
    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, slot))
        return -1;                                              // written inside: no
    int n = add_node(p, slot, OP_MOVE);
    if (n < 0) return -1;
    p->nodes[n].is_livein = true;
    return n;
}

// tries the jam-build shape on the OUTER loop; fills plan and returns true
static bool vec_match_jam_build(BytecodeChunk* chunk, int entry_pc,
                               int back_edge_pc, int exit_pc, int for_var_reg,
                               int for_step_value, JitVecPlan* plan) {
    if (for_step_value != 1) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                      // ascending unit step
    if (back_edge_pc - entry_pc < 10) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);              // too small to be the nest
    if (chunk->code[entry_pc].opcode != OP_FOR_NEXT) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[entry_pc].operands[0] != for_var_reg) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[entry_pc].operands[2] != 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);    // numeric form
    if (chunk->code[back_edge_pc].opcode != OP_FOR_NEXT_LOOP) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[back_edge_pc].operands[0] != for_var_reg) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);

    int j_var = for_var_reg;
    int region_lo = esc_region_start(chunk, entry_pc);          // function start
    int region_hi = -1;                                          // function end
    {
        for (int p = entry_pc + 1; p < chunk->code_count; p++) {
            if (chunk->code[p].opcode == OP_RETURN ||
                chunk->code[p].opcode == OP_RETURN_NONE)
                { region_hi = p + 1; break; }
        }
        if (region_hi < 0) region_hi = chunk->code_count;
    }

    // locate the inner loop's FOR_INIT: the first one inside the body
    int fi_pc = -1;
    for (int pc = entry_pc + 1; pc < back_edge_pc; pc++) {
        if (chunk->code[pc].opcode == OP_FOR_INIT) { fi_pc = pc; break; }
    }
    if (fi_pc < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                 // no inner loop
    if (fi_pc - entry_pc - 1 > JB_MAX_PRE) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);         // busy prologue

    int k_var   = chunk->code[fi_pc].operands[0];                // inner counter slot
    int kend_t  = chunk->code[fi_pc].operands[1];                // inner end temp
    int kstep_t = chunk->code[fi_pc].operands[2];                // inner step temp
    if (k_var == j_var || k_var < 0 || kend_t < 0 || kstep_t < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);

    // prologue: hops, fresh row, creation store, control, per-j dag
    int hop_dst[JIT_VEC_ROWCHAIN_HOPS], hop_tbl[JIT_VEC_ROWCHAIN_HOPS];
    int hop_key[JIT_VEC_ROWCHAIN_HOPS];
    int n_hops = 0;
    int fresh_slot = -1;                                         // fresh row temp
    int base_slot = -1;                                          // hopless base slot
    bool seen_store = false;
    bool kf_const = false, kl_const = false;
    double kf_val = 0.0, kl_val = 0.0;
    int kf_src = -1, kl_src = -1;
    bool control_seen[3] = { false, false, false };              // k, kend, kstep
    int slot_owner[64];                                          // frame slot -> node
    bool lit_ok[64];                                             // literal temp slots
    double lit_val[64];                                          // their values
    for (int i = 0; i < 64; i++) { slot_owner[i] = -1; lit_ok[i] = false; }
    uint64_t written = 0;                                        // body-written slots

    for (int pc = entry_pc + 1; pc < fi_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        switch (inst->opcode) {
            case OP_TABLE_GET: case OP_TABLE_GET_NUM: {
                if (seen_store) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                    // no hops past the store
                if (b == j_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                    // not a creation shape
                if (n_hops >= JIT_VEC_ROWCHAIN_HOPS) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                if (n_hops == 0) {                               // chain root: frame table
                    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, a))
                        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                            // base table unstable
                } else {
                    if (a != hop_dst[n_hops - 1]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);  // chain break
                }
                if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, b))
                    do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                // key unstable
                if (b == k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                    // inner counter as key
                hop_dst[n_hops] = d; hop_tbl[n_hops] = a; hop_key[n_hops] = b;
                written |= 1ULL << (d & 63);
                n_hops++;
                break;
            }
            case OP_LOAD_TABLE: case OP_NEW_TABLE: {
                if (seen_store || fresh_slot >= 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0); // one fresh row
                fresh_slot = d;
                written |= 1ULL << (d & 63);
                break;
            }
            case OP_TABLE_SET: case OP_TABLE_SET_NUM: {
                if (seen_store || fresh_slot < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);  // store before fresh
                if (a != j_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                     // not counter-keyed
                if (b != fresh_slot) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);               // not the fresh row
                if (n_hops == 0) {                                // base from a frame slot
                    if (base_slot < 0) base_slot = d;            // first store fixes it
                    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, base_slot))
                        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                            // unstable base slot
                    if (d != base_slot) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);             // base mismatch
                } else if (d != hop_dst[n_hops - 1]) {
                    do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                // not the chain tip
                }
                seen_store = true;
                break;
            }
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
            case OP_MOVE: {
                double v;
                bool lit = vec_literal_value(chunk, inst, &v);
                if (d == k_var) {                                 // inner start
                    if (control_seen[0]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    control_seen[0] = true;
                    if (lit) { kf_const = true; kf_val = v; }
                    else if (inst->opcode == OP_MOVE) kf_src = a;
                    else do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                } else if (d == kend_t) {                         // inner end
                    if (control_seen[1]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    control_seen[1] = true;
                    if (lit) { kl_const = true; kl_val = v; }
                    else if (inst->opcode == OP_MOVE) kl_src = a;
                    else do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                } else if (d == kstep_t) {                        // inner step
                    if (control_seen[2]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    control_seen[2] = true;
                    if (!lit || v != 1.0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);           // literal unit step only
                } else if (inst->opcode == OP_MOVE) {
                    do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                // MOVE only for control
                }
                if (d >= 0 && d < 64) {
                    if (slot_owner[d] >= 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);        // overwrites a dag node
                    lit_ok[d] = false;                            // any LOAD re-seeds it
                    if (lit) { lit_ok[d] = true; lit_val[d] = v; }
                    written |= 1ULL << d;
                }
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            case OP_NEG: {
                if (d == k_var || d == kend_t || d == kstep_t) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                if (d < 0 || d >= 64) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                if (slot_owner[d] >= 0 || lit_ok[d]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0); // slot rewrite
                if (plan->n_nodes >= JIT_VEC_MAX_NODES) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                // a j-scalar node
                int n = add_node(plan, d, inst->opcode);
                if (n < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                JitVecNode* node = &plan->nodes[n];
                node->jb_jscalar = true;
                bool imm = (inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM ||
                            inst->opcode == OP_MUL_IMM || inst->opcode == OP_DIV_IMM);
                node->has_imm = imm;
                node->imm = imm ? b : 0;
                node->lhs = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                        j_var, slot_owner, lit_ok, lit_val, a);
                if (!imm && inst->opcode != OP_NEG)
                    node->rhs = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                            j_var, slot_owner, lit_ok, lit_val, b);
                if (node->lhs < 0 || (!imm && inst->opcode != OP_NEG &&
                                      node->rhs < 0)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                slot_owner[d] = n;
                written |= 1ULL << d;
                break;
            }
            default:
                do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                    // anything else bails
        }
    }
    if (!seen_store || fresh_slot < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);             // no creation store
    if (!control_seen[0] || !control_seen[1] || !control_seen[2])
        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                            // incomplete triple
    if (kf_const &&
        (!(kf_val == (double)(long long)kf_val) ||
         kf_val < 1.0 || kf_val > 2147483647.0)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);    // bad literal start
    if (kl_const &&
        (!(kl_val == (double)(long long)kl_val) ||
         kl_val < -2147483647.0 || kl_val > 2147483647.0)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (!kf_const) {
        if (kf_src < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kf_src)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    }
    if (!kl_const) {
        if (kl_src < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
        if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, kl_src)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    }
    // the chain's keys and tables must never collide with the counters
    for (int h = 0; h < n_hops; h++)
        if (hop_tbl[h] == j_var || hop_key[h] == j_var ||
            hop_tbl[h] == k_var || hop_key[h] == k_var)
            do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);

    // inner header: FOR_NEXT k, exiting exactly at the outer back edge
    int pc = fi_pc + 1;
    if (pc >= back_edge_pc) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[pc].opcode != OP_FOR_NEXT) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[pc].operands[0] != k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[pc].operands[2] != 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);          // numeric form
    int kexit_pc = chunk->code[pc].operands[1];                 // exits at the back edge
    if (kexit_pc != back_edge_pc) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                  // tail must be empty
    pc++;
    int body_end = kexit_pc - 1;                                 // FOR_NEXT_LOOP position
    if (body_end <= pc) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (chunk->code[body_end].opcode != OP_FOR_NEXT_LOOP ||
        chunk->code[body_end].operands[0] != k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);

    // inner body
    int b_hop = 0;                                               // matched hops so far
    int row_dst = -1;                                            // j-keyed fetch dst
    int k_node = -1;                                             // lone k-combining node
    bool k_on_lhs = false;
    for (; pc < body_end; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        switch (inst->opcode) {
            case OP_TABLE_GET: case OP_TABLE_GET_NUM: {
                if (row_dst >= 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                   // fetch after the row
                if (b == k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                     // k-keyed loads: no
                if (b == j_var) {                                 // the row fetch itself
                    if (b_hop != n_hops) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);            // chain incomplete
                    int base = n_hops > 0 ? hop_dst[n_hops - 1] : base_slot;
                    if (a != base) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                  // not the same base
                    if (d == j_var || d == k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    row_dst = d;
                    written |= 1ULL << (d & 63);
                    break;
                }
                // invariant hop: must match the prologue chain pairwise
                if (b_hop >= n_hops) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                // longer chain
                if (b_hop == 0) {
                    if (a != hop_tbl[0]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);            // different root
                } else {
                    if (a != hop_dst[b_hop - 1]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);    // chain break
                }
                if (b != hop_key[b_hop]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);            // different key
                hop_dst[b_hop] = d;                               // body dsts replace
                written |= 1ULL << (d & 63);
                b_hop++;
                break;
            }
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST: {
                // literal temp: recorded for the dag resolver
                if (d >= 0 && d < 64) {
                    double v;
                    if (!vec_literal_value(chunk, inst, &v)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    if (slot_owner[d] >= 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);        // overwrites a node
                    if (d == kend_t || d == kstep_t || d == row_dst) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    for (int h = 0; h < n_hops; h++)
                        if (hop_dst[h] == d) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);      // clobbers the chain
                    lit_ok[d] = true;
                    lit_val[d] = v;
                    written |= 1ULL << d;
                }
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            case OP_NEG: {
                if (d < 0 || d >= 64) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                if (d == k_var || d == kend_t || d == kstep_t) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                if (d == row_dst) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                   // clobbers the row
                for (int h = 0; h < n_hops; h++)
                    if (hop_dst[h] == d) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);            // clobbers the chain
                if (slot_owner[d] >= 0 || lit_ok[d]) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0); // slot rewrite
                if (plan->n_nodes >= JIT_VEC_MAX_NODES) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                bool imm = (inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM ||
                            inst->opcode == OP_MUL_IMM || inst->opcode == OP_DIV_IMM);
                bool lhs_k = (!imm && inst->opcode != OP_NEG && a == k_var);
                bool rhs_k = (!imm && inst->opcode != OP_NEG && b == k_var);
                if (lhs_k || rhs_k) {                             // k-combining tip
                    if (k_node >= 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                // at most one
                    if (lhs_k && rhs_k) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);             // k*k unsupported
                    k_on_lhs = lhs_k;
                    k_node = add_node(plan, d, inst->opcode);
                    if (k_node < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    JitVecNode* node = &plan->nodes[k_node];
                    node->has_imm = false;
                    int other = lhs_k ? b : a;                     // the non-k operand
                    node->lhs = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                            j_var, slot_owner, lit_ok, lit_val, other);
                    if (node->lhs < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);              // unresolvable inv
                    if (node->lhs == k_node) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);        // self-loop guard
                    node->rhs = -1;
                    slot_owner[d] = k_node;                       // the tip owns its slot
                    written |= 1ULL << d;
                } else {
                    int n = add_node(plan, d, inst->opcode);
                    if (n < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    JitVecNode* node = &plan->nodes[n];
                    node->jb_jscalar = true;
                    node->has_imm = imm;
                    node->imm = imm ? b : 0;
                    node->lhs = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                            j_var, slot_owner, lit_ok, lit_val, a);
                    if (!imm && inst->opcode != OP_NEG)
                        node->rhs = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                                j_var, slot_owner, lit_ok, lit_val, b);
                    if (node->lhs < 0 || (!imm && inst->opcode != OP_NEG &&
                                          node->rhs < 0)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
                    if (node->lhs == k_node || node->rhs == k_node)
                        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                            // k stays at the tip
                    slot_owner[d] = n;
                    written |= 1ULL << d;
                }
                break;
            }
            case OP_TABLE_SET: case OP_TABLE_SET_NUM: {          // the fill store
                if (row_dst < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                    // no row to store into
                if (d != row_dst) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                   // wrong store base
                if (a != k_var) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                     // not counter-keyed
                if (pc != body_end - 1) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);             // must be last op
                if (b == k_var) {                                 // row[k] = k
                    plan->jb_val_form = 1;
                    plan->jb_inv_node = -1;
                } else {
                    int vn = jb_operand(plan, chunk, entry_pc, back_edge_pc,
                                        j_var, slot_owner, lit_ok, lit_val, b);
                    if (vn < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                     // unresolvable value
                    if (k_node >= 0) {                            // combine form
                        if (vn != k_node) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);          // k-node off the tip
                        plan->jb_val_form = 2;
                        plan->jb_inv_node = plan->nodes[vn].lhs;
                        plan->nodes[vn].lhs = -1;                // consumed
                    } else {                                     // f(j) fill
                        plan->jb_val_form = 0;
                        plan->jb_inv_node = vn;
                    }
                }
                break;
            }
            default:
                do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                    // keep the scalar tiers
        }
    }
    if (row_dst < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                // no row fetch at all
    if (plan->jb_val_form == 2) {                                // validate the combine
        if (k_node < 0 || plan->jb_inv_node < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
        JitVecNode* kn = &plan->nodes[k_node];
        if (kn->op != OP_MUL && kn->op != OP_ADD &&
            kn->op != OP_SUB && kn->op != OP_DIV) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    } else if (plan->jb_val_form == 0 && plan->jb_inv_node < 0) {
        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    }

    // outer end bound: trace the j FOR_INIT end temp to its writer
    int jfi_pc = -1;
    for (int p = entry_pc - 1; p >= region_lo; p--) {
        if (chunk->code[p].opcode == OP_FOR_INIT &&
            chunk->code[p].operands[0] == j_var) { jfi_pc = p; break; }
    }
    if (jfi_pc < 0) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    int jend_t = chunk->code[jfi_pc].operands[1];
    bool jend_const;
    double jend_val = 0.0;
    int jend_src;
    if (!jam_resolve_bound(chunk, region_lo, jfi_pc, jend_t,
                           &jend_const, &jend_val, &jend_src))
        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                            // unstable end bound
    if (jend_const &&
        (!(jend_val == (double)(long long)jend_val) ||
         jend_val < -2147483647.0 || jend_val > 2147483647.0)) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);
    if (!jend_const &&
        !jam_slot_stable(chunk, entry_pc + 1, back_edge_pc, jend_src))
        do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                            // end source clobbered

    // nothing the kernel leaves stale may be read after the loop
    written &= ~((1ULL << (j_var & 63)) | (1ULL << (k_var & 63)));
    while (written) {
        int s = __builtin_ctzll(written);
        written &= written - 1;
        if (jb_slot_read_after(chunk, exit_pc, region_hi, s))
            do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);                                        // observable: decline
    }

    // committed: publish the jam-build plan
    plan->shape = JIT_VECSHAPE_JAM_BUILD;
    plan->jb_inner_var = k_var;
    plan->jb_k_first_const = kf_const;
    plan->jb_k_first_value = kf_val;
    plan->jb_k_first_slot = kf_src;
    plan->jb_k_last_const = kl_const;
    plan->jb_k_last_value = kl_val;
    plan->jb_k_last_slot = kl_src;
    plan->jb_j_end_const = jend_const;
    plan->jb_j_end_value = jend_val;
    plan->jb_j_end_slot = jend_src;
    plan->jb_n_hops = n_hops;
    for (int h = 0; h < n_hops; h++) {
        plan->jb_hop[h].dst = hop_dst[h];                        // final body dsts
        plan->jb_hop[h].tbl = hop_tbl[h];
        plan->jb_hop[h].key = hop_key[h];
    }
    plan->jb_base_slot = n_hops > 0 ? -1 : base_slot;
    plan->jb_n_jnodes = 0;
    for (int n = 0; n < plan->n_nodes && plan->jb_n_jnodes < JIT_VEC_MAX_NODES; n++)
        if (plan->nodes[n].jb_jscalar)
            plan->jb_jnode[plan->jb_n_jnodes++] = n;
    if (plan->jb_n_jnodes > JB_MAX_JNODES) do { if (getenv("JB_DBG")) fprintf(stderr, "[jb] reject line %d\n", __LINE__); return false; } while (0);        // emitter budget
    plan->jb_knode = (plan->jb_val_form == 2) ? k_node : -1;
    plan->jb_k_on_lhs = k_on_lhs;
    plan->dst_tbl = -1;
    plan->acc_slot = -1;
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->store_rowbase = -1;
    plan->n_srcs = 0;
    plan->scalar_cost = 20;
    plan->vector_cost = 24;
    plan->n_min = 8;
    plan->ok = true;
    (void)exit_pc;
    return true;
}

// classifies and validates the loop body; fills plan on success
void vec_analyze_loop(BytecodeChunk* chunk, int entry_pc, int back_edge_pc,
                      int exit_pc, int for_var_reg, int for_step_value,
                      JitVecPlan* plan) {
    vec_plan_reset(plan);

    // the escape shape is disjoint from the map/reduce family
    if (vec_match_escape(chunk, entry_pc, back_edge_pc, exit_pc,
                         for_var_reg, for_step_value, plan))
        return;

    // the jam-reduce nest covers a whole (outer, inner) loop pair at once
    if (vec_match_jam_reduce(chunk, entry_pc, back_edge_pc, exit_pc,
                             for_var_reg, for_step_value, plan))
        return;

    // the nest-reduce shape covers a carried-accumulator row walk instead
    vec_plan_reset(plan);                                    // jam may have left nodes
    if (vec_match_nest_reduce(chunk, entry_pc, back_edge_pc, exit_pc,
                             for_var_reg, for_step_value, plan))
        return;

    // the jam-build nest covers the construction-phase row-creation shape
    vec_plan_reset(plan);                                    // nest may have left nodes
    if (vec_match_jam_build(chunk, entry_pc, back_edge_pc, exit_pc,
                            for_var_reg, for_step_value, plan))
        return;

    // a counter with a known unit step is the only induction we support
    if (for_step_value != 1 && for_step_value != -1) return;

    if (back_edge_pc - entry_pc < 2) return;                // empty body

    int  store_pc = -1;                                     // TABLE_SET pc, if any
    int  guard_pc = -1;                                     // JUMP_IF inside the body
    int  guard_skip = -1;                                   // pc the guard jumps to
    int  cmp_pc = -1;                                       // producer of the guard operand
    int  acc_pc = -1;                                       // accumulator update
    int  hit_pc = -1;                                       // search hit producer
    int  break_jmp_pc = -1;                                 // JUMP to exit inside body
    int  cmp_dest = -1;                                     // slot holding the bool
    int  acc_slot = -1;
    int  hit_slot = -1;
    int  scalar_cost = 0;
    bool broken = false;
    bool store_bool = false;
    bool fused_guard = false;                        // guard came from a fused jump
    g_ensure_var_reg = for_var_reg;                  // counter is never a live-in

    for (int pc = entry_pc + 1; pc < back_edge_pc && !broken; pc++) {
        Instruction* inst = &chunk->code[pc];
        int d = inst->operands[0];
        int a = inst->operands[1];
        int b = inst->operands[2];
        scalar_cost += scalar_opcode_cost(inst->opcode);
        switch (inst->opcode) {
            case OP_FOR_NEXT_LOOP:
                break;                                       // back-edge marker

            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST: {
                if (guard_pc >= 0 && hit_pc < 0) { hit_pc = pc; hit_slot = d; break; }
                if (guard_pc >= 0 || store_pc >= 0) { broken = true; break; }
                if (find_node(plan, d) >= 0) { broken = true; break; }  // overwritten temp
                // pool constants never materialize as nodes
                if (inst->opcode != OP_LOAD_NUM_IMM) {
                    int cidx = inst->operands[1];
                    if (cidx >= 0 && cidx < chunk->const_count &&
                        chunk->constants[cidx].type == CONST_NUMBER)
                        break;                                // foldable literal temp
                }
                int i = add_node(plan, d, inst->opcode);
                if (i < 0) { broken = true; break; }
                plan->nodes[i].constant = true;              // value patched after the walk
                break;
            }

            case OP_MOVE: {
                if (guard_pc >= 0 && hit_pc < 0) {
                    // res = i (counter) or res = some temp slot
                    if (a == for_var_reg) { hit_pc = pc; hit_slot = d; break; }
                    int src = find_node(plan, a);
                    if (src >= 0 && acc_pc < 0 && store_pc < 0) { hit_pc = pc; hit_slot = d; break; }
                    broken = true; break;
                }
                if (guard_pc >= 0 || store_pc >= 0) { broken = true; break; }
                if (find_node(plan, d) >= 0) { broken = true; break; }
                int i = add_node(plan, d, inst->opcode);
                if (i < 0) { broken = true; break; }
                plan->nodes[i].lhs = find_node(plan, a);
                if (plan->nodes[i].lhs < 0) broken = true;
                break;
            }

            case OP_TABLE_GET_NUM: case OP_TABLE_GET: {
                if (b != for_var_reg) {
                    // invariant-keyed row fetch
                    if (guard_pc >= 0 || store_pc >= 0 || acc_pc >= 0 ||
                        hit_pc >= 0) { broken = true; break; }
                    if (find_node(plan, d) >= 0) { broken = true; break; }
                    if (!jam_slot_stable(chunk, entry_pc + 1, back_edge_pc - 1, b)
                        || b == for_var_reg) { broken = true; break; }
                    int base_node = -1;                    // prior hop?
                    for (int q = 0; q < plan->n_nodes; q++)
                        if (plan->nodes[q].is_rowbase &&
                            plan->nodes[q].slot == a) base_node = q;
                    if (base_node < 0) {                   // chain root: a
                        if (a == for_var_reg) { broken = true; break; }  // live-in
                        if (!jam_slot_stable(chunk, entry_pc + 1,
                                             back_edge_pc - 1, a))
                            { broken = true; break; }     // base not invariant
                    }
                    int i = add_node(plan, d, inst->opcode);
                    if (i < 0) { broken = true; break; }
                    plan->nodes[i].is_rowbase = true;
                    plan->nodes[i].rb_base_node = base_node;
                    plan->nodes[i].rb_key_slot = b;
                    plan->nodes[i].src_tbl = base_node < 0 ? a : -1;
                    break;
                }
                if (guard_pc >= 0) {
                    // only a search hit may load after the guard
                    if (store_pc >= 0 || acc_pc >= 0 || hit_pc >= 0) { broken = true; break; }
                    int i = add_node(plan, d, inst->opcode);
                    if (i < 0) { broken = true; break; }
                    plan->nodes[i].is_load = true;
                    plan->nodes[i].src_tbl = a;
                    hit_pc = pc;                      // the hit's value load
                    hit_slot = d;
                    break;
                }
                if (find_node(plan, d) >= 0) { broken = true; break; }
                int i = add_node(plan, d, inst->opcode);
                if (i < 0) { broken = true; break; }
                plan->nodes[i].is_load = true;
                int lb = -1;                       // base fetched via a chain?
                for (int q = 0; q < plan->n_nodes; q++)
                    if (plan->nodes[q].is_rowbase &&
                        plan->nodes[q].slot == a) lb = q;
                plan->nodes[i].rb_base_node = lb;  // -1: live-in frame table
                plan->nodes[i].src_tbl = lb < 0 ? a : -1; // table slot feeding the load
                plan->nodes[i].lhs = -1;
                break;
            }

            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_DIV_IMM:
            case OP_NEG: {
                if (guard_pc >= 0 || store_pc >= 0 || acc_pc >= 0) { broken = true; break; }
                if (d == for_var_reg) { broken = true; break; }   // counter mutation
                bool imm = (inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM ||
                            inst->opcode == OP_MUL_IMM || inst->opcode == OP_DIV_IMM);
                if (acc_pc < 0 && cmp_pc < 0 && find_node(plan, a) < 0) {
                    // candidate reduce: s = s + term, acc is live-in
                    if (d == a && !imm && inst->opcode != OP_NEG &&
                        (inst->opcode == OP_ADD || inst->opcode == OP_SUB)) {
                        acc_pc = pc; acc_slot = d; break;
                    }
                }
                if (find_node(plan, d) >= 0) { broken = true; break; }
                int i = add_node(plan, d, inst->opcode);
                if (i < 0) { broken = true; break; }
                JitVecNode* n = &plan->nodes[i];
                n->has_imm = imm;
                n->imm = imm ? b : 0;
                // fold pool-constant operands into the op (no node spent)
                double cv;
                if (find_node(plan, a) < 0 &&
                    pool_const_for_slot(chunk, entry_pc, pc, a, &cv)) {
                    n->lhs = -1; n->lhs_const = true; n->lhs_const_v = cv;
                } else {
                    n->lhs = ensure_operand(plan, a);            // live-in ok
                }
                if (imm || inst->opcode == OP_NEG) {
                    n->rhs = -1;
                } else if (find_node(plan, b) < 0 &&
                           pool_const_for_slot(chunk, entry_pc, pc, b, &cv)) {
                    n->rhs = -1; n->rhs_const = true; n->rhs_const_v = cv;
                } else {
                    n->rhs = ensure_operand(plan, b);            // live-in ok
                }
                if (n->lhs < 0 && !n->lhs_const) broken = true;
                else if (!imm && inst->opcode != OP_NEG && n->rhs < 0 && !n->rhs_const) broken = true;
                break;
            }

            case OP_CMP_LT: case OP_CMP_LTE: case OP_CMP_GT: case OP_CMP_GTE:
            case OP_CMP_EQ: case OP_CMP_NEQ:
            case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM: {
                if (cmp_pc >= 0 || store_pc >= 0 || acc_pc >= 0) { broken = true; break; }
                if (add_cmp_node(plan, chunk, entry_pc, pc, inst) < 0) { broken = true; break; }
                cmp_pc = pc;
                cmp_dest = d;
                break;
            }

            case OP_INC: case OP_DEC: {
                // the only tolerated form is cnt += 1 under the guard
                if (guard_pc < 0 || acc_pc >= 0 || d == for_var_reg) { broken = true; break; }
                acc_pc = pc;
                acc_slot = d;
                break;
            }

            case OP_TABLE_SET_NUM: case OP_TABLE_SET: {
                if (store_pc >= 0 || acc_pc >= 0) { broken = true; break; }
                if (a != for_var_reg) { broken = true; break; }  // counter-keyed stores only
                store_pc = pc;
                // resolve the stored value from the LAST definition of the value slot before the store
                {
                    int def_pc = -1;                        // last in-body writer of b
                    for (int q = entry_pc + 1; q < pc; q++) {
                        Instruction* qi = &chunk->code[q];
                        if (!vec_slot_defines(qi->opcode)) continue;
                        if (qi->operands[0] == b) def_pc = q;
                    }
                    if (def_pc >= 0) {                      // slot defined in the body
                        double cv;
                        if (vec_literal_value(chunk, &chunk->code[def_pc], &cv)) {
                            plan->store_value_node = -1;    // literal: fold inline
                            plan->fill_const = true;
                            plan->fill_const_value = cv;
                        } else if (find_node(plan, b) >= 0) {
                            plan->store_value_node = find_node(plan, b);  // computed temp
                        } else {
                            broken = true; break;           // writer the graph cannot model
                        }
                    } else if (find_node(plan, b) >= 0) {
                        plan->store_value_node = find_node(plan, b);      // pre-store producer
                    } else {
                        plan->store_value_node = ensure_operand(plan, b); // live-in scalar
                    }
                }
                store_bool = cmp_pc >= 0 && cmp_dest == b;   // t[i] = a[i] > b[i]
                if (plan->store_value_node < 0 && !plan->fill_const) broken = true;
                break;
            }

            case OP_JUMP: {
                int tgt = inst->operands[0];
                if (guard_pc >= 0 && hit_pc >= 0 && tgt == exit_pc)
                    break_jmp_pc = pc;                        // the break's jump
                else
                    broken = true;                            // any other control flow
                break;
            }

            case OP_POP_ITER:
                // break inside the guard pops the numeric iterator frame
                if (guard_pc >= 0 && hit_pc >= 0) break;
                broken = true;
                break;

            default: {
                if (op_is_cond_jump(inst->opcode)) {
                    if (guard_pc >= 0) { broken = true; break; }
                    if (inst->opcode == OP_JUMP_IF_FALSE) {
                        // explicit cmp + jump-on-false guard
                        if (cmp_pc < 0) { broken = true; break; }
                        if (inst->operands[1] != cmp_dest) { broken = true; break; }
                        guard_pc = pc;
                        guard_skip = inst->operands[0];
                        break;
                    }
                    // fused compare-jump
                    uint8_t pred;
                    if (!op_fused_pred_body(inst->opcode, &pred)) { broken = true; break; }
                    if (cmp_pc >= 0 || store_pc >= 0 || acc_pc >= 0 || hit_pc >= 0) {
                        // a producer cmp already ran or effects happened
                        if (guard_pc < 0 && cmp_pc >= 0) { broken = true; break; }
                    }
                    bool imm = (inst->opcode == OP_JUMP_IF_LT_IMM ||
                                inst->opcode == OP_JUMP_IF_LTE_IMM ||
                                inst->opcode == OP_JUMP_IF_GT_IMM ||
                                inst->opcode == OP_JUMP_IF_GTE_IMM ||
                                inst->opcode == OP_JUMP_IF_EQ_IMM ||
                                inst->opcode == OP_JUMP_IF_NEQ_IMM);
                    bool gok = true;                                 // body-order aware:
                    int lhs_node = cmp_operand(plan, chunk, entry_pc, pc,
                                               inst->operands[1], &gok);   // in-body literals
                    if (!gok || lhs_node < 0) { broken = true; break; }     // fold as constants
                    int rhs_node = -1;
                    if (!imm) {
                        rhs_node = cmp_operand(plan, chunk, entry_pc, pc,
                                               inst->operands[2], &gok);
                        if (!gok || rhs_node < 0) { broken = true; break; }
                    } else {
                        // immediate compare: synthesize a constant node
                        int cnode = add_node(plan, -1, OP_LOAD_NUM_IMM);
                        if (cnode < 0) { broken = true; break; }
                        plan->nodes[cnode].constant = true;
                        plan->nodes[cnode].const_value = (double)inst->operands[2];
                        rhs_node = cnode;
                    }
                    guard_pc = pc;
                    guard_skip = inst->operands[0];
                    plan->g_pred = pred;
                    plan->g_lhs_node = lhs_node;
                    plan->g_rhs_node = rhs_node;
                    plan->g_rhs_is_imm = false;
                    fused_guard = true;
                    break;
                }
                broken = true;                               // globals, strings, calls...
                break;
            }
        }
    }

    if (broken) return;

    // resolve constant-pool leaves now that every node exists
    for (int i = 0; i < plan->n_nodes; i++) {
        JitVecNode* n = &plan->nodes[i];
        if (n->is_livein) continue;                 // broadcast, no pool entry
        if (n->op == OP_LOAD_NUM_IMM) {
            // synthesized fused-guard immediates carry their value already
            if (n->slot < 0) continue;
            // immediate literal: the value is operands[1] of the producing instruction
            n->const_value = 0.0;
            for (int pc = entry_pc + 1; pc < back_edge_pc; pc++) {
                Instruction* inst = &chunk->code[pc];
                if (inst->opcode == OP_LOAD_NUM_IMM && inst->operands[0] == n->slot) {
                    n->const_value = (double)(int32_t)inst->operands[1];
                    break;
                }
            }
            continue;
        }
        if (n->op != OP_LOAD_NUM && n->op != OP_LOAD_CONST) continue;
        // locate the literal's pool index from the producing instruction
        int cidx = -1;
        for (int pc = entry_pc + 1; pc < back_edge_pc; pc++) {
            Instruction* inst = &chunk->code[pc];
            if ((inst->opcode == OP_LOAD_NUM || inst->opcode == OP_LOAD_CONST) &&
                inst->operands[0] == n->slot) { cidx = inst->operands[1]; break; }
        }
        if (cidx < 0 || cidx >= chunk->const_count) return;
        Constant* c = &chunk->constants[cidx];
        if (c->type != CONST_NUMBER) return;                 // bools/none are tagged
        n->const_value = c->number_value;
        n->constant = true;
    }
    // immediates folded from cmp operands become constant nodes
    if (cmp_pc >= 0 && !fused_guard) {
        Instruction* ci = &chunk->code[cmp_pc];
        int lhs_node = find_node(plan, ci->operands[1]);
        if (lhs_node < 0) return;
        int rhs_node = find_node(plan, ci->operands[2]);
        if (rhs_node < 0) {
            // the compared literal never got a node (const folded at emit)
            Instruction* ri = &chunk->code[cmp_pc];
            (void)ri;
            return;
        }
        plan->g_lhs_node = lhs_node;
        plan->g_rhs_node = rhs_node;
        plan->g_rhs_is_imm = false;
        uint8_t pred;
        if (!op_cmp_pred_true(ci->opcode, &pred)) return;
        plan->g_pred = pred;
    }

    // collect the distinct source tables in load order
    int n_srcs = 0;
    for (int i = 0; i < plan->n_nodes; i++) {
        JitVecNode* n = &plan->nodes[i];
        if (!n->is_load) continue;
        if (n->src_tbl < 0) continue;               // chain-based load: no frame src
        int t = n->src_tbl;
        bool seen = false;
        for (int k = 0; k < n_srcs; k++)
            if (plan->src_tbls[k] == t) { seen = true; break; }
        if (!seen) {
            if (n_srcs >= 2) return;                          // three distinct tables
            plan->src_tbls[n_srcs++] = t;
        }
    }
    plan->n_srcs = n_srcs;

    // row-chain validation: hops form trees rooted at live-in tables
    {
        int chain_hops[JIT_VEC_MAX_NODES];                    // per node hop depth
        for (int i = 0; i < plan->n_nodes; i++) {
            JitVecNode* n = &plan->nodes[i];
            chain_hops[i] = 0;
            if (!n->is_rowbase) continue;
            if (n->rb_base_node >= 0) {
                if (!plan->nodes[n->rb_base_node].is_rowbase)
                    return;                                  // base is not a hop
                chain_hops[i] = chain_hops[n->rb_base_node] + 1;
            }
            if (chain_hops[i] >= JIT_VEC_ROWCHAIN_HOPS) return;   // chain too deep
            if (n->rb_key_slot == for_var_reg) return;        // key is the counter
        }
        for (int i = 0; i < plan->n_nodes; i++) {
            JitVecNode* n = &plan->nodes[i];
            if (n->is_rowbase) continue;
            if (n->lhs >= 0 && plan->nodes[n->lhs].is_rowbase) return;
            if (n->rhs >= 0 && plan->nodes[n->rhs].is_rowbase) return;
        }
        if (plan->store_value_node >= 0 &&
            plan->nodes[plan->store_value_node].is_rowbase)
            return;                                            // storing a table
        // the counter induction only models whole ascending counters
        for (int i = 0; i < plan->n_nodes; i++)
            if (plan->nodes[i].is_counter && for_step_value == -1) return;
        // distinct chain rows feeding loads
        for (int i = 0; i < plan->n_nodes; i++) {
            JitVecNode* n = &plan->nodes[i];
            if (!n->is_load || n->rb_base_node < 0) continue;
            int dup = -1;
            for (int k = 0; k < plan->n_rb_loads; k++)
                if (plan->rb_load_node[k] == n->rb_base_node) dup = k;
            if (dup < 0) {
                if (plan->n_rb_loads >= 2) return;             // out of base gprs
                plan->rb_load_node[plan->n_rb_loads++] = n->rb_base_node;
            }
        }
        if (n_srcs + plan->n_rb_loads > 2) return;   // two base pointers total
    }

    // the guard consumes the last cmp
    plan->shape = -1;
    if (guard_pc >= 0) {
        if (store_pc >= 0) {                                 // guard must skip to the store
            if (guard_skip != store_pc && guard_skip != back_edge_pc) return;
            plan->shape = JIT_VECSHAPE_SELECT;
            plan->store_bool = store_bool;
        } else if (break_jmp_pc >= 0 && hit_pc >= 0) {
            if (guard_skip != break_jmp_pc && guard_skip != back_edge_pc) return;
            plan->shape = JIT_VECSHAPE_SEARCH;
        } else if (acc_pc >= 0 && hit_pc < 0) {
            if (guard_skip != acc_pc && guard_skip != back_edge_pc) return;
            if (chunk->code[acc_pc].opcode != OP_INC) return;
            plan->shape = JIT_VECSHAPE_COUNT;
        } else {
            return;                                          // guard with no visible effect
        }
    } else {
        if (store_pc >= 0) {
            if (plan->n_nodes == 0 || plan->fill_const) {
                plan->shape = JIT_VECSHAPE_FILL;             // t[i] = constant fill
                if (plan->store_value_node >= 0) return;     // live-in needs the node path
            } else {
                plan->shape = plan->n_srcs == 2 ? JIT_VECSHAPE_ZIP
                             : plan->n_srcs == 1 ? JIT_VECSHAPE_MAP
                                                 : JIT_VECSHAPE_FILL;
                // the stored value may be any non-cmp node
                int vn = plan->store_value_node;
                if (vn < 0) return;
                if (vn < plan->n_nodes && op_is_cmp(plan->nodes[vn].op)) return;
            }
            if (store_bool) return;                          // bool store needs the guard
        } else if (acc_pc >= 0) {
            Instruction* ai = &chunk->code[acc_pc];
            if (ai->opcode != OP_ADD) return;                // s = s + term only
            if (ai->operands[0] != acc_slot || ai->operands[1] != acc_slot)
                return;                                      // strict s = s + term
            plan->shape = JIT_VECSHAPE_REDUCE;
            int term = find_node(plan, ai->operands[2]);
            if (term < 0) return;
            plan->red_term_node = term;
        } else {
            return;                                          // pure reads, no effect
        }
    }

    // destination table and aliasing rules
    if (store_pc >= 0) {
        int dslot = chunk->code[store_pc].operands[0];
        int srb = -1;                             // store base via a chain?
        for (int q = 0; q < plan->n_nodes; q++)
            if (plan->nodes[q].is_rowbase && plan->nodes[q].slot == dslot) srb = q;
        if (srb >= 0) {
            plan->store_rowbase = srb;            // resolved once at entry
            plan->dst_tbl = -1;                   // not a live-in frame table
        } else {
            plan->dst_tbl = dslot;
        }
        bool dst_is_src = false;
        for (int k = 0; k < n_srcs; k++)
            if (plan->src_tbls[k] == plan->dst_tbl) dst_is_src = true;
        (void)dst_is_src;
        // only the truly ambiguous all-same zip needs lane-order reasoning
    } else {
        plan->dst_tbl = -1;
    }

    // select stores a bool directly: t[i] = a[i] > b[i]
    if (plan->shape == JIT_VECSHAPE_SELECT && plan->store_bool) {
        if (cmp_pc < 0) return;
        // the stored value must be the compare result
        if (chunk->code[store_pc].operands[2] != cmp_dest) return;
    }
    if (plan->shape == JIT_VECSHAPE_SELECT && !plan->store_bool) {
        // guarded plain store; the value node must predate the guard
        if (plan->store_value_node >= plan->n_nodes) return;
    }

    // search hit details
    if (plan->shape == JIT_VECSHAPE_SEARCH) {
        if (hit_slot < 0) return;
        plan->acc_slot = hit_slot;
        Instruction* hi = &chunk->code[hit_pc];
        if (hi->opcode == OP_MOVE && hi->operands[1] == for_var_reg) {
            plan->hit_kind = JIT_VECHIT_COUNTER;
        } else if (hi->opcode == OP_MOVE) {
            int src = find_node(plan, hi->operands[1]);
            if (src < 0) return;
            if (!plan->nodes[src].is_load) return;            // only loads are observable
            plan->hit_kind = JIT_VECHIT_LOAD;
            plan->hit_tbl = plan->nodes[src].src_tbl;
        } else if (hi->opcode == OP_TABLE_GET_NUM || hi->opcode == OP_TABLE_GET) {
            // direct hit load: r = a[i] right after the guard
            plan->hit_kind = JIT_VECHIT_LOAD;
            plan->hit_tbl = hi->operands[1];
        } else if (hi->opcode == OP_LOAD_NUM_IMM) {
            plan->hit_kind = JIT_VECHIT_CONST;
            plan->hit_const = (double)hi->operands[1];
        } else if (hi->opcode == OP_LOAD_NUM || hi->opcode == OP_LOAD_CONST) {
            int cidx = hi->operands[1];
            if (cidx < 0 || cidx >= chunk->const_count) return;
            Constant* c = &chunk->constants[cidx];
            if (c->type != CONST_NUMBER) return;
            plan->hit_kind = JIT_VECHIT_CONST;
            plan->hit_const = c->number_value;
        } else {
            return;
        }
    }

    // count accumulator bookkeeping
    if (plan->shape == JIT_VECSHAPE_COUNT || plan->shape == JIT_VECSHAPE_REDUCE) {
        if (acc_slot < 0) return;
        plan->acc_slot = acc_slot;
    }

    // profitability: vector chunks pay fused tag checks + loads + arith
    int n_loads = 0, n_arith = 0;
    for (int i = 0; i < plan->n_nodes; i++) {
        if (plan->nodes[i].is_load) n_loads++;
        else if (!plan->nodes[i].constant && op_is_vec_arith(plan->nodes[i].op)) n_arith++;
    }
    plan->vector_cost = 2 * 3 + n_loads + (store_pc >= 0 ? 1 : 0) + n_arith +
                        (plan->shape == JIT_VECSHAPE_REDUCE ? 2 : 0);
    plan->scalar_cost = scalar_cost > 0 ? scalar_cost : 1;
    if (plan->shape == JIT_VECSHAPE_SELECT || plan->shape == JIT_VECSHAPE_COUNT)
        plan->vector_cost += 2;                              // mask build + apply
    if (plan->shape == JIT_VECSHAPE_SEARCH)
        plan->vector_cost += 3;                              // mask + movmsk + branch

    // the back edge itself costs a compare and a jump per iteration
    plan->scalar_cost += 2;

    // require the 4-wide model to be strictly cheaper per element before committing
    int gain4 = plan->scalar_cost * 4 - plan->vector_cost;
    if (gain4 <= 0) return;
    plan->n_min = 32;

    plan->ok = true;
}