// source/jit/x86-64/strict/scalar/x86_64_loop_table_iter.c
// Table-iteration native loop emitter
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_loop_internal.h"

// emits native code for a table iteration loop (for v in t)
bool x86_64_emit_table_iter_loop(const X86_64Abi* abi, JITContext* ctx,
                                  CodeBuf* cb, JitLoopInfo* info, void** out_fn) {
    BytecodeChunk* chunk = ctx->chunk;                               // bytecode being compiled
    int entry = info->entry_pc;                                      // first body pc
    int back_edge = info->back_edge_pc;                              // jump back to entry
    int nregs = info->nregs;                                         // function frame size
    int table_slot = info->table.slot;                               // slot holding the iterated table
    int var_reg = chunk->code[entry].operands[0];                    // loop variable slot

    if (table_slot < 0) return false;                                // no table pinned, bail

    int range_size = back_edge - entry + 1;                          // number of body pcs
    if (range_size <= 0) return false;                               // empty range
    if (cb->len + (size_t)range_size * 256 + 1024
        + x86_builtin_site_budget(ctx->chunk, entry, back_edge + 1) > cb->cap)  // capacity check
        JIT_FATAL("code buffer too small for table-iter loop at pc=%d", entry);

    int const_slot = nregs;                                          // reserved 1.0 slot
    int save_slot  = nregs + 1;                                      // frame_reg spill slot
    int slot_rbx   = nregs + 2;                                      // caller's rbx (array_part)
    int slot_r12   = nregs + 3;                                      // caller's r12 (array_count)
    int slot_r13   = nregs + 4;                                      // caller's r13 (staged const)
    int slot_r14   = nregs + 5;                                      // caller's r14 (iteration counter)
    int slot_r15   = nregs + 6;                                      // caller's r15 (NONE bits)
    int frame_slots = nregs + 7;                                     // total frame slots
    int base_frame = align16(8 * frame_slots);                       // aligned rbp-relative frame base
    int frame_size = align16(base_frame + abi->frame_extra);         // plus abi extras

    // r12/r14/r15 are taken by the iterator machinery
    static const int iter_reserved[3] = { X86_R12, X86_R14, X86_R15 };
    x86_loop_stage_consts(ctx, info, entry + 1, back_edge, iter_reserved, 3);

    align_loop_entry(cb);                                          // 16-byte entry alignment
    size_t mark = cb->len;                                           // rollback point

    emit_prologue(cb, abi, frame_size, base_frame);                  // push rbp; mov rbp, rsp; sub rsp

    x86_emit_store_r64_rbp(cb, X86_RBX, x86_slot_disp(slot_rbx));    // save caller's rbx
    x86_emit_store_r64_rbp(cb, X86_R12, x86_slot_disp(slot_r12));    // save caller's r12
    x86_emit_store_r64_rbp(cb, X86_R13, x86_slot_disp(slot_r13));    // save caller's r13
    x86_emit_store_r64_rbp(cb, X86_R14, x86_slot_disp(slot_r14));    // save caller's r14
    x86_emit_store_r64_rbp(cb, X86_R15, x86_slot_disp(slot_r15));    // save caller's r15

    x86_emit_movabs_rax(cb, 0x3FF0000000000000ULL);                  // rax = bits of 1.0
    x86_emit_movq_xmm_rax(cb, XMM_SCRATCH);                          // xmm15 = 1.0
    x86_emit_movsd_store(cb, XMM_SCRATCH, x86_slot_disp(const_slot));  // frame[const_slot] = 1.0

    x86_emit_load_r64_base(cb, X86_RAX, abi->frame_reg, table_slot * 8);  // rax = regs[table_slot]
    x86_emit_clear_high16_rax(cb);                                   // strip nan-box tag
    x86_emit_load_r64_base(cb, X86_RBX, X86_RAX, (int32_t)offsetof(Table, array_part));   // rbx = array_part
    x86_emit_load_r64_base(cb, X86_R12, X86_RAX, (int32_t)offsetof(Table, array_count));  // r12 = array_count

    emit_u8(cb, 0x45); emit_u8(cb, 0x31); emit_u8(cb, 0xF6);         // xor r14d, r14d

    emit_u8(cb, 0x49); emit_u8(cb, 0xBF);                            // movabs r15, imm64
    emit_u64(cb, X86_NONE_BITS);                                     // r15 = NONE bit pattern

    for (int i = 0; i < info->n_staged_consts; i++)                   // stage loop-invariant constants
        x86_emit_movabs_r64(cb, info->staged_const_gpr[i],             // once into r13; the
                            info->staged_const_bits[i]);               // caller's value is already saved

    uint64_t m = info->live_in | (info->live_out & ~info->ref_writes)
                | info->owned_writes;                               // seed: live-in + survivors + owned
    uint64_t seeded = m;                                            // staged set for the none fill
    while (m) {
        int s = __builtin_ctzll(m);                                  // next slot to seed
        m &= m - 1;
        if (s >= 64) break;
        if (s == table_slot) continue;                               // already in rbx
        if (s == var_reg)    continue;                               // written each iteration
        x86_emit_movsd_load_base(cb, abi->frame_reg, 0, s * 8);      // xmm0 = regs[s]
        x86_emit_movsd_store(cb, 0, x86_slot_disp(s));               // frame[s] = xmm0
        if (info->owned_writes & (1ULL << s)) {                      // slot will hold owned refs
            x86_emit_store_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // save frame_reg
            x86_emit_movq_gpr_xmm(cb, X86_RDI, 0);                    // arg0 = seeded value
            x86_pool_call_fn(cb, ctx, (uint64_t)(uintptr_t)&jit_incref_value);  // call [rip+pool]: take a frame ref
            x86_emit_load_r64_rbp(cb, abi->frame_reg, x86_slot_disp(save_slot));  // restore frame_reg
        }
    }
    emit_unseeded_none_fill(cb, nregs,
                             seeded & ~((1ULL << table_slot) | (1ULL << var_reg)));
    // unseeded slots read as none; table/var slots are register-backed above

    int loop_top = (int)cb->len;                                     // loop start address

    emit_u8(cb, 0x4D); emit_u8(cb, 0x39); emit_u8(cb, 0xE6);         // cmp r14, r12
    emit_u8(cb, 0x0F); emit_u8(cb, 0x83);                            // jae rel32
    size_t exit_patch = cb->len;                                     // exit jump placeholder offset
    emit_i32(cb, 0);

    emit_u8(cb, 0x4A); emit_u8(cb, 0x8B); emit_u8(cb, 0x04); emit_u8(cb, 0xF3);  // rax = array_part[r14]
    emit_u8(cb, 0x4D); emit_u8(cb, 0x39); emit_u8(cb, 0xF8);         // cmp rax, r15
    emit_u8(cb, 0x0F); emit_u8(cb, 0x84);                            // je rel32 (skip)
    size_t skip_patch = cb->len;                                     // skip jump placeholder offset
    emit_i32(cb, 0);

    x86_emit_store_r64_rbp(cb, X86_RAX, x86_slot_disp(var_reg));     // frame[var_reg] = element

    XmmCache cache;                                                  // live register cache
    x86_cache_clear(&cache);                                         // body starts with empty cache

    int xv = x86_cache_alloc_excl(&cache, cb, -1, -1);               // xmm to hold the element
    if (xv < 0) JIT_FATAL("cache full: table-iter element reg (pc=%d)", entry);
    x86_emit_movq_xmm_rax(cb, xv);                                   // xv = element bits
    x86_cache_put(&cache, xv, var_reg);                              // cache var_reg in xv

    for (int pc = entry + 1; pc < back_edge; pc++) {                 // emit body
        emit_loop_body_instr(abi, ctx, cb, &cache, pc, const_slot, save_slot, info, true);
    }

    x86_cache_flush(&cache, cb);                                     // spill dirty slots to frame

    int skip_label = (int)cb->len;                                   // target for hole-skip
    int32_t skip_rel = skip_label - (int32_t)(skip_patch + 4);
    memcpy(cb->buf + skip_patch, &skip_rel, 4);                      // patch skip jump

    emit_u8(cb, 0x49); emit_u8(cb, 0xFF); emit_u8(cb, 0xC6);         // inc r14

    emit_u8(cb, 0xE9);                                               // jmp loop_top
    size_t back_patch = cb->len;
    emit_i32(cb, 0);
    int32_t back_rel = loop_top - (int32_t)(back_patch + 4);
    memcpy(cb->buf + back_patch, &back_rel, 4);

    int exit_label = (int)cb->len;                                   // exit target
    int32_t exit_rel = exit_label - (int32_t)(exit_patch + 4);
    memcpy(cb->buf + exit_patch, &exit_rel, 4);
    for (int i = 0; i < info->n_bail_patches; i++) {                 // patch vm->running bail-outs
        int32_t brel = exit_label - (int32_t)(info->bail_patch_at[i] + 4);
        memcpy(cb->buf + info->bail_patch_at[i], &brel, 4);
    }

    m = info->live_out;                                              // write back live_out slots
    bool wb_saved = false;                                           // frame_reg saved by first slot
    while (m) {
        int s = __builtin_ctzll(m);
        m &= m - 1;
        if (s >= 64) break;
        if (s == var_reg) continue;                                  // loop var already written per-iter
        // borrowed views publish through store_transfer: it takes the
        // reference the vm needs instead of leaving a stale pre-loop value
        emit_writeback_slot(cb, abi, ctx, info, s, save_slot, &wb_saved);  // point, load, call
    }

    x86_emit_load_r64_rbp(cb, X86_RBX, x86_slot_disp(slot_rbx));     // restore caller's rbx
    x86_emit_load_r64_rbp(cb, X86_R12, x86_slot_disp(slot_r12));     // restore caller's r12
    x86_emit_load_r64_rbp(cb, X86_R13, x86_slot_disp(slot_r13));     // restore caller's r13
    x86_emit_load_r64_rbp(cb, X86_R14, x86_slot_disp(slot_r14));     // restore caller's r14
    x86_emit_load_r64_rbp(cb, X86_R15, x86_slot_disp(slot_r15));     // restore caller's r15

    emit_leave_ret(cb, abi, base_frame);                             // leave; ret

    *out_fn = (void*)(cb->buf + mark);                               // publish entry pointer
    return true;                                                     // emission successful
}