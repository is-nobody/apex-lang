// source/vm/vm_string.h
// String objects and the intern table for the Sinter VM
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef VM_STRING_H
#define VM_STRING_H

#include "vm_value.h"

// string intern table configuration
#define INTERN_INITIAL_SIZE 4096
#define INTERN_MAX_LOAD 0.75

// string object with interned storage, hash cache, and flexible array for data
typedef struct StringObject {
    RefCountedObject header; // reference counting header for memory management
    uint32_t hash;           // cached hash for faster comparisons
    bool hash_computed;      // whether the hash has been calculated
    int length;              // string length in characters
    char chars[];            // flexible array member for the actual string data
} StringObject;

// string interning table for deduplication and fast equality
typedef struct {
    StringObject** buckets;  // hash buckets for interned strings
    int capacity;            // total number of buckets
    int count;               // number of interned strings stored
} StringInternTable;

// creates a new string object (not interned, caller owns the reference)
StringObject* string_create(const char* chars, int length);

// interns a string, returns a canonical stringobject pointer
StringObject* string_intern(StringInternTable* it, const char* chars, int length);

// initializes the string intern table; returns false on allocation failure
bool string_intern_table_init(StringInternTable* it);

// frees the string intern table
void string_intern_table_free(StringInternTable* it);

#endif // VM_STRING_H