// source/jit/x86-64/strict/scalar/x86_64_loop_stage.c
// Loop-invariant staging, cache flush and body dispatcher
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"
#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm.h"
#include <stddef.h>
#include <string.h>

// hoists up to 4 loop-invariant array_part ptrs into callee-saved gprs; primary stays in rbx
void assign_table_caches(JITContext* ctx, JitLoopInfo* info) {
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
void align_loop_entry(CodeBuf* cb) {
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
void x86_cache_flush_back_edge(XmmCache* c, CodeBuf* cb,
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
