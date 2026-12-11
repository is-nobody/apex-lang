// source/jit/jit_vec_analysis.c
// Implementation of auto-vectorization pattern analysis for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#include "jit_vec.h"
#include <string.h>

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


// true when `slot` is produced by an in-body pool-constant load (LOAD_NUM or
// LOAD_CONST fetching a CONST_NUMBER); used to fold literals into consumers
// instead of spending a node register on them
static bool pool_const_for_slot(BytecodeChunk* chunk, int entry_pc, int back_pc,
                                int slot, double* out) {
    for (int pc = entry_pc + 1; pc < back_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        if ((inst->opcode == OP_LOAD_NUM || inst->opcode == OP_LOAD_CONST) &&
            inst->operands[0] == slot) {
            int cidx = inst->operands[1];
            if (cidx < 0 || cidx >= chunk->const_count) return false;
            Constant* c = &chunk->constants[cidx];
            if (c->type != CONST_NUMBER) return false;      // bools/none are tagged
            *out = c->number_value;
            return true;
        }
    }
    return false;
}

// materializes a node for `slot` when no in-body producer exists: the value is
// a live-in scalar (function parameter or outer variable), broadcast once
// before the chunk loop; returns the node index or -1 when the graph is full
// or the slot is the loop counter (the counter is NOT loop-invariant)
static int g_ensure_var_reg = -1000;            // counter slot, set per analysis

static int ensure_operand(JitVecPlan* p, int slot) {
    int n = find_node(p, slot);
    if (n >= 0) return n;                     // in-body producer exists
    if (slot < 0) return -1;
    if (slot == g_ensure_var_reg) return -1;  // counter value: reject outright
    n = add_node(p, slot, OP_MOVE);
    if (n < 0) return -1;
    p->nodes[n].is_livein = true;             // broadcast from the frame once
    return n;
}

// opcodes that can define a register slot inside an accepted body; the walk
// rejects every other writer before a store can be classified, so this set
// is exhaustive for the store-value resolution below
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

// rejects a comparison the emitter cannot lower; called after the operand nodes
// exist so immediates can be folded in as constants
static int add_cmp_node(JitVecPlan* p, Instruction* inst) {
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
    n->lhs = ensure_operand(p, a);                         // live-in ok
    n->rhs = imm ? -1 : ensure_operand(p, b);
    if (n->lhs < 0) return -1;                              // left operand missing
    if (!imm && n->rhs < 0) return -1;                      // right operand missing
    return i;
}

// classifies and validates the loop body; fills plan on success
void vec_analyze_loop(BytecodeChunk* chunk, int entry_pc, int back_edge_pc,
                      int exit_pc, int for_var_reg, int for_step_value,
                      JitVecPlan* plan) {
    memset(plan, 0, sizeof(*plan));
    plan->ok = false;
    plan->dst_tbl = -1;
    plan->acc_slot = -1;
    plan->hit_tbl = -1;
    plan->store_value_node = -1;
    plan->g_lhs_node = plan->g_rhs_node = -1;

    // a counter with a known unit step is the only induction we support; it
    // gives consecutive addresses and a computable trip count
    if (for_step_value != 1 && for_step_value != -1) return;

    if (back_edge_pc - entry_pc < 2) return;                // empty body

    int  store_pc = -1;                                     // TABLE_SET pc, if any
    int  guard_pc = -1;                                     // JUMP_IF inside the body
    int  guard_skip = -1;                                   // pc the guard jumps to
    int  cmp_pc = -1;                                        // producer of the guard operand
    int  acc_pc = -1;                                        // accumulator update
    int  hit_pc = -1;                                        // search hit producer
    int  break_jmp_pc = -1;                                  // JUMP to exit inside body
    int  cmp_dest = -1;                                       // slot holding the bool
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
                // pool constants never materialize as nodes: consumers fold
                // them inline, keeping the node budget for real work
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
                if (b != for_var_reg) { broken = true; break; }
                if (guard_pc >= 0) {
                    // only a search hit may load after the guard: r = a[i]
                    // right before the break; anything else bails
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
                plan->nodes[i].src_tbl = a;                  // table slot feeding the load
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
                    pool_const_for_slot(chunk, entry_pc, back_edge_pc, a, &cv)) {
                    n->lhs = -1; n->lhs_const = true; n->lhs_const_v = cv;
                } else {
                    n->lhs = ensure_operand(plan, a);            // live-in ok
                }
                if (imm || inst->opcode == OP_NEG) {
                    n->rhs = -1;
                } else if (find_node(plan, b) < 0 &&
                           pool_const_for_slot(chunk, entry_pc, back_edge_pc, b, &cv)) {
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
                if (add_cmp_node(plan, inst) < 0) { broken = true; break; }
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
                    // fused compare-jump: operands and sense come from the
                    // branch itself; the body runs when the compare is false
                    uint8_t pred;
                    if (!op_fused_pred_body(inst->opcode, &pred)) { broken = true; break; }
                    if (cmp_pc >= 0 || store_pc >= 0 || acc_pc >= 0 || hit_pc >= 0) {
                        // a producer cmp already ran or effects happened: the
                        // fused jump must be the first guarded op, so bail
                        if (guard_pc < 0 && cmp_pc >= 0) { broken = true; break; }
                    }
                    bool imm = (inst->opcode == OP_JUMP_IF_LT_IMM ||
                                inst->opcode == OP_JUMP_IF_LTE_IMM ||
                                inst->opcode == OP_JUMP_IF_GT_IMM ||
                                inst->opcode == OP_JUMP_IF_GTE_IMM ||
                                inst->opcode == OP_JUMP_IF_EQ_IMM ||
                                inst->opcode == OP_JUMP_IF_NEQ_IMM);
                    int lhs_node = ensure_operand(plan, inst->operands[1]);
                    if (lhs_node < 0) { broken = true; break; }
                    int rhs_node = -1;
                    if (!imm) {
                        rhs_node = ensure_operand(plan, inst->operands[2]);
                        if (rhs_node < 0) { broken = true; break; }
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
            // the compared literal never got a node (const folded at emit);
            // only load/const/livein nodes are comparable, so reject others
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

    // the guard consumes the last cmp; make sure no store happens before it
    // and that a guarded shape actually has its effect after the guard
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
        plan->dst_tbl = chunk->code[store_pc].operands[0];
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