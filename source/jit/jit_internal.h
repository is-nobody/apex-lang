// source/jit/jit_internal.h
// Implementation of shared JIT internal types for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_JIT_INTERNAL_H
#define SINTER_JIT_INTERNAL_H

#include "jit.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <setjmp.h>

// innermost active jit_fatal longjmp target
extern __thread jmp_buf* jit_bail_jmp;

// fast-path builtin sites emit far more than the 256-per-pc baseline
size_t x86_builtin_site_budget(BytecodeChunk* chunk, int start, int end);

// upper bound on slots any backend can track
#define JIT_MAX_SLOTS 256

// upper bound on distinct immediates tracked per loop body
#define JIT_MAX_IMMS 8

// upper bound on loop-invariant constants staged into callee-saved gprs per loop
#define JIT_MAX_STAGED_CONSTS 4

// upper bound on loop-invariant computed table keys hoisted out of the hot path
#define JIT_MAX_HOISTED_KEYS 4

// per-pc strict-tier fallback flags: when the cfg type flow cannot prove an
// operand is a plain number at this pc, the strict emitter must take the
// checked base path instead of the unchecked raw-double fast path
#define TF_CHK_A 0x01  // operands[1] unproven: checked base path
#define TF_CHK_B 0x02  // operands[2] unproven: checked base path
#define TF_CHK_D 0x04  // operands[0] read unproven (INC/DEC in-place)

// growable byte buffer used during code emission
typedef struct {
    uint8_t* buf;  // destination buffer (mmap'd)
    size_t   len;  // bytes written so far
    size_t   cap;  // total buffer capacity
} CodeBuf;

// pending jump whose target is not yet known
typedef struct {
    size_t patch_at;   // offset in code buffer of the 4-byte rel32 placeholder
    int    target_pc;  // bytecode pc that the jump should resolve to
} JumpFixup;

// loop kind: distinguishes the entry opcode family
typedef enum {
    JIT_LOOP_NUMERIC_FOR = 0,  // OP_FOR_NEXT entry
    JIT_LOOP_CONDITION   = 1,  // OP_JUMP_IF_* entry
    JIT_LOOP_TABLE_ITER  = 2,  // OP_TABLE_ITER_NEXT entry
    JIT_LOOP_COND_ENTER  = 3,  // arbitrary entry pc; body exits via JUMP_IF_FALSE past back edge
} JitLoopKind;

// gpr integer-loop plan: a straight-line, table-free, call-free loop body whose
// arithmetic is provably integer-only, lowered entirely into general-purpose
// registers (no xmm mixing). the runtime gate (jit_gpr_loop_gate) replays this
// plan on the live register values to prove the whole execution stays inside
// the exactly-representable integer range before the variant is entered.
#define JIT_GPR_MAX_OPS   24    // max recorded body value ops
#define JIT_GPR_MAX_SLOTS 6     // max pocket-mapped slots (incl. counter/bound)
#define JIT_GPR_BAD_IDX   0xFF  // "no slot" marker inside plan tables
#define JIT_GPR_MIN_TRIPS 4096  // below this trip count the gate costs more than it saves

typedef struct JitGprLoopOp {
    uint8_t op;       // opcode of the body instruction
    uint8_t d;        // plan-slot index of operands[0], or JIT_GPR_BAD_IDX
    uint8_t a;        // plan-slot index of operands[1], or JIT_GPR_BAD_IDX
    uint8_t b;        // plan-slot index of operands[2], or JIT_GPR_BAD_IDX
    int32_t imm;      // immediate operand (loads / imm arithmetic)
} JitGprLoopOp;

typedef struct JitGprLoopPlan {
    uint8_t built;      // plan successfully built (emitter succeeded once)
    uint8_t kind;       // 0: numeric-for, 1: condition reg-reg, 2: condition imm
    uint8_t n_slots;    // participating slots below
    uint8_t n_ops;      // recorded body ops (after dead-store elimination)
    uint8_t counter_idx;  // plan-slot index of the numeric-for counter, or BAD_IDX
    uint8_t bound_idx;    // plan-slot index of the bound slot, or BAD_IDX (imm)
    uint8_t walker_idx;   // plan-slot index of the condition walker, or BAD_IDX
    uint8_t entry_op;     // entry compare opcode (condition kinds)
    int32_t step_imm;     // numeric-for literal step (0: none)
    int32_t bound_imm;    // immediate bound (condition imm kind)
    int16_t slope;        // condition walker's constant per-iteration stride (0: numeric-for)
    uint8_t slots[JIT_GPR_MAX_SLOTS];   // bytecode slot ids, pocket order
    uint8_t live_in[JIT_GPR_MAX_SLOTS]; // 1: slot is loop live-in (gate-checked + seeded)
    JitGprLoopOp ops[JIT_GPR_MAX_OPS];  // body ops in pc order
} JitGprLoopPlan;

// how a live-in slot is validated before the native loop runs
typedef enum {
    JIT_SLOT_NUM = 0,       // must satisfy IS_NUMBER at loop entry
    JIT_SLOT_TABLE,         // must be a table with usable array part
    JIT_SLOT_TABLE_ANY,     // must be a table; used by *_KEY_STR helpers, accepts hash-only tables
    JIT_SLOT_NUM_PROVEN,    // statically numeric and unchanged by the loop
    JIT_SLOT_ANY,           // any type; only read by basic helpers that check at runtime
} JitSlotKind;

// table usage detected inside a numeric loop body (baseline: at most one table per loop)
typedef struct {
    bool used;               // any table op seen?
    int  slot;               // register holding the table
    int  min_count;          // required array_count (max static index accessed)
    int  max_idx;            // for SET_INT: required array_capacity
    bool written;            // has OP_TABLE_SET_INT
    bool indexed_by_counter; // has OP_TABLE_GET with key == for_var_reg
    bool volatile_slot;      // primary table slot is rewritten inside the body
} JitTableUse;

// one numeric loop detected inside a function
typedef struct {
    int  entry_pc;      // first bytecode of the loop body
    int  back_edge_pc;  // JUMP returning to entry_pc
    int  exit_pc;       // bytecode reached when the loop exits
    JitLoopKind kind;   // which family of entry opcodes

    int  for_var_reg;   // FOR_NEXT: counter slot; -1 otherwise
    int  for_end_reg;   // FOR_NEXT: end bound slot; -1 otherwise
    int  for_step_reg;  // FOR_NEXT: step slot; -1 otherwise
    int  for_end_cache_slot;   // private native-frame copy of the end bound
    int  for_step_cache_slot;  // private native-frame copy of the step
    int  step_sign;     // FOR_NEXT: statically known step sign (-1/0/+1)
    int  for_step_value;    // FOR_NEXT: literal step value when known, 0 otherwise
    int  for_var_gpr;       // for_var integer counter in a callee-saved gpr, -1 if unused
    int  for_var_gpr_slot;  // stack save slot for the counter gpr, -1 if unused
    bool for_var_frame_safe;  // true when no body op reads frame[for_var] directly
    bool for_var_value_unused;  // true when the body never reads the counter as a value
    bool for_var_body_written;  // true when the body (not the loop header) rewrites the counter slot

    uint64_t live_in;   // bitmask of slots read inside the loop
    uint64_t live_out;  // bitmask of slots written inside the loop AND needed after
    uint64_t written_slots;  // every slot written inside the loop (pre-narrowing)
    uint64_t ref_writes;  // slots whose last in-loop write came from TABLE_GET/_INT
    uint64_t tagged_slots;  // slots that may hold tagged (non-number) values in-body
    uint64_t escape_slots;  // slots whose raw bits cross an in-loop helper/table boundary

    JitSlotKind live_in_kind[JIT_MAX_SLOTS];  // per-slot validation kind
    bool        touches_tables;               // any table op seen -> NaN checks on arithmetic

    JitTableUse table;  // baseline: at most one table per loop

    int  n_cached_tables;         // extra loop-invariant tables cached in callee-saved gprs
    int  cached_table_slot[4];    // bytecode slots whose array_part pointer is cached
    int  cached_table_gpr[4];     // gpr holding each cached slot's array_part

    int  n_derived_caches;        // derived invariants: slots computed once from invariant inputs
    int  derived_slot[2];         // bytecode slot whose value's array_part is cached
    int  derived_gpr[2];          // gpr holding the derived slot's array_part
    int  derived_src_gpr[2];      // gpr holding the source table's array_part
    int  derived_key_slot[2];     // invariant key slot used to index into the source table
    int  derived_producer_pc[2];  // pc of the producer TABLE_GET_NUM that computed this slot

    // loop-invariant computed table keys
    int n_hoisted_keys;                                 // number of hoisted keys
    int hoisted_key_slot[JIT_MAX_HOISTED_KEYS];         // bytecode slot of the key
    int hoisted_key_gpr[JIT_MAX_HOISTED_KEYS];          // pocket gpr, or -1 (frame slot)
    int hoisted_key_fslot[JIT_MAX_HOISTED_KEYS];        // int64 frame slot, or -1 (gpr in use)

    int  nregs;         // function frame size (max_registers)

    int  n_imms;                                  // number of distinct immediates precomputed
    struct { int32_t value; int slot; } imms[JIT_MAX_IMMS];  // value -> frame slot mapping
    bool imm_opt_ok;                              // all body immediates were precomputed

    // loop-invariant constant staging
    int      n_staged_consts;                                 // constants staged so far
    uint64_t staged_const_bits[JIT_MAX_STAGED_CONSTS];        // the exact immediate staged
    int      staged_const_gpr[JIT_MAX_STAGED_CONSTS];         // gpr holding each constant

    bool     uses_globals;  // true if the loop body reads or writes any global variable

    uint64_t str_slots;     // bitmask of slots the loop body writes string Values into

    bool     has_basic_ops;   // body uses standard-opcode helpers (refcounted stores)
    uint64_t owned_writes;    // slots whose in-loop writes hold owned (increfed) references
    bool     vec_only;        // refcount bookkeeping clashes
    bool     globals_via_helper;  // globals accessed through helpers, rbx stays free

    // transient emit state
    size_t*  bail_patch_at;   // offset of each pending bail rel32 field
    int      n_bail_patches;  // number of pending bail jumps

    bool trace_entered;  // SINTER_JIT_TRACE_BUILD: first-entry dump already printed?

    bool iter_live_xmm;  // numeric-for: iterator stays in xmm15

    void (*native_fn)(uint64_t*, uint64_t*);          // compiled entry for positive (or unknown) step
    void (*native_fn_neg)(uint64_t*, uint64_t*);      // compiled entry for negative step, NULL if not emitted
    void (*native_fn_vec)(uint64_t*, uint64_t*);      // simd variant, NULL when the body is not vectorizable
    int   vec_entries;                                // times the simd variant was offered
    int   vec_bails;                                  // times the simd variant bailed out
    int   vec_completes;                              // times it completed the loop natively
    int   vec_dst_tbl;                                // simd store target slot, -1 otherwise
    bool  vec_store_grows;                            // simd variant grows the store row itself
    int   vec_src_tbl[6];                             // simd source table slots, -1 otherwise
    int   vec_src_n;                                  // number of simd source tables
    void (*native_fn_slow)(uint64_t*, uint64_t*);     // slow-path entry (base arith), NULL if not emitted
    void (*native_fn_slow_neg)(uint64_t*, uint64_t*); // slow-path entry for negative step

    // gpr integer variant: all-integer straight-line bodies running in gprs;
    // selected by jit_gpr_loop_gate only after the simd variant declined
    JitGprLoopPlan gpr;                                // static plan shared by gate + emitter
    void (*native_fn_gpr)(uint64_t*, uint64_t*);       // gpr entry (positive literal step / condition)
    void (*native_fn_gpr_neg)(uint64_t*, uint64_t*);   // gpr entry for negative literal step
} JitLoopInfo;

// backend interface, declared before JITContext so the context can hold a pointer back to it
typedef struct JitBackend {
    const char* name;             // human-readable identifier ("x86-64")
    size_t bytes_per_instruction; // upper bound used for buffer sizing

    bool (*emit_function)(JITContext* ctx, CodeBuf* cb, int func_idx, void** out_fn);  // emits native code for a pure function
    bool (*emit_loop)(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                      int step_sign, void** out_fn);                                    // emits native code for a numeric or table loop
    bool (*emit_loop_slow)(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                           int step_sign, void** out_fn);                               // optional slow-path loop emitter (NULL if unsupported)
    bool (*emit_loop_vec)(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                          void** out_fn);                                                // optional simd vectorization emitter (NULL if unsupported)
    bool (*emit_loop_gpr)(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                          int step_sign, void** out_fn);                                  // optional gpr integer-loop emitter (NULL if unsupported)

    void* (*alloc_exec)(size_t size);          // os executable-memory allocation (mmap / VirtualAlloc)
    void  (*free_exec)(void* p, size_t size);  // release a region returned by alloc_exec
    bool  (*make_exec)(void* p, size_t size);  // flip rw -> rx on a region from alloc_exec
} JitBackend;

// per-chunk jit state
struct JITContext {
    BytecodeChunk* chunk;             // bytecode being compiled
    int  func_count;                  // number of functions in the chunk

    const JitBackend* backend;        // owning backend, used to free the code page

    bool*  pure;                      // per-function: fast op-set + call fixpoint (optimized tier)
    bool*  basic;                     // per-function: standard-opcode tier (helpers, always correct)
    bool*  strict_pure;               // per-function: strictly numeric-pure (verified via type flow)
    uint8_t** strict_checked;         // per-function: per-pc TF_CHK_* flags (strict fallbacks)
    bool*  has_native;                // per-function: has native code emitted?
    bool*  can_suspend;               // per-function: transitive await reachability (jit_op_call gate)
    JitReturnType* return_type;       // per-function: JIT_RET_NUMBER / BOOL / NONE
    int*   range_start;               // per-function: first bytecode pc
    int*   range_end;                 // per-function: one past last bytecode pc

    void**   func_table;              // runtime slots for each compiled function
    void**   many_table;              // runtime slots for many-arg entries (arity 3+)
    uint8_t* code;                    // executable code buffer
    size_t   code_size;               // size of that buffer

    size_t   pool_off;                // byte offset of the shared helper/constant pool in code
    size_t   pool_nslots;             // pool size in qwords, 0 until emitted

    int compiled_count;               // number of functions successfully emitted

    JitLoopInfo* loops;               // dynamic array of native loops
    int          loop_count;          // number of live entries
    int          loop_capacity;       // allocated capacity
    int*         pc_to_loop;          // code_count entries: -1 or index into loops[]
    uint64_t*    loop_bitmap;         // code_count bits: set where native loops enter

    void* vm;                         // opaque VM pointer for numeric-for seeding (set via jit_set_vm)

    bool*      scratch_is_target;     // reusable: jump-target marks, one per bytecode pc
    int32_t*   scratch_label_off;     // reusable: emitted label offset per bytecode pc
    size_t*    scratch_bail;          // reusable: bail rel32 offsets, one per bytecode pc
    size_t*    scratch_ret;           // reusable: return-jump rel32 offsets, one per bytecode pc
    JumpFixup* scratch_fixups;        // reusable: pending jump fixups, one per bytecode pc
    uint8_t*   scratch_code_buf;      // reusable: scratch emitter buffer for the loop fixpoint pass
    size_t     scratch_code_buf_cap;  // capacity of scratch_code_buf in bytes
};

// x86-64 backend (defined in source/jit/x86-64/x86_64.c)
extern const JitBackend jit_backend_x86_64;

// runs the full analysis pipeline on the chunk: function ranges, purity fixpoint, return kinds, loop candidates
bool jit_analyze(JITContext* ctx);


// appends one byte to the code buffer
static inline void emit_u8 (CodeBuf* b, uint8_t  v) { b->buf[b->len++] = v; }

// appends a little-endian u32 to the code buffer
static inline void emit_u32(CodeBuf* b, uint32_t v) { memcpy(b->buf+b->len, &v, 4); b->len += 4; }

// appends a little-endian u64 to the code buffer
static inline void emit_u64(CodeBuf* b, uint64_t v) { memcpy(b->buf+b->len, &v, 8); b->len += 8; }

// appends a little-endian i32 to the code buffer
static inline void emit_i32(CodeBuf* b, int32_t  v) { memcpy(b->buf+b->len, &v, 4); b->len += 4; }

#endif