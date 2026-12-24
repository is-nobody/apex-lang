// source/jit/x86-64/basic/x86_64_basic_loop.c
// Basic-tier helpers for native loop bodies
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_basic_internal.h"

// loop tier: shared prologue for helper calls inside a native loop body
void loop_helper_prologue(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // the spill target must be
        JIT_FATAL("no save slot for loop helper (pc=%d)", st->pc);   // reserved by the driver scan
    x86_cache_flush(st->cache, cb);                                // spill dirty slots
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
}

// loop tier: shared epilogue for helper calls inside a native loop body
void loop_helper_epilogue(X86LoopBodyState* st, bool check_running) {
    CodeBuf* cb = st->cb;
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));   // restore frame_reg
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    if (check_running) loop_emit_running_check(st);                // error path bails to the exit
}


// loop tier: inline the "reg &= mask; cmp reg, mask; jcc" tagged test
size_t loop_emit_tagged_branch(CodeBuf* cb, JITContext* ctx, int reg,
                                      uint8_t jcc) {
    x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_QNAN_MASK);      // r11 = tag mask
    x86_emit_and_r64(cb, reg, X86_R11);                              // reg &= mask
    x86_emit_cmp_r64(cb, reg, X86_R11);                              // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                             // jcc rel32
    size_t at = cb->len;
    emit_i32(cb, 0);                                                 // patched by the caller
    return at;
}

// loop tier: OP_MOVE lowered inline. mirrors jit_op_move exactly
void loop_emit_move_inline(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // refcount tail needs the slot
        JIT_FATAL("no save slot for MOVE (pc=%d)", st->pc);
    if (st->d == st->a) return;                                      // self-move: no-op
    x86_cache_flush(st->cache, cb);                                  // operands read memory
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->a));        // rax = src value
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));        // rcx = old dst value
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                        // arg0 = old (single staging)
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));      // publish BEFORE branching
    size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RCX, 0x85);  // jne skip
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);
    memcpy(cb->buf + old_skip, &rel, 4);                             // .skip:

    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));         // arg0 = new value (single load)
    x86_emit_mov_r64_r64(cb, X86_RAX, BARG0);                        // rax = copy for the test
    size_t new_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RAX, 0x85);  // jne done
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // bump refcount
    rel = (int32_t)cb->len - (int32_t)(new_skip + 4);                // .done:
    memcpy(cb->buf + new_skip, &rel, 4);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                     // tagged paths call out
}

// loop tier: OP_NEW_TABLE lowered inline
void loop_emit_new_table_inline(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // helper tail needs the slot
        JIT_FATAL("no save slot for NEW_TABLE (pc=%d)", st->pc);
    x86_cache_flush(st->cache, cb);                                  // spill before the call
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_emit_mov_r64_imm_short(cb, BARG0, 8);                            // arg0 = default capacity
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&table_create);  // rax = fresh table (ref 1)
    // table_create returns a raw pointer: the high 16 bits are already clear
    x86_emit_movabs_r64(cb, X86_R9, X86_TABLE_BITS);                 // r9 = table tag bits
    emit_u8(cb, 0x4C); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);         // or rax, r9 -> boxed table
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));          // arg0 = old (single load)
    x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                        // rdx = copy for the tag test
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // publish BEFORE branching
    size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RDX, 0x85);  // jne skip
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);        // .skip:
    memcpy(cb->buf + old_skip, &rel, 4);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                     // table_create clobbered xmm
}

// loop tier: OP_LOAD_GLOBAL / OP_STORE_GLOBAL lowered inline
void loop_emit_load_global_inline(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // refcount tail needs the slot
        JIT_FATAL("no save slot for LOAD_GLOBAL (pc=%d)", st->pc);
    int64_t goff = (int64_t)st->a * 8;                               // byte offset of the global
    x86_cache_flush(st->cache, cb);                                  // publish dirty slots FIRST
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_emit_load_r64_base(cb, X86_RAX, X86_RBX, (int32_t)goff);      // rax = globals[idx]
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));         // rcx = old dst value
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                        // arg0 = old (single staging)
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // publish BEFORE branching
    size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RCX, 0x85);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);
    memcpy(cb->buf + old_skip, &rel, 4);                             // .skip:

    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));          // arg0 = new value (single load)
    x86_emit_mov_r64_r64(cb, X86_RAX, BARG0);                        // rax = copy for the test
    size_t new_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RAX, 0x85);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);
    rel = (int32_t)cb->len - (int32_t)(new_skip + 4);                // .done:
    memcpy(cb->buf + new_skip, &rel, 4);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                     // tagged paths call out
}

void loop_emit_store_global_inline(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // refcount tail needs the slot
        JIT_FATAL("no save slot for STORE_GLOBAL (pc=%d)", st->pc);
    int64_t goff = (int64_t)st->a * 8;                               // byte offset of the global
    x86_cache_flush(st->cache, cb);                                  // publish stale dirty slots
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_emit_load_r64_base(cb, X86_RCX, X86_RBX, (int32_t)goff);      // rcx = old global value
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));         // rax = src value
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                        // arg0 = old (single staging)
    x86_emit_store_r64_base(cb, X86_RBX, X86_RAX, (int32_t)goff);      // globals[idx] = src
    size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RCX, 0x85);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);
    memcpy(cb->buf + old_skip, &rel, 4);                             // .skip:

    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));           // arg0 = new value (single load)
    x86_emit_mov_r64_r64(cb, X86_RAX, BARG0);                         // rax = copy for the test
    size_t new_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RAX, 0x85);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // bump refcount
    rel = (int32_t)cb->len - (int32_t)(new_skip + 4);                 // .done:
    memcpy(cb->buf + new_skip, &rel, 4);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
    x86_cache_clear(st->cache);                                      // tagged paths call out
}

// loop tier: OP_CONCAT string+string fast paths lowered inline
void loop_emit_concat_inline(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    if (st->save_slot < 0)                                           // helper tail needs the slot
        JIT_FATAL("no save slot for CONCAT (pc=%d)", st->pc);
    x86_cache_flush(st->cache, cb);                                  // operands read memory
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->a));         // rcx = left bits
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->b));         // rdx = right bits
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RCX);                        // r8 = left copy
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RDX);                         // r9 = right copy
    x86_loop_mov_imm64(st, X86_R10, X86_TAG_MASK);                   // r10 = full tag mask (staged?)
    x86_loop_mov_imm64(st, X86_R11, X86_STR_CONST_BITS);              // r11 = string tag bits (staged?)

    x86_emit_and_r64(cb, X86_R8, X86_R10);                            // r8 &= full tag mask
    x86_emit_cmp_r64(cb, X86_R8, X86_R11);                            // left is a string?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                             // jne helper
    size_t l_not_str = cb->len;
    emit_i32(cb, 0);
    x86_emit_and_r64(cb, X86_R9, X86_R10);                            // r9 &= full tag mask
    x86_emit_cmp_r64(cb, X86_R9, X86_R11);                            // right is a string?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                             // jne helper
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
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                         // jne fresh (shared string)
        fresh = cb->len;
        emit_i32(cb, 0);

        x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                     // arg0 = left object
        x86_emit_mov_r64_r64(cb, BARG1, X86_RDX);                    // arg1 = right object
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_str_append_uniq);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);      // test rax, rax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                         // jz fresh (oom -> fresh alloc)
        size_t append_failed = cb->len;
        emit_i32(cb, 0);

        // the helper returns a raw object pointer: re-tag without stripping
        x86_loop_mov_imm64(st, X86_RCX, X86_STR_CONST_BITS);          // rcx = string tag bits (staged?)
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);      // or rax, rcx -> boxed string
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));   // frame[d] = boxed out
        emit_u8(cb, 0xE9);                                            // jmp done
        size_t done = cb->len;
        emit_i32(cb, 0);

        size_t fresh_at = cb->len;                                   // .fresh: single-alloc concat
        // reload both objects straight into the argument registers
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->a));     // arg0 = left bits
        x86_emit_clear_high16_reg(cb, BARG0);                        // arg0 = left object
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->b));      // arg1 = right bits
        x86_emit_clear_high16_reg(cb, BARG1);                        // arg1 = right object
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_str_concat_new);
        emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);      // test rax, rax
        emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                         // jnz store (non-null)
        size_t fresh_ok = cb->len;
        emit_i32(cb, 0);

        // oom on the fresh path: mirror make_string's failure and store NONE
        x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);  // rax = NONE bits
        x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));   // frame[d] = none
        emit_u8(cb, 0xE9);                                            // jmp done
        size_t none_jmp = cb->len;
        emit_i32(cb, 0);

        size_t store_at = cb->len;                                   // .store: publish fresh obj
        // the helper returned a raw object pointer: re-tag without stripping
        x86_loop_mov_imm64(st, X86_RCX, X86_STR_CONST_BITS);         // rcx = string tag bits (staged?)
        emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);      // or rax, rcx -> boxed string
        // store_transfer: stage the old value, publish, then release the old
        x86_emit_mov_r64_r64(cb, X86_R9, X86_RAX);                    // r9 = boxed result
        x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));      // arg0 = old dst value
        x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                    // rdx = copy for the tag test
        x86_emit_store_r64_rbp(cb, X86_R9, x86_slot_disp(st->d));     // publish BEFORE branching
        size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RDX, 0x85);
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
        int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);     // .skip:
        memcpy(cb->buf + old_skip, &rel, 4);
        emit_u8(cb, 0xE9);                                           // jmp done (skip helper)
        size_t store_jmp = cb->len;
        emit_i32(cb, 0);

        size_t helper_at = cb->len;                                   // .helper: slow type combos
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
        emit_lea_frame(cb, BARG0, st->d);                             // arg0 = &frame[d]
        emit_lea_frame(cb, BARG1, st->a);                             // arg1 = &frame[a]
        emit_lea_frame(cb, BARG2, st->b);                             // arg2 = &frame[b]
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_concat);
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore
        size_t done_at = cb->len;                                    // .done: all paths land here
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
        rel = (int32_t)done_at - (int32_t)(store_jmp + 4);           // store path -> done
        memcpy(cb->buf + store_jmp, &rel, 4);
        rel = (int32_t)done_at - (int32_t)(done + 4);                // accumulator -> done
        memcpy(cb->buf + done, &rel, 4);
        rel = (int32_t)fresh_at - (int32_t)(fresh + 4);             // shared string -> fresh
        memcpy(cb->buf + fresh, &rel, 4);
        rel = (int32_t)fresh_at - (int32_t)(append_failed + 4);     // append oom -> fresh
        memcpy(cb->buf + append_failed, &rel, 4);
        rel = (int32_t)store_at - (int32_t)(fresh_ok + 4);           // fresh ok -> store
        memcpy(cb->buf + fresh_ok, &rel, 4);
        rel = (int32_t)done_at - (int32_t)(none_jmp + 4);            // oom none -> done
        memcpy(cb->buf + none_jmp, &rel, 4);
        rel = (int32_t)helper_at - (int32_t)(l_not_str + 4);         // left not string -> helper
        memcpy(cb->buf + l_not_str, &rel, 4);
        rel = (int32_t)helper_at - (int32_t)(r_not_str + 4);         // right not string -> helper
        memcpy(cb->buf + r_not_str, &rel, 4);
        x86_cache_clear(st->cache);                                 // every path called out
        return;                                                      // concat fully lowered
    }

    // non-accumulator dst != a: always the fresh single-alloc concat
    x86_emit_mov_r64_r64(cb, BARG0, X86_RCX);                         // arg0 = left object
    x86_emit_mov_r64_r64(cb, BARG1, X86_RDX);                         // arg1 = right object
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_str_concat_new);  // rax = fresh obj
    emit_u8(cb, 0x48); emit_u8(cb, 0x85); emit_u8(cb, 0xC0);          // test rax, rax
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                             // jnz store (non-null)
    size_t fresh_ok = cb->len;
    emit_i32(cb, 0);

    x86_pool_load_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);    // rax = NONE bits
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));         // frame[d] = none
    emit_u8(cb, 0xE9);                                                // jmp done
    size_t none_jmp = cb->len;
    emit_i32(cb, 0);

    size_t store_at = cb->len;                                        // .store: publish fresh obj
    // the helper returned a raw object pointer: re-tag without stripping
    x86_loop_mov_imm64(st, X86_RCX, X86_STR_CONST_BITS);             // rcx = string tag bits (staged?)
    emit_u8(cb, 0x48); emit_u8(cb, 0x09); emit_u8(cb, 0xC8);          // or rax, rcx -> boxed string
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RAX);                         // r9 = boxed result
    x86_emit_load_r64_rbp(cb, BARG0, x86_slot_disp(st->d));           // arg0 = old dst value
    x86_emit_mov_r64_r64(cb, X86_RDX, BARG0);                         // rdx = copy for the tag test
    x86_emit_store_r64_rbp(cb, X86_R9, x86_slot_disp(st->d));         // publish BEFORE branching
    size_t old_skip = loop_emit_tagged_branch(cb, st->ctx, X86_RDX, 0x85);
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release old
    int32_t rel = (int32_t)cb->len - (int32_t)(old_skip + 4);         // .skip:
    memcpy(cb->buf + old_skip, &rel, 4);
    emit_u8(cb, 0xE9);                                               // jmp done (skip helper)
    size_t store_jmp = cb->len;
    emit_i32(cb, 0);

    size_t helper_at = cb->len;                                       // .helper: slow type combos
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // save frame_reg
    emit_lea_frame(cb, BARG0, st->d);                                 // arg0 = &frame[d]
    emit_lea_frame(cb, BARG1, st->a);                                 // arg1 = &frame[a]
    emit_lea_frame(cb, BARG2, st->b);                                 // arg2 = &frame[b]
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_concat);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore
    size_t done_at = cb->len;                                         // .done: all paths land here
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));  // restore frame_reg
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
    x86_cache_clear(st->cache);                                     // every path called out
}

// loop body dispatch for the standard (basic) opcode tier
void x86_loop_emit_basic(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                          // destination code buffer

    switch (st->op) {
        case OP_MOVE: {                                            // refcount-aware copy
            loop_emit_move_inline(st);                            // native: no helper call
            break;
        }
        case OP_CONCAT: {                                          // string concatenation
            loop_emit_concat_inline(st);                          // native str+str fast paths
            break;
        }
        case OP_NEW_TABLE: {                                        // fresh empty table
            loop_emit_new_table_inline(st);                       // native table_create + release
            break;
        }
        case OP_LOAD_TABLE: {                                       // table literal
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = const idx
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
        case OP_LOAD_GLOBAL: {                                      // global read
            if (st->info->globals_via_helper) {                   // rbx reserved for a table
                loop_helper_prologue(st);
                x86_pool_load_vm(cb, st->ctx, BARG0);              // arg0 = vm
                emit_lea_frame(cb, BARG1, st->d);                  // arg1 = &frame[d]
                x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = idx
                x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_load_global);
                loop_helper_epilogue(st, false);
            } else {
                loop_emit_load_global_inline(st);                 // native rbx-relative read
            }
            break;
        }
        case OP_STORE_GLOBAL: {                                     // global write
            if (st->info->globals_via_helper) {                   // rbx reserved for a table
                loop_helper_prologue(st);
                x86_pool_load_vm(cb, st->ctx, BARG0);              // arg0 = vm
                x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d)); // arg1 = value
                x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = idx
                x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_store_global);
                loop_helper_epilogue(st, false);
            } else {
                loop_emit_store_global_inline(st);                // native rbx-relative write
            }
            break;
        }
        case OP_CALL: {                                             // many-arg call via coroutine
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = func idx
            x86_emit_mov_r64_imm32(cb, BARG3, (uint64_t)(int64_t)st->b);  // arg3 = arg count
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_op_call);
            loop_helper_epilogue(st, true);                        // callee errors bail out
            break;
        }
        case OP_ASYNC_CALL: {                                       // pending future capture
            loop_helper_prologue(st);
            x86_pool_load_vm(cb, st->ctx, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = func idx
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