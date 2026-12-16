// source/vm/vm_value.c
// Implementation of Virtual Machine for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#include "vm_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>

// converts a value to a C string for concatenation (shared with the c loop)
const char* value_to_cstr(Value v, char* buf, int buf_size) {
    if (IS_NAN(v)) {
        const char* s = (v & 1) ? "-nan" : "nan";           // restore sign from bit 0
        snprintf(buf, buf_size, "%s", s);
        return buf;
    } else if (IS_NUMBER(v)) {
        double num = AS_NUMBER(v);
        if (fabs(num) >= 1e6 || fabs(num - (long long)num) < 1e-9)
            snprintf(buf, buf_size, "%.0f", num);           // large or integer, no decimals
        else
            snprintf(buf, buf_size, "%.15g", num);          // use general format with high precision
        return buf;
    } else if (IS_STRING(v)) {
        return AS_STRING(v)->chars;                      // return string's internal chars
    } else if (IS_NONE(v)) {
        return "none";                                   // string representation of none
    } else if (IS_BOOL(v)) {
        return AS_BOOL(v) ? "true" : "false";            // string representation of bool
    } else if (IS_TABLE(v)) {
        char* str = table_to_string(AS_TABLE(v));        // convert table to string
        int len = (int)strlen(str);                      // get length
        if (len < buf_size) {                            // fits in buffer
            memcpy(buf, str, len + 1);                   // copy to buffer
        } else {                                         // too large
            memcpy(buf, str, buf_size - 1);              // copy what fits
            buf[buf_size - 1] = '\0';                    // null terminate
        }
        free(str);                                       // free temp string
        return buf;                                      // return buffer
    } else {
        return "";                                       // fallback empty string
    }
}

// frees a coroutine's private register pool and frame arrays
void future_free_pool(FutureObject* fut) {
    if (!fut || !fut->owns_frame) return;                // nothing to free
    if (fut->register_pool) {                            // release live registers
        for (int i = 0; i < fut->pool_capacity; i++) {
            if ((fut->register_pool[i] & QNAN) == QNAN) {
                value_decref(fut->register_pool[i]);     // release heap-tagged slot
            }
            fut->register_pool[i] = MAKE_NONE();         // clear slot
        }
        free(fut->register_pool);                        // free pool buffer
        fut->register_pool = NULL;
    }
    free(fut->frame_offset);                             // free frame offsets
    free(fut->frame_capacity);                           // free frame capacities
    free(fut->frame_used);                               // free frame usage counters
    fut->frame_offset = NULL;
    fut->frame_capacity = NULL;
    fut->frame_used = NULL;
    free(fut->saved_iters);                              // free private numeric loop stack
    free(fut->saved_table_iters);                        // free private table iterator stack
    fut->saved_iters = NULL;
    fut->saved_table_iters = NULL;
    fut->frame_arrays_size = FUTURE_FRAME_INITIAL;
    fut->pool_capacity = 0;
    fut->current_frame = 0;
    fut->owns_frame = false;
}

// increments the reference count of a reference-counted value
void value_incref(Value v) {
    if (IS_STRING(v)) {
        StringObject* str = AS_STRING(v);               // unwrap string pointer
        if (str && str->header.ref_count != INT_MAX) {  // not interned (immortal)
            str->header.ref_count++;                    // bump refcount
        }
    } else if (IS_TABLE(v)) {
        Table* table = AS_TABLE(v);                     // unwrap table pointer
        if (table) table->header.ref_count++;           // bump refcount
    } else if (IS_FUTURE(v)) {
        FutureObject* fut = AS_FUTURE(v);               // unwrap future pointer
        if (fut) fut->header.ref_count++;               // bump refcount
    }
}

// decrements the reference count and frees the object when it reaches zero
void value_decref(Value v) {
    if ((v & QNAN) != QNAN) return;                    // unboxed immediate, no refcount needed
    
    if (IS_STRING(v)) {
        StringObject* str = AS_STRING(v);              // unwrap string pointer
        if (str->header.ref_count == INT_MAX) return;  // interned string, never freed
        if (--str->header.ref_count == 0) {            // decrement and check if dead
            if (str) free(str);                        // free string memory
        }
    } else if (IS_TABLE(v)) {
        Table* table = AS_TABLE(v);                    // unwrap table pointer
        if (--table->header.ref_count == 0) {          // decrement and check if dead
            table_destroy(table);                      // destroy table and all entries
        }
    } else if (IS_FUTURE(v)) {
        FutureObject* fut = AS_FUTURE(v);              // unwrap future pointer
        if (--fut->header.ref_count == 0) {            // decrement and check if dead
            for (int i = 0; i < fut->arg_count; i++) value_decref(fut->args[i]);  // release captured args
            free(fut->args);                           // free args array
            value_decref(fut->result);                 // release result value
            value_decref(fut->awaiting);               // release awaited future
            // release each waiter reference added by future_add_waiter
            for (int i = 0; i < fut->waiter_count; i++) {
                FutureObject* w = fut->waiters[i];
                if (IS_FUTURE(w->awaiting) && AS_FUTURE(w->awaiting) == fut) {
                    w->awaiting = MAKE_NONE();         // break back-reference, no decref
                }
                value_decref(MAKE_FUTURE(w));          // release fut's reference on w
            }
            free(fut->waiters);                        // free waiter list
            future_free_pool(fut);                     // free private register pool
            free(fut);                                 // free future struct
        }
    }
}

// returns a type name string for a value
const char* vm_value_type_name(Value value) {
    if (IS_NUMBER(value) || IS_NAN(value)) return "number";  // all nan-boxed doubles including real nan
    if (IS_STRING(value)) return "string";                   // string object pointer
    if (IS_NONE(value)) return "none";                       // special none tag
    if (IS_BOOL(value)) return "boolean";                    // special bool tag
    if (IS_TABLE(value)) return "table";                     // table object pointer
    if (IS_FUNCTION(value)) return "function";               // function index tag
    if (IS_FUTURE(value)) return "future";                   // future object pointer
    if (IS_LIGHTUSERDATA(value)) return "userdata";          // tagged raw c pointer
    return "unknown";                                        // fallback for unhandled types
}

// converts a value into its c-string representation; public wrapper for the jit
const char* vm_value_to_cstr(Value v, char* buf, int buf_size) {
    return value_to_cstr(v, buf, buf_size);                   // forward to the static helper
}

// recursively prints a table with indentation for nested structures
static void print_table_recursive(Table* table, int indent_level) {
    (void)indent_level;                          // indent_level handled inside table_to_string
    if (!table) return;                          // guard against null
    char* str = table_to_string(table);          // convert table to string
    printf("%s", str);                           // print to stdout
    free(str);                                   // free the temporary string
}

// prints a value to stdout with formatting
void vm_print_value(Value value) {
    if (IS_NAN(value)) {
        // bit 0 of the tagged nan carries the sign bit of the original double
        printf("%s", (value & 1) ? "-nan" : "nan");
    } else if (IS_NUMBER(value)) {
        double num = AS_NUMBER(value);
        if (num == (long long)num && fabs(num) < 1e15)
            printf("%.0f", num);        // exact integer, no decimals
        else
            printf("%.17g", num);       // shortest-ish round-trip
    } else if (IS_STRING(value)) {
        printf("%s", AS_STRING(value)->chars);            // print raw string chars
    } else if (IS_NONE(value)) {
        printf("none");                                   // print none literal
    } else if (IS_BOOL(value)) {
        printf("%s", AS_BOOL(value) ? "true" : "false");  // print bool literal
    } else if (IS_TABLE(value)) {
        print_table_recursive(AS_TABLE(value), 0);        // recursively print table structure
    } else if (IS_FUNCTION(value)) {
        printf("function");                               // functions are values, do not invoke
    } else if (IS_FUTURE(value)) {
        printf("future");                                 // futures are values, do not drive scheduler
    }
}

// shared concat for the asm kernel
Value vm_concat_values(Value left, Value right) {
    char lbuf[64]; char rbuf[64];
    const char* ls; int ll; const char* rs; int rl;
    if (IS_STRING(left)) { ls = AS_STRING(left)->chars; ll = AS_STRING(left)->length; }
    else if (IS_NUMBER(left)) {
        double n = AS_NUMBER(left);
        if (fabs(n) >= 1e6 || fabs(n - (long long)n) < 1e-9) ll = snprintf(lbuf, sizeof lbuf, "%.0f", n);
        else ll = snprintf(lbuf, sizeof lbuf, "%.15g", n);
        ls = lbuf;
    } else if (IS_NONE(left)) { ls = "none"; ll = 4; }
    else if (IS_BOOL(left)) { ls = AS_BOOL(left) ? "true" : "false"; ll = AS_BOOL(left) ? 4 : 5; }
    else { ls = ""; ll = 0; }
    if (IS_STRING(right)) { rs = AS_STRING(right)->chars; rl = AS_STRING(right)->length; }
    else if (IS_NUMBER(right)) {
        double n = AS_NUMBER(right);
        if (fabs(n) >= 1e6 || fabs(n - (long long)n) < 1e-9) rl = snprintf(rbuf, sizeof rbuf, "%.0f", n);
        else rl = snprintf(rbuf, sizeof rbuf, "%.15g", n);
        rs = rbuf;
    } else if (IS_NONE(right)) { rs = "none"; rl = 4; }
    else if (IS_BOOL(right)) { rs = AS_BOOL(right) ? "true" : "false"; rl = AS_BOOL(right) ? 4 : 5; }
    else { rs = ""; rl = 0; }
    int total = ll + rl;                              // combined length
    StringObject* out = (StringObject*)malloc(sizeof(StringObject) + total + 1);
    if (!out) return MAKE_NONE();                     // oom: none
    out->header.ref_count = 1;                        // fresh object
    out->header.type      = VAL_STRING;               // mark type
    out->length           = total;                    // length
    out->hash_computed    = false;                    // hash invalid
    out->hash             = 0;                        // clear hash
    memcpy(out->chars, ls, ll);                       // copy left part
    memcpy(out->chars + ll, rs, rl);                  // copy right part
    out->chars[total] = '\0';                         // terminate
    return MAKE_STRING(out);                          // tagged result
}