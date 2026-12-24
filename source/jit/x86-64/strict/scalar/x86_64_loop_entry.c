// source/jit/x86-64/strict/scalar/x86_64_loop_entry.c
// Loop-kind dispatch entries
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"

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