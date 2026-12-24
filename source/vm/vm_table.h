// source/vm/vm_table.h
// Table (hash + array part) object and operations for the Sinter VM
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef VM_TABLE_H
#define VM_TABLE_H

#include "vm_value.h"
#include "vm_string.h"

// table load factor for hash part resizing
#define TABLE_MAX_LOAD 0.75
#define TABLE_ARRAY_INIT 64

// helper macro for total table entry count
#define TABLE_TOTAL_COUNT(t) ((t)->array_count + (t)->hash_count)

// hash table entry with chaining for collisions
typedef struct TableEntry {
    Value key;               // string key (interned)
    uint32_t hash;           // precomputed hash for fast comparison and bucketing
    Value value;             // associated value
    struct TableEntry* next; // next entry in the chain
    bool fused;              // key string and this entry share one malloc block
} TableEntry;

// fast table with separate array part for integer keys (O(1) direct access)
typedef struct Table {
    RefCountedObject header; // reference counting header for memory management
    TableEntry** entries;    // hash buckets for string keys
    int capacity;            // hash table capacity
    int hash_count;          // number of entries in hash part
    Value* array_part;       // dense array for integer keys starting from 1
    int array_capacity;      // allocated size of array_part
    int array_count;         // number of valid entries in array part
    uint32_t generation;         // bumped on every structural mutation (insert/remove/rehash)
    struct VM* cycle_owner;      // vm tracking this table, or null on a worker thread
    struct Table* cycle_next;    // next table in the vm's all-tables list
} Table;

// state for "for value in table" iteration, walks array_part then hash buckets
typedef struct {
    Table* table;              // table being iterated
    int array_index;           // current position in array_part
    int bucket_index;           // current bucket in hash entries
    TableEntry* current_entry; // current node in bucket chain
    uint32_t start_generation; // table->generation captured at TABLE_ITER_INIT
} TableIterState;

// monomorphic inline cache
typedef struct {
    Table*        table;       // table seen on the last successful lookup
    StringObject* key;         // interned key seen on the last successful lookup
    uint32_t      generation;  // table->generation when entry was cached
    TableEntry*   entry;       // cached entry; valid only while all above match
} TableConstIC;

// creates a new table with the given initial hash capacity
Table* table_create(int capacity);

// frees a table and all its contents
void table_destroy(Table* table);

// sets a string-keyed value in the table, returns true on success
bool table_set(Table* table, Value key, Value value);

// gets a string-keyed value from the table, returns true if found
bool table_get(Table* table, Value key, Value* out_value);

// removes a string-keyed entry from the table
void table_remove(Table* table, Value key);

// returns the total number of entries in the table
int table_size(Table* table);

// returns an array of all string keys in the table
Value* table_keys(Table* table, int* out_count);

// deep structural comparison with cycle detection; used by the JIT base path
bool table_equal(Table* a, Table* b, int depth);

// sets a value by integer index (uses array part if possible)
bool table_set_int(Table* table, int index, Value value);

// get/set with a synthetic string key = prefix ++ tail
bool table_get_concat_key(Table* t, StringObject* prefix,
                          const char* tail, int tail_len, Value* out);
bool table_set_concat_key(Table* t, StringObject* prefix,
                          const char* tail, int tail_len, Value value);

#endif // VM_TABLE_H