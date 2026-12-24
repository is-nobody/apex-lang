// source/jit/x86-64/strict/x86_64_call.c
// Strict-tier calls: direct dispatch and plain-double args
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "jit_ops.h"
#include "vm.h"
#include <stddef.h>
#include "x86_64_emit_base_internal.h"

static void func_emit_post_call_check_forced(X86FuncEmitState* st);

// original helper-wrapper emission, defined further below
static void emit_legacy_builtin_helper(X86FuncEmitState* st, bool async);

// emits an incref of the raw value in src when it is heap-tagged
void emit_arg_incref(X86FuncEmitState* st, int src) {
    CodeBuf* cb = st->cb;
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                             // win64 first integer parameter
#else
    int arg0 = X86_RDI;                                             // sysv first integer parameter
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, src);                        // rdx = raw value (scratch)
    int m = x86_func_mask_reg(st);                                 // mask reg: rbx or r11
    x86_emit_and_r64(cb, X86_RDX, m);                              // rdx &= mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                              // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                          // jne skip (untagged)
    size_t skip_patch = cb->len;                                   // skip jump placeholder
    emit_i32(cb, 0);
    x86_emit_mov_r64_r64(cb, arg0, src);                           // arg0 = raw value
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                    // patch skip jump
}

// loop tier variant: no hoisted registers, mask loads from the pool per site
void emit_arg_incref_loop(CodeBuf* cb, JITContext* ctx, int src) {
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                             // win64 first integer parameter
#else
    int arg0 = X86_RDI;                                             // sysv first integer parameter
#endif
    x86_emit_mov_r64_r64(cb, X86_RDX, src);                        // rdx = raw value (scratch)
    x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_QNAN_MASK);     // r11 = tag mask [rip+pool]
    emit_u8(cb, 0x4C); emit_u8(cb, 0x21); emit_u8(cb, 0xDA);       // and rdx, r11
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                        // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);                          // jne skip (untagged)
    size_t skip_patch = cb->len;                                   // skip jump placeholder
    emit_i32(cb, 0);
    x86_emit_mov_r64_r64(cb, arg0, src);                           // arg0 = raw value
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]
    int32_t skip_rel = (int32_t)cb->len - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                    // patch skip jump
}

// spills every dirty slot before an impending call
void spill_dirty_for_call(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    for (int i = 0; i < XMM_CACHE_REGS; i++) {
        int s = cache->reg_slot[i];                                  // slot held in xmm<i>
        if (s < 0) continue;                                         // empty, skip
        if (!cache->slot_dirty[s]) continue;                         // clean slot, nothing to spill
        if (st->live_out_masks && s < 64 &&
            !x86_slot_live_after(st, st->pc, s) &&                   // dead past the call AND
            !((st->basic_mode || st->needs_cleanup) &&                // walk may still read it:
              ((st->cleanup_keep_mask >> s) & 1ULL)))
            continue;                                               // cleanup-kept slots stay
        int g = (s < JIT_MAX_SLOTS) ? st->slot_pocket_gpr[s] : -1;   // pocket gpr index, or -1
        if (g >= 0) x86_emit_movq_gpr_xmm(cb, x86_gpr_pocket_regs[g], i);  // pocket store
        else        x86_emit_movsd_store(cb, i, x86_slot_disp(s));   // memory store
        cache->slot_dirty[s] = false;
    }
}

// true when this call site must runtime-check its raw args for a strict callee
bool call_targets_strict(X86FuncEmitState* st, int callee) {
    JITContext* ctx = st->ctx;                                       // jit context with tiers
    if (st->is_pure) return false;                                  // strict caller proves numeric args
    if (callee < 0 || callee >= ctx->func_count) return false;      // unknown callee: raw path handles it
    return ctx->strict_pure[callee];                                // callee consumes raw doubles only
}

// emits an is_number test on the raw bits in rax
size_t emit_plain_number_test(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    int m = x86_func_mask_reg(st);                                 // mask reg: rbx or r11
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw bits
    x86_emit_and_r64(cb, X86_RDX, m);                               // rdx &= mask
    x86_emit_cmp_r64(cb, X86_RDX, m);                               // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je rel32 (tagged -> checked)
    size_t at = cb->len;                                              // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// loop tier variant: no hoisted registers, mask loads from the pool per site
size_t emit_plain_number_test_loop(CodeBuf* cb, JITContext* ctx) {
    x86_pool_load_const(cb, ctx, X86_R11, X86_POOL_QNAN_MASK);      // r11 = qnan mask [rip+pool]
    x86_emit_mov_r64_r64(cb, X86_RDX, X86_RAX);                      // rdx = raw bits
    emit_u8(cb, 0x48); emit_u8(cb, 0x21); emit_u8(cb, 0xDA);         // and rdx, r11
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                          // (v & qnan) == qnan?
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je rel32 (tagged -> checked)
    size_t at = cb->len;                                              // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// patches a rel32 jump placeholder to the current code position
void patch_jump_here(CodeBuf* cb, size_t at) {
    int32_t rel = (int32_t)cb->len - (int32_t)(at + 4);              // distance to here
    memcpy(cb->buf + at, &rel, 4);                                   // write the rel32
}

// emits a rel32 conditional branch, returning its placeholder offset
size_t emit_jcc32(CodeBuf* cb, uint8_t jcc) {
    emit_u8(cb, 0x0F);                                               // two-byte opcode prefix
    emit_u8(cb, jcc);                                                // jcc rel32
    size_t at = cb->len;                                             // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// emits a rel32 unconditional jump, returning its placeholder offset
size_t emit_jmp32(CodeBuf* cb) {
    emit_u8(cb, 0xE9);                                               // jmp rel32
    size_t at = cb->len;                                             // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// mov r64, [base + index*8 + disp32] — SIB scale 8 with displacement
void emit_mov_r64_sib_disp(CodeBuf* cb, int dst, int base, int index, int32_t disp) {
    uint8_t rex = 0x48 | ((dst >= 8) ? 0x04 : 0)                     // rex.w (+r)
                        | ((index >= 8) ? 0x02 : 0)                   // (+x)
                        | ((base >= 8) ? 0x01 : 0);                   // (+b)
    emit_u8(cb, rex); emit_u8(cb, 0x8B);
    emit_u8(cb, 0x80 | ((dst & 7) << 3) | 0x04);                     // modrm: disp32, reg, sib
    emit_u8(cb, (3 << 6) | ((index & 7) << 3) | (base & 7));         // sib: scale 8, index, base
    emit_i32(cb, disp);
}

// mov [base + index*8 + disp32], r64 — SIB scale 8 with displacement
void emit_mov_sib_disp_r64(CodeBuf* cb, int base, int index, int src, int32_t disp) {
    uint8_t rex = 0x48 | ((src >= 8) ? 0x04 : 0)                     // rex.w (+r)
                        | ((index >= 8) ? 0x02 : 0)                   // (+x)
                        | ((base >= 8) ? 0x01 : 0);                    // (+b)
    emit_u8(cb, rex); emit_u8(cb, 0x89);
    emit_u8(cb, 0x80 | ((src & 7) << 3) | 0x04);                     // modrm: disp32, reg, sib
    emit_u8(cb, (3 << 6) | ((index & 7) << 3) | (base & 7));         // sib: scale 8, index, base
    emit_i32(cb, disp);
}

#if !defined(_WIN32) && !defined(_WIN64)                             // sysv-only call sites
// lea r64, [base + index*8 + disp32] — SIB scale 8 with displacement
void emit_lea_r64_sib_disp(CodeBuf* cb, int dst, int base, int index, int32_t disp) {
    uint8_t rex = 0x48 | ((dst >= 8) ? 0x04 : 0)                     // rex.w (+r)
                        | ((index >= 8) ? 0x02 : 0)                   // (+x)
                        | ((base >= 8) ? 0x01 : 0);                   // (+b)
    emit_u8(cb, rex); emit_u8(cb, 0x8D);
    emit_u8(cb, 0x80 | ((dst & 7) << 3) | 0x04);                     // modrm: disp32, reg, sib
    emit_u8(cb, (3 << 6) | ((index & 7) << 3) | (base & 7));         // sib: scale 8, index, base
    emit_i32(cb, disp);
}
#endif

// mov r32, [base + disp32] with rex handling for extended registers
void emit_load_r32_base(CodeBuf* cb, int dst, int base, int32_t disp) {
    uint8_t rex = ((dst >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    if (rex) emit_u8(cb, 0x40 | rex);
    emit_u8(cb, 0x8B);                                                // mov r32, m32 (zero extends)
    emit_u8(cb, 0x80 | ((dst & 7) << 3) | (base & 7));
    emit_i32(cb, disp);
}

// mov [base + disp32], r32 with rex handling for extended registers
void emit_store_r32_base(CodeBuf* cb, int base, int src, int32_t disp) {
    uint8_t rex = ((src >= 8) ? 0x04 : 0) | ((base >= 8) ? 0x01 : 0);
    if (rex) emit_u8(cb, 0x40 | rex);
    emit_u8(cb, 0x89);                                                // mov m32, r32
    emit_u8(cb, 0x80 | ((src & 7) << 3) | (base & 7));
    emit_i32(cb, disp);
}

// mov byte [base + disp32], imm8 — bool flag stores
void emit_store_byte_imm(CodeBuf* cb, int base, int32_t disp, uint8_t imm) {
    emit_u8(cb, 0xC6);                                                // mov m8, imm8
    emit_u8(cb, 0x80 | (base & 7));                                  // modrm: disp32, base
    emit_i32(cb, disp);
    emit_u8(cb, imm);
}

// cmp r32, imm8 — sign-extended immediate compare
void emit_cmp_r32_imm8(CodeBuf* cb, int reg, uint8_t imm) {
    emit_u8(cb, 0x83);                                                // cmp r32, imm8 group
    emit_u8(cb, 0xF8 | (reg & 7));                                    // modrm: reg / 7
    emit_u8(cb, imm);
}

// sub r32, imm8 — sign-extended immediate subtract
void emit_sub_r32_imm8(CodeBuf* cb, int reg, uint8_t imm) {
    emit_u8(cb, 0x83);                                                // sub r32, imm8 group
    emit_u8(cb, 0xE8 | (reg & 7));                                    // modrm: reg / 5
    emit_u8(cb, imm);
}

// loads the vm pointer into dst: hoisted frame slot when present, pooled otherwise
void emit_inline_vm_load(CodeBuf* cb, JITContext* ctx, int vm_slot, int dst) {
    if (vm_slot >= 0)                                                 // vm hoisted in the frame?
        x86_emit_load_r64_rbp(cb, dst, x86_slot_disp(vm_slot));       // dst = [rbp+slot]
    else
        x86_pool_load_vm(cb, ctx, dst);                               // mov dst,[rip+pool]; mov dst,[dst]
}

// spills every dirty cache slot to its frame home without touching the tracking
void emit_spill_dirty_only(CodeBuf* cb, const XmmCache* cache) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                        // every cache register
        int s = cache->reg_slot[i];                                  // slot held in xmm<i>
        if (s < 0 || !cache->slot_dirty[s]) continue;                 // empty or clean, skip
        x86_emit_movsd_store(cb, i, x86_slot_disp(s));                // frame[s] = xmm<i>
    }
}

// reloads every mapped cache slot from its frame home
void emit_reload_mappings(CodeBuf* cb, const XmmCache* cache) {
    for (int i = 0; i < XMM_CACHE_REGS; i++) {                        // every cache register
        int s = cache->reg_slot[i];                                  // slot held in xmm<i>
        if (s < 0) continue;                                         // empty, skip
        x86_emit_movsd_load(cb, i, x86_slot_disp(s));                // xmm<i> = frame[s]
    }
}

// emits the shared inline store of one args_stack push
void emit_args_push_store(CodeBuf* cb, int vm_reg, int top_reg, int value_reg) {
    emit_mov_sib_disp_r64(cb, vm_reg, top_reg, value_reg,             // [vm + args_off + top*8] = value
                          (int32_t)offsetof(VM, args_stack));
    emit_u8(cb, 0xFF); emit_u8(cb, 0xC0 | (top_reg & 7));            // inc r32 (args_top++)
    emit_store_r32_base(cb, vm_reg, top_reg,                          // [vm + top_off] = args_top
                        (int32_t)offsetof(VM, args_top));
}

// pushes one raw value (in a volatile gpr) onto the vm args stack
void emit_push_raw_arg(X86FuncEmitState* st, int value_reg) {
    CodeBuf* cb = st->cb;
    JITContext* ctx = st->ctx;
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_mov_r64_r64(cb, X86_RDX, value_reg);                    // win64 arg1 = rdx
    int arg0 = X86_RCX;                                              // win64 arg0 = rcx
#else
    x86_emit_mov_r64_r64(cb, X86_RSI, value_reg);                    // sysv arg1 = rsi
    int arg0 = X86_RDI;                                              // sysv arg0 = rdi
#endif
    if (st->vm_slot >= 0)                                            // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, arg0, x86_slot_disp(st->vm_slot)); // arg0 = [rbp+slot]
    else
        x86_pool_load_vm(cb, ctx, arg0);                             // mov arg0,[rip+pool]; mov arg0,[arg0]
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_push_arg_base);  // call [rip+pool]
}

// pushes count contiguous frame slot values onto the vm args stack in one helper call
void emit_push_args_from_frame(X86FuncEmitState* st, int first, int count) {
    CodeBuf* cb = st->cb;
    JITContext* ctx = st->ctx;
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64 arg0 = rcx
    int arg1 = X86_RDX;                                              // win64 arg1 = rdx
    int arg2 = X86_R8;                                               // win64 arg2 = r8
#else
    int arg0 = X86_RDI;                                              // sysv arg0 = rdi
    int arg1 = X86_RSI;                                              // sysv arg1 = rsi
    int arg2 = X86_RDX;                                              // sysv arg2 = rdx
#endif
    if (st->vm_slot >= 0)                                            // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, arg0, x86_slot_disp(st->vm_slot)); // arg0 = [rbp+slot]
    else
        x86_pool_load_vm(cb, ctx, arg0);                             // mov arg0,[rip+pool]; mov arg0,[arg0]
    x86_emit_lea_r64_base(cb, arg1, X86_RBP, x86_slot_disp(first));  // arg1 = &frame[first]
    x86_emit_mov_r64_imm_short(cb, arg2, (int64_t)count);      // arg2 = value count
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_push_args_base);  // one call for all args
}

// drives the checked dispatch: jit_op_call(vm, &frame[d], func_idx, argc)
// vm_slot >= 0: vm hoisted into that frame slot; -1: pooled double load
void emit_checked_dispatch(CodeBuf* cb, JITContext* ctx,
                                  int func_idx, int argc, int dest_slot, int vm_slot) {
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64 arg0 = rcx
    int arg1 = X86_RDX;                                              // win64 arg1 = rdx
    int arg2 = X86_R8;                                               // win64 arg2 = r8
    int arg3 = X86_R9;                                               // win64 arg3 = r9
#else
    int arg0 = X86_RDI;                                              // sysv arg0 = rdi
    int arg1 = X86_RSI;                                              // sysv arg1 = rsi
    int arg2 = X86_RDX;                                              // sysv arg2 = rdx
    int arg3 = X86_RCX;                                              // sysv arg3 = rcx
#endif
    if (vm_slot >= 0)                                                // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, arg0, x86_slot_disp(vm_slot));     // arg0 = [rbp+slot]
    else
        x86_pool_load_vm(cb, ctx, arg0);                             // mov arg0,[rip+pool]; mov arg0,[arg0]
    x86_emit_lea_r64_base(cb, arg1, X86_RBP, x86_slot_disp(dest_slot));  // arg1 = &frame[d]
    x86_emit_mov_r64_imm_short(cb, arg2, (int64_t)func_idx);   // arg2 = func idx
    x86_emit_mov_r64_imm_short(cb, arg3, (int64_t)argc);       // arg3 = arg count
    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_op_call);    // call [rip+pool]
}

// emits OP_CALL_1 for a function body instruction
static void func_emit_call_1(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    // strict tier with an unproven argument
    if (st->is_pure && x86_tf_needs_check(st, TF_CHK_B)) {
        spill_dirty_for_call(st);                                    // publish every dirty slot
        // no pre-decref here
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));            // xmm0 = arg bits
        x86_emit_movq_rax_xmm(cb, 0);                                // rax = raw arg bits
        x86_cache_clear(cache);                                      // helper clobbers all xmm
        emit_push_raw_arg(st, X86_RAX);                     // push the value (increfs)
        emit_checked_dispatch(cb, st->ctx, st->a, 1, st->d, st->vm_slot);  // checked call
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        func_emit_post_call_check_forced(st);                        // checked path may halt the vm
        x86_cache_put(cache, 0, st->d);                              // xmm0 = result
        return;
    }

    int arg_xmm = cache->slot_reg[st->b];                            // where arg lives now
    spill_dirty_for_call(st);                                        // publish every dirty slot

    if (arg_xmm >= 0 && arg_xmm != 0) {                              // arg cached, not xmm0
        x86_emit_sse66_rr(cb, 0x28, 0, arg_xmm);                     // movapd xmm0, arg_xmm
    } else if (arg_xmm < 0) {                                        // arg not cached
        int g = (st->b >= 0 && st->b < JIT_MAX_SLOTS) ? st->slot_pocket_gpr[st->b] : -1;
        if (g >= 0) x86_emit_movq_xmm_gpr(cb, 0, x86_gpr_pocket_regs[g]);
        else        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));
    }
    x86_cache_clear(cache);                                          // xmm regs clobbered by callee
    if (!st->is_pure)                                                // strict: args are proven plain
        x86_emit_movq_rax_xmm(cb, 0);                               // rax = raw arg bits

    if (call_targets_strict(st, st->a)) {                            // strict callee wants plain doubles
        size_t slow_patch = emit_plain_number_test(st);                      // tagged arg -> checked dispatch
        if ((st->basic_mode || st->needs_cleanup) && !x86_slot_proved_nonref(st, st->d)) { // plain path stores raw:
            x86_func_emit_pre_decref(st);                           // release old dst; the decref call
            x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));      // clobbers args, re-stage from memory
        }
        emit_call_or_self(st, st->a);   // plain number: raw call, no incref
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t done_patch = cb->len;                                 // done jump placeholder
        emit_i32(cb, 0);
        patch_jump_here(cb, slow_patch);                             // slow path starts here
        emit_push_raw_arg(st, X86_RAX);                     // push the tagged value (increfs)
        emit_checked_dispatch(cb, st->ctx, st->a, 1, st->d, st->vm_slot);         // checked call, result in frame[d]
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        func_emit_post_call_check_forced(st);                        // checked path may halt the vm
        patch_jump_here(cb, done_patch);                             // both paths converge
    } else {
        if ((st->basic_mode || st->needs_cleanup) && !x86_slot_proved_nonref(st, st->d)) { // raw result store: the old
            x86_func_emit_pre_decref(st);                           // dst is released here; the decref
            x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));      // clobbers args, re-stage from memory
            x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->b));  // rax = arg bits again
        }
        if (!st->is_pure)                                            // strict: arg is proven plain
            emit_arg_incref(st, X86_RAX);                 // callee owns its arg copy
        emit_call_or_self(st, st->a);   // direct self-call or via table
    }
    x86_cache_put(cache, 0, st->d);                                  // xmm0 = result

    for (int g = 0; g < st->n_pockets; g++) {                        // restore pockets live after call
        int s = st->slot_to_pocket[g];                               // slot held in this pocket
        if (s < 0 || s == st->d) continue;                           // empty or overwritten by result
        if (!x86_slot_live_after(st, st->pc, s)) continue;            // liveness (cfg or linear)
        int x = x86_cache_alloc_excl(cache, cb, -1, -1);             // pick a cache register
        if (x < 0) continue;                                         // register cache full
        x86_emit_movq_xmm_gpr(cb, x, x86_gpr_pocket_regs[g]);        // xmm<x> = pocket gpr
        cache->reg_slot[x] = s;                                      // restore cache mapping
        cache->slot_reg[s] = x;
        cache->slot_dirty[s] = false;
    }
}

// emits OP_CALL_2 for a function body instruction
static void func_emit_call_2(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    // strict tier with an unproven argument
    if (st->is_pure && x86_tf_needs_check(st, TF_CHK_B)) {
        spill_dirty_for_call(st);                                    // publish every dirty slot
        // no pre-decref here
        x86_cache_clear(cache);                                      // helper clobbers all xmm
        emit_push_args_from_frame(st, st->b, 2);                     // push both args (increfed)
        emit_checked_dispatch(cb, st->ctx, st->a, 2, st->d, st->vm_slot);  // checked call
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        func_emit_post_call_check_forced(st);                        // checked path may halt the vm
        x86_cache_put(cache, 0, st->d);                              // xmm0 = result
        return;
    }

    int arg0_xmm = cache->slot_reg[st->b];                           // where arg0 lives
    int arg1_xmm = cache->slot_reg[st->b + 1];                       // where arg1 lives
    spill_dirty_for_call(st);                                        // publish every dirty slot

    if (arg0_xmm >= 0) {                                             // arg0 in cache
        x86_emit_sse66_rr(cb, 0x28, XMM_SCRATCH, arg0_xmm);          // movapd scratch, arg0
    } else {                                                         // arg0 not cached
        int g = (st->b >= 0 && st->b < JIT_MAX_SLOTS) ? st->slot_pocket_gpr[st->b] : -1;
        if (g >= 0) x86_emit_movq_xmm_gpr(cb, XMM_SCRATCH, x86_gpr_pocket_regs[g]);
        else        x86_emit_movsd_load(cb, XMM_SCRATCH, x86_slot_disp(st->b));
    }
    if (arg1_xmm >= 0 && arg1_xmm != 1) {                            // arg1 in cache, not xmm1
        x86_emit_sse66_rr(cb, 0x28, 1, arg1_xmm);                    // movapd xmm1, arg1
    } else if (arg1_xmm < 0) {                                       // arg1 not cached
        int g = (st->b + 1 >= 0 && st->b + 1 < JIT_MAX_SLOTS) ? st->slot_pocket_gpr[st->b + 1] : -1;
        if (g >= 0) x86_emit_movq_xmm_gpr(cb, 1, x86_gpr_pocket_regs[g]);
        else        x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));
    }
    x86_emit_sse66_rr(cb, 0x28, 0, XMM_SCRATCH);                     // arg0 from scratch to xmm0
    x86_cache_clear(cache);                                          // xmm regs clobbered

    if (call_targets_strict(st, st->a)) {                            // strict callee wants plain doubles
        size_t slow_patch;                                           // first failing test lands here
        x86_emit_movq_rax_xmm(cb, 0);                                // rax = raw arg0 bits
        slow_patch = emit_plain_number_test(st);                              // tagged arg0 -> checked dispatch
        size_t slow_patch2;                                          // second test placeholder
        x86_emit_movq_rax_xmm(cb, 1);                                // rax = raw arg1 bits
        slow_patch2 = emit_plain_number_test(st);                             // tagged arg1 -> checked dispatch
        if ((st->basic_mode || st->needs_cleanup) && !x86_slot_proved_nonref(st, st->d)) { // plain path stores raw:
            x86_func_emit_pre_decref(st);                           // release old dst; the decref call
            x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));      // clobbers args, re-stage both
            x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));  // from memory (spilled above)
        }
        emit_call_or_self(st, st->a);   // plain numbers: raw call
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t done_patch = cb->len;                                 // done jump placeholder
        emit_i32(cb, 0);
        patch_jump_here(cb, slow_patch);                             // arg0-tagged path starts here
        patch_jump_here(cb, slow_patch2);                            // arg1-tagged path joins it
        emit_push_args_from_frame(st, st->b, 2);                     // push both args in one call
        emit_checked_dispatch(cb, st->ctx, st->a, 2, st->d, st->vm_slot);         // checked call, result in frame[d]
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        func_emit_post_call_check_forced(st);                        // checked path may halt the vm
        patch_jump_here(cb, done_patch);                             // both paths converge
    } else {
        if ((st->basic_mode || st->needs_cleanup) && !x86_slot_proved_nonref(st, st->d)) { // raw result store: the old
            x86_func_emit_pre_decref(st);                           // dst is released here; the decref
            x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));      // clobbers args, re-stage both
            x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));  // from memory (spilled above)
        }
        if (!st->is_pure) {                                          // strict: args are proven plain
            x86_emit_movq_rax_xmm(cb, 0);                            // rax = raw arg0 bits
            emit_arg_incref(st, X86_RAX);                            // callee owns its arg0 copy
            x86_emit_movq_rax_xmm(cb, 1);                            // rax = raw arg1 bits
            emit_arg_incref(st, X86_RAX);                            // callee owns its arg1 copy
        }
        emit_call_or_self(st, st->a);   // direct self-call or via table
    }
    x86_cache_put(cache, 0, st->d);                                  // xmm0 = result

    for (int g = 0; g < st->n_pockets; g++) {                        // restore pockets live after call
        int s = st->slot_to_pocket[g];
        if (s < 0 || s == st->d) continue;
        if (!x86_slot_live_after(st, st->pc, s)) continue;            // liveness (cfg or linear)
        int x = x86_cache_alloc_excl(cache, cb, -1, -1);
        if (x < 0) continue;
        x86_emit_movq_xmm_gpr(cb, x, x86_gpr_pocket_regs[g]);
        cache->reg_slot[x] = s;
        cache->slot_reg[s] = x;
        cache->slot_dirty[s] = false;
    }
}

// emits OP_CALL_0 for a function body instruction
static void func_emit_call_0(X86FuncEmitState* st) {
    x86_func_flush_live(st);                                       // spill live slots before call
    if ((st->basic_mode || st->needs_cleanup) &&                    // raw result store: the old
        !x86_slot_proved_nonref(st, st->d))                         // dst is released here (no args)
        x86_func_emit_pre_decref(st);
    emit_call_or_self(st, st->a);   // direct self-call or via table
    x86_cache_put(st->cache, 0, st->d);                              // xmm0 = result
}

// emits OP_RETURN / OP_RETURN_NUM / OP_RETURN_BOOL / OP_RETURN_NUM_IMM / OP_RETURN_NONE
static void func_emit_return(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    if (st->needs_cleanup) {                                         // stage value, jump to cleanup
        if (st->live_out_masks) {                                 // pure tier: publish only
            uint64_t keep = st->cleanup_keep_mask;                // what the exit walk reads
            if (st->d >= 0 && st->d < 64) keep |= 1ULL << st->d;   // plus the returned value
            x86_cache_flush_keep(cache, cb, keep);                // (its frame copy is reloaded)
        } else {
            x86_cache_flush(cache, cb);                           // frame must hold the value
        }
        switch (st->op) {
            case OP_RETURN:                                          // return slot value
            case OP_RETURN_NUM:                                      // return number from register
            case OP_RETURN_BOOL: {                                   // return bool from register
                x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d)); // rax = frame[d]
                if (st->op == OP_RETURN) {                           // any type may be tagged
                    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->ret_slot)); // stage first
                    if (x86_slot_proved_nonref(st, st->d)) break;    // plain value: no incref
                    if (st->ret_transfer_mask && st->d >= 0 &&
                        st->d < 64 && (st->ret_transfer_mask >> st->d) & 1ULL)
                        break;                                       // ref transfers to caller
                    // inline tag test: plain numbers skip the incref call
                    int m = x86_func_mask_reg(st);                  // mask reg: rbx or r11
                    x86_emit_and_r64(cb, X86_RAX, m);                 // rax = v & mask
                    x86_emit_cmp_r64(cb, X86_RAX, m);                 // (v & qnan) == qnan?
                    emit_u8(cb, 0x0F); emit_u8(cb, 0x85);            // jne .done (untagged)
                    size_t done_patch = cb->len;                      // rare incref path
                    emit_i32(cb, 0);
                    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->d)); // arg0 = value
                    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // incref
                    int32_t done_rel = (int32_t)cb->len - (int32_t)(done_patch + 4);
                    memcpy(cb->buf + done_patch, &done_rel, 4);       // patch done jump
                    break;                                            // already staged above
                }
                x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->ret_slot)); // stage
                break;
            }
            case OP_RETURN_NUM_IMM: {                                // return number immediate
                double dv = (double)(int64_t)st->a;                  // immediate as double
                uint64_t bits; memcpy(&bits, &dv, 8);                // raw bits
                x86_emit_movabs_rax(cb, bits);                       // rax = bits
                x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->ret_slot));
                break;
            }
            case OP_RETURN_NONE: {                                   // return none, no value
                x86_emit_movabs_rax(cb, X86_NONE_BITS);              // rax = none bits
                x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->ret_slot));
                break;
            }
            default: break;
        }
        x86_cache_clear(cache);                                      // no state survives the jump
        emit_u8(cb, 0xE9);                                           // jmp cleanup
        if (st->n_ret_fixups >= st->range_size)                    // one per pc is the hard bound
            JIT_FATAL("return fixup overflow in function %d", st->func_idx);
        st->ret_fixup_at[st->n_ret_fixups++] = cb->len;              // patch once cleanup exists
        emit_i32(cb, 0);                                             // rel32 placeholder
        st->did_flush = true;                                        // suppress merge flush
        return;
    }

    switch (st->op) {
        case OP_RETURN:                                              // return slot value
        case OP_RETURN_NUM:                                          // return number from register
        case OP_RETURN_BOOL: {                                       // return bool from register
            int xa = x86_cache_load(cache, cb, st->d);               // load return value
            if (xa < 0) xa = 0;                                      // fall back to xmm0
            if (xa != 0) x86_emit_sse66_rr(cb, 0x28, 0, xa);         // movapd xmm0, xa
            break;
        }
        case OP_RETURN_NUM_IMM: {                                    // return number immediate
            int imm_idx = -1;                                        // index into the rip pool
            for (int i = 0; i < st->func_n_imms; i++)
                if (st->func_imms[i] == st->a) { imm_idx = i; break; }
            if (imm_idx >= 0) {
                size_t at = x86_emit_movsd_load_rip(cb, 0);          // movsd xmm0, [rip+disp32]
                x86_func_rip_fixup(st, at, imm_idx);
            } else {
                x86_emit_load_double_imm(cb, 0, st->a);              // not pooled
            }
            break;
        }
        case OP_RETURN_NONE: {                                       // return none, no value
            x86_emit_movabs_rax(cb, X86_NONE_BITS);                  // rax = none bit pattern
            x86_emit_movq_xmm_rax(cb, 0);                            // raw bits survive compiled callers
            break;
        }
        default: break;
    }
    x86_cache_clear(cache);                                          // clear state on exit
    st->did_flush = true;                                            // suppress merge flush
}

// emits OP_PUSH_ARG for a non-strict-pure function body instruction
static void func_emit_push_arg(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    JITContext* ctx = st->ctx;                                       // jit context with the pool
    size_t tagged_at = 0;                                            // tagged-value branch

    emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);              // rax = vm
    emit_load_r32_base(cb, X86_RCX, X86_RAX,                         // ecx = args_top
                       (int32_t)offsetof(VM, args_top));
    emit_cmp_r32_imm8(cb, X86_RCX, VM_MAX_ARGS_STACK);               // cmp ecx, 64
    size_t overflow_at = emit_jcc32(cb, 0x83);                       // jae .cold (overflow)

    int xv = (st->d >= 0 && st->d < JIT_MAX_SLOTS)                  // value's cache home
             ? st->cache->slot_reg[st->d] : -1;
    if (xv >= 0)
        x86_emit_movq_gpr_xmm(cb, X86_R10, xv);                     // r10 = current value
    else
        x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->d));   // r10 = frame[d]

    if (!x86_slot_proved_nonref(st, st->d)) {                       // may hold a heap ref
        int m = x86_func_mask_reg(st);                              // mask reg: rbx or r11
        x86_emit_mov_r64_r64(cb, X86_RDX, X86_R10);                  // rdx = value copy
        x86_emit_and_r64(cb, X86_RDX, m);                            // rdx &= mask
        x86_emit_cmp_r64(cb, X86_RDX, m);                            // (v & qnan) == qnan?
        tagged_at = emit_jcc32(cb, 0x84);                           // je .cold (tagged)
    }

    // .store (fall-through): args_stack[args_top] = r10, args_top++
    emit_args_push_store(cb, X86_RAX, X86_RCX, X86_R10);
    size_t done_at = emit_jmp32(cb);                                 // jmp .done

    // .cold: sync dirty slots, call the original push helper, rebuild mappings
    patch_jump_here(cb, overflow_at);                                // jae lands here
    if (tagged_at) patch_jump_here(cb, tagged_at);                    // je lands here too
    emit_spill_dirty_only(cb, st->cache);                            // helper reads memory
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64 arg0 = rcx
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d));        // win64 arg1 = frame[d]
#else
    int arg0 = X86_RDI;                                              // sysv arg0 = rdi
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(st->d));        // sysv arg1 = frame[d]
#endif
    if (st->vm_slot >= 0)                                            // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, arg0, x86_slot_disp(st->vm_slot)); // arg0 = [rbp+slot]
    else
        x86_pool_load_vm(cb, st->ctx, arg0);                        // mov arg0,[rip+pool]; mov arg0,[arg0]

    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_push_arg_base);  // call [rip+pool]
    emit_reload_mappings(cb, st->cache);                             // restore clobbered homes
    patch_jump_here(cb, done_at);                                     // .done: hot state intact
}

// emits the args_stack pop after a direct builtin call
static void emit_builtin_pop_decrefs(X86FuncEmitState* st, CodeBuf* cb,
                                     const int* arg_slot, bool known_args) {
    JITContext* ctx = st->ctx;                                       // jit context with the pool
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64: value_decref arg
#else
    int arg0 = X86_RDI;                                              // sysv: value_decref arg
#endif
    for (int i = 0; i < st->b; i++) {                                // release every arg:
        if (known_args && arg_slot[i] >= 0 && arg_slot[i] < JIT_MAX_SLOTS &&
            x86_slot_proved_nonref(st, arg_slot[i]))                 // proven plain:
            continue;                                                // took no reference
        emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);          // rax = vm (call clobbered)
        emit_load_r32_base(cb, X86_RCX, X86_RAX,                      // ecx = args_top
                           (int32_t)offsetof(VM, args_top));
        emit_mov_r64_sib_disp(cb, X86_RDX, X86_RAX, X86_RCX,          // rdx = arg i
                              (int32_t)offsetof(VM, args_stack) - 8 * st->b + 8 * i);
        x86_emit_mov_r64_r64(cb, arg0, X86_RDX);                      // stage for the call
        int m = x86_func_mask_reg(st);                               // rbx (or r11 reloaded)
        x86_emit_and_r64(cb, X86_RDX, m);                            // rdx &= mask
        x86_emit_cmp_r64(cb, X86_RDX, m);                            // tagged?
        size_t skip_at = emit_jcc32(cb, 0x85);                        // jne .skip (plain)
        x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);  // release arg
        patch_jump_here(cb, skip_at);                                 // .skip:
    }
    emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);               // rax = vm
    emit_load_r32_base(cb, X86_RCX, X86_RAX,                         // ecx = args_top
                       (int32_t)offsetof(VM, args_top));
    emit_sub_r32_imm8(cb, X86_RCX, (uint8_t)st->b);                  // ecx -= argc
    emit_store_r32_base(cb, X86_RAX, X86_RCX,                        // [vm+top] = ecx
                        (int32_t)offsetof(VM, args_top));
}

// emits OP_CALL_BUILTIN / OP_ASYNC_CALL_BUILTIN for a non-strict-pure function body instruction
static void func_emit_builtin_call(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    JITContext* ctx = st->ctx;                                       // jit context with the pool
    bool async = (st->op == OP_ASYNC_CALL_BUILTIN);                  // async variant toggles builtin_async
    x86_func_flush_live(st);                                       // spill live slots before the call

    // emit-time resolution: the name constant and its module entry are fixed
    const char* bname = NULL;                                        // builtin name string
    JitBuiltinEntryFn entry = NULL;                                  // module dispatcher
    if (st->a >= 0 && st->a < st->chunk->const_count &&              // name index in range
        st->chunk->constants[st->a].type == CONST_STRING) {          // pooled string constant
        bname = st->chunk->constants[st->a].string_value;            // stable for the chunk's life
        if (bname) entry = jit_builtin_module_entry(bname);           // NULL = plain builtin name
    }

    if (!bname || st->b < 1 || st->b > 8) {                          // malformed site: keep wrapper
        emit_legacy_builtin_helper(st, async);                       // original helper emission
        goto reload_dest;                                            // shared result tail
    }

    // source slots of the st->b PUSH_ARG instructions that must precede this call
    int  arg_slot[8];                                                // PUSH_ARG source slots
    bool known_args = true;                                         // defensive: all must be PUSH_ARG
    for (int i = 0; i < st->b; i++) {
        int ppc = st->pc - st->b + i;                                // candidate push pc
        if (ppc < st->start || ppc >= st->end ||
            st->chunk->code[ppc].opcode != OP_PUSH_ARG) {
            known_args = false;                                     // shape mismatch: test all
            break;
        }
        arg_slot[i] = st->chunk->code[ppc].operands[0];              // pushed value's slot
    }

#if defined(_WIN32) || defined(_WIN64)
    // win64: the fifth argument would land on the stack
    JitBuiltinInplaceFn fast_fn = &jit_call_builtin_inplace;
#else
    // sysv: the module entry directly when resolved, generic dispatcher otherwise
    JitBuiltinEntryFn fast_fn = entry ? entry : &vm_call_builtin;
#endif

    emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);              // rax = vm
    int m = x86_func_mask_reg(st);                                 // mask reg: rbx or r11

    // module-direct dispatch must still honour an installed host hook
    size_t hook_at = 0;                                              // hook branch placeholder
    if (entry) {                                                     // direct module call?
        x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,                 // rdx = vm->c_function_dispatch
                               (int32_t)offsetof(VM, c_function_dispatch));
        x86_emit_test_r64(cb, X86_RDX, X86_RDX);                     // hook installed?
        hook_at = emit_jcc32(cb, 0x85);                              // jnz .slow (generic path)
    }

    // release the old destination before the call overwrites it (helper contract)
    if (!x86_slot_proved_nonref(st, st->d)) {                        // maybe a heap ref
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d));    // rdx = old dst
        x86_emit_and_r64(cb, X86_RDX, m);                            // rdx &= mask
        x86_emit_cmp_r64(cb, X86_RDX, m);                            // (v & qnan) == qnan?
        size_t decskip_at = emit_jcc32(cb, 0x85);                    // jne .keep (plain old)
        x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->d));    // arg0 = old dst (reload:
        x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&value_decref);  // test masked it)
        patch_jump_here(cb, decskip_at);                              // .keep: staged call args
    }

    // stage (vm, name, argc, args, result) and dispatch
    emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);              // rax = vm
    emit_load_r32_base(cb, X86_RCX, X86_RAX,                         // ecx = args_top
                       (int32_t)offsetof(VM, args_top));
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);                      // arg0 = vm
    x86_emit_movabs_r64(cb, X86_RDX, (uint64_t)(uintptr_t)bname);    // arg1 = name
    emit_u8(cb, 0x41); emit_u8(cb, 0xB8); emit_u32(cb, (uint32_t)st->b);  // arg2 (r8d) = argc
    x86_emit_lea_r64_base(cb, X86_R9, X86_RBP, x86_slot_disp(st->d)); // arg3 = &frame[d]
#else
    x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);                      // arg0 = vm
    x86_emit_movabs_r64(cb, X86_RSI, (uint64_t)(uintptr_t)bname);    // arg1 = name
    emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->b);                // arg2 (edx) = argc
    emit_lea_r64_sib_disp(cb, X86_RCX, X86_RAX, X86_RCX,             // arg3 = &args_stack[top-argc]
                          (int32_t)offsetof(VM, args_stack) - 8 * st->b);
    x86_emit_lea_r64_base(cb, X86_R8, X86_RBP, x86_slot_disp(st->d)); // arg4 = &frame[d]
#endif

    if (async)                                                       // signal async intent
        emit_store_byte_imm(cb, X86_RAX, (int32_t)offsetof(VM, builtin_async), 1);

    x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)fast_fn);          // call [rip+pool]

    if (async) {                                                     // clear the signal again
        emit_inline_vm_load(cb, ctx, st->vm_slot, X86_RAX);          // rax = vm (call clobbered)
        emit_store_byte_imm(cb, X86_RAX, (int32_t)offsetof(VM, builtin_async), 0);
    }

    emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                            // test eax, eax
    size_t fail_at = emit_jcc32(cb, 0x84);                           // jz .fail

    // pop the argument region: tagged args release their pushed references
    emit_builtin_pop_decrefs(st, cb, arg_slot, known_args);
    size_t done_at = emit_jmp32(cb);                                 // jmp .done

    patch_jump_here(cb, fail_at);                                    // .fail starts here
    emit_builtin_pop_decrefs(st, cb, arg_slot, known_args);          // release args too
    x86_emit_movabs_rax(cb, X86_NONE_BITS);                          // rax = none bit pattern
    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d));       // frame[d] = none
    size_t done2_at = emit_jmp32(cb);                                 // jmp .done

    // .slow: the original wrapper helper handles host hooks and async shapes
    if (entry)                                                       // patch the hook branch
        patch_jump_here(cb, hook_at);
    emit_legacy_builtin_helper(st, async);                           // original emission body
    patch_jump_here(cb, done_at);                                    // .done: both paths meet
    patch_jump_here(cb, done2_at);

reload_dest:                                                          // result now lives in frame[d]
    int xd = x86_cache_alloc_excl(st->cache, cb, -1, -1);
    if (xd >= 0) {
        x86_emit_movsd_load(cb, xd, x86_slot_disp(st->d));           // xmm<xd> = frame[d]
        x86_cache_put(st->cache, xd, st->d);                         // cache as dest
    }
}

// original helper-wrapper emission for OP_CALL_BUILTIN / OP_ASYNC_CALL_BUILTIN
static void emit_legacy_builtin_helper(X86FuncEmitState* st, bool async) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64 arg0 = rcx
    emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->a);                // win64 arg1 (edx) = name_idx
    emit_u8(cb, 0x41); emit_u8(cb, 0xB8);                            // win64 arg2 (r8d) = arg_count
    emit_u32(cb, (uint32_t)st->b);
    x86_emit_lea_r64_base(cb, X86_R9, X86_RBP, x86_slot_disp(st->d));// win64 arg3 = &frame[d]
#else
    int arg0 = X86_RDI;                                              // sysv arg0 = rdi
    emit_u8(cb, 0xBE); emit_u32(cb, (uint32_t)st->a);                // sysv arg1 (esi) = name_idx
    emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->b);                // sysv arg2 (edx) = arg_count
    x86_emit_lea_r64_base(cb, X86_RCX, X86_RBP, x86_slot_disp(st->d));// sysv arg3 = &frame[d]
#endif
    if (st->vm_slot >= 0)                                            // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, arg0, x86_slot_disp(st->vm_slot)); // arg0 = [rbp+slot]
    else
        x86_pool_load_vm(cb, st->ctx, arg0);                        // mov arg0,[rip+pool]; mov arg0,[arg0]

    uint64_t helper = async
        ? (uint64_t)(uintptr_t)&jit_async_call_builtin_store
        : (uint64_t)(uintptr_t)&jit_call_builtin_store;
    x86_pool_call_fn(cb, st->ctx, helper);                           // call [rip+pool]
}

// emits a vm->running check after a call inside a basic-tier function
static void func_emit_post_call_check(X86FuncEmitState* st) {
    if (!st->basic_mode) return;                                    // pure tier keeps its shape
    func_emit_post_call_check_forced(st);                           // shared checked body
}

// emits a vm->running check regardless of tier; bail-outs need the cleanup epilogue
static void func_emit_post_call_check_forced(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;
    if (st->vm_slot >= 0)                                            // vm cached in the frame?
        x86_emit_load_r64_rbp(cb, X86_RAX, x86_slot_disp(st->vm_slot)); // rax = [rbp+slot]
    else
        x86_pool_load_vm(cb, st->ctx, X86_RAX);                      // mov rax,[rip+pool]; mov rax,[rax]
    emit_u8(cb, 0x80); emit_u8(cb, 0xB8);                           // cmp byte [rax+disp32], 0
    emit_i32(cb, (int32_t)offsetof(VM, running));                   // offset of the running flag
    emit_u8(cb, 0x00);                                              // compare against zero
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                           // je rel32 (bail)
    if (st->n_bail_fixups >= st->range_size)                       // one per pc is the hard bound
        JIT_FATAL("bail fixup overflow in function %d", st->func_idx);
    st->bail_fixup_at[st->n_bail_fixups++] = cb->len;               // patched at cleanup emission
    emit_i32(cb, 0);                                                // rel32 placeholder
}

// true when a raw-path callee can never clear vm->running
static bool callee_cannot_halt(X86FuncEmitState* st, int callee) {
    if (!st->basic_mode) return false;                              // pure tier keeps its shape
    JITContext* ctx = st->ctx;
    if (callee < 0 || callee >= ctx->func_count) return false;      // unknown: stay safe
    return ctx->pure[callee] && ctx->has_native[callee];           // emitted pure callee
}

// function body dispatch for the call/return category
void x86_func_emit_call(X86FuncEmitState* st) {
    switch (st->op) {
        case OP_CALL_0:                                             // zero-arg call
            if (st->basic_mode && x86_func_call_needs_check(st)) {  // no native entry?
                x86_func_emit_call_checked(st, 0);                  // checked coroutine path
                break;
            }
            func_emit_call_0(st);
            if (!callee_cannot_halt(st, st->a))                     // pure callee can't halt
                func_emit_post_call_check(st);
            break;
        case OP_CALL_1:                                             // one-arg call
            if (st->basic_mode && x86_func_call_needs_check(st)) {  // strict or interpreted callee
                x86_func_emit_call_checked(st, 1);                  // runtime-checked args
                break;
            }
            func_emit_call_1(st);
            if (!callee_cannot_halt(st, st->a))                     // pure callee can't halt
                func_emit_post_call_check(st);
            break;
        case OP_CALL_2:                                             // two-arg call
            if (st->basic_mode && x86_func_call_needs_check(st)) {  // strict or interpreted callee
                x86_func_emit_call_checked(st, 2);                  // runtime-checked args
                break;
            }
            func_emit_call_2(st);
            if (!callee_cannot_halt(st, st->a))                     // pure callee can't halt
                func_emit_post_call_check(st);
            break;
        case OP_PUSH_ARG: func_emit_push_arg(st); break;             // push arg for builtin call
        case OP_CALL_BUILTIN:                                        // builtin call
        case OP_ASYNC_CALL_BUILTIN:                                  // async builtin call
            func_emit_builtin_call(st);
            func_emit_post_call_check(st); break;                    // os.exit stops the vm
        case OP_RETURN: case OP_RETURN_NUM: case OP_RETURN_BOOL:
        case OP_RETURN_NUM_IMM: case OP_RETURN_NONE:
            func_emit_return(st);                                    // shared return logic
            if (!st->needs_cleanup)                                 // cleanup path owns the epilogue
                emit_leave_ret(st->cb, st->abi, st->base_frame);     // leave; ret
            break;
        default:
            JIT_FATAL("call category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}

// pushes one loop-frame slot value onto the vm args stack
static void emit_push_frame_arg(X86LoopBodyState* st, int slot) {
    CodeBuf* cb = st->cb;
#if defined(_WIN32) || defined(_WIN64)
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(slot));        // win64 arg1 = rdx
    int arg0 = X86_RCX;                                             // win64 arg0 = rcx
#else
    x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(slot));        // sysv arg1 = rsi
    int arg0 = X86_RDI;                                             // sysv arg0 = rdi
#endif
    x86_pool_load_vm(cb, st->ctx, arg0);                            // arg0 = vm (pool double load)
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_push_arg_base);  // call [rip+pool]
}

// pushes count contiguous loop-frame slot values onto the vm args stack in one helper call
static void emit_push_frame_args(X86LoopBodyState* st, int first, int count) {
    CodeBuf* cb = st->cb;
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                             // win64 arg0 = rcx
    int arg1 = X86_RDX;                                             // win64 arg1 = rdx
    int arg2 = X86_R8;                                              // win64 arg2 = r8
#else
    int arg0 = X86_RDI;                                             // sysv arg0 = rdi
    int arg1 = X86_RSI;                                             // sysv arg1 = rsi
    int arg2 = X86_RDX;                                             // sysv arg2 = rdx
#endif
    x86_pool_load_vm(cb, st->ctx, arg0);                            // arg0 = vm (pool double load)
    x86_emit_lea_r64_base(cb, arg1, X86_RBP, x86_slot_disp(first)); // arg1 = &frame[first]
    x86_emit_mov_r64_imm_short(cb, arg2, (int64_t)count);     // arg2 = value count
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_push_args_base);  // one call for all args
}

// records a vm->running bail-out to the loop's exit stub
static void loop_call_running_check(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;
    x86_pool_load_vm(cb, st->ctx, X86_RAX);                         // rax = ctx->vm (pool double load)
    emit_u8(cb, 0x80); emit_u8(cb, 0xB8);                           // cmp byte [rax+disp32], 0
    emit_i32(cb, (int32_t)offsetof(VM, running));                   // offset of the running flag
    emit_u8(cb, 0x00);                                              // compare against zero
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                           // je rel32 (bail)
    if (st->info->n_bail_patches >= st->ctx->chunk->code_count)     // one per pc is the hard bound
        JIT_FATAL("bail fixup overflow in loop at pc=%d", st->pc);
    st->info->bail_patch_at[st->info->n_bail_patches++] = cb->len;  // patched once the exit is known
    emit_i32(cb, 0);                                                // rel32 placeholder
}

// loop tier: emits the args_stack pop after a direct builtin call
static void emit_loop_builtin_pop_decrefs(X86LoopBodyState* st, CodeBuf* cb) {
#if defined(_WIN32) || defined(_WIN64)
    int arg0 = X86_RCX;                                              // win64: value_decref arg
#else
    int arg0 = X86_RDI;                                              // sysv: value_decref arg
#endif
    // the decref calls clobber the frame register: bracket the whole pop
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    for (int i = 0; i < st->b; i++) {                                // release every arg
        x86_pool_load_vm(cb, st->ctx, X86_RAX);                      // rax = vm (call clobbered)
        emit_load_r32_base(cb, X86_RCX, X86_RAX,                    // ecx = args_top
                           (int32_t)offsetof(VM, args_top));
        emit_mov_r64_sib_disp(cb, X86_RDX, X86_RAX, X86_RCX,          // rdx = arg i
                              (int32_t)offsetof(VM, args_stack) - 8 * st->b + 8 * i);
        x86_emit_mov_r64_r64(cb, arg0, X86_RDX);                      // stage for the call
        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);  // r11 = tag mask
        x86_emit_and_r64(cb, X86_RDX, X86_R11);                      // rdx &= mask
        x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                      // tagged?
        size_t skip_at = emit_jcc32(cb, 0x85);                        // jne .skip (plain)
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // release arg
        patch_jump_here(cb, skip_at);                                 // .skip:
    }
    x86_pool_load_vm(cb, st->ctx, X86_RAX);                          // rax = vm
    emit_load_r32_base(cb, X86_RCX, X86_RAX,                         // ecx = args_top
                       (int32_t)offsetof(VM, args_top));
    emit_sub_r32_imm8(cb, X86_RCX, (uint8_t)st->b);                  // ecx -= argc
    emit_store_r32_base(cb, X86_RAX, X86_RCX,                        // [vm+top] = ecx
                        (int32_t)offsetof(VM, args_top));
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
}

// loop body dispatch for call opcodes
void x86_loop_emit_call(X86LoopBodyState* st) {
    if (st->save_slot < 0)                                           // helper needs a spill slot
        JIT_FATAL("no save slot for CALL (pc=%d op=%d)", st->pc, st->op);
    CodeBuf* cb = st->cb;                                            // destination code buffer

    // OP_PUSH_ARG — hot path: inline args_stack push, no helper call and no cache flush
    if (st->op == OP_PUSH_ARG) {
        x86_pool_load_vm(cb, st->ctx, X86_RAX);                     // rax = vm (pool double load)
        emit_load_r32_base(cb, X86_RCX, X86_RAX,                     // ecx = args_top
                           (int32_t)offsetof(VM, args_top));
        emit_cmp_r32_imm8(cb, X86_RCX, VM_MAX_ARGS_STACK);           // cmp ecx, 64
        size_t overflow_at = emit_jcc32(cb, 0x83);                  // jae .cold (overflow)

        int xv = (st->d >= 0 && st->d < JIT_MAX_SLOTS)               // value's cache home
                 ? st->cache->slot_reg[st->d] : -1;
        if (xv >= 0)
            x86_emit_movq_gpr_xmm(cb, X86_R10, xv);                 // r10 = current value
        else
            x86_emit_load_r64_rbp(cb, X86_R10, x86_slot_disp(st->d)); // r10 = frame[d]

        x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);  // r11 = tag mask
        x86_emit_mov_r64_r64(cb, X86_RDX, X86_R10);                  // rdx = value copy
        x86_emit_and_r64(cb, X86_RDX, X86_R11);                      // rdx &= mask
        x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                      // (v & qnan) == qnan?
        size_t tagged_at = emit_jcc32(cb, 0x84);                    // je .cold (tagged)

        emit_args_push_store(cb, X86_RAX, X86_RCX, X86_R10);         // args_stack[top] = r10
        size_t done_at = emit_jmp32(cb);                             // jmp .done

        // .cold: sync dirty slots, save the frame register, call the helper
        patch_jump_here(cb, overflow_at);                            // jae lands here
        patch_jump_here(cb, tagged_at);                              // je lands here too
        emit_spill_dirty_only(cb, st->cache);                        // helper reads memory
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    #if defined(_WIN32) || defined(_WIN64)
        x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d));       // win64 arg1 = frame[d]
        int arg0 = X86_RCX;                                             // win64 arg0 = rcx
    #else
        x86_emit_load_r64_rbp(cb, X86_RSI, x86_slot_disp(st->d));       // sysv arg1 = frame[d]
        int arg0 = X86_RDI;                                             // sysv arg0 = rdi
    #endif
        x86_pool_load_vm(cb, st->ctx, arg0);                            // arg0 = vm (pool double load)
        x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&jit_push_arg_base);  // call [rip+pool]
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        emit_reload_mappings(cb, st->cache);                          // restore clobbered homes
        patch_jump_here(cb, done_at);                                  // .done: hot state intact
        return;
    }

    // OP_CALL_BUILTIN / OP_ASYNC_CALL_BUILTIN — fast path mirrors the function tier
    if (st->op == OP_CALL_BUILTIN || st->op == OP_ASYNC_CALL_BUILTIN) {
        bool async = (st->op == OP_ASYNC_CALL_BUILTIN);
        x86_cache_flush(st->cache, cb);                               // spill+clear (call upcoming)

        // emit-time resolution of the name constant and module entry
        const char* bname = NULL;                                    // builtin name string
        JitBuiltinEntryFn entry = NULL;                              // module dispatcher
        if (st->a >= 0 && st->a < st->chunk->const_count &&          // name index in range
            st->chunk->constants[st->a].type == CONST_STRING) {      // pooled string constant
            bname = st->chunk->constants[st->a].string_value;       // stable for the chunk's life
            if (bname) entry = jit_builtin_module_entry(bname);       // NULL = plain builtin name
        }

        size_t slow_at[9];                                            // branches into the wrapper
        int n_slow = 0;                                              // number recorded so far
        if (bname && st->b >= 1 && st->b <= 8) {                     // fast path applies
#if defined(_WIN32) || defined(_WIN64)
            JitBuiltinInplaceFn fast_fn = &jit_call_builtin_inplace;   // 4-arg shim (win64)
#else
            JitBuiltinEntryFn fast_fn = entry ? entry : &vm_call_builtin;  // sysv direct
#endif
            x86_pool_load_vm(cb, st->ctx, X86_RAX);                 // rax = vm (pool double load)
            x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);  // r11 = tag mask

            if (entry) {                                             // direct module call?
                x86_emit_load_r64_base(cb, X86_RDX, X86_RAX,         // rdx = c_function_dispatch
                                       (int32_t)offsetof(VM, c_function_dispatch));
                x86_emit_test_r64(cb, X86_RDX, X86_RDX);             // hook installed?
                slow_at[n_slow++] = emit_jcc32(cb, 0x85);            // jnz .slow (generic path)
            }

            // save the frame register first
            x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));

            // release the old destination before the call overwrites it
            x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d)); // rdx = old dst
            x86_emit_and_r64(cb, X86_RDX, X86_R11);                  // rdx &= mask
            x86_emit_cmp_r64(cb, X86_RDX, X86_R11);                  // (v & qnan) == qnan?
            size_t decskip_at = emit_jcc32(cb, 0x85);                // jne .keep (plain old)
            x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->d)); // arg0 = old dst (reload:
            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // test masked it)
            patch_jump_here(cb, decskip_at);                          // .keep: staged call args

            // the decref call above clobbered the volatile registers
            x86_pool_load_vm(cb, st->ctx, X86_RAX);                 // rax = vm
            emit_load_r32_base(cb, X86_RCX, X86_RAX,                 // ecx = args_top
                               (int32_t)offsetof(VM, args_top));
        #if defined(_WIN32) || defined(_WIN64)
            x86_emit_mov_r64_r64(cb, X86_RCX, X86_RAX);               // arg0 = vm
            x86_loop_mov_imm64(st, X86_RDX, (uint64_t)(uintptr_t)bname);  // arg1 = name (staged?)
            emit_u8(cb, 0x41); emit_u8(cb, 0xB8); emit_u32(cb, (uint32_t)st->b);  // arg2 (r8d) = argc
            x86_emit_lea_r64_base(cb, X86_R9, X86_RBP, x86_slot_disp(st->d));   // arg3 = &frame[d]
        #else
            x86_emit_mov_r64_r64(cb, X86_RDI, X86_RAX);               // arg0 = vm
            x86_loop_mov_imm64(st, X86_RSI, (uint64_t)(uintptr_t)bname);       // arg1 = name (staged?)
            emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->b);         // arg2 (edx) = argc
            emit_lea_r64_sib_disp(cb, X86_RCX, X86_RAX, X86_RCX,     // arg3 = &args_stack[top-argc]
                                  (int32_t)offsetof(VM, args_stack) - 8 * st->b);
            x86_emit_lea_r64_base(cb, X86_R8, X86_RBP, x86_slot_disp(st->d));  // arg4 = &frame[d]
        #endif

            if (async)                                               // signal async intent
                emit_store_byte_imm(cb, X86_RAX, (int32_t)offsetof(VM, builtin_async), 1);

            x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)fast_fn);  // call [rip+pool]

            if (async) {                                              // clear the signal again
                x86_pool_load_vm(cb, st->ctx, X86_RAX);               // rax = vm (clobbered)
                emit_store_byte_imm(cb, X86_RAX, (int32_t)offsetof(VM, builtin_async), 0);
            }
            x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));

            emit_u8(cb, 0x85); emit_u8(cb, 0xC0);                    // test eax, eax
            size_t fail_at = emit_jcc32(cb, 0x84);                   // jz .fail

            // pop the argument region: tagged args release their pushed references
            emit_loop_builtin_pop_decrefs(st, cb);
            size_t done_at = emit_jmp32(cb);                          // jmp .done

            patch_jump_here(cb, fail_at);                              // .fail starts here
            emit_loop_builtin_pop_decrefs(st, cb);                    // release args too
            x86_emit_movabs_rax(cb, X86_NONE_BITS);                  // rax = none bits
            x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(st->d)); // frame[d] = none
            size_t done2_at = emit_jmp32(cb);                          // jmp .done
            (void)done2_at;                                          // patched below

            // .slow branches land at the wrapper emission below
            for (int i = 0; i < n_slow; i++)                          // patch arg/hook branches
                patch_jump_here(cb, slow_at[i]);
            // wrapper helper handles tagged args, host hooks and async flags
            x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        #if defined(_WIN32) || defined(_WIN64)
            int wrap_arg0 = X86_RCX;                                   // win64 arg0 = rcx
            emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->a);           // edx = name_idx
            emit_u8(cb, 0x41); emit_u8(cb, 0xB8); emit_u32(cb, (uint32_t)st->b);  // r8d = argc
            x86_emit_lea_r64_base(cb, X86_R9, X86_RBP, x86_slot_disp(st->d));
        #else
            int wrap_arg0 = X86_RDI;                                   // sysv arg0 = rdi
            emit_u8(cb, 0xBE); emit_u32(cb, (uint32_t)st->a);           // esi = name_idx
            emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->b);           // edx = arg_count
            x86_emit_lea_r64_base(cb, X86_RCX, X86_RBP, x86_slot_disp(st->d));
        #endif
            x86_pool_load_vm(cb, st->ctx, wrap_arg0);                  // arg0 = vm (pool load)
            x86_pool_call_fn(cb, st->ctx, async
                ? (uint64_t)(uintptr_t)&jit_async_call_builtin_store
                : (uint64_t)(uintptr_t)&jit_call_builtin_store);        // call [rip+pool]
            x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));

            patch_jump_here(cb, done_at);                              // .done: paths converge
            patch_jump_here(cb, done2_at);
            x86_cache_clear(st->cache);
            return;
        }

        // malformed site (no resolvable name or odd arity): wrapper only
        x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    #if defined(_WIN32) || defined(_WIN64)
        int arg0 = X86_RCX;                                             // win64 arg0 = rcx
        emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->a);               // edx = name_idx
        emit_u8(cb, 0x41); emit_u8(cb, 0xB8); emit_u32(cb, (uint32_t)st->b);  // r8d = arg_count
        x86_emit_lea_r64_base(cb, X86_R9, X86_RBP, x86_slot_disp(st->d));
    #else
        int arg0 = X86_RDI;                                             // sysv arg0 = rdi
        emit_u8(cb, 0xBE); emit_u32(cb, (uint32_t)st->a);               // esi = name_idx
        emit_u8(cb, 0xBA); emit_u32(cb, (uint32_t)st->b);               // edx = arg_count
        x86_emit_lea_r64_base(cb, X86_RCX, X86_RBP, x86_slot_disp(st->d));
    #endif
        x86_pool_load_vm(cb, st->ctx, arg0);                            // arg0 = vm (pool double load)
        x86_pool_call_fn(cb, st->ctx, async
            ? (uint64_t)(uintptr_t)&jit_async_call_builtin_store
            : (uint64_t)(uintptr_t)&jit_call_builtin_store);            // call [rip+pool]
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        x86_cache_clear(st->cache);
        return;
    }

    // OP_CALL_0/1/2 — args in xmm0/xmm1, result in xmm0
    x86_cache_flush(st->cache, cb);

    // spill the frame register first
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));

    // strict callee: loop slots are not proven numeric, so test each raw arg once at runtime
    bool strict_callee = (st->op == OP_CALL_1 || st->op == OP_CALL_2) &&
                         st->a >= 0 && st->a < st->ctx->func_count &&
                         st->ctx->strict_pure[st->a];
    if (strict_callee && st->op == OP_CALL_1) {
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));            // xmm0 = raw arg bits
        x86_emit_movq_rax_xmm(cb, 0);                                // rax = raw arg bits
        size_t slow_patch = emit_plain_number_test_loop(cb, st->ctx);         // tagged arg -> checked
        // plain path stores the raw result over the old slot
        x86_loop_release_dst(st);                                   // decref clobbers the staged
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));            // arg: re-stage from memory
        emit_call_func(cb, st->ctx, st->a);                          // plain number: raw call
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t done_patch = cb->len;                                 // done jump placeholder
        emit_i32(cb, 0);
        patch_jump_here(cb, slow_patch);                             // slow path starts here
        emit_push_frame_arg(st, st->b);                              // push the tagged value (increfs)
        emit_checked_dispatch(cb, st->ctx, st->a, 1, st->d, -1);         // checked call, result in frame[d]
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        loop_call_running_check(st);                                 // callee errors bail to the exit
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        patch_jump_here(cb, done_patch);                             // both paths converge
        x86_cache_clear(st->cache);
        x86_cache_put(st->cache, 0, st->d);
        return;
    }
    if (strict_callee && st->op == OP_CALL_2) {
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));            // xmm0 = raw arg0 bits
        x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));        // xmm1 = raw arg1 bits
        x86_emit_movq_rax_xmm(cb, 0);                                // rax = raw arg0 bits
        size_t slow_patch = emit_plain_number_test_loop(cb, st->ctx);         // tagged arg0 -> checked
        x86_emit_movq_rax_xmm(cb, 1);                                // rax = raw arg1 bits
        size_t slow_patch2 = emit_plain_number_test_loop(cb, st->ctx);        // tagged arg1 -> checked
        // plain path stores the raw result over the old slot
        x86_loop_release_dst(st);                                   // decref clobbers the staged
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));            // args: re-stage both
        x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));        // from frame memory
        emit_call_func(cb, st->ctx, st->a);                          // plain numbers: raw call
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        emit_u8(cb, 0xE9);                                           // jmp done
        size_t done_patch = cb->len;                                 // done jump placeholder
        emit_i32(cb, 0);
        patch_jump_here(cb, slow_patch);                             // arg0-tagged path starts here
        patch_jump_here(cb, slow_patch2);                            // arg1-tagged path joins it
        emit_push_frame_args(st, st->b, 2);                          // push both args in one call
        emit_checked_dispatch(cb, st->ctx, st->a, 2, st->d, -1);         // checked call, result in frame[d]
        x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
        loop_call_running_check(st);                                 // callee errors bail to the exit
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->d));            // xmm0 = boxed result bits
        patch_jump_here(cb, done_patch);                             // both paths converge
        x86_cache_clear(st->cache);
        x86_cache_put(st->cache, 0, st->d);
        return;
    }

    // raw callee results land straight in xmm0 and overwrite the old slot content
    x86_loop_release_dst(st);
    if (st->op == OP_CALL_1 || st->op == OP_CALL_2)
        x86_emit_movsd_load(cb, 0, x86_slot_disp(st->b));
    if (st->op == OP_CALL_2)
        x86_emit_movsd_load(cb, 1, x86_slot_disp(st->b + 1));
    if (st->op == OP_CALL_1) {                                      // callee walks its frame,
        x86_emit_movq_rax_xmm(cb, 0);                               // so tagged args need a
        emit_arg_incref_loop(cb, st->ctx, X86_RAX);                          // reference of their own
    }
    if (st->op == OP_CALL_2) {
        x86_emit_movq_rax_xmm(cb, 0);                               // same for both args of
        emit_arg_incref_loop(cb, st->ctx, X86_RAX);                          // a two-argument call
        x86_emit_movq_rax_xmm(cb, 1);
        emit_arg_incref_loop(cb, st->ctx, X86_RAX);
    }
    emit_call_func(cb, st->ctx, st->a);
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
    x86_cache_clear(st->cache);
    x86_cache_put(st->cache, 0, st->d);
}
