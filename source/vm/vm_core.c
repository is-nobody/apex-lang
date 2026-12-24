// source/vm/vm_core.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#if SINTER_JIT_ENABLED
#include "jit.h"
#endif
#include "os_module.h"
#include "sys_module.h"
#include "math_module.h"
#include "string_module.h"
#include "table_module.h"
#include "random_module.h"
#include "json_module.h"
#include "xml_module.h"
#include "csv_module.h"
#include "base_module.h"
#include "regex_module.h"
#include "crypto_module.h"
#include "zip_module.h"
#include "datetime_module.h"
#include "network_module.h"
#include "ui_module.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <stddef.h>
#ifdef _WIN32
#include <sys/timeb.h>
#include <process.h>
#else
#include <sys/time.h>
#include <unistd.h>
#endif

// global runtime toggle for the JIT; false means "never call jit"
#if SINTER_JIT_ENABLED
bool sinter_jit_runtime_enabled = true;
#endif

// thread-local current vm, set by vm_create
__thread VM* sinter_tls_cycle_vm = NULL;   // exported: the asm VM reads it directly
#define tls_cycle_vm sinter_tls_cycle_vm

VM* vm_tls_swap(VM* vm) {
    VM* prev = tls_cycle_vm;
    tls_cycle_vm = vm;
    return prev;
}

void vm_tls_restore(VM* prev) {
    tls_cycle_vm = prev;
}

#if SINTER_ASM_VM && SINTER_JIT_ENABLED
// live dispatch table and gate pair list exported by the asm kernel
extern unsigned long vm_asm_opcode_table[];
extern const long vm_asm_gate_pairs[];   // {opcode, gated, ungated}, -1 terminated

// points the asm dispatcher's gate-affected opcode slots
void vm_asm_set_jit_gates(bool jit_active) {
    for (int i = 0; vm_asm_gate_pairs[3 * i] >= 0; i++) {
        long op = vm_asm_gate_pairs[3 * i];
        vm_asm_opcode_table[op] = jit_active
            ? (unsigned long)vm_asm_gate_pairs[3 * i + 1]
            : (unsigned long)vm_asm_gate_pairs[3 * i + 2];
    }
}
#endif

// forward decl for the recursive table-literal materializer
Table* const_table_materialize(BytecodeChunk* chunk, Constant* c);

// materializes a compile-time table literal; public wrapper for the jit
Table* vm_materialize_const_table(BytecodeChunk* chunk, Constant* c) {
    return const_table_materialize(chunk, c);                 // forward to the static helper
}

// grows the globals array to hold at least `needed` entries
bool vm_ensure_globals(VM* vm, int needed) {
    if (!vm || needed < 0) return false;
    if (needed <= vm->global_capacity) return true;

    if (needed > VM_MAX_GLOBALS) return false;               // hard upper bound

    int new_cap = vm->global_capacity > 0 ? vm->global_capacity : VM_INITIAL_GLOBALS;
    while (new_cap < needed) {
        if (new_cap > VM_MAX_GLOBALS / 2) { new_cap = VM_MAX_GLOBALS; break; }
        new_cap *= 2;
    }
    if (new_cap < needed) return false;                       // belt-and-suspenders

    Value* ng = (Value*)realloc(vm->globals, sizeof(Value) * (size_t)new_cap);
    if (!ng) return false;

    for (int i = vm->global_capacity; i < new_cap; i++) ng[i] = MAKE_NONE();
    vm->globals = ng;
    vm->global_capacity = new_cap;
    return true;
}

// releases every table reference held by the per-pc inline cache and clears each slot back to its zero state
void const_ic_reset(VM* vm) {
    if (!vm->const_ic) return;                      // no cache allocated
    for (int i = 0; i < vm->const_ic_capacity; i++) {
        Table* t = vm->const_ic[i].table;           // table pinned by this slot
        if (t) {
            value_decref(MAKE_TABLE(t));            // release the IC's reference
        }
        vm->const_ic[i].table      = NULL;          // clear the slot
        vm->const_ic[i].key        = NULL;
        vm->const_ic[i].generation = 0;
        vm->const_ic[i].entry      = NULL;
    }
}

// creates a new vm instance with the given source code
VM* vm_create(const char* source) {
    VM* vm = (VM*)calloc(1, sizeof(VM));           // allocate and zero vm struct
    if (!vm) return NULL;                          // allocation failed
    
    vm->frame_offset = (int*)calloc(VM_MAX_FRAMES, sizeof(int));    // frame start offsets in pool
    vm->frame_capacity = (int*)calloc(VM_MAX_FRAMES, sizeof(int));  // frame capacities in registers
    vm->frame_used = (int*)calloc(VM_MAX_FRAMES, sizeof(int));      // highest register used per frame
    if (!vm->frame_offset || !vm->frame_capacity || !vm->frame_used) {
        free(vm->frame_offset);
        free(vm->frame_capacity);
        free(vm->frame_used);
        free(vm);
        return NULL;
    }
    
    if (!vm_ensure_frame_capacity(vm, 0, REGISTER_INITIAL_SIZE - 1)) {
        free(vm->frame_offset);
        free(vm->frame_capacity);
        free(vm->frame_used);
        free(vm->register_pool);               
        free(vm);
        return NULL;
    }
    
    vm->registers = vm->register_pool;            // fast pointer to frame 0 (offset 0)
    vm->current_frame = 0;                        // start at frame 0
    vm->global_count = 0;                         // no globals set yet
    vm->call_depth = 0;                           // no active calls
    vm->iterator_stack = vm->top_level_iter_storage;  // point at top-level numeric loop storage
    vm->iterator_depth = -1;                      // no active iterators
    VM_SYNC_ITER_TOP(vm);                          // cache the (empty) active frame
    vm->table_iters = vm->top_level_table_iter_storage;  // point at top-level table iterator storage
    vm->table_iter_depth = -1;                    // no active table iterators
    vm->running = false;                          // not running yet
    vm->had_error = false;                        // no errors yet
    vm->exit_requested = false;                   // no pending os.exit()
    vm->exit_code = 0;                            // default exit code
    vm->args_top = 0;                             // empty args stack
    vm->args_table = MAKE_NONE();                 // default to none until set
    vm->source = source;                          // store source pointer
    vm->cycle_head = NULL;                        // no tracked tables yet
    SINTER_MUTEX_INIT(&vm->cycle_lock);             // init tracker's list lock
    vm->builtin_async = false;                    // not inside an async builtin
    vm->ready = NULL;                             // no ready queue yet
    vm->ready_count = 0;                          // empty queue
    vm->ready_capacity = 0;                       // no capacity
    vm->ready_head = 0;                           // head at start of empty ring
    vm->current_task = NULL;                      // no active coroutine
    vm->timers = NULL;                            // no pending timers

    SINTER_MUTEX_INIT(&vm->completion_mutex);       // init completion lock
    SINTER_COND_INIT(&vm->completion_cond);         // init completion condvar
    vm->completions = NULL;                       // no pending completions
    vm->pending_workers = 0;                      // no live workers

    vm->c_function_dispatch = NULL;               // no host dispatch yet
    vm->c_function_state    = NULL;               // no host state
    vm->preserve_globals    = false;              // vm_execute resets globals by default

    vm->globals = NULL;                           // no globals yet
    vm->global_count = 0;
    vm->global_capacity = 0;
    if (!vm_ensure_globals(vm, VM_INITIAL_GLOBALS)) {   // allocate the initial globals array
        SINTER_MUTEX_DESTROY(&vm->completion_mutex);
        SINTER_COND_DESTROY(&vm->completion_cond);
        string_intern_table_free(&vm->intern_table);
        free(vm->frame_offset);
        free(vm->frame_capacity);
        free(vm->frame_used);
        free(vm->register_pool);
        free(vm);
        return NULL;
    }

    if (!string_intern_table_init(&vm->intern_table)) {  // init string intern table
        SINTER_MUTEX_DESTROY(&vm->completion_mutex);       // unwind what we already built
        SINTER_COND_DESTROY(&vm->completion_cond);
        free(vm->globals);
        free(vm->frame_offset);
        free(vm->frame_capacity);
        free(vm->frame_used);
        free(vm->register_pool);
        free(vm);
        return NULL;
    }
    return vm;                                    // return new vm
}

// populates vm->args_table with user command line arguments only (1-indexed)
void vm_set_args(VM* vm, int argc, char** argv, bool skip_script_name) {
    if (!vm) return;                                                 // null guard
    int start = skip_script_name ? 2 : 1;                            // skip interpreter+script or just binary name
    int user_argc = argc > start ? argc - start : 0;                 // count of user-supplied args
    Table* t = table_create(user_argc > 8 ? user_argc : 8);          // allocate table with sufficient capacity
    vm->args_table = MAKE_TABLE(t);                                  // store as tagged table value

    for (int i = start; i < argc; i++) {                             // iterate over user args
        Value key = MAKE_NUMBER((double)(i - start + 1));            // 1-based index

        int len = (int)strlen(argv[i]);                              // compute argument length
        StringObject* str = string_intern(&vm->intern_table, argv[i], len);  // intern argument string
        Value val = MAKE_STRING(str);                                // box interned string pointer

        table_set(t, key, val);                                      // insert into args table
        value_decref(val);                                           // release local reference
    }
}

// destroys a vm and frees all resources
void vm_destroy(VM* vm) {
    if (!vm) return;                              // guard against null
    value_decref(vm->args_table);                 // release args table and all contained strings

    // wait for any live background worker threads to finish before teardown
    while (1) {
        SINTER_MUTEX_LOCK(&vm->completion_mutex);   // read counter under lock
        int pending = vm->pending_workers;        // snapshot
        SINTER_MUTEX_UNLOCK(&vm->completion_mutex); // release lock
        if (pending <= 0) break;                  // no workers left
        vm_drain_completions(vm);                 // discard finished results
#ifdef _WIN32
        Sleep(1);                                 // short poll interval
#else
        usleep(1000);                             // short poll interval
#endif
    }
    vm_drain_completions(vm);                     // final sweep

    // drain pending timers first
    SleepTimer* t = vm->timers;                   // walk timer list
    while (t) {                                   // free every remaining timer
        SleepTimer* n = t->next;                  // save next before freeing
        value_decref(MAKE_FUTURE(t->fut));        // release timer's reference
        free(t);                                  // free timer node
        t = n;                                    // advance
    }
    vm->timers = NULL;

    // drain ready queue before touching top-level pool
    for (int i = 0; i < vm->ready_count; i++) {
        value_decref(MAKE_FUTURE(vm->ready[(vm->ready_head + i) % vm->ready_capacity]));  // release each queued future
    }
    free(vm->ready);                              // free ready queue array
    vm->ready = NULL;
    vm->ready_count = 0;
    vm->ready_head = 0;                           // reset head alongside the other queue fields
    vm->ready_capacity = 0;                       // reset capacity so a stray push allocates cleanly

    int total_regs = 0;
    for (int f = 0; f < VM_MAX_FRAMES; f++) {
        if (vm->frame_capacity[f] > 0) total_regs += vm->frame_capacity[f];  // sum all frame capacities
    }
    for (int i = 0; i < total_regs && i < vm->pool_capacity; i++) {
        value_decref(vm->register_pool[i]);       // release each register value
    }
    free(vm->register_pool);                      // free the shared register pool
    vm->register_pool = NULL;
    free(vm->frame_offset);                       // free frame offset array
    free(vm->frame_capacity);                     // free frame capacity array
    free(vm->frame_used);                         // free frame used array
    vm->frame_offset = NULL;
    vm->frame_capacity = NULL;
    vm->frame_used = NULL;

    for (int i = 0; i < vm->global_count; i++) {
        value_decref(vm->globals[i]);             // release each global
    }
    free(vm->globals);                            // free the globals array
    vm->globals = NULL;
    vm->global_count = 0;
    vm->global_capacity = 0;
    for (int i = 0; i < vm->args_top; i++) {
        value_decref(vm->args_stack[i]);          // release any remaining args
    }

    // release tables pinned by the per-pc inline cache before cycle_sweep
    const_ic_reset(vm);                           // release every table pinned by the IC
    free(vm->const_ic);                           // release per-pc inline cache
    vm->const_ic = NULL;
    vm->const_ic_capacity = 0;

    // release the constant mirrors and the builtin dispatch cache
    free(vm->const_value_cache);
    free(vm->const_str_cache);
    vm->const_value_cache = NULL;
    vm->const_str_cache = NULL;
    vm->const_cache_count = 0;
    vm->const_cache_chunk = NULL;
    free(vm->builtin_cache);
    vm->builtin_cache = NULL;
    vm->builtin_cache_capacity = 0;
    vm->builtin_cache_chunk = NULL;

    cycle_sweep(vm);                              // free tracked tables the decref pass left behind
    SINTER_MUTEX_DESTROY(&vm->cycle_lock);          // destroy tracker list lock
    SINTER_MUTEX_DESTROY(&vm->completion_mutex);    // destroy lock
    SINTER_COND_DESTROY(&vm->completion_cond);      // destroy condvar
    string_intern_table_free(&vm->intern_table);  // free interned strings
    if (tls_cycle_vm == vm) tls_cycle_vm = NULL;  // clear the thread-local target
    ui_context_destroy(vm->ui);                   // release ui backend resources
    vm->ui = NULL;                                // clear dangling pointer
#if SINTER_JIT_ENABLED
    jit_destroy(vm->jit);                         // release JIT and its code page
#endif
    free(vm);                                     // free vm struct
}

// resolves a builtin name to its module handler
static BuiltinFn resolve_module_handler(VM* vm, const char* name) {
    if (vm->c_function_dispatch != NULL) {
        return NULL;                          // the hook owns those names
    }
    switch (name[0]) {
        case 'o': if (strncmp(name, "os.", 3) == 0)     return os_call_builtin;      break;
        case 's':
            if (strncmp(name, "sys.", 4) == 0)     return sys_call_builtin;
            if (strncmp(name, "string.", 7) == 0)  return string_call_builtin;
            break;
        case 'm': if (strncmp(name, "math.", 5) == 0)   return math_call_builtin;    break;
        case 't': if (strncmp(name, "table.", 6) == 0)  return table_call_builtin;   break;
        case 'r':
            if (strncmp(name, "random.", 7) == 0) return random_call_builtin;
            if (strncmp(name, "regex.", 6) == 0)  return regex_call_builtin;
            break;
        case 'j': if (strncmp(name, "json.", 5) == 0)   return json_call_builtin;    break;
        case 'x': if (strncmp(name, "xml.", 4) == 0)    return xml_call_builtin;     break;
        case 'c':
            if (strncmp(name, "csv.", 4) == 0)    return csv_call_builtin;
            if (strncmp(name, "crypto.", 7) == 0) return crypto_call_builtin;
            break;
        case 'b': if (strncmp(name, "base.", 5) == 0)   return base_call_builtin;    break;
        case 'z': if (strncmp(name, "zip.", 4) == 0)    return zip_call_builtin;     break;
        case 'd': if (strncmp(name, "datetime.", 9) == 0) return datetime_call_builtin; break;
        case 'n': if (strncmp(name, "network.", 8) == 0) return network_call_builtin;  break;
        case 'u': if (strncmp(name, "ui.", 3) == 0)     return ui_call_builtin;      break;
        default: break;
    }
    return NULL;
}

// first call at a builtin call site
bool vm_asm_builtin_slow(VM* vm, int pc, const char* name, int arg_count, Value* args, Value* result) {
    bool ok = vm_call_builtin(vm, name, arg_count, args, result);
    if (pc < 0 || vm->chunk == NULL) return ok;
    if (vm->builtin_cache_chunk != vm->chunk                // new bytecode stream:
        || vm->builtin_cache_capacity < vm->code_count) {   // (re)build the cache
        free(vm->builtin_cache);
        vm->builtin_cache = (BuiltinFn*)calloc((size_t)vm->code_count, sizeof(BuiltinFn));
        vm->builtin_cache_capacity = vm->builtin_cache ? vm->code_count : 0;
        vm->builtin_cache_chunk = vm->chunk;
    }
    if (vm->builtin_cache != NULL && pc < vm->builtin_cache_capacity) {
        BuiltinFn fn = resolve_module_handler(vm, name);
        vm->builtin_cache[pc] = fn != NULL ? fn : (BuiltinFn)1; // 1 = plain builtin
    }
    return ok;
}

// dispatches built-in function calls to module-specific handlers
bool vm_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result) {
    if (vm->c_function_dispatch != NULL) {
        if (vm->c_function_dispatch(vm, name, arg_count, args, result)) {
            return true;
        }
    }
    // module names are unique by their first letter (except the s/c/r pairs)
    switch (name[0]) {
        case 'o':                                                            // os
            if (strncmp(name, "os.", 3) == 0) return os_call_builtin(vm, name, arg_count, args, result);
            break;
        case 's':                                                            // sys, string
            if (strncmp(name, "sys.", 4) == 0) return sys_call_builtin(vm, name, arg_count, args, result);
            if (strncmp(name, "string.", 7) == 0) return string_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'm':                                                            // math
            if (strncmp(name, "math.", 5) == 0) return math_call_builtin(vm, name, arg_count, args, result);
            break;
        case 't':                                                            // table
            if (strncmp(name, "table.", 6) == 0) return table_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'r':                                                            // random, regex
            if (strncmp(name, "random.", 7) == 0) return random_call_builtin(vm, name, arg_count, args, result);
            if (strncmp(name, "regex.", 6) == 0) return regex_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'j':                                                            // json
            if (strncmp(name, "json.", 5) == 0) return json_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'x':                                                            // xml
            if (strncmp(name, "xml.", 4) == 0) return xml_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'c':                                                            // csv, crypto
            if (strncmp(name, "csv.", 4) == 0) return csv_call_builtin(vm, name, arg_count, args, result);
            if (strncmp(name, "crypto.", 7) == 0) return crypto_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'b':                                                            // base
            if (strncmp(name, "base.", 5) == 0) return base_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'z':                                                            // zip
            if (strncmp(name, "zip.", 4) == 0) return zip_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'd':                                                            // datetime
            if (strncmp(name, "datetime.", 9) == 0) return datetime_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'n':                                                            // network
            if (strncmp(name, "network.", 8) == 0) return network_call_builtin(vm, name, arg_count, args, result);
            break;
        case 'u':                                                            // ui
            if (strncmp(name, "ui.", 3) == 0) return ui_call_builtin(vm, name, arg_count, args, result);
            break;
        default:                                                             // no module starts with this letter
            break;
    }

    if (strcmp(name, "number") == 0) {           // builtin: number(value) -> number
        if (arg_count >= 1) {
            if (IS_STRING(args[0])) {            // convert string to number
                char* endptr;
                double val = strtod(AS_STRING(args[0])->chars, &endptr);       // parse double from string
                if (endptr == AS_STRING(args[0])->chars || *endptr != '\0') {  // parse failed
                    *result = MAKE_NONE();       // return none on invalid input
                } else {
                    *result = MAKE_NUMBER(val);  // return parsed number
                }
            } else if (IS_NUMBER(args[0])) {     // already a number
                *result = args[0];               // return as is
                value_incref(*result);           // bump refcount for caller
            } else {
                *result = MAKE_NONE();           // unsupported type, return none
            }
        } else {
            *result = MAKE_NONE();               // no args, return none
        }
        return true;                             // handled
    }
    if (strcmp(name, "string") == 0) {           // builtin: string(value) -> string
        if (arg_count >= 1) {
            char buffer[256];                    // temp buffer for number conversion
            if (IS_NUMBER(args[0])) {
                double num = AS_NUMBER(args[0]);
                if (fabs(num) < 1e15 && fabs(num - (long long)num) < 1e-9)
                    snprintf(buffer, sizeof(buffer), "%.0f", num);
                else
                    snprintf(buffer, sizeof(buffer), "%.15g", num);
                *result = MAKE_STRING(string_intern(&vm->intern_table, buffer, strlen(buffer)));
            } else if (IS_NONE(args[0])) {
                *result = MAKE_STRING(string_intern(&vm->intern_table, "none", 4));  // intern "none"
            } else if (IS_BOOL(args[0])) {
                *result = MAKE_STRING(string_intern(&vm->intern_table, AS_BOOL(args[0]) ? "true" : "false", AS_BOOL(args[0]) ? 4 : 5));  // intern bool string
            } else if (IS_STRING(args[0])) {
                *result = args[0];               // already a string, return as is
                value_incref(*result);           // bump refcount for caller
            } else if (IS_TABLE(args[0])) {
                char* table_str = table_to_string(AS_TABLE(args[0]));  // convert table to string
                *result = MAKE_STRING(string_intern(&vm->intern_table, table_str, strlen(table_str)));  // intern result
                free(table_str);                 // free temp string
            } else if (IS_NAN(args[0])) {
                const char* s = (args[0] & 1) ? "-nan" : "nan";        // restore sign from bit 0
                *result = MAKE_STRING(string_intern(&vm->intern_table, s, (int)strlen(s)));
            } else {
                *result = MAKE_NONE();           // unsupported type, return none
            }
        }
        return true;                             // handled
    }
    if (strcmp(name, "type") == 0) {             // builtin: type(value) -> string
        if (arg_count >= 1) {
            const char* type_name = vm_value_type_name(args[0]);       // get type name string
            *result = MAKE_STRING(string_intern(&vm->intern_table, type_name, strlen(type_name)));  // intern type name
        } else {
            *result = MAKE_NONE();               // no args, return none
        }
        return true;                             // handled
    }
    return false;                                // not a recognized builtin
}


// forward decl for the recursive table-literal materializer
Table* const_table_materialize(BytecodeChunk* chunk, Constant* c);

// converts a scalar constant pool entry into a tagged runtime value
static inline Value const_to_value(BytecodeChunk* chunk, Constant* c) {
    switch (c->type) {
        case CONST_NUMBER:  return MAKE_NUMBER(c->number_value);
        case CONST_STRING:  return MAKE_STRING((StringObject*)c->cached_str);
        case CONST_BOOL:    return MAKE_BOOL(c->bool_value);
        case CONST_NONE:    return MAKE_NONE();
        case CONST_TABLE:   return MAKE_TABLE(const_table_materialize(chunk, c));
        default:            return MAKE_NONE();
    }
}

// builds a fresh Table from a CONST_TABLE entry; caller owns the reference
Table* const_table_materialize(BytecodeChunk* chunk, Constant* c) {
    int cap = c->table.array_capacity > 0 ? c->table.array_capacity : 8;
    Table* t = table_create(cap);
    int n_arr = c->table.array_count;
    int n_kv  = c->table.hash_count;

    for (int i = 0; i < n_arr; i++) {                           // positional items into array part
        Value v = const_to_value(chunk, &chunk->constants[c->table.value_indices[i]]);
        table_set_int(t, i, v);
        if ((v & QNAN) == QNAN) value_decref(v);                // table_set_int holds its own reference
    }
    for (int i = 0; i < n_kv; i++) {                            // key-value pairs into hash part
        Value k = const_to_value(chunk, &chunk->constants[c->table.key_indices[i]]);
        Value v = const_to_value(chunk, &chunk->constants[c->table.value_indices[n_arr + i]]);
        table_set(t, k, v);
        if ((k & QNAN) == QNAN) value_decref(k);
        if ((v & QNAN) == QNAN) value_decref(v);
    }
    return t;
}