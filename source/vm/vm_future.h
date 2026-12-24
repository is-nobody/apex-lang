// source/vm/vm_future.h
// Futures/coroutines and the async scheduler API for the Sinter VM
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef VM_FUTURE_H
#define VM_FUTURE_H

#include "vm_value.h"
#include "vm_table.h"

// state for a numeric for-loop, saved across coroutine suspension
typedef struct {
    double index;              // current loop iteration value
    double end;                // loop end bound (inclusive/exclusive based on step)
    double step;               // loop step increment (positive or negative)
} ForIter;

// future produced by an async call; also carries coroutine state while suspended
typedef struct FutureObject {
    RefCountedObject header;   // reference counting header for memory management
    Value result;              // the async body's return value, once resolved
    int state;                 // 0 = pending, 1 = resolved
    int func_idx;              // function table index of the async body
    int arg_count;             // number of captured arguments
    Value* args;               // heap array of captured argument values

    // per-coroutine register pool and frame bookkeeping (each coroutine owns
    // its own so concurrent coroutines never share frame slots)
    Value* register_pool;      // this coroutine's private register pool
    int* frame_offset;         // frame start offsets in register_pool
    int* frame_capacity;       // capacity of each frame in registers
    int* frame_used;           // highest register used per frame
    int pool_capacity;         // total pool capacity in registers
    int current_frame;         // active frame index within this pool
    int frame_arrays_size;     // number of entries allocated in each frame bookkeeping array
    bool owns_frame;           // true once pool was allocated, freed on completion

    int frame_idx;             // legacy: superseded by register_pool, kept for source compat
    int saved_ip;              // resume offset inside the body
    int saved_dest_reg;        // register that receives the awaited value
    Value awaiting;            // future we are currently waiting on (none if runnable)
    struct FutureObject** waiters;  // futures blocked on this one
    int waiter_count;          // number of waiters
    int waiter_capacity;       // capacity of the waiter array
    ForIter* saved_iters;            // heap-allocated numeric loop stack (VM_MAX_ITER_STACK slots)
    int saved_iter_depth;            // depth of the numeric iterator stack
    TableIterState* saved_table_iters;  // heap-allocated table iteration stack (VM_MAX_ITER_STACK slots)
    int saved_table_iter_depth;      // depth of the table iterator stack
    int saved_call_depth;      // call stack depth at suspension
} FutureObject;

// a finished background task waiting to be handed back to the scheduler
typedef struct Completion {
    FutureObject* fut;             // future to resolve (node owns one reference)
    Value result;                  // result value (node owns one reference if heap-tagged)
    struct Completion* next;       // next node in the pending list
} Completion;

// pending sleep that resolves its future when the deadline passes
typedef struct SleepTimer {
    double deadline;           // absolute seconds since epoch
    FutureObject* fut;         // future to resolve
    struct SleepTimer* next;   // linked list
} SleepTimer;

// starts a pending future as a coroutine and queues it for execution
void future_start(VM* vm, FutureObject* fut);

// resolves a future, waking its waiters
void future_resolve(VM* vm, FutureObject* fut, Value value);

// registers a waiter on a pending future
void future_add_waiter(FutureObject* fut, FutureObject* waiter);

// registers a timer that resolves the future after the given seconds
void vm_schedule_timer(VM* vm, double seconds, FutureObject* fut);

// drives the scheduler until the target future resolves
bool vm_drive_until(VM* vm, Value target, Value* out_result);

// synchronously interprets functions[func_idx] with the args currently on the vm args stack
int vm_call_sync(VM* vm, Value* dst, int func_idx, int arg_count);

// pushes a completed background task for the scheduler to resolve
void vm_push_completion(VM* vm, FutureObject* fut, Value result);

// drains the completion queue, resolving each future (scheduler thread only)
int vm_drain_completions(VM* vm);

// ensures a register frame has capacity for the given register (asm kernel calls this)
bool vm_ensure_frame_capacity(VM* vm, int frame_idx, int needed_reg);

#endif // VM_FUTURE_H