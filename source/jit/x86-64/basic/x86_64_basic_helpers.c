// source/jit/x86-64/basic/x86_64_basic_helpers.c
// Basic-tier runtime checks, refcount stores and inline helpers
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_basic_internal.h"
#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include <stddef.h>

// emits call [rip+pool] for a helper address, or the movabs fallback
void emit_call_helper(X86FuncEmitState* st, uint64_t fn) {
    x86_pool_call_fn(st->cb, st->ctx, fn);                          // call [rip+disp32]
}

// loads ctx->vm into dst: hoisted frame slot when present, else pool double load
void emit_load_vm(X86FuncEmitState* st, int dst) {
    if (st->vm_slot >= 0)                                           // vm cached in the frame?
        x86_emit_load_r64_rbp(st->cb, dst, x86_slot_disp(st->vm_slot)); // mov dst, [rbp+slot]
    else
        x86_pool_load_vm(st->cb, st->ctx, dst);                     // mov dst,[rip+pool]; mov dst,[dst]
}

// emits lea dst, [rbp + disp]
void emit_lea_frame(CodeBuf* cb, int dst, int slot) {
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
void func_emit_running_check(X86FuncEmitState* st) {
    size_t at = emit_running_check_branch(st, 0x84);                // je cleanup (running == 0)
    if (st->n_bail_fixups >= st->range_size)                        // one per pc is the hard bound
        JIT_FATAL("bail fixup overflow in function %d", st->func_idx);
    st->bail_fixup_at[st->n_bail_fixups++] = at;                    // patch once cleanup is emitted
}

// loop tier: records a bail-out to the loop's exit stub
void loop_emit_running_check(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // helper path needs a slot
        JIT_FATAL("no save slot for running check (pc=%d)", st->pc);  // scan/emitter mismatch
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

    // pending internal rel32 patch sites
    size_t jp_step_nan, ja_pos, jb_neg, jmp_zero;
    size_t jp_pos_nan, jbe_body, jmp_pos_miss;
    size_t jp_neg_nan, jae_body, jmp_neg_miss;
    size_t jmp_done = 0;                                           // 0: no .done jump emitted

    if (x86_pool_ucomisd_zero(cb, st->ctx, 2)) {                   // ucomisd xmm2, [rip+0.0]
        // pooled compare: no zeroed scratch register needed
    } else {
        x86_emit_sse66_rr(cb, 0x57, 3, 3);                         // xorpd xmm3, xmm3 (0.0)
        x86_emit_ucomisd_rr(cb, 2, 3);                             // compare s against 0.0
    }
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
void func_emit_iter_branch(X86FuncEmitState* st, uint64_t fn,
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

// function tier: emits TABLE_ITER_NEXT_KV as a helper call writing key + value slots
void func_emit_iter_branch_kv(X86FuncEmitState* st, uint64_t fn,
                              int key_slot, int var_slot, int target_pc) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                // spill before the call
    emit_load_vm(st, BARG0);                                       // arg0 = vm
    emit_lea_frame(cb, BARG1, key_slot);                           // arg1 = &frame[key]
    emit_lea_frame(cb, BARG2, var_slot);                           // arg2 = &frame[value]
    emit_call_helper(st, fn);                                      // al = continue?
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    emit_u8(cb, 0x84); emit_u8(cb, 0xC0);                          // test al, al
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                          // jz rel32 -> exit target
    x86_func_jump_fixup(st, cb->len, target_pc);                   // resolve against the label
    emit_i32(cb, 0);                                               // rel32 placeholder
    st->did_flush = true;                                          // helper cleared the cache
}

// basic tier: releases the value currently held by the destination slot
void x86_func_emit_pre_decref(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    XmmCache* cache = st->cache;
    if (st->d < 0 || st->d >= JIT_MAX_SLOTS) return;               // no dest slot

    bool mustref = x86_slot_proved_mustref(st, st->d);              // dataflow: surely tagged?
    if (mustref && cache->slot_reg[st->d] < 0) {                    // memory-backed mustref: skip
        // the (v & qnan) == qnan test always passes: emit the plain release.
        // dirty slots must still publish + the call still clobbers xmm mappings.
        for (int i = 0; i < XMM_CACHE_REGS; i++) {                  // spill every dirty slot
            int s = cache->reg_slot[i];
            if (s < 0 || !cache->slot_dirty[s]) continue;
            x86_emit_movsd_store(cb, i, x86_slot_disp(s));
        }
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));   // rax = old value
#if defined(_WIN32) || defined(_WIN64)
        x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                 // win64: rcx = old value
#else
        x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);                 // sysv: rdi = old value
#endif
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);
        for (int i = 0; i < XMM_CACHE_REGS; i++) {                  // rebuild every mapping
            int s = cache->reg_slot[i];
            if (s < 0) continue;
            x86_emit_movsd_load(cb, i, x86_slot_disp(s));
        }
        return;                                                     // no branch to skip
    }

    int xd = cache->slot_reg[st->d];                                // dest's cache home
    if (xd >= 0) x86_emit_movq_gpr_xmm(cb, X86_RAX, xd);            // rax = current bits
    else         x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));  // from memory

    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = copy for the
    x86_emit_and_r64(cb, X86_RDX, m);                                // destructive test
    x86_emit_cmp_r64(cb, X86_RDX, m);                                // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                          // jne skip (untagged)
    size_t skip_patch = cb->len;                                    // skip jump placeholder
    emit_i32(cb, 0);

    // cold path: the call clobbers every xmm — publish the dirty values
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                      // spill every dirty slot
        int s = cache->reg_slot[i];
        if (s < 0 || !cache->slot_dirty[s]) continue;
        x86_emit_movsd_store(cb, i, x86_slot_disp(s));
    }
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                      // win64: rcx = old value
#else
    x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);                      // sysv: rdi = old value
#endif
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old ref
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                      // rebuild every mapping
        int s = cache->reg_slot[i];                                 // from its frame home
        if (s < 0) continue;
        x86_emit_movsd_load(cb, i, x86_slot_disp(s));
    }
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                    // patch skip jump

}

// emits "(v & QNAN) == QNAN ?" from a raw value already in `reg`
size_t func_emit_tagged_branch(X86FuncEmitState* st, int reg, uint8_t jcc) {
    CodeBuf* cb = st->cb;
    int m = x86_func_mask_reg(st);                                   // rbx live, or r11 loaded
    x86_emit_and_r64(cb, reg, m);                                     // reg &= tag mask
    x86_emit_cmp_r64(cb, reg, m);                                     // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                              // jcc rel32
    size_t at = cb->len;
    emit_i32(cb, 0);                                                 // patched by the caller
    return at;
}

// drops the xmm-cache mapping for one frame slot after an inline write
void func_drop_slot_cache(X86FuncEmitState* st, int slot) {
    XmmCache* c = st->cache;
    if (slot < 0 || slot >= JIT_MAX_SLOTS) return;
    int x = c->slot_reg[slot];
    if (x >= 0) {                                  // xmm held this slot: mapping is
        c->reg_slot[x] = -1;                       // stale now that memory changed
        c->slot_reg[slot] = -1;
        c->slot_dirty[slot] = false;
    }
}

// emits the refcount-aware slot store shared by MOVE / LOAD_GLOBAL
void func_emit_owned_store_body(X86FuncEmitState* st, int v_reg, int new_slot) {
    CodeBuf* cb = st->cb;
    func_drop_slot_cache(st, st->d);                                // d changes below
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                        // arg0 = old (rcx staged by
    x86_emit_store_r64_rbp(cb, v_reg, x86_slot_disp(st->d));        // the caller). publish BEFORE
    // dataflow shortcuts: the runtime tag tests are provably one-sided here
    bool old_nonref = x86_slot_proved_nonref(st, st->d);             // old plain: decref is no-op
    bool new_nonref = x86_slot_proved_nonref(st, new_slot);           // source proven plain
    if (old_nonref && new_nonref) return;                            // both plain: raw store done

    if (old_nonref) {                                               // old plain, new maybe-tagged
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));     // arg0 = new value (reload:
        x86_emit_mov_r64_r64(cb, v_reg, BARG0);                     // the decref path above may
        size_t new_skip = func_emit_tagged_branch(st, v_reg, 0x85);  // jne done (new plain). have
                                                                     // clobbered every caller-saved
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // pair masked v)
        int32_t rel = (int32_t)cb->len - (int32_t)(new_skip + 4);     // .done:
        memcpy(cb->buf + new_skip, &rel, 4);                         // patch skip jump
        x86_cache_clear(st->cache);                                 // tagged paths call out:
        st->did_flush = true;                                       // emit loop must not flush
        return;                                                     // xmm regs are clobbered
    }

    bool old_mustref = x86_slot_proved_mustref(st, st->d);           // dataflow: surely tagged
    if (old_mustref) {                                              // test always passes
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    } else {                                                         // unknown: test, then call
        size_t old_skip = func_emit_tagged_branch(st, X86_RCX, 0x85); // jne skip (old plain). the
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // store must run on both
        int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);     // paths; old is already
        memcpy(cb->buf + old_skip, &rel, 4);                        // staged in the arg reg
    }

    if (new_nonref) {                                               // new proven plain: no incref
        x86_cache_clear(st->cache);                                 // tagged paths call out:
        st->did_flush = true;                                        // emit loop must not flush
        return;                                                      // xmm regs are clobbered
    }
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));         // arg0 = new value (reloaded:
    x86_emit_mov_r64_r64(cb, v_reg, BARG0);                          // the decref call above may
    size_t new_skip = func_emit_tagged_branch(st, v_reg, 0x85);      // jne done (new plain). have
                                                                     // clobbered every caller-saved
                                                                     // register, v_reg included)
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // pair masked v)

    int32_t rel = (int32_t)cb->len - (int32_t)(new_skip + 4);         // .done:
    memcpy(cb->buf + new_skip, &rel, 4);                             // patch skip jump
    x86_cache_clear(st->cache);                                     // tagged paths call out:
    st->did_flush = true;                                           // emit loop must not flush
}                                                                    // xmm regs are clobbered

// basic tier: OP_MOVE lowered inline
void func_emit_move_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    if (st->d == st->a) return;                                      // self-move is a no-op

    // ownership transfer: when the source slot is dead after this move, its
    // owned reference simply changes hands - no decref, no incref, no tag tests
    if (st->live_out_masks && st->a >= 0 && st->a < 64 &&
        !x86_slot_live_after(st, st->pc, st->a)) {
        XmmCache* cache = st->cache;
        x86_cache_flush(cache, cb);                                  // publish dirty slots first
        int xa = cache->slot_reg[st->a];                             // source cached?
        if (xa >= 0 && cache->slot_dirty[st->a]) {                    // dirty source: memory stale
            x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));      // publish the real value
            cache->slot_dirty[st->a] = false;
        }
        func_drop_slot_cache(st, st->d);                            // dest mapping goes stale
        func_drop_slot_cache(st, st->a);                             // source now holds NONE
        st->did_flush = true;                                        // emit loop must not flush
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a));    // rax = src value
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));    // frame[d] = rax
        x86_pool_load_const(cb, st->ctx, X86_RCX, X86_POOL_NONE_BITS); // rcx = NONE bits
        x86_emit_store_r64_rbp(cb, X86_RCX, x86_slot_disp(st->a));   // frame[a] = none
        return;                                                      // transfer complete
    }

    x86_cache_flush(st->cache, cb);                                  // publish dirty slots FIRST:
    func_drop_slot_cache(st, st->d);                                // operands must read memory
    st->did_flush = true;                                           // emit loop must not flush
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a));        // rax = src value
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));        // rcx = old dst value
    func_emit_owned_store_body(st, X86_RAX, st->a);                   // dec old, store, inc new
}

// basic tier: OP_LOAD_GLOBAL lowered inline
void func_emit_load_global_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int64_t goff = (int64_t)st->a * 8;                               // byte offset of the global
    if (goff > INT32_MAX) {                                          // unreachable index size:
        x86_cache_flush(st->cache, cb);                              // spill before the call
        emit_load_vm(st, BARG0);                                     // keep the helper, whose
        emit_lea_frame(cb, BARG1, st->d);                            // shape matches exactly
        x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a); // arg2 = global idx
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_load_global);
        x86_cache_clear(st->cache);
        return;
    }
    x86_cache_flush(st->cache, cb);                                  // publish dirty slots FIRST
    emit_load_vm(st, X86_RCX);                                       // rcx = vm
    x86_emit_load_r64_base(cb, X86_RAX, X86_RCX,
                           (int32_t)offsetof(VM, globals));          // rax = globals base
    x86_emit_load_r64_base(cb, X86_RAX, X86_RAX, (int32_t)goff);     // rax = globals[idx]
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));        // rcx = old dst value
    func_emit_owned_store_body(st, X86_RAX, -1);                      // dec old, store, inc new
}

// basic tier: OP_STORE_GLOBAL lowered inline
void func_emit_store_global_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int64_t goff = (int64_t)st->a * 8;                               // byte offset of the global
    if (goff > INT32_MAX) {                                          // unreachable index size:
        emit_load_vm(st, BARG0);                                     // keep the helper
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));      // arg1 = value
        x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a); // arg2 = global idx
        x86_cache_flush(st->cache, cb);
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_store_global);
        x86_cache_clear(st->cache);
        return;
    }
    x86_cache_flush(st->cache, cb);                                  // publish stale dirty slots
    // dataflow proofs on the stored slot: a plain source needs no incref test
    bool src_nonref = x86_slot_proved_nonref(st, st->d);              // stored value proven plain
    bool src_mustref = x86_slot_proved_mustref(st, st->d);             // stored value surely tagged
    emit_load_vm(st, X86_RCX);                                       // rcx = vm
    x86_emit_load_r64_base(cb, X86_RDX, X86_RCX,
                           (int32_t)offsetof(VM, globals));          // rdx = globals base
    x86_emit_load_r64_base(cb, X86_RCX, X86_RDX, (int32_t)goff);     // rcx = old global value
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));        // rax = src value
    size_t old_skip = 0;                                             // 0: no skip jump emitted
    if (src_nonref) {                                                // both plain: store only
        x86_emit_store_r64_base(cb, X86_RDX, X86_RAX, (int32_t)goff); // globals[idx] = src
        x86_cache_clear(st->cache);                                  // tagged path may still call
        st->did_flush = true;                                        // the decref below
    } else {
        old_skip = func_emit_tagged_branch(st, X86_RCX, 0x85);        // jne skip (old plain)
        x86_emit_load_r64_base(cb, BARG0, X86_RDX, (int32_t)goff);    // arg0 = old global value
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old heap object
        if (old_skip) {                                              // patch when emitted
            int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4); // .skip:
            memcpy(cb->buf + old_skip, &rel, 4);                     // patch skip jump
        }
        emit_load_vm(st, X86_RCX);                                   // rcx = vm (call clobbered)
        x86_emit_load_r64_base(cb, X86_RDX, X86_RCX,
                               (int32_t)offsetof(VM, globals));      // rdx = globals base (reload)
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));    // rax = src (call clobbered)
        x86_emit_store_r64_base(cb, X86_RDX, X86_RAX, (int32_t)goff); // globals[idx] = src
        if (src_mustref) {                                           // new surely tagged:
            x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));  // arg0 = new value
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // bump, no test
            x86_cache_clear(st->cache);                             // call clobbered xmm
            st->did_flush = true;                                   // emit loop must not flush
            return;
        }
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));    // reload src (and/cmp masks)
        size_t new_skip = func_emit_tagged_branch(st, X86_RAX, 0x85); // jne done (new plain)
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));      // arg0 = new value (reload)
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // bump refcount
        int32_t rel = (int32_t)cb->len - (int32_t)(new_skip + 4);    // .done:
        memcpy(cb->buf + new_skip, &rel, 4);                         // patch skip jump
    }
    x86_cache_clear(st->cache);                                     // tagged paths call out:
    st->did_flush = true;                                           // emit loop must not flush
}                                                                    // xmm regs are clobbered

// basic tier: OP_NEW_TABLE lowered inline
void func_emit_new_table_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                  // spill before the call
    x86_emit_mov_r64_imm_short(cb, BARG0, 8);                            // arg0 = default capacity
    emit_call_helper(st, (uint64_t)(uintptr_t)&table_create);       // rax = fresh table (ref 1)
    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    // table_create returns a raw pointer: the high 16 bits are already clear
    if (st->tabletag_reg >= 0) {                                     // tag bits hoisted in r14
        x86_emit_or_r64_r64(cb, X86_RAX, st->tabletag_reg);          // or rax, r14 -> boxed table
    } else {                                                         // not hoisted: materialize
        x86_emit_movabs_r64(cb, X86_R9, X86_TABLE_BITS);             // r9 = table tag bits
        emit_u8(cb, 0x4C); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);    // or rax, r9 -> boxed table
    }
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));          // arg0 = old value
    x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                        // rdx = copy for the tag test
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // publish BEFORE branching
    x86_emit_and_r64(cb, X86_RDX, m);                                // rdx &= mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                                // old value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne skip (old plain)
    size_t old_skip = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old heap object
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);        // .skip:
    memcpy(cb->buf + old_skip, &rel, 4);                             // patch skip jump
    x86_cache_clear(st->cache);                                     // table_create clobbered xmm
    st->did_flush = true;                                           // emit loop must not flush
}

// basic tier: OP_LOAD_TABLE lowered inline
void func_emit_load_table_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    BytecodeChunk* chunk = st->ctx->chunk;                           // constant pool owner
    x86_cache_flush(st->cache, cb);                                  // spill before the call
    x86_emit_movabs_r64(cb, BARG0, (uint64_t)(uintptr_t)chunk);      // arg0 = chunk
    x86_emit_movabs_r64(cb, BARG1, (uint64_t)(uintptr_t)             // arg1 = &constants[a]
        &chunk->constants[st->a]);
    emit_call_helper(st, (uint64_t)(uintptr_t)&vm_materialize_const_table);  // rax = Table*
    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    // the helper returns a raw pointer: the high 16 bits are already clear
    if (st->tabletag_reg >= 0) {                                     // tag bits hoisted in r14
        x86_emit_or_r64_r64(cb, X86_RAX, st->tabletag_reg);          // or rax, r14 -> boxed table
    } else {                                                         // not hoisted: materialize
        x86_emit_movabs_r64(cb, X86_R9, X86_TABLE_BITS);             // r9 = table tag bits
        emit_u8(cb, 0x4C); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);    // or rax, r9 -> boxed table
    }
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));          // arg0 = old value (staged)
    x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                        // rdx = copy for the tag test
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // publish BEFORE branching
    x86_emit_and_r64(cb, X86_RDX, m);                                // rdx &= mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                                // old value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne skip (old plain)
    size_t old_skip = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old heap object
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);        // .skip:
    memcpy(cb->buf + old_skip, &rel, 4);                             // patch skip jump
    x86_cache_clear(st->cache);                                     // materialize clobbered xmm
    st->did_flush = true;                                           // emit loop must not flush
}

// basic tier: OP_CONCAT string+string fast paths lowered inline
void func_emit_concat_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);                                  // spill before the calls
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->a));        // rcx = left bits
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->b));        // rdx = right bits
    int tm = st->tagmask_reg;                                        // hoisted tag mask (r12)
    int ts = st->strtag_reg;                                         // hoisted string tag (r13)
    if (tm < 0) {                                                    // not hoisted (safety):
        x86_emit_movabs_r64(cb, X86_R10, X86_TAG_MASK);              // r10 = full tag mask
        x86_emit_movabs_r64(cb, X86_R11,
            X86_QNAN_MASK | (TAG_STRING << 48));                     // r11 = string tag bits
        tm = X86_R10; ts = X86_R11;                                  // fall back to scratch
    }
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RCX);                       // r8 = left copy
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RDX);                       // r9 = right copy

    x86_emit_and_r64(cb, X86_R8, tm);                                // r8 &= full tag mask
    x86_emit_cmp_r64(cb, X86_R8, ts);                                // left is a string?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne helper (left not string)
    size_t l_not_str = cb->len;
    emit_i32(cb, 0);
    x86_emit_and_r64(cb, X86_R9, tm);                                // r9 &= full tag mask
    x86_emit_cmp_r64(cb, X86_R9, ts);                                // right is a string?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne helper (right not string)
    size_t r_not_str = cb->len;
    emit_i32(cb, 0);

    // both strings: unwrap in place — the tagged bits are dead once the tests
    // above passed, so rcx/rdx become the raw object pointers directly
    x86_emit_clear_high16_reg(cb, X86_RCX);                          // rcx = left StringObject*
    x86_emit_clear_high16_reg(cb, X86_RDX);                          // rdx = right StringObject*

    size_t fresh = 0;                                                // patch site, 0 = unused
    if (st->d == st->a) {                                            // accumulator pattern?
        // in-place append is legal only while the left string is uniquely owned
        x86_emit_load_r32_base(cb, X86_R9, X86_RCX,
                               (int32_t)offsetof(StringObject, header));  // r9d = left ref_count
        emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF9);
        emit_u8(cb, 0x01);                                           // cmp r9d, 1 (rex.b)
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                        // jne fresh (shared string)
        fresh = cb->len;
        emit_i32(cb, 0);

        x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                    // arg0 = left object
        x86_emit_mov_r64_r64(cb, BARG1, X86_RDX);                    // arg1 = right object
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_str_append_uniq);  // rax = grown obj / null
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);     // test rax, rax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                        // jz fresh (oom -> fresh alloc)
        size_t append_failed = cb->len;
        emit_i32(cb, 0);

        // the helper returns a raw object pointer: re-tag without stripping
        if (st->strtag_reg >= 0) {                                   // tag bits hoisted in r13
            x86_emit_or_r64_r64(cb, X86_RAX, st->strtag_reg);        // or rax, r13 -> boxed string
        } else {                                                     // not hoisted: materialize
            x86_emit_movabs_r64(cb, X86_RCX,
                X86_QNAN_MASK | (TAG_STRING << 48));                 // rcx = string tag bits
            emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8); // or rax, rcx -> boxed string
        }
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));   // frame[d] = boxed out
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t done = cb->len;
        emit_i32(cb, 0);

        size_t fresh_at = cb->len;                                   // .fresh: single-alloc concat
        // reload both objects straight into the argument registers
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->a));      // arg0 = left bits
        x86_emit_clear_high16_reg(cb, BARG0);                        // arg0 = left object
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->b));      // arg1 = right bits
        x86_emit_clear_high16_reg(cb, BARG1);                        // arg1 = right object
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_str_concat_new);  // rax = fresh obj / null
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);     // test rax, rax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                        // jnz store (fresh non-null)
        size_t fresh_ok = cb->len;
        emit_i32(cb, 0);

        // oom on the fresh path: mirror make_string's failure and store NONE
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);  // rax = NONE bits
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));  // frame[d] = none
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t none_jmp = cb->len;
        emit_i32(cb, 0);

        size_t store_at = cb->len;                                   // .store: publish fresh obj
        // the helper returned a raw object pointer: re-tag without stripping
        if (st->strtag_reg >= 0) {                                   // tag bits hoisted in r13
            x86_emit_or_r64_r64(cb, X86_RAX, st->strtag_reg);        // or rax, r13 -> boxed string
        } else {                                                     // not hoisted: materialize
            x86_emit_movabs_r64(cb, X86_RCX,
                X86_QNAN_MASK | (TAG_STRING << 48));                 // rcx = string tag bits
            emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8); // or rax, rcx -> boxed string
        }
        // store_transfer: publish the owned result, then release the old one
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));      // arg0 = old dst value
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));   // publish BEFORE the call
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
        emit_u8(cb, 0xE9);                                           // jmp done (skip helper)
        size_t store_jmp = cb->len;
        emit_i32(cb, 0);

        size_t helper_at = cb->len;                                   // .helper: slow type combos
        emit_lea_frame(cb, BARG0, st->d);                             // arg0 = &frame[d]
        emit_lea_frame(cb, BARG1, st->a);                             // arg1 = &frame[a]
        emit_lea_frame(cb, BARG2, st->b);                             // arg2 = &frame[b]
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_concat);    // full type dispatch
        size_t done_at = cb->len;                                    // .done: past the helper
        int32_t rel = (int32_t)done_at - (int32_t)(store_jmp + 4);   // store path -> done
        memcpy(cb->buf + store_jmp, &rel, 4);
        rel = (int32_t)done_at - (int32_t)(done + 4);                // accumulator -> done
        memcpy(cb->buf + done, &rel, 4);
        rel = (int32_t)fresh_at - (int32_t)(fresh + 4);              // shared string -> fresh
        memcpy(cb->buf + fresh, &rel, 4);
        rel = (int32_t)fresh_at - (int32_t)(append_failed + 4);      // append oom -> fresh
        memcpy(cb->buf + append_failed, &rel, 4);
        rel = (int32_t)store_at - (int32_t)(fresh_ok + 4);           // fresh ok -> store
        memcpy(cb->buf + fresh_ok, &rel, 4);
        rel = (int32_t)done_at - (int32_t)(none_jmp + 4);            // oom none -> done
        memcpy(cb->buf + none_jmp, &rel, 4);
        rel = (int32_t)helper_at - (int32_t)(l_not_str + 4);         // left not string -> helper
        memcpy(cb->buf + l_not_str, &rel, 4);
        rel = (int32_t)helper_at - (int32_t)(r_not_str + 4);          // right not string -> helper
        memcpy(cb->buf + r_not_str, &rel, 4);
        x86_cache_clear(st->cache);                                 // every path called out:
        st->did_flush = true;                                       // emit loop must not flush
        return;                                                      // concat fully lowered
    }

    // non-accumulator dst != a: always the fresh single-alloc concat
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                         // arg0 = left object
    x86_emit_mov_r64_r64(cb, BARG1, X86_RDX);                        // arg1 = right object
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_str_concat_new);  // rax = fresh obj / null
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);          // test rax, rax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                             // jnz store (fresh non-null)
    size_t fresh_ok = cb->len;
    emit_i32(cb, 0);

    x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);    // rax = NONE bits
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));        // frame[d] = none
    emit_u8(cb, 0xE9);                                                // jmp done
    size_t none_jmp = cb->len;
    emit_i32(cb, 0);

    size_t store_at = cb->len;                                        // .store: publish fresh obj
    // the helper returned a raw object pointer: re-tag without stripping
    if (st->strtag_reg >= 0) {                                       // tag bits hoisted in r13
        x86_emit_or_r64_r64(cb, X86_RAX, st->strtag_reg);             // or rax, r13 -> boxed string
    } else {                                                         // not hoisted: materialize
        x86_emit_movabs_r64(cb, X86_RCX,
            X86_QNAN_MASK | (TAG_STRING << 48));                     // rcx = string tag bits
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);     // or rax, rcx -> boxed string
    }
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));           // arg0 = old dst value
    x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                          // rdx = copy for the tag test
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));        // publish BEFORE branching
    int m = x86_func_mask_reg(st);                                   // mask reg: rbx or r11
    x86_emit_and_r64(cb, X86_RDX, m);                                // rdx &= mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                                // old value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                              // jne skip (old plain)
    size_t old_skip = cb->len;
    emit_i32(cb, 0);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);         // .skip:
    memcpy(cb->buf + old_skip, &rel, 4);                              // patch skip jump
    emit_u8(cb, 0xE9);                                               // jmp done (skip helper)
    size_t store_jmp = cb->len;
    emit_i32(cb, 0);

    size_t helper_at = cb->len;                                       // .helper: slow type combos
    emit_lea_frame(cb, BARG0, st->d);                                 // arg0 = &frame[d]
    emit_lea_frame(cb, BARG1, st->a);                                 // arg1 = &frame[a]
    emit_lea_frame(cb, BARG2, st->b);                                 // arg2 = &frame[b]
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_concat);        // full type dispatch
    size_t done_at = cb->len;                                         // .done: past the helper
    rel = (int32_t)done_at - (int32_t)(store_jmp + 4);               // store path -> done
    memcpy(cb->buf + store_jmp, &rel, 4);
    rel = (int32_t)store_at - (int32_t)(fresh_ok + 4);                // fresh ok -> store
    memcpy(cb->buf + fresh_ok, &rel, 4);
    rel = (int32_t)done_at - (int32_t)(none_jmp + 4);                 // oom none -> done
    memcpy(cb->buf + none_jmp, &rel, 4);
    rel = (int32_t)helper_at - (int32_t)(l_not_str + 4);              // left not string -> helper
    memcpy(cb->buf + l_not_str, &rel, 4);
    rel = (int32_t)helper_at - (int32_t)(r_not_str + 4);              // right not string -> helper
    memcpy(cb->buf + r_not_str, &rel, 4);
    x86_cache_clear(st->cache);                                     // every path called out:
    st->did_flush = true;                                           // emit loop must not flush
}

// basic tier: inline tag test used by the iterator-op emitters
size_t func_emit_is_number_branch(X86FuncEmitState* st, int reg, int m,
                                         uint8_t jcc) {
    CodeBuf* cb = st->cb;
    x86_emit_mov_r64_r64(cb, X86_RAX, reg);                          // rax = value copy
    x86_emit_and_r64(cb, X86_RAX, m);                                // rax &= qnan mask
    x86_emit_cmp_r64(cb, X86_RAX, m);                                // plain number?
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                             // jcc rel32
    size_t at = cb->len;
    emit_i32(cb, 0);
    return at;
}

// basic tier: OP_FOR_INIT lowered inline
void func_emit_for_init_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    _Static_assert(sizeof(ForIter) == 24, "stride below matches ForIter");
    x86_cache_flush(st->cache, cb);                                  // spill before the calls
    emit_load_vm(st, X86_RAX);                                       // rax = vm
    x86_emit_load_r64_rbp(cb, X86_R11, x86_slot_disp(st->d));        // r11 = start bits
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->a));         // rcx = end bits
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->b));         // rdx = step bits

    emit_u8(cb, 0xFF); emit_u8(cb, 0x80);                            // inc dword [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));             // depth++
    emit_u8(cb, 0x81); emit_u8(cb, 0xB8);                            // cmp dword [rax+disp32], imm32
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));
    emit_i32(cb, VM_MAX_ITER_STACK);                                // >= max?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8D);                            // jge overflow
    size_t overflow = cb->len;
    emit_i32(cb, 0);

    // frame pointer first: r10 = vm->iterator_stack + depth * 24
    x86_emit_mov_r64_r64(cb, X86_R8, X86_R11);                       // r8 = start
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RCX);                       // r9 = end
    emit_u8(cb, 0x48); emit_u8(cb, 0x63); emit_u8(cb, 0x88);       // movsxd rcx, [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));
    x86_emit_load_r64_base(cb, X86_R10, X86_RAX,
                           (int32_t)offsetof(VM, iterator_stack));   // r10 = stack base
    emit_u8(cb, 0x48); emit_u8(cb, 0x6B); emit_u8(cb, 0xC9);       // imul rcx, rcx, 24
    emit_u8(cb, 24);
    emit_u8(cb, 0x49); emit_u8(cb, 0x01); emit_u8(cb, 0xCA);       // add r10, rcx

    int m = st->mask_reg;                                            // qnan mask hoisted in rbx?
    if (m < 0) {                                                     // not hoisted: stage once
        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);
        m = X86_R11;                                                 // r11 free: start is in r8
    }
    size_t s_not_num = func_emit_is_number_branch(st, X86_R8, m, 0x84); // je zero (tagged start)
    size_t e_not_num = func_emit_is_number_branch(st, X86_R9, m, 0x84); // je zero (tagged end)
    size_t p_not_num = func_emit_is_number_branch(st, X86_RDX, m, 0x84); // je zero (tagged step)

    x86_emit_movq_xmm_gpr(cb, 0, X86_R8);                            // xmm0 = start
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, index));
    x86_emit_movq_xmm_gpr(cb, 0, X86_R9);                           // xmm0 = end
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, end));
    x86_emit_movq_xmm_gpr(cb, 0, X86_RDX);                          // xmm0 = step (survived test)
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, step));
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t num_done = cb->len;
    emit_i32(cb, 0);

    size_t zero_at = cb->len;                                        // .zero: run zero iterations
    x86_emit_movabs_r64(cb, X86_RAX, 0);                             // rax = 0.0 bits
    x86_emit_movq_xmm_rax(cb, 0);                                    // xmm0 = 0.0
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, index));
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, end));
    x86_emit_movsd_store_base(cb, X86_R10, 0, (int32_t)offsetof(ForIter, step));

    size_t done_at = cb->len;                                       // .done: all paths land here
    emit_u8(cb, 0xE9);                                               // jmp end (skip overflow)
    size_t end_jmp = cb->len;
    emit_i32(cb, 0);

    size_t overflow_at = cb->len;                                    // .overflow: helper errors
    emit_load_vm(st, BARG0);                                        // arg0 = vm
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));         // arg1 = start
    x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a));         // arg2 = end
    x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b));         // arg3 = step
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_for_init);    // prints + halts

    size_t end_at = cb->len;                                         // .end: emitter exit
    int32_t rel;
    rel = (int32_t)end_at - (int32_t)(end_jmp + 4);                  // done -> end
    memcpy(cb->buf + end_jmp, &rel, 4);
    rel = (int32_t)overflow_at - (int32_t)(overflow + 4);           // overflow -> helper
    memcpy(cb->buf + overflow, &rel, 4);
    rel = (int32_t)zero_at - (int32_t)(s_not_num + 4);              // start not num -> zero
    memcpy(cb->buf + s_not_num, &rel, 4);
    rel = (int32_t)zero_at - (int32_t)(e_not_num + 4);              // end not num -> zero
    memcpy(cb->buf + e_not_num, &rel, 4);
    rel = (int32_t)zero_at - (int32_t)(p_not_num + 4);              // step not num -> zero
    memcpy(cb->buf + p_not_num, &rel, 4);
    rel = (int32_t)done_at - (int32_t)(num_done + 4);               // seeded -> done
    memcpy(cb->buf + num_done, &rel, 4);
    x86_cache_clear(st->cache);                                     // every path called out
    func_emit_running_check(st);                                    // overflow halted the vm
}

// basic tier: OP_POP_ITER lowered inline: a guarded decrement of the depth
void func_emit_pop_iter_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);
    emit_load_vm(st, X86_RAX);                                      // rax = vm
    emit_u8(cb, 0x83); emit_u8(cb, 0xB8);                           // cmp dword [rax+disp32], 0
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));
    emit_u8(cb, 0x00);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                           // jl skip (depth < 0)
    size_t skip = cb->len;
    emit_i32(cb, 0);
    emit_u8(cb, 0xFF); emit_u8(cb, 0x88);                           // dec dword [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, iterator_depth));
    int32_t rel = (int32_t)cb->len - (int32_t)(skip + 4);           // .skip:
    memcpy(cb->buf + skip, &rel, 4);
    st->did_flush = true;                                           // emit loop must not flush
}

// basic tier: OP_TABLE_ITER_INIT lowered inline
void func_emit_table_iter_init_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);
    emit_load_vm(st, X86_RAX);                                      // rax = vm
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));        // rcx = table value
    emit_u8(cb, 0xFF); emit_u8(cb, 0x80);                           // inc dword [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));
    emit_u8(cb, 0x81); emit_u8(cb, 0xB8);                           // cmp dword [rax+disp32], max
    emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));
    emit_i32(cb, VM_MAX_ITER_STACK);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8D);                           // jge overflow
    size_t overflow = cb->len;
    emit_i32(cb, 0);

    // keep the value safe first: r8 = table value, r9 = tag bits
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RCX);                       // r8 = value
    x86_emit_movabs_r64(cb, X86_R9, X86_TABLE_BITS);                 // r9 = table tag bits

    // iter = vm->table_iters + depth * 32 (rcx/rdx are free scratch here)
    emit_u8(cb, 0x48); emit_u8(cb, 0x63); emit_u8(cb, 0x88);       // movsxd rcx, [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                           (int32_t)offsetof(VM, table_iters));     // rdx = iters base
    emit_u8(cb, 0x48); emit_u8(cb, 0x6B); emit_u8(cb, 0xC9);       // imul rcx, rcx, 32
    emit_u8(cb, 32);
    emit_u8(cb, 0x48); emit_u8(cb, 0x01); emit_u8(cb, 0xCA);       // add rdx, rcx
    x86_emit_mov_r64_r64(cb, X86_R10, X86_RDX);                      // r10 = iter

    // test the value's tag: table or not
    x86_emit_movabs_r64(cb, X86_R11, X86_TAG_MASK);                  // r11 = full tag mask
    x86_emit_and_r64(cb, X86_R8, X86_R11);                           // r8 &= mask
    x86_emit_cmp_r64(cb, X86_R8, X86_R9);                            // (v & mask) == table?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne empty (not a table)
    size_t not_table = cb->len;
    emit_i32(cb, 0);

    // table path: unwrap the RAW value (r8 is masked now), seed fields
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // rax = raw table value
    x86_emit_clear_high16_rax(cb);                                   // rax = Table*
    x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                      // rcx = Table*
    x86_emit_store_r64_base(cb, X86_R10, X86_RCX,
                            (int32_t)offsetof(TableIterState, table)); // iter->table = t
    emit_u8(cb, 0x41); emit_u8(cb, 0xC7); emit_u8(cb, 0x42);        // mov dword [r10+disp8], 0
    emit_u8(cb, (uint8_t)offsetof(TableIterState, array_index)); emit_i32(cb, 0);
    emit_u8(cb, 0x41); emit_u8(cb, 0xC7); emit_u8(cb, 0x42);
    emit_u8(cb, (uint8_t)offsetof(TableIterState, bucket_index)); emit_i32(cb, 0);
    x86_emit_movabs_r64(cb, X86_RAX, 0);                             // rax = NULL
    x86_emit_store_r64_base(cb, X86_R10, X86_RAX,
                            (int32_t)offsetof(TableIterState, current_entry)); // = NULL
    x86_emit_load_r32_base(cb, X86_R9, X86_RCX,
                           (int32_t)offsetof(Table, generation));    // r9d = t->generation
    emit_u8(cb, 0x45); emit_u8(cb, 0x89); emit_u8(cb, 0x4A);        // mov [r10+disp8], r9d
    emit_u8(cb, (uint8_t)offsetof(TableIterState, start_generation));
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t tbl_done = cb->len;
    emit_i32(cb, 0);

    size_t empty_at = cb->len;                                      // .empty: invalid iterator
    x86_emit_movabs_r64(cb, X86_RAX, 0);                             // rax = NULL
    x86_emit_store_r64_base(cb, X86_R10, X86_RAX,
                            (int32_t)offsetof(TableIterState, table)); // iter->table = NULL
    emit_u8(cb, 0x41); emit_u8(cb, 0xC7); emit_u8(cb, 0x42);
    emit_u8(cb, (uint8_t)offsetof(TableIterState, array_index)); emit_i32(cb, 0);
    emit_u8(cb, 0x41); emit_u8(cb, 0xC7); emit_u8(cb, 0x42);
    emit_u8(cb, (uint8_t)offsetof(TableIterState, bucket_index)); emit_i32(cb, 0);
    x86_emit_store_r64_base(cb, X86_R10, X86_RAX,
                            (int32_t)offsetof(TableIterState, current_entry)); // = NULL

    size_t done_at = cb->len;                                       // .done: all paths land here
    emit_u8(cb, 0xE9);                                               // jmp end (skip overflow)
    size_t end_jmp = cb->len;
    emit_i32(cb, 0);

    size_t overflow_at = cb->len;                                    // .overflow: helper errors
    emit_load_vm(st, BARG0);
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_iter_init);

    size_t end_at = cb->len;                                         // .end: emitter exit
    int32_t rel;
    rel = (int32_t)end_at - (int32_t)(end_jmp + 4);                  // done -> end
    memcpy(cb->buf + end_jmp, &rel, 4);
    rel = (int32_t)overflow_at - (int32_t)(overflow + 4);            // overflow -> helper
    memcpy(cb->buf + overflow, &rel, 4);
    rel = (int32_t)empty_at - (int32_t)(not_table + 4);              // not table -> empty
    memcpy(cb->buf + not_table, &rel, 4);
    rel = (int32_t)done_at - (int32_t)(tbl_done + 4);                // table -> done
    memcpy(cb->buf + tbl_done, &rel, 4);
    x86_cache_clear(st->cache);
    func_emit_running_check(st);                                    // overflow halted the vm
}

// basic tier: OP_POP_TABLE_ITER lowered inline: guarded depth decrement
void func_emit_pop_table_iter_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    x86_cache_flush(st->cache, cb);
    emit_load_vm(st, X86_RAX);
    emit_u8(cb, 0x83); emit_u8(cb, 0xB8);                           // cmp dword [rax+disp32], 0
    emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));
    emit_u8(cb, 0x00);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8C);                           // jl skip
    size_t skip = cb->len;
    emit_i32(cb, 0);
    emit_u8(cb, 0xFF); emit_u8(cb, 0x88);                           // dec dword [rax+disp32]
    emit_i32(cb, (int32_t)offsetof(VM, table_iter_depth));
    int32_t rel = (int32_t)cb->len - (int32_t)(skip + 4);
    memcpy(cb->buf + skip, &rel, 4);
    st->did_flush = true;
}