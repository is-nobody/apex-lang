// source/vm/vm_value.h
// Nan-boxed value representation and refcounting helpers for the Sinter VM
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef VM_VALUE_H
#define VM_VALUE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

// forward declaration of the interpreter struct
struct VM;
typedef struct VM VM;

// nan boxing value representation
#define QNAN            ((uint64_t)0x7FF8000000000000ULL)

// type tags stored in bits 48-50 of the nan mantissa
#define TAG_NONE        ((uint64_t)0)
#define TAG_LIGHTUSERDATA ((uint64_t)1)
#define TAG_BOOL        ((uint64_t)2)
#define TAG_STRING      ((uint64_t)3)
#define TAG_TABLE       ((uint64_t)4)
#define TAG_FUNCTION    ((uint64_t)5)
#define TAG_NAN         ((uint64_t)6)
#define TAG_FUTURE      ((uint64_t)7)

// mask for extracting type tag (bits 48-50)
#define TAG_MASK        ((uint64_t)0x7)
#define TAG_SHIFT       ((uint64_t)48)

// helper macros for constructing tagged values
#define MAKE_QNAN(tag)       (QNAN | ((uint64_t)(tag) << TAG_SHIFT))
#define MAKE_STRING(p)       (MAKE_QNAN(TAG_STRING) | ((uint64_t)(uintptr_t)(p) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define MAKE_TABLE(p)        (MAKE_QNAN(TAG_TABLE)  | ((uint64_t)(uintptr_t)(p) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define MAKE_FUNCTION(idx)   (MAKE_QNAN(TAG_FUNCTION) | ((uint64_t)(idx) & ((uint64_t)0x00000000FFFFFFFFULL)))
#define MAKE_FUTURE(p)       (MAKE_QNAN(TAG_FUTURE)   | ((uint64_t)(uintptr_t)(p) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define MAKE_NONE()          (MAKE_QNAN(TAG_NONE))
#define MAKE_BOOL(b)         (MAKE_QNAN(TAG_BOOL) | ((b) ? ((uint64_t)1) : ((uint64_t)0)))
#define MAKE_LIGHTUSERDATA(p) (MAKE_QNAN(TAG_LIGHTUSERDATA) | \
                               ((uint64_t)(uintptr_t)(p) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define MAKE_NUMBER(n) ({ \
    double _n = (n); \
    uint64_t _u; \
    if (isnan(_n)) { \
        uint64_t _raw; \
        memcpy(&_raw, &_n, 8); \
        _u = MAKE_QNAN(TAG_NAN) | ((_raw >> 63) & 1); \
    } else { \
        memcpy(&_u, &_n, 8); \
    } \
    _u; \
})

// extraction macros
#define GET_TYPE(v)          (((v) & QNAN) == QNAN ? (ValueType_VM)(((v) >> TAG_SHIFT) & TAG_MASK) : VAL_NUMBER)
#define AS_NUMBER(v) (IS_NAN(v) ? \
    ({ uint64_t _bits = 0x7FF8000000000000ULL | (((uint64_t)(v) & 1) << 63); \
       double _d; memcpy(&_d, &_bits, 8); _d; }) \
    : ({ uint64_t _v = (v); double _d; memcpy(&_d, &_v, 8); _d; }))
#define AS_STRING(v)         ((StringObject*)(uintptr_t)((v) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define AS_TABLE(v)          ((Table*)(uintptr_t)((v) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define AS_FUNCTION(v)       ((int)((v) & ((uint64_t)0x00000000FFFFFFFFULL)))
#define AS_FUTURE(v)         ((FutureObject*)(uintptr_t)((v) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))
#define AS_BOOL(v)           (((v) & 1) != 0)
#define AS_LIGHTUSERDATA(v)  ((void*)(uintptr_t)((v) & ((uint64_t)0x0000FFFFFFFFFFFFULL)))

// type check macros
#define IS_NUMBER(v)         (((v) & QNAN) != QNAN)
#define IS_NAN(v)            (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_NAN))
#define IS_NONE(v)           ((v) == MAKE_QNAN(TAG_NONE))
#define IS_BOOL(v)           (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_BOOL))
#define IS_STRING(v)         (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_STRING))
#define IS_TABLE(v)          (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_TABLE))
#define IS_FUNCTION(v)       (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_FUNCTION))
#define IS_FUTURE(v)         (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_FUTURE))
#define IS_LIGHTUSERDATA(v)  (((v) & (QNAN | (TAG_MASK << TAG_SHIFT))) == MAKE_QNAN(TAG_LIGHTUSERDATA))

// true when v holds a plain IEEE 754 double (not a nan-box tag)
#define IS_PLAIN(v) (((v) & QNAN) != QNAN)

// value is a single 64-bit integer using nan boxing
typedef uint64_t Value;

// value type enum
typedef enum {
    VAL_NUMBER,          // double-precision floating point (unboxed)
    VAL_STRING,          // interned string object (pointer tagged in NaN)
    VAL_NONE,            // null/nil value (tagged NaN)
    VAL_BOOL,            // boolean true or false (tagged NaN)
    VAL_TABLE,           // table/array (pointer tagged in NaN)
    VAL_FUNCTION,        // compiled function reference (tagged NaN)
    VAL_FUTURE,          // resolved future object (pointer tagged in NaN)
} ValueType_VM;

// reference counting header for garbage-collected objects
typedef struct {
    int ref_count;       // number of references to this object
    ValueType_VM type;   // discriminator for the object type
} RefCountedObject;

// increments the reference count of a value (only for heap-allocated types)
void value_incref(Value v);

// decrements the reference count of a value (only for heap-allocated types)
void value_decref(Value v);

// returns a human-readable type name for a value
const char* vm_value_type_name(Value value);

// converts a value into its c-string representation
const char* vm_value_to_cstr(Value v, char* buf, int buf_size);

// concatenates two values into a fresh string object (shared with the asm kernel)
Value vm_concat_values(Value left, Value right);

// prints a value to stdout
void vm_print_value(Value value);

#endif // VM_VALUE_H