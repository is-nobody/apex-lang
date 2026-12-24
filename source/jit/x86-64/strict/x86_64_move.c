// source/jit/x86-64/strict/x86_64_move.c
// Strict-tier moves and literal loads
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_emit_internal.h"
#include "x86_64_emit_base_internal.h"

void x86_func_emit_move(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache

    switch (st->op) {
        case OP_MOVE: {                                              // reg-to-reg copy
            int xa = x86_cache_load(cache, cb, st->a);               // find xmm for source
            if (xa < 0) JIT_FATAL("cache full: MOVE src=%d (func=%d pc=%d)",
                                  st->a, st->func_idx, st->pc);
            // the relabel below unmaps the source slot
            if (st->a != st->d && cache->slot_dirty[st->a] &&
                x86_slot_live_after(st, st->pc, st->a)) {
                x86_emit_movsd_store(cb, xa, x86_slot_disp(st->a));  // frame[a] = current value
                cache->slot_dirty[st->a] = false;                    // memory copy is current
            }
            x86_cache_put(cache, xa, st->d);                         // relabel xmm as dest
            break;
        }
        case OP_LOAD_NUM_IMM: {                                      // small int literal
            int x = x86_cache_alloc_excl(cache, cb, -1, -1);         // pick a register
            if (x < 0) JIT_FATAL("cache full: LOAD_NUM_IMM dst=%d (func=%d pc=%d)",
                                  st->d, st->func_idx, st->pc);
            int imm_idx = -1;                                        // index into the rip pool
            for (int i = 0; i < st->func_n_imms; i++)
                if (st->func_imms[i] == st->a) { imm_idx = i; break; }
            if (imm_idx >= 0) {                                      // pooled: rip-relative load
                size_t at = x86_emit_movsd_load_rip(cb, x);
                x86_func_rip_fixup(st, at, imm_idx);
            } else {
                x86_emit_load_double_imm(cb, x, st->a);              // not pooled: build from imm
            }
            x86_cache_put(cache, x, st->d);                          // cache dest
            break;
        }
        case OP_LOAD_NUM: {                                          // full double constant
            int x = x86_cache_alloc_excl(cache, cb, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_NUM dst=%d (func=%d pc=%d)",
                                  st->d, st->func_idx, st->pc);
            double v = st->chunk->constants[st->a].number_value;     // fetch constant
            uint64_t bits; memcpy(&bits, &v, 8);                     // reinterpret as u64
            // pure tier: constants in the trailing double pool load with a single rip-relative movsd
            if (!st->is_pure && !st->basic_mode) {                   // pure tier only
                for (int i = 0; i < st->func_n_dbls; i++) {          // pooled?
                    uint64_t p; memcpy(&p, &st->func_dbls[i], 8);
                    if (p != bits) continue;
                    size_t at = x86_emit_movsd_load_rip(cb, x);        // movsd x, [rip+pool]
                    x86_func_dbl_fixup(st, at, i);                    // patch after pool exists
                    x86_cache_put(cache, x, st->d);
                    return;                                         // done: one instruction
                }
            }
            if (func_emit_raw_pool_load(st, cb, x, bits)) {           // basic tier: pooled qword
                x86_cache_put(cache, x, st->d);
                break;
            }
            x86_emit_movabs_rax(cb, bits);                           // rax = bit pattern
            x86_emit_movq_xmm_rax(cb, x);                            // xmmX = rax
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_BOOL: {                                         // boolean literal
            int x = x86_cache_alloc_excl(cache, cb, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_BOOL dst=%d (func=%d pc=%d)",
                                  st->d, st->func_idx, st->pc);
            uint64_t bits = X86_BOOL_BITS | (st->a ? 1ULL : 0ULL);   // bit 0 carries the value
            if (func_emit_raw_pool_load(st, cb, x, bits)) {           // basic tier: pooled qword
                x86_cache_put(cache, x, st->d);
                break;
            }
            x86_emit_movabs_rax(cb, bits);                           // rax = nan-boxed bool
            x86_emit_movq_xmm_rax(cb, x);
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_NONE: {                                         // none literal
            int x = x86_cache_alloc_excl(cache, cb, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_NONE dst=%d (func=%d pc=%d)",
                                  st->d, st->func_idx, st->pc);
            if (func_emit_raw_pool_load(st, cb, x, X86_NONE_BITS)) {   // basic tier: pooled qword
                x86_cache_put(cache, x, st->d);
                break;
            }
            x86_emit_movabs_rax(cb, X86_NONE_BITS);                  // rax = NONE bit pattern
            x86_emit_movq_xmm_rax(cb, x);
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_CONST: {                                        // scalar constant from the pool
            int x = x86_cache_alloc_excl(cache, cb, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_CONST dst=%d (func=%d pc=%d)",
                                  st->d, st->func_idx, st->pc);
            Constant* c = &st->chunk->constants[st->a];              // fetch constant entry
            uint64_t bits;                                           // nan-boxed bit pattern
            switch (c->type) {
                case CONST_NUMBER: {                                 // numeric constant
                    double v = c->number_value;
                    memcpy(&bits, &v, 8);
                    break;
                }
                case CONST_BOOL:                                     // bool constant
                    bits = X86_BOOL_BITS | (c->bool_value ? 1ULL : 0ULL);
                    break;
                case CONST_NONE:                                     // none constant
                    bits = X86_NONE_BITS;
                    break;
                case CONST_STRING:                                   // interned string pointer
                    bits = MAKE_STRING((StringObject*)c->cached_str);
                    break;
                case CONST_FUNCTION:                                 // function index constant
                    bits = MAKE_FUNCTION(c->function_index);
                    break;
                default:
                    JIT_FATAL("LOAD_CONST with unsupported type %d (func=%d pc=%d)",
                              c->type, st->func_idx, st->pc);
            }
            if (func_emit_raw_pool_load(st, cb, x, bits)) {           // basic tier: pooled qword
                x86_cache_put(cache, x, st->d);
                break;
            }
            x86_emit_movabs_rax(cb, bits);                           // rax = nan-boxed payload
            x86_emit_movq_xmm_rax(cb, x);                            // xmmX = rax
            x86_cache_put(cache, x, st->d);
            break;
        }
        default:
            JIT_FATAL("move category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}

// loop-tier pre-decref
void x86_loop_release_dst(X86LoopBodyState* st) {
    if (st->d < 0 || st->d >= 64 || !st->info) return;               // no tracked dest
    if (!((st->info->tagged_slots >> st->d) & 1ULL)) return;         // never tagged: skip
    CodeBuf* cb = st->cb;                                            // destination code buffer
    x86_cache_flush(st->cache, cb);                                  // publish, clear mappings:
    x86_emit_store_r64_rbp(cb, st->abi->frame_reg,                   // the decref call below
                          x86_slot_disp(st->save_slot));             // clobbers both the cache
    x86_pool_load_const(cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);  // and frame_reg (rdi)
    x86_emit_load_r64_rbp(cb, X86_RDX, x86_slot_disp(st->d));        // rdx = old dst
    x86_emit_and_r64(cb, X86_RDX, X86_R11);                          // destructive tagged test
    x86_emit_cmp_r64(cb, X86_RDX, X86_R11);
    size_t keep_at = emit_jcc32(cb, 0x85);                            // jne .keep (plain old)
    x86_emit_load_r64_rbp(cb, X86_RDI, x86_slot_disp(st->d));        // arg0 = old dst (the test
    x86_pool_call_fn(cb, st->ctx, (uint64_t)(uintptr_t)&value_decref);  // masked rdx, not rdi)
    patch_jump_here(cb, keep_at);                                    // .keep: store follows
    x86_emit_load_r64_rbp(cb, st->abi->frame_reg, x86_slot_disp(st->save_slot));
}

// emits OP_MOVE / OP_LOAD_* / OP_LOAD_GLOBAL / OP_STORE_GLOBAL inside a loop body
void x86_loop_emit_move(X86LoopBodyState* st) {
    CodeBuf* cb = st->cb;                                            // destination code buffer
    XmmCache* cache = st->cache;                                     // live register cache
    BytecodeChunk* chunk = st->chunk;                                // bytecode being compiled

    if (st->op == OP_MOVE && st->info->has_basic_ops) {              // owned slots need accounting
        x86_loop_emit_basic(st);                                     // refcount-aware helper move
        return;
    }
    if ((st->op == OP_LOAD_GLOBAL || st->op == OP_STORE_GLOBAL) &&
        st->info->globals_via_helper) {                              // rbx is reserved for a table
        x86_loop_emit_basic(st);                                     // helper-based global access
        return;
    }

    // the raw producers below store plain bits over the old slot content
    if (st->op != OP_STORE_GLOBAL) x86_loop_release_dst(st);

    switch (st->op) {
        case OP_MOVE: {                                              // reg-to-reg copy
            if (st->d == st->a) break;                               // self-move is a no-op
            int xa = x86_cache_load(cache, cb, st->a);               // load source slot
            if (xa < 0) JIT_FATAL("cache full: MOVE src=%d (pc=%d)", st->a, st->pc);
            if (!slot_live_in_loop(chunk, st->info->entry_pc,        // source dead after this?
                                   st->info->back_edge_pc, st->pc, st->a)) {
                x86_cache_put(cache, xa, st->d);                     // relabel, a is dead
            } else {
                int xd = x86_cache_dest_reg(cache, cb, st->d, xa, -1);  // separate dest register
                if (xd < 0) JIT_FATAL("cache full: MOVE dst=%d src=%d (pc=%d)",
                                       st->d, st->a, st->pc);
                if (xd != xa) x86_emit_sse66_rr(cb, 0x28, xd, xa);   // movapd xd, xa
                x86_cache_put(cache, xd, st->d);                     // a survives in xa
            }
            break;
        }
        case OP_LOAD_NUM_IMM: {                                      // small int literal
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);    // prefer d's existing home
            if (x < 0) JIT_FATAL("cache full: LOAD_NUM_IMM dst=%d (pc=%d)", st->d, st->pc);
            int imm_slot = -1;                                       // pooled immediate slot?
            if (st->info && st->info->imm_opt_ok)
                for (int i = 0; i < st->info->n_imms; i++)
                    if (st->info->imms[i].value == st->a) { imm_slot = st->info->imms[i].slot; break; }
            if (imm_slot >= 0)
                x86_emit_movsd_load(cb, x, x86_slot_disp(imm_slot)); // 1-instruction reload
            else
                x86_emit_load_double_imm(cb, x, st->a);             // xmmX = (double)a
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_NUM: {                                          // full double constant
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_NUM dst=%d (pc=%d)", st->d, st->pc);
            double v = chunk->constants[st->a].number_value;         // fetch pool constant
            uint64_t bits; memcpy(&bits, &v, 8);                     // reinterpret as u64
            x86_emit_movabs_rax(cb, bits);
            x86_emit_movq_xmm_rax(cb, x);
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_BOOL: {                                         // boolean literal
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_BOOL dst=%d (pc=%d)", st->d, st->pc);
            uint64_t bits = X86_BOOL_BITS | (st->a ? 1ULL : 0ULL);   // bit 0 carries value
            x86_emit_movabs_rax(cb, bits);
            x86_emit_movq_xmm_rax(cb, x);
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_NONE: {                                         // none literal
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_NONE dst=%d (pc=%d)", st->d, st->pc);
            x86_emit_movabs_rax(cb, X86_NONE_BITS);
            x86_emit_movq_xmm_rax(cb, x);
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_CONST: {                                        // scalar constant (num/bool/none/str)
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);
            if (x < 0) JIT_FATAL("cache full: LOAD_CONST dst=%d (pc=%d)", st->d, st->pc);
            Constant* c = &chunk->constants[st->a];
            uint64_t bits;
            switch (c->type) {
                case CONST_NUMBER: {
                    double v = c->number_value;
                    memcpy(&bits, &v, 8);
                    break;
                }
                case CONST_BOOL:
                    bits = X86_BOOL_BITS | (c->bool_value ? 1ULL : 0ULL);
                    break;
                case CONST_NONE:
                    bits = X86_NONE_BITS;
                    break;
                case CONST_STRING:
                    bits = MAKE_STRING((StringObject*)c->cached_str);
                    break;
                case CONST_FUNCTION:                                 // function index constant
                    bits = MAKE_FUNCTION(c->function_index);
                    break;
                default:
                    JIT_FATAL("LOAD_CONST unsupported type %d (pc=%d)", c->type, st->pc);
            }
            x86_loop_const_to_xmm(st, x, bits);                       // staged movq or movabs+movq
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_LOAD_GLOBAL: {                                       // read vm->globals[idx]
            int idx = st->a;                                         // global index
            int x = x86_cache_dest_reg(cache, cb, st->d, -1, -1);    // prefer d's existing home
            if (x < 0) JIT_FATAL("cache full: LOAD_GLOBAL dst=%d (pc=%d)", st->d, st->pc);
            x86_emit_movsd_load_base(cb, X86_RBX, x, idx * 8);       // rbx = globals base
            x86_cache_put(cache, x, st->d);
            break;
        }
        case OP_STORE_GLOBAL: {                                      // write vm->globals[idx]
            int idx = st->a;                                         // global index
            int xv = x86_cache_load(cache, cb, st->d);               // load source slot
            if (xv < 0) JIT_FATAL("cache full: STORE_GLOBAL src=%d (pc=%d)", st->d, st->pc);
            x86_emit_movsd_store_base(cb, X86_RBX, xv, idx * 8);     // globals[idx] = xv
            break;
        }
        default:
            JIT_FATAL("loop move category: unexpected opcode %d (pc=%d)", st->op, st->pc);
    }
}
