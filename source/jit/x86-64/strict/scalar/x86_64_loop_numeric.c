// source/jit/x86-64/strict/scalar/x86_64_loop_numeric.c
// Numeric-for native loop emitter (fast and slow variants)
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"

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
void emit_writeback_slot(CodeBuf* cb, const X86_64Abi* abi, JITContext* ctx,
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
void emit_unseeded_none_fill(CodeBuf* cb, int nregs, uint64_t seeded) {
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
                        // other tables — or ref-valued stores, which route through
                        // the refcount-aware helper paths reading frame[key] — take
                        // the guarded path instead
                        bool raw = info->for_var_gpr >= 0 &&
                                   d == info->table.slot &&
                                   !info->table.volatile_slot &&
                                   b >= 0 && b < 64 &&
                                   !((info->tagged_slots >> b) & 1ULL);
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
                    if (raw_path && (b < 0 || b >= 64 ||              // ref-valued stores route
                                     ((info->tagged_slots >> b) & 1ULL)))
                        raw_path = false;                             // through helper paths that
                    if (!raw_path) unused = false;                  // read frame[key]: value use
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

    int loop_top = (int)cb->len;                                     // loop start address
    XmmCache cache = cache_start;                                    // live cache state
    XmmCache exit_cache;                                              // cache state after the loop guard, before the body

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
