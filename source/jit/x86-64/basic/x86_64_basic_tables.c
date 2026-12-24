// source/jit/x86-64/basic/x86_64_basic_tables.c
// Basic-tier checked calls and inline table walks
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_basic_internal.h"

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
        x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)argc); // arg2 = arg count
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_push_args_base);
    } else if (argc == 1) {                                        // single arg: value push
        emit_load_vm(st, BARG0);                          // arg0 = vm
        x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->b)); // arg1 = frame[b]
        emit_call_helper(st, (uint64_t)(uintptr_t)&jit_push_arg_base);
    }
    emit_load_vm(st, BARG0);                              // arg0 = vm
    emit_lea_frame(cb, BARG1, st->d);                              // arg1 = &frame[d]
    x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);   // arg2 = func idx
    x86_emit_mov_r64_imm_short(cb, BARG3, (int64_t)argc);    // arg3 = arg count
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_call);       // checked dispatch + boxing
    x86_cache_clear(st->cache);                                    // callee clobbered all xmm
    func_emit_running_check(st);                                   // callee errors stop the vm
    st->did_flush = true;                                          // helpers cleared the cache
}

// basic tier: emits "reg = value; and reg, r11; cmp reg, r11; jcc"
size_t emit_tagged_test_r11(X86FuncEmitState* st, int reg,
                                   bool from_memory, int32_t disp, uint8_t jcc) {
    CodeBuf* cb = st->cb;
    if (from_memory) x86_emit_load_r64_rbp(cb, reg, disp);           // reg = frame[disp]
    else if (reg != X86_RAX)                                        // bits already sit in rax:
        x86_emit_mov_r64_r64(cb, reg, X86_RAX);                      // copy only to another reg
    int m = x86_func_mask_reg(st);                                  // rbx live, or r11 loaded
    x86_emit_and_r64(cb, reg, m);                                    // reg &= mask
    x86_emit_cmp_r64(cb, reg, m);                                    // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                              // jcc rel32
    size_t at = cb->len;
    emit_i32(cb, 0);
    return at;
}

// basic tier: inline fast path for OP_TABLE_GET_INT
void func_emit_table_get_int_inline(X86FuncEmitState* st) {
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
    // bounds check: imm8 form when the fixed index fits (3 vs 6 bytes)
    if (st->b - 1 >= -128 && st->b - 1 <= 127) {
        emit_u8(cb, 0x83); emit_u8(cb, 0xFA);                        // cmp edx, idx-1 (imm8)
        emit_u8(cb, (uint8_t)(st->b - 1));
    } else {
        emit_u8(cb, 0x81); emit_u8(cb, 0xFA); emit_i32(cb, st->b - 1);   // cmp edx, idx-1
    }
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (out of range)
    cold2 = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r64_base(cb, X86_RAX, X86_RDX, (int32_t)disp);     // rax = t[idx]
    cold3 = emit_tagged_test_r11(st, X86_RCX, false, 0, 0x84);       // new tagged -> cold
    if (!x86_slot_proved_nonref(st, st->d))                          // old dst may be tagged
        cold4 = emit_tagged_test_r11(st, X86_RCX, true, x86_slot_disp(st->d), 0x84);
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // frame[d] = plain value
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_lea_frame(cb, BARG0, st->d);                                // arg0 = &frame[d]
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a));          // arg1 = table
    x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->b);     // arg2 = index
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
void func_emit_table_set_int_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int64_t disp = ((int64_t)st->a - 1) * 8;                         // byte offset of the array slot
    size_t cold1, cold2, cold3;                                     // rel32 patch sites
    size_t cold4 = 0;                                               // 0: new value proven plain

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
    // capacity/index compare: imm8 form when the fixed index fits (3 vs 6 bytes)
    if (st->a - 1 >= -128 && st->a - 1 <= 127) {
        emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF8);     // cmp r8d, idx-1 (imm8)
        emit_u8(cb, (uint8_t)(st->a - 1));
    } else {
        emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF8);     // cmp r8d, idx-1
        emit_i32(cb, st->a - 1);
    }
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (needs growth)
    cold2 = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r64_base(cb, X86_RCX, X86_RDX, (int32_t)disp);     // rcx = old t[idx]
    x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->b));       // r10 = new value (volatile
                                                                     // on both abis, unlike rsi)
    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    // the old-value tag test runs in place on rcx
    x86_emit_and_r64(cb, X86_RCX, m);                                // rcx &= mask
    x86_emit_cmp_r64(cb, X86_RCX, m);                                // old value tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je cold (must decref)
    cold3 = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x4D); emit_u8(cb, 0x89); emit_u8(cb, 0xD1);         // mov r9, r10
    if (!x86_slot_proved_nonref(st, st->b)) {                        // new may be tagged:
        x86_emit_and_r64(cb, X86_R9, m);                             // r9 &= mask
        x86_emit_cmp_r64(cb, X86_R9, m);                             // new value tagged?
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                        // je cold (must incref)
        cold4 = cb->len; emit_i32(cb, 0);
    }                                                                // proven plain: store now
    x86_emit_store_r64_base(cb, X86_RDX, X86_R10, (int32_t)disp);    // t[idx] = new value
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                           (int32_t)offsetof(Table, array_count));  // r9d = array_count
    if (st->a >= -128 && st->a <= 127) {
        emit_u8(cb, 0x41); emit_u8(cb, 0x83); emit_u8(cb, 0xF9);     // cmp r9d, idx (imm8)
        emit_u8(cb, (uint8_t)st->a);
    } else {
        emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);     // cmp r9d, idx
        emit_i32(cb, st->a);
    }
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
    x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);     // arg2 = index
    x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b));           // arg3 = value
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_int);
    func_emit_running_check(st);                                     // error path stops the vm

    int32_t rel = (int32_t)cold - (int32_t)(cold1 + 4);              // patch every cold entry
    memcpy(cb->buf + cold1, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold2 + 4);
    memcpy(cb->buf + cold2, &rel, 4);
    rel = (int32_t)cold - (int32_t)(cold3 + 4);
    memcpy(cb->buf + cold3, &rel, 4);
    if (cold4) {                                                     // new value maybe tagged
        rel = (int32_t)cold - (int32_t)(cold4 + 4);
        memcpy(cb->buf + cold4, &rel, 4);
    }
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}

// basic tier: stage a 1-based numeric key from frame[key_slot] and reduce it
void func_emit_dynkey_stage(X86FuncEmitState* st, int key_slot,
                                   size_t* tagged_at, size_t* frac_at,
                                   size_t* neg_at, size_t* big_at) {
    CodeBuf* cb = st->cb;
    x86_emit_movsd_load(cb, 0, x86_slot_disp(key_slot));            // xmm0 = key double
    x86_emit_movq_rax_xmm(cb, 0);                                    // rax = key bits
    *tagged_at = emit_tagged_test_r11(st, X86_RAX, false, 0, 0x84);  // tagged -> cold
    x86_emit_cvttsd2si_gpr64(cb, X86_RCX, 0);                        // rcx = (int64)key
    emit_u8(cb, 0xF2); emit_u8(cb, 0x48); emit_u8(cb, 0x0F); emit_u8(cb, 0x2A); emit_u8(cb, 0xC1);
                                                                    // cvtsi2sd xmm1, rcx
    x86_emit_ucomisd_rr(cb, 1, 0);                                   // (double)key' vs key
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne cold (frac/NaN/huge)
    *frac_at = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x48); emit_u8(cb, 0xFF); emit_u8(cb, 0xC9);         // dec rcx (1-based -> 0-based)
    x86_emit_test_r64(cb, X86_RCX, X86_RCX);                         // idx < 0?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x88);                            // js cold (key < 1)
    *neg_at = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x48); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);         // cmp rcx, 0x7fffffff
    emit_i32(cb, 0x7FFFFFFF);
    emit_u8(cb, 0x0F); emit_u8(cb, 0x87);                            // ja cold (idx >= 2^31)
    *big_at = cb->len; emit_i32(cb, 0);
}

// basic tier: unwrap frame[tbl_slot] to rax = Table*
void func_emit_dynkey_table(X86FuncEmitState* st, int tbl_slot,
                                   size_t* not_table_at) {
    CodeBuf* cb = st->cb;
    x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(tbl_slot));     // rax = table value
    x86_emit_mov_r64_r64(cb, X86_R9, X86_RAX);                        // r9 = table value
    emit_u8(cb, 0x49); emit_u8(cb, 0xC1); emit_u8(cb, 0xE9);          // shr r9, 48 (tag field)
    emit_u8(cb, 48);
    emit_u8(cb, 0x41); emit_u8(cb, 0x81); emit_u8(cb, 0xF9);          // cmp r9d, 0x7FFC
    emit_i32(cb, 0x7FFC);                                            // (QNAN|TAG_TABLE) >> 48
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                             // jne cold (not a table)
    *not_table_at = cb->len; emit_i32(cb, 0);
    x86_emit_clear_high16_rax(cb);                                   // rax = Table*
}

// basic tier: inline fast path for OP_TABLE_GET / OP_TABLE_GET_NUM
void func_emit_table_get_dyn_inline(X86FuncEmitState* st, uint64_t fn) {
    CodeBuf* cb = st->cb;
    size_t tagged_k, frac_at, neg_at, big_at, not_table, oob, none_at;
    x86_cache_flush(st->cache, cb);                                  // operands read memory
    st->did_flush = true;

    func_emit_dynkey_stage(st, st->b, &tagged_k, &frac_at, &neg_at, &big_at);
    func_emit_dynkey_table(st, st->a, &not_table);                   // rax = Table*
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                          (int32_t)offsetof(Table, array_count));  // r9d = array_count
    emit_u8(cb, 0x41); emit_u8(cb, 0x39); emit_u8(cb, 0xC9);          // cmp r9d, ecx (count, idx)
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (idx >= count)
    oob = cb->len; emit_i32(cb, 0);
    x86_emit_load_rax_idx8(cb, X86_RDX, X86_RCX);                    // rax = t[idx]
    x86_pool_cmp_const(cb, st->ctx, X86_RAX, X86_POOL_NONE_BITS);   // t[idx] == NONE?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je cold (empty slot)
    none_at = cb->len; emit_i32(cb, 0);

    x86_emit_load_r64_rbp(cb, X86_RCX, x86_slot_disp(st->d));        // rcx = old dst value
    func_emit_owned_store_body(st, X86_RAX, -1);                     // dec old, store, inc new
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_lea_frame(cb, BARG0, st->d);                                // arg0 = &frame[d]
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a));         // arg1 = table
    x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->b));         // arg2 = key
    emit_call_helper(st, fn);
    x86_cache_clear(st->cache);

    int32_t rel = (int32_t)cold - (int32_t)(tagged_k + 4);           // patch cold entries
    memcpy(cb->buf + tagged_k, &rel, 4);
    rel = (int32_t)cold - (int32_t)(frac_at + 4);
    memcpy(cb->buf + frac_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(neg_at + 4);
    memcpy(cb->buf + neg_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(big_at + 4);
    memcpy(cb->buf + big_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(not_table + 4);
    memcpy(cb->buf + not_table, &rel, 4);
    rel = (int32_t)cold - (int32_t)(oob + 4);
    memcpy(cb->buf + oob, &rel, 4);
    rel = (int32_t)cold - (int32_t)(none_at + 4);
    memcpy(cb->buf + none_at, &rel, 4);
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}

// basic tier: inline fast path for OP_TABLE_SET / OP_TABLE_SET_NUM
void func_emit_table_set_dyn_inline(X86FuncEmitState* st, uint64_t fn) {
    CodeBuf* cb = st->cb;
    size_t tagged_k, frac_at, neg_at, big_at, not_table, grow, old_n, skip_count;
    size_t new_t = 0;                                               // 0: new value proven plain
    x86_cache_flush(st->cache, cb);                                  // operands read memory
    st->did_flush = true;

    func_emit_dynkey_stage(st, st->a, &tagged_k, &frac_at, &neg_at, &big_at);
    func_emit_dynkey_table(st, st->d, &not_table);                   // rax = Table*
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                          (int32_t)offsetof(Table, array_capacity)); // r9d = capacity
    emit_u8(cb, 0x41); emit_u8(cb, 0x39); emit_u8(cb, 0xC9);          // cmp r9d, ecx (cap, idx)
    emit_u8(cb, 0x0F); emit_u8(cb, 0x86);                            // jbe cold (needs growth)
    grow = cb->len; emit_i32(cb, 0);
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RCX);                       // r8 = idx (survives)
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    x86_emit_load_r64_idx8(cb, X86_R9, X86_RDX, X86_R8);            // r9 = old slot value
    x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->b));       // r10 = new value
    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    x86_emit_and_r64(cb, X86_R9, m);                                // old &= mask
    x86_emit_cmp_r64(cb, X86_R9, m);                                // old tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne plain_or_none
    size_t old_tagged = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_idx8(cb, X86_R9, X86_RDX, X86_R8);            // reload old slot value
    x86_pool_cmp_const(cb, st->ctx, X86_R9, X86_POOL_NONE_BITS);   // old == NONE?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne cold (tagged old)
    old_n = cb->len; emit_i32(cb, 0);
    size_t plain_or_none = cb->len;                                  // .plain_or_none:
    int32_t pon_rel = (int32_t)plain_or_none - (int32_t)(old_tagged + 4);
    memcpy(cb->buf + old_tagged, &pon_rel, 4);                       // patch the jne above

    if (!x86_slot_proved_nonref(st, st->b)) {                        // new may be tagged:
        x86_emit_mov_r64_r64(cb, X86_RCX, X86_R10);                  // rcx = new value
        x86_emit_and_r64(cb, X86_RCX, m);                            // new &= mask
        x86_emit_cmp_r64(cb, X86_RCX, m);                            // new tagged?
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                        // je cold (tagged new)
        new_t = cb->len; emit_i32(cb, 0);
    }                                                                // proven plain: store now
    x86_emit_store_r64_idx8(cb, X86_RDX, X86_R8, X86_R10);          // t[idx] = new value
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                          (int32_t)offsetof(Table, array_count));  // r9d = array_count
    emit_u8(cb, 0x41); emit_u8(cb, 0xFF); emit_u8(cb, 0xC0);         // inc r8d (idx + 1)
    emit_u8(cb, 0x45); emit_u8(cb, 0x39); emit_u8(cb, 0xC1);         // cmp r9d, r8d (count, idx+1)
    emit_u8(cb, 0x0F); emit_u8(cb, 0x8D);                            // jge skip (count enough)
    skip_count = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x44); emit_u8(cb, 0x89); emit_u8(cb, 0x80);         // mov [rax+disp32], r8d
    emit_i32(cb, (int32_t)offsetof(Table, array_count));
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_count + 4); // .skip_count:
    memcpy(cb->buf + skip_count, &skip_rel, 4);
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_load_vm(st, BARG0);                                         // arg0 = vm
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));         // arg1 = table
    x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a));         // arg2 = key
    x86_emit_load_r64_rbp(cb, BARG3, x86_slot_disp(st->b));         // arg3 = value
    emit_call_helper(st, fn);
    func_emit_running_check(st);                                    // non-table halts the vm
    x86_cache_clear(st->cache);

    int32_t rel = (int32_t)cold - (int32_t)(tagged_k + 4);           // patch cold entries
    memcpy(cb->buf + tagged_k, &rel, 4);
    rel = (int32_t)cold - (int32_t)(frac_at + 4);
    memcpy(cb->buf + frac_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(neg_at + 4);
    memcpy(cb->buf + neg_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(big_at + 4);
    memcpy(cb->buf + big_at, &rel, 4);
    rel = (int32_t)cold - (int32_t)(not_table + 4);
    memcpy(cb->buf + not_table, &rel, 4);
    rel = (int32_t)cold - (int32_t)(grow + 4);
    memcpy(cb->buf + grow, &rel, 4);
    rel = (int32_t)cold - (int32_t)(old_n + 4);
    memcpy(cb->buf + old_n, &rel, 4);
    if (new_t) {                                                     // new value maybe tagged
        rel = (int32_t)cold - (int32_t)(new_t + 4);
        memcpy(cb->buf + new_t, &rel, 4);
    }
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}

// basic tier: inline fast path for OP_TABLE_APPEND
void func_emit_table_append_inline(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    size_t not_table, full, old_n;
    size_t new_t = 0;                                               // 0: new value proven plain
    x86_cache_flush(st->cache, cb);                                  // operands read memory
    st->did_flush = true;

    func_emit_dynkey_table(st, st->d, &not_table);                   // rax = Table*
    x86_emit_load_r32_base(cb, X86_R9, X86_RAX,
                          (int32_t)offsetof(Table, array_count));  // r9d = array_count
    x86_emit_load_r32_base(cb, X86_R8, X86_RAX,
                          (int32_t)offsetof(Table, array_capacity)); // r8d = capacity
    emit_u8(cb, 0x45); emit_u8(cb, 0x39); emit_u8(cb, 0xC1);          // cmp r8d, r9d (cap, count)
    emit_u8(cb, 0x0F); emit_u8(cb, 0x83);                            // jae cold (count >= cap)
    full = cb->len; emit_i32(cb, 0);
    emit_u8(cb, 0x49); emit_u8(cb, 0x63); emit_u8(cb, 0xC9);         // movsxd rcx, r9d (idx)
    x86_emit_mov_r64_r64(cb, X86_R8, X86_RCX);                       // r8 = idx (survives)
    x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,
                          (int32_t)offsetof(Table, array_part));    // rdx = array_part
    int m = x86_func_mask_reg(st);                                  // mask reg: rbx or r11
    x86_emit_load_r64_idx8(cb, X86_R10, X86_RDX, X86_R8);           // r10 = old slot value
    x86_emit_and_r64(cb, X86_R10, m);                               // old &= mask
    x86_emit_cmp_r64(cb, X86_R10, m);                                // old tagged?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne plain_or_none
    size_t old_tagged = cb->len; emit_i32(cb, 0);
    x86_emit_load_r64_idx8(cb, X86_R10, X86_RDX, X86_R8);           // reload old slot value
    x86_pool_cmp_const(cb, st->ctx, X86_R10, X86_POOL_NONE_BITS);  // old == NONE?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                            // jne cold (tagged old)
    old_n = cb->len; emit_i32(cb, 0);
    size_t plain_or_none = cb->len;                                  // .plain_or_none:
    int32_t pon_rel = (int32_t)plain_or_none - (int32_t)(old_tagged + 4);
    memcpy(cb->buf + old_tagged, &pon_rel, 4);                      // patch the jne above

    x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->a));       // r10 = new value
    if (!x86_slot_proved_nonref(st, st->a)) {                        // new may be tagged:
        x86_emit_mov_r64_r64(cb, X86_RCX, X86_R10);                  // rcx = new value
        x86_emit_and_r64(cb, X86_RCX, m);                            // new &= mask
        x86_emit_cmp_r64(cb, X86_RCX, m);                            // new tagged?
        emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                        // je cold (tagged new)
        new_t = cb->len; emit_i32(cb, 0);
    }                                                                // proven plain: store now
    x86_emit_store_r64_idx8(cb, X86_RDX, X86_R8, X86_R10);          // t[count] = value
    emit_u8(cb, 0x41); emit_u8(cb, 0xFF); emit_u8(cb, 0xC1);         // inc r9d (count + 1)
    emit_u8(cb, 0x44); emit_u8(cb, 0x89); emit_u8(cb, 0x88);         // mov [rax+disp32], r9d
    emit_i32(cb, (int32_t)offsetof(Table, array_count));
    emit_u8(cb, 0xE9);                                               // jmp done
    size_t done = cb->len; emit_i32(cb, 0);

    size_t cold = cb->len;                                           // cold: the full helper
    emit_load_vm(st, BARG0);                                         // arg0 = vm
    x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->d));         // arg1 = table
    x86_emit_load_r64_rbp(cb, BARG2, x86_slot_disp(st->a));         // arg2 = value
    emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_append);
    x86_cache_clear(st->cache);

    int32_t rel = (int32_t)cold - (int32_t)(not_table + 4);          // patch cold entries
    memcpy(cb->buf + not_table, &rel, 4);
    rel = (int32_t)cold - (int32_t)(full + 4);
    memcpy(cb->buf + full, &rel, 4);
    rel = (int32_t)cold - (int32_t)(old_n + 4);
    memcpy(cb->buf + old_n, &rel, 4);
    if (new_t) {                                                     // new value maybe tagged
        rel = (int32_t)cold - (int32_t)(new_t + 4);
        memcpy(cb->buf + new_t, &rel, 4);
    }
    rel = (int32_t)cb->len - (int32_t)(done + 4);                    // and the done jump
    memcpy(cb->buf + done, &rel, 4);
}
