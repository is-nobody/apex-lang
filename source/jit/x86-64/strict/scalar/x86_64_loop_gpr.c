// source/jit/x86-64/strict/scalar/x86_64_loop_gpr.c
// GPR integer-loop emitter for Sinter Language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"

// add dst, src (r64)
static void gpr_emit_add_r64(CodeBuf* cb, int dst, int src) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0) | ((dst >= 8) ? 0x01 : 0);
    emit_u8(cb, rex); emit_u8(cb, 0x01);
    emit_u8(cb, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// sub dst, src (r64)
static void gpr_emit_sub_r64(CodeBuf* cb, int dst, int src) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0) | ((dst >= 8) ? 0x01 : 0);
    emit_u8(cb, rex); emit_u8(cb, 0x29);
    emit_u8(cb, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

// inc reg / dec reg (r64)
static void gpr_emit_inc_r64(CodeBuf* cb, int reg) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    emit_u8(cb, 0xFF);
    emit_u8(cb, 0xC0 | (reg & 7));
}
static void gpr_emit_dec_r64(CodeBuf* cb, int reg) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    emit_u8(cb, 0xFF);
    emit_u8(cb, 0xC8 | (reg & 7));
}

// neg reg (r64)
static void gpr_emit_neg_r64(CodeBuf* cb, int reg) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    emit_u8(cb, 0xF7);
    emit_u8(cb, 0xD8 | (reg & 7));                                 // /3 = neg
}

// add reg, imm32 (imm8 form when it fits)
static void gpr_emit_add_r64_imm(CodeBuf* cb, int reg, int32_t imm) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    if (imm >= -128 && imm <= 127) {
        emit_u8(cb, 0x83); emit_u8(cb, 0xC0 | (reg & 7));          // /0 = add
        emit_u8(cb, (uint8_t)imm);
    } else {
        emit_u8(cb, 0x81); emit_u8(cb, 0xC0 | (reg & 7));          // /0 = add
        emit_i32(cb, imm);
    }
}

// sub reg, imm32 (imm8 form when it fits)
static void gpr_emit_sub_r64_imm(CodeBuf* cb, int reg, int32_t imm) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    if (imm >= -128 && imm <= 127) {
        emit_u8(cb, 0x83); emit_u8(cb, 0xE8 | (reg & 7));          // /5 = sub
        emit_u8(cb, (uint8_t)imm);
    } else {
        emit_u8(cb, 0x81); emit_u8(cb, 0xE8 | (reg & 7));          // /5 = sub
        emit_i32(cb, imm);
    }
}

// cmp reg, imm32 (imm8 form when it fits)
static void gpr_emit_cmp_r64_imm(CodeBuf* cb, int reg, int32_t imm) {
    emit_u8(cb, 0x48 | ((reg >= 8) ? 0x01 : 0));
    if (imm >= -128 && imm <= 127) {
        emit_u8(cb, 0x83); emit_u8(cb, 0xF8 | (reg & 7));          // /7 = cmp
        emit_u8(cb, (uint8_t)imm);
    } else {
        emit_u8(cb, 0x81); emit_u8(cb, 0xF8 | (reg & 7));          // /7 = cmp
        emit_i32(cb, imm);
    }
}

// cvtsi2sd xmm, r64 — the only sse instruction this tier emits
static void gpr_emit_cvtsi2sd(CodeBuf* cb, int xmm, int reg) {
    uint8_t rex = 0x48 | ((xmm >= 8) ? 0x04 : 0) | ((reg >= 8) ? 0x01 : 0);
    emit_u8(cb, 0xF2); emit_u8(cb, rex);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x2A);
    emit_u8(cb, 0xC0 | ((xmm & 7) << 3) | (reg & 7));
}

// true when the opcode is one of the supported integer value operations
static bool gpr_op_whitelisted(Opcode op) {
    switch (op) {
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
        case OP_MOVE: case OP_NEG:
        case OP_ADD: case OP_SUB:
        case OP_ADD_IMM: case OP_SUB_IMM:
        case OP_INC: case OP_DEC:
            return true;                                           // pure integer arith
        default:
            return false;                                          // mixes domains: reject
    }
}

// plan-slot index of a bytecode slot, or -1
static int gpr_slot_find(const JitGprLoopPlan* p, int slot) {
    for (int i = 0; i < p->n_slots; i++)
        if (p->slots[i] == slot) return i;
    return -1;
}

// appends a bytecode slot to the plan, or -1 when the pocket set is full
static int gpr_slot_add(JitGprLoopPlan* p, int slot) {
    int found = gpr_slot_find(p, slot);
    if (found >= 0) return found;
    if (p->n_slots >= JIT_GPR_MAX_SLOTS) return -1;
    p->slots[p->n_slots] = (uint8_t)slot;
    p->live_in[p->n_slots] = 0;
    return p->n_slots++;
}

// integer value of a constant load, or false when not an exact integer
static bool gpr_const_int(JITContext* ctx, Instruction* inst, int64_t* out) {
    if (inst->opcode == OP_LOAD_NUM_IMM) {                         // inline int32 literal
        *out = (int64_t)inst->operands[1];
        return true;
    }
    int cidx = inst->operands[1];                                  // constant pool entry
    if (cidx < 0 || cidx >= ctx->chunk->const_count) return false;
    if (ctx->chunk->constants[cidx].type != CONST_NUMBER) return false;
    double d = ctx->chunk->constants[cidx].number_value;
    if (!(d >= -9007199254740992.0 && d <= 9007199254740992.0)) return false;  // |v| <= 2^53
    int64_t v = (int64_t)d;
    if ((double)v != d) return false;                              // fractional: reject
    *out = v;
    return true;
}

// builds the shared plan for a loop; returns true when the loop qualifies
static bool gpr_build_plan(JITContext* ctx, JitLoopInfo* info) {
    BytecodeChunk* chunk = ctx->chunk;
    JitGprLoopPlan* p = &info->gpr;
    memset(p, 0, sizeof(*p));
    p->counter_idx = JIT_GPR_BAD_IDX;
    p->bound_idx   = JIT_GPR_BAD_IDX;
    p->walker_idx  = JIT_GPR_BAD_IDX;

    if (info->kind != JIT_LOOP_NUMERIC_FOR &&
        info->kind != JIT_LOOP_CONDITION) return false;
    if (info->uses_globals || info->has_basic_ops) return false;
    if (info->table.used || info->vec_only) return false;
    if (info->owned_writes || info->ref_writes ||
        info->tagged_slots || info->escape_slots) return false;

    int entry = info->entry_pc;
    int back  = info->back_edge_pc;
    if (back - entry < 2) return false;

    // entry shape
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        if (info->for_step_value == 0) return false;
        if (info->for_var_reg < 0 || info->for_end_reg < 0 ||
            info->for_var_reg >= 64 || info->for_end_reg >= 64) return false;
        if (info->for_var_body_written) return false;
        if (info->written_slots & (1ULL << info->for_end_reg))     // body rewrites the bound:
            return false;
                                                                    // the interpreter's private end
        p->kind = 0;
        p->step_imm = info->for_step_value;
    } else {
        Instruction* e = &chunk->code[entry];
        Opcode op = e->opcode;
        bool reg_reg = (op == OP_JUMP_IF_LT || op == OP_JUMP_IF_GT ||
                        op == OP_JUMP_IF_LTE || op == OP_JUMP_IF_GTE);
        bool reg_imm = (op == OP_JUMP_IF_LT_IMM || op == OP_JUMP_IF_GT_IMM ||
                        op == OP_JUMP_IF_LTE_IMM || op == OP_JUMP_IF_GTE_IMM);
        if (!reg_reg && !reg_imm) return false;
        p->kind = reg_imm ? 2 : 1;
        p->entry_op = (uint8_t)op;
        p->bound_imm = reg_imm ? e->operands[2] : 0;
        if (e->operands[1] < 0 || e->operands[1] >= 64) return false;
        if (reg_reg && (e->operands[2] < 0 || e->operands[2] >= 64)) return false;
        if (reg_reg && e->operands[1] == e->operands[2]) return false;
    }

    // body whitelist pass
    int n_body = 0;
    for (int pc = entry + 1; pc < back; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (!gpr_op_whitelisted(inst->opcode)) return false;
        int64_t cval = 0;                                          // non-integer op rejects the loop
        if ((inst->opcode == OP_LOAD_NUM || inst->opcode == OP_LOAD_CONST) &&
            !gpr_const_int(ctx, inst, &cval)) return false;
        if (inst->operands[0] < 0 || inst->operands[0] >= 64) return false;
        if (inst->opcode == OP_MOVE || inst->opcode == OP_NEG ||
            inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM) {
            if (inst->operands[1] < 0 || inst->operands[1] >= 64) return false;
        } else if (inst->opcode == OP_ADD || inst->opcode == OP_SUB) {
            if (inst->operands[1] < 0 || inst->operands[1] >= 64) return false;
            if (inst->operands[2] < 0 || inst->operands[2] >= 64) return false;
        }
        if (++n_body > JIT_GPR_MAX_OPS) return false;
    }

    // slot collection
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        p->counter_idx = (uint8_t)gpr_slot_add(p, info->for_var_reg);
        p->bound_idx   = (uint8_t)gpr_slot_add(p, info->for_end_reg);
        if (p->counter_idx == JIT_GPR_BAD_IDX || p->bound_idx == JIT_GPR_BAD_IDX)
return false;
    } else {
        Instruction* e = &chunk->code[entry];
        p->walker_idx = (uint8_t)gpr_slot_add(p, e->operands[1]);
        if (p->walker_idx == JIT_GPR_BAD_IDX) return false;
        if (p->kind == 1) {
            p->bound_idx = (uint8_t)gpr_slot_add(p, e->operands[2]);
            if (p->bound_idx == JIT_GPR_BAD_IDX) return false;
        }
    }

    // record the surviving instructions in pc order (d/a/b become plan
    // indices during the fill below; this pass only keeps the pointers)
    Instruction* rec[JIT_GPR_MAX_OPS];
    int n_rec = 0;
    for (int pc = entry + 1; pc < back; pc++)
        rec[n_rec++] = &chunk->code[pc];

    // slot membership for every mentioned operand
    for (int i = 0; i < n_rec; i++) {
        Instruction* inst = rec[i];
        if (gpr_slot_add(p, inst->operands[0]) == -1) return false;
        if (inst->opcode == OP_MOVE || inst->opcode == OP_NEG ||
            inst->opcode == OP_ADD_IMM || inst->opcode == OP_SUB_IMM) {
            if (gpr_slot_add(p, inst->operands[1]) == -1) return false;
        } else if (inst->opcode == OP_ADD || inst->opcode == OP_SUB) {
            if (gpr_slot_add(p, inst->operands[1]) == -1) return false;
            if (gpr_slot_add(p, inst->operands[2]) == -1) return false;
        }
    }

    // live-in flags (gate-checked and seeded from the vm frame at entry)
    for (int i = 0; i < p->n_slots; i++)
        p->live_in[i] = (info->live_in & (1ULL << p->slots[i])) ? 1 : 0;

    // numeric-for counter and end are always live-in by construction
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        if (!(info->live_in & (1ULL << info->for_var_reg))) return false;
        if (!(info->live_in & (1ULL << info->for_end_reg))) return false;
    }

    // dead-store elimination (iterate to a fixed point)
    uint8_t used[JIT_GPR_MAX_OPS];                                 // 1: op survives
    for (int i = 0; i < n_rec; i++) used[i] = 1;
    for (int round = 0; round < JIT_GPR_MAX_OPS + 2; round++) {
        uint64_t read_mask = 0;                                    // slots still read by live ops
        for (int i = 0; i < n_rec; i++) {
            if (!used[i]) continue;
            Instruction* inst = rec[i];
            switch (inst->opcode) {
                case OP_MOVE: case OP_NEG:
                case OP_ADD_IMM: case OP_SUB_IMM:
                    read_mask |= 1ULL << inst->operands[1];
                    break;
                case OP_ADD: case OP_SUB:
                    read_mask |= 1ULL << inst->operands[1];
                    read_mask |= 1ULL << inst->operands[2];
                    break;
                case OP_INC: case OP_DEC:
                    read_mask |= 1ULL << inst->operands[0];        // read-modify-write
                    break;
                default:
                    break;                                         // pure producers read nothing
            }
        }
        if (info->kind == JIT_LOOP_CONDITION)                      // the entry compare reads
            read_mask |= 1ULL << chunk->code[entry].operands[1];   // the walker (and bound)
        bool changed = false;
        for (int i = 0; i < n_rec; i++) {
            if (!used[i]) continue;
            int d = rec[i]->operands[0];
            bool dead = !(read_mask & (1ULL << d)) &&
                        !(info->live_out & (1ULL << d)) &&
                        !(info->kind == JIT_LOOP_NUMERIC_FOR && d == info->for_var_reg);
            if (dead) { used[i] = 0; changed = true; }
        }
        if (!changed) break;
    }

    // condition-loop walker validation
    if (info->kind == JIT_LOOP_CONDITION) {
        Instruction* e = &chunk->code[entry];
        int walker = e->operands[1];
        int writes = 0;
        Instruction* writer = NULL;
        for (int i = 0; i < n_rec; i++) {
            if (!used[i]) continue;
            if (rec[i]->operands[0] != walker) continue;
            writes++;
            writer = rec[i];
        }
        if (writes != 1) return false;
        switch (writer->opcode) {                                  // constant slope required so the
            case OP_ADD_IMM: p->slope =  writer->operands[2]; break;  // gate can compute a trip count
            case OP_SUB_IMM: p->slope = -writer->operands[2]; break;
            case OP_INC:     p->slope =  1; break;
            case OP_DEC:     p->slope = -1; break;
            default: return false;
        }
        if (p->slope == 0) return false;
        if (p->kind == 1) {                                        // the bound must stay invariant
            int bound = e->operands[2];
            for (int i = 0; i < n_rec; i++)
                if (used[i] && rec[i]->operands[0] == bound) return false;
        }
    }

    // degree analysis: prove value growth is polynomial of degree <= 3
    {
        int deg[JIT_GPR_MAX_SLOTS];
        for (int i = 0; i < p->n_slots; i++) deg[i] = 0;
        if (info->kind == JIT_LOOP_NUMERIC_FOR)                    // counter: start + k*step
            deg[p->counter_idx] = 1;

        int rounds = 2 * n_rec + 4;
        bool converged = false;
        for (int r = 0; r < rounds && !converged; r++) {
            bool changed = false;
            for (int i = 0; i < n_rec; i++) {
                if (!used[i]) continue;
                Instruction* inst = rec[i];
                int d = gpr_slot_find(p, inst->operands[0]);
                if (d < 0) continue;
                bool accumulates = false;                          // op reads its own dest
                int m = 0;                                         // max degree of the true inputs,
                switch (inst->opcode) {                            // EXCLUDING the accumulator itself
                    case OP_MOVE: case OP_NEG: {                  // (its old value enters the
                        int sa = gpr_slot_find(p, inst->operands[1]);  // summation, and the +1 below
                        m = (sa >= 0 && sa != d) ? deg[sa] : 0;   // already charges for that)
                        accumulates = (sa == d);
                        break;
                    }
                    case OP_ADD: case OP_SUB: {
                        int sa = gpr_slot_find(p, inst->operands[1]);
                        int sb = gpr_slot_find(p, inst->operands[2]);
                        m = 0;
                        if (sa >= 0 && sa != d) m = deg[sa];
                        if (sb >= 0 && sb != d && deg[sb] > m) m = deg[sb];
                        accumulates = (sa == d || sb == d);
                        break;
                    }
                    case OP_ADD_IMM: case OP_SUB_IMM: {
                        int sa = gpr_slot_find(p, inst->operands[1]);
                        m = (sa >= 0 && sa != d) ? deg[sa] : 0;
                        accumulates = (sa == d);
                        break;
                    }
                    case OP_INC: case OP_DEC:
                        m = 0;
                        accumulates = true;                        // d = d + 1
                        break;
                    default:
                        m = 0;                                     // constant loads
                        break;
                }
                int nd;
                if (accumulates)                                   // summation over iterations:
                    nd = m + 1;                                    // one extra degree per level
                else
                    nd = m;                                        // fresh value from inputs
                if (nd > deg[d]) { deg[d] = nd; changed = true; }
            }
            if (!changed) converged = true;
        }
        if (!converged) return false;
        for (int i = 0; i < p->n_slots; i++)
            if (deg[i] > 3) return false;
    }

    // fill the recorded ops
    p->n_ops = 0;
    for (int i = 0; i < n_rec; i++) {
        if (!used[i]) continue;                                    // dead store: dropped
        Instruction* inst = rec[i];
        JitGprLoopOp* o = &p->ops[p->n_ops++];
        o->op = (uint8_t)inst->opcode;
        o->d = (uint8_t)gpr_slot_find(p, inst->operands[0]);
        o->a = JIT_GPR_BAD_IDX;
        o->b = JIT_GPR_BAD_IDX;
        o->imm = 0;
        switch (inst->opcode) {
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST: {
                int64_t v = 0;
                if (!gpr_const_int(ctx, inst, &v)) return false;
                o->imm = (int32_t)v;                               // constant pools hold int53;
                if (v != (int64_t)(int32_t)v) return false;
                break;
            }
            case OP_MOVE: case OP_NEG:
            case OP_ADD_IMM: case OP_SUB_IMM:
                o->a = (uint8_t)gpr_slot_find(p, inst->operands[1]);
                o->imm = inst->operands[2];                        // imm arith only (0 for move/neg)
                break;
            case OP_ADD: case OP_SUB:
                o->a = (uint8_t)gpr_slot_find(p, inst->operands[1]);
                o->b = (uint8_t)gpr_slot_find(p, inst->operands[2]);
                break;
            case OP_INC: case OP_DEC:
                break;
            default:
return false;
        }
        if (o->d == JIT_GPR_BAD_IDX) return false;
    }

    p->built = 1;
    return true;
}

// exit jcc (signed) matching the interpreter's double compare on integers
static uint8_t gpr_exit_jcc(Opcode op) {
    switch (op) {
        case OP_JUMP_IF_LT:  case OP_JUMP_IF_LT_IMM:  return 0x8C;  // jl
        case OP_JUMP_IF_GT:  case OP_JUMP_IF_GT_IMM:  return 0x8F;  // jg
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_LTE_IMM: return 0x8E;  // jle
        case OP_JUMP_IF_GTE: case OP_JUMP_IF_GTE_IMM: return 0x8D;  // jge
        default:                                     return 0x8D;
    }
}

// emits one gpr integer loop variant
bool x86_64_emit_numeric_loop_gpr(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                                  JitLoopInfo* info, int step_sign, void** out_fn) {
    if (!info->gpr.built && !gpr_build_plan(ctx, info)) {
        info->gpr.built = 0;                                       // remember the rejection so the
        return false;                                              // sibling variant skips the rebuild
    }
    JitGprLoopPlan* p = &info->gpr;
    if (!p->built) return false;

    if (p->kind == 0) {                                            // numeric-for: literal step sign
        if (step_sign == 0) return false;
        if (step_sign > 0 && p->step_imm <= 0) return false;
        if (step_sign < 0 && p->step_imm >= 0) return false;
    }                                                              // condition loops: sign ignored

    if (cb->len + 512 + (size_t)p->n_ops * 48 > cb->cap)
        JIT_FATAL("code buffer too small for gpr loop at pc=%d", info->entry_pc);

    // pocket registers
    int pocket[JIT_GPR_MAX_SLOTS] =
        { X86_RBX, X86_R12, X86_R13, X86_R14, X86_R15, abi->globals_reg };

    int nregs = info->nregs;
    uint64_t writeback_mask = info->live_out;                      // owned writes cannot happen here
    int frame_slots = nregs;                                       // value slots (writeback staging)
    int save_slot = -1;                                            // frame_reg stash across helpers
    if (writeback_mask) { save_slot = frame_slots++; }
    int pocket_save[JIT_GPR_MAX_SLOTS];
    for (int i = 0; i < p->n_slots; i++) {                         // caller register saves
        pocket_save[i] = frame_slots++;
    }
    int base_frame = align16(8 * frame_slots);
    int frame_size = align16(base_frame + abi->frame_extra);

    align_loop_entry(cb);
    size_t mark = cb->len;                                         // entry point of this variant
    emit_prologue(cb, abi, frame_size, base_frame);

    for (int i = 0; i < p->n_slots; i++)                           // save every pocket's caller value
        x86_emit_store_r64_rbp(cb, pocket[i], x86_slot_disp(pocket_save[i]));

    for (int i = 0; i < p->n_slots; i++) {                         // seed live-ins as int64
        if (!p->live_in[i]) continue;                              // (the gate already proved each
        int s = p->slots[i];                                       // holds an exact integer)
        x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);    // xmm0 = regs[s]
        x86_emit_cvttsd2si_gpr64(cb, pocket[i], 0);                // pocket = (int64)xmm0
    }

    while (cb->len & 15) emit_u8(cb, 0x90);                        // align the hot loop head
    size_t loop_head = cb->len;

    size_t exit_patch;                                             // rel32 placeholder of the exit
    if (p->kind == 0) {                                            // numeric-for entry test
        x86_emit_cmp_r64(cb, pocket[p->counter_idx], pocket[p->bound_idx]);
        emit_u8(cb, 0x0F);
        emit_u8(cb, (p->step_imm > 0) ? 0x8F : 0x8C);              // jg / jl -> exit
        exit_patch = cb->len;
        emit_i32(cb, 0);
    } else {                                                       // condition entry test
        if (p->kind == 1)                                          // reg vs reg
            x86_emit_cmp_r64(cb, pocket[p->walker_idx], pocket[p->bound_idx]);
        else                                                       // reg vs immediate
            gpr_emit_cmp_r64_imm(cb, pocket[p->walker_idx], p->bound_imm);
        emit_u8(cb, 0x0F);
        emit_u8(cb, gpr_exit_jcc((Opcode)p->entry_op));
        exit_patch = cb->len;
        emit_i32(cb, 0);
    }

    for (int k = 0; k < p->n_ops; k++) {                           // body: pure gpr arithmetic
        JitGprLoopOp* o = &p->ops[k];
        int pd = pocket[o->d];
        int pa = (o->a == JIT_GPR_BAD_IDX) ? -1 : pocket[o->a];
        int pb = (o->b == JIT_GPR_BAD_IDX) ? -1 : pocket[o->b];
        switch ((Opcode)o->op) {
            case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
                x86_emit_mov_r64_imm_short(cb, pd, o->imm);        // mov pd, const
                break;
            case OP_MOVE:
                if (pd != pa) x86_emit_mov_r64_r64(cb, pd, pa);
                break;
            case OP_NEG:
                if (pd != pa) x86_emit_mov_r64_r64(cb, pd, pa);
                gpr_emit_neg_r64(cb, pd);
                break;
            case OP_ADD:
                if (o->d == o->a)      gpr_emit_add_r64(cb, pd, pb);
                else if (o->d == o->b) gpr_emit_add_r64(cb, pd, pa);  // commutative
                else { x86_emit_mov_r64_r64(cb, pd, pa); gpr_emit_add_r64(cb, pd, pb); }
                break;
            case OP_SUB:
                if (o->d == o->a) gpr_emit_sub_r64(cb, pd, pb);
                else { x86_emit_mov_r64_r64(cb, pd, pa); gpr_emit_sub_r64(cb, pd, pb); }
                break;
            case OP_ADD_IMM:
                if (o->d == o->a) gpr_emit_add_r64_imm(cb, pd, o->imm);
                else x86_emit_lea_r64_base(cb, pd, pa, o->imm);    // lea pd, [pa + imm]
                break;
            case OP_SUB_IMM:
                if (o->d == o->a) gpr_emit_sub_r64_imm(cb, pd, o->imm);
                else x86_emit_lea_r64_base(cb, pd, pa, -o->imm);   // lea pd, [pa - imm]
                break;
            case OP_INC: gpr_emit_inc_r64(cb, pd); break;
            case OP_DEC: gpr_emit_dec_r64(cb, pd); break;
            default:
                JIT_FATAL("gpr loop: unexpected opcode %d at pc=%d", o->op, info->entry_pc);
        }
    }

    if (p->kind == 0) {                                            // advance the integer counter
        int rc = pocket[p->counter_idx];
        if (p->step_imm == 1)      gpr_emit_inc_r64(cb, rc);
        else if (p->step_imm == -1) gpr_emit_dec_r64(cb, rc);
        else                        gpr_emit_add_r64_imm(cb, rc, p->step_imm);
    }

    emit_u8(cb, 0xE9);                                             // jmp loop_head
    {
        int32_t rel = (int32_t)loop_head - (int32_t)(cb->len + 4);
        emit_i32(cb, rel);
    }

    size_t exit_stub = cb->len;                                    // cold exit path
    {
        int32_t rel = (int32_t)exit_stub - (int32_t)(exit_patch + 4);
        memcpy(cb->buf + exit_patch, &rel, 4);
    }

    if (p->kind == 0) {                                            // counter = last valid index
        int rc = pocket[p->counter_idx];                           // (the gate guarantees >= 1 trip)
        if (p->step_imm == 1)      gpr_emit_dec_r64(cb, rc);
        else if (p->step_imm == -1) gpr_emit_inc_r64(cb, rc);
        else                        gpr_emit_sub_r64_imm(cb, rc, p->step_imm);
    }

    for (int i = 0; i < p->n_slots; i++) {                         // publish survivors as doubles
        int s = p->slots[i];
        if (s >= 64 || !(writeback_mask & (1ULL << s))) continue;
        gpr_emit_cvtsi2sd(cb, 0, pocket[i]);                       // xmm0 = (double)pocket
        x86_emit_movsd_store(cb, 0, x86_slot_disp(s));             // frame[s] = xmm0
    }

    {                                                              // writeback to the vm frame
        uint64_t m = writeback_mask;                               // (refcount-aware helpers,
        bool wb_saved = false;                                     //  identical to the double tier)
        while (m) {
            int s = __builtin_ctzll(m);
            m &= m - 1;
            if (s >= 64) break;
            emit_writeback_slot(cb, abi, ctx, info, s, save_slot, &wb_saved);
        }
    }

    for (int i = 0; i < p->n_slots; i++)                           // restore caller registers
        x86_emit_load_r64_rbp(cb, pocket[i], x86_slot_disp(pocket_save[i]));

    emit_leave_ret(cb, abi, base_frame);

    *out_fn = (void*)(cb->buf + mark);
    return true;
}