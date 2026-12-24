// source/jit/x86-64/strict/scalar/x86_64_loop_walk.c
// Branchy condition-entry walker for guarded loop bodies
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"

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