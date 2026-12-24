// source/jit/jit.c
// Implementation of JIT core for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "jit_internal.h"
#include "jit_ops.h"
#include "vm_value.h"
#include "vm_table.h"
#include "vm.h"
#include "array_arena.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
#include "jit_disasm.h"
#endif

// lazy-cached env lookup: getenv is called once per process, not per loop entry
static int jit_trace_env = -1;

// returns true if SINTER_JIT_TRACE is set; this does not require a trace build
static bool jit_trace_enabled(void) {
    if (jit_trace_env < 0) {
        const char* value = getenv("SINTER_JIT_TRACE");
        jit_trace_env = (value && value[0] && strcmp(value, "0") != 0) ? 1 : 0;
    }
    return jit_trace_env != 0;
}

// returns a readable loop kind for trace output
static const char* jit_trace_loop_kind(JitLoopKind kind) {
    switch (kind) {
        case JIT_LOOP_NUMERIC_FOR: return "numeric-for";
        case JIT_LOOP_CONDITION:   return "condition";
        case JIT_LOOP_TABLE_ITER:  return "table-iter";
        case JIT_LOOP_COND_ENTER:  return "cond-enter";
        default:                  return "unknown";
    }
}

// describes a conservative backend rejection without treating it as a runtime error
static const char* jit_trace_loop_reject_reason(JitLoopInfo* info, char* buf, size_t cap) {
    (void)info;
    (void)buf;
    (void)cap;
    return "backend declined this loop shape";
}

// reports whether a loop variant was emitted or left to the interpreter
static void jit_trace_loop_emit(int index, JitLoopInfo* info, bool emitted, int step_sign) {
    if (!jit_trace_enabled()) return;

    if (emitted) {
        fprintf(stderr, "[jit] loop #%d pc=%d kind=%s compiled (step=%+d, live_in=0x%llx)\n",
                index, info->entry_pc, jit_trace_loop_kind(info->kind), step_sign,
                (unsigned long long)info->live_in);
    } else {
        char reason[96];
        fprintf(stderr, "[jit] loop #%d pc=%d kind=%s not compiled: %s; using interpreter\n",
                index, info->entry_pc, jit_trace_loop_kind(info->kind),
                jit_trace_loop_reject_reason(info, reason, sizeof(reason)));
    }
}

// dumps live-in slots on the first successful entry into a given loop
static void jit_trace_first_entry(JitLoopInfo* info, int pc, uint64_t* regs,
                                  bool counter_write) {
    if (!jit_trace_enabled() || info->trace_entered) return;
    info->trace_entered = true;                              // never print again for this loop

    fprintf(stderr, "[jit] entered native loop pc=%d kind=%s live_in=0x%llx counter_write=%d\n",
            pc, jit_trace_loop_kind(info->kind),
            (unsigned long long)info->live_in, counter_write ? 1 : 0);
    for (int s = 0; s < 64; s++) {
        if (info->live_in & (1ULL << s)) {
            fprintf(stderr, "[jit]   R%d type=%s check=%s\n", s,
                    vm_value_type_name(regs[s]),
                    info->live_in_kind[s] == JIT_SLOT_NUM_PROVEN ? "proven" :
                    info->live_in_kind[s] == JIT_SLOT_NUM ? "number" :
                    info->live_in_kind[s] == JIT_SLOT_TABLE ? "table" :
                    info->live_in_kind[s] == JIT_SLOT_TABLE_ANY ? "table-any" : "any");
        }
    }
}

// thread-local pointer to the innermost active jit_fatal catch frame
__thread jmp_buf* jit_bail_jmp = NULL;

// returns the backend for the compile-target architecture, or NULL
static const JitBackend* jit_get_backend(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return &jit_backend_x86_64;
#elif defined(__aarch64__) || defined(_M_ARM64)
    return NULL;  // aarch64 backend not implemented yet
#else
    return NULL;
#endif
}

// tears down a partially-built jit context and restores the previous bail frame
static JITContext* jit_fail(JITContext* ctx, jmp_buf* prev_bail) {
    jit_bail_jmp = prev_bail;
    jit_destroy(ctx);
    return NULL;
}

// tears down one function's native entries after its own emit failed
static void jit_drop_native_fn(JITContext* ctx, int func_idx) {
    ctx->func_table[func_idx] = NULL;                             // general entry gone
    ctx->many_table[func_idx] = NULL;                              // many-arg stub gone
    ctx->has_native[func_idx] = false;                             // callers must re-check
    ctx->compiled_count--;                                        // one fewer native fn
}

// post-emit safety: raw-path call sites assumed their callee would be emitted
static void jit_drop_raw_callers(JITContext* ctx) {
    BytecodeChunk* chunk = ctx->chunk;
    int n = ctx->func_count;
    bool dropped = true;                                           // fixpoint driver
    while (dropped) {
        dropped = false;
        for (int i = 0; i < n; i++) {
            if (!ctx->has_native[i]) continue;                     // already gone
            bool basic_caller = !ctx->pure[i] && ctx->basic[i];    // checked-dispatch tier
            for (int pc = ctx->range_start[i]; pc < ctx->range_end[i]; pc++) {
                Instruction* inst = &chunk->code[pc];
                if (inst->opcode != OP_CALL_0 &&                   // direct call sites
                    inst->opcode != OP_CALL_1 &&
                    inst->opcode != OP_CALL_2) continue;
                int target = inst->operands[1];                    // callee function index
                if (target < 0 || target >= n || ctx->has_native[target])
                    continue;                                      // entry exists: fine
                if (basic_caller &&                                 // basic tier checked its
                    (ctx->strict_pure[target] ||                    // callees at emit time:
                     (!ctx->pure[target] && !ctx->basic[target])))  // strict or interpreted
                    continue;                                      // callees use the runtime path
                jit_drop_native_fn(ctx, i);                        // raw path is broken: drop
                dropped = true;
                break;
            }
        }
    }
}

// true when every direct call target inside the loop body kept its native entry
static bool jit_loop_callees_native(JITContext* ctx, JitLoopInfo* info) {
    BytecodeChunk* chunk = ctx->chunk;
    int n = ctx->func_count;
    for (int pc = info->entry_pc; pc <= info->back_edge_pc; pc++) {
        Instruction* inst = &chunk->code[pc];
        if (inst->opcode != OP_CALL_0 &&                           // loop bodies call raw
            inst->opcode != OP_CALL_1 &&
            inst->opcode != OP_CALL_2) continue;
        int target = inst->operands[1];                            // callee function index
        if (target < 0 || target >= n || !ctx->has_native[target])
            return false;                                          // entry vanished post-analysis
    }
    return true;                                                   // every callee is in place
}

// compiles all numeric-pure functions and returns a jit context (or null)
JITContext* jit_create(BytecodeChunk* chunk) {
    if (!chunk || chunk->func_count < 1) {
        if (jit_trace_enabled())
            fprintf(stderr, "[jit] no bytecode functions to compile\n");
        return NULL;                                             // nothing to compile
    }

    const JitBackend* be = jit_get_backend();                    // pick backend for this arch
    if (!be) {
        if (jit_trace_enabled())
            fprintf(stderr, "[jit] no native backend for this architecture; using interpreter\n");
        return NULL;                                             // no backend, no jit
    }

    JITContext* ctx = (JITContext*)calloc(1, sizeof(JITContext));  // zero-initialised state
    if (!ctx) return NULL;                                         // allocation failed
    ctx->chunk = chunk;                                            // remember bytecode
    ctx->func_count = chunk->func_count;                           // number of functions
    ctx->backend = be;                                             // backend owns the code page

    int n = ctx->func_count;                                     // shorthand
    ctx->pure         = (bool*)calloc(n, sizeof(bool));          // per-fn fast-tier flag
    ctx->basic        = (bool*)calloc(n, sizeof(bool));          // per-fn basic-tier flag
    ctx->strict_pure  = (bool*)calloc(n, sizeof(bool));          // per-fn strict numeric purity
    ctx->strict_checked = (uint8_t**)calloc(n, sizeof(uint8_t*)); // per-fn strict fallback marks
    ctx->has_native   = (bool*)calloc(n, sizeof(bool));          // per-fn: code emitted?
    ctx->can_suspend  = (bool*)calloc(n, sizeof(bool));           // per-fn: may await transitively
    ctx->range_start  = (int*) calloc(n, sizeof(int));           // per-fn first pc
    ctx->range_end    = (int*) calloc(n, sizeof(int));           // per-fn one past last pc
    ctx->func_table   = (void**)calloc(n, sizeof(void*));        // per-fn runtime entry slot
    ctx->many_table   = (void**)calloc(n, sizeof(void*));        // per-fn many-arg entry slot
    ctx->return_type  = (JitReturnType*)calloc(n, sizeof(JitReturnType));  // per-fn return kind

    if (!ctx->pure || !ctx->basic || !ctx->strict_pure ||        // verify allocations
        !ctx->strict_checked ||
        !ctx->has_native || !ctx->can_suspend ||
        !ctx->range_start || !ctx->range_end || !ctx->func_table ||
        !ctx->many_table || !ctx->return_type) {
        jit_destroy(ctx);                                        // cleanup on failure
        return NULL;
    }

    if (!jit_analyze(ctx)) {
        if (jit_trace_enabled())
            fprintf(stderr, "[jit] analysis found no native compilation candidates; using interpreter\n");
        jit_destroy(ctx);
        return NULL;
    }                                                               // purity + loops

    // install the outer jit_fatal catch frame
    jmp_buf bail;
    jmp_buf* prev_bail = jit_bail_jmp;
    jit_bail_jmp = &bail;
    if (setjmp(bail) != 0) {
        return jit_fail(ctx, prev_bail);                         // OOM, sizing, or analysis mismatch
    }

    // allocate executable memory via the backend (mmap / virtualalloc)
    size_t cap = (size_t)chunk->code_count * be->bytes_per_instruction + 16384
               + x86_builtin_site_budget(chunk, 0, chunk->code_count)
               + 24576ULL * (uint64_t)(ctx->loop_count > 0 ? ctx->loop_count : 0);
    ctx->code = (uint8_t*)be->alloc_exec(cap);
    if (!ctx->code) {                                            // allocation failed
        return jit_fail(ctx, prev_bail);                         // cleanup
    }
    ctx->code_size = cap;                                        // remember for free_exec

    // reusable scratch buffers, sized once for the whole chunk
    int code_count = chunk->code_count;
    ctx->scratch_is_target = (bool*)calloc(code_count, sizeof(bool));
    ctx->scratch_label_off = (int32_t*)malloc(sizeof(int32_t) * (code_count + 1));
    ctx->scratch_bail      = (size_t*)malloc(sizeof(size_t) * code_count);   // one bail-out per pc suffices
    ctx->scratch_ret       = (size_t*)malloc(sizeof(size_t) * code_count);   // one return jump per pc suffices
    ctx->scratch_fixups    = (JumpFixup*)malloc(sizeof(JumpFixup) * code_count);
    ctx->scratch_code_buf_cap = (size_t)code_count * be->bytes_per_instruction + 1024
                               + x86_builtin_site_budget(chunk, 0, code_count);
    ctx->scratch_code_buf  = (uint8_t*)malloc(ctx->scratch_code_buf_cap);
    if (!ctx->scratch_is_target || !ctx->scratch_label_off ||    // verify scratch allocations
        !ctx->scratch_bail || !ctx->scratch_ret ||
        !ctx->scratch_fixups || !ctx->scratch_code_buf) {
        return jit_fail(ctx, prev_bail);                         // cleanup on failure
    }

    CodeBuf cb = { ctx->code, 0, cap };                          // code emission state

    for (int i = 0; i < n; i++) {                                // emit each compilable function
        if (!ctx->pure[i] && !ctx->basic[i]) continue;           // skip uncompiled fns
        size_t before = cb.len;
        (void)before;                                            // only read by trace build
        if (!be->emit_function(ctx, &cb, i, &ctx->func_table[i])) {
            ctx->func_table[i] = NULL;                           // clear partial slot
            continue;                                            // emit failed, move on
        }
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
        if (jit_trace_enabled()) {
            char lbl[96];
            snprintf(lbl, sizeof(lbl),
                     "; === function %d (arity=%d, regs=%d, tier=%s) ===",
                     i, chunk->functions[i].arity,
                     chunk->functions[i].max_registers,
                     ctx->strict_pure[i] ? "strict" :
                     ctx->pure[i]      ? "pure" : "basic");
            // the shared pool precedes the first body: dump starts at the entry
            size_t body_off = (size_t)((uint8_t*)ctx->func_table[i] - ctx->code);
            jit_disasm_dump(lbl, ctx->code + body_off, cb.len - body_off);
        }
#endif
        ctx->has_native[i] = true;                               // mark as compiled
        ctx->compiled_count++;                                   // count successful
    }

    // a raw-path caller whose callee lost its emit would jump through a NULL
    // entry: settle that now, before loops ask for the same callees
    jit_drop_raw_callers(ctx);

    for (int i = 0; i < ctx->loop_count; i++) {                  // emit each loop body
        JitLoopInfo* info = &ctx->loops[i];
        if (!jit_loop_callees_native(ctx, info)) {              // a body callee lost its
            if (jit_trace_enabled())                              // native entry post-analysis
                fprintf(stderr, "[jit] loop #%d pc=%d kind=%s not compiled: "
                                "callee lost its native entry; using interpreter\n",
                        i, info->entry_pc, jit_trace_loop_kind(info->kind));
            continue;                                            // raw calls cannot run
        }
        info->native_fn          = NULL;                         // clear before attempting
        info->native_fn_neg      = NULL;                         // clear before attempting
        info->native_fn_slow     = NULL;                         // clear slow-path entries too
        info->native_fn_slow_neg = NULL;
        info->native_fn_vec      = NULL;                         // simd variant, if any
        info->native_fn_gpr      = NULL;                         // gpr integer variant, if any
        info->native_fn_gpr_neg  = NULL;
        info->vec_entries        = 0;                            // runtime selection counters
        info->vec_bails          = 0;
        info->vec_dst_tbl         = -1;
        info->vec_store_grows     = false;
        info->vec_src_tbl[0]      = -1;
        info->vec_src_tbl[1]      = -1;
        info->vec_src_tbl[2]      = -1;
        info->vec_src_tbl[3]      = -1;
        info->vec_src_tbl[4]      = -1;
        info->vec_src_tbl[5]      = -1;
        info->vec_src_n            = 0;

        bool any = false;                                        // did any variant succeed?

        // simd variant: pure win when the body matches a vector pattern
        if (be->emit_loop_vec) {
            if (be->emit_loop_vec(ctx, &cb, info, (void**)&info->native_fn_vec)) {
                any = true;
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                if (jit_trace_enabled()) {
                    char lbl[96];
                    snprintf(lbl, sizeof(lbl),
                             "; === loop %d @pc=%d kind=%s SIMD variant ===",
                             i, info->entry_pc, jit_trace_loop_kind(info->kind));
                    size_t off = (size_t)((uint8_t*)info->native_fn_vec - ctx->code);
                    jit_disasm_dump(lbl, ctx->code + off, cb.len - off);
                }
#endif
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d simd variant compiled\n",
                            i, info->entry_pc);
            }
        }

        if (info->kind == JIT_LOOP_NUMERIC_FOR) {
            if (info->vec_only) {
                // refcount clash on a body slot: scalar variants would leak
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d kind=%s not compiled: "
                                    "vec-only (refcount clash); scalar tiers declined\n",
                            i, info->entry_pc, jit_trace_loop_kind(info->kind));
            } else {
            bool want_pos = (info->step_sign >= 0);              // 0 or +1
            bool want_neg = (info->step_sign <= 0);              // 0 or -1
            void* fn_pos = NULL;
            void* fn_neg = NULL;
            size_t before;

            (void)before;                                        // only read by trace build
            if (want_pos) {
                before = cb.len;
                bool emitted = be->emit_loop(ctx, &cb, info, +1, &fn_pos);
                jit_trace_loop_emit(i, info, emitted, +1);
                if (emitted) {
                    info->native_fn = (void (*)(uint64_t*, uint64_t*))fn_pos;   // positive-step entry
                    any = true;
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                    if (jit_trace_enabled()) {
                        char lbl[96];
                        snprintf(lbl, sizeof(lbl),
                                 "; === loop %d @pc=%d kind=numeric-for step=+1 ===",
                                 i, info->entry_pc);
                        jit_disasm_dump(lbl, ctx->code + before, cb.len - before);
                    }
#endif
                }
            }
            if (want_neg) {
                before = cb.len;
                bool emitted = be->emit_loop(ctx, &cb, info, -1, &fn_neg);
                jit_trace_loop_emit(i, info, emitted, -1);
                if (emitted) {
                    info->native_fn_neg = (void (*)(uint64_t*, uint64_t*))fn_neg;  // negative-step entry
                    any = true;
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                    if (jit_trace_enabled()) {
                        char lbl[96];
                        snprintf(lbl, sizeof(lbl),
                                 "; === loop %d @pc=%d kind=numeric-for step=-1 ===",
                                 i, info->entry_pc);
                        jit_disasm_dump(lbl, ctx->code + before, cb.len - before);
                    }
#endif
                }
            }
            }
        } else if (!info->vec_only) {
            void* fn = NULL;
            size_t before = cb.len;
            (void)before;                                        // only read by trace build
            bool emitted = be->emit_loop(ctx, &cb, info, 0, &fn);
            jit_trace_loop_emit(i, info, emitted, 0);
            if (emitted) {
                info->native_fn = (void (*)(uint64_t*, uint64_t*))fn;       // single variant
                any = true;
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                if (jit_trace_enabled()) {
                    char lbl[96];
                    snprintf(lbl, sizeof(lbl),
                             "; === loop %d @pc=%d kind=%s ===",
                             i, info->entry_pc, jit_trace_loop_kind(info->kind));
                    jit_disasm_dump(lbl, ctx->code + before, cb.len - before);
                }
#endif
            }
        }

        // also emit the slow-path variant if the backend supports it
        if (be->emit_loop_slow && info->kind != JIT_LOOP_TABLE_ITER && !info->vec_only) {
            bool slow_want_pos = (info->kind != JIT_LOOP_NUMERIC_FOR) || info->step_sign >= 0;
            bool slow_want_neg = info->kind == JIT_LOOP_NUMERIC_FOR && info->step_sign <= 0;
            void* slow_pos = NULL;
            void* slow_neg = NULL;
            if (slow_want_pos && be->emit_loop_slow(ctx, &cb, info, +1, &slow_pos)) {
                info->native_fn_slow = (void (*)(uint64_t*, uint64_t*))slow_pos;
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d slow variant compiled (step=%+d)\n",
                            i, info->entry_pc, +1);
            }
            if (slow_want_neg && be->emit_loop_slow(ctx, &cb, info, -1, &slow_neg)) {
                info->native_fn_slow_neg = (void (*)(uint64_t*, uint64_t*))slow_neg;
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d slow variant compiled (step=%+d)\n",
                            i, info->entry_pc, -1);
            }
        }

        // gpr integer variant: straight-line integer bodies lowered fully into general-purpose registers
        if (be->emit_loop_gpr && !info->vec_only &&
            (info->kind == JIT_LOOP_NUMERIC_FOR || info->kind == JIT_LOOP_CONDITION)) {
            bool gpr_want_pos = (info->kind == JIT_LOOP_CONDITION) || info->step_sign > 0;
            bool gpr_want_neg = info->kind == JIT_LOOP_NUMERIC_FOR && info->step_sign < 0;
            void* gpr_pos = NULL;
            void* gpr_neg = NULL;
            if (gpr_want_pos && be->emit_loop_gpr(ctx, &cb, info, +1, &gpr_pos)) {
                info->native_fn_gpr = (void (*)(uint64_t*, uint64_t*))gpr_pos;
                any = true;
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d gpr integer variant compiled (step=%+d)\n",
                            i, info->entry_pc,
                            info->kind == JIT_LOOP_CONDITION ? 0 : +1);
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                if (jit_trace_enabled()) {
                    char lbl[96];
                    snprintf(lbl, sizeof(lbl),
                             "; === loop %d @pc=%d kind=%s GPR integer variant ===",
                             i, info->entry_pc, jit_trace_loop_kind(info->kind));
                    size_t off = (size_t)((uint8_t*)info->native_fn_gpr - ctx->code);
                    jit_disasm_dump(lbl, ctx->code + off, cb.len - off);
                }
#endif
            }
            if (gpr_want_neg && be->emit_loop_gpr(ctx, &cb, info, -1, &gpr_neg)) {
                info->native_fn_gpr_neg = (void (*)(uint64_t*, uint64_t*))gpr_neg;
                any = true;
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] loop #%d pc=%d gpr integer variant compiled (step=%+d)\n",
                            i, info->entry_pc, -1);
#if defined(SINTER_JIT_TRACE_BUILD) && SINTER_JIT_TRACE_BUILD
                if (jit_trace_enabled()) {
                    char lbl[96];
                    snprintf(lbl, sizeof(lbl),
                             "; === loop %d @pc=%d kind=%s GPR integer variant (neg step) ===",
                             i, info->entry_pc, jit_trace_loop_kind(info->kind));
                    size_t off = (size_t)((uint8_t*)info->native_fn_gpr_neg - ctx->code);
                    jit_disasm_dump(lbl, ctx->code + off, cb.len - off);
                }
#endif
            }
        }

        if (!any) continue;                                      // emit failed, mark unusable
        ctx->compiled_count++;                                   // count successful
    }

    if (ctx->compiled_count == 0) {
        if (jit_trace_enabled())
            fprintf(stderr, "[jit] no native code emitted from %d loop candidate(s); using interpreter\n",
                    ctx->loop_count);
        return jit_fail(ctx, prev_bail);                            // nothing usable
    }

    if (jit_trace_enabled()) {
        int native_loops = 0;
        for (int i = 0; i < ctx->loop_count; i++)
            if (ctx->loops[i].native_fn || ctx->loops[i].native_fn_neg ||
                ctx->loops[i].native_fn_vec || ctx->loops[i].native_fn_gpr ||
                ctx->loops[i].native_fn_gpr_neg) native_loops++;
        fprintf(stderr, "[jit] ready: %d native function(s), %d native loop(s)\n",
                ctx->compiled_count - native_loops, native_loops);
    }

    // build the pc -> loop lookup used by jit_try_native_loop on each entry pc
    if (ctx->loop_count > 0) {
        ctx->pc_to_loop = (int*)malloc(sizeof(int) * chunk->code_count);
        if (ctx->pc_to_loop) {
            for (int i = 0; i < chunk->code_count; i++) ctx->pc_to_loop[i] = -1;  // default: not a loop
            for (int i = 0; i < ctx->loop_count; i++) {
                if (!ctx->loops[i].native_fn && !ctx->loops[i].native_fn_neg &&
                    !ctx->loops[i].native_fn_vec && !ctx->loops[i].native_fn_gpr &&
                    !ctx->loops[i].native_fn_gpr_neg) continue;       // skip failed emits
                ctx->pc_to_loop[ctx->loops[i].entry_pc] = i;     // entry pc -> loop index
                if (ctx->loops[i].kind == JIT_LOOP_COND_ENTER) {
                    ctx->pc_to_loop[ctx->loops[i].back_edge_pc] = i;
                }
            }
        }
        // and its bitmap twin
        ctx->loop_bitmap = (uint64_t*)calloc((size_t)chunk->code_count / 64 + 1,
                                             sizeof(uint64_t));
        for (int i = 0; i < ctx->loop_count; i++) {
            if (!ctx->loops[i].native_fn && !ctx->loops[i].native_fn_neg &&
                !ctx->loops[i].native_fn_vec) continue;           // skip failed emits
            ctx->loop_bitmap[ctx->loops[i].entry_pc / 64] |=
                (uint64_t)1 << (ctx->loops[i].entry_pc % 64);
            if (ctx->loops[i].kind == JIT_LOOP_COND_ENTER) {
                ctx->loop_bitmap[ctx->loops[i].back_edge_pc / 64] |=
                    (uint64_t)1 << (ctx->loops[i].back_edge_pc % 64);
            }
        }
    }

    // flip rw -> rx through the backend (mprotect on linux, virtualprotect on windows)
    if (!be->make_exec(ctx->code, ctx->code_size)) {
        return jit_fail(ctx, prev_bail);                         // flip failed
    }
    __builtin___clear_cache((char*)ctx->code, (char*)ctx->code + cb.len);  // icache flush

    jit_bail_jmp = prev_bail;                                    // leave the TLS as we found it
    return ctx;                                                  // success
}

// releases all resources held by the JIT context, including the code page
void jit_destroy(JITContext* ctx) {
    if (!ctx) return;                                            // null guard
    // drop the bitmap mirror in the vm before the memory goes away
    if (ctx->vm != NULL) {
        VM* v = (VM*)ctx->vm;
        if (v->jit_loop_bitmap == ctx->loop_bitmap) v->jit_loop_bitmap = NULL;
    }
    // release the executable page through the backend that allocated it
    if (ctx->code && ctx->backend) {
        ctx->backend->free_exec(ctx->code, ctx->code_size);
    }
    free(ctx->pure);                                             // free fast-tier flags
    free(ctx->basic);                                            // free basic-tier flags
    if (ctx->strict_checked)                                      // free per-fn fallback marks
        for (int i = 0; i < ctx->func_count; i++) free(ctx->strict_checked[i]);
    free(ctx->strict_checked);                                    // free the mark table itself
    free(ctx->strict_pure);                                      // free strict-purity flags
    free(ctx->has_native);                                       // free native flags
    free(ctx->can_suspend);                                      // free await-reachability flags
    free(ctx->range_start);                                      // free range starts
    free(ctx->range_end);                                        // free range ends
    free(ctx->func_table);                                       // free runtime slots
    free(ctx->many_table);                                       // free many-arg entry slots
    free(ctx->loop_bitmap);                                      // free the entry bitmap
    free(ctx->return_type);                                      // free return-kind table
    free(ctx->loops);                                            // free loop info array
    free(ctx->pc_to_loop);                                       // free pc->loop lookup
    free(ctx->scratch_is_target);                                // free shared jump-target marks
    free(ctx->scratch_label_off);                                // free shared label offsets
    free(ctx->scratch_bail);                                     // free shared bail offsets
    free(ctx->scratch_ret);                                      // free shared return-jump offsets
    free(ctx->scratch_fixups);                                   // free shared jump fixups
    free(ctx->scratch_code_buf);                                 // free shared scratch emitter
    free(ctx);                                                   // free context itself
}

// returns true if function `func_idx` has a native implementation
bool jit_has_native(JITContext* ctx, int func_idx) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return false;  // validate args
    return ctx->has_native[func_idx];                            // true if code was emitted
}

// returns how function `func_idx` returns its value (number, bool, or none)
JitReturnType jit_return_type(JITContext* ctx, int func_idx) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return JIT_RET_NUMBER;  // fallback
    return ctx->return_type[func_idx];                           // declared return kind
}

// invokes a compiled function taking no arguments
double jit_call_0(JITContext* ctx, int func_idx) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return 0.0;  // validate args
    void* p = ctx->func_table[func_idx];                         // fetch native entry pointer
    if (!p) return 0.0;                                          // function was not compiled
    double (*fn)(void);                                          // declare fn-ptr type
    memcpy(&fn, &p, sizeof(void*));                              // avoid fn-ptr cast ub
    return fn();                                                 // call native code
}

// invokes a compiled function taking one double argument
double jit_call_1(JITContext* ctx, int func_idx, double a) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return 0.0;  // validate args
    void* p = ctx->func_table[func_idx];                         // fetch native entry pointer
    if (!p) return 0.0;                                          // function was not compiled
    double (*fn)(double);                                        // declare fn-ptr type
    memcpy(&fn, &p, sizeof(void*));                              // avoid fn-ptr cast ub
    return fn(a);                                                // call native code with arg
}

// invokes a compiled function taking two double arguments
double jit_call_2(JITContext* ctx, int func_idx, double a, double b) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return 0.0;  // validate args
    void* p = ctx->func_table[func_idx];                         // fetch native entry pointer
    if (!p) return 0.0;                                          // function was not compiled
    double (*fn)(double, double);                                // declare fn-ptr type
    memcpy(&fn, &p, sizeof(void*));                              // avoid fn-ptr cast ub
    return fn(a, b);                                             // call native code with args
}

// invokes a compiled function through its many-arg entry
double jit_call_many(JITContext* ctx, int func_idx, uint64_t* args, int argc) {
    if (!ctx || !args || func_idx < 0 || func_idx >= ctx->func_count) return 0.0;  // validate args
    void* p = ctx->many_table[func_idx];                         // fetch many-arg entry stub
    if (!p) return 0.0;                                          // stub was not emitted
    double (*fn)(uint64_t*);                                     // one pointer parameter
    memcpy(&fn, &p, sizeof(void*));                              // avoid fn-ptr cast ub
    (void)argc;                                                  // arity is baked into the stub
    return fn(args);                                             // stub tail-jumps into the body
}

// true when the compiled entry consumes raw doubles only (unchecked arithmetic)
bool jit_strict_pure(JITContext* ctx, int func_idx) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return false;  // validate args
    return ctx->strict_pure[func_idx] && ctx->has_native[func_idx];  // emitted and unchecked
}

// true when the function may suspend transitively
bool jit_can_suspend(JITContext* ctx, int func_idx) {
    if (!ctx || func_idx < 0 || func_idx >= ctx->func_count) return true;  // unknown: stay safe
    return ctx->can_suspend[func_idx];
}

// re-tags a raw jit return value according to the callee's proven return kind
Value jit_box_value(JITContext* jit, int func_idx, double r) {
    switch (jit_return_type(jit, func_idx)) {
        case JIT_RET_BOOL: {
            // jit booleans are nan-boxed (MAKE_BOOL bits in xmm0); AS_BOOL tests bit 0
            uint64_t bits;
            memcpy(&bits, &r, 8);
            return MAKE_BOOL((bits & 1) != 0);
        }
        case JIT_RET_NONE: return MAKE_NONE();                   // none tag, r ignored
        case JIT_RET_ANY: {
            // return type wasn't provable at compile time
            uint64_t bits;
            memcpy(&bits, &r, 8);

            // plain number
            if ((bits & QNAN) != QNAN) {
                return bits;
            }

            // qnan-tagged. look at the tag field (bits 48-50).
            uint64_t tag = (bits >> TAG_SHIFT) & TAG_MASK;
            if (tag != 0) {
                return bits;
            }

            // tag == 0
            if (bits == MAKE_QNAN(TAG_NONE)) {
                return bits;                                     // it's none
            }

            // real nan
            return MAKE_QNAN(TAG_NAN) | (bits >> 63);
        }
        default:           return MAKE_NUMBER(r);                // plain number
    }
}

// returns the number of functions that were successfully JIT-compiled
int jit_compiled_count(JITContext* ctx) {
    return ctx ? ctx->compiled_count : 0;                        // number of JITted functions
}

// back-pointer for numeric-for reseed; ctx dies before vm so no dangling risk
void jit_set_vm(JITContext* ctx, void* vm) {
    if (!ctx) return;
    ctx->vm = vm;
    // publish the native-loop bitmap where the asm kernel can test it inline
    if (vm != NULL) {
        ((VM*)vm)->jit_loop_bitmap = ctx->loop_bitmap;
    }
}

// checks a single live-in slot against the loop's expected kind
static bool live_in_slot_ok(Value v, JitSlotKind kind, JitTableUse* use) {
    if (kind == JIT_SLOT_NUM_PROVEN) {
        return true;                                       // static proof makes an entry guard redundant
    }
    if (kind == JIT_SLOT_ANY) {
        return true;                                       // helper-lowered reads check at runtime
    }
    if (kind == JIT_SLOT_NUM) {
        return IS_NUMBER(v);                               // numeric slot: any unboxed double
    }
    if (kind == JIT_SLOT_TABLE_ANY) {
        return IS_TABLE(v);                                // any table, hash-only included
    }
    if (!IS_TABLE(v)) return false;                        // table slot: must be a table
    Table* t = AS_TABLE(v);
    if (t->array_part == NULL) return false;               // empty table, nothing to read
    if (t->hash_count != 0) return false;                  // only array-only tables
    if (t->array_count < use->min_count) return false;     // static index out of bounds
    if (use->written && t->array_capacity < use->max_idx) return false;  // set would grow the array
    return true;
}

// checks numeric loop-control slots unless the live-in pass already proved them
static bool numeric_control_slot_ok(JitLoopInfo* info, uint64_t* regs,
                                    int frame_size, int slot) {
    if (slot < 0 || slot >= frame_size) return false;
    // only a static proof lets us skip the runtime check
    if (slot < 64 && (info->live_in & (1ULL << slot)) &&
        info->live_in_kind[slot] == JIT_SLOT_NUM_PROVEN) {
        return true;
    }
    return IS_NUMBER(regs[slot]);
}

// emits a trace-only note when a runtime guard selects the interpreter
static void jit_trace_guard_reject(int pc, int slot, Value value) {
    if (!jit_trace_enabled()) return;
    fprintf(stderr, "[jit] loop pc=%d entry guard rejected R%d (type=%s); using slow variant\n",
            pc, slot, vm_value_type_name(value));
}

// ensures t->array_part has capacity for `end` slots and array_count >= end
static bool counter_write_prepare(Table* t, int end) {
    if (!t || end < 1) return false;
    if (end > t->array_count) {
        table_set_int(t, end - 1, MAKE_NONE());
        if (t->array_count < end) return false;   // allocation failed
    }
    return true;
}

// ---- vec store prepare instrumentation (SINTER_GROW_STATS=1) ----
extern uint64_t g_grow_fill_elems;
uint64_t g_vsp_calls = 0, g_vsp_grows = 0, g_vsp_fill_elems = 0;
__attribute__((destructor)) static void vsp_stats_dump(void) {
    if (!getenv("SINTER_GROW_STATS")) return;
    fprintf(stderr, "[vsp] prepare calls=%llu grows=%llu fill_elems=%llu\n",
            (unsigned long long)g_vsp_calls, (unsigned long long)g_vsp_grows,
            (unsigned long long)g_vsp_fill_elems);
}

// prepares a table row for vectorized counter-keyed stores
bool jit_vec_row_store_prepare(Table* t, int64_t start, int64_t end, int kernel_owns) {
    if (!t || start < 0 || end <= start || end > 2147483647) return false;
    g_vsp_calls++;
    if (!t->array_part) {                          // first array-part allocation
        int cap = (int)end;                        // size from the store bound
        Value* fresh = sinter_array_alloc(cap);      // hugepage arena
        if (!fresh) return false;
        t->array_part = fresh;
        t->array_capacity = cap;
        int fill_to = kernel_owns ? (int)start : cap;   // kernel owns the window
        for (int i = t->array_count; i < fill_to; i++)
            fresh[i] = MAKE_NONE();                // holes below the window
        g_vsp_fill_elems += (uint64_t)(fill_to - t->array_count);
        return true;                               // count stays; kernel syncs it
    }
    if (t->array_capacity < (int)end) {          // capacity-only growth
        g_vsp_grows++;
        int new_cap = t->array_capacity > 0 ? t->array_capacity : 8;
        while (new_cap < (int)end) new_cap *= 2;
        Value* fresh = sinter_array_alloc(new_cap);  // hugepage arena, no per-4KiB faults
        if (!fresh) return false;
        if (t->array_part) {
            memcpy(fresh, t->array_part, (size_t)t->array_count * sizeof(Value));
            sinter_array_free(t->array_part, t->array_capacity);
        }
        for (int i = t->array_count; i < new_cap; i++)
            fresh[i] = MAKE_NONE();
        g_vsp_fill_elems += (uint64_t)(new_cap - t->array_count);
        t->array_part = fresh;
        t->array_capacity = new_cap;
    }
    int hi = (int)end < t->array_count ? (int)end : t->array_count;
    for (int i = (int)start; i < hi; i++) {       // refcounted old values?
        Value v = t->array_part[i];
        if ((v & QNAN) == QNAN) {
            uint64_t tag = (v >> TAG_SHIFT) & TAG_MASK;
            if (tag == TAG_STRING || tag == TAG_TABLE ||
                tag == TAG_FUNCTION || tag == TAG_FUTURE) return false;
        }
    }
    return true;
}

// jam-build stats (SINTER_GROW_STATS=1)
uint64_t g_jb_rows = 0, g_jb_fill_elems = 0;
__attribute__((destructor)) static void jb_stats_dump(void) {
    if (!getenv("SINTER_GROW_STATS")) return;
    fprintf(stderr, "[jb] rows=%llu fill_elems=%llu\n",
            (unsigned long long)g_jb_rows, (unsigned long long)g_jb_fill_elems);
}

Table* jit_vec_jam_build_row(Table* base, int64_t j0, int64_t k_start0,
                             int64_t k_end) {
    // bounds mirror the validated kernel state
    if (!base || j0 < 0 || k_start0 < 0 ||
        k_end < k_start0 || k_end > 2147483647) return NULL;
    Table* row = table_create(8);                     // fresh row, ref_count = 1
    if (!row) return NULL;
    if (k_end > k_start0) {                          // fill window: size from it
        Value* fresh = sinter_array_alloc((int)k_end);   // hugepage arena
        if (!fresh) {                                // OOM: release and decline
            value_decref(MAKE_TABLE(row));             // unlinks + frees safely
            return NULL;
        }
        for (int i = 0; i < (int)k_start0; i++)      // holes below the window
            fresh[i] = MAKE_NONE();
        row->array_part = fresh;
        row->array_capacity = (int)k_end;
        row->array_count = (int)k_start0;            // kernel raises it to k_end
        g_jb_fill_elems += (uint64_t)(k_end - k_start0);
    }
    // store into base[j0] with TABLE_SET_NUM semantics
    base->array_part[j0] = MAKE_TABLE(row);
    if (j0 >= base->array_count) base->array_count = (int)j0 + 1;
    g_jb_rows++;
    return row;
}

// runs a compiled loop natively if its entry pc matches
#define JIT_GPR_INT_LIMIT 9007199254740992.0                     // 2^53

// true when the raw value is a number holding an integer in [-2^53, 2^53]
static bool jit_gpr_int_value(uint64_t raw, int64_t* out) {
    Value v = raw;
    if (!IS_NUMBER(v)) return false;                              // tagged / none / nan-boxed
    double d = AS_NUMBER(v);
    if (!(d >= -JIT_GPR_INT_LIMIT && d <= JIT_GPR_INT_LIMIT)) return false;  // rejects nan/inf too
    int64_t i = (int64_t)d;
    if ((double)i != d) return false;                             // fractional: not an integer
    *out = i;
    return true;
}

// runtime gate for the gpr integer-loop variant
static bool jit_gpr_loop_gate(JitLoopInfo* info, uint64_t* regs,
                              int frame_size, int* out_sign) {
    const JitGprLoopPlan* p = &info->gpr;
    if (!p->built) return false;
    *out_sign = 1;

    int64_t vals[JIT_GPR_MAX_SLOTS];
    for (int i = 0; i < p->n_slots; i++) {                        // (a) live-in integrality
        if (!p->live_in[i]) { vals[i] = 0; continue; }
        int s = p->slots[i];
        if (s < 0 || s >= frame_size) return false;
        if (!jit_gpr_int_value(regs[s], &vals[i])) return false;
    }

    int64_t T;                                                    // (b) exact trip count
    if (p->kind == 0) {                                           // numeric-for
        int64_t start = vals[p->counter_idx];
        int64_t end   = vals[p->bound_idx];
        int64_t step  = 0;
        if (info->for_step_reg < 0 || info->for_step_reg >= frame_size) return false;
        if (!jit_gpr_int_value(regs[info->for_step_reg], &step)) return false;
        if (step == 0 || step != (int64_t)p->step_imm) return false;  // runtime step must match
        *out_sign = (step > 0) ? 1 : -1;                          // the emitted literal
        if (step > 0) {
            if (end < start) return false;                        // zero trips: double tier runs it
            T = (end - start) / step + 1;
        } else {
            if (end > start) return false;
            T = (start - end) / (-step) + 1;
        }
    } else {                                                      // condition loop
        int64_t w0    = vals[p->walker_idx];
        int64_t bound = (p->kind == 1) ? vals[p->bound_idx] : (int64_t)p->bound_imm;
        int64_t s     = p->slope;
        if (s == 0) return false;
        switch ((Opcode)p->entry_op) {
            case OP_JUMP_IF_GTE: case OP_JUMP_IF_GTE_IMM:         // run while w <  bound
                if (s < 0) return false;                          // walker runs away: unbounded
                if (w0 >= bound) return false;                    // zero trips
                T = (bound - w0 + s - 1) / s;                     // ceil((bound - w0) / s)
                break;
            case OP_JUMP_IF_GT: case OP_JUMP_IF_GT_IMM:           // run while w <= bound
                if (s < 0) return false;
                if (w0 > bound) return false;
                T = (bound - w0) / s + 1;
                break;
            case OP_JUMP_IF_LTE: case OP_JUMP_IF_LTE_IMM:         // run while w >  bound
                if (s > 0) return false;
                if (w0 <= bound) return false;
                T = (w0 - bound - 1) / (-s) + 1;
                break;
            case OP_JUMP_IF_LT: case OP_JUMP_IF_LT_IMM:           // run while w >= bound
                if (s > 0) return false;
                if (w0 < bound) return false;
                T = (w0 - bound) / (-s) + 1;
                break;
            default:
                return false;
        }
    }
    if (T < JIT_GPR_MIN_TRIPS) return false;                      // short loop: not worth the gate

    // (c) whole-run range proof
    {
        __int128 series[6][JIT_GPR_MAX_SLOTS];
        int n = p->n_slots;
        for (int i = 0; i < n; i++) series[0][i] = vals[i];        // pass 0 starts at the live-ins
        for (int k = 0; k < 6; k++) {
            __int128 cur[JIT_GPR_MAX_SLOTS];
            for (int i = 0; i < n; i++) cur[i] = (k == 0) ? vals[i] : series[k - 1][i];
            if (p->kind == 0)                                     // counter = start + k*step
                cur[p->counter_idx] = (__int128)vals[p->counter_idx] +
                                      (__int128)k * p->step_imm;
            for (int j = 0; j < p->n_ops; j++) {                  // replay one iteration
                const JitGprLoopOp* o = &p->ops[j];
                __int128* vd = &cur[o->d];
                __int128 va = (o->a != JIT_GPR_BAD_IDX) ? cur[o->a] : 0;
                __int128 vb = (o->b != JIT_GPR_BAD_IDX) ? cur[o->b] : 0;
                switch ((Opcode)o->op) {
                    case OP_LOAD_NUM_IMM: case OP_LOAD_NUM: case OP_LOAD_CONST:
                        *vd = o->imm; break;
                    case OP_MOVE: *vd = va; break;
                    case OP_NEG:  *vd = -va; break;
                    case OP_ADD:  *vd = va + vb; break;
                    case OP_SUB:  *vd = va - vb; break;
                    case OP_ADD_IMM: *vd = va + o->imm; break;
                    case OP_SUB_IMM: *vd = va - o->imm; break;
                    case OP_INC: *vd = *vd + 1; break;
                    case OP_DEC: *vd = *vd - 1; break;
                    default: return false;
                }
            }
            for (int i = 0; i < n; i++) series[k][i] = cur[i];
        }

        __int128 limit = (__int128)1 << 53;                       // exact-representable bound
        for (int i = 0; i < n; i++) {                             // newton differences at k = 0
            __int128 d0 = series[0][i];
            __int128 d1 = series[1][i] - series[0][i];
            __int128 d2 = series[2][i] - 2 * series[1][i] + series[0][i];
            __int128 d3 = series[3][i] - 3 * series[2][i] + 3 * series[1][i] - series[0][i];
            __int128 d4 = series[4][i] - 4 * series[3][i] + 6 * series[2][i]
                        - 4 * series[1][i] + series[0][i];
            if (d4 != 0) return false;                            // not degree <= 3: reject
            __int128 ad[4] = { (d0 < 0) ? -d0 : d0, (d1 < 0) ? -d1 : d1,
                               (d2 < 0) ? -d2 : d2, (d3 < 0) ? -d3 : d3 };
            // bound = sum_j C(T, j) * |d_j| must stay <= 2^53; k <= T covers
            // every value the loop materializes (condition walkers included)
            __int128 bound = 0;
            for (int j = 0; j < 4; j++) {
                if (ad[j] == 0) continue;
                __int128 binom;                                   // C(T, j)
                if (j == 0)      binom = 1;
                else if (j == 1) binom = T;
                else if (j == 2) binom = ((__int128)T * (T - 1)) / 2;
                else {                                            // C(T,3): detect overflow first
                    __int128 c2 = ((__int128)T * (T - 1)) / 2;
                    if (c2 > (((__int128)1 << 120) / (T < 3 ? 1 : T - 2)))
                        return false;                             // binomial overflows: bound blows up
                    binom = c2 * (T < 3 ? 0 : T - 2) / 3;
                }
                if (binom > limit / ad[j]) return false;          // term alone exceeds the limit
                bound += binom * ad[j];                           // term <= limit: no overflow
                if (bound > limit) return false;
            }
        }
    }
    return true;
}

JitLoopResult jit_try_native_loop(JITContext* ctx, int pc, uint64_t* regs,
                                  int frame_size, int* exit_pc) {
    if (!ctx || !ctx->pc_to_loop) return JIT_LOOP_NOT_APPLICABLE;   // no jit, no loops
    if (pc < 0 || pc >= ctx->chunk->code_count) return JIT_LOOP_NOT_APPLICABLE;  // pc out of range
    int li = ctx->pc_to_loop[pc];
    if (li < 0) return JIT_LOOP_NOT_APPLICABLE;                     // pc is not a loop entry
    JitLoopInfo* info = &ctx->loops[li];
    if (!info->native_fn && !info->native_fn_neg &&
        !info->native_fn_slow && !info->native_fn_slow_neg &&
        !info->native_fn_vec)
        return JIT_LOOP_NOT_APPLICABLE;                              // emit failed entirely
    if (info->uses_globals && !ctx->vm) return JIT_LOOP_NOT_APPLICABLE;  // globals need the vm base pointer

    // counter-indexed writes grow the array themselves
    bool counter_write =
        info->kind == JIT_LOOP_NUMERIC_FOR &&
        info->table.written && info->table.indexed_by_counter;
    int table_slot = info->table.used ? info->table.slot : -1;

    // control slots for a numeric-for are handled by the loop's own entry test
    uint64_t control_mask = 0;
    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        if (info->for_var_reg  >= 0 && info->for_var_reg  < 64) control_mask |= 1ULL << info->for_var_reg;
        if (info->for_end_reg  >= 0 && info->for_end_reg  < 64) control_mask |= 1ULL << info->for_end_reg;
        if (info->for_step_reg >= 0 && info->for_step_reg < 64) control_mask |= 1ULL << info->for_step_reg;
    }

    bool fast_guard_ok = true;                                      // does every body live-in still pass?
    uint64_t m = info->live_in & ~control_mask;
    while (m) {                                                     // validate every body live-in slot
        int s = __builtin_ctzll(m);
        m &= m - 1;
        if (s >= 64) { fast_guard_ok = false; break; }              // slot beyond tracking range
        if (s >= frame_size) { fast_guard_ok = false; break; }      // slot beyond this frame
        if (counter_write && s == table_slot) continue;             // handled explicitly below
        if (!live_in_slot_ok(regs[s], info->live_in_kind[s], &info->table)) {
            jit_trace_guard_reject(pc, s, regs[s]);                 // trace only; slow path handles it
            fast_guard_ok = false;                                  // wrong type or table shape
            break;
        }
    }

    // hoisted computed-key guards: the fast variant truncated these invariant keys once in its prologue
    if (fast_guard_ok && info->n_hoisted_keys > 0) {
        for (int k = 0; k < info->n_hoisted_keys; k++) {
            int s = info->hoisted_key_slot[k];
            if (s < 0 || s >= frame_size) { fast_guard_ok = false; break; }
            Value v = regs[s];
            if (!IS_NUMBER(v)) { fast_guard_ok = false; break; }
            double d = AS_NUMBER(v);
            if (!(d >= 1.0 && d <= 2147483647.0) ||
                d != (double)(long long)d) {
                jit_trace_guard_reject(pc, s, v);                   // trace only; slow path handles it
                fast_guard_ok = false;
                break;
            }
        }
    }

    // resolve which native entry to call: numeric-for picks by runtime step sign
    void (*chosen_fn)(uint64_t*, uint64_t*) = info->native_fn;
    bool slow_selected = !fast_guard_ok;                            // fast guard failed → go slow

    // simd variant gets first refusal
    uint64_t* globals_early = ctx->vm ? (uint64_t*)((VM*)ctx->vm)->globals : NULL;
    // the simd variant handles any resume point itself
    static int vec_env_state = -1;
    if (vec_env_state < 0) {
        const char* vec_env = getenv("SINTER_VEC");
        vec_env_state = (vec_env && vec_env[0] == '0' && vec_env[1] == '\0') ? 0 : 1;
    }
    bool vec_on = vec_env_state != 0;
    bool vec_ok = info->native_fn_vec && fast_guard_ok &&
                  info->vec_bails <= info->vec_completes + 4 && vec_on;
    // the simd variant reads and writes array_part directly
    if (vec_ok) {
        for (int k = 0; k < info->vec_src_n; k++) {
            int ts = info->vec_src_tbl[k];
            if (ts < 0 || ts >= frame_size) continue;
            Value tv = regs[ts];
            if (IS_TABLE(tv) && AS_TABLE(tv)->hash_count != 0) {
                vec_ok = false;                              // hash part shadows keys
                break;
            }
        }
    }
    if (vec_ok && info->table.used && info->table.written &&
        info->for_end_reg >= 0 && info->for_end_reg < frame_size &&
        IS_NUMBER(regs[info->for_end_reg])) {
        // destination must already have room for every element
        int ts = info->table.slot;
        if (!info->vec_store_grows &&
            ts >= 0 && ts < frame_size && IS_TABLE(regs[ts])) {
            Table* t = AS_TABLE(regs[ts]);
            if (t->array_capacity < (int)AS_NUMBER(regs[info->for_end_reg]))
                vec_ok = false;               // would need growth: scalar jit grows
        }
    }
    if (vec_ok && info->native_fn_vec && fast_guard_ok &&
        info->vec_bails <= 2 * info->vec_entries + 4) {
        info->vec_entries++;
        double (*vec_fn)(uint64_t*, uint64_t*) = NULL;
        memcpy(&vec_fn, &info->native_fn_vec, sizeof(vec_fn));  // avoid cast ub
        double bail = vec_fn(regs, globals_early);
        if (jit_trace_enabled())
            fprintf(stderr, "[jit] vec pc=%d ret=%.1f\n", pc, bail);
        if (bail == 0.0) {                                     // completed natively
            info->vec_completes++;
            *exit_pc = info->exit_pc;
            switch (info->kind) {
                case JIT_LOOP_NUMERIC_FOR: return JIT_LOOP_RAN_FOR_NEXT;
                case JIT_LOOP_TABLE_ITER:  return JIT_LOOP_RAN_TABLE_ITER;
                default:                    return JIT_LOOP_RAN_NORMAL;
            }
        }
        info->vec_bails++;                                     // gate or guard failed
        // the variant may have committed chunks and stored the resume point into regs[var]
        if (ctx->vm && info->kind == JIT_LOOP_NUMERIC_FOR &&
            info->for_var_reg >= 0 && info->for_var_reg < frame_size &&
            IS_NUMBER(regs[info->for_var_reg])) {
            VM* vm = (VM*)ctx->vm;
            double rv = AS_NUMBER(regs[info->for_var_reg]);
            if (vm->iterator_depth >= 0) {
                vm->iterator_stack[vm->iterator_depth].index = rv;
                // the end temp may be a reused register the loop body has since overwritten
                if (info->for_end_reg >= 0 && info->for_end_reg < frame_size &&
                    IS_NUMBER(regs[info->for_end_reg]))
                    vm->iterator_stack[vm->iterator_depth].end =
                        AS_NUMBER(regs[info->for_end_reg]);
                vm->iterator_stack[vm->iterator_depth].step =
                    (double)info->for_step_value;
            }
        }
        // fall through to the scalar entries below
    }

    if (info->kind == JIT_LOOP_NUMERIC_FOR) {
        if (info->for_var_reg < 0 || info->for_end_reg < 0 || info->for_step_reg < 0 ||
            info->for_var_reg >= frame_size ||
            info->for_end_reg >= frame_size ||
            info->for_step_reg >= frame_size) {
            return JIT_LOOP_NOT_APPLICABLE;
        }
        // fast path: all three control slots must be numbers
        bool fast_control_ok =
            numeric_control_slot_ok(info, regs, frame_size, info->for_var_reg) &&
            numeric_control_slot_ok(info, regs, frame_size, info->for_end_reg) &&
            numeric_control_slot_ok(info, regs, frame_size, info->for_step_reg);
        if (!fast_control_ok) slow_selected = true;                 // slow variant will exit

        Value vs = regs[info->for_step_reg];
        // step sign is needed to pick the right variant even for the slow path
        int step_sign = 0;
        if (fast_control_ok) {
            double step = AS_NUMBER(vs);
            if (step == 0.0) return JIT_LOOP_NOT_APPLICABLE;        // interpreter exits immediately
            step_sign = (step > 0) ? +1 : -1;
        } else {
            step_sign = (info->step_sign != 0) ? info->step_sign : +1;  // slow path re-checks
        }

        if (slow_selected) {
            chosen_fn = (step_sign > 0) ? info->native_fn_slow : info->native_fn_slow_neg;
        } else {
            chosen_fn = (step_sign > 0) ? info->native_fn : info->native_fn_neg;
        }
        if (!chosen_fn) return JIT_LOOP_NOT_APPLICABLE;             // variant not emitted

        // the fast-path table store to info->table.slot's array_part is unconditionally emitted in BOTH variants
        if (info->table.indexed_by_counter) {
            bool controls_numeric =
                info->for_var_reg  >= 0 && info->for_var_reg  < frame_size &&
                info->for_end_reg  >= 0 && info->for_end_reg  < frame_size &&
                info->for_step_reg >= 0 && info->for_step_reg < frame_size &&
                IS_NUMBER(regs[info->for_var_reg]) &&
                IS_NUMBER(regs[info->for_end_reg]) &&
                IS_NUMBER(regs[info->for_step_reg]);
            if (controls_numeric) {
                Value vv = regs[info->for_var_reg];                 // counter value (start)
                Value ve = regs[info->for_end_reg];                 // bound value (end)
                Value vs = regs[info->for_step_reg];                // step value
                double step = AS_NUMBER(vs);
                if (step <= 0) return JIT_LOOP_NOT_APPLICABLE;      // array keys grow upward only
                // the counter-keyed fast paths truncate the live counter per access (cvttssd2si)
                if (step > 2147483647.0 ||
                    step != (double)(long long)step)
                    return JIT_LOOP_NOT_APPLICABLE;
                double start = AS_NUMBER(vv);
                double end   = AS_NUMBER(ve);
                if (start != (double)(long long)start) return JIT_LOOP_NOT_APPLICABLE;
                if (end   != (double)(long long)end)   return JIT_LOOP_NOT_APPLICABLE;
                if (start < 1) return JIT_LOOP_NOT_APPLICABLE;
                if (start > end) return JIT_LOOP_NOT_APPLICABLE;    // zero-iteration loop
                if (end > 2147483647.0) return JIT_LOOP_NOT_APPLICABLE;

                if (info->table.slot < 0 || info->table.slot >= frame_size)
                    return JIT_LOOP_NOT_APPLICABLE;
                Value tv = regs[info->table.slot];
                if (!IS_TABLE(tv)) return JIT_LOOP_NOT_APPLICABLE;
                Table* t = AS_TABLE(tv);

                if (info->table.written) {
                    if (!counter_write_prepare(t, (int)end)) return JIT_LOOP_NOT_APPLICABLE;
                } else {
                    if (t->array_part == NULL) return JIT_LOOP_NOT_APPLICABLE;
                    if (end > (double)t->array_count) return JIT_LOOP_NOT_APPLICABLE;
                }
            }
        }
    }

    if (slow_selected && info->kind != JIT_LOOP_NUMERIC_FOR)
        return JIT_LOOP_NOT_APPLICABLE;                              // no slow variant for this kind

    if (info->kind == JIT_LOOP_TABLE_ITER) {
        if (info->table.slot < 0 || info->table.slot >= frame_size)
            return JIT_LOOP_NOT_APPLICABLE;
        Value tv = regs[info->table.slot];
        if (!IS_TABLE(tv)) return JIT_LOOP_NOT_APPLICABLE;
        Table* t = AS_TABLE(tv);
        if (t->array_count <= 0) return JIT_LOOP_NOT_APPLICABLE;    // nothing to iterate
    }

    jit_trace_first_entry(info, pc, regs, counter_write);           // one line per loop per run

    if (info->kind == JIT_LOOP_NUMERIC_FOR && ctx->vm) {            // reseed counter from interpreter
        VM* v = (VM*)ctx->vm;
        if (v->iterator_depth >= 0 && info->for_var_reg >= 0) {
            double idx = v->iterator_stack[v->iterator_depth].index;
            regs[info->for_var_reg] = MAKE_NUMBER(idx);             // interpreter is source of truth
        }
    }

    // gpr integer variant: tried after simd declined and before the scalar double entries
    if (info->native_fn_gpr || info->native_fn_gpr_neg) {
        static int gpr_env_state = -1;                          // lazy env lookup, once per process
        if (gpr_env_state < 0) {
            const char* gpr_env = getenv("SINTER_GPR");
            gpr_env_state = (gpr_env && gpr_env[0] == '0' && gpr_env[1] == '\0') ? 0 : 1;
        }
        int gpr_sign = 1;
        if (gpr_env_state && jit_gpr_loop_gate(info, regs, frame_size, &gpr_sign)) {
            void* gfn = (info->kind == JIT_LOOP_NUMERIC_FOR)
                      ? ((gpr_sign > 0) ? (void*)info->native_fn_gpr
                                        : (void*)info->native_fn_gpr_neg)
                      : (void*)info->native_fn_gpr;
            if (gfn) {
                chosen_fn = (void (*)(uint64_t*, uint64_t*))gfn;
                if (jit_trace_enabled())
                    fprintf(stderr, "[jit] gpr pc=%d kind=%s integer gate passed (sign=%+d)\n",
                            pc, jit_trace_loop_kind(info->kind), gpr_sign);
            }
        }
    }

    uint64_t* globals_base = ctx->vm ? (uint64_t*)((VM*)ctx->vm)->globals : NULL;  // vm globals array
    chosen_fn(regs, globals_base);                                  // run the compiled loop
    *exit_pc = info->exit_pc;

    // the native loop wrote directly into array_part and never touched
    // array_count; sync it so later interpreter / JIT reads see the entries
    if (counter_write && table_slot >= 0) {
        Value tv = regs[table_slot];
        if (IS_TABLE(tv)) {
            Table* t = AS_TABLE(tv);
            if (t->array_part) {
                int last = (int)AS_NUMBER(regs[info->for_var_reg]);
                if (last > t->array_count) t->array_count = last;
            }
        }
    }

    switch (info->kind) {
        case JIT_LOOP_NUMERIC_FOR: return JIT_LOOP_RAN_FOR_NEXT;    // vm pops iterator frame
        case JIT_LOOP_TABLE_ITER:  return JIT_LOOP_RAN_TABLE_ITER;  // vm pops table iterator frame
        default:                    return JIT_LOOP_RAN_NORMAL;     // plain conditional loop
    }
}

// returns true when pc is a registered native-loop entry with compiled code
bool jit_loop_at(JITContext* ctx, int pc) {
    if (!ctx || !ctx->pc_to_loop) return false;                   // no loops compiled
    if (pc < 0 || pc >= ctx->chunk->code_count) return false;     // out of range
    int li = ctx->pc_to_loop[pc];
    if (li < 0) return false;                                     // pc is not a loop entry
    JitLoopInfo* info = &ctx->loops[li];
    return info->native_fn != NULL || info->native_fn_neg != NULL ||  // has native code
           info->native_fn_vec != NULL ||                             // simd-only loop counts
           info->native_fn_gpr != NULL || info->native_fn_gpr_neg != NULL;  // gpr-only loops count
}