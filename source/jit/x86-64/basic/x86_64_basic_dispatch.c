// source/jit/x86-64/basic/x86_64_basic_dispatch.c
// Basic-tier opcode dispatcher for function bodies
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_basic_internal.h"

// function body dispatch for the standard (basic) opcode tier
void x86_func_emit_basic(X86FuncEmitState* st) {
    CodeBuf* cb = st->cb;                                          // destination code buffer

    switch (st->op) {
        case OP_MOVE: {                                            // refcount-aware copy
            func_emit_move_inline(st);                             // native: no helper call
            break;
        }
        case OP_CONCAT: {                                          // string concatenation
            func_emit_concat_inline(st);                           // native str+str fast paths
            break;
        }
        case OP_NEW_TABLE: {                                        // fresh empty table
            func_emit_new_table_inline(st);                       // native table_create + release
            break;
        }
        case OP_LOAD_TABLE: {                                       // table literal
            func_emit_load_table_inline(st);                     // native: materialize + release
            break;
        }
        case OP_TABLE_GET: {                                        // generic keyed read
            func_emit_table_get_dyn_inline(st,
                (uint64_t)(uintptr_t)&jit_op_table_get);           // array fast path + helper
            break;
        }
        case OP_TABLE_GET_INT: {                                    // fixed index read
            x86_cache_flush(st->cache, cb);
            if (st->b >= 1 && ((int64_t)st->b - 1) * 8 <= INT32_MAX)
                func_emit_table_get_int_inline(st);                 // inline array-part fast path
            else {
                emit_lea_frame(cb, BARG0, st->d);                   // arg0 = &frame[d]
                x86_emit_load_r64_rbp(cb, BARG1, x86_slot_disp(st->a)); // arg1 = table
                x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->b);  // arg2 = index
                emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_get_int);
            }
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_GET_NUM: {                                    // numeric-key read
            func_emit_table_get_dyn_inline(st,
                (uint64_t)(uintptr_t)&jit_op_table_get_num);        // array fast path + helper
            break;
        }
        case OP_TABLE_GET_CONST: {                                  // interned key read
            if (x86_func_emit_table_get_const_inline(st))            // inline tier-0 bucket walk
                break;                                              // helper call only when cold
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
            func_emit_table_set_dyn_inline(st,
                (uint64_t)(uintptr_t)&jit_op_table_set);           // array fast path + helper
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
                x86_emit_mov_r64_imm_short(cb2, BARG2, (int64_t)st->a);  // arg2 = index
                x86_emit_load_r64_rbp(cb2, BARG3, x86_slot_disp(st->b)); // arg3 = value
                emit_call_helper(st, (uint64_t)(uintptr_t)&jit_op_table_set_int);
                func_emit_running_check(st);                           // error path stops the vm
            }
            x86_cache_clear(st->cache);
            break;
        }
        case OP_TABLE_SET_NUM: {                                    // numeric-key write
            func_emit_table_set_dyn_inline(st,
                (uint64_t)(uintptr_t)&jit_op_table_set_num);        // array fast path + helper
            break;
        }
        case OP_TABLE_SET_CONST: {                                  // interned key write
            if (x86_func_emit_table_set_const_inline(st))           // inline tier-0 bucket walk
                break;                                              // helper call only when cold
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
            func_emit_table_append_inline(st);                     // array fast path + helper
            break;
        }
        case OP_LOAD_GLOBAL: {                                      // global read
            func_emit_load_global_inline(st);                     // native: no helper call
            break;
        }
        case OP_STORE_GLOBAL: {                                     // global write
            func_emit_store_global_inline(st);                    // native: no helper call
            break;
        }
        case OP_FOR_INIT: {                                         // push iterator frame
            func_emit_for_init_inline(st);                         // native branch-shaped init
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
            func_emit_pop_iter_inline(st);                         // native guarded decrement
            break;
        }
        case OP_TABLE_ITER_INIT: {                                  // push table iterator
            func_emit_table_iter_init_inline(st);                  // native branch-shaped init
            break;
        }
        case OP_TABLE_ITER_NEXT: {                                  // advance, exit on end
            func_emit_iter_branch(st, (uint64_t)(uintptr_t)&jit_op_table_iter_next,
                                  st->d, st->b, false);            // jz -> exit target
            break;
        }
        case OP_TABLE_ITER_NEXT_KV: {                               // advance, yield key+value
            func_emit_iter_branch_kv(st, (uint64_t)(uintptr_t)&jit_op_table_iter_next_kv,
                                     st->d, st->a, st->b);         // jz -> exit target
            break;
        }
        case OP_POP_TABLE_ITER: {                                   // pop table iterator
            func_emit_pop_table_iter_inline(st);                   // native guarded decrement
            break;
        }
        case OP_CALL: {                                             // many-arg call via coroutine
            x86_cache_flush(st->cache, cb);
            emit_load_vm(st, BARG0);                      // arg0 = vm
            emit_lea_frame(cb, BARG1, st->d);                      // arg1 = &frame[d]
            x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = func idx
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
            x86_emit_mov_r64_imm_short(cb, BARG2, (int64_t)st->a);  // arg2 = func idx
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
