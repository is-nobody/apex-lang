// source/vm/vm.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#include "array_arena.h"
#if SINTER_JIT_ENABLED
#include "jit.h"
#include "jit_ops.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <stddef.h>

// union for reinterpret double bits as uint64
typedef union { uint64_t u; double d; } du64;

#if SINTER_ASM_VM
// the asm vm entry point
Instruction* vm_asm_x86_64_run(VM* vm, Instruction* ip);
#endif

// the c interpreter loop itself, shared by both builds
static bool vm_c_loop(VM* vm, BytecodeChunk* chunk, Instruction* start_ip);

// fast unsigned itoa, no null terminator, returns digits written
static inline int vm_uitoa(char* buf, unsigned long long n) {
    if (n == 0) { buf[0] = '0'; return 1; }
    char tmp[24];
    int i = 0;
    while (n) { tmp[i++] = (char)('0' + (n % 10)); n /= 10; }
    for (int j = 0; j < i; j++) buf[j] = tmp[i - 1 - j];
    return i;
}

// fast signed itoa, handles LLONG_MIN without overflow
static inline int vm_itoa(char* buf, long long n) {
    if (n < 0) {
        buf[0] = '-';
        unsigned long long u = (unsigned long long)(-(n + 1)) + 1ULL;
        return 1 + vm_uitoa(buf + 1, u);
    }
    return vm_uitoa(buf, (unsigned long long)n);
}

// builds the per-chunk constant mirrors the asm kernel dispatches against
void vm_fill_const_caches(VM* vm, BytecodeChunk* chunk) {
    if (vm->const_cache_chunk == chunk && vm->const_cache_count == chunk->const_count) {
        return;                                          // same stream: caches stay warm
    }
    free(vm->const_value_cache);                         // release the previous stream's mirrors
    free(vm->const_str_cache);
    vm->const_value_cache = NULL;                        // publish empty state until the
    vm->const_str_cache = NULL;                           // refill succeeds completely
    vm->const_cache_count = 0;
    vm->const_cache_chunk = NULL;
    int n = chunk->const_count;
    if (n <= 0) return;
    uint64_t* values = (uint64_t*)calloc(n, sizeof(uint64_t));
    StringObject** strs = (StringObject**)calloc(n, sizeof(StringObject*));
    if (!values || !strs) {                              // allocation failed: kernel falls
        free(values);                                    // back to the multi-field decode
        free(strs);
        return;
    }
    for (int i = 0; i < n; i++) {
        Constant* c = &chunk->constants[i];
        switch (c->type) {
            case CONST_NUMBER: {
                du64 box;                                  // reinterpret, not convert:
                box.d = c->number_value;                   // keep the raw ieee bits
                values[i] = box.u;                         // unboxed double bits
                strs[i] = NULL;
                break;
            }
            case CONST_NONE:
                values[i] = MAKE_NONE();
                strs[i] = NULL;
                break;
            case CONST_BOOL:
                values[i] = MAKE_BOOL(c->bool_value != 0);
                strs[i] = NULL;
                break;
            case CONST_FUNCTION:
                values[i] = MAKE_FUNCTION(c->function_index);
                strs[i] = NULL;
                break;
            case CONST_STRING:
                // interned strings are immortal, so the boxed value needs no
                // refcount churn when copied into registers
                if (c->cached_str != NULL) {
                    StringObject* s = (StringObject*)c->cached_str;
                    if (!s->hash_computed) {              // precompute so the asm
                        uint32_t h = 5381;                // concat-key paths can
                        for (int k = 0; k < s->length; k++)  // resume from the cached
                            h = ((h << 5) + h) + (uint8_t)s->chars[k];  // prefix hash
                        s->hash = h;
                        s->hash_computed = true;
                    }
                    values[i] = MAKE_STRING(s);
                    strs[i] = s;
                } else {
                    values[i] = 0;                       // interning failed: decode on use
                    strs[i] = NULL;
                }
                break;
            default:
                values[i] = 0;                           // table/switch kinds: decode on use
                strs[i] = NULL;
                break;
        }
    }
    vm->const_value_cache = values;                      // publish only complete fills
    vm->const_str_cache = strs;
    vm->const_cache_count = n;
    vm->const_cache_chunk = chunk;
}

// main execution loop with direct threaded dispatch for performance
bool vm_execute(VM* vm, BytecodeChunk* chunk) {
    if (!vm || !chunk) return false;                      // validate arguments
    vm->chunk = chunk;                                    // store bytecode chunk
    vm->code = chunk->code;                               // pointer to instruction array
    vm->code_count = chunk->code_count;                   // total instruction count
    if (vm->const_ic_capacity < chunk->code_count       // grow for a bigger chunk, or
        || vm->const_ic_chunk != chunk) {               // refill for a different stream:
        const_ic_reset(vm);                             // release pinned tables before free
        if (vm->const_ic_capacity < chunk->code_count) {// same-chunk re-entries keep the
            free(vm->const_ic);                         // cache warm — a stale hit is made
            vm->const_ic = (TableConstIC*)calloc(       // impossible by the table identity +
                chunk->code_count, sizeof(TableConstIC));// generation guard in the handler
            vm->const_ic_capacity = vm->const_ic        // publish capacity only on success
                ? chunk->code_count : 0;
        }
        vm->const_ic_chunk = chunk;                     // remember who filled the cache
    }
    bool top_level = (vm->current_task == NULL);          // entering top-level or resuming a coroutine
    if (top_level) {
        vm->had_error = false;                            // reset error flag at top level only
    }
    vm->running = true;                                   // mark vm as running
    if (top_level) {                                      // top-level-only setup
        if (!vm_ensure_globals(vm, chunk->global_count)) {  // grow globals array for this chunk
            vm->had_error = true;                           // allocation failed or too many globals
            vm->running = false;
            return false;
        }
        vm->global_count = chunk->global_count;           // number of globals to initialise

        for (int i = 0; i < chunk->const_count; i++) {               // pre-intern string constants first
            Constant* c = &chunk->constants[i];                      // so JIT can read cached_str at emit time
            if (c->type == CONST_STRING && c->cached_str == NULL) {  // string not yet interned
                int len = (int)strlen(c->string_value);              // compute length once
                c->cached_str = string_intern(&vm->intern_table,     // intern into vm's table
                                              c->string_value, len);
            }
        }

#if SINTER_JIT_ENABLED
        // the jit stays available to both dispatchers: the asm vm runs
        // compiled loops and native callees through its C bridges, and the
        // c vm hooks them at its own back edges
        jit_destroy(vm->jit);
        vm->jit = NULL;

        if (sinter_jit_runtime_enabled) {
            vm->jit = jit_create(chunk);                  // compile numeric-pure functions
            if (vm->jit) jit_set_vm(vm->jit, vm);         // back-pointer for numeric-for reseed
        }
#endif
#if SINTER_JIT_ENABLED && SINTER_ASM_VM
        // align the asm dispatcher with the new jit state
        vm_asm_set_jit_gates(vm->jit != NULL);
#endif

        int needed_regs = chunk->functions[0].max_registers;  // registers needed by main function
        if (needed_regs < REGISTER_INITIAL_SIZE) {
            needed_regs = REGISTER_INITIAL_SIZE;              // enforce minimum frame size
        }
        if (!vm_ensure_frame_capacity(vm, 0, needed_regs)) {  // allocate or grow frame 0
            vm->had_error = true;                             // allocation failed
            vm->running = false;                              // stop execution
            return false;                                     // bail out
        }

        vm_fill_const_caches(vm, chunk);                    // pre-decode constants for the asm kernel

        if (!vm->preserve_globals) {
            for (int i = 0; i < chunk->global_count; i++) {
                vm->globals[i] = MAKE_NONE();                 // initialise each global slot
            }
        }
        vm->preserve_globals = false;                         // flag is one-shot
    }
    
    register Instruction* ip = top_level ? vm->code : &vm->code[vm->current_task->saved_ip];  // resume point or entry
    VM* prev_tls_vm = vm_tls_swap(vm);     // scope the tls tracker to this vm for the duration of the run
#if SINTER_ASM_VM
    // pure-asm vm with c-interpreter fallback
    while (vm->running) {
        Instruction* parked = vm_asm_x86_64_run(vm, ip);
        if (!vm->running) break;                    // halt / suspend / error
        // c fallback: run from the parked ip until halt/suspend; running
        // stays true — the loop's own halt/suspend/error exits clear it, and
        // the jit hooks test it after every native run
        vm_c_loop(vm, chunk, parked);               // C interpreter until halt/suspend
        break;                                      // fall to halt tail + drain
    }
    goto vm_halt_tail;
    vm_halt_tail: ;                                  // asm-only target; label lives
#else                                                 // inside the #if so the c-only
    vm_c_loop(vm, chunk, ip);                       // plain C interpreter for the whole run
#endif                                               // build sees no unused label
        vm->running = false;

        // drain scheduler on normal exit, skip on os.exit()
        if (top_level && !vm->had_error && !vm->exit_requested) {
            SavedVMContext saved_ctx;                   // snapshot of top-level pool
            vm_context_save(vm, &saved_ctx);

            int saved_iter_depth = vm->iterator_depth;  // snapshot of top-level numeric loop depth
            int saved_titer = vm->table_iter_depth;     // snapshot of top-level table iterator depth

            while (!vm->had_error && (vm->ready_count > 0 || vm->timers != NULL
                                      || vm->pending_workers > 0)) {
                bool ran = false;

                while (vm->ready_count > 0 && !vm->had_error) {
                    FutureObject* task = scheduler_pop(vm);   // take next task
                    ran = true;

                    vm_context_enter(vm, task);               // install task's private pool
                    vm_execute(vm, chunk);                    // run one slice
                    vm_context_capture(vm, task);             // save pool state back

                    vm_context_restore(vm, &saved_ctx);       // back to top-level pool
                    value_decref(MAKE_FUTURE(task));          // drop queue reference
                }
                if (vm->had_error) break;

                if (vm_drain_completions(vm) > 0) continue;  // finished workers woke futures

                if (vm->timers || vm->pending_workers > 0) { // wait on timers or workers
                    wait_for_next_timer(vm);
                    poll_timers(vm);
                } else if (!ran) {
                    break;              // queue empty, no timers, no workers — exit
                }
            }

            vm_context_restore(vm, &saved_ctx);             // restore top-level pool
            vm->iterator_depth = saved_iter_depth;
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = saved_titer;
        }
        vm_tls_restore(prev_tls_vm);  // leave the TLS tracker as we found it
        return !vm->had_error;                      // report success of the run
}

// the plain c interpreter: the classic computed-goto dispatch loop
static bool vm_c_loop(VM* vm, BytecodeChunk* chunk, Instruction* start_ip) {

    static void* dispatch_table[] = {
        [OP_MOVE]               = &&OP_MOVE_LABEL,
        [OP_LOAD_CONST]         = &&OP_LOAD_CONST_LABEL,
        [OP_LOAD_NUM_IMM]       = &&OP_LOAD_NUM_IMM_LABEL,
        [OP_LOAD_NUM]           = &&OP_LOAD_NUM_LABEL,
        [OP_LOAD_BOOL]          = &&OP_LOAD_BOOL_LABEL,
        [OP_LOAD_NONE]          = &&OP_LOAD_NONE_LABEL,

        [OP_ADD]                = &&OP_ADD_LABEL,
        [OP_SUB]                = &&OP_SUB_LABEL,
        [OP_MUL]                = &&OP_MUL_LABEL,
        [OP_DIV]                = &&OP_DIV_LABEL,
        [OP_MOD]                = &&OP_MOD_LABEL,
        [OP_ADD_IMM]            = &&OP_ADD_IMM_LABEL,
        [OP_SUB_IMM]            = &&OP_SUB_IMM_LABEL,
        [OP_MUL_IMM]            = &&OP_MUL_IMM_LABEL,
        [OP_DIV_IMM]            = &&OP_DIV_IMM_LABEL,
        [OP_MOD_IMM]            = &&OP_MOD_IMM_LABEL,
        [OP_NEG]                = &&OP_NEG_LABEL,
        [OP_INC]                = &&OP_INC_LABEL,
        [OP_DEC]                = &&OP_DEC_LABEL,

        [OP_JUMP]               = &&OP_JUMP_LABEL,
        [OP_JUMP_IF_FALSE]      = &&OP_JUMP_IF_FALSE_LABEL,
        [OP_JUMP_IF_EQ]         = &&OP_JUMP_IF_EQ_LABEL,
        [OP_JUMP_IF_NEQ]        = &&OP_JUMP_IF_NEQ_LABEL,
        [OP_JUMP_IF_EQ_NUM]     = &&OP_JUMP_IF_EQ_NUM_LABEL,
        [OP_JUMP_IF_NEQ_NUM]    = &&OP_JUMP_IF_NEQ_NUM_LABEL,
        [OP_JUMP_IF_LT]         = &&OP_JUMP_IF_LT_LABEL,
        [OP_JUMP_IF_GT]         = &&OP_JUMP_IF_GT_LABEL,
        [OP_JUMP_IF_LTE]        = &&OP_JUMP_IF_LTE_LABEL,
        [OP_JUMP_IF_GTE]        = &&OP_JUMP_IF_GTE_LABEL,
        [OP_JUMP_IF_EQ_IMM]     = &&OP_JUMP_IF_EQ_IMM_LABEL,
        [OP_JUMP_IF_NEQ_IMM]    = &&OP_JUMP_IF_NEQ_IMM_LABEL,
        [OP_JUMP_IF_LT_IMM]     = &&OP_JUMP_IF_LT_IMM_LABEL,
        [OP_JUMP_IF_GT_IMM]     = &&OP_JUMP_IF_GT_IMM_LABEL,
        [OP_JUMP_IF_LTE_IMM]    = &&OP_JUMP_IF_LTE_IMM_LABEL,
        [OP_JUMP_IF_GTE_IMM]    = &&OP_JUMP_IF_GTE_IMM_LABEL,

        [OP_JUMP_IF_NONE]       = &&OP_JUMP_IF_NONE_LABEL,
        [OP_JUMP_IF_NOT_NONE]   = &&OP_JUMP_IF_NOT_NONE_LABEL,

        [OP_JUMP_MATCH_NUM]     = &&OP_JUMP_MATCH_NUM_LABEL,
        [OP_JUMP_MATCH_STR]     = &&OP_JUMP_MATCH_STR_LABEL,
        [OP_JUMP_MATCH_BOOL]    = &&OP_JUMP_MATCH_BOOL_LABEL,
        [OP_JUMP_MATCH_NONE]    = &&OP_JUMP_MATCH_NONE_LABEL,
        [OP_JUMP_TABLE]         = &&OP_JUMP_TABLE_LABEL,
        [OP_SWITCH_STR]         = &&OP_SWITCH_STR_LABEL,
        [OP_SWITCH_NUM]         = &&OP_SWITCH_NUM_LABEL,

        [OP_CMP_EQ]             = &&OP_CMP_EQ_LABEL,
        [OP_CMP_NEQ]            = &&OP_CMP_NEQ_LABEL,
        [OP_CMP_EQ_NUM]         = &&OP_CMP_EQ_NUM_LABEL,
        [OP_CMP_NEQ_NUM]        = &&OP_CMP_NEQ_NUM_LABEL,
        [OP_CMP_LT]             = &&OP_CMP_LT_LABEL,
        [OP_CMP_GT]             = &&OP_CMP_GT_LABEL,
        [OP_CMP_LTE]            = &&OP_CMP_LTE_LABEL,
        [OP_CMP_GTE]            = &&OP_CMP_GTE_LABEL,
        
        [OP_FOR_INIT]           = &&OP_FOR_INIT_LABEL,
        [OP_FOR_NEXT]           = &&OP_FOR_NEXT_LABEL,
        [OP_FOR_NEXT_LOOP]      = &&OP_FOR_NEXT_LOOP_LABEL,
        [OP_TABLE_ITER_INIT]    = &&OP_TABLE_ITER_INIT_LABEL,
        [OP_TABLE_ITER_NEXT]    = &&OP_TABLE_ITER_NEXT_LABEL,
        [OP_TABLE_ITER_NEXT_KV] = &&OP_TABLE_ITER_NEXT_KV_LABEL,
        [OP_POP_ITER]           = &&OP_POP_ITER_LABEL,
        [OP_POP_TABLE_ITER]     = &&OP_POP_TABLE_ITER_LABEL,

        [OP_TABLE_GET]          = &&OP_TABLE_GET_LABEL,
        [OP_TABLE_GET_CONST]    = &&OP_TABLE_GET_CONST_LABEL,
        [OP_TABLE_GET_INT]      = &&OP_TABLE_GET_INT_LABEL,
        [OP_TABLE_GET_NUM]      = &&OP_TABLE_GET_NUM_LABEL,
        [OP_TABLE_GET_KEY_STR]  = &&OP_TABLE_GET_KEY_STR_LABEL,
        [OP_TABLE_SET]          = &&OP_TABLE_SET_LABEL,
        [OP_TABLE_SET_CONST]    = &&OP_TABLE_SET_CONST_LABEL,
        [OP_TABLE_SET_INT]      = &&OP_TABLE_SET_INT_LABEL,
        [OP_TABLE_SET_NUM]      = &&OP_TABLE_SET_NUM_LABEL,
        [OP_TABLE_SET_KEY_STR]  = &&OP_TABLE_SET_KEY_STR_LABEL,
        [OP_TABLE_APPEND]       = &&OP_TABLE_APPEND_LABEL,
        [OP_NEW_TABLE]          = &&OP_NEW_TABLE_LABEL,
        [OP_LOAD_TABLE]         = &&OP_LOAD_TABLE_LABEL,
        
        [OP_CONCAT]             = &&OP_CONCAT_LABEL,

        [OP_AND]                = &&OP_AND_LABEL,
        [OP_OR]                 = &&OP_OR_LABEL,
        
        [OP_PUSH_ARG]           = &&OP_PUSH_ARG_LABEL,
        [OP_CALL]               = &&OP_CALL_LABEL,
        [OP_CALL_BUILTIN]       = &&OP_CALL_BUILTIN_LABEL,
        [OP_CALL_0]             = &&OP_CALL_0_LABEL,
        [OP_CALL_1]             = &&OP_CALL_1_LABEL,
        [OP_CALL_2]             = &&OP_CALL_2_LABEL,
        [OP_RETURN]             = &&OP_RETURN_LABEL,
        [OP_RETURN_NUM]         = &&OP_RETURN_NUM_LABEL,
        [OP_RETURN_NUM_IMM]     = &&OP_RETURN_NUM_IMM_LABEL,
        [OP_RETURN_BOOL]        = &&OP_RETURN_BOOL_LABEL,
        [OP_RETURN_NONE]        = &&OP_RETURN_NONE_LABEL,

        [OP_ASYNC_CALL]         = &&OP_ASYNC_CALL_LABEL,
        [OP_ASYNC_CALL_BUILTIN] = &&OP_ASYNC_CALL_BUILTIN_LABEL,
        [OP_AWAIT]              = &&OP_AWAIT_LABEL,

        [OP_LOAD_GLOBAL]        = &&OP_LOAD_GLOBAL_LABEL,
        [OP_STORE_GLOBAL]       = &&OP_STORE_GLOBAL_LABEL,
        
        [OP_HALT]               = &&OP_HALT_LABEL,
    };
#if SINTER_JIT_ENABLED
    #define SINTER_TRY_JIT_LOOP() \
        do { \
            if (unlikely(sinter_jit_runtime_enabled && vm->jit != NULL)) { \
                int _cur = (int)(ip - vm->code); \
                if (likely(jit_loop_at(vm->jit, _cur))) { \
                    int _exit; \
                    JitLoopResult _r = jit_try_native_loop(vm->jit, _cur, (uint64_t*)regs, \
                                                        frame_cap[vm->current_frame], &_exit); \
                    if (_r == JIT_LOOP_RAN_NORMAL) { \
                        if (unlikely(!vm->running)) goto OP_HALT_LABEL; \
                        ip = &vm->code[_exit]; \
                        goto *dispatch_table[ip->opcode]; \
                    } \
                    if (_r == JIT_LOOP_RAN_FOR_NEXT) { \
                        if (unlikely(!vm->running)) goto OP_HALT_LABEL; \
                        vm->iterator_depth--; \
                        VM_SYNC_ITER_TOP(vm); \
                        ip = &vm->code[_exit]; \
                        goto *dispatch_table[ip->opcode]; \
                    } \
                    if (_r == JIT_LOOP_RAN_TABLE_ITER) { \
                        if (unlikely(!vm->running)) goto OP_HALT_LABEL; \
                        vm->table_iter_depth--; \
                        ip = &vm->code[_exit]; \
                        goto *dispatch_table[ip->opcode]; \
                    } \
                } \
            } \
        } while (0)
#else
    #define SINTER_TRY_JIT_LOOP() ((void)0)
#endif

    register Instruction* ip = start_ip;             // resume point passed by the caller
    register Value* regs = vm->registers;  // current frame registers in a register for speed
    register int* frame_cap = vm->frame_capacity;  // cached frame capacity array (stable per context)
    register int* frame_off = vm->frame_offset;    // cached frame offset array (may be rebuilt on growth)
    __builtin_prefetch(ip + 1, 0, 1);      // hint cpu to prefetch next instruction
    goto *dispatch_table[ip->opcode];      // jump to first opcode handler


    OP_MOVE_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int src = ip->operands[1];               // source register index
        Value sv = regs[src];                    // read source value
        Value old = regs[dest];                  // read old dest value
        if ((old & QNAN) == QNAN) {
            value_decref(old);                   // release old heap object
        }
        regs[dest] = sv;                         // copy source to dest
        if ((sv & QNAN) == QNAN) {
            value_incref(sv);                    // bump refcount for stored reference
        }
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_LOAD_CONST_LABEL: {
        int dest = ip->operands[0]; int const_idx = ip->operands[1];  // dest reg and constant pool index
        Constant* c = &chunk->constants[const_idx];  // fetch constant from pool
        value_decref(regs[dest]);                    // release old value in dest reg
        switch (c->type) {
            case CONST_NUMBER: 
                regs[dest] = MAKE_NUMBER(c->number_value);  // unboxed number, no refcount
                break;
            case CONST_STRING: 
                regs[dest] = MAKE_STRING((StringObject*)c->cached_str);  // use pre-interned string
                break;
            case CONST_FUNCTION:
                regs[dest] = MAKE_FUNCTION(c->function_index);  // store function index as tagged value
                break;
            case CONST_NONE:
                regs[dest] = MAKE_NONE();
                break;
            case CONST_BOOL: 
                regs[dest] = MAKE_BOOL(c->bool_value);
                break;
            default: 
                break;
        }
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_LOAD_NUM_IMM_LABEL: {
        int dest = ip->operands[0];                    // dest register index
        int value = ip->operands[1];                   // immediate integer value (0-65535)
        Value old = regs[dest];                        // read current value in dest register
        if (unlikely((old & QNAN) == QNAN)) {          // fast nan-boxing check: only nan-tagged values
            value_decref(old);                         // are heap objects needing refcount cleanup
        }                                              // unboxed numbers skip this branch entirely
        regs[dest] = MAKE_NUMBER((double)value);       // store unboxed number, no incref needed
        ip++; goto *dispatch_table[ip->opcode];        // advance to next instruction
    }
    OP_LOAD_NUM_LABEL: {
        int dest = ip->operands[0];                    // dest register index
        int const_idx = ip->operands[1];               // constant pool index for double value
        double value = chunk->constants[const_idx].number_value;  // fetch double from constant pool
        Value old = regs[dest];                        // read current value in dest register
        if (unlikely((old & QNAN) == QNAN)) {          // fast nan-boxing check: only nan-tagged values
            value_decref(old);                         // are heap objects needing refcount cleanup
        }                                              // unboxed numbers skip this branch entirely
        regs[dest] = MAKE_NUMBER(value);               // store unboxed double, no incref needed
        ip++; goto *dispatch_table[ip->opcode];        // advance to next instruction
    }
    OP_LOAD_BOOL_LABEL: {
        int dest = ip->operands[0];                    // dest register index
        Value old = regs[dest];                        // read current value in dest register
        if (unlikely((old & QNAN) == QNAN)) {          // heap objects are less common
            value_decref(old);                         // are heap objects needing refcount cleanup
        }                                              // unboxed numbers and other immediates skip this
        regs[dest] = MAKE_BOOL(ip->operands[1] != 0);  // store new bool value
        ip++; goto *dispatch_table[ip->opcode];        // advance to next instruction
    }
    OP_LOAD_NONE_LABEL: {
        int dest = ip->operands[0];                    // dest register index
        Value old = regs[dest];                        // read current value in dest register
        if (unlikely((old & QNAN) == QNAN)) {          // heap objects are less common
            value_decref(old);                         // are heap objects needing refcount cleanup
        }                                              // unboxed numbers and other immediates skip this
        regs[dest] = MAKE_NONE();                      // store none value (no incref needed, immediate)
        ip++; goto *dispatch_table[ip->opcode];        // advance to next instruction
    }

    OP_ADD_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // left operand bits
        uint64_t bv = regs[ip->operands[2]];     // right operand bits
        du64 a = {.u = av};                      // left as double
        du64 b = {.u = bv};                      // right as double
        double r = a.d + b.d;                    // perform addition
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (((av | bv) & QNAN) != QNAN) { // real IEEE 754 NaN (both operands plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // at least one operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_SUB_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // left operand bits
        uint64_t bv = regs[ip->operands[2]];     // right operand bits
        du64 a = {.u = av};                      // left as double
        du64 b = {.u = bv};                      // right as double
        double r = a.d - b.d;                    // perform subtraction
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (((av | bv) & QNAN) != QNAN) { // real IEEE 754 NaN (both operands plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // at least one operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_MUL_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // left operand bits
        uint64_t bv = regs[ip->operands[2]];     // right operand bits
        du64 a = {.u = av};                      // left as double
        du64 b = {.u = bv};                      // right as double
        double r = a.d * b.d;                    // perform multiplication
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (((av | bv) & QNAN) != QNAN) { // real IEEE 754 NaN (both operands plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // at least one operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_DIV_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // left operand bits
        uint64_t bv = regs[ip->operands[2]];     // right operand bits
        du64 a = {.u = av};                      // left as double
        du64 b = {.u = bv};                      // right as double
        double r = a.d / b.d;                    // IEEE 754 decides inf, -inf, nan
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (((av | bv) & QNAN) != QNAN) { // real IEEE 754 NaN (both operands plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // at least one operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_MOD_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // left operand bits
        uint64_t bv = regs[ip->operands[2]];     // right operand bits
        du64 a = {.u = av};                      // left as double
        du64 b = {.u = bv};                      // right as double
        double r = fmod(a.d, b.d);               // perform modulo
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (((av | bv) & QNAN) != QNAN) { // real IEEE 754 NaN (both operands plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // at least one operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_ADD_IMM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int left_reg = ip->operands[1];          // left operand register
        int imm = ip->operands[2];               // immediate integer right operand (0-65535)
        uint64_t av = regs[left_reg];            // left operand bits
        du64 a = {.u = av};                      // left as double
        double r = a.d + (double)imm;            // add immediate
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN (left was plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // left operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_SUB_IMM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int left_reg = ip->operands[1];          // left operand register
        int imm = ip->operands[2];               // immediate integer right operand (0-65535)
        uint64_t av = regs[left_reg];            // left operand bits
        du64 a = {.u = av};                      // left as double
        double r = a.d - (double)imm;            // subtract immediate
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN (left was plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // left operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_MUL_IMM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int left_reg = ip->operands[1];          // left operand register
        int imm = ip->operands[2];               // immediate integer right operand (0-65535)
        uint64_t av = regs[left_reg];            // left operand bits
        du64 a = {.u = av};                      // left as double
        double r = a.d * (double)imm;            // multiply by immediate
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN (left was plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // left operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_DIV_IMM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int left_reg = ip->operands[1];          // left operand register
        int imm = ip->operands[2];               // immediate integer right operand (0-65535)
        uint64_t av = regs[left_reg];            // left operand bits
        du64 a = {.u = av};                      // left as double
        double r = a.d / (double)imm;            // IEEE 754 decides inf, -inf, nan
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN (left was plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // left operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_MOD_IMM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int left_reg = ip->operands[1];          // left operand register
        int imm = ip->operands[2];               // immediate integer right operand (0-65535)
        uint64_t av = regs[left_reg];            // left operand bits
        du64 a = {.u = av};                      // left as double
        double r = fmod(a.d, (double)imm);       // perform modulo with immediate
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result: value, inf, -inf
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store result as number
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN (left was plain)
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // left operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_NEG_LABEL: {
        int dest = ip->operands[0];              // dest register index
        uint64_t av = regs[ip->operands[1]];     // operand bits
        du64 a = {.u = av};                      // operand as double
        double r = -a.d;                         // negate
        uint64_t old = regs[dest];               // old dest value

        if (likely(r == r)) {                    // normal result
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store negated value
        } else if (IS_PLAIN(av)) {               // real IEEE 754 NaN
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NUMBER(r);         // store NaN result
        } else {                                 // operand is not a number
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap object
            regs[dest] = MAKE_NONE();            // non-number operand: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_INC_LABEL: {
        int reg_idx = ip->operands[0];           // register index to increment
        uint64_t av = regs[reg_idx];             // current value bits

        if (likely(IS_PLAIN(av))) {              // current value is a plain number
            du64 a = {.u = av};                  // operand as double
            regs[reg_idx] = MAKE_NUMBER(a.d + 1.0);  // store incremented number
        } else {                                 // current value is not a number
            value_decref(av);                    // release old heap object
            regs[reg_idx] = MAKE_NONE();         // non-number: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }
    OP_DEC_LABEL: {
        int reg_idx = ip->operands[0];           // register index to decrement
        uint64_t av = regs[reg_idx];             // current value bits

        if (likely(IS_PLAIN(av))) {              // current value is a plain number
            du64 a = {.u = av};                  // operand as double
            regs[reg_idx] = MAKE_NUMBER(a.d - 1.0);  // store decremented number
        } else {                                 // current value is not a number
            value_decref(av);                    // release old heap object
            regs[reg_idx] = MAKE_NONE();         // non-number: yield none
        }

        ip++; goto *dispatch_table[ip->opcode];  // next instruction
    }

    OP_JUMP_LABEL:
        SINTER_TRY_JIT_LOOP();
        ip = &vm->code[ip->operands[0]];          // jump to target address
        goto *dispatch_table[ip->opcode];         // dispatch next instruction
    OP_JUMP_IF_FALSE_LABEL: {
        int cond_reg = ip->operands[1];           // register holding the condition
        if (!AS_BOOL(regs[cond_reg])) {           // if false, take the jump
            ip = &vm->code[ip->operands[0]];      // jump to target address
            goto *dispatch_table[ip->opcode];     // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];   // fall through to next instruction
    }
    OP_JUMP_IF_EQ_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];         // jump target address
        Value left = regs[ip->operands[1]];   // left operand
        Value right = regs[ip->operands[2]];  // right operand
        bool jump = false;     // flag to determine if jump should be taken
        if (IS_NONE(left) && IS_NONE(right)) {
            jump = true;       // both none are equal
        } else if (IS_NONE(left) || IS_NONE(right)) {
            jump = false;      // one is none, the other is not
        } else if (IS_NUMBER(left) && IS_NUMBER(right)) {
            jump = (AS_NUMBER(left) == AS_NUMBER(right));  // compare numeric values
        } else if (IS_STRING(left) && IS_STRING(right)) {
            jump = string_equal(AS_STRING(left), AS_STRING(right));  // compare string contents
        } else if (IS_BOOL(left) && IS_BOOL(right)) {
            jump = (AS_BOOL(left) == AS_BOOL(right));      // compare boolean values
        } else if (IS_TABLE(left) && IS_TABLE(right)) {
            jump = table_equal(AS_TABLE(left), AS_TABLE(right), 0);  // compare tables
        }
        if (jump) {
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_NEQ_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];         // jump target address
        Value left = regs[ip->operands[1]];   // left operand
        Value right = regs[ip->operands[2]];  // right operand
        bool jump = false;     // flag to determine if jump should be taken
        if (IS_NONE(left) && IS_NONE(right)) {
            jump = false;      // both none are equal, so not neq
        } else if (IS_NONE(left) || IS_NONE(right)) {
            jump = true;       // one is none, the other is not, so they are neq
        } else if (IS_NUMBER(left) && IS_NUMBER(right)) {
            jump = (AS_NUMBER(left) != AS_NUMBER(right));  // compare numeric values
        } else if (IS_STRING(left) && IS_STRING(right)) {
            jump = !string_equal(AS_STRING(left), AS_STRING(right));  // compare string contents
        } else if (IS_BOOL(left) && IS_BOOL(right)) {
            jump = (AS_BOOL(left) != AS_BOOL(right));      // compare boolean values
        } else if (IS_TABLE(left) && IS_TABLE(right)) {
            jump = !table_equal(AS_TABLE(left), AS_TABLE(right), 0);  // compare tables
        }
        if (jump) {
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_EQ_NUM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d == b.d) {                        // compare doubles for equality (no type checks)
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through to next instruction
    }
    OP_JUMP_IF_NEQ_NUM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d != b.d) {                        // compare doubles for inequality (no type checks)
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through to next instruction
    }
    OP_JUMP_IF_LT_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d < b.d) {                         // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_LTE_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d <= b.d) {                        // compare as doubles, less or equal
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_GT_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d > b.d) {                         // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_GTE_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        if (a.d >= b.d) {                        // compare as doubles, greater or equal
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_EQ_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d == imm) {                        // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_NEQ_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d != imm) {                        // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_LT_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d < imm) {                         // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_GT_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d > imm) {                         // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_LTE_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d <= imm) {                        // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }
    OP_JUMP_IF_GTE_IMM_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];            // jump target address
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        double imm = (double)ip->operands[2];    // immediate as double
        if (a.d >= imm) {                        // compare as doubles
            ip = &vm->code[target];              // jump to target
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        ip++; goto *dispatch_table[ip->opcode];  // fall through
    }

    OP_JUMP_IF_NONE_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];                    // jump target address
        Value v = regs[ip->operands[1]];                 // operand register
        if (v == MAKE_NONE()) {                          // single 64-bit compare, no type dispatch
            ip = &vm->code[target];                      // take the jump
            goto *dispatch_table[ip->opcode];
        }
        ip++; goto *dispatch_table[ip->opcode];          // fall through
    }
    OP_JUMP_IF_NOT_NONE_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int target = ip->operands[0];                    // jump target address
        Value v = regs[ip->operands[1]];                 // operand register
        if (v != MAKE_NONE()) {                          // single 64-bit compare, no type dispatch
            ip = &vm->code[target];                      // take the jump
            goto *dispatch_table[ip->opcode];
        }
        ip++; goto *dispatch_table[ip->opcode];          // fall through
    }

    OP_JUMP_MATCH_NUM_LABEL: {
        int target = ip->operands[0];              // jump target address
        int subj_reg = ip->operands[1];            // register holding subject value
        int const_idx = ip->operands[2];           // constant pool index for number
        Value subj = regs[subj_reg];               // fetch subject value

        if (IS_NUMBER(subj)) {                     // only numbers can match number cases
            double case_val = chunk->constants[const_idx].number_value;
            if (AS_NUMBER(subj) == case_val) {     // exact numeric equality
                ip = &vm->code[target];            // jump to case body
                goto *dispatch_table[ip->opcode];
            }
        }
        ip++; goto *dispatch_table[ip->opcode];    // no match, continue to next check
    }
    OP_JUMP_MATCH_STR_LABEL: {
        int target = ip->operands[0];              // jump target address
        int subj_reg = ip->operands[1];            // register holding subject value
        int const_idx = ip->operands[2];           // constant pool index for string
        Value subj = regs[subj_reg];               // fetch subject value

        if (IS_STRING(subj)) {                     // only strings can match string cases
            StringObject* case_obj = (StringObject*)chunk->constants[const_idx].cached_str;  // pre-interned case string
            if (string_equal(AS_STRING(subj), case_obj)) {  // content compare, hash already cached
                ip = &vm->code[target];            // jump to case body
                goto *dispatch_table[ip->opcode];
            }
        }
        ip++; goto *dispatch_table[ip->opcode];    // no match, continue to next check
    }
    OP_JUMP_MATCH_BOOL_LABEL: {
        int target = ip->operands[0];              // jump target address
        int subj_reg = ip->operands[1];            // register holding subject value
        int bool_val = ip->operands[2];            // expected boolean value 0 or 1
        Value subj = regs[subj_reg];               // fetch subject value

        if (IS_BOOL(subj) && AS_BOOL(subj) == (bool_val != 0)) {
            ip = &vm->code[target];                // jump to case body
            goto *dispatch_table[ip->opcode];
        }
        ip++; goto *dispatch_table[ip->opcode];    // no match, continue to next check
    }
    OP_JUMP_MATCH_NONE_LABEL: {
        int target = ip->operands[0];              // jump target address
        int subj_reg = ip->operands[1];            // register holding subject value
        Value subj = regs[subj_reg];               // fetch subject value

        if (IS_NONE(subj)) {                       // subject is none
            ip = &vm->code[target];                // jump to case body
            goto *dispatch_table[ip->opcode];
        }
        ip++; goto *dispatch_table[ip->opcode];    // no match, continue to next check
    }
    OP_JUMP_TABLE_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int subj_reg  = ip->operands[0];               // register holding the subject
        int min_val   = ip->operands[1];               // lowest case value
        int table_idx = ip->operands[2];               // constant pool index
        Value subj = regs[subj_reg];
        if (likely(IS_NUMBER(subj))) {                 // tables only match numbers
            double n = AS_NUMBER(subj);
            if (n == (double)(int)n) {                 // whole number
                int offset = (int)n - min_val;
                Constant* c = &chunk->constants[table_idx];
                if ((unsigned)offset < (unsigned)c->jump_table.count) {
                    ip = &vm->code[c->jump_table.addresses[offset]];
                    goto *dispatch_table[ip->opcode];
                }
            }
        }
        ip++; goto *dispatch_table[ip->opcode];        // miss: fall through to no_match JUMP
    }
    OP_SWITCH_STR_LABEL: {
        int subj_reg  = ip->operands[0];               // register holding the subject
        int table_idx = ip->operands[1];               // constant pool index of CONST_STR_SWITCH
        Constant* c   = &chunk->constants[table_idx];
        Value subj = regs[subj_reg];

        if (likely(IS_STRING(subj))) {                             // strings only
            StringObject* s = AS_STRING(subj);
            uint32_t h = s->hash;
            if (unlikely(!s->hash_computed)) {                     // lazy compute (matches string_get_hash)
                h = 5381;
                for (int i = 0; i < s->length; i++)
                    h = ((h << 5) + h) + (uint8_t)s->chars[i];
                s->hash = h;
                s->hash_computed = true;
            }
            int idx = (int)((h ^ c->str_switch.addend) & (uint32_t)c->str_switch.mask);
            StringSwitchEntry* e = &c->str_switch.entries[idx];
            if (e->target >= 0 && e->hash == h) {                  // slot live and hash matches
                StringObject* cs = (StringObject*)chunk->constants[e->case_const_idx].cached_str;
                if (cs == s ||                                     // interned-identity fast path
                    (cs->length == s->length &&
                     memcmp(cs->chars, s->chars, s->length) == 0)) {
                    ip = &vm->code[e->target];
                    goto *dispatch_table[ip->opcode];
                }
            }
        }
        ip = &vm->code[c->str_switch.default_pc];                  // miss / non-string: default arm
        goto *dispatch_table[ip->opcode];
    }
    OP_SWITCH_NUM_LABEL: {
        int subj_reg  = ip->operands[0];
        int table_idx = ip->operands[1];
        Constant* c   = &chunk->constants[table_idx];
        Value subj = regs[subj_reg];

        if (likely(IS_NUMBER(subj))) {
            double n = AS_NUMBER(subj);
            if (likely(n == n)) {                                  // reject NaN before hashing
                if (n == 0.0) n = 0.0;                             // canonicalize -0.0 -> +0.0
                uint64_t bits;
                memcpy(&bits, &n, 8);
                uint32_t h = 2166136261u;                          // FNV-1a on 64-bit pattern
                h ^= (uint32_t)bits;             h *= 16777619u;
                h ^= (uint32_t)(bits >> 32);     h *= 16777619u;
                h ^= h >> 15;                                       // avalanche (must match num_sw_hash)
                h *= 2246822519u;
                h ^= h >> 13;
                int idx = (int)((h ^ c->num_switch.addend) & (uint32_t)c->num_switch.mask);
                NumSwitchEntry* e = &c->num_switch.entries[idx];
                if (e->target >= 0 && e->bits == bits) {           // 64-bit bit-pattern equality
                    ip = &vm->code[e->target];
                    goto *dispatch_table[ip->opcode];
                }
            }
        }
        ip = &vm->code[c->num_switch.default_pc];                  // miss / non-number: default arm
        goto *dispatch_table[ip->opcode];
    }

    OP_CMP_EQ_LABEL: {
        int dest = ip->operands[0];              // dest register index
        Value left = regs[ip->operands[1]];      // left operand
        Value right = regs[ip->operands[2]];     // right operand
        int result = 0;                          // default to false
        if (IS_NONE(left) && IS_NONE(right)) {
            result = 1;                          // both none are equal
        }
        else if (IS_NONE(left) || IS_NONE(right)) {
            result = 0;                          // one is none, the other is not
        }
        else if (IS_NUMBER(left) && IS_NUMBER(right)) {
            result = (AS_NUMBER(left) == AS_NUMBER(right));      // compare numeric values
        }
        else if (IS_STRING(left) && IS_STRING(right)) {
            result = string_equal(AS_STRING(left), AS_STRING(right));  // compare string contents
        }
        else if (IS_BOOL(left) && IS_BOOL(right)) {
            result = (AS_BOOL(left) == AS_BOOL(right));          // compare boolean values
        }
        else if (IS_TABLE(left) && IS_TABLE(right)) {
            result = table_equal(AS_TABLE(left), AS_TABLE(right), 0);  // compare tables
        }
        if ((regs[dest] & QNAN) == QNAN) value_decref(regs[dest]);
        regs[dest] = MAKE_BOOL(result);          // store result as bool
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_NEQ_LABEL: {
        int dest = ip->operands[0];              // dest register index
        Value left = regs[ip->operands[1]];      // left operand
        Value right = regs[ip->operands[2]];     // right operand
        int result = 1;                          // default to true
        if (IS_NONE(left) && IS_NONE(right)) {
            result = 0;                          // both none are equal, so not neq
        }
        else if (IS_NONE(left) || IS_NONE(right)) {
            result = 1;                          // one is none, the other is not, so they are neq
        }
        else if (IS_NUMBER(left) && IS_NUMBER(right)) {
            result = (AS_NUMBER(left) != AS_NUMBER(right));      // compare numeric values
        }
        else if (IS_STRING(left) && IS_STRING(right)) {
            result = !string_equal(AS_STRING(left), AS_STRING(right));  // compare string contents
        }
        else if (IS_BOOL(left) && IS_BOOL(right)) {
            result = (AS_BOOL(left) != AS_BOOL(right));          // compare boolean values
        }
        else if (IS_TABLE(left) && IS_TABLE(right)) {
            result = !table_equal(AS_TABLE(left), AS_TABLE(right), 0);  // compare tables
        }
        if ((regs[dest] & QNAN) == QNAN) value_decref(regs[dest]);
        regs[dest] = MAKE_BOOL(result);          // store result as bool
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_EQ_NUM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d == b.d);      // compare doubles and store bool result (no type checks)
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_NEQ_NUM_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d != b.d);      // compare doubles and store bool result (no type checks)
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_LT_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d < b.d);       // compare and store bool result
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_GT_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d > b.d);       // compare and store bool result
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_LTE_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d <= b.d);      // compare and store bool result
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_CMP_GTE_LABEL: {
        int dest = ip->operands[0];              // dest register index
        du64 a = {.u = regs[ip->operands[1]]};   // reinterpret left operand as double via union
        du64 b = {.u = regs[ip->operands[2]]};   // reinterpret right operand as double via union
        regs[dest] = MAKE_BOOL(a.d >= b.d);      // compare and store bool result
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }

    OP_FOR_INIT_LABEL: {
        int var_reg = ip->operands[0];           // loop variable register
        int end_reg = ip->operands[1];           // end value register
        int step_reg = ip->operands[2];          // step value register
        vm->iterator_depth++;                    // push new iterator frame
        VM_SYNC_ITER_TOP(vm);
        if (unlikely(vm->iterator_depth >= VM_MAX_ITER_STACK)) {  // guard against stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Iterator stack overflow - "
                    "maximum nested loop depth (%d) exceeded.\n\033[0m",
                    VM_MAX_ITER_STACK);
            vm->had_error = true;                // set error flag
            vm->running = false;                 // stop execution
            goto OP_HALT_LABEL;                  // unwind through halt
        }

        Value vstart = regs[var_reg];
        Value vend   = regs[end_reg];
        Value vstep  = regs[step_reg];

        if (likely(IS_NUMBER(vstart) && IS_NUMBER(vend) && IS_NUMBER(vstep))) {
            vm->iterator_stack[vm->iterator_depth].index = AS_NUMBER(vstart);   // init start value
            vm->iterator_stack[vm->iterator_depth].end   = AS_NUMBER(vend);     // init end value
            vm->iterator_stack[vm->iterator_depth].step  = AS_NUMBER(vstep);    // init step value
        } else {
            vm->iterator_stack[vm->iterator_depth].index = 0.0;
            vm->iterator_stack[vm->iterator_depth].end   = 0.0;
            vm->iterator_stack[vm->iterator_depth].step  = 0.0;
        }

        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_FOR_NEXT_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int var_reg = ip->operands[0];          // loop variable register
        int end_or_size_reg = ip->operands[1];  // exit address when flag_or_exit == 0
        int flag_or_exit = ip->operands[2];     // 0 for numeric for, other for generic for
        if (flag_or_exit == 0) {                // numeric for loop
            int exit_addr = end_or_size_reg;    // address to jump when loop ends
            double c = vm->iterator_stack[vm->iterator_depth].index;   // current index
            double e = vm->iterator_stack[vm->iterator_depth].end;     // end value
            double s = vm->iterator_stack[vm->iterator_depth].step;    // step value
            if ((s > 0 && c <= e) || (s < 0 && c >= e)) {              // check if still within bounds
                vm->registers[var_reg] = MAKE_NUMBER(c);               // store current index to loop var
                vm->iterator_stack[vm->iterator_depth].index = c + s;  // advance index by step
                ip++;                              // move to loop body
                goto *dispatch_table[ip->opcode];  // dispatch next instruction
            } else {
                vm->iterator_depth--;              // pop iterator frame
                VM_SYNC_ITER_TOP(vm);
                ip = &vm->code[exit_addr];         // jump to exit address
                goto *dispatch_table[ip->opcode];  // dispatch next instruction
            }
        }
    }
    OP_FOR_NEXT_LOOP_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int var_reg = ip->operands[0];          // loop variable register
        int loop_addr = ip->operands[1];        // body start (back-edge target)
        double c = vm->iterator_stack[vm->iterator_depth].index;   // current index
        double e = vm->iterator_stack[vm->iterator_depth].end;     // end value
        double s = vm->iterator_stack[vm->iterator_depth].step;    // step value
        if ((s > 0 && c <= e) || (s < 0 && c >= e)) {              // still in bounds: jump back to body
            vm->registers[var_reg] = MAKE_NUMBER(c);
            vm->iterator_stack[vm->iterator_depth].index = c + s;
            ip = &vm->code[loop_addr];
            goto *dispatch_table[ip->opcode];
        }
        vm->iterator_depth--;                   // pop iterator frame
        VM_SYNC_ITER_TOP(vm);
        ip++;                                    // fall through to exit
        goto *dispatch_table[ip->opcode];
    }
    OP_TABLE_ITER_INIT_LABEL: {
        int table_reg = ip->operands[0];         // register holding the table to iterate
        Value tv = regs[table_reg];              // fetch table value
        vm->table_iter_depth++;                  // push new table iterator frame
        if (unlikely(vm->table_iter_depth >= VM_MAX_ITER_STACK)) {  // guard against stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Iterator stack overflow - "
                    "maximum nested table iteration depth (%d) exceeded.\n\033[0m",
                    VM_MAX_ITER_STACK);
            vm->had_error = true;                // set error flag
            vm->running = false;                 // stop execution
            goto OP_HALT_LABEL;                  // unwind through halt
        }
        TableIterState* iter = &vm->table_iters[vm->table_iter_depth];  // get current iterator state
        if (!IS_TABLE(tv)) {                     // not a table, set empty iterator
            iter->table = NULL;                  // mark as invalid
            iter->array_index = 0;               // reset array index
            iter->bucket_index = 0;              // reset bucket index
            iter->current_entry = NULL;          // reset current entry
        } else {
            iter->table = AS_TABLE(tv);          // store table pointer
            iter->array_index = 0;               // start at first array element
            iter->bucket_index = 0;              // start at first hash bucket
            iter->current_entry = NULL;          // no current entry yet
            iter->start_generation = iter->table->generation;  // record generation at init
        }
        ip++;                                    // advance to next instruction
        goto *dispatch_table[ip->opcode];        // dispatch next instruction
    }
    OP_TABLE_ITER_NEXT_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int var_reg = ip->operands[0];           // register to store the key
        int exit_addr = ip->operands[2];         // address to jump when iteration ends
        TableIterState* iter = &vm->table_iters[vm->table_iter_depth];  // get current iterator state
        Table* t = iter->table;                  // fetch table pointer
        if (t == NULL) {                         // empty or invalid table
            vm->table_iter_depth--;              // pop iterator frame
            ip = &vm->code[exit_addr];           // jump to exit
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        if (t->generation != iter->start_generation) {
            // table mutated during iteration: bail out cleanly instead of dereferencing a freed iter->current_entry
            vm->table_iter_depth--;              // pop iterator frame
            ip = &vm->code[exit_addr];           // jump to exit
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        while (iter->array_index < t->array_count) {   // iterate over array part
            int idx = iter->array_index++;             // get current index and advance
            if (!IS_NONE(t->array_part[idx])) {        // slot is occupied
                value_decref(regs[var_reg]);           // release old key in var reg
                regs[var_reg] = t->array_part[idx];    // store the value (not index)
                value_incref(regs[var_reg]);           // bump refcount for stored value
                ip++;                                  // advance to loop body
                goto *dispatch_table[ip->opcode];      // dispatch next instruction
            }
        }
        // hash part: the bucket index only gates advancing to a new bucket.
        // once a chain is in flight the remaining entries must still be
        // yielded even when the bucket cursor has reached capacity
        while (iter->bucket_index < t->capacity || iter->current_entry != NULL) {
            if (t->entries == NULL) {                 // no hash part allocated (lazy init)
                vm->table_iter_depth--;               // pop iterator frame
                ip = &vm->code[exit_addr];            // jump to exit
                goto *dispatch_table[ip->opcode];     // dispatch next instruction
            }
            if (iter->current_entry == NULL) {        // need to advance to next bucket
                iter->current_entry = t->entries[iter->bucket_index++];  // get first entry in bucket
                continue;                             // retry with the new entry
            }
            TableEntry* entry = iter->current_entry;  // get current entry
            iter->current_entry = entry->next;        // advance to next entry in chain
            value_decref(regs[var_reg]);              // release old key in var reg
            regs[var_reg] = entry->value;             // store the value (not key)
            value_incref(regs[var_reg]);              // bump refcount for the stored key
            ip++;                                     // advance to loop body
            goto *dispatch_table[ip->opcode];         // dispatch next instruction
        }
        vm->table_iter_depth--;              // no more entries, pop iterator frame
        ip = &vm->code[exit_addr];           // jump to exit
        goto *dispatch_table[ip->opcode];    // dispatch next instruction
    }
    OP_TABLE_ITER_NEXT_KV_LABEL: {
        SINTER_TRY_JIT_LOOP();
        int key_reg = ip->operands[0];               // register to store the key
        int var_reg = ip->operands[1];               // register to store the value
        int exit_addr = ip->operands[2];             // address to jump when iteration ends
        TableIterState* iter = &vm->table_iters[vm->table_iter_depth];  // get current iterator state
        Table* t = iter->table;                      // fetch table pointer
        if (t == NULL) {                             // empty or invalid table
            vm->table_iter_depth--;                  // pop iterator frame
            ip = &vm->code[exit_addr];               // jump to exit
            goto *dispatch_table[ip->opcode];        // dispatch next instruction
        }
        if (t->generation != iter->start_generation) {  // mutated during iteration
            vm->table_iter_depth--;                  // pop iterator frame
            ip = &vm->code[exit_addr];               // jump to exit
            goto *dispatch_table[ip->opcode];        // dispatch next instruction
        }
        while (iter->array_index < t->array_count) {  // iterate over array part
            int idx = iter->array_index++;             // get current index and advance
            if (!IS_NONE(t->array_part[idx])) {        // slot is occupied
                value_decref(regs[key_reg]);           // release old key in key reg
                regs[key_reg] = MAKE_NUMBER(idx + 1);  // array key is the 1-based position
                value_decref(regs[var_reg]);           // release old value in var reg
                regs[var_reg] = t->array_part[idx];    // store the value
                value_incref(regs[var_reg]);            // bump refcount for stored value
                ip++;                                  // advance to loop body
                goto *dispatch_table[ip->opcode];      // dispatch next instruction
            }
        }
        // hash part: same bucket-walk as the value-only variant
        while (iter->bucket_index < t->capacity || iter->current_entry != NULL) {
            if (t->entries == NULL) {                 // no hash part allocated (lazy init)
                vm->table_iter_depth--;               // pop iterator frame
                ip = &vm->code[exit_addr];             // jump to exit
                goto *dispatch_table[ip->opcode];     // dispatch next instruction
            }
            if (iter->current_entry == NULL) {        // need to advance to next bucket
                iter->current_entry = t->entries[iter->bucket_index++];  // get first entry in bucket
                continue;                             // retry with the new entry
            }
            TableEntry* entry = iter->current_entry;  // get current entry
            iter->current_entry = entry->next;        // advance to next entry in chain
            value_decref(regs[key_reg]);              // release old key in key reg
            regs[key_reg] = entry->key;               // store the string key
            value_incref(regs[key_reg]);              // bump refcount for stored key
            value_decref(regs[var_reg]);              // release old value in var reg
            regs[var_reg] = entry->value;             // store the value
            value_incref(regs[var_reg]);              // bump refcount for stored value
            ip++;                                     // advance to loop body
            goto *dispatch_table[ip->opcode];        // dispatch next instruction
        }
        vm->table_iter_depth--;              // no more entries, pop iterator frame
        ip = &vm->code[exit_addr];           // jump to exit
        goto *dispatch_table[ip->opcode];    // dispatch next instruction
    }
    OP_POP_ITER_LABEL:
        if (vm->iterator_depth >= 0) vm->iterator_depth--;  // pop numeric iterator frame if any exist
        VM_SYNC_ITER_TOP(vm);
        ip++;                              // advance to next instruction
        goto *dispatch_table[ip->opcode];  // dispatch next instruction

    OP_POP_TABLE_ITER_LABEL:
        if (vm->table_iter_depth >= 0) vm->table_iter_depth--;  // pop table iterator frame if any exist
        ip++;                              // advance to next instruction
        goto *dispatch_table[ip->opcode];  // dispatch next instruction

    OP_TABLE_GET_LABEL: {
        int dest = ip->operands[0];                  // dest register index
        int table_reg = ip->operands[1];             // register holding the table
        int key_reg = ip->operands[2];               // register holding the key
        Value table_val = regs[table_reg];           // fetch table value
        if (!IS_TABLE(table_val)) {                  // not a table, return none
            value_decref(regs[dest]);                // release old dest value
            regs[dest] = MAKE_NONE();                // store none
            ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
        }
        Table* table = AS_TABLE(table_val);      // unwrap table pointer
        Value key = regs[key_reg];               // fetch key value
        Value val;
        val = MAKE_NONE();                       // default to none
        table_get(table, key, &val);             // lookup key in table, writes to val
        value_decref(regs[dest]);                // release old dest value
        regs[dest] = val;                        // store result (already incref'd by table_get)
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_TABLE_GET_CONST_LABEL: {
        int dest = ip->operands[0];                  // dest register index
        int table_reg = ip->operands[1];             // register holding the table
        int key_idx = ip->operands[2];               // constant pool index for the string key
        Value table_val = regs[table_reg];           // fetch table value

        if (unlikely(!IS_TABLE(table_val))) {        // not a table, return none
            Value old = regs[dest];                  // save old dest value
            if ((old & QNAN) == QNAN) value_decref(old);  // release heap value
            regs[dest] = MAKE_NONE();                // store none
            ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
        }

        Table* table = AS_TABLE(table_val);                     // unwrap table pointer
        StringObject* key_str =                                 // interned key, identity-stable
            (StringObject*)chunk->constants[key_idx].cached_str;

        int pc = (int)(ip - vm->code);                          // absolute pc for IC indexing
        TableConstIC* ic = (pc < vm->const_ic_capacity)         // bounds-check against the IC
            ? &vm->const_ic[pc] : NULL;

        // fast path: the cached slot still describes this exact lookup
        if (likely(ic != NULL &&
                ic->table      == table       &&
                ic->key        == key_str     &&
                ic->generation == table->generation &&
                ic->entry      != NULL)) {
            Value val = ic->entry->value;                       // read value straight from entry
            if ((val & QNAN) == QNAN) value_incref(val);        // mirror table_get's incref
            Value old = regs[dest];                             // save old dest value
            if ((old & QNAN) == QNAN) value_decref(old);        // release heap value
            regs[dest] = val;                                   // publish result
            ip++; goto *dispatch_table[ip->opcode];             // advance to next instruction
        }

        // slow path: normal lookup, then refill the IC slot
        Value key = MAKE_STRING(key_str);                       // box the interned key
        Value val = MAKE_NONE();                                // default to none
        table_get(table, key, &val);                            // table_get increfs on hit

        if (ic != NULL) {                                       // refill the cache for next time
            if (ic->table != table) {                           // switching to a different table
                if (ic->table != NULL) {                        // release the previous reference
                    value_decref(MAKE_TABLE(ic->table));
                }
                ic->table = table;                              // pin the new table so the pointer
                value_incref(MAKE_TABLE(table));                // cannot be freed while cached
            }
            ic->key        = key_str;                           // per-pc constant, stable
            ic->generation = table->generation;                 // snapshot for the staleness check
            ic->entry      = NULL;                              // reset; refill below only on hit

            if (table->entries != NULL &&                       // hash part exists, so a hit
                key_str->hash_computed) {                       // could have produced an entry
                uint32_t h    = key_str->hash;
                uint32_t slot = h & (uint32_t)(table->capacity - 1);
                TableEntry* e = table->entries[slot];
                while (e) {                                     // identical walk to table_get
                    if (e->hash == h && key_equal(e->key, key)) {   // find the entry we just hit
                        ic->entry = e;                              // cache pointer for O(1) reuse
                        break;                                      // stop at first match
                    }
                    e = e->next;                                    // advance chain
                }
            }                                                   // miss leaves ic->entry == NULL,
        }                                                       // which the fast-path test rejects

        Value old = regs[dest];                                 // save old dest value
        if ((old & QNAN) == QNAN) value_decref(old);            // release heap value
        regs[dest] = val;                                       // publish result
        ip++; goto *dispatch_table[ip->opcode];                 // advance to next instruction
    }
    OP_TABLE_GET_INT_LABEL: {
        int dest = ip->operands[0];                  // dest register index
        int table_reg = ip->operands[1];             // register holding the table
        int index = ip->operands[2];                 // immediate integer key (1-based)

        Value table_val = regs[table_reg];           // fetch table value
        Value val = MAKE_NONE();                     // default result

        if (likely(IS_TABLE(table_val))) {
            Table* table = AS_TABLE(table_val);
            if (likely((unsigned)(index - 1) < (unsigned)table->array_count)) {
                val = table->array_part[index - 1];  // direct array access (0-based)
                if (unlikely((val & QNAN) == QNAN)) value_incref(val);  // heap-only incref
            }
        }

        Value old = regs[dest];                      // old dest value
        if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // heap-only decref
        regs[dest] = val;                            // publish result

        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }
    OP_TABLE_GET_NUM_LABEL: {
        int dest = ip->operands[0];                  // dest register index
        int table_reg = ip->operands[1];             // register holding the table
        int key_reg = ip->operands[2];               // register holding the numeric key
        Value table_val = regs[table_reg];           // fetch table value
        Value key_val = regs[key_reg];               // fetch key value
        double num = AS_NUMBER(key_val);             // unbox key (codegen proved it's a number)
        int idx = (int)num - 1;                      // 1-based -> 0-based, truncates

        if (likely(IS_TABLE(table_val))) {           // table slot must still hold a table
            Table* t = AS_TABLE(table_val);
            if (likely(t->array_part != NULL &&
                    (unsigned)idx < (unsigned)t->array_count &&
                    num == (double)(idx + 1))) {  // fast path: whole number in array range
                Value val = t->array_part[idx];
                if (unlikely((val & QNAN) == QNAN)) value_incref(val);  // heap-only incref
                Value old = regs[dest];
                if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // heap-only decref
                regs[dest] = val;
                ip++; goto *dispatch_table[ip->opcode];
            }
            // slow path: hash key or out of range
            Value val = MAKE_NONE();
            table_get(t, key_val, &val);
            Value old = regs[dest];
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);
            regs[dest] = val;
            ip++; goto *dispatch_table[ip->opcode];
        }
        // non-table slot: same as OP_TABLE_GET
        Value old = regs[dest];
        if (unlikely((old & QNAN) == QNAN)) value_decref(old);
        regs[dest] = MAKE_NONE();
        ip++; goto *dispatch_table[ip->opcode];
    }
    OP_TABLE_GET_KEY_STR_LABEL: {
        int dest       = ip->operands[0];                 // dest register index
        int table_reg  = ip->operands[1];                 // table register
        int packed     = ip->operands[2];                 // (prefix_idx << 16) | num_reg
        int prefix_idx = (int)((uint32_t)packed >> 16);   // unpack prefix pool index
        int num_reg    = packed & 0xFFFF;                 // unpack number register

        StringObject* prefix = (StringObject*)chunk->constants[prefix_idx].cached_str;
        double n = AS_NUMBER(regs[num_reg]);              // unbox number (codegen proved numeric)

        char nbuf[32];                                    // formatted numeric tail
        int nlen;                                         // length of formatted tail
        if (n == (long long)n && fabs(n) < 1e15)
            nlen = vm_itoa(nbuf, (long long)n);           // whole number: custom itoa
        else
            nlen = snprintf(nbuf, sizeof(nbuf), "%.15g", n);  // fractional or huge: snprintf

        Value val = MAKE_NONE();                          // default result
        Value tv  = regs[table_reg];                      // fetch table value

        if (likely(IS_TABLE(tv))) {                       // only tables can be looked up
            table_get_concat_key(AS_TABLE(tv), prefix, nbuf, nlen, &val);
        }                                                 // miss leaves val = NONE

        Value old = regs[dest];                           // save old dest for decref
        if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // release old heap value
        regs[dest] = val;                                 // publish result (already increfed)

        ip++; goto *dispatch_table[ip->opcode];           // advance to next instruction
    }
    OP_TABLE_SET_LABEL: {
        int table_reg = ip->operands[0];             // register holding the table
        int key_reg = ip->operands[1];               // register holding the key
        int val_reg = ip->operands[2];               // register holding the value
        Value table_val = regs[table_reg];           // fetch table value
        if (!IS_TABLE(table_val)) {                  // not a table, error
            vm->had_error = true;                    // set error flag
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // jump to halt
        }
        Table* table = AS_TABLE(table_val);      // unwrap table pointer
        Value key = regs[key_reg];               // fetch key value
        Value val = regs[val_reg];               // fetch value to store
        table_set(table, key, val);              // perform table set with refcount handling
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_TABLE_SET_CONST_LABEL: {
        int table_reg = ip->operands[0];             // register holding the table
        int key_idx = ip->operands[1];               // constant pool index for the string key
        int val_reg = ip->operands[2];               // register holding the value
        Value table_val = regs[table_reg];           // fetch table value

        if (unlikely(!IS_TABLE(table_val))) {        // parser guarantees table, but be defensive
            ip++; goto *dispatch_table[ip->opcode];  // skip, no store performed
        }

        Table* table = AS_TABLE(table_val);                     // unwrap table pointer
        StringObject* key_str =                                 // interned key, identity-stable
            (StringObject*)chunk->constants[key_idx].cached_str;

        int pc = (int)(ip - vm->code);                          // absolute pc for IC indexing
        TableConstIC* ic = (pc < vm->const_ic_capacity)         // bounds-check against the IC
            ? &vm->const_ic[pc] : NULL;

        // fast path: same table, same key, no structural change since cache fill
        if (likely(ic != NULL &&
                ic->table      == table       &&
                ic->key        == key_str     &&
                ic->generation == table->generation &&
                ic->entry      != NULL)) {
            Value val = regs[val_reg];                          // value to store
            Value old = ic->entry->value;                       // old value at the cached slot
            ic->entry->value = val;                             // direct write, no lookup
            if ((val & QNAN) == QNAN) value_incref(val);        // mirror table_set's incref
            if ((old & QNAN) == QNAN) value_decref(old);        // mirror table_set's decref
            ip++; goto *dispatch_table[ip->opcode];             // advance to next instruction
        }

        // slow path: table_set handles update-or-insert and refcounts
        Value key = MAKE_STRING(key_str);                       // box the interned key
        table_set(table, key, regs[val_reg]);                   // update-or-insert

        if (ic != NULL) {                                       // refill the cache for next time
            if (ic->table != table) {                           // switching to a different table
                if (ic->table != NULL) {                        // release the previous reference
                    value_decref(MAKE_TABLE(ic->table));
                }
                ic->table = table;                              // pin the new table so the pointer
                value_incref(MAKE_TABLE(table));                // cannot be freed while cached
            }
            ic->key        = key_str;                           // per-pc constant, stable
            ic->generation = table->generation;                 // snapshot for the staleness check
            ic->entry      = NULL;                              // reset; refill below
            if (table->entries != NULL &&                       // hash part exists, so the write
                key_str->hash_computed) {                       // must have produced an entry
                uint32_t h    = key_str->hash;
                uint32_t slot = h & (uint32_t)(table->capacity - 1);
                TableEntry* e = table->entries[slot];
                while (e) {                                     // identical walk to table_get
                    if (e->hash == h && key_equal(e->key, key)) {   // find the entry we just wrote
                        ic->entry = e;                              // cache pointer for O(1) reuse
                        break;                                      // stop at first match
                    }
                    e = e->next;                                    // advance chain
                }
            }                                                   // entry is always non-NULL here,
        }                                                       // since table_set just created it

        ip++; goto *dispatch_table[ip->opcode];                 // advance to next instruction
    }
    OP_TABLE_SET_INT_LABEL: {
        int table_reg = ip->operands[0];             // register holding the table
        int index = ip->operands[1];                 // immediate integer key (1-based)
        int val_reg = ip->operands[2];               // register holding the value

        Table* table = AS_TABLE(regs[table_reg]);    // parser guarantees table type
        Value val = regs[val_reg];                   // value to store

        if (likely((unsigned)(index - 1) < (unsigned)table->array_capacity)) {
            int idx = index - 1;                     // 0-based slot index

            Value old = table->array_part[idx];      // old value at slot
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // heap-only decref

            table->array_part[idx] = val;            // store new value
            if (unlikely((val & QNAN) == QNAN)) value_incref(val);  // heap-only incref

            if (index > table->array_count) {        // extended the logical end
                table->array_count = index;          // update element count
            }
        } else {
            table_set_int(table, index - 1, val);    // grow array part if needed
        }

        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }
    OP_TABLE_SET_NUM_LABEL: {
        int table_reg = ip->operands[0];             // register holding the table
        int key_reg = ip->operands[1];               // register holding the numeric key
        int val_reg = ip->operands[2];               // register holding the value
        Value table_val = regs[table_reg];           // fetch table value
        Value key_val = regs[key_reg];               // fetch key value
        double num = AS_NUMBER(key_val);             // unbox key
        int idx = (int)num - 1;                      // 1-based -> 0-based

        if (unlikely(!IS_TABLE(table_val))) {        // non-table: same error as OP_TABLE_SET
            vm->had_error = true;
            vm->running = false;
            goto OP_HALT_LABEL;
        }
        Table* t = AS_TABLE(table_val);
        Value val = regs[val_reg];

        if (likely(t->array_part != NULL &&
                (unsigned)idx < (unsigned)t->array_capacity &&
                num == (double)(idx + 1))) {      // fast path: whole number in capacity
            Value old = t->array_part[idx];
            if (unlikely((old & QNAN) == QNAN)) value_decref(old);  // heap-only decref
            t->array_part[idx] = val;
            if (unlikely((val & QNAN) == QNAN)) value_incref(val);  // heap-only incref
            if ((unsigned)idx >= (unsigned)t->array_count) t->array_count = idx + 1;
            ip++; goto *dispatch_table[ip->opcode];
        }
        // slow path: grow the array part, or fall through to the hash part
        if (num == (double)(int)num && idx >= 0) {
            table_set_int(t, idx, val);              // grows array_part if needed
        } else {
            table_set(t, key_val, val);              // non-integer or non-positive key
        }
        ip++; goto *dispatch_table[ip->opcode];
    }
    OP_TABLE_SET_KEY_STR_LABEL: {
        int table_reg  = ip->operands[0];                 // table register
        int val_reg    = ip->operands[1];                 // value register
        int packed     = ip->operands[2];                 // (prefix_idx << 16) | num_reg
        int prefix_idx = (int)((uint32_t)packed >> 16);   // unpack prefix pool index
        int num_reg    = packed & 0xFFFF;                 // unpack number register

        Value tv = regs[table_reg];                       // fetch table value
        if (unlikely(!IS_TABLE(tv))) {                    // non-table: same error as OP_TABLE_SET
            vm->had_error = true;                         // set error flag
            vm->running = false;                          // stop execution
            goto OP_HALT_LABEL;                           // jump to halt
        }

        StringObject* prefix = (StringObject*)chunk->constants[prefix_idx].cached_str;
        double n = AS_NUMBER(regs[num_reg]);              // unbox number (codegen proved numeric)

        char nbuf[32];                                    // formatted numeric tail
        int nlen;                                         // length of formatted tail
        if (n == (long long)n && fabs(n) < 1e15)
            nlen = vm_itoa(nbuf, (long long)n);           // whole number: custom itoa
        else
            nlen = snprintf(nbuf, sizeof(nbuf), "%.15g", n);  // fractional or huge: snprintf

        table_set_concat_key(AS_TABLE(tv), prefix, nbuf, nlen, regs[val_reg]);
                                                          // hash once, alloc only on insert

        ip++; goto *dispatch_table[ip->opcode];           // advance to next instruction
    }
    OP_TABLE_APPEND_LABEL: {
        int table_reg = ip->operands[0];                    // register holding the table
        int val_reg = ip->operands[1];                      // register holding the value to append
        Table* table = AS_TABLE(vm->registers[table_reg]);  // unwrap table pointer
        Value val = vm->registers[val_reg];                 // fetch value to append
        if (table->array_part == NULL) {                    // lazy init of array part
            table->array_capacity = TABLE_ARRAY_INIT;       // set initial capacity
            table->array_part = sinter_array_alloc(TABLE_ARRAY_INIT);  // allocate array (uninitialized)
            for (int i = 0; i < TABLE_ARRAY_INIT; i++) {
                table->array_part[i] = MAKE_NONE();         // fill with none (empty slot marker)
            }
        }
        int idx = table->array_count;            // index to append at
        if (idx >= table->array_capacity) {      // need to grow array part
            array_part_grow(table, idx);         // resize to accommodate new index
        }
        value_decref(table->array_part[idx]);    // release old value at slot
        table->array_part[idx] = val;            // store new value
        value_incref(table->array_part[idx]);    // bump refcount for stored value
        table->array_count++;                    // increment element count
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_NEW_TABLE_LABEL: {
        int dest = ip->operands[0];              // dest register index
        value_decref(vm->registers[dest]);       // release old value in dest
        vm->registers[dest] = MAKE_TABLE(table_create(8));  // create new table with default capacity
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_LOAD_TABLE_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int idx  = ip->operands[1];              // constant pool index
        Constant* c = &chunk->constants[idx];
        Table* t = const_table_materialize(chunk, c);
        Value old = regs[dest];                  // old value in dest
        if ((old & QNAN) == QNAN) value_decref(old);
        regs[dest] = MAKE_TABLE(t);              // publish fresh table
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }

    OP_CONCAT_LABEL: {
        int dest = ip->operands[0];                 // dest register index
        int left_reg  = ip->operands[1];            // left operand register
        int right_reg = ip->operands[2];            // right operand register
        Value left  = regs[left_reg];               // fetch left operand
        Value right = regs[right_reg];              // fetch right operand

        if (IS_STRING(left) && IS_STRING(right) && dest == left_reg) {  // accumulator pattern: dest == left
            StringObject* a = AS_STRING(left);      // unwrap left string
            if (a->header.ref_count == 1) {         // uniquely owned, safe to realloc in place
                StringObject* b = AS_STRING(right); // unwrap right string
                int old_len = a->length;            // old string length
                int new_len = old_len + b->length;  // combined new length
                StringObject* out = (StringObject*)realloc(     // grow in place, keeps header
                        a, sizeof(StringObject) + new_len + 1);
                if (out) {                          // realloc succeeded
                    memcpy(out->chars + old_len, b->chars, b->length);  // append right part
                    out->length = new_len;          // update length
                    out->chars[new_len] = '\0';     // null terminate
                    out->hash_computed = false;     // invalidate cached hash
                    regs[dest] = MAKE_STRING(out);  // store (possibly moved) pointer
                    ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
                }
                // realloc failed: fall through to fresh allocation below
            }
        }

        if (IS_STRING(left) && IS_STRING(right)) {  // direct string + string
            StringObject* a = AS_STRING(left);      // unwrap left string
            StringObject* b = AS_STRING(right);     // unwrap right string
            int total = a->length + b->length;      // combined length

            StringObject* out = (StringObject*)malloc(  // exact single allocation
                    sizeof(StringObject) + total + 1);
            out->header.ref_count = 1;              // fresh object refcount
            out->header.type      = VAL_STRING;     // mark type as string
            out->length           = total;          // store length
            out->hash_computed    = false;          // hash not yet computed
            out->hash             = 0;              // clear hash field
            memcpy(out->chars, a->chars, a->length);            // copy left part
            memcpy(out->chars + a->length, b->chars, b->length);  // copy right part
            out->chars[total] = '\0';               // null terminate

            value_decref(regs[dest]);               // release old dest value
            regs[dest] = MAKE_STRING(out);          // store new string
            ip++; goto *dispatch_table[ip->opcode]; // advance to next instruction
        }

        if (IS_STRING(left) && IS_NUMBER(right)) {  // direct string + number
            StringObject* a = AS_STRING(left);      // unwrap left string
            char numbuf[64];                        // temp buffer for number
            double num = AS_NUMBER(right);          // unwrap right number
            int numlen;                             // formatted number length
            if (fabs(num) >= 1e6 || fabs(num - (long long)num) < 1e-9)
                numlen = snprintf(numbuf, sizeof(numbuf), "%.0f", num);   // large or integer, no decimals
            else
                numlen = snprintf(numbuf, sizeof(numbuf), "%.15g", num);  // use general format with high precision

            int total = a->length + numlen;         // combined length
            StringObject* out = (StringObject*)malloc(  // exact single allocation
                    sizeof(StringObject) + total + 1);
            out->header.ref_count = 1;              // fresh object refcount
            out->header.type      = VAL_STRING;     // mark type as string
            out->length           = total;          // store length
            out->hash_computed    = false;          // hash not yet computed
            out->hash             = 0;              // clear hash field
            memcpy(out->chars, a->chars, a->length);            // copy left part
            memcpy(out->chars + a->length, numbuf, numlen);     // copy formatted number
            out->chars[total] = '\0';               // null terminate

            value_decref(regs[dest]);               // release old dest value
            regs[dest] = MAKE_STRING(out);          // store new string
            ip++; goto *dispatch_table[ip->opcode]; // advance to next instruction
        }

        if (IS_NUMBER(left) && IS_STRING(right)) {  // direct number + string
            StringObject* b = AS_STRING(right);     // unwrap right string
            char numbuf[64];                        // temp buffer for number
            double num = AS_NUMBER(left);           // unwrap left number
            int numlen;                             // formatted number length
            if (fabs(num) >= 1e6 || fabs(num - (long long)num) < 1e-9)
                numlen = snprintf(numbuf, sizeof(numbuf), "%.0f", num);   // large or integer, no decimals
            else
                numlen = snprintf(numbuf, sizeof(numbuf), "%.15g", num);  // use general format with high precision

            int total = numlen + b->length;         // combined length
            StringObject* out = (StringObject*)malloc(  // exact single allocation
                    sizeof(StringObject) + total + 1);
            out->header.ref_count = 1;              // fresh object refcount
            out->header.type      = VAL_STRING;     // mark type as string
            out->length           = total;          // store length
            out->hash_computed    = false;          // hash not yet computed
            out->hash             = 0;              // clear hash field
            memcpy(out->chars, numbuf, numlen);                 // copy formatted number
            memcpy(out->chars + numlen, b->chars, b->length);   // copy right part
            out->chars[total] = '\0';               // null terminate

            value_decref(regs[dest]);               // release old dest value
            regs[dest] = MAKE_STRING(out);          // store new string
            ip++; goto *dispatch_table[ip->opcode]; // advance to next instruction
        }

        {                                           // generic fallback for other type combos
            char lbuf[4096], rbuf[4096];            // temp buffers for string conversion
            const char* ls = value_to_cstr(left,  lbuf, sizeof(lbuf));   // convert left to c string
            const char* rs = value_to_cstr(right, rbuf, sizeof(rbuf));   // convert right to c string
            int llen = IS_STRING(left)  ? AS_STRING(left)->length  : (int)strlen(ls);   // left length
            int rlen = IS_STRING(right) ? AS_STRING(right)->length : (int)strlen(rs);   // right length
            int total_len = llen + rlen;            // combined length

            StringObject* out = (StringObject*)malloc(  // exact single allocation
                    sizeof(StringObject) + total_len + 1);
            out->header.ref_count = 1;              // fresh object refcount
            out->header.type      = VAL_STRING;     // mark type as string
            out->length           = total_len;      // store length
            out->hash_computed    = false;          // hash not yet computed
            out->hash             = 0;              // clear hash field
            memcpy(out->chars, ls, llen);           // copy left part
            memcpy(out->chars + llen, rs, rlen);    // copy right part
            out->chars[total_len] = '\0';           // null terminate

            value_decref(regs[dest]);               // release old dest value
            regs[dest] = MAKE_STRING(out);          // store new string
        }

        ip++; goto *dispatch_table[ip->opcode];     // advance to next instruction
    }

    OP_AND_LABEL: {
        int dest = ip->operands[0];              // dest register index
        regs[dest] = MAKE_BOOL(AS_BOOL(regs[ip->operands[1]]) && AS_BOOL(regs[ip->operands[2]]));  // logical and
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_OR_LABEL: {
        int dest = ip->operands[0];              // dest register index
        regs[dest] = MAKE_BOOL(AS_BOOL(regs[ip->operands[1]]) || AS_BOOL(regs[ip->operands[2]]));  // logical or
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }

    OP_PUSH_ARG_LABEL: {
        if (vm->args_top >= VM_MAX_ARGS_STACK) {     // check for arg stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Argument stack overflow - maximum %d arguments exceeded. "
                    "Too many function arguments being passed.\n\033[0m",
                    VM_MAX_ARGS_STACK);              // print error message
            vm->had_error = true;                    // set error flag
            vm->running = false;                     // stop execution
            return false;                            // early return
        }
        int reg = ip->operands[0];                   // register holding the argument
        Value src = vm->registers[reg];              // fetch argument value
        vm->args_stack[vm->args_top] = src;          // push onto args stack
        value_incref(vm->args_stack[vm->args_top]);  // bump refcount for stored arg
        vm->args_top++;                              // increment args stack pointer
        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }
    OP_CALL_LABEL: {
        if (vm->call_depth >= VM_MAX_CALL_FRAMES - 1) {  // check for call stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Stack overflow - maximum call depth (%d) exceeded. "
                    "Too many nested function calls or infinite recursion detected.\n\033[0m", 
                    VM_MAX_CALL_FRAMES);          // print error message
            vm->had_error = true;                 // set error flag
            vm->running = false;                  // stop execution
            return false;                         // early return
        }
        int func_idx = ip->operands[1];           // function index in chunk->functions[]
        int arg_count = ip->operands[2];          // number of arguments
        int dest_reg  = ip->operands[0];          // dest register for return value
#if SINTER_JIT_ENABLED
        if (vm->jit && arg_count <= JIT_MAX_CALL_ARITY &&    // stub covers up to eight args
            jit_has_native(vm->jit, func_idx) &&
            chunk->functions[func_idx].arity == arg_count) { // convention needs exact arity
            bool args_ok = true;                                   // checked paths accept any value
            if (jit_strict_pure(vm->jit, func_idx)) {              // strict callee wants raw doubles
                for (int i = 0; i < arg_count; i++) {              // scan every pushed argument
                    if (!IS_NUMBER(vm->args_stack[vm->args_top - arg_count + i])) {
                        args_ok = false;                           // tagged arg: use the interpreter path
                        break;
                    }
                }
            }
            if (args_ok) {
                double r = jit_call_many(vm->jit, func_idx,      // args transfer their references
                                         (uint64_t*)&vm->args_stack[vm->args_top - arg_count],
                                         arg_count);
                vm->args_top -= arg_count;            // callee cleanup walk owns the arg refs
                value_decref(regs[dest_reg]);         // release old dest value
                regs[dest_reg] = jit_box_return(vm->jit, func_idx, r);
                if (unlikely(!vm->running)) goto OP_HALT_LABEL;  // native callee stopped the vm
                ip++; goto *dispatch_table[ip->opcode];
            }
        }
#endif
        vm->call_stack[vm->call_depth].return_address = (ip + 1) - vm->code;      // save return address
        vm->call_stack[vm->call_depth].dest_reg       = dest_reg;                 // save dest register
        vm->call_stack[vm->call_depth].frame_index    = vm->current_frame;        // save current frame index
        vm->call_stack[vm->call_depth].base_iterator_depth = vm->iterator_depth;  // save iterator depth
        vm->call_stack[vm->call_depth].base_table_iter_depth = vm->table_iter_depth; // save table iterator depth
        vm->call_stack[vm->call_depth].caller_registers    = regs;                // cache caller's register frame base
        vm->call_depth++;                         // push call frame
        vm->current_frame++;                      // advance to next register frame
        
        int needed = chunk->functions[func_idx].max_registers;  // get max_registers from function metadata
        if (arg_count > needed) needed = arg_count;
        
        int arrays_size = vm->current_task ? vm->current_task->frame_arrays_size : VM_MAX_FRAMES;
        if (vm->current_frame >= arrays_size || frame_cap[vm->current_frame] <= needed) {
            if (!vm_ensure_frame_capacity(vm, vm->current_frame, needed)) {
                vm->had_error = true;             // failed to allocate frame
                vm->running = false;              // stop execution
                return false;                     // bail out
            }
            frame_cap = vm->frame_capacity;  // refresh cached pointers after growth
            frame_off = vm->frame_offset;
        }
        vm->registers = &vm->register_pool[frame_off[vm->current_frame]];  // switch to new frame
        regs = vm->registers;                     // update local regs pointer
        for (int i = 0; i < arg_count; i++) {
            Value _arg = vm->args_stack[vm->args_top - arg_count + i];  // fetch source value
            Value _old = regs[i];                                       // old slot value
            regs[i] = _arg;                                             // take ownership (transfer from args stack)
            if ((_old & QNAN) == QNAN) value_decref(_old);              // release old slot value (no-op for none)
        }
        vm->args_top -= arg_count;                // pop args from args stack (refs now held by callee)
        ip = &vm->code[chunk->functions[func_idx].address];  // jump to function body
        goto *dispatch_table[ip->opcode];         // dispatch first instruction of function
    }
    OP_CALL_BUILTIN_LABEL: {
        int dest_reg = ip->operands[0];              // dest register for return value
        int name_idx = ip->operands[1];              // constant pool index for builtin name
        int arg_count = ip->operands[2];             // number of arguments
        Value args[VM_MAX_ARGS_STACK];               // local args array
        // only args[0..arg_count-1] are ever read by builtins (every builtin guards
        // its reads with arg_count), and the copy below defines exactly that live
        // region, so pre-initializing the whole 64-slot buffer is dead work per call
        for (int i = 0; i < arg_count && i < VM_MAX_ARGS_STACK; i++) {
            args[i] = vm->args_stack[vm->args_top - arg_count + i];  // copy args from stack
        }
        Value result;                                // placeholder for return value
        bool ok = vm_call_builtin(vm, chunk->constants[name_idx].string_value, arg_count, args, &result);  // dispatch to builtin
        for (int i = 0; i < arg_count; i++) {
            value_decref(vm->args_stack[vm->args_top - arg_count + i]);  // release args from stack
        }
        vm->args_top -= arg_count;                   // pop args from args stack
        if (ok) {
            value_decref(vm->registers[dest_reg]);   // release old dest value
            vm->registers[dest_reg] = result;        // store result from builtin
        } else {
            value_decref(vm->registers[dest_reg]);   // release old dest value
            vm->registers[dest_reg] = MAKE_NONE();   // builtin failed, store none
        }
        if (dest_reg >= vm->frame_used[vm->current_frame]) {
            vm->frame_used[vm->current_frame] = dest_reg + 1;  // track max register used for vm_destroy cleanup
        }
        if (unlikely(vm->exit_requested)) {          // os.exit() raised a shutdown request
            vm->running = false;                     // stop the interpreter loop
            goto OP_HALT_LABEL;                      // unwind through halt for clean teardown
        }
        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }
    OP_CALL_0_LABEL: {
        if (vm->call_depth >= VM_MAX_CALL_FRAMES - 1) {  // check for call stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Stack overflow - maximum call depth (%d) exceeded. "
                    "Too many nested function calls or infinite recursion detected.\n\033[0m", 
                    VM_MAX_CALL_FRAMES);          // print error message
            vm->had_error = true;                    // set error flag
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // jump to halt
        }
        int func_idx = ip->operands[1];              // function index
        int dest_reg = ip->operands[0];              // dest register for return value
#if SINTER_JIT_ENABLED
        if (vm->jit && jit_has_native(vm->jit, func_idx)) {
            double r = jit_call_0(vm->jit, func_idx);
            value_decref(regs[dest_reg]);
            regs[dest_reg] = jit_box_return(vm->jit, func_idx, r);
            if (unlikely(!vm->running)) goto OP_HALT_LABEL;  // native callee stopped the vm
            ip++; goto *dispatch_table[ip->opcode];
        }
#endif
        vm->call_stack[vm->call_depth].return_address = (int)((ip + 1) - vm->code);  // save return address
        vm->call_stack[vm->call_depth].dest_reg = dest_reg;                          // save dest register
        vm->call_stack[vm->call_depth].frame_index = vm->current_frame;              // save current frame index
        vm->call_stack[vm->call_depth].base_iterator_depth = vm->iterator_depth;     // save iterator depth
        vm->call_stack[vm->call_depth].base_table_iter_depth = vm->table_iter_depth; // save table iterator depth
        vm->call_stack[vm->call_depth].caller_registers = regs;   // cache caller's register frame base
        vm->call_depth++;                            // push call frame
        vm->current_frame++;                         // advance to next register frame
        
        int needed = chunk->functions[func_idx].max_registers;  // get max_registers from function metadata
        
        int arrays_size = vm->current_task ? vm->current_task->frame_arrays_size : VM_MAX_FRAMES;
        if (vm->current_frame >= arrays_size || frame_cap[vm->current_frame] <= needed) {
            if (!vm_ensure_frame_capacity(vm, vm->current_frame, needed)) {
                vm->had_error = true;                // failed to allocate frame
                vm->running = false;                 // stop execution
                goto OP_HALT_LABEL;                  // jump to halt
            }
            frame_cap = vm->frame_capacity;  // refresh cached pointers after growth
            frame_off = vm->frame_offset;
        }
        vm->registers = &vm->register_pool[frame_off[vm->current_frame]];  // switch to new frame
        regs = vm->registers;                        // update local regs pointer
        ip = &vm->code[chunk->functions[func_idx].address];  // jump to function body
        goto *dispatch_table[ip->opcode];            // dispatch first instruction of function
    }
    OP_CALL_1_LABEL: {
        if (vm->call_depth >= VM_MAX_CALL_FRAMES - 1) {  // check for call stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Stack overflow - maximum call depth (%d) exceeded. "
                    "Too many nested function calls or infinite recursion detected.\n\033[0m", 
                    VM_MAX_CALL_FRAMES);          // print error message
            vm->had_error = true;                    // set error flag
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // jump to halt
        }
        int func_idx = ip->operands[1];              // function index
        int dest_reg = ip->operands[0];              // dest register for return value
        int arg_reg = ip->operands[2];               // register holding the single argument
#if SINTER_JIT_ENABLED
        if (vm->jit && jit_has_native(vm->jit, func_idx)) {
            Value av = regs[arg_reg];
            if (IS_NUMBER(av)) {
                double r = jit_call_1(vm->jit, func_idx, AS_NUMBER(av));
                value_decref(regs[dest_reg]);
                regs[dest_reg] = jit_box_return(vm->jit, func_idx, r);
                if (unlikely(!vm->running)) goto OP_HALT_LABEL;  // native callee stopped the vm
                ip++; goto *dispatch_table[ip->opcode];
            }
        }
#endif
        vm->call_stack[vm->call_depth].return_address = (int)((ip + 1) - vm->code);  // save return address
        vm->call_stack[vm->call_depth].dest_reg = dest_reg;                          // save dest register
        vm->call_stack[vm->call_depth].frame_index = vm->current_frame;              // save current frame index
        vm->call_stack[vm->call_depth].base_iterator_depth = vm->iterator_depth;     // save iterator depth
        vm->call_stack[vm->call_depth].base_table_iter_depth = vm->table_iter_depth; // save table iterator depth
        vm->call_stack[vm->call_depth].caller_registers = regs;   // cache caller's register frame base

        Value _arg = regs[arg_reg];                  // read arg from caller frame while regs still points there

        vm->call_depth++;                            // push call frame
        vm->current_frame++;                         // advance to next register frame
        
        int needed = chunk->functions[func_idx].max_registers;  // get max_registers from function metadata
        
        int arrays_size = vm->current_task ? vm->current_task->frame_arrays_size : VM_MAX_FRAMES;
        if (vm->current_frame >= arrays_size || frame_cap[vm->current_frame] <= needed) {
            if (!vm_ensure_frame_capacity(vm, vm->current_frame, needed)) {
                vm->had_error = true;  // failed to allocate frame
                vm->running = false;   // stop execution
                goto OP_HALT_LABEL;    // jump to halt
            }
            frame_cap = vm->frame_capacity;  // refresh cached pointers after growth
            frame_off = vm->frame_offset;
        }
        vm->registers = &vm->register_pool[frame_off[vm->current_frame]];  // switch to new frame
        regs = vm->registers;                                       // update local regs pointer
        Value _old = regs[0];                                       // old slot value
        regs[0] = _arg;                                             // store arg into callee slot
        if ((_arg & QNAN) == QNAN) value_incref(_arg);              // bump refcount for callee
        if ((_old & QNAN) == QNAN) value_decref(_old);              // release old slot value (no-op for none)
        ip = &vm->code[chunk->functions[func_idx].address];         // jump to function body
        goto *dispatch_table[ip->opcode];                           // dispatch first instruction of function
    }
    OP_CALL_2_LABEL: {
        if (vm->call_depth >= VM_MAX_CALL_FRAMES - 1) {  // check for call stack overflow
            fprintf(stderr, "\033[31mRuntime Error: Stack overflow - maximum call depth (%d) exceeded. "
                    "Too many nested function calls or infinite recursion detected.\n\033[0m", 
                    VM_MAX_CALL_FRAMES);          // print error message
            vm->had_error = true;                    // set error flag
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // jump to halt
        }
        int func_idx = ip->operands[1];              // function index
        int dest_reg = ip->operands[0];              // dest register for return value
        int arg1_reg = ip->operands[2];              // register holding first argument
        int arg2_reg = arg1_reg + 1;                 // second argument is in the next register
#if SINTER_JIT_ENABLED
        if (vm->jit && jit_has_native(vm->jit, func_idx)) {
            Value a1 = regs[arg1_reg], a2 = regs[arg2_reg];
            if (IS_NUMBER(a1) && IS_NUMBER(a2)) {
                double r = jit_call_2(vm->jit, func_idx,
                                    AS_NUMBER(a1), AS_NUMBER(a2));
                value_decref(regs[dest_reg]);
                regs[dest_reg] = jit_box_return(vm->jit, func_idx, r);
                if (unlikely(!vm->running)) goto OP_HALT_LABEL;  // native callee stopped the vm
                ip++; goto *dispatch_table[ip->opcode];
            }
        }
#endif
        vm->call_stack[vm->call_depth].return_address = (int)((ip + 1) - vm->code);  // save return address
        vm->call_stack[vm->call_depth].dest_reg = dest_reg;                          // save dest register
        vm->call_stack[vm->call_depth].frame_index = vm->current_frame;              // save current frame index
        vm->call_stack[vm->call_depth].base_iterator_depth = vm->iterator_depth;     // save iterator depth
        vm->call_stack[vm->call_depth].base_table_iter_depth = vm->table_iter_depth; // save table iterator depth
        vm->call_stack[vm->call_depth].caller_registers = regs;   // cache caller's register frame base
        
        Value _a1 = regs[arg1_reg];                  // read first arg from caller frame before switching
        Value _a2 = regs[arg2_reg];                  // read second arg from caller frame before switching

        vm->call_depth++;                            // push call frame
        vm->current_frame++;                         // advance to next register frame
        
        int needed = chunk->functions[func_idx].max_registers;  // get max_registers from function metadata
        
        int arrays_size = vm->current_task ? vm->current_task->frame_arrays_size : VM_MAX_FRAMES;
        if (vm->current_frame >= arrays_size || frame_cap[vm->current_frame] <= needed) {
            if (!vm_ensure_frame_capacity(vm, vm->current_frame, needed)) {
                vm->had_error = true;                // failed to allocate frame
                vm->running = false;                 // stop execution
                goto OP_HALT_LABEL;                  // jump to halt
            }
            frame_cap = vm->frame_capacity;  // refresh cached pointers after growth
            frame_off = vm->frame_offset;
        }
        vm->registers = &vm->register_pool[frame_off[vm->current_frame]];  // switch to new frame
        regs = vm->registers;                                       // update local regs pointer
        Value _o0 = regs[0];                                        // old slot 0 value
        Value _o1 = regs[1];                                        // old slot 1 value
        regs[0] = _a1;                                              // store first arg into callee slot
        regs[1] = _a2;                                              // store second arg into callee slot
        if ((_a1 & QNAN) == QNAN) value_incref(_a1);                // bump refcount for callee
        if ((_a2 & QNAN) == QNAN) value_incref(_a2);                // bump refcount for callee
        if ((_o0 & QNAN) == QNAN) value_decref(_o0);                // release old slot 0 (no-op for none)
        if ((_o1 & QNAN) == QNAN) value_decref(_o1);                // release old slot 1 (no-op for none)
        ip = &vm->code[chunk->functions[func_idx].address];         // jump to function body
        goto *dispatch_table[ip->opcode];                           // dispatch first instruction of function
    }
    OP_RETURN_LABEL: {
        int value_reg = ip->operands[0];         // register holding return value
        Value ret_val = regs[value_reg];         // fetch return value
        if (vm->current_task != NULL && vm->call_depth == 0) {  // coroutine body returning
            FutureObject* cur = vm->current_task;               // coroutine being completed
            vm->current_task = NULL;                            // leave coroutine mode
            vm->running = false;                                // stop this slice
            future_resolve(vm, cur, ret_val);                   // resolve its future, wake waiters
            return true;                                        // back to scheduler
        }
        if (unlikely((ret_val & QNAN) == QNAN)) {  // heap object (string/table) - less common
            value_incref(ret_val);               // bump refcount for the returned value
        }
        if (likely(vm->call_depth > 0)) {        // returning from a function call (common)
            vm->call_depth--;                    // pop call frame
            vm->current_frame = vm->call_stack[vm->call_depth].frame_index;           // restore frame index
            regs = vm->call_stack[vm->call_depth].caller_registers;  // restore cached caller register frame base
            vm->registers = regs;                // update local regs pointer
            vm->iterator_depth = vm->call_stack[vm->call_depth].base_iterator_depth;  // restore iterator depth
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = vm->call_stack[vm->call_depth].base_table_iter_depth;  // restore table iterator depth
            int dest_reg = vm->call_stack[vm->call_depth].dest_reg;                   // dest register for return value
            if (unlikely((regs[dest_reg] & QNAN) == QNAN)) {  // old value is heap object (rare)
                value_decref(regs[dest_reg]);    // release old value in dest
            }
            regs[dest_reg] = ret_val;            // store return value in caller's dest reg
            ip = &vm->code[vm->call_stack[vm->call_depth].return_address];   // jump to return address
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        vm->running = false;                     // top-level return, stop execution (rare)
        if (unlikely((ret_val & QNAN) == QNAN)) {  // heap object needs decref
            value_decref(ret_val);               // release return value
        }
        goto OP_HALT_LABEL;                      // jump to halt
    }
    OP_RETURN_NUM_LABEL: {
        int value_reg = ip->operands[0];         // register holding return value
        Value ret_val = regs[value_reg];         // fetch return value
        if (vm->current_task != NULL && vm->call_depth == 0) {  // coroutine body returning
            FutureObject* cur = vm->current_task;               // coroutine being completed
            vm->current_task = NULL;                            // leave coroutine mode
            vm->running = false;                                // stop this slice
            future_resolve(vm, cur, ret_val);                   // resolve its future, wake waiters
            return true;                                        // back to scheduler
        }
        if (likely(vm->call_depth > 0)) {        // returning from a function call (common)
            vm->call_depth--;                    // pop call frame
            int return_addr = vm->call_stack[vm->call_depth].return_address;  // get return address
            int dest_reg = vm->call_stack[vm->call_depth].dest_reg;           // get dest register
            vm->current_frame = vm->call_stack[vm->call_depth].frame_index;   // restore frame index
            regs = vm->call_stack[vm->call_depth].caller_registers;  // restore cached caller register frame base
            vm->registers = regs;                // update local regs pointer
            vm->iterator_depth = vm->call_stack[vm->call_depth].base_iterator_depth;  // restore iterator depth
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = vm->call_stack[vm->call_depth].base_table_iter_depth;  // restore table iterator depth
            regs[dest_reg] = ret_val;            // store return value in caller's dest reg (no incref, unboxed number)
            ip = &vm->code[return_addr];         // jump to return address
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        vm->running = false;                     // top-level return, stop execution (rare)
        goto OP_HALT_LABEL;                      // jump to halt
    }
    OP_RETURN_NUM_IMM_LABEL: {
        Value ret_val = MAKE_NUMBER((double)ip->operands[1]);  // pack immediate as number
        if (vm->current_task != NULL && vm->call_depth == 0) {  // coroutine body returning
            FutureObject* cur = vm->current_task;               // coroutine being completed
            vm->current_task = NULL;                            // leave coroutine mode
            vm->running = false;                                // stop this slice
            future_resolve(vm, cur, ret_val);                   // resolve its future, wake waiters
            return true;                                        // back to scheduler
        }
        if (likely(vm->call_depth > 0)) {        // returning from a function call (common)
            vm->call_depth--;                    // pop call frame
            int return_addr = vm->call_stack[vm->call_depth].return_address;  // get return address
            int dest_reg = vm->call_stack[vm->call_depth].dest_reg;           // get dest register
            vm->current_frame = vm->call_stack[vm->call_depth].frame_index;   // restore frame index
            regs = vm->call_stack[vm->call_depth].caller_registers;  // restore cached caller register frame base
            vm->registers = regs;                // update local regs pointer
            vm->iterator_depth = vm->call_stack[vm->call_depth].base_iterator_depth;  // restore iterator depth
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = vm->call_stack[vm->call_depth].base_table_iter_depth;  // restore table iterator depth
            regs[dest_reg] = ret_val;            // store number in caller's dest reg (unboxed, no incref)
            ip = &vm->code[return_addr];         // jump to return address
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        vm->running = false;                     // top-level return, stop execution (rare)
        goto OP_HALT_LABEL;                      // jump to halt
    }
    OP_RETURN_BOOL_LABEL: {
        int value_reg = ip->operands[0];         // register holding return value
        Value ret_val = regs[value_reg];         // fetch return value
        if (vm->current_task != NULL && vm->call_depth == 0) {  // coroutine body returning
            FutureObject* cur = vm->current_task;               // coroutine being completed
            vm->current_task = NULL;                            // leave coroutine mode
            vm->running = false;                                // stop this slice
            future_resolve(vm, cur, ret_val);                   // resolve its future, wake waiters
            return true;                                        // back to scheduler
        }
        if (likely(vm->call_depth > 0)) {        // returning from a function call (common)
            vm->call_depth--;                    // pop call frame
            int return_addr = vm->call_stack[vm->call_depth].return_address;  // get return address
            int dest_reg = vm->call_stack[vm->call_depth].dest_reg;           // get dest register
            vm->current_frame = vm->call_stack[vm->call_depth].frame_index;   // restore frame index
            regs = vm->call_stack[vm->call_depth].caller_registers;  // restore cached caller register frame base
            vm->registers = regs;                // update local regs pointer
            vm->iterator_depth = vm->call_stack[vm->call_depth].base_iterator_depth;  // restore iterator depth
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = vm->call_stack[vm->call_depth].base_table_iter_depth;  // restore table iterator depth
            regs[dest_reg] = ret_val;            // store return value in caller's dest reg (unboxed bool, no incref)
            ip = &vm->code[return_addr];         // jump to return address
            goto *dispatch_table[ip->opcode];    // dispatch next instruction
        }
        vm->running = false;                     // top-level return, stop execution (rare)
        goto OP_HALT_LABEL;                      // jump to halt
    }
    OP_RETURN_NONE_LABEL: {
        if (vm->current_task != NULL && vm->call_depth == 0) {  // coroutine body returning
            FutureObject* cur = vm->current_task;               // coroutine being completed
            vm->current_task = NULL;                            // leave coroutine mode
            vm->running = false;                                // stop this slice
            future_resolve(vm, cur, MAKE_NONE());               // resolve its future with none
            return true;                                        // back to scheduler
        }
        if (likely(vm->call_depth > 0)) {           // most returns are from function calls
            vm->call_depth--;                       // pop call frame
            int return_addr = vm->call_stack[vm->call_depth].return_address;  // get return address
            int dest_reg = vm->call_stack[vm->call_depth].dest_reg;           // get dest register
            vm->current_frame = vm->call_stack[vm->call_depth].frame_index;   // restore frame index
            regs = vm->call_stack[vm->call_depth].caller_registers;  // restore cached caller register frame base
            vm->registers = regs;                   // update local regs pointer
            vm->iterator_depth = vm->call_stack[vm->call_depth].base_iterator_depth;  // restore iterator depth
            VM_SYNC_ITER_TOP(vm);
            vm->table_iter_depth = vm->call_stack[vm->call_depth].base_table_iter_depth;  // restore table iterator depth
            if (unlikely((regs[dest_reg] & QNAN) == QNAN)) {  // old value is heap object (rare)
                value_decref(regs[dest_reg]);       // release old value in dest
            }
            regs[dest_reg] = MAKE_NONE();           // store none in caller's dest reg (no incref needed)
            ip = &vm->code[return_addr];            // jump to return address
            goto *dispatch_table[ip->opcode];       // dispatch next instruction
        }
        vm->running = false;                        // top-level return, stop execution (rare)
        goto OP_HALT_LABEL;                         // jump to halt
    }

    OP_ASYNC_CALL_LABEL: {
        int dest_reg = ip->operands[0];              // dest register for the pending future
        int func_idx = ip->operands[1];              // function table index of the async body
        int arg_count = ip->operands[2];             // number of arguments on the args stack

        FutureObject* fut = (FutureObject*)malloc(sizeof(FutureObject));  // allocate pending future
        if (unlikely(!fut)) {                        // oom: report and halt
            fprintf(stderr, "\033[31mRuntime Error: Out of memory allocating async future\n\033[0m");
            vm->had_error = true;                    // mark failure
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // unwind through halt
        }
        fut->args = arg_count > 0 ? (Value*)malloc(sizeof(Value) * arg_count) : NULL;  // capture buffer
        if (unlikely(arg_count > 0 && !fut->args)) { // oom: report and halt
            fprintf(stderr, "\033[31mRuntime Error: Out of memory allocating async future args\n\033[0m");
            free(fut);                               // release partial future
            vm->had_error = true;                    // mark failure
            vm->running = false;                     // stop execution
            goto OP_HALT_LABEL;                      // unwind through halt
        }
        fut->header.ref_count = 1;                   // fresh object refcount
        fut->header.type = VAL_FUTURE;               // mark type as future
        fut->result = MAKE_NONE();                   // filled in when awaited
        fut->state = 0;                              // pending
        fut->func_idx = func_idx;                    // body to run on await
        fut->arg_count = arg_count;                  // captured argument count
        fut->register_pool = NULL;                   // pool allocated lazily in future_start
        fut->frame_offset = NULL;
        fut->frame_capacity = NULL;
        fut->frame_used = NULL;
        fut->pool_capacity = 0;
        fut->current_frame = 0;
        fut->frame_arrays_size = 0;                  // arrays allocated lazily in future_start
        fut->owns_frame = false;
        fut->frame_idx = -1;                         // legacy field, unused
        fut->saved_ip = 0;                           // no resume point yet
        fut->saved_dest_reg = -1;                    // no pending await
        fut->awaiting = MAKE_NONE();                 // nothing awaited
        fut->waiters = NULL;                         // no waiters yet
        fut->waiter_count = 0;                       // empty
        fut->waiter_capacity = 0;                    // no capacity
        fut->saved_iter_depth = -1;                  // no active loops
        fut->saved_table_iter_depth = -1;            // no active table iterators
        fut->saved_call_depth = 0;                   // fresh coroutine starts at depth 0
        for (int i = 0; i < arg_count; i++) {        // capture args from args stack
            Value a = vm->args_stack[vm->args_top - arg_count + i];
            if ((a & QNAN) == QNAN) value_incref(a); // keep a reference in the future
            fut->args[i] = a;                        // store captured value
        }
        vm->args_top -= arg_count;                   // pop args stack
        if ((regs[dest_reg] & QNAN) == QNAN) value_decref(regs[dest_reg]);  // release old dest
        regs[dest_reg] = MAKE_FUTURE(fut);           // return pending future
        if (fut->func_idx >= 0) {                    // async body: schedule eagerly
            future_start(vm, fut);                   // enqueue coroutine for the scheduler
        }
        ip++; goto *dispatch_table[ip->opcode];      // no execution, caller continues
    }
    OP_ASYNC_CALL_BUILTIN_LABEL: {
        int dest_reg = ip->operands[0];              // dest register for return value
        int name_idx = ip->operands[1];              // constant pool index for builtin name
        int arg_count = ip->operands[2];             // number of arguments
        Value args[VM_MAX_ARGS_STACK];               // local args array
        // same contract as OP_CALL_BUILTIN: the copy below defines the entire live
        // region [0, arg_count), so the full-buffer NONE fill was dead work
        for (int i = 0; i < arg_count && i < VM_MAX_ARGS_STACK; i++) {
            args[i] = vm->args_stack[vm->args_top - arg_count + i];  // copy args from stack
        }
        Value result;                                // placeholder for return value

        vm->builtin_async = true;                    // signal libraries to offload
        bool ok = vm_call_builtin(vm, chunk->constants[name_idx].string_value, arg_count, args, &result);
        vm->builtin_async = false;                   // clear the signal

        for (int i = 0; i < arg_count; i++) {
            value_decref(vm->args_stack[vm->args_top - arg_count + i]);  // release args from stack
        }
        vm->args_top -= arg_count;                   // pop args from args stack
        if (ok) {
            value_decref(vm->registers[dest_reg]);   // release old dest value
            vm->registers[dest_reg] = result;        // store result from builtin
        } else {
            value_decref(vm->registers[dest_reg]);   // release old dest value
            vm->registers[dest_reg] = MAKE_NONE();   // builtin failed, store none
        }
        if (dest_reg >= vm->frame_used[vm->current_frame]) {
            vm->frame_used[vm->current_frame] = dest_reg + 1;  // track max register used
        }
        if (unlikely(vm->exit_requested)) {          // os.exit() raised a shutdown request
            vm->running = false;                     // stop the interpreter loop
            goto OP_HALT_LABEL;                      // unwind through halt for clean teardown
        }
        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }
    OP_AWAIT_LABEL: {
        int dest = ip->operands[0];                  // dest register index
        int src = ip->operands[1];                   // source register index
        Value v = regs[src];                         // value being awaited

        if (IS_FUTURE(v)) {                          // awaiting a future
            FutureObject* fut = AS_FUTURE(v);

            if (fut->state == 1) {                   // already resolved: read result
                Value result = fut->result;
                if ((result & QNAN) == QNAN) value_incref(result);
                if ((regs[dest] & QNAN) == QNAN) value_decref(regs[dest]);
                regs[dest] = result;
                ip++; goto *dispatch_table[ip->opcode];
            }

            if (vm->current_task != NULL) {          // inside a coroutine: suspend
                FutureObject* cur = vm->current_task;
                cur->saved_ip = (ip + 1) - vm->code; // resume after AWAIT
                cur->saved_dest_reg = dest;          // where the result goes
                value_decref(cur->awaiting);         // release previous awaited future
                cur->awaiting = v;                   // remember what we wait on
                value_incref(v);                     // keep reference
                cur->saved_iter_depth = vm->iterator_depth;               // save loop depth
                cur->saved_table_iter_depth = vm->table_iter_depth;       // save table iterator depth
                cur->saved_call_depth = vm->call_depth;                   // save call depth
                future_add_waiter(fut, cur);         // register as waiter
                if (fut->register_pool == NULL) future_start(vm, fut);  // launch awaited body if pending
                vm->current_task = NULL;             // leave coroutine mode
                vm->running = false;                 // stop this slice
                return true;                         // back to scheduler
            }

            // top-level await: drive the scheduler
            Value result;
            vm_drive_until(vm, v, &result);
            regs = vm->registers;                    // reload regs in case pool was reallocated
            frame_cap = vm->frame_capacity;          // refresh cached pointers after context switch
            frame_off = vm->frame_offset;
            if ((regs[dest] & QNAN) == QNAN) value_decref(regs[dest]);
            regs[dest] = result;
            ip++; goto *dispatch_table[ip->opcode];
        }

        if (dest != src) {                           // non-future passthrough: copy
            if ((regs[dest] & QNAN) == QNAN) value_decref(regs[dest]);
            if ((v & QNAN) == QNAN) value_incref(v);
            regs[dest] = v;
        }
        ip++; goto *dispatch_table[ip->opcode];      // advance to next instruction
    }

    OP_LOAD_GLOBAL_LABEL: {
        int dest = ip->operands[0];              // dest register index
        int idx = ip->operands[1];               // global variable index
        Value gv = vm->globals[idx];             // fetch global value
        Value old = regs[dest];                  // previous value in dest
        
        if (unlikely((old & QNAN) == QNAN)) {    // old value was heap-allocated
            value_decref(old);                   // release it before overwriting
        }
        regs[dest] = gv;                         // store new value
        if (unlikely((gv & QNAN) == QNAN)) {     // new value is heap-allocated
            value_incref(gv);                    // take a reference for the register
        }
        
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }
    OP_STORE_GLOBAL_LABEL: {
        int src = ip->operands[0];               // source register index
        int idx = ip->operands[1];               // global variable index
        Value sv = regs[src];                    // fetch source value
        Value old = vm->globals[idx];            // previous global value
        
        if (unlikely((old & QNAN) == QNAN)) {    // old value was heap-allocated
            value_decref(old);                   // release it before overwriting
        }
        vm->globals[idx] = sv;                   // store new value into global
        if (unlikely((sv & QNAN) == QNAN)) {     // new value is heap-allocated
            value_incref(sv);                    // take a reference for the global slot
        }
        
        ip++; goto *dispatch_table[ip->opcode];  // advance to next instruction
    }

    OP_HALT_LABEL:
        vm->running = false;                          // stop this interpreter pass
        return !vm->had_error;                         // vm_execute tail does the drain
}

// inline-cache miss for table[const-string-key] reads
Value vm_asm_ic_get_slow(VM* vm, Table* table, StringObject* key_str, TableConstIC* ic) {
    (void)vm;                                         // vm is reserved for the asm abi
    Value val = MAKE_NONE();                          // default result on miss
    Value key = MAKE_STRING(key_str);                 // box the interned key
    table_get(table, key, &val);                      // increfs the hit value
    if (ic != NULL) {                                 // refill mirrors the c handler
        if (ic->table != table) {                     // switching to a different table
            if (ic->table != NULL) {
                value_decref(MAKE_TABLE(ic->table));  // release the pinned one
            }
            ic->table = table;                        // pin the new table so the pointer
            value_incref(MAKE_TABLE(table));          // cannot be freed while cached
        }
        ic->key = key_str;                             // per-pc constant, stable
        ic->generation = table->generation;            // snapshot for staleness checks
        ic->entry = NULL;                              // reset; refill below only on hit
        if (table->entries != NULL && key_str->hash_computed) {
            uint32_t h = key_str->hash;                // same walk as table_get
            uint32_t slot = h & (uint32_t)(table->capacity - 1);
            TableEntry* e = table->entries[slot];
            while (e) {
                if (e->hash == h && key_equal(e->key, key)) {
                    ic->entry = e;                     // cache the entry pointer
                    break;
                }
                e = e->next;
            }
        }
    }
    return val;                                        // caller publishes into the dest reg
}

// inline-cache miss for table[const-string-key] writes
void vm_asm_ic_set_slow(VM* vm, Table* table, StringObject* key_str, TableConstIC* ic, Value val) {
    (void)vm;                                          // vm is reserved for the asm abi
    Value key = MAKE_STRING(key_str);                  // box the interned key
    table_set(table, key, val);                        // full refcount handling
    if (ic != NULL) {                                  // refill mirrors the c handler
        if (ic->table != table) {
            if (ic->table != NULL) {
                value_decref(MAKE_TABLE(ic->table));
            }
            ic->table = table;
            value_incref(MAKE_TABLE(table));
        }
        ic->key = key_str;
        ic->generation = table->generation;
        ic->entry = NULL;
        if (table->entries != NULL && key_str->hash_computed) {
            uint32_t h = key_str->hash;
            uint32_t slot = h & (uint32_t)(table->capacity - 1);
            TableEntry* e = table->entries[slot];
            while (e) {
                if (e->hash == h && key_equal(e->key, key)) {
                    ic->entry = e;
                    break;
                }
                e = e->next;
            }
        }
    }
}

// table growth for positional append
void vm_asm_table_append(Table* table, Value val) {
    if (table->array_part == NULL) {                   // lazy init of the array part
        table->array_capacity = TABLE_ARRAY_INIT;
        table->array_part = sinter_array_alloc(TABLE_ARRAY_INIT);
        for (int i = 0; i < TABLE_ARRAY_INIT; i++) {
            table->array_part[i] = MAKE_NONE();        // fill with the empty marker
        }
    }
    int idx = table->array_count;                      // append position
    if (idx >= table->array_capacity) {
        array_part_grow(table, idx);                   // resize to fit
    }
    value_decref(table->array_part[idx]);              // release old slot value
    table->array_part[idx] = val;                      // store the new value
    value_incref(table->array_part[idx]);              // the slot now owns a reference
    table->array_count++;
}