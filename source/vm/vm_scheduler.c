// source/vm/vm_scheduler.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stddef.h>
#ifdef _WIN32
#include <sys/timeb.h>
#include <process.h>
#else
#include <sys/time.h>
#include <unistd.h>
#endif

// returns current wall-clock time in seconds
double sinter_now_seconds(void) {
#ifdef _WIN32
    struct _timeb tb;                                   // windows timeb
    _ftime(&tb);                                        // read wall clock
    return (double)tb.time + (double)tb.millitm / 1000.0;  // combine into seconds
#else
    struct timeval tv;                                  // timeval buffer
    gettimeofday(&tv, NULL);                            // read wall clock
    return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;  // combine into seconds
#endif
}

// waits on a condition variable with a millisecond timeout, cross-platform
static void sinter_cond_timedwait_ms(SinterCond* c, SinterMutex* m, int ms) {
#ifdef _WIN32
    SleepConditionVariableCS(c, m, (DWORD)ms);           // windows uses relative ms
#else
    struct timespec ts;                                  // posix needs absolute time
    clock_gettime(CLOCK_REALTIME, &ts);                  // read current wall clock
    ts.tv_sec  += ms / 1000;                             // add whole seconds
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;          // add sub-second nanoseconds
    if (ts.tv_nsec >= 1000000000L) {                     // carry into seconds on overflow
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(c, m, &ts);                   // wait until deadline
#endif
}

// appends a future to the ready queue, taking a reference
static void scheduler_push(VM* vm, FutureObject* fut) {
    if (vm->ready_count >= vm->ready_capacity) {        // need more space
        int new_capacity = vm->ready_capacity == 0 ? 8 : vm->ready_capacity * 2;  // double capacity
        FutureObject** new_ready = (FutureObject**)malloc(  // allocate fresh buffer
                sizeof(FutureObject*) * new_capacity);
        for (int i = 0; i < vm->ready_count; i++) {     // linearize ring into fresh buffer
            new_ready[i] = vm->ready[(vm->ready_head + i) % vm->ready_capacity];
        }
        free(vm->ready);                                // free old ring buffer
        vm->ready = new_ready;                          // install fresh buffer
        vm->ready_capacity = new_capacity;              // update capacity
        vm->ready_head = 0;                             // reset head after linearization
    }
    vm->ready[(vm->ready_head + vm->ready_count) % vm->ready_capacity] = fut;  // append to tail
    vm->ready_count++;                                  // increment count
    value_incref(MAKE_FUTURE(fut));                     // queue holds a reference
}

// pops the next ready future, transfers queue reference to caller
FutureObject* scheduler_pop(VM* vm) {
    if (vm->ready_count == 0) return NULL;              // nothing to pop
    FutureObject* fut = vm->ready[vm->ready_head];      // take head
    vm->ready_head = (vm->ready_head + 1) % vm->ready_capacity;  // advance head circularly
    vm->ready_count--;                                  // decrement count
    return fut;                                         // caller now owns the reference
}

// registers a waiter on a pending future
void future_add_waiter(FutureObject* fut, FutureObject* waiter) {
    if (fut->waiter_count >= fut->waiter_capacity) {    // need more space
        fut->waiter_capacity = fut->waiter_capacity == 0 ? 4 : fut->waiter_capacity * 2;
        fut->waiters = (FutureObject**)realloc(fut->waiters,   // grow waiter array
                                               sizeof(FutureObject*) * fut->waiter_capacity);
    }
    fut->waiters[fut->waiter_count++] = waiter;         // append waiter
    value_incref(MAKE_FUTURE(waiter));                  // waiter array holds a reference
}

// resolves a pending future and queues every waiter as ready
void future_resolve(VM* vm, FutureObject* fut, Value value) {
    if (!fut || fut->state != 0) return;                // already resolved or invalid
    fut->result = value;                                // store result
    if ((value & QNAN) == QNAN) value_incref(value);    // keep reference
    fut->state = 1;                                     // mark resolved
    for (int i = 0; i < fut->waiter_count; i++) {       // wake each waiter
        FutureObject* w = fut->waiters[i];
        if (w->saved_dest_reg >= 0 && w->register_pool != NULL) {  // write awaited value into waiter's own pool
            Value* wregs = &w->register_pool[w->frame_offset[w->current_frame]];
            Value old = wregs[w->saved_dest_reg];
            if ((old & QNAN) == QNAN) value_decref(old);
            wregs[w->saved_dest_reg] = value;
            if ((value & QNAN) == QNAN) value_incref(value);
            w->saved_dest_reg = -1;                     // consumed, no pending await
        }
        value_decref(w->awaiting);                      // release awaited reference
        w->awaiting = MAKE_NONE();                      // no longer waiting
        scheduler_push(vm, w);                          // make runnable
        value_decref(MAKE_FUTURE(w));                   // release waiter-array reference
    }
    fut->waiter_count = 0;                              // clear waiter list
}

// pushes a completed background task for the scheduler to resolve
void vm_push_completion(VM* vm, FutureObject* fut, Value result) {
    Completion* c = (Completion*)malloc(sizeof(Completion));  // allocate node
    c->fut = fut;                                             // transfer future reference
    c->result = result;                                       // transfer result reference
    SINTER_MUTEX_LOCK(&vm->completion_mutex);                   // lock queue
    c->next = vm->completions;                                // prepend to list
    vm->completions = c;                                      // publish
    SINTER_COND_SIGNAL(&vm->completion_cond);                   // wake scheduler parked on completion_cond
    SINTER_MUTEX_UNLOCK(&vm->completion_mutex);                 // unlock
}

// drains the completion queue, resolving each future (scheduler thread only)
int vm_drain_completions(VM* vm) {
    SINTER_MUTEX_LOCK(&vm->completion_mutex);                   // take entire list
    Completion* list = vm->completions;                       // snapshot head
    vm->completions = NULL;                                   // reset queue
    SINTER_MUTEX_UNLOCK(&vm->completion_mutex);                 // unlock

    int count = 0;                                            // number of entries
    while (list) {
        Completion* next = list->next;                        // save next
        future_resolve(vm, list->fut, list->result);          // wake waiters, store result
        value_decref(MAKE_FUTURE(list->fut));                 // release worker's future ref
        if ((list->result & QNAN) == QNAN) {                  // heap-tagged result
            value_decref(list->result);                       // release node's result ref
        }
        free(list);                                           // free node
        list = next;                                          // advance
        count++;
    }
    if (count > 0) {                                          // update pending counter
        SINTER_MUTEX_LOCK(&vm->completion_mutex);               // lock
        vm->pending_workers -= count;                         // release worker slots
        if (vm->pending_workers < 0) vm->pending_workers = 0; // clamp to zero
        SINTER_MUTEX_UNLOCK(&vm->completion_mutex);             // unlock
    }
    return count;                                             // return drained count
}

// grows a future's frame bookkeeping arrays to hold at least min_size entries
static bool future_grow_frame_arrays(FutureObject* fut, int min_size) {
    if (fut->frame_arrays_size >= min_size) return true;   // already large enough
    int new_size = fut->frame_arrays_size > 0 ? fut->frame_arrays_size : FUTURE_FRAME_INITIAL;
    while (new_size < min_size) new_size *= 2;             // double until requested index fits
    if (new_size > VM_MAX_FRAMES) new_size = VM_MAX_FRAMES;  // never exceed hard cap

    int* new_offset = (int*)realloc(fut->frame_offset, new_size * sizeof(int));
    if (!new_offset) return false;                         // allocation failed
    fut->frame_offset = new_offset;
    int* new_capacity = (int*)realloc(fut->frame_capacity, new_size * sizeof(int));
    if (!new_capacity) return false;                       // allocation failed
    fut->frame_capacity = new_capacity;
    int* new_used = (int*)realloc(fut->frame_used, new_size * sizeof(int));
    if (!new_used) return false;                           // allocation failed
    fut->frame_used = new_used;

    for (int i = fut->frame_arrays_size; i < new_size; i++) {
        fut->frame_offset[i] = 0;                          // clear new tail offset
        fut->frame_capacity[i] = 0;                        // clear new tail capacity
        fut->frame_used[i] = 0;                            // clear new tail usage
    }
    fut->frame_arrays_size = new_size;                     // publish new size
    return true;                                           // growth succeeded
}

// ensures a register frame has enough capacity for the given register index
bool vm_ensure_frame_capacity(VM* vm, int frame_idx, int needed_reg) {
    // public: the asm kernel calls this to grow frames
    int arrays_size = vm->current_task ? vm->current_task->frame_arrays_size : VM_MAX_FRAMES;
    if (frame_idx >= arrays_size) {                      // frame beyond currently allocated arrays
        if (vm->current_task == NULL) return false;      // top-level arrays are always VM_MAX_FRAMES
        if (!future_grow_frame_arrays(vm->current_task, frame_idx + 1)) return false;
        vm->frame_offset   = vm->current_task->frame_offset;   // refresh slices after realloc
        vm->frame_capacity = vm->current_task->frame_capacity;
        vm->frame_used     = vm->current_task->frame_used;
        arrays_size        = vm->current_task->frame_arrays_size;
    }
    if (needed_reg < vm->frame_capacity[frame_idx]) {
        if (needed_reg >= vm->frame_used[frame_idx]) {
            vm->frame_used[frame_idx] = needed_reg + 1;  // track highest register used
        }
        return true;                                     // no growth needed
    }
    
    int old_cap = vm->frame_capacity[frame_idx];         // current capacity of this frame
    int new_cap = old_cap;                               // start from current capacity
    if (new_cap == 0) {
        new_cap = REGISTER_INITIAL_SIZE;                 // first allocation for untouched frame
        while (new_cap <= needed_reg) new_cap *= 2;      // double until requested register fits
    } else {
        while (new_cap <= needed_reg) {
            new_cap *= 2;                                // grow existing frame
            if (new_cap > REGISTER_MAX_SIZE) {           // safety cap against runaway growth
                fprintf(stderr, "\033[31mRuntime Error: register frame %d exceeded max size %d "
                        "(requested reg %d)\n\033[0m",
                        frame_idx, REGISTER_MAX_SIZE, needed_reg);
                return false;                            // allocation refused
            }
        }
    }
    
    int total_needed = 0;                                // accumulator for all frames
    for (int f = 0; f < arrays_size; f++) {
        int cap = (f == frame_idx) ? new_cap : vm->frame_capacity[f];  // use new cap for this frame
        if (cap > 0) total_needed += cap;                // sum all allocated frame capacities
    }
    
    if (total_needed > vm->pool_capacity) {
        int new_pool_cap = vm->pool_capacity;            // current pool capacity
        if (new_pool_cap == 0) new_pool_cap = REGISTER_INITIAL_SIZE;  // initial pool size
        while (new_pool_cap < total_needed) new_pool_cap *= 2;        // double until all frames fit
        
        // snapshot caller register offsets before realloc invalidates old_pool;
        // entries whose pointer lives in a different pool (an outer suspended
        // context while a sync call runs in a private pool) are left alone —
        // they belong to that pool and are rebased by its own growth passes
        int caller_offs[VM_MAX_CALL_FRAMES];             // per-frame offset from old pool base
        for (int i = 0; i < vm->call_depth; i++) {
            Value* cr = vm->call_stack[i].caller_registers;
            bool inside = cr >= vm->register_pool &&
                          cr <  vm->register_pool + vm->pool_capacity;
            caller_offs[i] = (cr && inside)
                ? (int)(cr - vm->register_pool) : -1;    // -1 means no rebase needed
        }
        Value* old_pool = vm->register_pool;             // remember old base to detect movement
        Value* new_pool = (Value*)realloc(vm->register_pool, new_pool_cap * sizeof(Value));  // resize pool
        if (!new_pool) {                                 // allocation failed
            fprintf(stderr, "\033[31mRuntime Error: Failed to grow register pool to %d registers\n\033[0m",
                    new_pool_cap);
            return false;
        }
        for (int i = vm->pool_capacity; i < new_pool_cap; i++) {
            new_pool[i] = MAKE_NONE();                   // fill new portion with none
        }
        vm->register_pool = new_pool;                    // update shared pool pointer
        vm->pool_capacity = new_pool_cap;                // update total pool capacity
        if (new_pool != old_pool) {                      // pool moved, rebase cached caller pointers
            for (int i = 0; i < vm->call_depth; i++) {
                if (caller_offs[i] >= 0)                 // skip frames that had no cached pointer
                    vm->call_stack[i].caller_registers = new_pool + caller_offs[i];
            }
        }
    }
    
    vm->frame_capacity[frame_idx] = new_cap;             // store new capacity for this frame
    vm->frame_used[frame_idx] = needed_reg + 1;          // mark registers up to needed_reg as used
    
    int offset = 0;                                      // running offset in the pool
    for (int f = 0; f < arrays_size; f++) {
        vm->frame_offset[f] = offset;                    // frame f starts at this pool offset
        if (vm->frame_capacity[f] > 0) offset += vm->frame_capacity[f];  // advance past this frame
    }
    
    vm->registers = &vm->register_pool[vm->frame_offset[vm->current_frame]];  // refresh current frame pointer
    
    return true;                                         // frame ready
}

// saves the vm's currently active pool context into a stack-local snapshot
void vm_context_save(VM* vm, SavedVMContext* s) {
    s->register_pool  = vm->register_pool;
    s->frame_offset   = vm->frame_offset;
    s->frame_capacity = vm->frame_capacity;
    s->frame_used     = vm->frame_used;
    s->pool_capacity  = vm->pool_capacity;
    s->current_frame  = vm->current_frame;
    s->iterator_stack = vm->iterator_stack;
    s->table_iters    = vm->table_iters;
    s->call_depth     = vm->call_depth;
}

// restores a previously saved pool context into the vm's active slot
void vm_context_restore(VM* vm, SavedVMContext* s) {
    vm->register_pool  = s->register_pool;
    vm->frame_offset   = s->frame_offset;
    vm->frame_capacity = s->frame_capacity;
    vm->frame_used     = s->frame_used;
    vm->pool_capacity  = s->pool_capacity;
    vm->current_frame  = s->current_frame;
    vm->iterator_stack = s->iterator_stack;
    vm->table_iters    = s->table_iters;
    vm->call_depth     = s->call_depth;
    vm->registers      = &vm->register_pool[vm->frame_offset[vm->current_frame]];
}

// installs a coroutine's private pool as the vm's active execution context
void vm_context_enter(VM* vm, FutureObject* task) {
    vm->register_pool  = task->register_pool;
    vm->frame_offset   = task->frame_offset;
    vm->frame_capacity = task->frame_capacity;
    vm->frame_used     = task->frame_used;
    vm->pool_capacity  = task->pool_capacity;
    vm->current_frame  = task->current_frame;
    vm->registers      = &vm->register_pool[vm->frame_offset[vm->current_frame]];

    vm->current_task   = task;                         // enter coroutine mode
    vm->call_depth     = task->saved_call_depth;       // restore saved call depth
    vm->iterator_stack = task->saved_iters;            // point at coroutine's numeric loop storage
    vm->iterator_depth = task->saved_iter_depth;       // restore numeric loop depth
    VM_SYNC_ITER_TOP(vm);
    vm->table_iters    = task->saved_table_iters;      // point at coroutine's table iterator storage
    vm->table_iter_depth = task->saved_table_iter_depth;  // restore table iterator depth
}

// captures the vm's active pool state back into a coroutine after a slice
void vm_context_capture(VM* vm, FutureObject* task) {
    task->register_pool  = vm->register_pool;          // save (possibly reallocated) pool
    task->frame_offset   = vm->frame_offset;
    task->frame_capacity = vm->frame_capacity;
    task->frame_used     = vm->frame_used;
    task->pool_capacity  = vm->pool_capacity;
    task->current_frame  = vm->current_frame;
    task->saved_iter_depth = vm->iterator_depth;       // save numeric loop depth
    task->saved_table_iter_depth = vm->table_iter_depth;  // save table iterator depth
    task->saved_call_depth = vm->call_depth;           // save call depth
    vm->iterator_stack = vm->top_level_iter_storage;   // restore top-level numeric loop storage
    vm->table_iters    = vm->top_level_table_iter_storage;  // restore top-level table iterator storage
    vm->current_task = NULL;                           // leave coroutine mode
}

// starts a pending future as a coroutine and queues it for execution
void future_start(VM* vm, FutureObject* fut) {
    if (fut->register_pool != NULL) return;             // already started
    if (fut->func_idx < 0) return;                      // leaf future, no body to run
    int needed = vm->chunk->functions[fut->func_idx].max_registers;
    if (needed < REGISTER_INITIAL_SIZE) needed = REGISTER_INITIAL_SIZE;
    if (needed < fut->arg_count) needed = fut->arg_count;

    fut->register_pool  = (Value*)malloc(sizeof(Value) * needed);   // private register pool
    fut->frame_offset   = (int*)calloc(FUTURE_FRAME_INITIAL, sizeof(int)); // private frame offsets
    fut->frame_capacity = (int*)calloc(FUTURE_FRAME_INITIAL, sizeof(int)); // private frame capacities
    fut->frame_used     = (int*)calloc(FUTURE_FRAME_INITIAL, sizeof(int)); // private usage counters
    fut->saved_iters       = (ForIter*)malloc(sizeof(ForIter) * VM_MAX_ITER_STACK);  // private numeric loop stack
    fut->saved_table_iters = (TableIterState*)malloc(sizeof(TableIterState) * VM_MAX_ITER_STACK);  // private table iterator stack
    if (!fut->register_pool || !fut->frame_offset ||
        !fut->frame_capacity || !fut->frame_used ||
        !fut->saved_iters || !fut->saved_table_iters) {             // allocation failed
        free(fut->register_pool);       fut->register_pool       = NULL;
        free(fut->frame_offset);        fut->frame_offset        = NULL;
        free(fut->frame_capacity);      fut->frame_capacity      = NULL;
        free(fut->frame_used);          fut->frame_used          = NULL;
        free(fut->saved_iters);         fut->saved_iters         = NULL;
        free(fut->saved_table_iters);   fut->saved_table_iters   = NULL;
        fprintf(stderr, "\033[31mRuntime Error: Out of memory starting async coroutine\n\033[0m");
        vm->had_error = true;                                       // propagate failure to the VM
        future_resolve(vm, fut, MAKE_NONE());                       // wake waiters, no hang
        return;                                                     // coroutine will not run
    }
    fut->frame_arrays_size = FUTURE_FRAME_INITIAL;      // size of the frame bookkeeping arrays
    fut->pool_capacity  = needed;                       // total capacity for this pool
    fut->current_frame  = 0;                            // body frame is index 0
    fut->frame_offset[0]   = 0;                         // body frame starts at pool offset 0
    fut->frame_capacity[0] = needed;                    // body frame capacity
    fut->frame_used[0]     = needed;                    // body frame fully used
    for (int i = 0; i < needed; i++) fut->register_pool[i] = MAKE_NONE();  // clear pool

    for (int i = 0; i < fut->arg_count; i++) {          // copy captured args into body frame
        fut->register_pool[i] = fut->args[i];
        if ((fut->args[i] & QNAN) == QNAN) value_incref(fut->args[i]);
    }
    fut->owns_frame = true;                             // pool now owned by this future
    fut->saved_ip = vm->chunk->functions[fut->func_idx].address;  // start of body
    fut->saved_dest_reg = -1;                           // no pending await
    fut->saved_iter_depth = -1;                         // no active loops
    fut->saved_table_iter_depth = -1;
    fut->saved_call_depth = 0;                          // fresh coroutine starts at depth 0
    scheduler_push(vm, fut);                            // make it ready
}

// registers a timer that resolves the future after the given seconds
void vm_schedule_timer(VM* vm, double seconds, FutureObject* fut) {
    SleepTimer* t = (SleepTimer*)malloc(sizeof(SleepTimer));  // allocate timer node
    t->deadline = sinter_now_seconds() + seconds;         // compute absolute deadline
    t->fut = fut;                                       // store future
    value_incref(MAKE_FUTURE(fut));                     // timer holds a reference
    t->next = vm->timers;                               // prepend to list
    vm->timers = t;                                     // update head
}

// fires all timers whose deadlines have passed
bool poll_timers(VM* vm) {
    double now = sinter_now_seconds();                    // current time
    bool fired = false;                                 // whether anything fired
    SleepTimer** pp = &vm->timers;                      // walk pointer chain
    while (*pp) {
        SleepTimer* t = *pp;                            // current timer
        if (t->deadline <= now) {                       // deadline reached
            *pp = t->next;                              // unlink
            future_resolve(vm, t->fut, MAKE_NONE());    // resolve with none
            value_decref(MAKE_FUTURE(t->fut));          // release timer's reference
            free(t);                                    // free node
            fired = true;                               // mark fired
        } else {
            pp = &t->next;                              // advance
        }
    }
    return fired;                                       // return status
}

// sleeps the thread until the earliest pending timer is due
void wait_for_next_timer(VM* vm) {
    // no timers, only workers: block on condvar until a completion arrives
    if (!vm->timers) {
        if (atomic_load_explicit(&vm->pending_workers, memory_order_relaxed) > 0) {
            SINTER_MUTEX_LOCK(&vm->completion_mutex);              // lock queue
            while (vm->completions == NULL && vm->pending_workers > 0) {
                SINTER_COND_WAIT(&vm->completion_cond, &vm->completion_mutex);  // sleep until signalled
            }
            SINTER_MUTEX_UNLOCK(&vm->completion_mutex);            // unlock queue
        }
        return;                                                  // nothing to wait on
    }

    // find the earliest deadline among pending timers
    double earliest = vm->timers->deadline;                      // start with list head
    for (SleepTimer* t = vm->timers->next; t; t = t->next) {
        if (t->deadline < earliest) earliest = t->deadline;      // track minimum
    }
    double wait = earliest - sinter_now_seconds();                 // seconds until earliest fires
    if (wait <= 0) return;                                       // already due, caller will poll

    int ms = (int)(wait * 1000.0);                               // convert to milliseconds
    if (ms < 1) ms = 1;                                          // avoid zero-timeout busy spin

    // no workers to wake us: sleep the full duration in one shot
    if (atomic_load_explicit(&vm->pending_workers, memory_order_relaxed) == 0) {
#ifdef _WIN32
        Sleep((DWORD)ms);                                        // windows sleep
#else
        usleep((useconds_t)ms * 1000);                           // posix sleep
#endif
        return;
    }

    // timers and workers both pending: wake on completion or timer deadline
    SINTER_MUTEX_LOCK(&vm->completion_mutex);                      // lock queue
    if (vm->completions == NULL && vm->pending_workers > 0) {
        sinter_cond_timedwait_ms(&vm->completion_cond, &vm->completion_mutex, ms);  // sleep with deadline
    }
    SINTER_MUTEX_UNLOCK(&vm->completion_mutex);                    // unlock queue
}

// drives the scheduler until the target future resolves
bool vm_drive_until(VM* vm, Value target, Value* out_result) {
    if (!IS_FUTURE(target)) {                           // non-future passthrough
        *out_result = target;
        if ((target & QNAN) == QNAN) value_incref(target);
        return true;
    }
    FutureObject* fut = AS_FUTURE(target);

    SavedVMContext saved_ctx;                           // snapshot of caller's pool
    vm_context_save(vm, &saved_ctx);

    int saved_iter_depth = vm->iterator_depth;          // save caller numeric loop depth
    int saved_titer = vm->table_iter_depth;             // save caller table iterator depth

    FutureObject* saved_task = vm->current_task;        // save caller's task mode

    if (fut->state == 0 && fut->register_pool == NULL) future_start(vm, fut);  // start target if pending

    while (fut->state == 0) {                           // drive until resolved
        if (vm->had_error) break;                       // abort scheduler on VM error
        bool ran = false;                               // did we run a slice?
        while (vm->ready_count > 0 && !vm->had_error) { // drain ready queue
            FutureObject* task = scheduler_pop(vm);     // take next task
            ran = true;                                 // mark progress

            vm_context_enter(vm, task);                 // install task's private pool
            vm_execute(vm, vm->chunk);                  // run one slice until suspend or return
            vm_context_capture(vm, task);               // save task's pool state back

            vm_context_restore(vm, &saved_ctx);         // back to caller's pool between tasks
            value_decref(MAKE_FUTURE(task));            // drop queue reference
        }
        if (fut->state != 0) break;                     // target resolved
        if (vm->had_error) break;                       // VM error

        if (vm_drain_completions(vm) > 0) continue;     // finished workers woke futures

        if (vm->timers || atomic_load_explicit(&vm->pending_workers, memory_order_relaxed) > 0) {
            wait_for_next_timer(vm);
            poll_timers(vm);
        } else if (!ran) {
            break;                                      // nothing to do, deadlock
        }
    }

    vm_context_restore(vm, &saved_ctx);                 // restore caller's pool
    vm->current_task = saved_task;                      // restore caller's task mode
    vm->iterator_depth = saved_iter_depth;
    VM_SYNC_ITER_TOP(vm);
    vm->table_iter_depth = saved_titer;

    if (fut->state == 1) {                              // resolved
        *out_result = fut->result;
        if ((fut->result & QNAN) == QNAN) value_incref(fut->result);
        return true;
    }
    *out_result = MAKE_NONE();                          // deadlock or error
    return false;
}

// synchronously interprets one function without the coroutine machinery
int vm_call_sync(VM* vm, Value* dst, int func_idx, int arg_count) {
    if (!vm || !dst || !vm->chunk || !vm->running) return 0;   // nothing we can run
    BytecodeChunk* chunk = vm->chunk;
    if (func_idx < 0 || func_idx >= chunk->func_count) return 0;
    if (arg_count < 0 || arg_count > vm->args_top) return 0;

    // sentinel resume point
    int halt_pc = -1;
    for (int i = chunk->code_count - 1;
         i >= 0 && i >= chunk->code_count - 16; i--) {
        if (chunk->code[i].opcode == OP_HALT) { halt_pc = i; break; }
    }
    if (halt_pc < 0) return 0;                          // no sentinel: coroutine fallback

    int needed = chunk->functions[func_idx].max_registers;
    if (needed < REGISTER_INITIAL_SIZE) needed = REGISTER_INITIAL_SIZE;
    if (needed < arg_count) needed = arg_count;
    if (needed > REGISTER_MAX_SIZE) return 0;          // absurd frame: stay safe

    // private pool: frame 0 = one result slot, frame 1 = callee body frame
    int pool_regs = 1 + needed;
    Value* pool = (Value*)malloc(sizeof(Value) * (size_t)pool_regs);
    int* frame_off  = (int*)malloc(sizeof(int) * (size_t)FUTURE_FRAME_INITIAL);
    int* frame_cap  = (int*)malloc(sizeof(int) * (size_t)FUTURE_FRAME_INITIAL);
    int* frame_used = (int*)malloc(sizeof(int) * (size_t)FUTURE_FRAME_INITIAL);
    if (!pool || !frame_off || !frame_cap || !frame_used) {  // oom: coroutine path
        free(pool); free(frame_off); free(frame_cap); free(frame_used);
        return 0;                                       // handles failure reporting
    }
    for (int i = 0; i < pool_regs; i++) pool[i] = MAKE_NONE();
    for (int i = 0; i < FUTURE_FRAME_INITIAL; i++) {
        frame_off[i] = 0; frame_cap[i] = 0; frame_used[i] = 0;
    }
    frame_off[0] = 0; frame_cap[0] = 1;  frame_used[0] = 1;   // shim result slot
    frame_off[1] = 1; frame_cap[1] = needed; frame_used[1] = needed;

    // seed the callee frame from the args stack
    for (int i = 0; i < arg_count; i++)
        pool[1 + i] = vm->args_stack[vm->args_top - arg_count + i];
    vm->args_top -= arg_count;

    // interpreter call-site semantics: the caller releases the old destination before the call
    Value old_dst = *dst;
    if ((old_dst & QNAN) == QNAN) value_decref(old_dst);
    *dst = MAKE_NONE();

    // outer context snapshot taken before the shim push
    SavedVMContext saved_ctx;
    vm_context_save(vm, &saved_ctx);
    int saved_iter_depth = vm->iterator_depth;
    int saved_titer_depth = vm->table_iter_depth;
    FutureObject* saved_task = vm->current_task;
    bool saved_running = vm->running;

    // stack overflow mirrors the interpreter's OP_CALL diagnostics
    if (vm->call_depth >= VM_MAX_CALL_FRAMES - 1) {
        fprintf(stderr, "\033[31mRuntime Error: Stack overflow - maximum call depth (%d) exceeded. "
                "Too many nested function calls or infinite recursion detected.\n\033[0m",
                VM_MAX_CALL_FRAMES);
        vm->had_error = true;
        vm->running = false;
        free(pool); free(frame_off); free(frame_cap); free(frame_used);
        return 1;                                        // call "completed" with an error
    }

    // shim call frame: the callee returns into frame 0's single slot and resumes at the trailing halt
    vm->call_stack[vm->call_depth].return_address = halt_pc;
    vm->call_stack[vm->call_depth].dest_reg       = 0;
    vm->call_stack[vm->call_depth].frame_index    = 0;
    vm->call_stack[vm->call_depth].base_iterator_depth = vm->iterator_depth;
    vm->call_stack[vm->call_depth].base_table_iter_depth = vm->table_iter_depth;
    vm->call_stack[vm->call_depth].caller_registers = pool; // &frame0[0]
    vm->call_depth++;

    // stack-allocated task identity: vm_execute only reads saved_ip here
    FutureObject shim;
    memset(&shim, 0, sizeof(shim));
    shim.header.ref_count = 1;                          // never boxed: count irrelevant
    shim.header.type      = VAL_FUTURE;
    shim.func_idx          = func_idx;
    shim.saved_ip          = chunk->functions[func_idx].address;
    shim.register_pool      = pool;
    shim.frame_offset       = frame_off;
    shim.frame_capacity     = frame_cap;
    shim.frame_used        = frame_used;
    shim.pool_capacity      = pool_regs;
    shim.current_frame      = 1;
    shim.frame_arrays_size  = FUTURE_FRAME_INITIAL;
    shim.saved_call_depth   = vm->call_depth;

    // install the private context
    vm->register_pool  = shim.register_pool;
    vm->frame_offset   = shim.frame_offset;
    vm->frame_capacity = shim.frame_capacity;
    vm->frame_used     = shim.frame_used;
    vm->pool_capacity  = shim.pool_capacity;
    vm->current_frame  = 1;
    vm->registers      = &vm->register_pool[frame_off[1]];
    vm->current_task   = &shim;

    vm_execute(vm, chunk);                              // run the callee to completion

    // harvest the result slot through the live pool pointer
    Value result = vm->register_pool[0];
    vm->register_pool[0] = MAKE_NONE();                 // sweep must not release it

    // pool-root sweep, identical to future_free_pool
    Value* live_pool = vm->register_pool;
    int live_cap = vm->pool_capacity;
    for (int i = 0; i < live_cap; i++) {
        if ((live_pool[i] & QNAN) == QNAN) value_decref(live_pool[i]);
        live_pool[i] = MAKE_NONE();
    }
    free(vm->frame_offset);
    free(vm->frame_capacity);
    free(vm->frame_used);

    vm_context_restore(vm, &saved_ctx);                 // back to the caller's context
    vm->current_task = saved_task;
    vm->iterator_depth = saved_iter_depth;
    VM_SYNC_ITER_TOP(vm);
    vm->table_iter_depth = saved_titer_depth;
    free(live_pool);

    // the callee's halt path clears vm->running even on success
    if (!vm->had_error && !vm->exit_requested) vm->running = saved_running;

    *dst = result;                                      // caller owns one reference
    return 1;
}