// source/jit/x86-64/x86_64_emit_internal.h
// Internal declarations shared by the split x86-64 emit translation units
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_X86_64_EMIT_INTERNAL_H
#define SINTER_JIT_X86_64_EMIT_INTERNAL_H

#include "x86_64_common.h"
#include "x86_64_abi.h"
#include "jit_internal.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>

// jit_fatal reports an internal inconsistency and unwinds to the current bail frame
#define JIT_FATAL(...) do {                                              \
    fprintf(stderr, "\033[31mJIT error (%s:%d): ", __FILE__, __LINE__);  \
    fprintf(stderr, __VA_ARGS__);                                        \
    fprintf(stderr, " — falling back to interpreter\n\033[0m");          \
    if (jit_bail_jmp) longjmp(*jit_bail_jmp, 1);                         \
    abort();                                                             \
} while (0)

#define X86_N_GPR_POCKETS 5                                          // callee-saved gprs usable as slot pockets

extern const int x86_gpr_pocket_regs[X86_N_GPR_POCKETS];             // pocket gpr indices (rbx, r12-r15)

// shared pool slot layout: one qword per entry, appended once per jit context before the first emitted function
enum {
    X86_POOL_VALUE_DECREF = 0,  // &value_decref (cleanup walk, pre-decref)
    X86_POOL_JIT_INCREF,        // &jit_incref_value (arg staging, return staging)
    X86_POOL_PUSH_ARG_BASE,     // &jit_push_arg_base
    X86_POOL_JIT_OP_CALL,       // &jit_op_call (checked dispatch)
    X86_POOL_CALL_BUILTIN,      // &jit_call_builtin_store
    X86_POOL_ASYNC_CALL_BUILTIN,// &jit_async_call_builtin_store
    X86_POOL_SWITCH_STR,        // &jit_switch_str
    X86_POOL_SWITCH_NUM,        // &jit_switch_num
    X86_POOL_MOD_BASE,          // &jit_mod_base
    X86_POOL_MOD_IMM_BASE,      // &jit_mod_imm_base
    X86_POOL_CMP_EQ_BASE,       // &jit_cmp_eq_base
    X86_POOL_CMP_NE_BASE,       // &jit_cmp_ne_base
    X86_POOL_CMP_LT_BASE,       // &jit_cmp_lt_base
    X86_POOL_CMP_GT_BASE,       // &jit_cmp_gt_base
    X86_POOL_CMP_LTE_BASE,      // &jit_cmp_lte_base
    X86_POOL_CMP_GTE_BASE,      // &jit_cmp_gte_base
    X86_POOL_OP_MOVE,           // &jit_op_move
    X86_POOL_OP_CONCAT,         // &jit_op_concat
    X86_POOL_OP_NEW_TABLE,      // &jit_op_new_table
    X86_POOL_OP_LOAD_TABLE,     // &jit_op_load_table
    X86_POOL_OP_TABLE_GET,      // &jit_op_table_get
    X86_POOL_OP_TABLE_GET_INT,  // &jit_op_table_get_int
    X86_POOL_OP_TABLE_GET_NUM,  // &jit_op_table_get_num
    X86_POOL_OP_TABLE_GET_CONST,// &jit_op_table_get_const
    X86_POOL_OP_TABLE_GET_KEY_STR,  // &jit_op_table_get_key_str
    X86_POOL_OP_TABLE_SET,      // &jit_op_table_set
    X86_POOL_OP_TABLE_SET_INT,  // &jit_op_table_set_int
    X86_POOL_OP_TABLE_SET_NUM,  // &jit_op_table_set_num
    X86_POOL_OP_TABLE_SET_CONST,// &jit_op_table_set_const
    X86_POOL_OP_TABLE_SET_KEY_STR,  // &jit_op_table_set_key_str
    X86_POOL_OP_TABLE_APPEND,   // &jit_op_table_append
    X86_POOL_OP_LOAD_GLOBAL,    // &jit_op_load_global
    X86_POOL_OP_STORE_GLOBAL,   // &jit_op_store_global
    X86_POOL_OP_FOR_INIT,       // &jit_op_for_init
    X86_POOL_OP_FOR_NEXT,       // &jit_op_for_next
    X86_POOL_OP_FOR_NEXT_LOOP,  // &jit_op_for_next_loop
    X86_POOL_OP_POP_ITER,       // &jit_op_pop_iter
    X86_POOL_OP_TABLE_ITER_INIT,// &jit_op_table_iter_init
    X86_POOL_OP_TABLE_ITER_NEXT,// &jit_op_table_iter_next
    X86_POOL_OP_POP_TABLE_ITER, // &jit_op_pop_table_iter
    X86_POOL_OP_CALL,           // &jit_op_call (basic-tier many-arg call)
    X86_POOL_OP_ASYNC_CALL,     // &jit_op_async_call
    X86_POOL_QNAN_MASK,         // X86_QNAN_MASK bits
    X86_POOL_NONE_BITS,         // X86_NONE_BITS bits
    X86_POOL_BOOL_BITS,         // X86_BOOL_BITS bits
    X86_POOL_NAN_BITS,          // X86_NAN_BITS bits
    X86_POOL_VM_ADDR,           // &ctx->vm (per-context)
    X86_POOL_JIT_STORE_SLOT,    // &jit_store_slot (loop writeback)
    X86_POOL_JIT_WRITEBACK_OWNED, // &jit_writeback_owned (owned-ref writeback)
    X86_POOL_JIT_PUSH_ARGS,     // &jit_push_args_base (batched arg pushes)
    X86_POOL_ADD_BASE,          // &jit_add_base (loop base arith)
    X86_POOL_SUB_BASE,          // &jit_sub_base
    X86_POOL_MUL_BASE,          // &jit_mul_base
    X86_POOL_DIV_BASE,          // &jit_div_base
    X86_POOL_ADD_IMM_BASE,      // &jit_add_imm_base
    X86_POOL_SUB_IMM_BASE,      // &jit_sub_imm_base
    X86_POOL_MUL_IMM_BASE,      // &jit_mul_imm_base
    X86_POOL_DIV_IMM_BASE,      // &jit_div_imm_base
    X86_POOL_NEG_BASE,          // &jit_neg_base
    X86_POOL_INC_BASE,          // &jit_inc_base
    X86_POOL_DEC_BASE,          // &jit_dec_base
    X86_POOL_STR_APPEND_UNIQ,  // &jit_str_append_uniq (concat fast path)
    X86_POOL_STR_CONCAT_NEW,   // &jit_str_concat_new (fresh single-alloc concat)
    X86_POOL_TABLE_CREATE,     // &table_create (new_table inline)
    X86_POOL_MATERIALIZE_TABLE, // &vm_materialize_const_table (load_table inline)
    X86_POOL_TAG_MASK,         // X86_TAG_MASK bits
    X86_POOL_STR_BITS,         // QNAN | TAG_STRING<<48 bits
    X86_POOL_TABLE_BITS,       // X86_TABLE_BITS bits
    X86_POOL_SIGN_BITS,        // 0x8000000000000000 sign mask (pure-tier NEG flip)
    X86_POOL_ONE_BITS,         // 0x3FF0000000000000 1.0 bits (strict-tier INC/DEC)
    X86_POOL_ZERO,             // 0.0 bits (for_next step sign test)
    X86_POOL_JIT_TABLE_GET_KEY_STR,  // &jit_table_get_key_str (loop fused read, hot)
    X86_POOL_JIT_TABLE_SET_KEY_STR,  // &jit_table_set_key_str (loop fused write, hot)
    X86_POOL_TABLE_SET_INT,    // &table_set_int (loop computed-key store, hot)
    X86_POOL_JIT_TABLE_GET_VIEW,     // &jit_table_get_view (loop generic miss read)
    X86_POOL_JIT_GET_CONST,    // &jit_table_get_const (loop interned-key read)
    X86_POOL_JIT_SET_CONST,    // &jit_table_set_const (loop interned-key write)
    X86_POOL_JIT_VALUES_EQUAL, // &jit_op_values_equal (type-dispatched equality)
    X86_POOL_JIT_STORE_NUMERIC, // &jit_store_numeric_slot (numeric writeback)
    X86_POOL_JIT_PUBLISH_SLOT, // &jit_publish_slot (decref-aware span publish)
    X86_POOL_OP_TABLE_ITER_NEXT_KV, // &jit_op_table_iter_next_kv
    X86_POOL__COUNT
};

// emits the shared pool at the current buffer position; recorded in the context
void x86_pool_emit(JITContext* ctx, CodeBuf* cb);
// emits call [rip+disp32] through the pool; falls back to movabs rax + call rax
void x86_pool_call_fn(CodeBuf* cb, JITContext* ctx, uint64_t fn);
// emits mov dst, [rip+pool] for a pooled constant (qnan mask, none/bool/nan bits)
void x86_pool_load_const(CodeBuf* cb, JITContext* ctx, int dst, int pool_const);
// emits mov dst, [&ctx->vm]; mov dst, [dst] — two-instruction vm load without a hoisted slot
void x86_pool_load_vm(CodeBuf* cb, JITContext* ctx, int dst);
// emits xorpd dst, [rip+sign mask] — one-instruction double sign flip (pure-tier NEG)
void x86_pool_xor_sign_mask(CodeBuf* cb, JITContext* ctx, int dst);
// emits <op>sd dst, [rip+one bits] — one-instruction unit add/sub (strict-tier INC/DEC)
void x86_pool_arith_one(CodeBuf* cb, JITContext* ctx, uint8_t sse_op, int dst);
// emits cmp r64, [rip+pool const] — one-instruction none/bool compare
void x86_pool_cmp_const(CodeBuf* cb, JITContext* ctx, int reg, int pool_const);
// emits or r64, [rip+pool const] — one-instruction bool/nan box
void x86_pool_or_const(CodeBuf* cb, JITContext* ctx, int dst, int pool_const);
// emits ucomisd xmm_a, [rip+pool zero slot]; true when the pooled form was emitted
bool x86_pool_ucomisd_zero(CodeBuf* cb, JITContext* ctx, int xmm_a);

int  align16(int n);                                                 // rounds n up to the next multiple of 16
bool op_is_terminator(Opcode op);                                    // true if op ends a basic block
bool has_backward_jump(BytecodeChunk* chunk, int start, int end, int target);  // any backward jump to target?

// compact xmm cache snapshot stored at a unique forward jump site
typedef struct {
    int16_t  reg_slot[XMM_CACHE_REGS];                               // xmm[i] holds slot reg_slot[i], or -1
    uint16_t dirty_mask;                                             // bit i: xmm[i] holds a dirty slot
} JitCacheSnap;

void x86_cache_snap(JitCacheSnap* snap, const XmmCache* c);          // capture live cache into a snapshot
void x86_cache_restore(XmmCache* c, const JitCacheSnap* snap);       // rebuild cache from a snapshot

// builtin dispatcher shape shared by vm_call_builtin and every module entry
typedef bool (*JitBuiltinEntryFn)(VM*, const char*, int, Value*, Value*);

// four-argument win64 fast-path shape (args stay on the vm args stack)
typedef bool (*JitBuiltinInplaceFn)(VM*, const char*, int, Value*);

// emit-time router: builtin name -> module entry
JitBuiltinEntryFn jit_builtin_module_entry(const char* name);

// four-argument shim used by the win64 fast path
bool jit_call_builtin_inplace(VM* vm, const char* name, int arg_count, Value* result);

// runtime helpers called from emitted code (defined in x86_64_emit_common.c)
int   jit_match_str(Value subj, StringObject* case_str);             // 1 on string match
int   jit_switch_str(Value subj, BytecodeChunk* chunk, int table_idx);  // str-switch target pc or -1
int   jit_switch_num(Value subj, BytecodeChunk* chunk, int table_idx);  // num-switch target pc or -1
void  jit_store_slot(Value* dst, Value new_val);                     // refcount-aware store
void  jit_publish_slot(uint64_t* regs, int slot, uint64_t new_val);   // decref-aware span publish
Value jit_table_get_const(Table* t, StringObject* key);              // tbl[const_str]
void  jit_table_set_const(Table* t, StringObject* key, Value val);   // tbl[const_str] = val
Value jit_table_get_key_str(Table* t, StringObject* prefix, double num);     // tbl["prefix"..num]
void  jit_table_set_key_str(Table* t, StringObject* prefix, double num, Value val);  // tbl["prefix"..num] = val
void  jit_push_arg_base(VM* vm, Value src);                                  // push src onto vm args stack
void  jit_push_args_base(VM* vm, Value* srcs, int count);                    // push count contiguous values at once
void  jit_call_builtin_store(VM* vm, int name_idx, int arg_count, Value* dst);
void  jit_async_call_builtin_store(VM* vm, int name_idx, int arg_count, Value* dst);

// base-path runtime helpers (checked arithmetic that matches the interpreter's
// non-numeric fallback to NONE) - used for functions that aren't strictly numeric-pure
Value jit_add_base(Value a, Value b);                                // a + b or NONE
Value jit_sub_base(Value a, Value b);                                // a - b or NONE
Value jit_mul_base(Value a, Value b);                                // a * b or NONE
Value jit_div_base(Value a, Value b);                                // a / b or NONE
Value jit_mod_base(Value a, Value b);                                // a % b or NONE
Value jit_add_imm_base(Value a, int64_t imm);                        // a + imm or NONE
Value jit_sub_imm_base(Value a, int64_t imm);                        // a - imm or NONE
Value jit_mul_imm_base(Value a, int64_t imm);                        // a * imm or NONE
Value jit_div_imm_base(Value a, int64_t imm);                        // a / imm or NONE
Value jit_mod_imm_base(Value a, int64_t imm);                        // a % imm or NONE
Value jit_neg_base(Value a);                                         // -a or NONE
Value jit_inc_base(Value a);                                         // a + 1 or NONE
Value jit_dec_base(Value a);                                         // a - 1 or NONE
Value jit_cmp_eq_base(Value a, Value b);                             // MAKE_BOOL(a == b) with type dispatch
Value jit_cmp_ne_base(Value a, Value b);                             // MAKE_BOOL(a != b) with type dispatch
Value jit_cmp_lt_base(Value a, Value b);                             // MAKE_BOOL(raw-double a <  b)
Value jit_cmp_gt_base(Value a, Value b);                             // MAKE_BOOL(raw-double a >  b)
Value jit_cmp_lte_base(Value a, Value b);                            // MAKE_BOOL(raw-double a <= b)
Value jit_cmp_gte_base(Value a, Value b);                            // MAKE_BOOL(raw-double a >= b)

// prologue / epilogue / helper-call emitters (defined in x86_64_emit_common.c)
void emit_prologue(CodeBuf* cb, const X86_64Abi* abi, int frame_size, int base_frame);
void emit_leave_ret(CodeBuf* cb, const X86_64Abi* abi, int base_frame);
void emit_return_zero(const X86_64Abi* abi, CodeBuf* cb, int base_frame);
void emit_call_func(CodeBuf* cb, JITContext* ctx, int func_idx);
uint8_t jcc_for_entry_op(Opcode op);                                 // jcc opcode that exits the loop
bool entry_op_swaps_cmp(Opcode op);          // lt/lte exit tests compare b vs a
bool slot_read_before_write(BytecodeChunk* chunk, int pc_after, int end, int s);
bool slot_live_in_loop(BytecodeChunk* chunk, int entry, int back_edge, int pc, int s);
void emit_nan_check(CodeBuf* cb, int xmm_d);                         // NaN -> NONE bits rewrite
void x86_emit_cmp_box_result_pooled(CodeBuf* cb, JITContext* ctx, int xmm_dst,
                                     uint8_t setcc_op);               // pooled bool tag box
bool op_writes_dest(Opcode op);                                      // does the op write operands[0]?
bool entry_op_is_imm(Opcode op);                                     // is this an imm-compare jump?

// per-function emit state, threaded through every category handler
typedef struct X86FuncEmitState {
    const X86_64Abi* abi;                                            // active abi descriptor
    JITContext*      ctx;                                            // owning jit context
    CodeBuf*         cb;                                             // destination code buffer
    BytecodeChunk*   chunk;                                          // bytecode being compiled
    int              func_idx;                                       // function being emitted
    int              start;                                          // first bytecode pc of the function
    int              end;                                            // one past the last bytecode pc
    int              arity;                                          // parameter count
    int              nregs;                                          // function frame size
    int              range_size;                                     // end - start
    size_t           mark;                                           // offset of the body entry (for self-call)
    bool             is_pure;                                        // true: strictly numeric (optimized emit); false: use checked base path
    bool             basic_mode;                                     // true: standard-opcode tier (refcounted slot stores)
    bool             needs_cleanup;                                  // slots can hold mortal refs at exits
    const uint8_t*   tf_checked;                                     // per-pc TF_CHK_* marks (strict fallbacks), or NULL
    int              ret_slot;                                       // frame slot staging the return value
    int              pair_slot;                                      // frame slot pair for fused set args
    int              vm_slot;                                        // hoisted ctx->vm frame slot, or -1
    int              iter_depth_slot;                                // saved vm->iterator_depth
    int              titer_depth_slot;                               // saved vm->table_iter_depth

    bool*            is_target;                                      // jump-target marks per bytecode pc
    int32_t*         label_off;                                      // emitted label offset per pc (+1 sentinel)
    JumpFixup*       fixups;                                         // pending jump fixups
    int              fixup_count;                                    // number of fixups recorded so far
    uint8_t*         needs_flush;                                    // label requires an empty incoming cache
    uint8_t*         use_snap;                                       // label restores from a snapshot
    JitCacheSnap*    jump_snap;                                      // per-label cache snapshots

    size_t           rip_fixup_at[256];                              // rip-relative disp32 offsets awaiting patch
    int              rip_fixup_imm[256];                             // which pool immediate each fixup refers to
    bool             rip_fixup_dbl[256];                             // fixup targets a pooled double constant
    bool             rip_fixup_raw[256];                             // fixup targets a pooled raw qword constant
    int              rip_fixup_count;                                // pending rip fixups

    int32_t          func_imms[16];                                  // distinct immediates precomputed for this fn
    int              func_n_imms;                                    // number of pooled immediates

    double           func_dbls[16];                                 // distinct double constants (pure tier)
    int              func_n_dbls;                                   // number of pooled doubles

    uint64_t         func_raws[16];                                  // distinct raw-bits constants (basic tier)
    int              func_n_raws;                                   // number of pooled raw qwords

    // deferred pure-tier guard slow paths
    size_t           guard_pend_at[256];                            // jp rel32 placeholder offsets
    int16_t          guard_pend_xd[256];                            // result register per guard
    int16_t          guard_pend_xa[256];                            // operand register (-1: rax staged)
    int16_t          guard_pend_xb[256];                            // right operand (-1: none)
    int16_t          guard_pend_mem[256];                           // operand slot read from [rbp+slot] (-1: off)
    int              guard_pend_n;                                  // pending guard blocks

    size_t           tab_fixup_at[256];                              // inline jump-table slots awaiting patch
    int              tab_fixup_pc[256];                              // bytecode pc each slot must point at
    int              tab_fixup_count;                                // pending jump-table slots

    size_t*          bail_fixup_at;                                // vm->running bail-outs awaiting patch (shared scratch)
    int              n_bail_fixups;                                  // pending bail fixups

    size_t*          ret_fixup_at;                                   // return jumps to the cleanup entry (shared scratch)
    int              n_ret_fixups;                                   // pending return jumps

    XmmCache*        cache;                                          // live xmm register cache

    // callee-saved constant registers
    int              mask_reg;                                     // reg holding the qnan tag mask (rbx or r11)
    int              tagmask_reg;                                  // reg holding X86_TAG_MASK, or -1
    int              strtag_reg;                                   // reg holding the string tag bits, or -1
    int              tabletag_reg;                                  // reg holding the table tag bits, or -1
    int              const_save_base;                              // first frame slot for const-reg saves
    int              n_const_regs;                                  // number of hoisted const regs

    // trailing-pool literals (callee table slot addresses) for rip-relative calls
#define X86_FUNC_ADDR_LITERALS 32                             // max pooled call literals
    uint64_t         func_addr_literal[X86_FUNC_ADDR_LITERALS]; // &ctx->func_table[idx]
    int              func_addr_target[X86_FUNC_ADDR_LITERALS];  // callee idx of each literal
    int              func_addr_count;                              // literals recorded so far

    int*             slot_pocket_gpr;                                // slot -> pocket gpr index, or -1
    int*             slot_to_pocket;                                 // pocket gpr index -> slot, or -1
    int              n_pockets;                                      // assigned pocket gprs
    int              pocket_slot_base;                               // first frame slot reserved for pocket saves
    int              base_frame;                                     // aligned rbp-relative frame base

    bool             func_has_backward_jump;                         // any jump present (disables dead-store elim)

    const uint64_t*  nonref_masks;                                  // per-pc NONREF bitmask, NULL when untracked
    const uint64_t*  mustref_masks;                               // per-pc MUSTREF bitmask, NULL when untracked
    const uint64_t*  live_out_masks;                               // per-pc LIVE-OUT bitmask, NULL when untracked
    uint64_t         cleanup_keep_mask;                            // slots the exit walk/cleanup still reads
    uint64_t         ret_transfer_mask;                             // returned slot whose ref transfers to the caller

    int              pc;                                             // current bytecode pc
    Instruction*     inst;                                           // current instruction
    int              d, a, b;                                        // operands[0], operands[1], operands[2]
    Opcode           op;                                             // current opcode

    bool             did_flush;                                      // handler already flushed / snapped the cache
    bool             prefer_xmm0;                                    // next op returns into this dest (xmm0 hint)
} X86FuncEmitState;

// true when the cfg type flow could not prove this pc's operands are plain
// numbers: the strict tier must emit the checked base path for this instruction
static inline bool x86_tf_needs_check(const X86FuncEmitState* st, uint8_t bits) {
    return st->is_pure && st->tf_checked != NULL &&
           (st->tf_checked[st->pc - st->start] & bits) != 0;
}

// per-instruction loop body emit state, shared by every loop category handler
typedef struct X86LoopBodyState {
    const X86_64Abi* abi;                                            // active abi descriptor
    JITContext*      ctx;                                            // owning jit context
    CodeBuf*         cb;                                             // destination code buffer
    XmmCache*        cache;                                          // live xmm register cache
    JitLoopInfo*     info;                                           // loop being emitted
    BytecodeChunk*   chunk;                                          // bytecode being compiled
    bool             is_pure;                                        // true: fast double arith; false: base helpers
    int              pc;                                             // bytecode pc of the current instruction
    int              const_slot;                                     // reserved frame slot holding 1.0
    int              save_slot;                                      // reserved frame slot for frame_reg spilling

    Instruction*     inst;                                           // current instruction
    int              d, a, b;                                        // operands[0], operands[1], operands[2]
    Opcode           op;                                             // current opcode

    bool             touched_nan_check;                              // emit NaN->none rewrite after the handler
} X86LoopBodyState;

// nan-boxed string tag bits (QNAN | TAG_STRING<<48)
#define X86_STR_CONST_BITS (X86_QNAN_MASK | ((uint64_t)TAG_STRING << 48))

// returns the callee-saved gpr staging this loop-invariant immediate
static inline int x86_loop_staged_gpr(const X86LoopBodyState* st, uint64_t bits) {
    for (int i = 0; i < st->info->n_staged_consts; i++)
        if (st->info->staged_const_bits[i] == bits)                  // value-keyed lookup
            return st->info->staged_const_gpr[i];
    return -1;
}

// materializes a loop-invariant imm64 into a gpr
static inline void x86_loop_mov_imm64(X86LoopBodyState* st, int dst, uint64_t v) {
    int g = x86_loop_staged_gpr(st, v);                              // staged for this loop?
    if (g >= 0) x86_emit_mov_r64_r64(st->cb, dst, g);                 // mov dst, staged
    else        x86_emit_movabs_r64(st->cb, dst, v);                  // unstaged: movabs dst
}

// loads constant bits into an xmm: 5-byte movq from the staged register when available
static inline void x86_loop_const_to_xmm(X86LoopBodyState* st, int xmm, uint64_t bits) {
    int g = x86_loop_staged_gpr(st, bits);                           // staged for this loop?
    if (g >= 0) {                                                    // movq xmm, staged
        x86_emit_movq_xmm_gpr(st->cb, xmm, g);
        return;
    }
    x86_emit_movabs_rax(st->cb, bits);                               // unstaged: rax = bits
    x86_emit_movq_xmm_rax(st->cb, xmm);                              // xmm = rax
}

// loads the qnan tag mask into the function-tier mask register and returns it
static inline int x86_func_mask_reg(X86FuncEmitState* st) {
    if (st->mask_reg >= 0) return st->mask_reg;                     // hoisted in rbx
    x86_pool_load_const(st->cb, st->ctx, X86_R11, X86_POOL_QNAN_MASK);
    return X86_R11;                                                // transient scratch reg
}

static inline void x86_func_rip_fixup(X86FuncEmitState* st, size_t at, int imm_idx) {
    if (st->rip_fixup_count >= 256)                                  // pending rip fixups full?
        JIT_FATAL("rip fixup overflow in function %d", st->func_idx);
    st->rip_fixup_at[st->rip_fixup_count]  = at;                     // record disp32 field offset
    st->rip_fixup_imm[st->rip_fixup_count] = imm_idx;                // remember which pool entry
    st->rip_fixup_dbl[st->rip_fixup_count] = false;                  // int32-immediate pool slot
    st->rip_fixup_raw[st->rip_fixup_count] = false;                  // not a raw-bits pool slot
    st->rip_fixup_count++;
}

// emits the deferred guard cold blocks after the body; patches each jp
void x86_func_flush_guard_blocks(X86FuncEmitState* st);

// records a rip-relative fixup against a pooled double constant
static inline void x86_func_dbl_fixup(X86FuncEmitState* st, size_t at, int dbl_idx) {
    if (st->rip_fixup_count >= 256)                                  // pending rip fixups full?
        JIT_FATAL("rip fixup overflow in function %d", st->func_idx);
    st->rip_fixup_at[st->rip_fixup_count]  = at;                     // record disp32 field offset
    st->rip_fixup_imm[st->rip_fixup_count] = dbl_idx;                 // which double entry
    st->rip_fixup_dbl[st->rip_fixup_count] = true;                   // double-constant pool slot
    st->rip_fixup_raw[st->rip_fixup_count] = false;                  // not a raw-bits pool slot
    st->rip_fixup_count++;
}

// records a rip-relative fixup against a pooled raw-bits constant
static inline void x86_func_raw_fixup(X86FuncEmitState* st, size_t at, int raw_idx) {
    if (st->rip_fixup_count >= 256)                                  // pending rip fixups full?
        JIT_FATAL("rip fixup overflow in function %d", st->func_idx);
    st->rip_fixup_at[st->rip_fixup_count]  = at;                     // record disp32 field offset
    st->rip_fixup_imm[st->rip_fixup_count] = raw_idx;                 // which raw-bits entry
    st->rip_fixup_dbl[st->rip_fixup_count] = false;                  // not a double pool slot
    st->rip_fixup_raw[st->rip_fixup_count] = true;                   // raw-bits constant pool slot
    st->rip_fixup_count++;
}

static inline void x86_func_jump_fixup(X86FuncEmitState* st, size_t at, int target_pc) {
    st->fixups[st->fixup_count].patch_at  = at;                      // record rel32 placeholder offset
    st->fixups[st->fixup_count].target_pc = target_pc;               // remember target pc
    st->fixup_count++;
}

static inline void x86_func_tab_fixup(X86FuncEmitState* st, size_t at, int target_pc) {
    if (st->tab_fixup_count >= 256)                                  // pending table slots full?
        JIT_FATAL("jump-table slot overflow in function %d", st->func_idx);
    st->tab_fixup_at[st->tab_fixup_count] = at;                      // record 8-byte slot offset
    st->tab_fixup_pc[st->tab_fixup_count] = target_pc;               // target pc each slot must resolve to
    st->tab_fixup_count++;
}

// emits jcc rel32 with a placeholder; returns the offset of the rel32 field
static inline size_t x86_func_emit_jcc32(CodeBuf* cb, uint8_t jcc) {
    emit_u8(cb, 0x0F); emit_u8(cb, jcc);                             // jcc rel32 opcode
    size_t at = cb->len;                                            // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// emits jmp rel32 with a placeholder; returns the offset of the rel32 field
static inline size_t x86_func_emit_jmp32(CodeBuf* cb) {
    emit_u8(cb, 0xE9);                                              // jmp rel32 opcode
    size_t at = cb->len;                                            // placeholder offset
    emit_i32(cb, 0);
    return at;
}

// patches a pending rel32 placeholder (jcc or jmp) to the given target
static inline void x86_func_emit_patch_jcc32_to(CodeBuf* cb, size_t at, size_t target) {
    int32_t rel = (int32_t)target - (int32_t)(at + 4);               // rel32 distance
    memcpy(cb->buf + at, &rel, 4);                                  // write rel32
}

static inline void x86_func_emit_patch_jmp32_to(CodeBuf* cb, size_t at, size_t target) {
    x86_func_emit_patch_jcc32_to(cb, at, target);                   // same rel32 math
}

// function body category entry points
void x86_func_emit_move (X86FuncEmitState* st);                      // OP_MOVE, OP_LOAD_*
void emit_call_or_self(X86FuncEmitState* st, int callee);            // direct rel32 / pooled literal / movabs
void x86_func_emit_move_plain(X86FuncEmitState* st);                 // basic tier: raw copy for proven non-ref move
void x86_func_emit_arith(X86FuncEmitState* st);                      // OP_ADD..OP_DEC
void x86_func_emit_cmp  (X86FuncEmitState* st);                      // OP_CMP_*
void x86_func_emit_jump (X86FuncEmitState* st);                      // OP_JUMP*, OP_JUMP_IF_*
void x86_func_emit_match(X86FuncEmitState* st);                      // OP_JUMP_MATCH_*, OP_SWITCH_*
void x86_func_emit_call (X86FuncEmitState* st);                      // OP_CALL_*, OP_RETURN*
void x86_func_emit_basic(X86FuncEmitState* st);                      // standard-opcode tier helpers
void x86_func_emit_pre_decref(X86FuncEmitState* st);                 // release dest before a raw store
bool x86_slot_proved_nonref(const X86FuncEmitState* st, int slot);   // nonref dataflow gate for calls
bool x86_slot_proved_mustref(const X86FuncEmitState* st, int slot);  // mustref dataflow gate for stores
bool x86_func_call_needs_check(X86FuncEmitState* st);                // strict/interpreted callee?
void x86_func_emit_call_checked(X86FuncEmitState* st, int argc);     // checked args-stack call
bool x86_func_emit_table_get_const_inline(X86FuncEmitState* st);      // basic tier: inline tier-0 walk
bool x86_func_emit_table_set_const_inline(X86FuncEmitState* st);     // basic tier: inline tier-0 walk
void x86_func_emit_eq_ladder(X86FuncEmitState* st, int xa, int xb);  // basic tier: inline == test

// pure-tier liveness gate: true when `slot` is read before its next write on some path out of `pc`
static inline bool x86_slot_live_after(const X86FuncEmitState* st, int pc, int slot) {
    if (slot < 0 || slot >= 64) return true;                        // untracked slots stay live
    if (st->live_out_masks)                                         // cfg fixpoint available
        return (st->live_out_masks[pc - st->start] >> slot) & 1ULL;
    return slot_read_before_write(st->chunk, pc + 1, st->end, slot); // linear fallback
}

// merge/call-site flush that stores only slots still needed downstream
void x86_func_flush_live(X86FuncEmitState* st);

// loop body category entry points
void x86_loop_emit_move (X86LoopBodyState* st);                      // OP_MOVE, OP_LOAD_*, OP_LOAD/STORE_GLOBAL
void x86_loop_emit_arith(X86LoopBodyState* st);                      // OP_ADD..OP_DEC
void x86_loop_emit_cmp  (X86LoopBodyState* st);                      // OP_CMP_*
void x86_loop_release_dst(X86LoopBodyState* st);                     // decref a maybe-ref slot before overwrite
void x86_loop_emit_call (X86LoopBodyState* st);                      // OP_CALL_*
void x86_loop_emit_table(X86LoopBodyState* st);                      // OP_TABLE_*
void x86_loop_emit_basic(X86LoopBodyState* st);                      // standard-opcode tier helpers

// loop entry / dispatch helpers (defined in x86_64_emit_loop.c)
void emit_loop_body_instr(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                          XmmCache* cache, int pc, int const_slot, int save_slot,
                          JitLoopInfo* info, bool is_pure);
size_t emit_loop_iteration(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                           XmmCache* cache, JitLoopInfo* info, int const_slot,
                           int save_slot, bool iter_in_xmm, int step_sign,
                           bool needs_helper, bool is_pure, XmmCache* out_exit_cache);
bool loop_is_safe_to_emit(JITContext* ctx, JitLoopInfo* info);

// scans the loop body for loop-invariant constants
void x86_loop_stage_consts(JITContext* ctx, JitLoopInfo* info, int body_start,
                           int body_end, const int* extra_reserved, int n_extra);
bool x86_64_emit_numeric_loop(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                              JitLoopInfo* info, int step_sign, bool is_pure, void** out_fn);
// gpr integer-loop variant (values live in gprs end to end; gate-checked at entry)
bool x86_64_emit_numeric_loop_gpr(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                                  JitLoopInfo* info, int step_sign, void** out_fn);
bool x86_64_emit_loop_slow(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                           JitLoopInfo* info, int step_sign, void** out_fn);
bool x86_64_emit_table_iter_loop(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                                 JitLoopInfo* info, void** out_fn);
bool x86_64_emit_cond_enter_loop(const X86_64Abi* abi, JITContext* ctx, CodeBuf* cb,
                                 JitLoopInfo* info, int step_sign, void** out_fn);

#endif // SINTER_JIT_X86_64_EMIT_INTERNAL_H