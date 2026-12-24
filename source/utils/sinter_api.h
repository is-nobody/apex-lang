// source/utils/sinter_api.h
// Implementation of C API for embedding Sinter in host applications
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_API_H
#define SINTER_API_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// opaque state handle, one per embedding context
// each state owns an independent sinter vm with its own globals,
// string intern table, and value stack
typedef struct SinterState SinterState;

// type tags returned by sinter_type and sinter_type_name
typedef enum {
    SINTER_TNONE          = 0,  // none, the absence of a value
    SINTER_TBOOLEAN       = 1,  // true or false
    SINTER_TNUMBER        = 2,  // double-precision number
    SINTER_TSTRING        = 3,  // string
    SINTER_TTABLE         = 4,  // table
    SINTER_TFUNCTION      = 5,  // sinter function reference as a value
    SINTER_TLIGHTUSERDATA = 6,  // light userdata (opaque c pointer)
    SINTER_TFUTURE        = 7,  // pending or resolved future
} SinterType;

// signature for c functions registered with sinter_register_function
// arguments are already pushed onto the state's stack when the function
// is called, and the function should push its return value (if any) and
// return the count of results (0 or 1)
typedef int (*SinterCFunction)(SinterState* S);

// creates a new sinter state with a fresh vm, returns null on failure
SinterState* sinter_open(void);

// destroys a sinter state and releases all associated resources
void sinter_close(SinterState* S);

// raises an error, formatted printf-style, and longjmps back to the
// nearest protected context if one is active
int sinter_raise(SinterState* S, const char* fmt, ...);

// returns the last error message, or an empty string if none
const char* sinter_last_error(SinterState* S);

// returns the number of elements currently on the stack
int  sinter_get_top(SinterState* S);

// sets the stack top to the given index, growing or shrinking as needed
void sinter_set_top(SinterState* S, int index);

// pops n elements off the top of the stack
void sinter_pop(SinterState* S, int n);

// ensures the stack has room for at least extra more elements
int  sinter_check_stack(SinterState* S, int extra);

// pushes a copy of the value at the given stack index
void sinter_push_value(SinterState* S, int index);

// removes the element at the given index, shifting down elements above it
void sinter_remove(SinterState* S, int index);

// moves the top element to the given index, shifting up elements above it
void sinter_insert(SinterState* S, int index);

// pops the top element and sets it at the given index without shifting
void sinter_replace(SinterState* S, int index);

// pushes none onto the stack
void sinter_push_none(SinterState* S);

// pushes a boolean (any non-zero value becomes true)
void sinter_push_boolean(SinterState* S, int b);

// pushes an integer as a number value
void sinter_push_integer(SinterState* S, long long n);

// pushes a floating-point number
void sinter_push_number(SinterState* S, double n);

// pushes a null-terminated string as an owned, non-interned value
void sinter_push_string(SinterState* S, const char* s);

// pushes a string of a given length, may contain embedded zeros
void sinter_push_lstring(SinterState* S, const char* s, size_t len);

// pushes a light userdata value wrapping an opaque c pointer
void sinter_push_light_userdata(SinterState* S, void* p);

// creates a new empty table and pushes it onto the stack
void sinter_new_table(SinterState* S);

// creates a new empty table with pre-sized array and hash parts
void sinter_new_table_sized(SinterState* S, int narr, int nrec);

// returns the type tag of the value at the given index
SinterType    sinter_type(SinterState* S, int index);

// returns the type name of the value at the given index as a c string
const char* sinter_type_name(SinterState* S, int index);

// type predicates, return 1 if the value at the given index matches
int sinter_is_none(SinterState* S, int index);
int sinter_is_boolean(SinterState* S, int index);
int sinter_is_number(SinterState* S, int index);
int sinter_is_string(SinterState* S, int index);
int sinter_is_table(SinterState* S, int index);
int sinter_is_function(SinterState* S, int index);
int sinter_is_light_userdata(SinterState* S, int index);
int sinter_is_future(SinterState* S, int index);

// converts the value at the given index to a c boolean
int         sinter_to_boolean(SinterState* S, int index);

// converts the value at the given index to a c integer
long long   sinter_to_integer(SinterState* S, int index);

// converts the value at the given index to a c double
double      sinter_to_number(SinterState* S, int index);

// converts the value at the given index to a c string, or null on failure
const char* sinter_to_string(SinterState* S, int index);

// converts to a c string and returns its length via the len out-parameter
const char* sinter_to_lstring(SinterState* S, int index, size_t* len);

// returns the light userdata pointer, or null if not a userdata
void*       sinter_to_light_userdata(SinterState* S, int index);

// returns a generic opaque pointer for identity comparison, or null
const void* sinter_to_pointer(SinterState* S, int index);

// checks that argument narg is a number and returns it as an integer
long long   sinter_check_integer(SinterState* S, int narg);

// checks that argument narg is a number and returns it as a double
double      sinter_check_number(SinterState* S, int narg);

// checks that argument narg is a string and returns it as a c string
const char* sinter_check_string(SinterState* S, int narg);

// checks that argument narg is a string and returns its length via len
const char* sinter_check_lstring(SinterState* S, int narg, size_t* len);

// checks that argument narg is a light userdata and returns its pointer
void*       sinter_check_light_userdata(SinterState* S, int narg);

// checks that argument narg has the given type, raising an error if not
void        sinter_check_type(SinterState* S, int narg, SinterType type);

// pops a key and pushes the resulting value (none on miss)
void sinter_get_table(SinterState* S, int index);

// pushes the value stored under the given string key (none on miss)
void sinter_get_field(SinterState* S, int index, const char* k);

// pushes the value stored under the given numeric key (none on miss)
void sinter_get_index(SinterState* S, int index, long long n);

// raw variants kept for api parity with lua, same semantics as above today
void sinter_raw_get(SinterState* S, int index);
void sinter_raw_get_i(SinterState* S, int index, long long n);
void sinter_raw_get_field(SinterState* S, int index, const char* k);

// pops value and key, assigns tbl[key] = value
void sinter_set_table(SinterState* S, int index);

// pops value, assigns tbl[k] = value
void sinter_set_field(SinterState* S, int index, const char* k);

// pops value, assigns tbl[n] = value
void sinter_set_index(SinterState* S, int index, long long n);

// raw variants kept for api parity with lua, same semantics as above today
void sinter_raw_set(SinterState* S, int index);
void sinter_raw_set_i(SinterState* S, int index, long long n);
void sinter_raw_set_field(SinterState* S, int index, const char* k);

// returns the number of entries in the table, 0 if not a table
long long sinter_table_size(SinterState* S, int index);

// pushes the value of a global, returns 1 if found and 0 otherwise
int  sinter_get_global(SinterState* S, const char* name);

// pops a value and stores it in the named global, silently ignored
// if the global does not exist in the currently active chunk
void sinter_set_global(SinterState* S, const char* name);

// compiles and runs sinter source, returns 0 on success and non-zero on error
// chunkname is used for error messages and import resolution
int sinter_run_string(SinterState* S, const char* code, const char* chunkname);

// reads the file at the given path and runs it as sinter source
int sinter_run_file(SinterState* S, const char* path);

// registers a c function under the given name, sinter code can call it
// by that name like any other function, registrations are per-state
void sinter_register_function(SinterState* S, const char* name, SinterCFunction f);

// returns 1 if the state has a pending error (set by a failed push, a
// raised error, or a failed run), 0 otherwise
int sinter_had_error(SinterState* S);

// clears the pending error flag and message. the host calls this after
// inspecting sinter_last_error, before attempting further operations
void sinter_clear_error(SinterState* S);

// returns 1 if the most recent run requested an exit via os.exit, 0 otherwise.
// checked after sinter_run_string returns without error; the return value of
// sinter_run_string is unaffected by an exit request (it is not an error)
int sinter_exit_requested(SinterState* S);

// returns the exit code passed to os.exit, or 0 if no exit was requested.
// only meaningful when sinter_exit_requested returns 1
int sinter_exit_code(SinterState* S);

// clears the pending exit request and code, allowing further runs to start
// clean. sinter_run_string also clears them at entry, so this is only needed
// when a host wants to inspect and reset in one step
void sinter_clear_exit(SinterState* S);

// returns the underlying vm pointer, provided for advanced use only
struct VM* sinter_get_vm(SinterState* S);

#ifdef __cplusplus
}
#endif

#endif // SINTER_API_H