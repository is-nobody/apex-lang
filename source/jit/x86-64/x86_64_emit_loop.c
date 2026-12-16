// source/jit/x86-64/x86_64_emit_loop.c
// Loop emitters for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm.h"
#include <stddef.h>
#include <string.h>

// hoists up to 4 loop-invariant array_part ptrs into callee-saved gprs; primary stays in rbx
static void assign_table_caches(JITContext* ctx, JitLoopInfo* info) {
    static const int cache_gprs[4] = { X86_R12, X86_R13, X86_R14, X86_R15 };
    info->n_cached_tables  = 0;                                      // no cached tables yet
    info->n_derived_caches = 0;                                      // no derived caches yet

    uint64_t invariant = info->live_in & ~info->written_slots;       // slots written nowhere in body
    if (info->table.slot >= 0 && !info->table.volatile_slot)
        invariant |= 1ULL << info->table.slot;                        // primary lives in rbx

    uint64_t candidates = info->live_in & ~info->written_slots;      // loop-invariant table slots
    for (int s = 0; s < JIT_MAX_SLOTS && (info->n_cached_tables + info->n_derived_caches) < 4; s++) {
        if (!(candidates & (1ULL << s))) continue;                   // must be loop-invariant
        if (s == info->table.slot) continue;                         // primary already in rbx
        JitSlotKind kind = info->live_in_kind[s];                    // expected slot kind
        if (kind != JIT_SLOT_TABLE && kind != JIT_SLOT_TABLE_ANY) continue;
        bool used_as_table = false;                                  // must be read as a table
        for (int pc = info->entry_pc; pc <= info->back_edge_pc && !used_as_table; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            int t = -1;                                              // table operand slot
            switch (inst->opcode) {
                case OP_TABLE_GET: case OP_TABLE_GET_NUM:
                case OP_TABLE_GET_INT: case OP_TABLE_GET_KEY_STR:
                    t = inst->operands[1]; break;                    // table is the first source
                case OP_TABLE_SET: case OP_TABLE_SET_NUM:
                case OP_TABLE_SET_INT: case OP_TABLE_SET_KEY_STR:
                    t = inst->operands[0]; break;                    // table is the destination
                default: break;
            }
            if (t == s) used_as_table = true;
        }
        if (!used_as_table) continue;
        int idx = info->n_cached_tables + info->n_derived_caches;    // next cache gpr slot
        int i = info->n_cached_tables++;
        info->cached_table_slot[i] = s;
        info->cached_table_gpr[i]  = cache_gprs[idx];
        invariant |= 1ULL << s;                                      // now s is a cached base too
    }

    for (int s = 0; s < JIT_MAX_SLOTS && (info->n_cached_tables + info->n_derived_caches) < 4; s++) {
        if (!(info->written_slots & (1ULL << s))) continue;         // must be written in body
        int write_pc = -1, write_count = 0;                          // locate the unique writer
        for (int pc = info->entry_pc; pc <= info->back_edge_pc; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            bool writes_s = false;                                   // does this write s?
            switch (inst->opcode) {
                case OP_TABLE_GET: case OP_TABLE_GET_NUM:
                case OP_TABLE_GET_INT: case OP_TABLE_GET_KEY_STR:
                case OP_MOVE: case OP_NEG: case OP_INC: case OP_DEC:
                case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
                case OP_LOAD_BOOL: case OP_LOAD_NONE:
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
                case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
                case OP_DIV_IMM: case OP_MOD_IMM:
                case OP_CMP_EQ: case OP_CMP_NEQ:
                case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
                case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
                case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:
                case OP_LOAD_GLOBAL:
                    writes_s = (inst->operands[0] == s);
                    break;
                default: break;
            }
            if (writes_s) { write_pc = pc; write_count++; }
        }
        if (write_count != 1 || write_pc < 0) continue;              // must have a single writer
        Instruction* prod = &ctx->chunk->code[write_pc];             // the single producer
        if (prod->opcode != OP_TABLE_GET_NUM && prod->opcode != OP_TABLE_GET) continue;
        int tbl = prod->operands[1], key = prod->operands[2];        // producer source operands
        if (!(invariant & (1ULL << tbl))) continue;                  // table must be invariant
        if (!(invariant & (1ULL << key))) continue;                  // key must be invariant
        int tbl_gpr = -1;                                            // locate the gpr holding tbl's array_part
        if (tbl == info->table.slot) tbl_gpr = X86_RBX;
        for (int i = 0; i < info->n_cached_tables; i++)
            if (info->cached_table_slot[i] == tbl) tbl_gpr = info->cached_table_gpr[i];
        if (tbl_gpr < 0) continue;
        bool read_as_value = false;                                  // s must be read only in table position
        for (int pc = info->entry_pc; pc <= info->back_edge_pc && !read_as_value; pc++) {
            if (pc == write_pc) continue;                            // skip the producer itself
            Instruction* inst = &ctx->chunk->code[pc];
            int d = inst->operands[0], a = inst->operands[1], b = inst->operands[2];
            switch (inst->opcode) {
                case OP_TABLE_GET: case OP_TABLE_GET_NUM:
                    if (b == s) read_as_value = true;                // key position is a value read
                    break;
                case OP_TABLE_GET_INT: case OP_TABLE_GET_KEY_STR:
                    break;                                           // a==s is fine, no other slot read
                case OP_TABLE_SET: case OP_TABLE_SET_NUM:
                    if (a == s || b == s) read_as_value = true;
                    break;
                case OP_TABLE_SET_INT:
                    if (b == s) read_as_value = true;
                    break;
                case OP_TABLE_SET_KEY_STR:
                    if (a == s) read_as_value = true;
                    break;
                case OP_MOVE: case OP_NEG:
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
                case OP_CMP_EQ: case OP_CMP_NEQ: case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
                case OP_CMP_LT: case OP_CMP_GT: case OP_CMP_LTE: case OP_CMP_GTE:
                case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ: case OP_JUMP_IF_EQ_NUM:
                case OP_JUMP_IF_NEQ_NUM: case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
                case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
                case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
                case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
                case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
                case OP_JUMP_IF_FALSE: case OP_CALL_1:
                    if (a == s || b == s) read_as_value = true;
                    break;
                case OP_CALL_2:
                    if (a == s || b == s || b + 1 == s) read_as_value = true;
                    break;
                case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
                case OP_DIV_IMM: case OP_MOD_IMM:
                case OP_INC: case OP_DEC:
                case OP_STORE_GLOBAL:
                    if (d == s || a == s) read_as_value = true;
                    break;
                case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:
                case OP_LOAD_BOOL: case OP_LOAD_NONE:
                case OP_JUMP: case OP_LOAD_GLOBAL:
                    break;                                           // pure writes / no reads
                default:
                    if (a == s || b == s || d == s) read_as_value = true;
                    break;
            }
        }
        if (read_as_value) continue;
        bool used_as_set_table = false;                              // used as SET's table operand?
        for (int pc = info->entry_pc; pc <= info->back_edge_pc && !used_as_set_table; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            switch (inst->opcode) {
                case OP_TABLE_SET: case OP_TABLE_SET_NUM:
                case OP_TABLE_SET_INT: case OP_TABLE_SET_KEY_STR:
                    if (inst->operands[0] == s) used_as_set_table = true;
                    break;
                default: break;
            }
        }
        if (used_as_set_table) continue;                             // derived write needs grown array_part
        int idx = info->n_cached_tables + info->n_derived_caches;    // next cache gpr slot
        int i = info->n_derived_caches++;
        info->derived_slot[i]        = s;
        info->derived_gpr[i]         = cache_gprs[idx];
        info->derived_src_gpr[i]     = tbl_gpr;
        info->derived_key_slot[i]    = key;
        info->derived_producer_pc[i] = write_pc;
        invariant |= 1ULL << s;                                      // now s is invariant too
    }
}

// scans the loop body for loop-invariant constants
static void stage_one_const(JitLoopInfo* info, uint64_t bits,
                            const int* pocket_gprs, bool* used) {
    for (int i = 0; i < info->n_staged_consts; i++)
        if (info->staged_const_bits[i] == bits) return;             // already staged
    if (info->n_staged_consts >= JIT_MAX_STAGED_CONSTS) return;      // pockets full
    for (int j = 0; j < 4; j++) {                                   // find a free gpr
        if (used[j]) continue;
        used[j] = true;
        info->staged_const_bits[info->n_staged_consts] = bits;       // record the immediate
        info->staged_const_gpr [info->n_staged_consts] = pocket_gprs[j];
        info->n_staged_consts++;
        return;
    }
}

// aligns the next loop entry to a 16-byte boundary
static void align_loop_entry(CodeBuf* cb) {
    while (cb->len & 15) emit_u8(cb, 0x90);                          // nop padding
}

// collector entry point, invoked once per emitted loop variant before the frame is sized
void x86_loop_stage_consts(JITContext* ctx, JitLoopInfo* info, int body_start,
                           int body_end, const int* extra_reserved, int n_extra) {
    static const int pocket_gprs[4] = { X86_R12, X86_R13, X86_R14, X86_R15 };
    bool used[4] = { false, false, false, false };                    // pockets already claimed
    for (int i = 0; i < info->n_cached_tables; i++)                   // cached array_part bases
        for (int j = 0; j < 4; j++)
            if (info->cached_table_gpr[i] == pocket_gprs[j]) used[j] = true;
    for (int i = 0; i < info->n_derived_caches; i++)                  // derived invariant bases
        for (int j = 0; j < 4; j++)
            if (info->derived_gpr[i] == pocket_gprs[j]) used[j] = true;
    if (info->for_var_gpr >= 0)                                      // integer loop counter
        for (int j = 0; j < 4; j++)
            if (info->for_var_gpr == pocket_gprs[j]) used[j] = true;
    for (int i = 0; i < n_extra; i++)                                // emitter-reserved gprs
        for (int j = 0; j < 4; j++)
            if (extra_reserved[i] == pocket_gprs[j]) used[j] = true;

    info->n_staged_consts = 0;                                       // fresh table per variant
    bool has_concat = false, has_const_key = false;
    for (int pc = body_start; pc < body_end; pc++) {                 // pass 1: string constants
        Instruction* inst = &ctx->chunk->code[pc];
        switch (inst->opcode) {
            case OP_LOAD_CONST: {                                     // boxed string constant
                int cidx = inst->operands[1];
                if (cidx >= 0 && cidx < ctx->chunk->const_count &&
                    ctx->chunk->constants[cidx].type == CONST_STRING) {
                    StringObject* s = (StringObject*)ctx->chunk->constants[cidx].cached_str;
                    stage_one_const(info, MAKE_STRING(s), pocket_gprs, used);
                }
                break;
            }
            case OP_TABLE_GET_CONST: {                                // interned key pointer
                int cidx = inst->operands[2];
                if (cidx >= 0 && cidx < ctx->chunk->const_count &&
                    ctx->chunk->constants[cidx].type == CONST_STRING)
                    stage_one_const(info, (uint64_t)(uintptr_t)
                        ctx->chunk->constants[cidx].cached_str, pocket_gprs, used);
                has_const_key = true;
                break;
            }
            case OP_TABLE_SET_CONST: {                               // interned key pointer
                int cidx = inst->operands[1];
                if (cidx >= 0 && cidx < ctx->chunk->const_count &&
                    ctx->chunk->constants[cidx].type == CONST_STRING)
                    stage_one_const(info, (uint64_t)(uintptr_t)
                        ctx->chunk->constants[cidx].cached_str, pocket_gprs, used);
                has_const_key = true;
                break;
            }
            case OP_TABLE_GET_KEY_STR:                                // fused prefix pointers
            case OP_TABLE_SET_KEY_STR: {
                int cidx = (int)((uint32_t)inst->operands[2] >> 16);
                if (cidx >= 0 && cidx < ctx->chunk->const_count &&
                    ctx->chunk->constants[cidx].type == CONST_STRING)
                    stage_one_const(info, (uint64_t)(uintptr_t)
                        ctx->chunk->constants[cidx].cached_str, pocket_gprs, used);
                break;
            }
            case OP_CALL_BUILTIN:                                    // builtin name pointer
            case OP_ASYNC_CALL_BUILTIN: {
                int cidx = inst->operands[1];
                if (cidx >= 0 && cidx < ctx->chunk->const_count &&
                    ctx->chunk->constants[cidx].type == CONST_STRING &&
                    ctx->chunk->constants[cidx].string_value)
                    stage_one_const(info, (uint64_t)(uintptr_t)
                        ctx->chunk->constants[cidx].string_value, pocket_gprs, used);
                break;
            }
            case OP_CONCAT:                                           // tag masks ride along
                has_concat = true;
                break;
            default: break;
        }
    }
    if (has_concat || has_const_key)                                 // pass 2: fixed tag masks
        stage_one_const(info, X86_TAG_MASK, pocket_gprs, used);
    if (has_concat)                                                  // string tag bits
        stage_one_const(info, X86_STR_CONST_BITS, pocket_gprs, used);
    if (has_const_key)                                                // table tag bits
        stage_one_const(info, X86_TABLE_BITS, pocket_gprs, used);
}

// spill dirty loop-carried slots & optional outputs on the forced-flush path
static void x86_cache_flush_back_edge(XmmCache* c, CodeBuf* cb,
                                      BytecodeChunk* chunk, int body_start,
                                      int back_edge, uint64_t writeback_mask) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = c->reg_slot[i];                                      // slot held in xmm<i>
        if (s < 0 || !c->slot_dirty[s]) continue;                    // empty or clean slot
        if (!slot_read_before_write(chunk, body_start, back_edge, s) &&
            !(writeback_mask & (1ULL << s))) continue;              // not loop-carried or needed after the loop
        x86_emit_movsd_store(cb, i, x86_slot_disp(s));               // spill to frame
    }
    x86_cache_clear(c);                                              // empty cache at back edge
}

// dispatch one loop body instruction through the category handlers
void emit_loop_body_instr(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                          XmmCache* cache, int pc, int const_slot, int save_slot,
                          JitLoopInfo* info, bool is_pure) {
    for (int i = 0; i < info->n_derived_caches; i++) {               // derived invariants?
        if (pc == info->derived_producer_pc[i]) return;              // producer handled by prologue
    }
    Instruction* inst = &ctx->chunk->code[pc];                       // current instruction

    X86LoopBodyState st;                                             // per-instruction state
    memset(&st, 0, sizeof(st));
    st.abi = abi;  st.ctx = ctx;  st.cb = cb;  st.cache = cache;
    st.info = info;  st.chunk = ctx->chunk;  st.pc = pc;
    st.is_pure = is_pure;
    st.const_slot = const_slot;  st.save_slot = save_slot;
    st.inst = inst;
    st.d = inst->operands[0];                                        // destination operand
    st.a = inst->operands[1];                                        // first source operand
    st.b = inst->operands[2];                                        // second source operand
    st.op = inst->opcode;                                            // opcode shorthand

    switch (st.op) {
        case OP_MOVE:                                                // reg-to-reg copy
        case OP_LOAD_CONST:                                          // scalar constant
        case OP_LOAD_NUM_IMM: case OP_LOAD_NUM:                      // numeric literals
        case OP_LOAD_BOOL: case OP_LOAD_NONE:                        // bool / none literals
        case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:                   // global access
            x86_loop_emit_move(&st);
            break;

        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:          // binary arithmetic
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:           // immediate arithmetic
        case OP_DIV_IMM: case OP_MOD_IMM: case OP_MOD:               // mod ops
        case OP_NEG: case OP_INC: case OP_DEC:                       // unary / in-place
        case OP_AND: case OP_OR:                                     // logical ops
            x86_loop_emit_arith(&st);
            break;

        case OP_CMP_EQ: case OP_CMP_EQ_NUM:                          // numeric compares
        case OP_CMP_NEQ: case OP_CMP_NEQ_NUM:
        case OP_CMP_LT: case OP_CMP_GT:
        case OP_CMP_LTE: case OP_CMP_GTE:
            x86_loop_emit_cmp(&st);
            break;

        case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:              // direct calls
        case OP_PUSH_ARG:                                            // vm helper calls
        case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
            x86_loop_emit_call(&st);
            break;

        case OP_TABLE_GET: case OP_TABLE_GET_NUM:                    // table reads
        case OP_TABLE_GET_INT:
        case OP_TABLE_SET: case OP_TABLE_SET_NUM:                    // table writes
        case OP_TABLE_SET_INT:
        case OP_TABLE_GET_KEY_STR: case OP_TABLE_SET_KEY_STR:        // string-key fused ops
        case OP_TABLE_GET_CONST: case OP_TABLE_SET_CONST:            // const-key ops
            x86_loop_emit_table(&st);
            break;

        case OP_CONCAT:                                              // string concatenation
        case OP_NEW_TABLE: case OP_LOAD_TABLE:                       // table construction
        case OP_TABLE_APPEND:                                        // positional append
        case OP_CALL: case OP_ASYNC_CALL:                            // coroutine-driven calls
            x86_loop_emit_basic(&st);                                // standard-opcode helpers
            break;

        default:
            JIT_FATAL("unreachable opcode %d in loop body at pc=%d", st.op, pc);
    }
}

// emits one iteration (entry test + body) and snapshots cache state for the exit edge
size_t emit_loop_iteration(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                           XmmCache* cache, JitLoopInfo* info, int const_slot,
                           int save_slot, bool iter_in_xmm, int step_sign,
                           bool needs_helper, bool is_pure, XmmCache* out_exit_cache) {
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int entry = info->entry_pc;                                      // first body pc
    int back_edge = info->back_edge_pc;                              // jump back to entry

    size_t exit_patch;                                               // offset of the exit jump placeholder
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {                        // counter-based for loop
        int var_reg = chunk->code[entry].operands[0];                // loop counter slot
        int end_slot = info->for_end_cache_slot >= 0
                     ? info->for_end_cache_slot : info->for_end_reg; // stable bound snapshot
        int step_slot = info->for_step_cache_slot >= 0
                      ? info->for_step_cache_slot : info->for_step_reg; // stable step snapshot

        int xa = x86_cache_load(cache, cb, end_slot);                // load preserved end bound
        if (xa < 0) JIT_FATAL("cache full: loop entry end slot=%d (pc=%d)", end_slot, entry);
        int xb = x86_cache_load_excl(cache, cb, step_slot, xa, -1);  // load preserved step, avoid xa
        if (xb < 0) JIT_FATAL("cache full: loop entry step slot=%d (pc=%d)", step_slot, entry);
        int xc = 0;
        if (!(is_pure && info->for_var_value_unused)) {              // counter copy elided?
            xc = x86_cache_dest_reg(cache, cb, var_reg, xa, xb);    // reuse var's existing home, no load
            if (xc < 0) JIT_FATAL("cache full: loop entry var_reg=%d (pc=%d)", var_reg, entry);
        }

        if (!iter_in_xmm) {                                          // iterator lives in memory?
            x86_emit_movsd_load(cb, XMM_SCRATCH, x86_slot_disp(info->nregs));
        }
        x86_emit_ucomisd_rr(cb, XMM_SCRATCH, xa);                    // ucomisd xmm15, xa
        emit_u8(cb, 0x0F);
        emit_u8(cb, (step_sign > 0) ? 0x87 : 0x82);                  // ja exit / jb exit
        exit_patch = cb->len;                                        // record placeholder offset
        emit_i32(cb, 0);                                             // placeholder for rel32
        if (out_exit_cache) *out_exit_cache = *cache;                // cache state on the branch-taken path

        if (is_pure && info->for_var_value_unused) {
            // the body consumes the counter only through for_var_gpr: skip
            // the per-iteration register copy; the exit stub materializes
            // frame[var] = iterator - step for the writeback
        } else {
            x86_emit_sse66_rr(cb, 0x28, xc, XMM_SCRATCH);            // movapd xc, xmm15 (R[var] = c)
            x86_cache_put(cache, xc, var_reg);                       // var became dirty
            if (info->for_var_gpr < 0 || !info->for_var_frame_safe) {
                x86_emit_movsd_store(cb, xc, x86_slot_disp(var_reg));  // frame[var] = i
                cache->slot_dirty[var_reg] = false;                  // memory is in sync
            }
        }
        x86_emit_sse_arith_rr(cb, 0x58, XMM_SCRATCH, xb);            // addsd xmm15, xb (step)
        if (!iter_in_xmm) {
            x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(info->nregs));  // store iterator
        }
    } else if (entry_op_is_imm(chunk->code[entry].opcode)) {         // imm-compare loop entry
        Instruction* entry_inst = &chunk->code[entry];
        int a = entry_inst->operands[1];                             // left operand slot
        int imm = entry_inst->operands[2];                           // immediate
        int xa = x86_cache_load(cache, cb, a);                       // load left operand
        if (xa < 0) JIT_FATAL("cache full: loop entry IMM a=%d (pc=%d)", a, entry);
        x86_emit_load_double_imm(cb, XMM_SCRATCH, imm);              // xmm15 = (double)imm
        if (entry_op_swaps_cmp(entry_inst->opcode))                   // lt/lte test the
            x86_emit_ucomisd_rr(cb, XMM_SCRATCH, xa);                // swapped pair so a
        else                                                          // single jcc matches
            x86_emit_ucomisd_rr(cb, xa, XMM_SCRATCH);                // the interpreter's
        uint8_t jcc = jcc_for_entry_op(entry_inst->opcode);          // C compare on NaNs
        emit_u8(cb, 0x0F); emit_u8(cb, jcc);                         // conditional exit
        exit_patch = cb->len;                                        // record placeholder offset
        emit_i32(cb, 0);                                             // placeholder for rel32
        if (out_exit_cache) *out_exit_cache = *cache;                // cache state on the branch-taken path
    } else {                                                         // condition-based loop (reg-reg)
        Instruction* entry_inst = &chunk->code[entry];
        int a = entry_inst->operands[1];                             // left operand slot
        int b = entry_inst->operands[2];                             // right operand slot
        int xa = x86_cache_load(cache, cb, a);                       // load left operand
        if (xa < 0) JIT_FATAL("cache full: loop entry cond a=%d (pc=%d)", a, entry);
        int xb = x86_cache_load_excl(cache, cb, b, xa, -1);          // load right, avoid xa
        if (xb < 0) JIT_FATAL("cache full: loop entry cond b=%d (pc=%d)", b, entry);

        if (entry_op_swaps_cmp(entry_inst->opcode))                   // lt/lte exit tests
            x86_emit_ucomisd_rr(cb, xb, xa);                        // compare b vs a so
        else                                                          // one jcc reproduces
            x86_emit_ucomisd_rr(cb, xa, xb);                        // the C result on NaNs

        uint8_t jcc = jcc_for_entry_op(entry_inst->opcode);          // exit condition opcode
        emit_u8(cb, 0x0F); emit_u8(cb, jcc);                         // conditional exit
        exit_patch = cb->len;                                        // record placeholder offset
        emit_i32(cb, 0);                                             // placeholder for rel32
        if (out_exit_cache) *out_exit_cache = *cache;                // cache state on the branch-taken path
    }

    for (int pc = entry + 1; pc < back_edge; pc++) {                 // body
        emit_loop_body_instr(abi, ctx, cb, cache, pc, const_slot, save_slot, info, is_pure);
    }

    if (info->kind == JIT_LOOP_NUMERIC_FOR && info->for_var_gpr >= 0) {  // advance integer counter
        int g = info->for_var_gpr;                                   // counter gpr
        emit_u8(cb, 0x48 | (g >= 8 ? 0x01 : 0));                     // rex.w + rex.b
        emit_u8(cb, 0xFF);                                           // inc / dec g
        if (step_sign > 0) emit_u8(cb, 0xC0 | (g & 7));
        else               emit_u8(cb, 0xC8 | (g & 7));
    }

    if (needs_helper) {                                              // helpers read their args from the frame
        x86_cache_flush(cache, cb);                                  // spill live dirty slots before the call
    }

    return exit_patch;                                               // caller patches the exit jump
}

// rejects loops that would need runtime checks the emitter does not produce
bool loop_is_safe_to_emit(JITContext* ctx, JitLoopInfo* info) {
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int entry     = info->entry_pc;                                  // first body pc
    int back_edge = info->back_edge_pc;                              // jump back to entry

    if (info->table.used && info->uses_globals &&
        !info->globals_via_helper) return false;                    // rbx conflict

    if (info->table.used && !info->table.volatile_slot &&
        info->table.slot >= 0 &&                 // table-pointer guard must hold
        (info->live_out & (1ULL << info->table.slot))) return false;

    if (info->table.volatile_slot) {                                // primary table recreated per iteration:
        for (int pc = entry + 1; pc < back_edge; pc++) {            // rbx would hold a stale array_part
            Opcode op = chunk->code[pc].opcode;
            if (op == OP_TABLE_GET_INT || op == OP_TABLE_SET_INT)
                return false;                                       // no helper lowering for these yet
        }
    }

    // numeric-for bounds and step are copied into private frame slots before the body runs

    for (int pc = entry + 1; pc < back_edge; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (inst->opcode == OP_TABLE_SET_INT) {                      // rbx holds only info->table.slot's array_part
            if (inst->operands[0] != info->table.slot) return false;
        } else if (inst->opcode == OP_TABLE_GET_INT) {               // same rbx issue as SET_INT
            if (inst->operands[1] != info->table.slot) return false;
        } else if (inst->opcode == OP_CALL_0 ||                      // call targets must be JIT-compiled
                   inst->opcode == OP_CALL_1 ||
                   inst->opcode == OP_CALL_2) {
            int target = inst->operands[1];                          // callee function index
            if (target < 0 || target >= ctx->func_count) return false;
            if (!ctx->func_table[target]) return false;              // callee has no native code
        }
    }
    return true;                                                     // only safe operations seen
}

// emits the vm writeback for one live-out slot
static void emit_writeback_slot(CodeBuf* cb, const X86_64Abi* abi, JITContext* ctx,
                                JitLoopInfo* info, int s, int save_slot, bool* saved) {
    bool owned = (info->owned_writes & (1ULL << s)) != 0;              // frame owns this reference
    if (owned && save_slot < 0)
        JIT_FATAL("no save slot for owned writeback (slot=%d)", s);   // transfer needs the helper
    if (save_slot < 0) {                                              // no helper calls: plain copy
        x86_emit_movsd_load(cb, 0, x86_slot_disp(s));                  // plain store, no refcount
        x86_emit_movsd_store_base(cb, abi->frame_reg, 0, s * 8);
        return;
    }
    if (!*saved) {                                                    // first helper slot: rdi still
        x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // holds frame_reg, save
        *saved = true;                                                // it and skip the restore
    } else {
        x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
    }
    if (s != 0) {                                                     // arg0: &pool[s] = frame_reg + s*8
        emit_u8(cb, 0x48); emit_u8(cb, 0x81);
#if defined(_WIN32) || defined(_WIN64)
        emit_u8(cb, 0xC1);                                            // win64: add rcx, imm32
#else
        emit_u8(cb, 0xC7);                                            // sysv: add rdi, imm32
#endif
        emit_i32(cb, s * 8);
    }
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(s));             // win64 arg1: rdx = value
#else
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(s));             // sysv arg1: rsi = value
#endif
    uint64_t bit = 1ULL << s;
    bool numeric_only = !owned && (info->live_out & bit) &&
                        !(info->tagged_slots & bit);
    uint64_t helper = owned ? (uint64_t)(uintptr_t)&jit_writeback_owned :
                      numeric_only ? (uint64_t)(uintptr_t)&jit_store_numeric_slot :
                                     (uint64_t)(uintptr_t)&jit_store_slot;
    x86_pool_call_fn(cb, ctx, helper);                               // call [rip+pool]
}

// fills every value slot the prologue did not seed with NONE bits
static void emit_unseeded_none_fill(CodeBuf* cb, int nregs, uint64_t seeded) {
    int staged = 0;                                                 // rax loaded yet?
    for (int s = 0; s < nregs; s++) {                               // every body value slot
        if (s < 64 && (seeded & (1ULL << s))) continue;            // staged from regs above
        if (!staged) { x86_emit_movabs_rax(cb, X86_NONE_BITS); staged = 1; }
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(s));     // frame[s] = none
    }
}

// emits native code for a numeric loop (with optional table access)
bool x86_64_emit_numeric_loop(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                               JitLoopInfo* info, int step_sign, bool is_pure,
                               void** out_fn) {
    int entry = info->entry_pc;                                      // first body pc
    int back_edge = info->back_edge_pc;                              // jump back to entry
    int nregs = info->nregs;                                         // function frame size

    // branch opcodes have no lowering in emit_loop_body_instr; neither do
    // inner numeric-for spans (they lower through the branchy walker instead)
    for (int pc = entry + 1; pc < back_edge; pc++) {
        Opcode op = ctx->chunk->code[pc].opcode;
        if (op == OP_JUMP ||
            op == OP_JUMP_IF_FALSE ||
            (op >= OP_JUMP_IF_EQ && op <= OP_JUMP_IF_NOT_NONE) ||
            op == OP_FOR_INIT || op == OP_FOR_NEXT || op == OP_FOR_NEXT_LOOP)
            return false;                                            // branchy/nested: decline
    }

    int extra_slots = (info->kind == JIT_LOOP_NUMERIC_FOR) ? 1 : 0;  // iterator temp slot
    int const_slot = nregs + extra_slots;                            // reserved slot for constant 1.0

    bool needs_helper = false;                                       // does the body call a runtime helper?
    bool guarded_table = false;                                     // computed-key table op with guard
    for (int pc = entry + 1; pc < back_edge; pc++) {
        Instruction* inst = &ctx->chunk->code[pc];
        // slow path: every arithmetic / comparison op is a helper call that clobbers the frame pointer
        if (!is_pure) {
            switch (inst->opcode) {
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
                case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
                case OP_DIV_IMM: case OP_MOD_IMM:
                case OP_NEG: case OP_INC: case OP_DEC:
                case OP_CMP_EQ: case OP_CMP_NEQ:
                case OP_CMP_EQ_NUM: case OP_CMP_NEQ_NUM:
                case OP_CMP_LT: case OP_CMP_GT:
                case OP_CMP_LTE: case OP_CMP_GTE:
                    needs_helper = true;
                    break;
                default: break;
            }
            if (needs_helper) break;
        }
        switch (inst->opcode) {
            case OP_TABLE_GET_KEY_STR:                               // fused string-key op: helper
            case OP_TABLE_SET_KEY_STR:
            case OP_TABLE_GET_CONST:                                 // const-key op: helper on slow path
            case OP_TABLE_SET_CONST:
            case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:          // user calls clobber frame_reg
            case OP_PUSH_ARG:                                        // vm helper needs frame_reg spill
            case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
            case OP_CONCAT:                                          // basic tier: helper-lowered ops
            case OP_NEW_TABLE: case OP_LOAD_TABLE:
            case OP_TABLE_APPEND:
            case OP_CALL: case OP_ASYNC_CALL:                        // coroutine-driven calls
                needs_helper = true;
                break;
            case OP_MOVE:                                            // owned-slot moves go via helper
                if (info->has_basic_ops) needs_helper = true;
                break;
            case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:               // helper globals when rbx is taken
                if (info->globals_via_helper) needs_helper = true;
                break;
            case OP_CMP_EQ: case OP_CMP_NEQ:                         // str operands keep the helper
                if (((info->str_slots >> inst->operands[1]) & 1ULL) ||  // compare: the base path
                    ((info->str_slots >> inst->operands[2]) & 1ULL))   // spills frame_reg for the
                    needs_helper = true;                             // type-dispatched call
                break;
            case OP_TABLE_GET: case OP_TABLE_SET:
            case OP_TABLE_GET_NUM: case OP_TABLE_SET_NUM: {
                int key_reg  = (inst->opcode == OP_TABLE_GET || inst->opcode == OP_TABLE_GET_NUM)
                             ? inst->operands[2] : inst->operands[1];
                int tbl_reg  = (inst->opcode == OP_TABLE_GET || inst->opcode == OP_TABLE_GET_NUM)
                             ? inst->operands[1] : inst->operands[0];
                bool key_is_str = (key_reg >= 0 && key_reg < 64) &&
                                  ((info->str_slots >> key_reg) & 1ULL);
                bool is_fast = (key_reg == info->for_var_reg) &&
                               (tbl_reg == info->table.slot) &&
                               !info->table.volatile_slot &&      // recreated table has no pinned base
                               !info->for_var_body_written &&    // rewritten counter has no proven bounds
                               !key_is_str;
                if (!is_fast) {
                    if (is_pure)
                        guarded_table = true;      // guarded fast path is self-contained:
                                                    // no forced end-of-body flush, but the
                                                    // miss helper still needs the save slot
                    else
                        needs_helper = true;        // slow variant always calls the helper
                }
                break;
            }
            default: break;
        }
        if (needs_helper) break;
    }

    info->n_imms = 0;                                                // precomputed immediates count
    info->imm_opt_ok = true;                                         // all fit in the pool?
    for (int pc = entry + 1; pc < back_edge; pc++) {                 // collect distinct immediates
        Instruction* inst = &ctx->chunk->code[pc];
        int32_t imm;                                                 // immediate operand
        switch (inst->opcode) {
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
            case OP_DIV_IMM: case OP_MOD_IMM:
                imm = inst->operands[2];
                break;
            default: continue;
        }
        bool found = false;                                          // already pooled?
        for (int i = 0; i < info->n_imms; i++)
            if (info->imms[i].value == imm) { found = true; break; }
        if (found) continue;
        if (info->n_imms >= JIT_MAX_IMMS) { info->imm_opt_ok = false; info->n_imms = 0; break; }
        info->imms[info->n_imms++].value = imm;
    }
    if (info->imm_opt_ok) {                                          // second pass: in-body
        for (int pc = entry + 1; pc < back_edge; pc++) {           // literals reuse free slots
            if (ctx->chunk->code[pc].opcode != OP_LOAD_NUM_IMM) continue;
            int32_t lit = ctx->chunk->code[pc].operands[1];
            bool found = false;
            for (int i = 0; i < info->n_imms; i++)
                if (info->imms[i].value == lit) { found = true; break; }
            if (found) continue;
            if (info->n_imms >= JIT_MAX_IMMS) break;                // keep arith pooling intact
            info->imms[info->n_imms++].value = lit;
        }
    }

    int imm_base_slot = const_slot + 1;                              // first slot for precomputed immediates
    for (int i = 0; i < info->n_imms; i++) info->imms[i].slot = imm_base_slot + i;

    int private_control_slots = 0;                                  // stable snapshots for FOR_NEXT control values
    info->for_end_cache_slot  = -1;
    info->for_step_cache_slot = -1;
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        int control_base = imm_base_slot + info->n_imms;
        info->for_end_cache_slot  = control_base;
        info->for_step_cache_slot = control_base + 1;
        if (info->for_step_cache_slot >= JIT_MAX_SLOTS) return false; // cache cannot address private slots
        private_control_slots = 2;
    }

    assign_table_caches(ctx, info);                                  // must run before frame_slots is sized

    info->for_var_gpr = -1;                                          // reset cached counter state
    info->for_var_gpr_slot = -1;
    if (info->kind == JIT_LOOP_NUMERIC_FOR &&
        !info->for_var_body_written &&                             // body writes diverge from the
        (info->for_step_value == 1 || info->for_step_value == -1)) {  // private gpr counter
        bool uses_counter = false;                                   // is for_var used as a table key?
        for (int pc = entry + 1; pc < back_edge && !uses_counter; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            switch (inst->opcode) {
                case OP_TABLE_GET_NUM: case OP_TABLE_GET:
                    if (inst->operands[2] == info->for_var_reg) uses_counter = true;
                    break;
                case OP_TABLE_SET_NUM: case OP_TABLE_SET:
                    if (inst->operands[1] == info->for_var_reg) uses_counter = true;
                    break;
                default: break;
            }
        }
        if (uses_counter) {                                          // pick an unused callee-saved gpr
            static const int all_gprs[4] = { X86_R12, X86_R13, X86_R14, X86_R15 };
            bool used[4] = { false, false, false, false };
            for (int i = 0; i < info->n_cached_tables; i++)
                for (int j = 0; j < 4; j++)
                    if (info->cached_table_gpr[i] == all_gprs[j]) used[j] = true;
            for (int i = 0; i < info->n_derived_caches; i++)
                for (int j = 0; j < 4; j++)
                    if (info->derived_gpr[i] == all_gprs[j]) used[j] = true;
            for (int j = 0; j < 4; j++)
                if (!used[j]) { info->for_var_gpr = all_gprs[j]; break; }
        }
    }

    info->for_var_frame_safe = false;                                // pessimistic default
    if (info->for_var_gpr >= 0) {
        bool safe = true;                                            // does anything read frame[var]?
        for (int pc = entry + 1; pc < back_edge && safe; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            int d = inst->operands[0], a = inst->operands[1], b = inst->operands[2];
            switch (inst->opcode) {
                case OP_CALL_1:
                    if (b == info->for_var_reg) safe = false;        // arg via frame
                    break;
                case OP_CALL_2:
                    if (b == info->for_var_reg || b + 1 == info->for_var_reg) safe = false;
                    break;
                case OP_TABLE_GET: case OP_TABLE_GET_NUM:
                    if (a == info->for_var_reg) safe = false;        // counter as table operand
                    break;
                case OP_TABLE_SET: case OP_TABLE_SET_NUM:
                    if (d == info->for_var_reg || b == info->for_var_reg) safe = false;
                    else if (a == info->for_var_reg) {
                        // counter-keyed store on the primary table indexes with
                        // for_var_gpr directly (movsd [rbx+gpr*8]): no frame read;
                        // other tables take the guarded path, which loads frame[key]
                        bool raw = info->for_var_gpr >= 0 &&
                                   d == info->table.slot &&
                                   !info->table.volatile_slot;
                        if (!raw) safe = false;
                    }
                    break;
                case OP_TABLE_GET_INT: case OP_TABLE_SET_INT:
                case OP_TABLE_GET_KEY_STR: case OP_TABLE_SET_KEY_STR:
                    if (d == info->for_var_reg || a == info->for_var_reg ||
                        b == info->for_var_reg) safe = false;
                    break;
                default: break;
            }
        }
        info->for_var_frame_safe = safe;
    }

    // strict counter-value scan: can the movapd counter copy be elided?
    // only when the body never reads the counter as a value — the counter
    // must appear exclusively as the key of gpr-indexed raw table accesses
    // (primary, cached or derived tables), which use for_var_gpr directly
    info->for_var_value_unused = false;
    if (info->for_var_gpr >= 0 && !info->for_var_body_written &&
        info->kind == JIT_LOOP_NUMERIC_FOR) {
        bool unused = true;                                          // any value read seen?
        for (int pc = entry + 1; pc < back_edge && unused; pc++) {
            Instruction* inst = &ctx->chunk->code[pc];
            int d = inst->operands[0], a = inst->operands[1], b = inst->operands[2];
            switch (inst->opcode) {
                case OP_TABLE_GET: case OP_TABLE_GET_NUM: {
                    if (a == info->for_var_reg || d == info->for_var_reg) {
                        unused = false;                              // counter as table/dest: value use
                        break;
                    }
                    if (b != info->for_var_reg) break;              // no counter involvement
                    bool gpr_path = (a == info->table.slot &&
                                     !info->table.volatile_slot);
                    for (int ci = 0; ci < info->n_cached_tables && !gpr_path; ci++)
                        if (info->cached_table_slot[ci] == a) gpr_path = true;
                    for (int ci = 0; ci < info->n_derived_caches && !gpr_path; ci++)
                        if (info->derived_slot[ci] == a) gpr_path = true;
                    if (!gpr_path) unused = false;                  // guarded path reads the key
                    break;
                }
                case OP_TABLE_SET: case OP_TABLE_SET_NUM: {
                    if (d == info->for_var_reg || b == info->for_var_reg) {
                        unused = false;                              // counter as table/value: value use
                        break;
                    }
                    if (a != info->for_var_reg) break;               // no counter involvement
                    bool raw_path = (d == info->table.slot &&
                                     !info->table.volatile_slot);
                    for (int ci = 0; ci < info->n_cached_tables && !raw_path; ci++)
                        if (info->cached_table_slot[ci] == d) raw_path = true;
                    if (!raw_path) unused = false;                  // guarded store reads frame[key]
                    break;
                }
                default:
                    if (d == info->for_var_reg || a == info->for_var_reg ||
                        b == info->for_var_reg)
                        unused = false;                              // value-shaped use
                    break;
            }
        }
        info->for_var_value_unused = unused;
    }

    x86_loop_stage_consts(ctx, info, entry + 1, back_edge, NULL, 0);  // stage loop-invariant constants

    // loop-invariant computed table keys
    info->n_hoisted_keys = 0;
    if (is_pure) {
        for (int pc = entry + 1; pc < back_edge; pc++) {
            Instruction* hinst = &ctx->chunk->code[pc];
            int key = -1;                                            // candidate key slot
            if (hinst->opcode == OP_TABLE_GET || hinst->opcode == OP_TABLE_GET_NUM)
                key = hinst->operands[2];
            else if (hinst->opcode == OP_TABLE_SET || hinst->opcode == OP_TABLE_SET_NUM)
                key = hinst->operands[1];
            if (key < 0) continue;
            if (key == info->for_var_reg) continue;                 // counter keys: already fast
            if (key >= 64 || !(info->live_in & (1ULL << key))) continue;   // not an entry input
            if (info->live_in_kind[key] != JIT_SLOT_NUM &&
                info->live_in_kind[key] != JIT_SLOT_NUM_PROVEN) continue; // guard kind needed
            if (info->written_slots & (1ULL << key)) continue;       // body rewrites the key
            if (key < 64 && ((info->str_slots >> key) & 1ULL)) continue;  // string keys: helpers
            bool dup = false;                                        // one stash per slot
            for (int k = 0; k < info->n_hoisted_keys; k++)
                if (info->hoisted_key_slot[k] == key) { dup = true; break; }
            if (dup) continue;
            if (info->n_hoisted_keys >= JIT_MAX_HOISTED_KEYS) break;
            info->hoisted_key_slot[info->n_hoisted_keys++] = key;
        }
        if (info->n_hoisted_keys > 0) {                              // claim leftover pocket gprs
            static const int hoist_gprs[4] = { X86_R12, X86_R13, X86_R14, X86_R15 };
            bool used[4] = { false, false, false, false };
            for (int i = 0; i < info->n_cached_tables; i++)
                for (int j = 0; j < 4; j++)
                    if (info->cached_table_gpr[i] == hoist_gprs[j]) used[j] = true;
            for (int i = 0; i < info->n_derived_caches; i++)
                for (int j = 0; j < 4; j++)
                    if (info->derived_gpr[i] == hoist_gprs[j]) used[j] = true;
            for (int i = 0; i < info->n_staged_consts; i++)
                for (int j = 0; j < 4; j++)
                    if (info->staged_const_gpr[i] == hoist_gprs[j]) used[j] = true;
            if (info->for_var_gpr >= 0)
                for (int j = 0; j < 4; j++)
                    if (info->for_var_gpr == hoist_gprs[j]) used[j] = true;
            for (int k = 0; k < info->n_hoisted_keys; k++) {
                info->hoisted_key_gpr[k]  = -1;                      // default: frame-slot stash
                info->hoisted_key_fslot[k] = -1;
                for (int j = 0; j < 4; j++)
                    if (!used[j]) {
                        used[j] = true;
                        info->hoisted_key_gpr[k] = hoist_gprs[j];
                        break;
                    }
            }
        }
    }

    int save_slot = -1;                                              // slot to stash frame_reg across calls
    int frame_slots = const_slot + 1 + info->n_imms + private_control_slots; // constants, immediates, loop controls
    // borrowed views (ref_writes) in live_out are published through jit_store_slot
    uint64_t writeback_mask = info->live_out | info->owned_writes;      // slots written back on exit
    if (needs_helper || guarded_table || writeback_mask != 0) {
        save_slot = frame_slots;                                     // reserve one more slot
        frame_slots++;
    }

    bool need_rbx_save = (info->table.used && info->table.slot >= 0 &&
                          !info->table.volatile_slot) ||
                         info->uses_globals;
    int rbx_save_slot = -1;                                          // stack slot for caller's rbx
    if (need_rbx_save) {
        rbx_save_slot = frame_slots;
        frame_slots++;
    }
    int cached_gpr_save_slot[4] = { -1, -1, -1, -1 };                // save slots for cached table gprs
    for (int i = 0; i < info->n_cached_tables; i++) {
        cached_gpr_save_slot[i] = frame_slots;                       // one stack slot per cached gpr
        frame_slots++;
    }
    int derived_gpr_save_slot[2] = { -1, -1 };                       // save slots for derived table gprs
    for (int i = 0; i < info->n_derived_caches; i++) {
        derived_gpr_save_slot[i] = frame_slots;
        frame_slots++;
    }
    if (info->for_var_gpr >= 0) {                                    // reserve a save slot for the counter gpr
        info->for_var_gpr_slot = frame_slots;
        frame_slots++;
    }
    int staged_gpr_save_slot[JIT_MAX_STAGED_CONSTS] = { -1, -1, -1, -1 }; // staged-const gpr saves
    for (int i = 0; i < info->n_staged_consts; i++) {                 // one slot per staged constant
        staged_gpr_save_slot[i] = frame_slots;
        frame_slots++;
    }
    int hoisted_gpr_save_slot[JIT_MAX_HOISTED_KEYS];                 // stash slots for hoisted keys
    for (int k = 0; k < JIT_MAX_HOISTED_KEYS; k++) hoisted_gpr_save_slot[k] = -1;
    for (int k = 0; k < info->n_hoisted_keys; k++) {                 // gpr save or int64 frame stash
        if (info->hoisted_key_gpr[k] >= 0)
            hoisted_gpr_save_slot[k] = frame_slots;
        else
            info->hoisted_key_fslot[k] = frame_slots;
        frame_slots++;
    }

    int range_size = back_edge - entry + 1;                          // number of body pcs
    if (range_size <= 0) return false;                               // empty range, nothing to emit

    if (cb->len + (size_t)range_size * 256 + 1024
        + x86_builtin_site_budget(ctx->chunk, entry, back_edge + 1) > cb->cap)  // capacity check
        JIT_FATAL("code buffer too small for numeric loop at pc=%d", entry);

    if (!loop_is_safe_to_emit(ctx, info)) return false;              // needs runtime checks we lack

    bool iter_in_xmm = false;                                        // can iterator stay in xmm15?
    if (is_pure && info->kind == JIT_LOOP_NUMERIC_FOR) {
        bool clobbers = false;                                       // any op clobber xmm15?
        for (int pc = entry + 1; pc < back_edge; pc++) {
            Opcode op = ctx->chunk->code[pc].opcode;
            bool op_is_imm = (op == OP_ADD_IMM || op == OP_SUB_IMM ||
                              op == OP_MUL_IMM || op == OP_DIV_IMM ||
                              op == OP_MOD_IMM);
            if (op_is_imm) {
                if (info->imm_opt_ok) continue;                      // memory-operand form, scratch-free
                clobbers = true;                                     // imm load clobbers XMM_SCRATCH
                break;
            }
            if (op == OP_TABLE_GET || op == OP_TABLE_GET_NUM) {        // guarded computed keys:
                // the guarded fast path is call-free, and its miss block now
                // spills/restores xmm15 around the helper, so computed keys no
                // longer force the iterator into memory (counter keys are
                // guarded at the loop entry instead)
                continue;
            }
            if (op == OP_TABLE_SET || op == OP_TABLE_SET_NUM) {        // counter-keyed stores on
                Instruction* si = &ctx->chunk->code[pc];              // the primary or a cached
                int key = si->operands[1];                            // table use the raw store
                int tbl = si->operands[0];                            // path: no call, no clobber
                if (key == info->for_var_reg) {
                    bool raw = (tbl == info->table.slot && !info->table.volatile_slot);
                    for (int ci = 0; ci < info->n_cached_tables && !raw; ci++)
                        if (info->cached_table_slot[ci] == tbl) raw = true;
                    if (raw) continue;                                // table_set_int not needed
                }
                clobbers = true;                                      // general store path calls
                break;                                                // table_set_int every time
            }
            if (op == OP_MOD || op == OP_NEG ||                      // use XMM_SCRATCH
                op == OP_TABLE_GET_KEY_STR ||                        // helper call clobbers xmm
                op == OP_TABLE_SET_KEY_STR ||                        // helper call clobbers xmm
                op == OP_TABLE_GET_CONST ||                          // helper call clobbers xmm
                op == OP_TABLE_SET_CONST ||                          // helper call clobbers xmm
                op == OP_NEW_TABLE ||                                // helper call clobbers xmm
                op == OP_LOAD_TABLE ||                               // helper call clobbers xmm
                op == OP_CONCAT ||                                   // helper call clobbers xmm
                op == OP_TABLE_APPEND ||                             // helper call clobbers xmm
                op == OP_CALL || op == OP_ASYNC_CALL ||              // coroutine calls clobber xmm
                op == OP_CALL_0 || op == OP_CALL_1 ||                // calls clobber all xmm regs
                op == OP_CALL_2 ||
                op == OP_PUSH_ARG ||                                 // cold path calls jit_push_arg_base
                op == OP_CALL_BUILTIN ||                             // fast и slow пути вызывают C-код
                op == OP_ASYNC_CALL_BUILTIN ||                       // xmm15 caller-saved, затирается
                op == OP_LOAD_GLOBAL || op == OP_STORE_GLOBAL) {     // inline tagged-пути зовут incref/decref
                clobbers = true;
                break;                                               // iterator must live in memory
            }
        }
        // guarded_table no longer disqualifies: the table miss blocks spill and
        // restore xmm15 around their helper calls
        iter_in_xmm = !clobbers && !needs_helper;
    }
    info->iter_live_xmm = iter_in_xmm;                               // table emitters read this

    uint8_t* scratch_buf = ctx->scratch_code_buf;                    // shared scratch buffer
    size_t scratch_size  = ctx->scratch_code_buf_cap;
    if (!scratch_buf || scratch_size < (size_t)range_size * 256 + 1024
                                         + x86_builtin_site_budget(ctx->chunk, entry, back_edge + 1))
        JIT_FATAL("scratch buffer too small for numeric loop at pc=%d", entry);
    CodeBuf scratch = { scratch_buf, 0, scratch_size };              // scratch emitter state

    XmmCache cache_start;                                            // fixed-point cache state
    x86_cache_clear(&cache_start);                                   // start from empty cache
    bool converged = false;                                          // fixed point reached?
    bool flush_at_back_edge = false;                                 // fallback policy when fixpoint oscillates
    if (!is_pure) {
        converged = true;                                            // no fixpoint needed for base path
    }
    for (int iter = 0; is_pure && iter < 8; iter++) {                // fixpoint loop
        XmmCache cache = cache_start;                                // scratch state per pass
        scratch.len = 0;                                             // reset scratch buffer
        info->n_bail_patches = 0;                                    // scratch bail-outs are discarded
        size_t patch = emit_loop_iteration(abi, ctx, &scratch, &cache, info, const_slot, save_slot, iter_in_xmm, step_sign, needs_helper, is_pure, NULL);
        if (patch == (size_t)-1)
            JIT_FATAL("loop emit failed in fixpoint: pc=%d", entry);
        if (flush_at_back_edge) x86_cache_clear(&cache);             // simulate the spill before the back edge
        if (x86_cache_eq(&cache, &cache_start)) { converged = true; break; }  // stable state reached
        cache_start = cache;                                         // try again with new state
    }
    if (!converged) {
        x86_cache_clear(&cache_start);                               // empty incoming state
        flush_at_back_edge = true;                                   // force a spill before the back edge
        converged = true;                                            // empty start + flush at back edge is stable
    }

    align_loop_entry(cb);                                          // 16-byte entry alignment
    size_t mark = cb->len;                                           // rollback point

    int base_frame = align16(8 * frame_slots);                       // aligned rbp-relative frame base
    int frame_size = align16(base_frame + abi->frame_extra);         // plus abi extras

    emit_prologue(cb, abi, frame_size, base_frame);                  // push rbp; mov rbp, rsp; sub rsp

    if (info->table.used && info->table.slot >= 0 &&
        !info->table.volatile_slot) {                                // preload primary table array_part
        x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));  // save caller's rbx
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, info->table.slot * 8);  // rax = regs[slot]
        x86_emit_clear_high16_rax(cb);                               // strip nan-box tag
        x86_emit_load_r64_base(cb, X86_RBX, X86_RAX, (int32_t)offsetof(Table, array_part));  // rbx = array_part
    } else if (info->uses_globals) {                                 // preload globals base
        x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));  // save caller's rbx
        emit_u8(cb, 0x48); emit_u8(cb, 0x89);                        // mov rbx, abi->globals_reg
        emit_u8(cb, 0xC0 | (abi->globals_reg << 3) | X86_RBX);
    }
    for (int i = 0; i < info->n_cached_tables; i++) {                // preload cached table array_parts
        int slot = info->cached_table_slot[i];
        int gpr  = info->cached_table_gpr[i];
        x86_emit_store_r64_rbp(cb, gpr, x86_slot_disp(cached_gpr_save_slot[i]));  // save caller's gpr
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, slot * 8);            // rax = regs[slot]
        x86_emit_clear_high16_rax(cb);                               // strip nan-box tag
        x86_emit_load_r64_base(cb, gpr, X86_RAX, (int32_t)offsetof(Table, array_part));  // gpr = array_part
    }
    for (int i = 0; i < info->n_staged_consts; i++) {                 // stage loop-invariant constants:
        x86_emit_store_r64_rbp(cb, info->staged_const_gpr[i],          // save the caller's register
                                x86_slot_disp(staged_gpr_save_slot[i]));
        x86_emit_movabs_r64(cb, info->staged_const_gpr[i],             // movabs once per loop entry
                            info->staged_const_bits[i]);
    }
    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);                  // rax = bits of 1.0
    x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                          // xmm7 = 1.0
    x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(const_slot));  // const_slot = 1.0

    for (int i = 0; i < info->n_imms; i++) {                         // store precomputed immediates
        x86_emit_load_double_imm(cb, XMM_SCRATCH, info->imms[i].value);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(info->imms[i].slot));
    }

    if (info->kind == JIT_LOOP_NUMERIC_FOR) {                        // preserve FOR_INIT values before body register reuse
        x86_emit_movsd_load_base(cb, abi->frame_reg, XMM_SCRATCH, info->for_end_reg * 8);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(info->for_end_cache_slot));
        x86_emit_movsd_load_base(cb, abi->frame_reg, XMM_SCRATCH, info->for_step_reg * 8);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(info->for_step_cache_slot));
    }

    uint64_t m = info->live_in | (info->live_out & ~info->ref_writes)
                | info->owned_writes;                               // live-in + survivors + owned
    uint64_t seeded = m;                                            // slots staged below (kept for the fill)
    while (m) {
        int s = __builtin_ctzll(m);                                  // next slot to seed
        m &= m - 1;
        if (s >= 64) break;                                          // beyond tracked range
        x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);      // xmm0 = regs[s]
        x86_emit_movsd_store(cb, 0, x86_slot_disp(s));               // frame[s] = xmm0
        if (info->owned_writes & (1ULL << s)) {                      // slot will hold owned refs
            x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // save frame_reg
            x86_emit_movq_gpr_xmm(cb, X86_RDI, 0);                    // arg0 = seeded value
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]: take a frame ref
            x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
        }
    }
    emit_unseeded_none_fill(cb, nregs, seeded);                      // unseeded slots read as none

    for (int k = 0; k < info->n_hoisted_keys; k++) {                  // truncate invariant keys
        x86_emit_movsd_load(cb, 0, x86_slot_disp(info->hoisted_key_slot[k]));  // xmm0 = key
        x86_emit_cvttsd2si_gpr64(cb, X86_RAX, 0);                    // rax = (i64)key
        emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC8);     // dec rax (1-based -> 0-based)
        if (info->hoisted_key_gpr[k] >= 0) {                          // stash in a pocket gpr
            x86_emit_store_r64_rbp(cb, info->hoisted_key_gpr[k],     // save the caller's register
                                    x86_slot_disp(hoisted_gpr_save_slot[k]));
            x86_emit_mov_r64_r64(cb, info->hoisted_key_gpr[k], X86_RAX);
        } else {                                                       // stash in a frame slot
            x86_emit_store_r64_rbp(cb, X86_RAX,
                                    x86_slot_disp(info->hoisted_key_fslot[k]));
        }
    }

    for (int i = 0; i < info->n_derived_caches; i++) {               // compute derived invariants
        int gpr     = info->derived_gpr[i];
        int src_gpr = info->derived_src_gpr[i];
        int key     = info->derived_key_slot[i];
        x86_emit_store_r64_rbp(cb, gpr, x86_slot_disp(derived_gpr_save_slot[i]));  // save caller's gpr
        x86_emit_movsd_load(cb, 0, x86_slot_disp(key));              // xmm0 = frame[key]
        x86_emit_cvttsd2si_edx(cb, 0);                               // edx = (int)key
        x86_emit_dec_edx(cb);                                        // 1-based -> 0-based
        x86_emit_load_rax_idx8(cb, src_gpr, X86_RDX);                // rax = src_gpr[rdx] (R[d] value)
        x86_emit_store_r64_rbp(cb, X86_RAX,
                               x86_slot_disp(info->derived_slot[i]));// frame[d] = value for guard
        x86_emit_clear_high16_rax(cb);                               // strip nan-box tag
        x86_emit_load_r64_base(cb, gpr, X86_RAX, (int32_t)offsetof(Table, array_part));  // gpr = R[d].array_part
    }

    if (info->kind == JIT_LOOP_NUMERIC_FOR && !iter_in_xmm) {        // seed iterator in memory
        int var_reg = ctx->chunk->code[entry].operands[0];           // counter slot
        x86_emit_movsd_load(cb, 0, x86_slot_disp(var_reg));          // xmm0 = R[var]
        x86_emit_movsd_store(cb, 0, x86_slot_disp(nregs));           // frame[nregs] = xmm0
        if (info->for_var_gpr >= 0) {                                // seed gpr with 0-based counter
            int g = info->for_var_gpr;
            x86_emit_store_r64_rbp(cb, g, x86_slot_disp(info->for_var_gpr_slot));  // save caller's gpr
            x86_emit_movsd_load(cb, 0, x86_slot_disp(var_reg));      // xmm0 = R[var]
            x86_emit_cvttsd2si_gpr64(cb, g, 0);                      // g = (int64)R[var]
            emit_u8(cb, 0x48 | (g >= 8 ? 0x01 : 0));                 // rex.w + rex.b
            emit_u8(cb, 0x83); emit_u8(cb, 0xE8 | (g & 7));          // sub g, 1
            emit_u8(cb, 0x01);
        }
    }

    for (int i = 0; i < XMM_CACHE_REGS; i++) {                       // preload the fixpoint cache state
        int s = cache_start.reg_slot[i];                             // slot held in xmm<i>
        if (s >= 0) x86_emit_movsd_load(cb, i, x86_slot_disp(s));    // xmm<i> = frame[s]
    }

    if (info->kind == JIT_LOOP_NUMERIC_FOR && iter_in_xmm) {         // load iterator into xmm15
        int var_reg = ctx->chunk->code[entry].operands[0];           // counter slot
        x86_emit_movsd_load(cb, XMM_SCRATCH, x86_slot_disp(var_reg));  // xmm15 = R[var]
        if (info->for_var_gpr >= 0) {                                // seed gpr with 0-based counter
            int g = info->for_var_gpr;
            x86_emit_store_r64_rbp(cb, g, x86_slot_disp(info->for_var_gpr_slot));  // save caller's gpr
            x86_emit_cvttsd2si_gpr64(cb, g, XMM_SCRATCH);            // g = (int64)xmm15
            emit_u8(cb, 0x48 | (g >= 8 ? 0x01 : 0));                 // rex.w + rex.b
            emit_u8(cb, 0x83); emit_u8(cb, 0xE8 | (g & 7));          // sub g, 1
            emit_u8(cb, 0x01);
        }
    }

    int loop_top = (int)cb->len;                                     // loop start address
    XmmCache cache = cache_start;                                    // live cache state
    XmmCache exit_cache;                                              // cache state after the loop guard, before the body

    // slow path: control slots (var, end, step) may be non-numeric in the failure case
    size_t slow_exit_patches[3];                                     // placeholder offsets, patched below
    int    n_slow_exit_patches = 0;
    if (!is_pure && info->kind == JIT_LOOP_NUMERIC_FOR) {
        int control_slots[3] = { info->for_var_reg, info->for_end_reg, info->for_step_reg };
        x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_QNAN_MASK);    // r11 = tag mask, loaded once
        for (int ci = 0; ci < 3; ci++) {
            int s = control_slots[ci];
            if (s < 0 || s >= JIT_MAX_SLOTS)
                JIT_FATAL("slow numeric-for: invalid control slot %d (pc=%d)", s, entry);
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(s));   // rax = raw control value
            x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);              // rdx = raw value
            emit_u8(cb, 0x4C); emit_u8(cb, 0x21); emit_u8(cb, 0xDA); // and rdx, r11
            x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                  // (v & qnan) == qnan?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                    // je .exit
            slow_exit_patches[n_slow_exit_patches++] = cb->len;
            emit_i32(cb, 0);
        }
    }

    info->n_bail_patches = 0;                                        // only the real pass records bail-outs
    size_t entry_patch = emit_loop_iteration(abi, ctx, cb, &cache, info, const_slot, save_slot, iter_in_xmm, step_sign, needs_helper, is_pure, &exit_cache);
    if (entry_patch == (size_t)-1)
        JIT_FATAL("loop emit failed (real pass): pc=%d", entry);

    if (!is_pure)
        exit_cache = cache;                                          // slow variant: no fixpoint ran,
                                                                     // so the guard snapshot missed the
                                                                     // body's dirty slots — the back-edge
                                                                     // state is what the exit must spill

    if (flush_at_back_edge) x86_cache_flush_back_edge(&cache, cb, ctx->chunk,
                                                     entry + 1, back_edge,
                                                     info->live_out | info->owned_writes);
    emit_u8(cb, 0xE9);                                               // jmp loop_top
    size_t back_patch = cb->len;                                     // back-edge rel32 placeholder
    emit_i32(cb, 0);
    int32_t back_rel = loop_top - (int32_t)(back_patch + 4);
    memcpy(cb->buf + back_patch, &back_rel, 4);                      // patch back edge

    size_t exit_stub = cb->len;                                     // branch target for the failed loop test
    for (int i = 0; i < n_slow_exit_patches; i++) {                  // patch all control-slot bails
        int32_t rel = (int32_t)exit_stub - (int32_t)(slow_exit_patches[i] + 4);
        memcpy(cb->buf + slow_exit_patches[i], &rel, 4);
    }
    for (int i = 0; i < info->n_bail_patches; i++) {                 // patch vm->running bail-outs
        int32_t rel = (int32_t)exit_stub - (int32_t)(info->bail_patch_at[i] + 4);
        memcpy(cb->buf + info->bail_patch_at[i], &rel, 4);
    }
    x86_cache_flush(&exit_cache, cb);                                // spill values still cached at the guard
    if (info->kind == JIT_LOOP_NUMERIC_FOR && iter_in_xmm &&
        info->for_var_value_unused && info->for_var_reg >= 0) {
        // counter copy was elided: materialize frame[var] = iterator - step
        // once here so the writeback publishes the final counter value
        x86_emit_sse66_rr(cb, 0x28, 0, XMM_SCRATCH);                  // movapd xmm0, xmm15
        x86_emit_sse_arith_mem(cb, 0x5C, 0,                           // subsd xmm0, [step cache]
                               x86_slot_disp(info->for_step_cache_slot));
        x86_emit_movsd_store(cb, 0, x86_slot_disp(info->for_var_reg)); // frame[var] = iter - step
    }
    int32_t exit_rel = (int32_t)exit_stub - (int32_t)(entry_patch + 4);
    memcpy(cb->buf + entry_patch, &exit_rel, 4);                     // patch exit jump to its own flush stub

    m = info->live_out | info->owned_writes;                        // copy survivors + owned to vm
    bool wb_saved = false;                                           // frame_reg saved by first slot
    while (m) {
        int s = __builtin_ctzll(m);                                  // next written slot
        m &= m - 1;
        if (s >= 64) break;                                          // beyond tracked range
        // borrowed views go through the same store_transfer helper
        emit_writeback_slot(cb, abi, ctx, info, s, save_slot, &wb_saved);  // point, load, call
    }

    for (int i = 0; i < info->n_cached_tables; i++) {                // restore cached table gprs
        x86_emit_load_r64_rbp(cb, info->cached_table_gpr[i], x86_slot_disp(cached_gpr_save_slot[i]));
    }
    for (int i = 0; i < info->n_derived_caches; i++) {               // restore derived table gprs
        x86_emit_load_r64_rbp(cb, info->derived_gpr[i], x86_slot_disp(derived_gpr_save_slot[i]));
    }
    for (int k = 0; k < info->n_hoisted_keys; k++) {                  // restore hoisted-key gprs
        if (info->hoisted_key_gpr[k] >= 0)
            x86_emit_load_r64_rbp(cb, info->hoisted_key_gpr[k],
                                  x86_slot_disp(hoisted_gpr_save_slot[k]));
    }
    for (int i = 0; i < info->n_staged_consts; i++) {                 // restore staged-const gprs
        x86_emit_load_r64_rbp(cb, info->staged_const_gpr[i],
                              x86_slot_disp(staged_gpr_save_slot[i]));
    }
    if (info->for_var_gpr >= 0) {                                    // restore caller's counter gpr
        x86_emit_load_r64_rbp(cb, info->for_var_gpr, x86_slot_disp(info->for_var_gpr_slot));
    }

    if (need_rbx_save) {
        x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));   // restore caller's rbx
    }

    emit_leave_ret(cb, abi, base_frame);                             // leave; ret

    *out_fn = (void*)(cb->buf + mark);                               // publish entry pointer
    return true;                                                     // emission successful
}

// emits native code for a table iteration loop (for v in t)
bool x86_64_emit_table_iter_loop(const X86_64Abi* abi, JITContext* ctx,
                                  CodeBuf* cb, JitLoopInfo* info, void** out_fn) {
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int entry = info->entry_pc;                                      // first body pc
    int back_edge = info->back_edge_pc;                              // jump back to entry
    int nregs = info->nregs;                                         // function frame size
    int table_slot = info->table.slot;                               // slot holding the iterated table
    int var_reg = chunk->code[entry].operands[0];                    // loop variable slot

    if (table_slot < 0) return false;                                // no table pinned, bail

    int range_size = back_edge - entry + 1;                          // number of body pcs
    if (range_size <= 0) return false;                               // empty range
    if (cb->len + (size_t)range_size * 256 + 1024
        + x86_builtin_site_budget(ctx->chunk, entry, back_edge + 1) > cb->cap)  // capacity check
        JIT_FATAL("code buffer too small for table-iter loop at pc=%d", entry);

    int const_slot = nregs;                                          // reserved 1.0 slot
    int save_slot  = nregs + 1;                                      // frame_reg spill slot
    int slot_rbx   = nregs + 2;                                      // caller's rbx (array_part)
    int slot_r12   = nregs + 3;                                      // caller's r12 (array_count)
    int slot_r13   = nregs + 4;                                      // caller's r13 (staged const)
    int slot_r14   = nregs + 5;                                      // caller's r14 (iteration counter)
    int slot_r15   = nregs + 6;                                      // caller's r15 (NONE bits)
    int frame_slots = nregs + 7;                                     // total frame slots
    int base_frame = align16(8 * frame_slots);                       // aligned rbp-relative frame base
    int frame_size = align16(base_frame + abi->frame_extra);         // plus abi extras

    // r12/r14/r15 are taken by the iterator machinery
    static const int iter_reserved[3] = { X86_R12, X86_R14, X86_R15 };
    x86_loop_stage_consts(ctx, info, entry + 1, back_edge, iter_reserved, 3);

    align_loop_entry(cb);                                          // 16-byte entry alignment
    size_t mark = cb->len;                                           // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);                  // push rbp; mov rbp, rsp; sub rsp

    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(slot_rbx));    // save caller's rbx
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(slot_r12));    // save caller's r12
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(slot_r13));    // save caller's r13
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(slot_r14));    // save caller's r14
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(slot_r15));    // save caller's r15

    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);                  // rax = bits of 1.0
    x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                          // xmm15 = 1.0
    x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(const_slot));  // frame[const_slot] = 1.0

    x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, table_slot * 8);  // rax = regs[table_slot]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
    x86_emit_load_r64_base(cb, X86_RBX, X86_RAX, (int32_t)offsetof(Table, array_part));   // rbx = array_part
    x86_emit_load_r64_base(cb, X86_R12, X86_RAX, (int32_t)offsetof(Table, array_count));  // r12 = array_count

    emit_u8(cb, 0x45); emit_u8(cb, 0x31); emit_u8(cb, 0xF6);         // xor r14d, r14d

    emit_u8(cb, 0x49); emit_u8(cb, 0xBF);                            // movabs r15, imm64
    emit_u64(cb, X86_NONE_BITS);                                     // r15 = NONE bit pattern

    for (int i = 0; i < info->n_staged_consts; i++)                   // stage loop-invariant constants
        x86_emit_movabs_r64(cb, info->staged_const_gpr[i],             // once into r13; the
                            info->staged_const_bits[i]);               // caller's value is already saved

    uint64_t m = info->live_in | (info->live_out & ~info->ref_writes)
                | info->owned_writes;                               // seed: live-in + survivors + owned
    uint64_t seeded = m;                                            // staged set for the none fill
    while (m) {
        int s = __builtin_ctzll(m);                                  // next slot to seed
        m &= m - 1;
        if (s >= 64) break;
        if (s == table_slot) continue;                               // already in rbx
        if (s == var_reg)    continue;                               // written each iteration
        x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);      // xmm0 = regs[s]
        x86_emit_movsd_store(cb, 0, x86_slot_disp(s));               // frame[s] = xmm0
        if (info->owned_writes & (1ULL << s)) {                      // slot will hold owned refs
            x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // save frame_reg
            x86_emit_movq_gpr_xmm(cb, X86_RDI, 0);                    // arg0 = seeded value
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]: take a frame ref
            x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
        }
    }
    emit_unseeded_none_fill(cb, nregs,
                             seeded & ~((1ULL << table_slot) | (1ULL << var_reg)));
    // unseeded slots read as none; table/var slots are register-backed above

    int loop_top = (int)cb->len;                                     // loop start address

    emit_u8(cb, 0x4D); emit_u8(cb, 0x39); emit_u8(cb, 0xE6);         // cmp r14, r12
    emit_u8(cb, 0x0F); emit_u8(cb, 0x83);                            // jae rel32
    size_t exit_patch = cb->len;                                     // exit jump placeholder offset
    emit_i32(cb, 0);

    emit_u8(cb, 0x4A); emit_u8(cb, 0x8B); emit_u8(cb, 0x04); emit_u8(cb, 0xF3);  // rax = array_part[r14]
    emit_u8(cb, 0x4D); emit_u8(cb, 0x39); emit_u8(cb, 0xF8);         // cmp rax, r15
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je rel32 (skip)
    size_t skip_patch = cb->len;                                     // skip jump placeholder offset
    emit_i32(cb, 0);

    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(var_reg));     // frame[var_reg] = element

    XmmCache cache;                                                  // live register cache
    x86_cache_clear(&cache);                                         // body starts with empty cache

    int xv = x86_cache_alloc_excl(&cache, cb, -1, -1);               // xmm to hold the element
    if (xv < 0) JIT_FATAL("cache full: table-iter element reg (pc=%d)", entry);
    x86_emit_movq_xmm_rax(cb, xv);                                   // xv = element bits
    x86_cache_put(&cache, xv, var_reg);                              // cache var_reg in xv

    for (int pc = entry + 1; pc < back_edge; pc++) {                 // emit body
        emit_loop_body_instr(abi, ctx, cb, &cache, pc, const_slot, save_slot, info, true);
    }

    x86_cache_flush(&cache, cb);                                     // spill dirty slots to frame

    int skip_label = (int)cb->len;                                   // target for hole-skip
    int32_t skip_rel = skip_label - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                      // patch skip jump

    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC6);         // inc r14

    emit_u8(cb, 0xE9);                                               // jmp loop_top
    size_t back_patch = cb->len;
    emit_i32(cb, 0);
    int32_t back_rel = loop_top - (int32_t)(back_patch + 4);
    memcpy(cb->buf + back_patch, &back_rel, 4);

    int exit_label = (int)cb->len;                                   // exit target
    int32_t exit_rel = exit_label - (int32_t)(exit_patch + 4);
    memcpy(cb->buf + exit_patch, &exit_rel, 4);
    for (int i = 0; i < info->n_bail_patches; i++) {                 // patch vm->running bail-outs
        int32_t brel = exit_label - (int32_t)(info->bail_patch_at[i] + 4);
        memcpy(cb->buf + info->bail_patch_at[i], &brel, 4);
    }

    m = info->live_out;                                              // write back live_out slots
    bool wb_saved = false;                                           // frame_reg saved by first slot
    while (m) {
        int s = __builtin_ctzll(m);
        m &= m - 1;
        if (s >= 64) break;
        if (s == var_reg) continue;                                  // loop var already written per-iter
        // borrowed views publish through store_transfer: it takes the
        // reference the vm needs instead of leaving a stale pre-loop value
        emit_writeback_slot(cb, abi, ctx, info, s, save_slot, &wb_saved);  // point, load, call
    }

    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(slot_rbx));     // restore caller's rbx
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(slot_r12));     // restore caller's r12
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(slot_r13));     // restore caller's r13
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(slot_r14));     // restore caller's r14
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(slot_r15));     // restore caller's r15

    emit_leave_ret(cb, abi, base_frame);                             // leave; ret

    *out_fn = (void*)(cb->buf + mark);                               // publish entry pointer
    return true;                                                     // emission successful
}

// upper bound on nested call sites recorded per branchy loop
#define BRANCHY_MAX_CALLS 8

// one lowered inner numeric-for inside a branchy loop body
typedef struct {
    int  call_pc;        // the inner FOR_NEXT header (call lands here)
    int  exit_pc;        // where the outer body resumes afterwards
    int  loop_idx;       // index into ctx->loops for the inner loop
    bool has_vec;        // inner has a simd variant to try first
    void* vec_fn;        // simd entry, NULL when absent
    void* fast_fn;        // scalar entry for the inner's step sign
} BranchyInnerCall;

// locates the registered loop whose entry pc matches, or -1
static int branchy_find_loop(JITContext* ctx, int entry_pc) {
    for (int i = 0; i < ctx->loop_count; i++)
        if (ctx->loops[i].entry_pc == entry_pc) return i;
    return -1;
}

// true when the opcode writes a plain numeric result into operands[0], given numeric inputs
static void branchy_walk_op(JITContext* ctx, uint64_t* num, Instruction* inst) {
    BytecodeChunk* chunk = ctx->chunk;
    int d = inst->operands[0];
    int a = inst->operands[1];
    int b = inst->operands[2];
    if (d < 0 || d >= 64) return;                               // untracked dest
    bool ok = false;                                            // numeric verdict
    switch (inst->opcode) {
        case OP_LOAD_NUM_IMM:                                   // inline literal
            ok = true;
            break;
        case OP_LOAD_NUM: case OP_LOAD_CONST: {                 // pool literal
            int cidx = a;
            ok = cidx >= 0 && cidx < chunk->const_count &&
                 chunk->constants[cidx].type == CONST_NUMBER &&
                 !isnan(chunk->constants[cidx].number_value);   // nan arrives tagged
            break;
        }
        case OP_MOVE:                                          // copies the source type
            ok = (a >= 0 && a < 64) && ((*num & (1ULL << a)) != 0);
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:    // both inputs numeric
            ok = (a >= 0 && a < 64) && (b >= 0 && b < 64) &&
                 ((*num & (1ULL << a)) != 0) && ((*num & (1ULL << b)) != 0);
            break;
        case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:      // one register input
        case OP_DIV_IMM: case OP_MOD_IMM: case OP_NEG:
            ok = (a >= 0 && a < 64) && ((*num & (1ULL << a)) != 0);
            break;
        case OP_INC: case OP_DEC:                               // keeps numeric-ness
            ok = ((*num & (1ULL << d)) != 0);
            break;
        case OP_FOR_NEXT: case OP_FOR_NEXT_LOOP:                // counters are numeric
            ok = true;
            break;
        case OP_FOR_INIT:                                       // reads only
            return;
        case OP_JUMP: case OP_JUMP_IF_FALSE:                    // branches write nothing
        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
        case OP_PUSH_ARG: case OP_POP_ITER: case OP_POP_TABLE_ITER:
            return;
        default:                                                // compares, helpers, loads
            ok = false;                                         // produce tagged values
            break;
    }
    if (ok) *num |= (1ULL << d);
    else    *num &= ~(1ULL << d);
}

// walks the outer body up to the call site
static bool branchy_numeric_at_site(JITContext* ctx, JitLoopInfo* info,
                                    int call_pc, JitLoopInfo* inner,
                                    BranchyInnerCall* calls, int n_calls) {
    uint64_t num = 0;                                          // provably numeric slots
    uint64_t li = info->live_in;                               // guarded at entry
    while (li) {
        int s = __builtin_ctzll(li);
        li &= li - 1;
        if (s >= 64) break;
        JitSlotKind k = info->live_in_kind[s];
        if (k == JIT_SLOT_NUM || k == JIT_SLOT_NUM_PROVEN) num |= (1ULL << s);
    }
    if (info->kind == JIT_LOOP_NUMERIC_FOR &&                   // the loop's own counter
        info->for_var_reg >= 0 && info->for_var_reg < 64)
        num |= (1ULL << info->for_var_reg);                     // numeric by the entry test

    for (int pc = info->entry_pc + 1; pc < call_pc; pc++) {      // straight-line walk
        for (int k = 0; k < n_calls; k++) {                      // earlier inner call crossed?
            if (calls[k].call_pc == pc) {                        // its outputs are unknown
                JitLoopInfo* prev = &ctx->loops[calls[k].loop_idx];
                num &= ~prev->written_slots;                    // forget everything it wrote
            }
        }
        branchy_walk_op(ctx, &num, &ctx->chunk->code[pc]);
    }

    uint64_t need = inner->live_in;                              // every input must be numeric
    while (need) {
        int s = __builtin_ctzll(need);
        need &= need - 1;
        if (s >= 64) return false;                               // beyond tracking: decline
        if (!(num & (1ULL << s))) return false;                  // not provably numeric
    }
    return true;
}

// scans the body for inner numeric-for spans and records every call site
static bool branchy_scan_inner_calls(JITContext* ctx, JitLoopInfo* info,
                                     BranchyInnerCall* calls, int* n_calls) {
    BytecodeChunk* chunk = ctx->chunk;
    *n_calls = 0;
    for (int pc = info->entry_pc + 1; pc < info->back_edge_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (inst->opcode != OP_FOR_NEXT) continue;               // not a call site
        if (inst->operands[2] != 0) return false;                // generic for: decline

        int ivar  = inst->operands[0];
        int iexit = inst->operands[1];
        int fi = pc - 1;                                         // FOR_INIT sits right before
        if (fi < info->entry_pc || chunk->code[fi].opcode != OP_FOR_INIT ||
            chunk->code[fi].operands[0] != ivar) return false;   // malformed span
        if (iexit <= pc || iexit > info->back_edge_pc) return false;

        bool back_ok = false;                                    // matching inverted back edge
        for (int q = pc + 1; q < info->back_edge_pc; q++) {
            Instruction* q2 = &chunk->code[q];
            if (q2->opcode == OP_FOR_NEXT_LOOP && q2->operands[0] == ivar &&
                q2->operands[1] == pc + 1) { back_ok = true; break; }
        }
        if (!back_ok) return false;

        if (*n_calls >= BRANCHY_MAX_CALLS) return false;        // too many nested sites
        int idx = branchy_find_loop(ctx, pc);                    // registered inner record
        if (idx < 0) return false;                               // no record: decline outer
        JitLoopInfo* inner = &ctx->loops[idx];
        void* fast = (inner->step_sign > 0) ? (void*)inner->native_fn
                     : (inner->step_sign < 0) ? (void*)inner->native_fn_neg
                                              : NULL;
        if (!fast && !inner->native_fn_vec) return false;        // nothing to call
        if (!fast) return false;                                 // simd-only has no resume path
        if (!branchy_numeric_at_site(ctx, info, pc, inner, calls, *n_calls))
            return false;                                        // inputs unprovable: decline

        calls[*n_calls].call_pc  = pc;
        calls[*n_calls].exit_pc  = iexit;
        calls[*n_calls].loop_idx = idx;
        calls[*n_calls].has_vec  = (inner->native_fn_vec != NULL);
        calls[*n_calls].vec_fn   = (void*)inner->native_fn_vec;
        calls[*n_calls].fast_fn  = fast;
        (*n_calls)++;
        pc = iexit - 1;                                          // skip past the span
    }

    // no jump outside a span may land inside one: the skipped pcs get no labels
    for (int k = 0; k < *n_calls; k++) {
        int span_lo = calls[k].call_pc, span_hi = calls[k].exit_pc;
        for (int pc = info->entry_pc + 1; pc < info->back_edge_pc; pc++) {
            bool inside = false;                                 // is this pc within a span?
            for (int j = 0; j < *n_calls; j++)
                if (pc >= calls[j].call_pc && pc < calls[j].exit_pc) { inside = true; break; }
            if (inside) continue;                                 // span code never emits here
            Instruction* inst = &chunk->code[pc];
            Opcode op = inst->opcode;
            bool is_branch = (op == OP_JUMP || op == OP_JUMP_IF_FALSE ||
                              (op >= OP_JUMP_IF_EQ && op <= OP_JUMP_IF_NOT_NONE));
            if (!is_branch) continue;
            int tgt = inst->operands[0];
            if (tgt > span_lo && tgt < span_hi) return false;    // lands mid-span: decline
        }
    }
    return true;
}

// emits a nested-call trampoline: try the simd variant, tail-fall to scalar
static size_t branchy_emit_trampoline(CodeBuf* cb, const X86_64Abi* abi,
                                      void* vec_fn, void* fast_fn) {
    size_t mark = cb->len;
    if (!vec_fn) {                                             // scalar-only call site:
        emit_u8(cb, 0xE9);                                    // plain tail jump, no
        int32_t srel = (int32_t)((uint8_t*)fast_fn -             // stack churn at all
                                  (cb->buf + cb->len + 4));
        emit_i32(cb, srel);
        return mark;
    }
    int freg = abi->frame_reg;                                   // rdi (sysv) / rcx (win64)
    int greg = abi->globals_reg;                                 // rsi (sysv) / rdx (win64)
    emit_u8(cb, (uint8_t)(0x50 | (freg & 7)));                   // push frame_reg
    emit_u8(cb, (uint8_t)(0x50 | (greg & 7)));                   // push globals_reg
#if defined(_WIN32) || defined(_WIN64)
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xEC);
    emit_u8(cb, 0x28);                                            // sub rsp, 40 (shadow + align)
    int stack_pad = 0x28;
#else
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xEC);
    emit_u8(cb, 0x08);                                            // sub rsp, 8 (align)
    int stack_pad = 0x08;
#endif
    if (vec_fn) {
        emit_u8(cb, 0xE8);                                        // call rel32 (simd variant)
        int32_t rel = (int32_t)((uint8_t*)vec_fn - (cb->buf + cb->len + 4));
        emit_i32(cb, rel);
        emit_u8(cb, 0x66); emit_u8(cb, 0x0F); emit_u8(cb, 0x57);
        emit_u8(cb, 0xC9);                                        // xorpd xmm1, xmm1
        x86_emit_ucomisd_rr(cb, 0, 1);                            // ucomisd xmm0, xmm1
        emit_u8(cb, 0x7A);                                        // jp .scalar: NaN bails
        size_t jp_at = cb->len;                                   // (unordered sets ZF,
        emit_u8(cb, 0x00);                                         // so jne alone is wrong)
        emit_u8(cb, 0x75);                                        // jne .scalar (rel8)
        size_t jne_at = cb->len;
        emit_u8(cb, 0x00);                                         // placeholder
        emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xC4);
        emit_u8(cb, (uint8_t)stack_pad);                           // add rsp, pad
        emit_u8(cb, (uint8_t)(0x58 | (greg & 7)));                 // pop globals_reg
        emit_u8(cb, (uint8_t)(0x58 | (freg & 7)));                 // pop frame_reg
        emit_u8(cb, 0xC3);                                         // ret (simd completed)
        size_t scalar_lbl = cb->len;                               // fall to the scalar entry
        cb->buf[jp_at]  = (uint8_t)(scalar_lbl - (jp_at + 2));    // jp rel8
        cb->buf[jne_at] = (uint8_t)(scalar_lbl - (jne_at + 1));   // jne rel8
    }
    emit_u8(cb, 0x48); emit_u8(cb, 0x83); emit_u8(cb, 0xC4);
    emit_u8(cb, (uint8_t)stack_pad);                               // add rsp, pad
    emit_u8(cb, (uint8_t)(0x58 | (greg & 7)));                     // pop globals_reg
    emit_u8(cb, (uint8_t)(0x58 | (freg & 7)));                     // pop frame_reg
    emit_u8(cb, 0xE9);                                            // jmp scalar (tail)
    int32_t rel = (int32_t)((uint8_t*)fast_fn - (cb->buf + cb->len + 4));
    emit_i32(cb, rel);
    return mark;
}

// emits native code for a branchy loop body: condition-entry loops
bool x86_64_emit_cond_enter_loop(const X86_64Abi* abi, JITContext* ctx,
                                  CodeBuf* cb, JitLoopInfo* info,
                                  int step_sign, void** out_fn) {
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int entry     = info->entry_pc;                                  // first body pc
    int back_edge = info->back_edge_pc;                              // JUMP back to entry
    int nregs     = info->nregs;                                     // function frame size
    int const_slot = nregs;                                          // reserved slot for constant 1.0

    const bool numeric = (info->kind == JIT_LOOP_NUMERIC_FOR);       // counter-test variant
    BranchyInnerCall calls[BRANCHY_MAX_CALLS];                        // nested for call sites
    int n_calls = 0;
    size_t call_patches[BRANCHY_MAX_CALLS];                           // call rel32 patch sites
    int n_call_patches = 0;
    if (!branchy_scan_inner_calls(ctx, info, calls, &n_calls))       // validate the nesting
        return false;
    int iter_slot = -1;                                              // iterator temp slot
    if (numeric) {
        iter_slot  = const_slot;                                     // iterator under the const
        const_slot = nregs + 1;                                      // push the 1.0 slot up
    }

    if (back_edge <= entry) return false;                            // empty body
    int range_size = back_edge - entry + 1;                          // number of body pcs
    if (cb->len + (size_t)range_size * 256 + 1024
        + x86_builtin_site_budget(ctx->chunk, entry, back_edge + 1) > cb->cap)  // capacity check
        JIT_FATAL("code buffer too small for cond-enter loop at pc=%d", entry);

    if (!loop_is_safe_to_emit(ctx, info)) return false;              // needs checks the emitter lacks
    assign_table_caches(ctx, info);                                  // hoist loop-invariant table bases to gprs
    x86_loop_stage_consts(ctx, info, entry, back_edge, NULL, 0);     // stage loop-invariant constants

    info->n_imms = 0;                                                // precomputed immediates count
    info->imm_opt_ok = true;                                         // all fit in the pool?
    for (int pc = entry; pc < back_edge; pc++) {                     // collect distinct immediates
        Instruction* inst = &chunk->code[pc];
        int32_t imm;                                                 // immediate operand
        switch (inst->opcode) {
            case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM:
            case OP_DIV_IMM: case OP_MOD_IMM:
                imm = inst->operands[2];
                break;
            default: continue;
        }
        bool found = false;                                          // already pooled?
        for (int i = 0; i < info->n_imms; i++)
            if (info->imms[i].value == imm) { found = true; break; }
        if (found) continue;
        if (info->n_imms >= JIT_MAX_IMMS) { info->imm_opt_ok = false; info->n_imms = 0; break; }
        info->imms[info->n_imms++].value = imm;
    }
    if (info->imm_opt_ok) {                                          // second pass: in-body
        for (int pc = entry; pc < back_edge; pc++) {               // literals reuse free slots
            if (chunk->code[pc].opcode != OP_LOAD_NUM_IMM) continue;
            int32_t lit = chunk->code[pc].operands[1];
            bool found = false;
            for (int i = 0; i < info->n_imms; i++)
                if (info->imms[i].value == lit) { found = true; break; }
            if (found) continue;
            if (info->n_imms >= JIT_MAX_IMMS) break;                // keep arith pooling intact
            info->imms[info->n_imms++].value = lit;
        }
    }
    int imm_base_slot = const_slot + 1;                              // first slot for precomputed immediates
    for (int i = 0; i < info->n_imms; i++) info->imms[i].slot = imm_base_slot + i;

    bool needs_helper = false;                                       // does the body call a runtime helper?
    // this walker shares the body emitters with the numeric driver
    for (int pc = entry; pc < back_edge; pc++) {
        Instruction* inst = &chunk->code[pc];
        switch (inst->opcode) {
            case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:                 // type-dispatched equality
                needs_helper = true;                                 // helper call needs save slot
                break;
            case OP_TABLE_GET_KEY_STR:                               // fused string-key ops: helper
            case OP_TABLE_SET_KEY_STR:
            case OP_TABLE_GET_CONST:                                 // const-key op: helper on slow path
            case OP_TABLE_SET_CONST:
            case OP_CALL_0: case OP_CALL_1: case OP_CALL_2:          // user calls clobber frame_reg
            case OP_PUSH_ARG:                                        // vm helper needs frame_reg spill
            case OP_CALL_BUILTIN: case OP_ASYNC_CALL_BUILTIN:
            case OP_CONCAT:                                          // basic tier: helper-lowered ops
            case OP_NEW_TABLE: case OP_LOAD_TABLE:
            case OP_TABLE_APPEND:
            case OP_CALL: case OP_ASYNC_CALL:                        // coroutine-driven calls
                needs_helper = true;
                break;
            case OP_MOVE:                                            // owned-slot moves go via helper
                if (info->has_basic_ops) needs_helper = true;
                break;
            case OP_LOAD_GLOBAL: case OP_STORE_GLOBAL:               // helper globals when rbx is taken
                if (info->globals_via_helper) needs_helper = true;
                break;
            case OP_CMP_EQ: case OP_CMP_NEQ:                         // str operands keep the helper
                if (((info->str_slots >> inst->operands[1]) & 1ULL) ||  // compare: the base path
                    ((info->str_slots >> inst->operands[2]) & 1ULL))   // spills frame_reg for the
                    needs_helper = true;                             // type-dispatched call
                break;
            case OP_TABLE_GET: case OP_TABLE_SET:
            case OP_TABLE_GET_NUM: case OP_TABLE_SET_NUM: {
                int key_reg, tbl_reg;                                // unpack operands
                if (inst->opcode == OP_TABLE_GET || inst->opcode == OP_TABLE_GET_NUM) {
                    tbl_reg = inst->operands[1]; key_reg = inst->operands[2];
                } else {
                    tbl_reg = inst->operands[0]; key_reg = inst->operands[1];
                }
                bool key_is_str = (key_reg >= 0 && key_reg < 64) &&
                                  ((info->str_slots >> key_reg) & 1ULL);
                bool is_fast = (key_reg == info->for_var_reg) &&
                               (tbl_reg == info->table.slot) &&
                               !info->table.volatile_slot &&      // recreated table has no pinned base
                               !info->for_var_body_written &&    // rewritten counter has no proven bounds
                               !key_is_str;
                if (!is_fast) needs_helper = true;                // guarded miss path calls the helper
                break;
            }
            default: break;
        }
        if (needs_helper) break;
    }
    if (n_calls > 0) needs_helper = true;                            // nested calls clobber xmm

    int save_slot = -1;                                              // slot to stash frame_reg across calls
    int frame_slots = const_slot + 1 + info->n_imms;                 // incl. constant slot + immediates
    int end_cache = -1, step_cache = -1;                             // numeric control snapshots
    if (numeric) {
        end_cache = frame_slots;                                    // stable copy of the end bound
        step_cache = frame_slots + 1;                               // stable copy of the step
        frame_slots += 2;
    }
    int globals_save_slot = -1;                                     // globals stash for calls
    int frame_save_slot = -1;                                        // frame-ptr stash for calls
    if (n_calls > 0) {
        globals_save_slot = frame_slots;
        frame_save_slot = frame_slots + 1;
        frame_slots += 2;
    }
    uint64_t writeback_mask = info->live_out | info->owned_writes;      // slots written back on exit
    if (needs_helper || writeback_mask != 0) {
        save_slot = frame_slots;                                     // reserve one more slot
        frame_slots++;
    }

    bool need_rbx_save = (info->table.used && info->table.slot >= 0 &&
                          !info->table.volatile_slot) ||
                         info->uses_globals;
    int rbx_save_slot = -1;                                          // stack slot for caller's rbx
    if (need_rbx_save) {
        rbx_save_slot = frame_slots;
        frame_slots++;
    }
    int cached_gpr_save_slot[4] = { -1, -1, -1, -1 };                // save slots for cached table gprs
    for (int i = 0; i < info->n_cached_tables; i++) {
        cached_gpr_save_slot[i] = frame_slots;                       // one stack slot per cached gpr
        frame_slots++;
    }
    int derived_gpr_save_slot[2] = { -1, -1 };                       // save slots for derived table gprs
    for (int i = 0; i < info->n_derived_caches; i++) {
        derived_gpr_save_slot[i] = frame_slots;
        frame_slots++;
    }
    int staged_gpr_save_slot[JIT_MAX_STAGED_CONSTS] = { -1, -1, -1, -1 }; // staged-const gpr saves
    for (int i = 0; i < info->n_staged_consts; i++) {                 // one slot per staged constant
        staged_gpr_save_slot[i] = frame_slots;
        frame_slots++;
    }

    align_loop_entry(cb);                                          // 16-byte entry alignment
    size_t mark = cb->len;                                           // rollback point

    int base_frame = align16(8 * frame_slots);                       // aligned rbp-relative frame base
    int frame_size = align16(base_frame + abi->frame_extra);         // plus abi extras

    emit_prologue(cb, abi, frame_size, base_frame);                  // push rbp; mov rbp, rsp; sub rsp

    if (info->table.used && info->table.slot >= 0 &&
        !info->table.volatile_slot) {                                // preload primary table array_part
        x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));  // save caller's rbx
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, info->table.slot * 8);  // rax = regs[slot]
        x86_emit_clear_high16_rax(cb);                               // strip nan-box tag
        x86_emit_load_r64_base(cb, X86_RBX, X86_RAX, (int32_t)offsetof(Table, array_part));  // rbx = array_part
    } else if (info->uses_globals) {                                 // preload globals base
        x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));  // save caller's rbx
        emit_u8(cb, 0x48); emit_u8(cb, 0x89);                        // mov rbx, abi->globals_reg
        emit_u8(cb, 0xC0 | (abi->globals_reg << 3) | X86_RBX);
    }
    for (int i = 0; i < info->n_cached_tables; i++) {                // preload cached table array_parts
        int slot = info->cached_table_slot[i];
        int gpr  = info->cached_table_gpr[i];
        x86_emit_store_r64_rbp(cb, gpr, x86_slot_disp(cached_gpr_save_slot[i]));
        x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, slot * 8);
        x86_emit_clear_high16_rax(cb);
        x86_emit_load_r64_base(cb, gpr, X86_RAX, (int32_t)offsetof(Table, array_part));
    }
    for (int i = 0; i < info->n_staged_consts; i++) {                 // stage loop-invariant constants
        x86_emit_store_r64_rbp(cb, info->staged_const_gpr[i],        // save the caller's register
                                x86_slot_disp(staged_gpr_save_slot[i]));
        x86_emit_movabs_r64(cb, info->staged_const_gpr[i],            // movabs once per loop entry
                            info->staged_const_bits[i]);
    }

    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);                  // rax = bits of 1.0
    x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                          // xmm15 = 1.0
    x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(const_slot));  // frame[const_slot] = 1.0
    for (int i = 0; i < info->n_imms; i++) {                         // store precomputed immediates
        x86_emit_load_double_imm(cb, XMM_SCRATCH, info->imms[i].value);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(info->imms[i].slot));
    }

    uint64_t m = info->live_in | (info->live_out & ~info->ref_writes)
                | info->owned_writes;                               // live-in + survivors + owned
    uint64_t seeded = m;                                            // staged set for the none fill
    while (m) {
        int s = __builtin_ctzll(m);
        m &= m - 1;
        if (s >= 64) break;
        x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);
        x86_emit_movsd_store(cb, 0, x86_slot_disp(s));
        if (info->owned_writes & (1ULL << s)) {                      // slot will hold owned refs
            x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // save frame_reg
            x86_emit_movq_gpr_xmm(cb, X86_RDI, 0);                    // arg0 = seeded value
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]: take a frame ref
            x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
        }
    }
    emit_unseeded_none_fill(cb, nregs, seeded);                      // unseeded slots read as none

    for (int i = 0; i < info->n_derived_caches; i++) {               // compute derived invariants
        int gpr     = info->derived_gpr[i];
        int src_gpr = info->derived_src_gpr[i];
        int key     = info->derived_key_slot[i];
        x86_emit_store_r64_rbp(cb, gpr, x86_slot_disp(derived_gpr_save_slot[i]));
        x86_emit_movsd_load(cb, 0, x86_slot_disp(key));
        x86_emit_cvttsd2si_edx(cb, 0);
        x86_emit_dec_edx(cb);
        x86_emit_load_rax_idx8(cb, src_gpr, X86_RDX);
        x86_emit_store_r64_rbp(cb, X86_RAX,
                               x86_slot_disp(info->derived_slot[i]));
        x86_emit_clear_high16_rax(cb);
        x86_emit_load_r64_base(cb, gpr, X86_RAX, (int32_t)offsetof(Table, array_part));
    }

    if (numeric) {                                                  // preserve FOR_INIT values
        x86_emit_movsd_load_base(cb, abi->frame_reg, XMM_SCRATCH, info->for_end_reg * 8);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(end_cache));
        x86_emit_movsd_load_base(cb, abi->frame_reg, XMM_SCRATCH, info->for_step_reg * 8);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(step_cache));
        x86_emit_movsd_load_base(cb, abi->frame_reg, XMM_SCRATCH, info->for_var_reg * 8);
        x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(iter_slot));
    }
    if (n_calls > 0)                                                // keep the globals pointer
        x86_emit_store_r64_rbp(cb, abi->globals_reg, x86_slot_disp(globals_save_slot));

    XmmCache cache;                                                  // live register cache
    x86_cache_clear(&cache);

    int32_t* label_off = ctx->scratch_label_off;                     // shared label offset array
    JumpFixup* fixups  = ctx->scratch_fixups;                        // shared jump fixup array
    if (!label_off || !fixups)
        JIT_FATAL("scratch arrays missing for cond-enter loop at pc=%d", entry);
    for (int i = 0; i <= range_size; i++) label_off[i] = -1;
    bool* eq_merge = ctx->scratch_is_target;                         // helper-jump merge marks
    if (eq_merge)
        for (int pc = entry; pc <= back_edge; pc++) eq_merge[pc] = false;  // clear this loop's range

    // branch-join marks are kept separately from helper merges
    int join_span = back_edge - entry + 1;                           // pcs [entry, back_edge]
    bool* join_merge = (bool*)calloc(join_span ? join_span : 1, sizeof(bool));
    bool* fused_src = (bool*)calloc(join_span ? join_span : 1, sizeof(bool));
    if (!join_merge || !fused_src) { free(join_merge); free(fused_src); return false; }
    int nfix = 0;

    int loop_top = (int)cb->len;                                     // loop start address
    size_t numeric_exit_patch = (size_t)-1;                          // counter-test exit jump
    if (numeric) {                                                   // numeric-for entry test:
        x86_emit_movsd_load(cb, 0, x86_slot_disp(iter_slot));        // xmm0 = counter
        x86_emit_movsd_load(cb, 1, x86_slot_disp(end_cache));        // xmm1 = end bound
        x86_emit_movsd_load(cb, 2, x86_slot_disp(step_cache));       // xmm2 = step
        x86_emit_ucomisd_rr(cb, 0, 1);                               // counter vs bound
        emit_u8(cb, 0x0F);
        emit_u8(cb, (step_sign < 0) ? 0x82 : 0x87);                  // jb / ja exit
        numeric_exit_patch = cb->len;
        emit_i32(cb, 0);
        x86_emit_movsd_store(cb, 0, x86_slot_disp(info->for_var_reg)); // frame[var] = counter
        x86_emit_sse_arith_rr(cb, 0x58, 0, 2);                       // addsd: counter += step
        x86_emit_movsd_store(cb, 0, x86_slot_disp(iter_slot));       // store iterator
    }

    // pre-mark join points: every branch target inside the body
    int walk_start = numeric ? entry + 1 : entry;                    // skip the counter header
    for (int pc = walk_start; pc < back_edge; pc++) {
        bool in_span = false;                                        // inside a nested call span?
        for (int k = 0; k < n_calls; k++)
            if (pc >= calls[k].call_pc && pc < calls[k].exit_pc) { in_span = true; break; }
        if (in_span) continue;                                       // span code is never emitted
        Opcode op = chunk->code[pc].opcode;
        bool is_cond = (op == OP_JUMP_IF_FALSE) ||
                       (op >= OP_JUMP_IF_EQ && op <= OP_JUMP_IF_NOT_NONE);
        if (!is_cond && op != OP_JUMP) continue;                     // plain op: no branch
        int tgt = chunk->code[pc].operands[0];                       // internal target?
        if (tgt >= entry && tgt < back_edge) join_merge[tgt - entry] = true;  // join merges paths
    }

    if (numeric) label_off[0] = (int32_t)loop_top;                   // jumps to the header re-test
    for (int pc = walk_start; pc < back_edge; pc++) {
        if (eq_merge && eq_merge[pc]) {                              // helper-jump lands here:
            x86_cache_flush(&cache, cb);                             // the call clobbered all xmms,
        }                                                             // spill dirty + full clear
        if (join_merge[pc - entry]) {                                // plain branch joins here:
            x86_cache_flush(&cache, cb);                             // spill dirty + evict all:
        }                                                            // the jumping path arrives with
                                                                     // an empty cache, so any clean
                                                                     // register the fall-through kept
                                                                     // may hold garbage there
        label_off[pc - entry] = (int32_t)cb->len;
        Instruction* inst = &chunk->code[pc];

        if (numeric || n_calls > 0) {
            if (inst->opcode == OP_FOR_INIT) continue;               // pure snapshot reads:
                                                                    // values live in the frame
            if (inst->opcode == OP_FOR_NEXT) {                       // nested call site
                int k = 0;
                for (; k < n_calls; k++)
                    if (calls[k].call_pc == pc) break;
                if (k >= n_calls)
                    JIT_FATAL("unregistered inner for at pc=%d (pc=%d)", pc, entry);
                JitLoopInfo* inner = &ctx->loops[calls[k].loop_idx];
                x86_cache_flush(&cache, cb);                          // callee clobbers all xmm
                uint64_t in_mask = inner->live_in;                    // publish its inputs to regs
                if (in_mask)                                          // inputs leave regs slots:
                    x86_emit_store_r64_rbp(cb, abi->frame_reg,
                                          x86_slot_disp(frame_save_slot));  // frame ptr survives calls
                while (in_mask) {
                    int s = __builtin_ctzll(in_mask);
                    in_mask &= in_mask - 1;
                    if (s >= 64) break;
                    // a stale heap value in regs[s] would never see the decref
#if defined(_WIN32) || defined(_WIN64)
                    emit_u8(cb, 0xBA); emit_i32(cb, s);                 // win64: edx = slot
                    emit_u8(cb, 0x4C); emit_u8(cb, 0x8B); emit_u8(cb, 0x85);
                    emit_i32(cb, x86_slot_disp(s));                    // r8 = frame[s]
#else
                    emit_u8(cb, 0xBE); emit_i32(cb, s);                 // sysv: esi = slot
                    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(s));   // rdx = frame[s]
#endif
                    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_publish_slot);
                    x86_emit_load_r64_rbp(cb, abi->frame_reg,
                                          x86_slot_disp(frame_save_slot));  // restore frame ptr
                }
                                                                     // the callee clobbers it
                x86_emit_load_r64_rbp(cb, abi->globals_reg,
                                      x86_slot_disp(globals_save_slot));
                emit_u8(cb, 0xE8);                                    // call trampoline
                if (n_call_patches >= BRANCHY_MAX_CALLS)
                    JIT_FATAL("call patch overflow in branchy loop (pc=%d)", entry);
                call_patches[n_call_patches++] = cb->len;
                emit_i32(cb, 0);                                      // rel32 patched below
                x86_emit_load_r64_rbp(cb, abi->frame_reg,
                                      x86_slot_disp(frame_save_slot)); // the inner variant's exit
                                                                     // writeback calls clobber every
                                                                     // caller-saved gpr: restore rdi
                                                                     // before reading regs[s] back
                uint64_t out_mask = inner->written_slots;             // take back what the outer needs
                while (out_mask) {
                    int s = __builtin_ctzll(out_mask);
                    out_mask &= out_mask - 1;
                    if (s >= 64) break;
                    bool need = (info->live_out & (1ULL << s)) != 0 ||  // needed after the loop
                                slot_read_before_write(chunk, calls[k].exit_pc,
                                                       back_edge, s);   // read later in the body
                    if (!need) continue;
                    x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);  // xmm0 = regs[s]
                    x86_emit_movsd_store(cb, 0, x86_slot_disp(s));     // frame[s] = value
                }
                pc = calls[k].exit_pc - 1;                            // resume after the span
                continue;
            }
            if (inst->opcode == OP_FOR_NEXT_LOOP)                     // only reachable for bodies
                JIT_FATAL("unwalked inner back edge at pc=%d", pc);   // that failed the span scan
        }

        if (pc + 1 < back_edge &&                                    // fused cmp+jump?
            chunk->code[pc + 1].opcode == OP_JUMP_IF_FALSE &&
            chunk->code[pc + 1].operands[1] == inst->operands[0]) {
            uint8_t fused_jcc = 0;                                   // inverted jcc for "jump on false"
            switch (inst->opcode) {
                case OP_CMP_EQ:  case OP_CMP_EQ_NUM:  fused_jcc = 0x85; break;  // jne
                case OP_CMP_NEQ: case OP_CMP_NEQ_NUM: fused_jcc = 0x84; break;  // je
                case OP_CMP_LT:  fused_jcc = 0x83; break;                       // jae
                case OP_CMP_GT:  fused_jcc = 0x86; break;                       // jbe
                case OP_CMP_LTE: fused_jcc = 0x87; break;                       // ja
                case OP_CMP_GTE: fused_jcc = 0x82; break;                       // jb
                default: break;
            }
            // string slots compare unordered under ucomisd
            if (fused_jcc &&
                ((inst->opcode == OP_CMP_EQ || inst->opcode == OP_CMP_NEQ)) &&
                (((info->str_slots >> inst->operands[1]) & 1ULL) ||
                 ((info->str_slots >> inst->operands[2]) & 1ULL))) {
                fused_jcc = 0;
            }
            bool pc1_is_target = false;                              // is pc+1 already a jump target?
            if (fused_jcc) {
                for (int q = entry; q < pc + 1; q++) {
                    if (fused_src[q - entry]) continue;             // edge fused away earlier
                    Opcode qop = chunk->code[q].opcode;              // potential branch source
                    int qt = -1;                                     // its target, if any
                    switch (qop) {
                        case OP_JUMP: case OP_JUMP_IF_FALSE:         // plain branches
                        case OP_JUMP_IF_EQ: case OP_JUMP_IF_NEQ:
                        case OP_JUMP_IF_EQ_NUM: case OP_JUMP_IF_NEQ_NUM:
                        case OP_JUMP_IF_LT: case OP_JUMP_IF_GT:
                        case OP_JUMP_IF_LTE: case OP_JUMP_IF_GTE:
                        case OP_JUMP_IF_EQ_IMM: case OP_JUMP_IF_NEQ_IMM:
                        case OP_JUMP_IF_LT_IMM: case OP_JUMP_IF_GT_IMM:
                        case OP_JUMP_IF_LTE_IMM: case OP_JUMP_IF_GTE_IMM:
                        case OP_JUMP_IF_NONE: case OP_JUMP_IF_NOT_NONE:
                            qt = chunk->code[q].operands[0];         // target lives in op1
                            break;
                        default: break;                              // not a branch
                    }
                    if (qt == pc + 1) { pc1_is_target = true; break; }  // short-circuit lands here
                }
            }
            int fuse_target = fused_jcc ? chunk->code[pc + 1].operands[0] : -1;
            // and-chain retarget: [cmp][jif->next cmp][cmp same slot][jif] — the first
            // branch can go straight to the second jif's target: the skipped cmp
            // overwrites the shared slot before the second jif reads it, so the
            // fused path skipping both is equivalent to the short-circuit
            if (fused_jcc && !pc1_is_target && fuse_target == pc + 3 &&
                pc + 3 < back_edge &&
                chunk->code[pc + 2].operands[0] == inst->operands[0] &&
                (chunk->code[pc + 2].opcode == OP_CMP_EQ ||
                 chunk->code[pc + 2].opcode == OP_CMP_NEQ ||
                 chunk->code[pc + 2].opcode == OP_CMP_EQ_NUM ||
                 chunk->code[pc + 2].opcode == OP_CMP_NEQ_NUM ||
                 chunk->code[pc + 2].opcode == OP_CMP_LT ||
                 chunk->code[pc + 2].opcode == OP_CMP_GT ||
                 chunk->code[pc + 2].opcode == OP_CMP_LTE ||
                 chunk->code[pc + 2].opcode == OP_CMP_GTE) &&
                chunk->code[pc + 3].opcode == OP_JUMP_IF_FALSE &&
                chunk->code[pc + 3].operands[1] == inst->operands[0]) {
                fuse_target = chunk->code[pc + 3].operands[0];      // second jif's target
            }
            bool d_dead = fused_jcc && !pc1_is_target && fuse_target >= 0 &&
                          !slot_read_before_write(chunk, pc + 2, back_edge, inst->operands[0]) &&
                          (fuse_target < pc + 2 ||
                           !slot_read_before_write(chunk, fuse_target, back_edge, inst->operands[0]));
            if (d_dead) {
                int a = inst->operands[1];
                int b = inst->operands[2];
                int xa = x86_cache_load(&cache, cb, a);
                if (xa < 0) JIT_FATAL("cache full: cond-enter fused CMP a=%d (pc=%d)", a, pc);
                int xb = x86_cache_load_excl(&cache, cb, b, xa, -1);
                if (xb < 0) JIT_FATAL("cache full: cond-enter fused CMP b=%d (pc=%d)", b, pc);
                fused_src[pc + 1 - entry] = true;                  // jif edge is gone: its
                x86_emit_ucomisd_rr(cb, xa, xb);                     // target stops counting
                x86_cache_flush(&cache, cb);                         // target may be a merge point
                // the inverted tests must also jump for unordered inputs
                if (inst->opcode == OP_CMP_LT || inst->opcode == OP_CMP_LTE ||
                    inst->opcode == OP_CMP_EQ || inst->opcode == OP_CMP_EQ_NUM) {
                    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);           // jp rel32 (same target)
                    if (nfix >= range_size)
                        JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
                    fixups[nfix].patch_at  = cb->len;
                    fixups[nfix].target_pc = fuse_target;
                    nfix++;
                    emit_i32(cb, 0);
                } else if (inst->opcode == OP_CMP_NEQ || inst->opcode == OP_CMP_NEQ_NUM) {
                    emit_u8(cb, 0x0F); emit_u8(cb, 0x8B);           // jnp +6: unordered
                    emit_u8(cb, 0x06);                              // must fall through
                }
                emit_u8(cb, 0x0F); emit_u8(cb, fused_jcc);           // jcc rel32
                if (nfix >= range_size)
                    JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
                fixups[nfix].patch_at  = cb->len;                    // record placeholder
                fixups[nfix].target_pc = fuse_target;                // remember target pc
                nfix++;
                emit_i32(cb, 0);
                pc++;                                                // skip the JUMP_IF_FALSE
                continue;
            }
        }

        if (inst->opcode == OP_JUMP_IF_FALSE) {                      // falsy test
            int cond_reg = inst->operands[1];                        // condition register
            int tgt      = inst->operands[0];                        // forward target
            int xa = x86_cache_load(&cache, cb, cond_reg);
            if (xa < 0) JIT_FATAL("cache full: cond-enter JUMP_IF_FALSE cond=%d (pc=%d)", cond_reg, pc);
            x86_emit_movq_rax_xmm(cb, xa);                           // rax = raw 64-bit slot
            emit_u8(cb, 0xA8); emit_u8(cb, 0x01);                    // test al, 1
            bool local_skip = (tgt == pc + 2) &&                     // local skip pattern?
                              (chunk->code[pc + 1].operands[0] == cond_reg) &&
                              (chunk->code[pc + 1].opcode == OP_CMP_EQ ||
                               chunk->code[pc + 1].opcode == OP_CMP_EQ_NUM ||
                               chunk->code[pc + 1].opcode == OP_CMP_NEQ ||
                               chunk->code[pc + 1].opcode == OP_CMP_NEQ_NUM ||
                               chunk->code[pc + 1].opcode == OP_CMP_LT ||
                               chunk->code[pc + 1].opcode == OP_CMP_GT ||
                               chunk->code[pc + 1].opcode == OP_CMP_LTE ||
                               chunk->code[pc + 1].opcode == OP_CMP_GTE);
            // and-chain: pc+2 retests the same cond reg the skipped CMP rewrote
            if (local_skip &&
                pc + 2 < back_edge &&
                chunk->code[pc + 2].opcode == OP_JUMP_IF_FALSE &&
                chunk->code[pc + 2].operands[1] == cond_reg) {
                tgt = chunk->code[pc + 2].operands[0];               // skip to the retest's target
            }
            if (!local_skip) x86_cache_flush(&cache, cb);            // flush before branch
            else x86_cache_flush_dirty_evict(&cache, cb);            // spill the divergent set only
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                    // je rel32 (bit0 == 0 -> false)
            if (nfix >= range_size)
                JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
            fixups[nfix].patch_at  = cb->len;
            fixups[nfix].target_pc = tgt;                            // exit vs internal decided at patch time
            nfix++;
            emit_i32(cb, 0);
        } else if (inst->opcode == OP_JUMP_IF_EQ || inst->opcode == OP_JUMP_IF_NEQ) {
            // type-dispatched equality
            int tgt = inst->operands[0];
            int a   = inst->operands[1];
            int b   = inst->operands[2];
            int xa = x86_cache_load(&cache, cb, a);
            if (xa < 0) JIT_FATAL("cache full: cond-enter eq a=%d (pc=%d)", a, pc);
            int xb = x86_cache_load_excl(&cache, cb, b, xa, -1);
            if (xb < 0) JIT_FATAL("cache full: cond-enter eq b=%d (pc=%d)", b, pc);

            x86_emit_movq_gpr_xmm(cb, X86_RAX, xa);                // rax = left bits
            x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                // rdx = right bits
            x86_emit_mov_r64_r64(cb, X86_R8, X86_RAX);              // r8 = left copy
            x86_emit_mov_r64_r64(cb, X86_R9, X86_RDX);              // r9 = right copy
            x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_QNAN_MASK);  // r11 = qnan mask (pooled)

            x86_emit_cmp_r64(cb, X86_RAX, X86_RDX);                // bits fully equal?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                  // je EQUAL (rel32)
            size_t p_bits_eq = cb->len;
            emit_i32(cb, 0);

            // and r8, r11 / and r9, r11 via helper (correct direction)
            x86_emit_and_r64(cb, X86_R8, X86_R11);                  // r8 &= tag mask
            x86_emit_and_r64(cb, X86_R9, X86_R11);                  // r9 &= tag mask
            x86_emit_cmp_r64(cb, X86_R8, X86_R11);                  // left tagged?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jne NUM (rel32)
            size_t p_l_num = cb->len;
            emit_i32(cb, 0);
            x86_emit_cmp_r64(cb, X86_R9, X86_R11);                  // right tagged?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jne NUM (rel32)
            size_t p_r_num = cb->len;
            emit_i32(cb, 0);
            x86_emit_cmp_r64(cb, X86_R8, X86_R9);                  // same tag?
            emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                  // jne NEQ (rel32)
            size_t p_tag_neq = cb->len;
            emit_i32(cb, 0);
            emit_u8(cb, 0xE9);                                     // jmp HELPER (rel32)
            size_t p_helper = cb->len;
            emit_i32(cb, 0);

            size_t num_lbl = cb->len;                               // both plain numbers
            x86_emit_ucomisd_rr(cb, xa, xb);                        // ucomisd left, right
            emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                   // jp NEQ (unordered)
            size_t p_num_p = cb->len;
            emit_i32(cb, 0);
            emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                   // je EQUAL
            size_t p_num_e = cb->len;
            emit_i32(cb, 0);
            emit_u8(cb, 0xE9);                                     // ordered but unequal:
            size_t p_num_x = cb->len;                               // jmp NEQ (fall-through
            emit_i32(cb, 0);                                        // would land on EQUAL)

            size_t equal_lbl = cb->len;                             // equal: al = 1
            emit_u8(cb, 0xB0); emit_u8(cb, 0x01);                   // mov al, 1
            emit_u8(cb, 0xE9);                                     // jmp DONE (rel32)
            size_t p_eq_done = cb->len;
            emit_i32(cb, 0);

            size_t neq_lbl = cb->len;                               // not equal: al = 0
            emit_u8(cb, 0xB0); emit_u8(cb, 0x00);                   // mov al, 0

            size_t helper_lbl = cb->len;                            // slow path entry
            x86_cache_flush(&cache, cb);                            // spill before the call
            if (save_slot < 0)
                JIT_FATAL("no save slot for eq helper (pc=%d)", pc);
            x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // save frame_reg
#if defined(_WIN32) || defined(_WIN64)
            x86_emit_movq_gpr_xmm(cb, X86_RCX, xa);                // win64 arg0 = left
            x86_emit_movq_gpr_xmm(cb, X86_RDX, xb);                // win64 arg1 = right
#else
            x86_emit_movq_gpr_xmm(cb, X86_RDI, xa);                // sysv arg0 = left
            x86_emit_movq_gpr_xmm(cb, X86_RSI, xb);                // sysv arg1 = right
#endif
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_op_values_equal);  // call [rip+pool] (al = equal?)
            x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
            x86_cache_clear(&cache);                               // call clobbered all xmm

            size_t done_lbl = cb->len;                              // decision point
            emit_u8(cb, 0xA8); emit_u8(cb, 0x01);                  // test al, 1
            emit_u8(cb, 0x0F);                                      // jcc rel32
            emit_u8(cb, (inst->opcode == OP_JUMP_IF_EQ) ? 0x85 : 0x84);  // jne / je
            if (nfix >= range_size)
                JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
            fixups[nfix].patch_at  = cb->len;                      // record placeholder
            fixups[nfix].target_pc = tgt;                          // remember target pc
            nfix++;
            emit_i32(cb, 0);
            if (eq_merge && tgt > pc && tgt <= back_edge)           // helper call killed the xmms,
                eq_merge[tgt] = true;                               // target must reset the cache

            // single patch pass: every placeholder gets its target now
            int32_t rel = (int32_t)equal_lbl - (int32_t)(p_bits_eq + 4);
            memcpy(cb->buf + p_bits_eq, &rel, 4);                  // bits equal -> EQUAL
            rel = (int32_t)num_lbl - (int32_t)(p_l_num + 4);
            memcpy(cb->buf + p_l_num, &rel, 4);                   // left untagged -> NUM
            rel = (int32_t)num_lbl - (int32_t)(p_r_num + 4);
            memcpy(cb->buf + p_r_num, &rel, 4);                    // right untagged -> NUM
            rel = (int32_t)neq_lbl - (int32_t)(p_tag_neq + 4);
            memcpy(cb->buf + p_tag_neq, &rel, 4);                  // different tags -> NEQ
            rel = (int32_t)helper_lbl - (int32_t)(p_helper + 4);
            memcpy(cb->buf + p_helper, &rel, 4);                   // string/table -> HELPER
            rel = (int32_t)neq_lbl - (int32_t)(p_num_p + 4);
            memcpy(cb->buf + p_num_p, &rel, 4);                    // unordered -> NEQ
            rel = (int32_t)equal_lbl - (int32_t)(p_num_e + 4);
            memcpy(cb->buf + p_num_e, &rel, 4);                    // equal numbers -> EQUAL
            rel = (int32_t)neq_lbl - (int32_t)(p_num_x + 4);
            memcpy(cb->buf + p_num_x, &rel, 4);                    // unequal -> NEQ
            rel = (int32_t)done_lbl - (int32_t)(p_eq_done + 4);
            memcpy(cb->buf + p_eq_done, &rel, 4);                  // EQUAL -> DONE
        } else if (inst->opcode == OP_JUMP_IF_NONE ||
                   inst->opcode == OP_JUMP_IF_NOT_NONE) {            // none-test jumps
            int tgt = inst->operands[0];
            int a   = inst->operands[1];
            int xa  = x86_cache_load(&cache, cb, a);
            if (xa < 0) JIT_FATAL("cache full: cond-enter JUMP_IF_NONE a=%d (pc=%d)", a, pc);
            x86_emit_movq_rax_xmm(cb, xa);                           // rax = raw 64-bit value
            x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_NONE_BITS);  // r11 = NONE bits (pooled)
            x86_emit_cmp_rax_r11(cb);                                // cmp rax, r11
            x86_cache_flush(&cache, cb);
            uint8_t jcc = (inst->opcode == OP_JUMP_IF_NONE) ? 0x84 : 0x85;
            emit_u8(cb, 0x0F); emit_u8(cb, jcc);                     // je / jne rel32
            if (nfix >= range_size)
                JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
            fixups[nfix].patch_at  = cb->len;
            fixups[nfix].target_pc = tgt;
            nfix++;
            emit_i32(cb, 0);
        } else if (inst->opcode == OP_JUMP_IF_EQ || inst->opcode == OP_JUMP_IF_NEQ ||
                   inst->opcode == OP_JUMP_IF_EQ_NUM || inst->opcode == OP_JUMP_IF_NEQ_NUM ||
                   inst->opcode == OP_JUMP_IF_LT || inst->opcode == OP_JUMP_IF_GT ||
                   inst->opcode == OP_JUMP_IF_LTE || inst->opcode == OP_JUMP_IF_GTE ||
                   inst->opcode == OP_JUMP_IF_EQ_IMM || inst->opcode == OP_JUMP_IF_NEQ_IMM ||
                   inst->opcode == OP_JUMP_IF_LT_IMM || inst->opcode == OP_JUMP_IF_GT_IMM ||
                   inst->opcode == OP_JUMP_IF_LTE_IMM || inst->opcode == OP_JUMP_IF_GTE_IMM) {
            int tgt = inst->operands[0];
            int a   = inst->operands[1];
            int b   = inst->operands[2];
            bool is_imm = (inst->opcode >= OP_JUMP_IF_EQ_IMM &&
                           inst->opcode <= OP_JUMP_IF_GTE_IMM);
            int xa = x86_cache_load(&cache, cb, a);
            if (xa < 0) JIT_FATAL("cache full: cond-enter JUMP_IF cond a=%d (pc=%d)", a, pc);
            bool swap = entry_op_swaps_cmp(inst->opcode);          // lt/lte jump tests
            if (is_imm) {                                          // compare b vs a so
                x86_emit_load_double_imm(cb, XMM_SCRATCH, b);     // one jcc reproduces
                if (swap) x86_emit_ucomisd_rr(cb, XMM_SCRATCH, xa);   // the interpreter's
                else     x86_emit_ucomisd_rr(cb, xa, XMM_SCRATCH);   // C result on NaNs
            } else {
                int xb = x86_cache_load_excl(&cache, cb, b, xa, -1);
                if (xb < 0) JIT_FATAL("cache full: cond-enter JUMP_IF cond b=%d (pc=%d)", b, pc);
                if (swap) x86_emit_ucomisd_rr(cb, xb, xa);
                else     x86_emit_ucomisd_rr(cb, xa, xb);
            }
            x86_cache_flush(&cache, cb);
            uint8_t jcc = jcc_for_entry_op(inst->opcode);
            emit_u8(cb, 0x0F); emit_u8(cb, jcc);
            if (nfix >= range_size)
                JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
            fixups[nfix].patch_at  = cb->len;
            fixups[nfix].target_pc = tgt;
            nfix++;
            emit_i32(cb, 0);
        } else if (inst->opcode == OP_JUMP) {                       // internal unconditional branch
            int tgt = inst->operands[0];                            // target pc
            x86_cache_flush(&cache, cb);                            // join point: spill both paths
            emit_u8(cb, 0xE9);                                     // jmp rel32
            if (nfix >= range_size)
                JIT_FATAL("fixup overflow in cond-enter loop at pc=%d", entry);
            fixups[nfix].patch_at  = cb->len;
            fixups[nfix].target_pc = tgt;
            nfix++;
            emit_i32(cb, 0);
        } else {                                                     // non-jump body instruction
            emit_loop_body_instr(abi, ctx, cb, &cache, pc, const_slot, save_slot, info, true);
        }
    }
    // the back-edge label sits after the fall-through spill
    x86_cache_flush_back_edge(&cache, cb, chunk, entry, back_edge,
                              info->live_out | info->owned_writes);  // frame must carry the
    label_off[back_edge - entry] = (int32_t)cb->len;                 // values the exit writes back

    emit_u8(cb, 0xE9);                                               // jmp loop_top
    int32_t back_rel = loop_top - (int32_t)(cb->len + 4);
    emit_i32(cb, back_rel);

    int exit_label = (int)cb->len;                                   // exit target

    if (numeric_exit_patch != (size_t)-1) {                           // counter-test failure
        int32_t erel = (int32_t)exit_label - (int32_t)(numeric_exit_patch + 4);
        memcpy(cb->buf + numeric_exit_patch, &erel, 4);
    }

    for (int i = 0; i < info->n_bail_patches; i++) {                 // patch vm->running bail-outs
        int32_t brel = exit_label - (int32_t)(info->bail_patch_at[i] + 4);
        memcpy(cb->buf + info->bail_patch_at[i], &brel, 4);
    }

    for (int i = 0; i < nfix; i++) {                                 // patch every recorded jump
        int tgt = fixups[i].target_pc;
        int32_t rel;
        if (tgt == info->exit_pc) {
            rel = exit_label - (int32_t)(fixups[i].patch_at + 4);
        } else {
            int idx = tgt - entry;
            if (idx < 0 || idx > range_size || label_off[idx] < 0)
                JIT_FATAL("jump target out of range in cond-enter loop (pc=%d tgt=%d)", entry, tgt);
            rel = label_off[idx] - (int32_t)(fixups[i].patch_at + 4);
        }
        memcpy(cb->buf + fixups[i].patch_at, &rel, 4);
    }

    m = info->live_out | info->owned_writes;                         // survivors + owned frames
    bool wb_saved = false;                                           // frame_reg saved by first slot
    while (m) {
        int s = __builtin_ctzll(m);
        m &= m - 1;
        if (s >= 64) break;
        // borrowed views go through the same store_transfer helper
        emit_writeback_slot(cb, abi, ctx, info, s, save_slot, &wb_saved);  // point, load, call
    }

    for (int i = 0; i < info->n_cached_tables; i++) {                // restore cached table gprs
        x86_emit_load_r64_rbp(cb, info->cached_table_gpr[i], x86_slot_disp(cached_gpr_save_slot[i]));
    }
    for (int i = 0; i < info->n_derived_caches; i++) {               // restore derived table gprs
        x86_emit_load_r64_rbp(cb, info->derived_gpr[i], x86_slot_disp(derived_gpr_save_slot[i]));
    }
    for (int i = 0; i < info->n_staged_consts; i++) {                 // restore staged-const gprs
        x86_emit_load_r64_rbp(cb, info->staged_const_gpr[i],
                              x86_slot_disp(staged_gpr_save_slot[i]));
    }

    if (need_rbx_save) {
        x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(rbx_save_slot));   // restore caller's rbx
    }

    emit_leave_ret(cb, abi, base_frame);                             // leave; ret

    for (int k = 0; k < n_calls; k++) {                             // nested-call trampolines:
        size_t tramp = branchy_emit_trampoline(cb, abi, calls[k].vec_fn,
                                              calls[k].fast_fn);
        int32_t trel = (int32_t)tramp - (int32_t)(call_patches[k] + 4);
        memcpy(cb->buf + call_patches[k], &trel, 4);                // patch the call site
    }

    free(join_merge);                                               // scratch join marks done
    free(fused_src);                                                // fused-edge marks done
    *out_fn = (void*)(cb->buf + mark);                               // publish entry pointer
    return true;                                                     // emission successful
}

// resets the per-emission bail bookkeeping
static void loop_bail_reset(JITContext* ctx, JitLoopInfo* info) {
    info->n_bail_patches = 0;                                     // fresh fixups for this variant
    info->bail_patch_at = ctx->scratch_bail;                      // shared, one entry per pc
}

// true when the body carries branches
static bool loop_body_needs_walker(JITContext* ctx, JitLoopInfo* info) {
    for (int pc = info->entry_pc + 1; pc < info->back_edge_pc; pc++) {
        Opcode op = ctx->chunk->code[pc].opcode;
        if (op == OP_JUMP || op == OP_JUMP_IF_FALSE ||
            (op >= OP_JUMP_IF_EQ && op <= OP_JUMP_IF_NOT_NONE) ||
            op == OP_FOR_INIT || op == OP_FOR_NEXT || op == OP_FOR_NEXT_LOOP)
            return true;                                           // branchy / nested span
    }
    return false;                                                  // straight-line body
}

// emits native code for a single native loop, dispatching by kind
bool x86_64_emit_loop(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                      JitLoopInfo* info, int step_sign, void** out_fn) {
    loop_bail_reset(ctx, info);                                      // fresh state per variant
    if (info->kind == JIT_LOOP_TABLE_ITER) {                         // table iteration loop
        return x86_64_emit_table_iter_loop(abi, ctx, cb, info, out_fn);
    }
    if (info->kind == JIT_LOOP_COND_ENTER) {                         // condition-entry loop
        return x86_64_emit_cond_enter_loop(abi, ctx, cb, info, step_sign, out_fn);
    }
    if (info->kind == JIT_LOOP_NUMERIC_FOR && loop_body_needs_walker(ctx, info)) {
        // guarded bodies (if/else, nested while, nested for) lower through the branchy walker
        return x86_64_emit_cond_enter_loop(abi, ctx, cb, info, step_sign, out_fn);
    }
    return x86_64_emit_numeric_loop(abi, ctx, cb, info, step_sign, /*is_pure=*/true, out_fn);
}

// slow-path numeric-loop emitter (base arithmetic); used when the fast guard fails
bool x86_64_emit_loop_slow(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                            JitLoopInfo* info, int step_sign, void** out_fn) {
    if (info->kind != JIT_LOOP_NUMERIC_FOR && info->kind != JIT_LOOP_CONDITION)
        return false;                                                // slow variant only for numeric loops
    loop_bail_reset(ctx, info);                                      // fresh state per variant
    return x86_64_emit_numeric_loop(abi, ctx, cb, info, step_sign, /*is_pure=*/false, out_fn);
}