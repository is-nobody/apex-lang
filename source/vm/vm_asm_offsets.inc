# source/vm/vm_asm_offsets.inc
# Struct offsets and encoding constants shared by the dispatcher,
# the opcode handlers, and the helper subroutines
# https://github.com/is-nobody/apex-lang
# MIT license

# struct offsets
    .equ VM_registers,       0x28
    .equ VM_current_frame,   0x30
    .equ VM_chunk,          0x8258
    .equ VM_code,           0x8260
    .equ VM_running,        0x826C     # 33388 probed
    .equ VM_iterator_stack, 0x8278
    .equ VM_iterator_depth, 0x8280
    .equ VM_current_task,   CURRENT_TASK_OFF  # jit-dependent: probed 0x16300
# ifdef APEX_JIT_ENABLED
    .equ CURRENT_TASK_OFF,  0x162F0
    .equ VM_jit,            0x162C8    # jitcontext* jit (only when APEX_JIT_ENABLED)
# else
    .equ CURRENT_TASK_OFF,  0x162E8
    .equ VM_jit,            0x162C8    # offset unused without the jit (reads guarded)
# endif
    .equ VM_args_stack,     72         # value args_stack[64]
    .equ VM_args_top,       584        # int args_top
    .equ VM_MAX_ARGS_STACK, 64
    .equ CHUNK_constants,   0x10
    .equ CHUNK_functions,   0x30

    # VM fields (JIT-enabled layout, probes above)
    .equ VM_globals,        0x38       # value* globals
    .equ VM_register_pool,  0x0        # value* register_pool
    .equ VM_call_stack,     0x250      # inline frame array (use lea)
    .equ VM_call_depth,     0x8250     # int call_depth
    .equ VM_frame_offset,   0x8        # int* frame_offset
    .equ VM_frame_capacity, 0x10       # int* frame_capacity
    .equ VM_pool_capacity, 0x20
    .equ VM_frame_used,     0x18
    .equ VM_had_error,      0x825D     # unused dead constant
    .equ VM_table_iter_depth, 0xE290   # int table_iter_depth (58000)
    .equ VM_table_iters,     0xE288    # tableiterstate* table_iters (57992)

    # TableIterState (32 bytes)
    .equ TI_table,           0
    .equ TI_array_index,    8
    .equ TI_bucket_index,  12
    .equ TI_current_entry, 16
    .equ TI_start_gen,     24

    # CallFrame (32 bytes)
    .equ CF_return_address,  0
    .equ CF_base_iter,       4
    .equ CF_base_titer,     8
    .equ CF_frame_index,    12
    .equ CF_dest_reg,       16
    .equ CF_caller_regs,    24
    .equ CF_SIZE,            32

    # FunctionInfo
    .equ FN_address,        8      # re-probed round 9
    .equ FN_max_registers, 20
    .equ FN_SIZE,           64

    # StringObject
    .equ STR_hash,          8
    .equ STR_hash_computed, 12
    .equ STR_length,        16
    .equ STR_chars,         20
    .equ STR_CHARS,         STR_chars   # alias used by concat codegen

    # Table
    .equ TBL_array_part,    24
    .equ TBL_generation,   40
    .equ TBL_hash_count,   20
    .equ TBL_array_capacity, 32
    .equ TBL_array_count,   36

    .equ QNAN_BITS,         0x7FF8000000000000
    .equ PTR_MASK,          0x0000FFFFFFFFFFFF
    .equ TAG_NONE_ENC,      0x7FF8000000000000   # MAKE_NONE()
    .equ TAG_NAN_ENC,       0x7FFE000000000000   # QNAN | TAG_NAN<<48
    .equ TAG_BOOL_ENC,      0x7FFA000000000000   # MAKE_QNAN(TAG_BOOL)
    .equ TAG_STRING_ENC,    0x7FFB000000000000   # MAKE_QNAN(TAG_STRING) = QNAN | 3<<48
    .equ TAG_TABLE_ENC,     0x7FFC000000000000   # QNAN | TAG_TABLE(4)<<48
    .equ TAG_FUNCTION_ENC,  0x7FFD000000000000   # QNAN | TAG_FUNCTION(5)<<48
    .equ TAG_BOOL_TRUE,    0x7FFA000000000001   # MAKE_BOOL(true)
    .equ TAG_BOOL_FALSE,   0x7FFA000000000000   # MAKE_BOOL(false)

    .equ VM_const_ic,         0x162A8
    .equ FUT_result,            8
    .equ FUT_state,            16
    .equ FUT_func_idx,         20
    .equ FUT_arg_count,        24
    .equ FUT_args,             32
    .equ FUT_saved_ip,         92
    .equ FUT_saved_dest_reg,   96
    .equ FUT_awaiting,        104
    .equ FUT_waiters,         112
    .equ FUT_waiter_count,    120
    .equ FUT_waiter_capacity, 124
    .equ FUT_saved_iter_depth, 128
    .equ FUT_saved_titer_depth, 132
    .equ FUT_saved_call_depth, 156
    .equ VM_const_ic_cap,     0x162B0
    .equ CONST_cached_str,    40
    .equ TBL_generation,     40
    .equ TE_value,            16
    .equ TE_key,              0
    .equ TE_hash,             8
    .equ TE_next,             24
    .equ TE_fused,            32
    .equ TBL_entries,         8
    .equ TBL_capacity,        16
    # Constant (48 bytes)
    .equ CONST_number_value,  8
    .equ CONST_bool_value,   8
    .equ CONST_t_array_count,    8
    .equ CONST_t_hash_count,    12
    .equ CONST_t_key_indices,   16
    .equ CONST_t_value_indices, 24
    .equ CONST_t_array_capacity, 32
    # VM cycle tracking
    .equ VM_cycle_head,      91104
    .equ VM_cycle_lock,      91112
    .equ TBL_cycle_owner,   48
    .equ TBL_cycle_next,    56
    .equ TIC_key,             8
    .equ TIC_generation,      16
    .equ TIC_entry,           24
    .equ TIC_SIZE,            32

    .equ VM_builtin_async,   0x8274
    # asm-kernel loop-index cache flags (byte; vm.h VM.asm_for_flags)
# ifdef APEX_JIT_ENABLED
    .equ VM_asm_for_flags,  91136
# else
    .equ VM_asm_for_flags,  91128
# endif
# constant mirror and builtin caches (appended vm fields)
    .equ VM_const_value_cache,  91064
    .equ VM_const_str_cache,    91072
    .equ VM_const_cache_count,  91080
    .equ VM_const_cache_chunk,  91088
    .equ VM_builtin_cache,      91096
    .equ VM_builtin_cache_cap,  91104
    .equ VM_builtin_cache_chunk, 91112
    .equ VM_jit_loop_bitmap,    91120
    .equ VM_iterator_top,       91128    # ForIter* iterator_top