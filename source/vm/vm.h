// source/vm/vm.h
// Core virtual machine state and lifecycle for the Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef VM_H
#define VM_H

#include "bytecode.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm_future.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdatomic.h>

// global runtime toggle for the JIT; false means "never call jit"
#if SINTER_JIT_ENABLED
extern bool sinter_jit_runtime_enabled;
#endif

// platform abstractions for background worker coordination
#ifdef _WIN32
    #include <windows.h>
    typedef CRITICAL_SECTION SinterMutex;          // windows critical section
    typedef CONDITION_VARIABLE SinterCond;         // windows condition variable
    #define SINTER_MUTEX_INIT(m)     InitializeCriticalSection(m)
    #define SINTER_MUTEX_LOCK(m)     EnterCriticalSection(m)
    #define SINTER_MUTEX_UNLOCK(m)   LeaveCriticalSection(m)
    #define SINTER_MUTEX_DESTROY(m)  DeleteCriticalSection(m)

    #define SINTER_COND_INIT(c)      InitializeConditionVariable(c)
    #define SINTER_COND_WAIT(c, m)   SleepConditionVariableCS((c), (m), INFINITE)
    #define SINTER_COND_SIGNAL(c)    WakeConditionVariable(c)
    #define SINTER_COND_BROADCAST(c) WakeAllConditionVariable(c)
    #define SINTER_COND_DESTROY(c)   ((void)0)      // windows condvars need no teardown
#else
    #include <pthread.h>
    typedef pthread_mutex_t SinterMutex;           // posix mutex
    typedef pthread_cond_t  SinterCond;            // posix condition variable
    #define SINTER_MUTEX_INIT(m)     pthread_mutex_init(m, NULL)
    #define SINTER_MUTEX_LOCK(m)     pthread_mutex_lock(m)
    #define SINTER_MUTEX_UNLOCK(m)   pthread_mutex_unlock(m)
    #define SINTER_MUTEX_DESTROY(m)  pthread_mutex_destroy(m)

    #define SINTER_COND_INIT(c)      pthread_cond_init(c, NULL)
    #define SINTER_COND_WAIT(c, m)   pthread_cond_wait(c, m)
    #define SINTER_COND_SIGNAL(c)    pthread_cond_signal(c)
    #define SINTER_COND_BROADCAST(c) pthread_cond_broadcast(c)
    #define SINTER_COND_DESTROY(c)   pthread_cond_destroy(c)
#endif

// branch prediction hints for compiler optimization
#if defined(__GNUC__) || defined(__clang__)
    #define likely(x)   __builtin_expect(!!(x), 1)
    #define unlikely(x) __builtin_expect(!!(x), 0)
#endif

// call stack limits
#define VM_MAX_CALL_FRAMES 1024
#define VM_MAX_FRAMES VM_MAX_CALL_FRAMES
#define VM_MAX_ITER_STACK VM_MAX_CALL_FRAMES
#define VM_INITIAL_GLOBALS 64
#define VM_MAX_GLOBALS (1 << 24)     // hard upper bound (16M)
#define VM_MAX_ARGS_STACK 64

// register frame configuration
#define REGISTER_INITIAL_SIZE 16    // starting register count per frame
#define REGISTER_MAX_SIZE 4096      // safety cap per frame

// a module-level builtin dispatcher: resolves "module.function" names
typedef bool (*BuiltinFn)(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#if SINTER_JIT_ENABLED
struct JITContext;   // forward declaration, only when JIT is compiled in
#endif

// main virtual machine state with registers, call stack, and execution context
// (the VM typedef itself comes from vm_value.h)
struct VM {
    Value* register_pool;            // single contiguous array for all frame registers
    int* frame_offset;               // offset of each frame in register_pool
    int* frame_capacity;             // capacity of each frame
    int* frame_used;                 // highest register used in each frame
    int pool_capacity;               // total size of register_pool
    Value* registers;                // hot pointer to current frame's registers
    int current_frame;               // index of the currently active frame

    Value* globals;                  // heap-allocated global storage (grows on demand)
    int global_count;                // number of initialized globals
    int global_capacity;             // allocated capacity of the globals array

    Value args_stack[VM_MAX_ARGS_STACK]; // stack for passing arguments to functions
    int args_top;                        // top index of the arguments stack

    struct {
        int return_address;        // instruction pointer to resume after call returns
        int base_iterator_depth;   // saved loop iterator depth for nested loops
        int base_table_iter_depth; // saved table iterator depth for nested loops
        int frame_index;           // frame index for restoring registers
        int dest_reg;              // destination register for the return value
        Value* caller_registers;   // cached pointer to caller's registers
    } call_stack[VM_MAX_CALL_FRAMES];

    int call_depth;                // current call stack depth

    BytecodeChunk* chunk;          // currently executing bytecode chunk
    Instruction* code;             // pointer to chunk's code array for fast instruction dispatch
    int code_count;                // total number of instructions in the chunk

    bool running;                  // whether the VM is actively executing
    bool had_error;                // whether an error occurred during execution
    bool exit_requested;           // os.exit() was called
    int  exit_code;                // code passed to os.exit()

    bool builtin_async;            // true when the current CALL_BUILTIN_ASYNC is executing
    ForIter* iterator_stack;       // active numeric for-loops
    int iterator_depth;            // nesting depth of active numeric for-loops
    ForIter top_level_iter_storage[VM_MAX_ITER_STACK];  // backing storage for top-level numeric loops

    TableIterState* table_iters;   // state for table iteration (for value in table loops)
    int table_iter_depth;          // nesting depth of active table iterators
    TableIterState top_level_table_iter_storage[VM_MAX_ITER_STACK];  // backing storage for top-level table iterators  // backing storage for top-level table iterators

    StringInternTable intern_table; // global string interning table for deduplication
    TableConstIC* const_ic;         // per-pc ic, sized to current chunk
    int           const_ic_capacity;// number of slots allocated in const_ic
    BytecodeChunk* const_ic_chunk;  // chunk the ic was last (re)filled for; entries are
                                    // only reused when this pointer matches, so the pc-keyed
                                    // cache never leaks across different bytecode streams

    const char* source;             // source code string for error reporting

#if SINTER_JIT_ENABLED
    struct JITContext* jit;         // native JIT, NULL if unavailable / disabled
#endif

    Value args_table;               // table of command line arguments (1-indexed)

    FutureObject** ready;           // ready coroutine queue
    int ready_count;                // number of ready coroutines
    int ready_capacity;             // allocated capacity of ready queue
    int ready_head;                 // index of the head of the ring buffer
    FutureObject* current_task;     // coroutine currently executing, NULL at top level
    SleepTimer* timers;             // pending sleep timers
    SinterMutex completion_mutex;     // protects completions and pending_workers
    SinterCond  completion_cond;      // signalled when a worker pushes a completion
    Completion* completions;        // queue of finished background tasks
    _Atomic int pending_workers;    // number of live worker threads (atomic: read unlocked as a hint)

    // optional user callback consulted by vm_call_builtin
    bool (*c_function_dispatch)(struct VM* vm, const char* name,
                                int arg_count, Value* args, Value* result);
    void* c_function_state;
    bool preserve_globals;

    Table* cycle_head;              // head of the all-tables list, tracked for teardown sweep
    SinterMutex cycle_lock;           // protects cycle_head across the main and worker threads

    struct UiContext* ui;           // per-vm ui state, freed on teardown

    // pre-decoded constant mirrors filled once per chunk at entry, indexed by constant id
    uint64_t* const_value_cache;      // boxed Value bits per constant, 0 = no shortcut
    StringObject** const_str_cache;   // cached StringObject* per constant
    int const_cache_count;            // number of valid entries in both caches
    BytecodeChunk* const_cache_chunk; // chunk the caches were built for

    // per-pc resolved builtin dispatch cache for the asm kernel
    BuiltinFn* builtin_cache;      // per-pc resolved handler or null
    int builtin_cache_capacity;    // number of pc slots allocated
    BytecodeChunk* builtin_cache_chunk; // chunk the cache was filled for

    // mirror of the jit's native-loop bitmap
    uint64_t* jit_loop_bitmap;

    // always &iterator_stack[iterator_depth]
    ForIter* iterator_top;

    // asm-kernel loop-index cache state
    uint8_t asm_for_flags;
};

// recompute the cached active-loop pointer after any iterator_depth change
#if SINTER_ASM_VM
#define VM_SYNC_ITER_TOP(vm) \
    ((vm)->iterator_top = &(vm)->iterator_stack[(vm)->iterator_depth])
#else
#define VM_SYNC_ITER_TOP(vm) ((void)0)
#endif

// swaps the thread-local "current VM" pointer used by table cycle tracking
VM* vm_tls_swap(VM* vm);
void vm_tls_restore(VM* prev);

// grows the globals array to hold at least `needed` entries
bool vm_ensure_globals(VM* vm, int needed);

// creates a new vm instance with the given source code
VM* vm_create(const char* source);

// destroys a vm instance and frees all resources
void vm_destroy(VM* vm);

// executes the given bytecode chunk in the vm
bool vm_execute(VM* vm, BytecodeChunk* chunk);

// populates vm->args_table with user command line arguments (1-indexed)
void vm_set_args(VM* vm, int argc, char** argv, bool skip_script_name);

// returns current wall-clock time in seconds
double sinter_now_seconds(void);

// materializes a compile-time table literal into a fresh table
Table* vm_materialize_const_table(BytecodeChunk* chunk, Constant* c);

// dispatches a builtin call to the appropriate module handler
bool vm_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif // VM_H