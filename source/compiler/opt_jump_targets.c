// source/compiler/opt_jump_targets.c
// Jump-target bitset used by peephole fusion and patching
// https://github.com/is-nobody/sinter-language
// MIT license

#include "codegen_internal.h"
#include <stdlib.h>
#include <string.h>

// follows a chain of unconditional jumps: while pc points at an OP_JUMP
int resolve_jump_target(CodeGenerator* cg, int pc) {
    for (int hop = 0; hop < 16; hop++) {
        if (pc < 0 || pc >= cg->chunk->code_count) break;
        Instruction* t = &cg->chunk->code[pc];
        if (t->opcode != OP_JUMP) break;             // not a plain unconditional jump
        int next = t->operands[0];
        if (next == 0 || next == pc) break;          // placeholder or self-loop
        pc = next;
    }
    return pc;
}

// records that `pc` is a jump target; grows the bitset on demand
void mark_jump_target(CodeGenerator* cg, int pc) {
    if (pc < 0) return;
    if (pc >= cg->jump_targets_cap) {
        int new_cap = cg->jump_targets_cap < 256 ? 256 : cg->jump_targets_cap;
        while (new_cap <= pc) new_cap *= 2;
        cg->jump_targets = (uint8_t*)realloc(cg->jump_targets, new_cap);
        memset(cg->jump_targets + cg->jump_targets_cap, 0,
               new_cap - cg->jump_targets_cap);
        cg->jump_targets_cap = new_cap;
    }
    cg->jump_targets[pc] = 1;
}

// true when some jump in the chunk targets `target` (O(1) lookup)
bool code_has_jump_to(CodeGenerator* cg, int target) {
    return target >= 0 && target < cg->jump_targets_cap &&
           cg->jump_targets[target] != 0;
}

// follow a target through a chain of unconditional jumps
static int thread_target(CodeGenerator* cg, int tgt) {
    for (int hop = 0; hop < 32; hop++) {
        if (tgt < 0 || tgt >= cg->chunk->code_count) break;
        Instruction* t = &cg->chunk->code[tgt];
        if (t->opcode != OP_JUMP) break;
        int next = t->operands[0];
        if (next == 0 || next == tgt) break;          // placeholder or self-loop
        tgt = next;
    }
    return tgt;
}

// retarget every jump whose destination is itself an unconditional jump
void thread_jumps(CodeGenerator* cg) {
    int n = cg->chunk->code_count;
    for (int pc = 0; pc < n; pc++) {
        Instruction* in = &cg->chunk->code[pc];
        int slot;
        if (op_has_pc_in_op0(in->opcode)) {
            slot = 0;
        } else if (in->opcode == OP_FOR_NEXT || in->opcode == OP_FOR_NEXT_LOOP) {
            slot = 1;
        } else if (in->opcode == OP_TABLE_ITER_NEXT || in->opcode == OP_TABLE_ITER_NEXT_KV) {
            slot = 2;
        } else {
            continue;
        }
        int tgt = in->operands[slot];
        int th  = thread_target(cg, tgt);
        if (th != tgt) {
            in->operands[slot] = th;
            mark_jump_target(cg, th);
        }
    }
    for (int i = 0; i < cg->chunk->const_count; i++) {
        Constant* c = &cg->chunk->constants[i];
        if (c->type == CONST_JUMP_TABLE) {
            for (int j = 0; j < c->jump_table.count; j++) {
                int old = c->jump_table.addresses[j];
                if (old < 0 || old >= n) continue;
                int th = thread_target(cg, old);
                if (th != old) {
                    c->jump_table.addresses[j] = th;
                    mark_jump_target(cg, th);
                }
            }
        }
        if (c->type == CONST_STR_SWITCH) {
            for (int j = 0; j <= c->str_switch.mask; j++) {
                int old = c->str_switch.entries[j].target;
                if (old < 0 || old >= n) continue;
                int th = thread_target(cg, old);
                if (th != old) {
                    c->str_switch.entries[j].target = th;
                    mark_jump_target(cg, th);
                }
            }
            int od = c->str_switch.default_pc;
            if (od >= 0 && od < n) {
                int th = thread_target(cg, od);
                if (th != od) { c->str_switch.default_pc = th; mark_jump_target(cg, th); }
            }
        }
        if (c->type == CONST_NUM_SWITCH) {
            for (int j = 0; j <= c->num_switch.mask; j++) {
                int old = c->num_switch.entries[j].target;
                if (old < 0 || old >= n) continue;
                int th = thread_target(cg, old);
                if (th != old) {
                    c->num_switch.entries[j].target = th;
                    mark_jump_target(cg, th);
                }
            }
            int od = c->num_switch.default_pc;
            if (od >= 0 && od < n) {
                int th = thread_target(cg, od);
                if (th != od) { c->num_switch.default_pc = th; mark_jump_target(cg, th); }
            }
        }
    }
}