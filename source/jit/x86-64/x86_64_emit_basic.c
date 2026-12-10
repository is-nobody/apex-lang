// source/jit/x86-64/x86_64_emit_basic.c
// Standard (basic) opcode emitters for the x86-64 JIT backend
// https://github.com/is-nobody/apex-lang
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>

// argument registers for the first four integer parameters
#if defined(_WIN32) || defined(_WIN64)
#define BARG0 X86_RCX
#define BARG1 X86_RDX
#define BARG2 X86_R8
#define BARG3 X86_R9
#else
#define BARG0 X86_RDI
#define BARG1 X86_RSI
#define BARG2 X86_RDX
#define BARG3 X86_RCX
#endif

// emits call [rip+pool] for a helper address, or the movabs fallback
static void emit_call_helper(X86FuncEmitState* st, uint64_t fn) {
    x86_pool_call_fn(st->cb, st->ctx, fn);                          // call [rip+disp32]
}

// loads ctx->vm into dst: hoisted frame slot when present, else pool double load
static void emit_load_vm(X86FuncEmitState* st, int dst) {
    if (st->vm_slot >= 0)                                           // vm cached in the frame?
        x86_emit_load_r64_rbp(st->cb, dst, x86_slot_disp(st->vm_slot)); // mov dst, [rbp+slot]
    else
        x86_pool_load_vm(st->cb, st->ctx, dst);                     // mov dst,[rip+pool]; mov dst,[dst]
}

// emits lea dst, [rbp + disp]
static void emit_lea_frame(CodeBuf* cb, int dst, int slot) {
    x86_emit_lea_r64_base(cb, dst, X86_RBP, x86_slot_disp(slot));  // dst = &frame[slot]
}

// emits cmp byte [vm->running], 0 + jcc; returns the rel32 placeholder offset
static size_t emit_running_check_branch(X86FuncEmitState* st, uint8_t jcc) {
    emit_load_vm(st, X86_RAX);                                      // rax = vm
    emit_u8(st->cb, 0x80); emit_u8(st->cb, 0xB8);                   // cmp byte [rax+disp32], ib
    emit_i32(st->cb, (int32_t)offsetof(VM, running));               // offset of the running flag
    emit_u8(st->cb, 0x00);                                          // compare against zero
    emit_u8(st->cb, 0x0F); emit_u8(st->cb, jcc);                    // jcc rel32
    size_t at = st->cb->len;                                        // placeholder offset
    emit_i32(st->cb, 0);                                            // patched by the caller
    return at;
}

// function tier: records a bail-out to the shared cleanup epilogue
static void func_emit_running_check(X86FuncEmitState* st) {
    size_t at = emit_running_check_branch(st, 0x84);                // je cleanup (running == 0)
    if (st->n_bail_fixups >= st->range_size)                        // one per pc is the hard bound
        JIT_FATAL("bail fixup overflow in function %d", st->func_idx);
    st->bail_fixup_at[st->n_bail_fixups++] = at;                    // patch once cleanup is emitted
}

// loop tier: records a bail-out to the loop's exit stub
static void loop_emit_running_check(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_pool_load_vm(cb, st->ctx, X86_RAX);                         // rax = ctx->vm (pool double load)
    emit_u8(cb, 0x80); emit_u8(cb, 0xB8);                           // cmp byte [rax+disp32], ib
    emit_i32(cb, (int32_t)offsetof(VM, running));                   // offset of the running flag
    emit_u8(cb, 0x00);                                              // compare against zero
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                           // je rel32
    size_t at = cb->len;                                            // placeholder offset
    emit_i32(cb, 0);                                                // patched by the caller
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));   // restore frame_reg
    if (st->info->n_bail_patches >= st->ctx->chunk->code_count)     // one per pc is the hard bound
        JIT_FATAL("bail fixup overflow in loop at pc=%d", st->pc);
    st->info->bail_patch_at[st->info->n_bail_patches++] = at;       // patch once the exit is known
}

// function tier: emits a table read helper call with dst pointer in arg0
static void func_emit_table_get(X86FuncEmitState* st, uint64_t fn,
                                int n_args, int tbl_slot, int key_slot) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                // spill before the call
    emit_lea_frame(cb, BARG0, st->d);                              // arg0 = &frame[d]
    if (tbl_slot >= 0)                                             // table value argument
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(tbl_slot)); // arg1 = frame[tbl]
    if (n_args >= 3 && key_slot >= 0)                              // key value argument
        x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(key_slot)); // arg2 = frame[key]
    emit_call_helper(st, fn);
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
}

// function tier: emits a table write helper call with the vm in arg0
static void func_emit_table_set(X86FuncEmitState* st, uint64_t fn,
                                int tbl_slot, int key_slot, int val_slot,
                                bool check_running) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                // spill before the call
    emit_load_vm(st, BARG0);                                       // arg0 = vm
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(tbl_slot));     // arg1 = frame[tbl]
    if (key_slot >= 0)                                             // key value argument
        x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(key_slot)); // arg2 = frame[key]
    if (val_slot >= 0)                                             // value argument
        x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(val_slot)); // arg3 = frame[val]
    emit_call_helper(st, fn);
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    if (check_running) func_emit_running_check(st);                // error path stops the vm
}

// basic tier: inline the numeric FOR_NEXT / FOR_NEXT_LOOP test instead of a helper call
static void func_emit_for_next_inline(X86FuncEmitState* st, int var_slot,
                                      int target_pc, bool jump_on_true) {
    CodeBuf* cb = st->cb;
    _Static_assert(sizeof(ForIter) == 24, "stride below matches ForIter");
    x86_cache_flush(st->cache, cb);                                // xmm0-2 clobbered below
    emit_load_vm(st, X86_RAX);                                     // rax = vm
    emit_u8(cb, 0x48); emit_u8(cb, 0x63); emit_u8(cb, 0x88);       // movsxd rcx, [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));           // rcx = depth
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                           (int32_t)offsetof(VM, iterator_stack)); // rdx = stack base
    emit_u8(cb, 0x48); emit_u8(cb, 0x6B); emit_u8(cb, 0xC9);       // imul rcx, rcx, 24
    emit_u8(cb, 24);                                               // sizeof(ForIter)
    emit_u8(cb, 0x48); emit_u8(cb, 0x01); emit_u8(cb, 0xCA);       // add rdx, rcx -> frame
    x86_emit_movsd_load_base(cb, X86_RDX, 0, (int32_t)offsetof(ForIter, index));  // xmm0 = c
    x86_emit_movsd_load_base(cb, X86_RDX, 1, (int32_t)offsetof(ForIter, end));    // xmm1 = e
    x86_emit_movsd_load_base(cb, X86_RDX, 2, (int32_t)offsetof(ForIter, step));   // xmm2 = s
    x86_emit_sse66_rr(cb, 0x57, 3, 3);                             // xorpd xmm3, xmm3 (0.0)

    // pending internal rel32 patch sites
    size_t jp_step_nan, ja_pos, jb_neg, jmp_zero;
    size_t jp_pos_nan, jbe_body, jmp_pos_miss;
    size_t jp_neg_nan, jae_body, jmp_neg_miss;
    size_t jmp_done = 0;                                           // 0: no .done jump emitted

    x86_emit_ucomisd_rr(cb, 2, 3);                                 // compare s against 0.0
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                          // jp .exit (NaN step)
    jp_step_nan = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x87);                          // ja .pos (s > 0)
    ja_pos = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x82);                          // jb .neg (s < 0)
    jb_neg = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0xE9);                                             // s == 0: jmp .exit
    jmp_zero = cb->len; emit_i32(cb, 0);

    size_t at_pos = cb->len;                                       // .pos: continue iff c <= e
    x86_emit_ucomisd_rr(cb, 0, 1);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                          // jp .exit (NaN bound)
    jp_pos_nan = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                          // jbe .body
    jbe_body = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0xE9);                                             // else jmp .exit
    jmp_pos_miss = cb->len; emit_i32(cb, 0);

    size_t at_neg = cb->len;                                       // .neg: continue iff c >= e
    x86_emit_ucomisd_rr(cb, 0, 1);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8A);                          // jp .exit (NaN bound)
    jp_neg_nan = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x83);                          // jae .body
    jae_body = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0xE9);                                             // else jmp .exit
    jmp_neg_miss = cb->len; emit_i32(cb, 0);

    size_t at_body = cb->len;                                      // .body: run one iteration
    x86_emit_movsd_store(cb, 0, x86_slot_disp(var_slot));          // frame[var] = c
    x86_emit_sse_arith_rr(cb, 0x58, 0, 2);                        // addsd xmm0, xmm2 (c + s)
    x86_emit_movsd_store_base(cb, X86_RDX, 0,
                              (int32_t)offsetof(ForIter, index));  // iter->index = c + s
    if (jump_on_true) {                                            // FOR_NEXT_LOOP: back to body
        emit_u8(cb, 0xE9);                                         // jmp target
        x86_func_jump_fixup(st, cb->len, target_pc);
        emit_i32(cb, 0);
    } else {                                                       // FOR_NEXT: fall into body;
        emit_u8(cb, 0xE9);                                         // skip the exit block
        jmp_done = cb->len; emit_i32(cb, 0);                       // jmp .done
    }

    size_t at_exit = cb->len;                                      // .exit: pop the frame
    emit_u8(cb, 0xFF); emit_u8(cb, 0x88);                           // dec dword [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));
    if (!jump_on_true) {                                           // FOR_NEXT: leave the loop
        emit_u8(cb, 0xE9);                                          // jmp target
        x86_func_jump_fixup(st, cb->len, target_pc);
        emit_i32(cb, 0);
    }

    // patch every internal rel32 against its label
    int32_t rel;
    rel = (int32_t)at_exit - (int32_t)(jp_step_nan + 4);
    memcpy(cb->buf + jp_step_nan, &rel, 4);                        // jp -> .exit (NaN step)
    rel = (int32_t)at_pos - (int32_t)(ja_pos + 4);
    memcpy(cb->buf + ja_pos, &rel, 4);                             // ja -> .pos
    rel = (int32_t)at_neg - (int32_t)(jb_neg + 4);
    memcpy(cb->buf + jb_neg, &rel, 4);                             // jb -> .neg
    rel = (int32_t)at_exit - (int32_t)(jmp_zero + 4);
    memcpy(cb->buf + jmp_zero, &rel, 4);                           // s==0 -> .exit
    rel = (int32_t)at_exit - (int32_t)(jp_pos_nan + 4);
    memcpy(cb->buf + jp_pos_nan, &rel, 4);                         // jp -> .exit (pos NaN)
    rel = (int32_t)at_body - (int32_t)(jbe_body + 4);
    memcpy(cb->buf + jbe_body, &rel, 4);                           // jbe -> .body
    rel = (int32_t)at_exit - (int32_t)(jmp_pos_miss + 4);
    memcpy(cb->buf + jmp_pos_miss, &rel, 4);                       // pos miss -> .exit
    rel = (int32_t)at_exit - (int32_t)(jp_neg_nan + 4);
    memcpy(cb->buf + jp_neg_nan, &rel, 4);                         // jp -> .exit (neg NaN)
    rel = (int32_t)at_body - (int32_t)(jae_body + 4);
    memcpy(cb->buf + jae_body, &rel, 4);                           // jae -> .body
    rel = (int32_t)at_exit - (int32_t)(jmp_neg_miss + 4);
    memcpy(cb->buf + jmp_neg_miss, &rel, 4);                       // neg miss -> .exit
    if (jmp_done != 0) {                                           // fall-through variant only
        rel = (int32_t)cb->len - (int32_t)(jmp_done + 4);
        memcpy(cb->buf + jmp_done, &rel, 4);                       // .done lands here
    }
    st->did_flush = true;                                          // cache was flushed
}

// function tier: emits FOR_NEXT / FOR_NEXT_LOOP / TABLE_ITER_NEXT as a helper call
static void func_emit_iter_branch(X86FuncEmitState* st, uint64_t fn,
                                  int var_slot, int target_pc, bool jump_on_true) {
    // numeric variants: inline the frame test, no helper call
    if (st->op == OP_FOR_NEXT || st->op == OP_FOR_NEXT_LOOP) {
        func_emit_for_next_inline(st, var_slot, target_pc, jump_on_true);
        return;
    }
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                // spill before the call
    emit_load_vm(st, BARG0);                                       // arg0 = vm
    emit_lea_frame(cb, BARG1, var_slot);                           // arg1 = &frame[var]
    emit_call_helper(st, fn);                                      // al = continue?
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    emit_u8(cb, 0x84); emit_u8(cb, 0xC0);                          // test al, al
    emit_u8(cb, 0x0F); emit_u8(cb, jump_on_true ? 0x85 : 0x84);    // jnz / jz rel32
    x86_func_jump_fixup(st, cb->len, target_pc);                   // resolve against the label
    emit_i32(cb, 0);                                               // rel32 placeholder
    st->did_flush = true;                                          // helper cleared the cache
}

// basic tier: releases the value currently held by the destination slot
void x86_func_emit_pre_decref(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    if (st->d < 0 || st->d >= JIT_MAX_SLOTS) return;               // no dest slot
    x86_cache_flush(st->cache, cb);                                // spill dirty slots
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));      // rax = old value
    x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);  // r11 = tag mask [rip+pool]
    x86_emit_and_r64(cb, X86_RAX, X86_R11);                         // rax = old & mask
    x86_emit_cmp_r64(cb, X86_RAX, X86_R11);                         // (old & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                          // jne skip (untagged)
    size_t skip_patch = cb->len;                                   // skip jump placeholder
    emit_i32(cb, 0);
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->d));      // arg0 = old value (rare path
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // reloads what the test
    x86_cache_clear(st->cache);                                    // xmm regs clobbered
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                    // patch skip jump
}

// basic tier: true when a call must go through the checked args-stack path
bool x86_func_call_needs_check(X86FuncEmitState* st) {
    JITContext* ctx = st->ctx;                                     // jit context with tiers
    int target = st->a;                                            // callee function index
    if (target < 0 || target >= ctx->func_count) return true;      // unknown callee: stay safe
    if (ctx->strict_pure[target]) return true;                     // strict: runtime arg check
    return !(ctx->pure[target] || ctx->basic[target]);             // interpreted: coroutine path
}

// basic tier: emits a call through the interpreter's checked path
void x86_func_emit_call_checked(X86FuncEmitState* st, int argc) {
    CodeBuf* cb = st->cb;                                          // destination code buffer
    x86_cache_flush(st->cache, cb);                                // spill before the calls
    if (argc >= 2) {                                               // batch: one call pushes every arg
        emit_load_vm(st, BARG0);                                   // arg0 = vm, loaded once
        x86_emit_lea_r64_base(cb, BARG1, X86_RBP, x86_slot_disp(st->b));  // arg1 = &frame[b]
        x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)argc); // arg2 = arg count
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_push_args_base);
    } else if (argc == 1) {                                        // single arg: value push
        emit_load_vm(st, BARG0);                          // arg0 = vm
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->b)); // arg1 = frame[b]
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_push_arg_base);
    }
    emit_load_vm(st, BARG0);                              // arg0 = vm
    emit_lea_frame(cb, BARG1, st->d);                              // arg1 = &frame[d]
    x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);   // arg2 = func idx
    x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)argc);    // arg3 = arg count
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_call);       // checked dispatch + boxing
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    func_emit_running_check(st);                                   // callee errors stop the vm
    st->did_flush = true;                                          // helpers cleared the cache
}

// basic tier: emits "reg = value; and reg, r11; cmp reg, r11; jcc"
static size_t emit_tagged_test_r11(X86FuncEmitState* st, int reg,
                                   bool from_memory, int32_t disp, uint8_t jcc) {
    CodeBuf* cb = st->cb;
    if (from_memory) x86_emit_load_r64_rbp(cb, reg, disp);           // reg = frame[disp]
    else             x86_emit_mov_r64_r64(cb, reg, X86_RAX);          // reg = rax
    x86_emit_and_r64(cb, reg, X86_R11);                              // reg &= mask
    x86_emit_cmp_r64(cb, reg, X86_R11);                               // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                              // jcc rel32
    size_t at = cb->len;
    emit_i32(cb, 0);
    return at;
}

// basic tier: inline fast path for OP_TABLE_GET_INT
static void func_emit_table_get_int_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int64_t disp = ((int64_t)st->b - 1) * 8;                         // byte offset of the array slot
    size_t cold1, cold2, cold3, cold4 = 0;                           // rel32 patch sites

    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a));        // rax = table value
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // mov rcx, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9);          // shr rcx, 48 (tag field)
    emit_u8(cb, 48);
    emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_i32(cb, 0x7FFC);      // cmp ecx, table tag
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne cold (not a table)
    cold1 = cb->len; emit_i32(cb, 0);
    x86_emit_clear_high16_rax(cb);                                   // rax = table pointer
    x86_emit_load_r32_base(cb, X86_RDX, X86_RAX,
                           (int32_t)offsetof(Table, array_count));  // edx = array_count
    emit_u8(cb, 0x81); emit_u8(cb, 0xFA); emit_i32(cb, st->b - 1);   // cmp edx, idx-1
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (out of range)
    cold2 = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r64_base(cb, X86_RAX, X86_RDX, (int32_t)disp);     // rax = t[idx]
    x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);   // r11 = tag mask
    cold3 = emit_tagged_test_r11(st, X86_RCX, false, 0, 0x84);       // new tagged -> cold
    if (!x86_slot_proved_nonref(st, st->d))                          // old dst may be tagged
        cold4 = emit_tagged_test_r11(st, X86_RCX, true, x86_slot_disp(st->d), 0x84);
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // frame[d] = plain value
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_lea_frame(cb, BARG0, st->d);                                // arg0 = &frame[d]
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a));          // arg1 = table
    x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->b);     // arg2 = index
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_get_int);

    int32_t rel = (int32_t)cold - (int32_t)(cold1 + 4);              // patch every cold entry
    memcpy(cb->buf + cold1, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold2 + 4);
    memcpy(cb->buf + cold2, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold3 + 4);
    memcpy(cb->buf + cold3, &rel, 4);
    if (cold4) {
        rel = (int32_t)cold - (int32_t)(cold4 + 4);
        memcpy(cb->buf + cold4, &rel, 4);
    }
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}

// basic tier: inline fast path for OP_TABLE_SET_INT
static void func_emit_table_set_int_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int64_t disp = ((int64_t)st->a - 1) * 8;                         // byte offset of the array slot
    size_t cold1, cold2, cold3, cold4;                               // rel32 patch sites

    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));        // rax = table value
    emit_u8(cb, 0x48); emit_u8(cb, 0x89); emit_u8(cb, 0xC1);         // mov rcx, rax
    emit_u8(cb, 0x48); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9);          // shr rcx, 48 (tag field)
    emit_u8(cb, 48);
    emit_u8(cb, 0x81); emit_u8(cb, 0xF9); emit_i32(cb, 0x7FFC);      // cmp ecx, table tag
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne cold (not a table)
    cold1 = cb->len; emit_i32(cb, 0);
    x86_emit_clear_high16_rax(cb);                                   // rax = table pointer
    x86_emit_load_r32_base(cb, X86_R8, X86_RAX,
                           (int32_t)offsetof(Table, array_capacity)); // r8d = array_capacity
    emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF8);         // cmp r8d, idx-1
    emit_i32(cb, st->a - 1);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (needs growth)
    cold2 = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r64_base(cb, X86_RCX, X86_RDX, (int32_t)disp);     // rcx = old t[idx]
    x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->b));       // r10 = new value (volatile
                                                                     // on both abis, unlike rsi)
    x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);   // r11 = tag mask
    emit_u8(cb, 0x49); emit_u8(cb, 0x89); emit_u8(cb, 0xC9);         // mov r9, rcx
    emit_u8(cb, 0x4D); emit_u8(cb, 0x21); emit_u8(cb, 0xD9);         // and r9, r11
    x86_emit_cmp_r64(cb, X86_R9, X86_R11);                            // old value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                             // je cold (must decref)
    cold3 = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x4D); emit_u8(cb, 0x89); emit_u8(cb, 0xD1);         // mov r9, r10
    emit_u8(cb, 0x4D); emit_u8(cb, 0x21); emit_u8(cb, 0xD9);         // and r9, r11
    x86_emit_cmp_r64(cb, X86_R9, X86_R11);                            // new value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                             // je cold (must incref)
    cold4 = cb->len; emit_i32(cb, 0);
    x86_emit_store_r64_base(cb, X86_RDX, X86_R10, (int32_t)disp);    // t[idx] = new value
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                           (int32_t)offsetof(Table, array_count));  // r9d = array_count
    emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);         // cmp r9d, idx
    emit_i32(cb, st->a);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8D);                            // jge skip_count
    size_t skip_count = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0xC7); emit_u8(cb, 0x88);                            // mov dword [rax+off], idx
    emit_i32(cb, (int32_t)offsetof(Table, array_count));
    emit_i32(cb, st->a);
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_count + 4); // .skip_count:
    memcpy(cb->buf + skip_count, &skip_rel, 4);
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_load_vm(st, BARG0);                                         // arg0 = vm
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));          // arg1 = table
    x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);     // arg2 = index
    x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b));           // arg3 = value
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_int);
    func_emit_running_check(st);                                     // error path stops the vm

    int32_t rel = (int32_t)cold - (int32_t)(cold1 + 4);              // patch every cold entry
    memcpy(cb->buf + cold1, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold2 + 4);
    memcpy(cb->buf + cold2, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold3 + 4);
    memcpy(cb->buf + cold3, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold4 + 4);
    memcpy(cb->buf + cold4, &rel, 4);
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}

// function body dispatch for the standard (basic) opcode tier
void x86_func_emit_basic(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                          // destination code buffer

    switch (st->op) {
        case OP_MOVE: {                                            // refcount-aware copy
            x86_cache_flush(st->cache, cb);                        // spill before the call
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = frame[a]
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_move);
            x86_cache_clear(st->cache);                            // callee clobbered all xmm
            break;
        }
        case OP_CONCAT: {                                          // string concatenation
            x86_cache_flush(st->cache, cb);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            emit_lea_frame(cb, BARG1, st->a);                      // arg1 = &frame[a]
            emit_lea_frame(cb, BARG2, st->b);                      // arg2 = &frame[b]
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_concat);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_NEW_TABLE: {                                        // fresh empty table
            x86_cache_flush(st->cache, cb);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_new_table);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_LOAD_TABLE: {                                       // table literal
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = const idx
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_load_table);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_GET: {                                        // generic keyed read
            func_emit_table_get(st, (uint64_t)(uintptr_t)&jit_op_table_get,
                                3, st->a, st->b);
            break;
        }
        case OP_TABLE_GET_INT: {                                    // fixed index read
            x86_cache_flush(st->cache, cb);
            if (st->b >= 1 && ((int64_t)st->b - 1) * 8 <= INT32_MAX)
                func_emit_table_get_int_inline(st);                 // inline array-part fast path
            else {
                emit_lea_frame(cb, BARG0, st->d);                   // arg0 = &frame[d]
                x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = table
                x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->b);  // arg2 = index
                emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_get_int);
            }
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_GET_NUM: {                                    // numeric-key read
            func_emit_table_get(st, (uint64_t)(uintptr_t)&jit_op_table_get_num,
                                3, st->a, st->b);
            break;
        }
        case OP_TABLE_GET_CONST: {                                  // interned key read
            x86_cache_flush(st->cache, cb);
            StringObject* key = (StringObject*)st->chunk->constants[st->b].cached_str;
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = table
            x86_emit_movabs_r64(cb, BARG2, (uint64_t)(uintptr_t)key);  // arg2 = interned key
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_get_const);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_GET_KEY_STR: {                                // fused prefix read
            x86_cache_flush(st->cache, cb);
            int prefix_idx = (int)((uint32_t)st->b >> 16);         // packed prefix index
            int num_reg    = st->b & 0xFFFF;                       // packed number register
            StringObject* prefix =
                (StringObject*)st->chunk->constants[prefix_idx].cached_str;
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = table
            x86_emit_movabs_r64(cb, BARG2, (uint64_t)(uintptr_t)prefix);  // arg2 = prefix
            x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(num_reg)); // arg3 = num bits
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_get_key_str);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_SET: {                                        // generic keyed write
            func_emit_table_set(st, (uint64_t)(uintptr_t)&jit_op_table_set,
                                st->d, st->a, st->b, true);
            break;
        }
        case OP_TABLE_SET_INT: {                                    // fixed index write
            CodeBuf* cb2 = st->cb;
            x86_cache_flush(st->cache, cb2);
            if (st->a >= 1 && ((int64_t)st->a - 1) * 8 <= INT32_MAX) {
                func_emit_table_set_int_inline(st);                 // inline array-part fast path
            } else {
                emit_load_vm(st, BARG0);                     // arg0 = vm
                x86_emit_load_r64_rbp(cb2, BARG1, x86_slot_disp(st->d)); // arg1 = table
                x86_emit_mov_r64_imm32(cb2, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = index
                x86_emit_load_r64_rbp(cb2, BARG3, x86_slot_disp(st->b)); // arg3 = value
                emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_int);
                func_emit_running_check(st);                           // error path stops the vm
            }
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_SET_NUM: {                                    // numeric-key write
            func_emit_table_set(st, (uint64_t)(uintptr_t)&jit_op_table_set_num,
                                st->d, st->a, st->b, true);
            break;
        }
        case OP_TABLE_SET_CONST: {                                  // interned key write
            x86_cache_flush(st->cache, cb);
            StringObject* key = (StringObject*)st->chunk->constants[st->a].cached_str;
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            x86_emit_movabs_r64(cb, BARG2, (uint64_t)(uintptr_t)key);  // arg2 = interned key
            x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b)); // arg3 = value
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_const);
            x86_cache_clear(st->cache);
            func_emit_running_check(st);                           // error path stops the vm
            break;
        }
        case OP_TABLE_SET_KEY_STR: {                                // fused prefix write
            x86_cache_flush(st->cache, cb);
            int prefix_idx = (int)((uint32_t)st->b >> 16);         // packed prefix index
            int num_reg    = st->b & 0xFFFF;                       // packed number register
            StringObject* prefix =
                (StringObject*)st->chunk->constants[prefix_idx].cached_str;
            int pair_slot = st->pair_slot;                          // scratch [num, val] pair
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(num_reg)); // rax = num bits
            x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(pair_slot + 1));   // pair[0] = num (base)
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a)); // rax = value bits
            x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(pair_slot));       // pair[1] = val (base+8)
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            x86_emit_movabs_r64(cb, BARG2, (uint64_t)(uintptr_t)prefix);  // arg2 = prefix
            emit_lea_frame(cb, BARG3, pair_slot + 1);              // arg3 = &pair[0]
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_key_str);
            x86_cache_clear(st->cache);
            func_emit_running_check(st);                           // error path stops the vm
            break;
        }
        case OP_TABLE_APPEND: {                                     // positional append
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a)); // arg2 = value
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_append);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_LOAD_GLOBAL: {                                      // global read
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = global idx
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_load_global);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_STORE_GLOBAL: {                                     // global write
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = value
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = global idx
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_store_global);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_FOR_INIT: {                                         // push iterator frame
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = start
            x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a)); // arg2 = end
            x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b)); // arg3 = step
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_for_init);
            x86_cache_clear(st->cache);
            func_emit_running_check(st);                           // overflow stops the vm
            break;
        }
        case OP_FOR_NEXT: {                                         // advance, exit on end
            func_emit_iter_branch(st, (uint64_t)(uintptr_t)&jit_op_for_next,
                                  st->d, st->a, false);            // jz -> exit target
            break;
        }
        case OP_FOR_NEXT_LOOP: {                                    // inverted back edge
            func_emit_iter_branch(st, (uint64_t)(uintptr_t)&jit_op_for_next_loop,
                                  st->d, st->a, true);             // jnz -> body target
            break;
        }
        case OP_POP_ITER: {                                         // pop numeric iterator
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_pop_iter);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_ITER_INIT: {                                  // push table iterator
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_iter_init);
            x86_cache_clear(st->cache);
            func_emit_running_check(st);                           // overflow stops the vm
            break;
        }
        case OP_TABLE_ITER_NEXT: {                                  // advance, exit on end
            func_emit_iter_branch(st, (uint64_t)(uintptr_t)&jit_op_table_iter_next,
                                  st->d, st->b, false);            // jz -> exit target
            break;
        }
        case OP_POP_TABLE_ITER: {                                   // pop table iterator
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_pop_table_iter);
            x86_cache_clear(st->cache);
            break;
        }
        case OP_CALL: {                                             // many-arg call via coroutine
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = func idx
            x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)st->b);  // arg3 = arg count
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_call);
            x86_cache_clear(st->cache);
            func_emit_running_check(st);                           // callee errors stop the vm
            break;
        }
        case OP_ASYNC_CALL: {                                       // pending future capture
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = func idx
            x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)st->b);  // arg3 = arg count
            emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_async_call);
            x86_cache_clear(st->cache);
            break;
        }
        default:
            JIT_FATAL("basic category: unexpected opcode %d (func=%d pc=%d)",
                      st->op, st->func_idx, st->pc);
    }
}

// loop tier: shared prologue for helper calls inside a native loop body
static void loop_helper_prologue(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                // spill dirty slots
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
}

// loop tier: shared epilogue for helper calls inside a native loop body
static void loop_helper_epilogue(X86LoopBodyState* st, bool check_running) {
    CodeBuf* cb = st->cb;
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));   // restore frame_reg
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    if (check_running) loop_emit_running_check(st);                // error path bails to the exit
}

// loop body dispatch for the standard (basic) opcode tier
void x86_loop_emit_basic(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                          // destination code buffer

    switch (st->op) {
        case OP_MOVE: {                                            // refcount-aware copy
            loop_helper_prologue(st);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = frame[a]
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_move);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_CONCAT: {                                          // string concatenation
            loop_helper_prologue(st);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            emit_lea_frame(cb, BARG1, st->a);                      // arg1 = &frame[a]
            emit_lea_frame(cb, BARG2, st->b);                      // arg2 = &frame[b]
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_concat);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_NEW_TABLE: {                                        // fresh empty table
            loop_helper_prologue(st);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_new_table);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_LOAD_TABLE: {                                       // table literal
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = const idx
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_load_table);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_TABLE_APPEND: {                                     // positional append
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a)); // arg2 = value
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_table_append);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_TABLE_GET: {                                        // generic keyed read
            loop_helper_prologue(st);
            emit_lea_frame(cb, BARG0, st->d);                      // arg0 = &frame[d]
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = table
            x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->b)); // arg2 = key
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_table_get);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_TABLE_SET: {                                        // generic keyed write
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = table
            x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a)); // arg2 = key
            x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b)); // arg3 = value
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_table_set);
            loop_helper_epilogue(st, true);                        // error path bails out
            break;
        }
        case OP_LOAD_GLOBAL: {                                      // helper-based global read
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = global idx
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_load_global);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_STORE_GLOBAL: {                                     // helper-based global write
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = value
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = global idx
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_store_global);
            loop_helper_epilogue(st, false);
            break;
        }
        case OP_CALL: {                                             // many-arg call via coroutine
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = func idx
            x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)st->b);  // arg3 = arg count
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_call);
            loop_helper_epilogue(st, true);                        // callee errors bail out
            break;
        }
        case OP_ASYNC_CALL: {                                       // pending future capture
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm32(cb, BARG2, (uint64_t)(int64_t)st->a);  // arg2 = func idx
            x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)st->b);  // arg3 = arg count
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_async_call);
            loop_helper_epilogue(st, false);
            break;
        }
        default:
            JIT_FATAL("loop basic category: unexpected opcode %d (pc=%d)",
                      st->op, st->pc);
    }
}