// source/vm/vm_table.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#include "array_arena.h"
#include "table_arena.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// dynamic string builder for efficient concatenation
typedef struct {
    char* buffer;  // dynamically allocated char buffer
    int length;    // current string length
    int capacity;  // total buffer capacity
} StringBuilder;

// recursion-stack cap for table_equal
#define TABLE_EQ_MAX_STACK 128

// recursion-stack cap for table_to_string_builder
#define TABLE_TO_STRING_MAX_DEPTH 128

// one pair of tables currently being compared
typedef struct { Table* a; Table* b; } TablePair;

// forward declaration: table_to_string recurses through table_to_string_builder
static void table_to_string_builder(Table* table, StringBuilder* sb, int indent_level);

// init string builder with given capacity, min 16 bytes
static void sb_init(StringBuilder* sb, int initial_capacity) {
    sb->capacity = initial_capacity > 16 ? initial_capacity : 16;  // ensure minimum capacity
    sb->buffer = (char*)malloc(sb->capacity);    // allocate buffer
    sb->length = 0;                              // start empty
    sb->buffer[0] = '\0';                        // null terminate
}

// append len chars from str to string builder, growing if needed
static void sb_append(StringBuilder* sb, const char* str, int len) {
    if (sb->length + len + 1 > sb->capacity) {      // need more space
        sb->capacity = (sb->length + len + 1) * 2;  // double capacity to fit new data
        sb->buffer = (char*)realloc(sb->buffer, sb->capacity);  // resize buffer
    }
    memcpy(sb->buffer + sb->length, str, len);      // copy new chars after existing data
    sb->length += len;                              // update length
    sb->buffer[sb->length] = '\0';                  // null terminate
}

// free string builder internal buffer
static void sb_free(StringBuilder* sb) {
    free(sb->buffer);                              // release buffer memory
}

// compute hash for a value used as table key
static uint32_t hash_value_key(Value key) {
    if (IS_STRING(key)) {
        StringObject* str = AS_STRING(key);                   // unwrap string pointer
        if (!str->hash_computed) {                            // compute hash lazily
            uint32_t h = 5381;                                // djb2 initial seed
            for (int i = 0; i < str->length; i++) {
                h = ((h << 5) + h) + (uint8_t)str->chars[i];  // hash * 33 + char
            }
            str->hash = h;                                    // store computed hash
            str->hash_computed = true;                        // mark as computed
        }
        return str->hash;                                     // return string hash
    } else if (IS_NUMBER(key)) {
        double num = AS_NUMBER(key);                          // unwrap number
        if (num == 0.0) num = 0.0;                            // normalize negative zero to positive zero
        union { double d; uint64_t u; } u;
        u.d = num;                                            // reinterpret double bits as uint64
        uint32_t hash = 2166136261u;                          // fnv offset basis
        hash ^= (uint32_t)(u.u & 0xFFFFFFFF);                 // xor low 32 bits
        hash *= 16777619u;                                    // fnv prime
        hash ^= (uint32_t)(u.u >> 32);                        // xor high 32 bits
        hash *= 16777619u;                                    // fnv prime
        return hash;                                          // return number hash
    }
    return 0;                                                 // fallback for unhashable types
}

// a raw double NaN that escaped MAKE_NUMBER canonicalization: QNAN bits are
// set, the tag field is empty, and it is not the canonical none value; the
// jit strict tier can produce such bits in frame slots (raw divsd results)
#define RAW_NAN_KEY(v) ((((v) & QNAN) == QNAN) &&               \
                        ((v) != MAKE_QNAN(TAG_NONE)) &&         \
                        (((v) >> TAG_SHIFT) & TAG_MASK) == TAG_NONE)

// compare two values for key equality
bool key_equal(Value a, Value b) {
    if (IS_NAN(a) && IS_NAN(b)) return false;                  // nan never equals nan for keys
    if (IS_NAN(a) || IS_NAN(b)) return false;                  // one is nan, not equal
    // raw uncanonicalized NaN doubles (QNAN bits set, empty tag field, not
    // none): the jit strict tier keeps division results as raw divsd doubles
    // and table keys can carry those bits; they must never match as keys,
    // exactly like canonical TAG_NAN values, or NaN-keyed tables compare equal
    if (RAW_NAN_KEY(a) || RAW_NAN_KEY(b)) return false;        // raw nan key: never equal
    if (IS_STRING(a) && IS_STRING(b)) {
        StringObject* sa = AS_STRING(a);                       // unwrap first string
        StringObject* sb = AS_STRING(b);                       // unwrap second string
        if (sa == sb) return true;                             // same pointer, definitely equal
        if (sa->length != sb->length) return false;            // different lengths, not equal
        return memcmp(sa->chars, sb->chars, sa->length) == 0;  // compare content byte by byte
    }
    if (IS_NUMBER(a) && IS_NUMBER(b)) {
        return AS_NUMBER(a) == AS_NUMBER(b);                   // compare numeric values
    }
    if (a == b) return true;                                   // bitwise identical tagged values
    return false;                                              // different types or values
}

// convert a table to a heap-allocated string representation
char* table_to_string(Table* table) {
    StringBuilder sb;
    sb_init(&sb, 4096);                          // init builder with 4k buffer
    table_to_string_builder(table, &sb, 0);      // recursively build string with indent 0
    char* result = strdup(sb.buffer);            // copy to heap-allocated string
    sb_free(&sb);                                // free builder buffer
    return result;                               // return caller-owned string
}

static void table_to_string_builder(Table* table, StringBuilder* sb, int indent_level) {
    if (indent_level >= TABLE_TO_STRING_MAX_DEPTH) {   // guard: runtime-built tables can nest
        sb_append(sb, "...", 3);                       // arbitrarily deep; truncate instead of
        return;                                        // overflowing the C stack
    }
    for (int i = 0; i < indent_level; i++) sb_append(sb, "    ", 4);
    sb_append(sb, "[\n", 2);
    
    int key_count;
    Value* keys = table_keys(table, &key_count);
    if (key_count == 0) {
        for (int i = 0; i < indent_level + 1; i++) sb_append(sb, "    ", 4);
        sb_append(sb, "]", 1);
        return;
    }

    for (int i = 0; i < key_count; i++) {
        Value key = keys[i];
        Value val;
        if (table_get(table, key, &val)) {
            for (int j = 0; j < indent_level + 1; j++) sb_append(sb, "    ", 4);
            
            if (IS_STRING(key)) {
                sb_append(sb, "\"", 1);
                sb_append(sb, AS_STRING(key)->chars, AS_STRING(key)->length);
                sb_append(sb, "\"", 1);
            } else if (IS_NUMBER(key)) {
                char num_buf[64];
                snprintf(num_buf, sizeof(num_buf), "%g", AS_NUMBER(key));
                sb_append(sb, num_buf, strlen(num_buf));
            }
            
            sb_append(sb, " = ", 3);
            
            char num_buf[64];
            if (IS_NUMBER(val)) {
                double num = AS_NUMBER(val);
                if (fabs(num) >= 1e6 || fabs(num - (long long)num) < 1e-9)
                    snprintf(num_buf, sizeof(num_buf), "%.0f", num);
                else
                    snprintf(num_buf, sizeof(num_buf), "%.15g", num);
                sb_append(sb, num_buf, strlen(num_buf));
            } else if (IS_STRING(val)) {
                sb_append(sb, "\"", 1);
                sb_append(sb, AS_STRING(val)->chars, AS_STRING(val)->length);
                sb_append(sb, "\"", 1);
            } else if (IS_BOOL(val)) {
                sb_append(sb, AS_BOOL(val) ? "true" : "false", AS_BOOL(val) ? 4 : 5);
            } else if (IS_TABLE(val)) {
                table_to_string_builder(AS_TABLE(val), sb, indent_level + 1);
            } else if (IS_NONE(val)) {
                sb_append(sb, "none", 4);
            } else {
                sb_append(sb, "unknown", 7);
            }

            if (i < key_count - 1) sb_append(sb, ",", 1);
            sb_append(sb, "\n", 1);
            value_decref(val);
        }
        value_decref(key);
    }
    free(keys);

    for (int i = 0; i < indent_level; i++) sb_append(sb, "    ", 4);
    sb_append(sb, "]", 1);
}

// creates a new hash table with separate array part for integer keys
Table* table_create(int capacity) {
    Table* table = sinter_table_alloc();             // 64B header from the slab arena
    {   // SINTER_TABLE_TRACE=1: log header addresses for layout analysis
        static int tbl_trace_state = -1;            // -1 = not yet resolved
        if (tbl_trace_state < 0) {
            const char* e = getenv("SINTER_TABLE_TRACE");
            tbl_trace_state = (e && e[0] == '1' && e[1] == '\0') ? 1 : 0;
        }
        if (tbl_trace_state) fprintf(stderr, "T %p\n", (void*)table);
    }
    table->header.ref_count = 1;                    // fresh object starts with refcount 1
    table->header.type = VAL_TABLE;                 // mark type as table
    // normalize to a power of two >= 8: the bucket index becomes a cheap mask
    // instead of an integer division on every lookup
    int cap = 8;
    while (cap < capacity) cap <<= 1;
    table->capacity = cap;                         // power-of-two bucket count
    table->hash_count = 0;                          // no hash entries yet
    table->entries = NULL;                          // allocate zeroed bucket array
    table->array_capacity = 0;                      // array part not yet allocated (lazy)
    table->array_part = NULL;                       // no array part yet
    table->array_count = 0;                         // no array elements yet
    table->generation = 0;                          // no mutations yet
    VM* vm = tls_cycle_vm;                          // thread's active vm, if any
    if (vm) {                                       // main thread: track for the teardown sweep
        table->cycle_owner = vm;                    // remember the tracking vm
        SINTER_MUTEX_LOCK(&vm->cycle_lock);           // protect list mutation
        table->cycle_next = vm->cycle_head;         // link at head
        vm->cycle_head = table;                     // publish new head
        SINTER_MUTEX_UNLOCK(&vm->cycle_lock);         // release list lock
    } else {                                        // worker thread: never tracked
        table->cycle_owner = NULL;                  // no owner
        table->cycle_next = NULL;                   // no next
    }
    return table;                                   // return new table
}

// destroys a table and all its entries
void table_destroy(Table* table) {
    if (!table) return;                          // guard against null

    // unlink from the cycle detector's all-tables list
    if (table->cycle_owner) {                    // null on worker-thread tables
        VM* vm = table->cycle_owner;             // owner captured at create time
        SINTER_MUTEX_LOCK(&vm->cycle_lock);        // protect list mutation
        Table** pp = &vm->cycle_head;            // walk from list head
        while (*pp) {
            if (*pp == table) {                  // found this table's entry
                *pp = table->cycle_next;         // splice it out
                break;                           // done
            }
            pp = &(*pp)->cycle_next;             // advance to next node
        }
        SINTER_MUTEX_UNLOCK(&vm->cycle_lock);      // release list lock
    }

    if (table->entries) {
        for (int i = 0; i < table->capacity; i++) {
            TableEntry* entry = table->entries[i];   // get head of bucket chain
            while (entry) {
                TableEntry* next = entry->next;      // save next pointer before freeing
                Value val = entry->value;            // snapshot value: a fused block dies
                bool fused = entry->fused;           // with its key, so read fields first
                value_decref(entry->key);            // release key (fused blocks free here)
                value_decref(val);                   // release value
                if (!fused) free(entry);             // free entry struct unless fused
                entry = next;                        // advance to next entry
            }
        }
        free(table->entries);                        // free bucket array
    }
    if (table->array_part) {
        for (int i = 0; i < table->array_count; i++) {
            value_decref(table->array_part[i]);  // release each array element
        }
        sinter_array_free(table->array_part, table->array_capacity);  // free array part
    }
    sinter_table_free(table);                       // return header to its arena
}

// frees every table still on the vm's tracked list
void cycle_sweep(VM* vm) {
    SINTER_MUTEX_LOCK(&vm->cycle_lock);             // detach the list under lock
    Table* list = vm->cycle_head;                 // snapshot head
    vm->cycle_head = NULL;                        // publish empty list
    SINTER_MUTEX_UNLOCK(&vm->cycle_lock);           // release list lock

    if (!list) return;                            // nothing to collect

    // inflate refcounts so freeing a table cannot cascade into another
    for (Table* t = list; t; t = t->cycle_next) { // first pass
        t->header.ref_count = 0x7FFFFFFF;         // overflow-safe "still alive" sentinel
        t->cycle_owner = NULL;                    // suppress nested unlink attempts
    }

    Table* t = list;                              // second pass: free each table
    while (t) {
        Table* next = t->cycle_next;              // save next before freeing t

        if (t->entries) {                         // free hash part
            for (int i = 0; i < t->capacity; i++) {
                TableEntry* e = t->entries[i];
                while (e) {
                    TableEntry* en = e->next;
                    Value ev = e->value;                         // snapshot before the key can free a fused block
                    bool efused = e->fused;                      // same: entry may die with its key
                    if (!IS_TABLE(e->key)   && (e->key   & QNAN) == QNAN) value_decref(e->key);
                    if (!IS_TABLE(ev)       && (ev       & QNAN) == QNAN) value_decref(ev);
                    if (!efused) free(e);  // fused blocks die with their key
                    e = en;
                }
            }
            free(t->entries);
        }
        if (t->array_part) {                      // free array part
            for (int i = 0; i < t->array_count; i++) {
                Value v = t->array_part[i];
                if (!IS_TABLE(v) && (v & QNAN) == QNAN) value_decref(v);
            }
            sinter_array_free(t->array_part, t->array_capacity);
        }
        sinter_table_free(t);                       // return header to its arena
        t = next;                                 // advance
    }
}

// grows the array part to fit needed_index; doubling until large enough (shared with the c loop fast paths)
void array_part_grow(Table* table, int needed_index) {
    if (table->array_part == NULL) {                 // array part not yet allocated
        table->array_capacity = TABLE_ARRAY_INIT;    // start with default size
        while (table->array_capacity <= needed_index) {
            table->array_capacity *= 2;              // double until index fits
        }
        table->array_part = sinter_array_alloc(table->array_capacity); // allocate array (hugepage arena)
        for (int i = 0; i < table->array_capacity; i++) {
            table->array_part[i] = MAKE_NONE();       // fill with none (empty slot marker)
        }
        return;                                       // done, array was just created
    }
    int new_capacity = table->array_capacity;         // start from current capacity
    while (new_capacity <= needed_index) {
        new_capacity *= 2;                            // double until index fits
    }
    Value* new_array = sinter_array_alloc(new_capacity);  // allocate new larger array
    for (int i = 0; i < table->array_count; i++) {
        new_array[i] = table->array_part[i];          // copy existing elements
    }
    for (int i = table->array_count; i < new_capacity; i++) {
        new_array[i] = MAKE_NONE();                   // fill remaining slots with none
    }
    sinter_array_free(table->array_part, table->array_capacity);  // free old array
    table->array_part = new_array;                    // point to new array
    table->array_capacity = new_capacity;             // update capacity
}

// set value at integer index in array part, growing if needed
bool table_set_int(Table* table, int index, Value value) {
    if (index < 0) return false;                 // negative indices not allowed
    if (table->array_part == NULL || index >= table->array_capacity) {
        array_part_grow(table, index);           // grow array to fit index
    }
    value_decref(table->array_part[index]);      // release old value at slot
    table->array_part[index] = value;            // store new value
    value_incref(table->array_part[index]);      // bump refcount for stored value
    if (index >= table->array_count) {
        table->array_count = index + 1;          // update array count if extending
    }
    return true;                                 // success
}

// concatenated-key lookup: key = prefix ++ tail
bool table_get_concat_key(Table* t, StringObject* prefix,
                          const char* tail, int tail_len, Value* out) {
    if (!t || !t->entries || !prefix) return false;              // guard: no hash part yet = miss
    int total = prefix->length + tail_len;                       // combined key length
    uint32_t h = prefix->hash_computed ? prefix->hash : 5381;    // resume from cached prefix hash
    if (!prefix->hash_computed) {                                // prefix hash not yet computed
        for (int i = 0; i < prefix->length; i++)
            h = ((h << 5) + h) + (uint8_t)prefix->chars[i];      // djb2 over prefix bytes
    }
    for (int i = 0; i < tail_len; i++)
        h = ((h << 5) + h) + (uint8_t)tail[i];                   // continue djb2 over tail bytes
    uint32_t idx = h & (uint32_t)(t->capacity - 1);                // bucket index (pow2 mask)
    TableEntry* e = t->entries[idx];                             // head of the bucket chain
    while (e) {
        if (e->hash == h) {                                      // hash matches: verify content
            StringObject* k = AS_STRING(e->key);                 // unwrap stored key string
            if (k->length == total &&                            // same total length
                memcmp(k->chars, prefix->chars, prefix->length) == 0 &&  // prefix bytes match
                memcmp(k->chars + prefix->length, tail, tail_len) == 0) { // tail bytes match
                if (out) {
                    *out = e->value;                             // return the value
                    if ((e->value & QNAN) == QNAN) value_incref(e->value);  // bump refcount
                }
                return true;                                     // hit
            }
        }
        e = e->next;                                             // advance chain
    }
    return false;                                                // miss
}

// concatenated-key set: hash once, scan once, allocate only on insert
bool table_set_concat_key(Table* t, StringObject* prefix,
                          const char* tail, int tail_len, Value value) {
    if (!t || !prefix) return false;                             // guard null args
    if (t->entries == NULL)                                      // lazy-allocate bucket array
        t->entries = (TableEntry**)calloc(t->capacity, sizeof(TableEntry*));

    if ((double)(t->hash_count + 1) / t->capacity > TABLE_MAX_LOAD) {  // load factor exceeded?
        int old_capacity = t->capacity;                          // save old capacity
        TableEntry** old_entries = t->entries;                   // save old bucket array
        t->capacity = old_capacity * 2;                          // double capacity
        t->entries = (TableEntry**)calloc(t->capacity, sizeof(TableEntry*));  // new zeroed buckets
        if (!t->entries) { t->entries = old_entries; t->capacity = old_capacity; return false; }  // rollback on OOM
        t->hash_count = 0;                                       // recount during rehash
        for (int i = 0; i < old_capacity; i++) {
            TableEntry* entry = old_entries[i];                  // walk old bucket
            while (entry) {
                TableEntry* next = entry->next;                  // save next before relink
                uint32_t ix = entry->hash & (uint32_t)(t->capacity - 1);  // new bucket index (pow2 mask)
                entry->next = t->entries[ix];                    // prepend to new bucket
                t->entries[ix] = entry;                          // update bucket head
                t->hash_count++;                                 // one entry migrated
                entry = next;                                    // advance old chain
            }
        }
        free(old_entries);                                       // release old bucket array
        t->generation++;                                         // structural change: invalidate iterators
    }

    int total = prefix->length + tail_len;                       // combined key length
    uint32_t h = prefix->hash_computed ? prefix->hash : 5381;    // resume from cached prefix hash
    if (!prefix->hash_computed) {                                // prefix hash not yet computed
        for (int i = 0; i < prefix->length; i++)
            h = ((h << 5) + h) + (uint8_t)prefix->chars[i];      // djb2 over prefix bytes
    }
    for (int i = 0; i < tail_len; i++)
        h = ((h << 5) + h) + (uint8_t)tail[i];                   // continue djb2 over tail bytes

    uint32_t idx = h & (uint32_t)(t->capacity - 1);                // bucket index (pow2 mask)
    TableEntry* e = t->entries[idx];                             // head of the bucket chain
    while (e) {
        if (e->hash == h) {                                      // hash matches: verify content
            StringObject* k = AS_STRING(e->key);                 // unwrap stored key string
            if (k->length == total &&                            // same total length
                memcmp(k->chars, prefix->chars, prefix->length) == 0 &&  // prefix bytes match
                memcmp(k->chars + prefix->length, tail, tail_len) == 0) { // tail bytes match
                value_decref(e->value);                          // release old value
                e->value = value;                                // store new value
                if ((value & QNAN) == QNAN) value_incref(value);  // bump refcount for new value
                return true;                                     // updated existing entry
            }
        }
        e = e->next;                                             // advance chain
    }

    // fused allocation: the key string and the entry share one malloc block,
    // halving the allocator round trips on insert-heavy workloads; the block
    // is released by the key string's refcount (entry->fused marks the layout)
    size_t key_size = sizeof(StringObject) + (size_t)total + 1;   // header + chars + nul
    size_t padded   = (key_size + 7u) & ~(size_t)7u;              // keep the entry 8-aligned
    unsigned char* block = (unsigned char*)malloc(padded + sizeof(TableEntry));
    if (!block) return false;                                     // allocation failed
    StringObject* nk = (StringObject*)block;                     // key lives at the block start
    TableEntry* ne = (TableEntry*)(block + padded);              // entry trails the key
    nk->header.ref_count = 1;                                    // fresh object refcount
    nk->header.type      = VAL_STRING;                            // mark as string
    nk->length           = total;                                // store length
    nk->hash             = h;                                    // cache the computed hash
    nk->hash_computed    = true;                                 // mark hash as valid
    memcpy(nk->chars, prefix->chars, prefix->length);            // copy prefix bytes
    memcpy(nk->chars + prefix->length, tail, tail_len);          // copy tail bytes
    nk->chars[total] = '\0';                                     // null terminate

    ne->key   = MAKE_STRING(nk);                                 // box key pointer
    ne->hash  = h;                                               // store hash for fast compare
    ne->value = value;                                           // store value
    ne->fused = true;                                            // key and entry share the block
    if ((value & QNAN) == QNAN) value_incref(value);             // bump refcount for stored value
    ne->next  = t->entries[idx];                                 // prepend to bucket chain
    t->entries[idx] = ne;                                        // publish as new head
    t->hash_count++;                                             // one more hash entry
    return true;                                                 // inserted
}

// sets a value in the table by key, with auto-resizing and duplicate detection
bool table_set(Table* table, Value key, Value value) {
    if (IS_NUMBER(key)) {                             // try array part for integer keys
        double num = AS_NUMBER(key);                  // unwrap number
        if (num >= 1 && num <= 2147483647.0 && (int)num == num) {  // positive integer
            int idx = (int)num - 1;                   // convert to 0-based index
            if (table->array_part == NULL) {
                if (idx < TABLE_ARRAY_INIT * 2) return table_set_int(table, idx, value);  // small index, use array
            } else if (idx < table->array_capacity) {
                return table_set_int(table, idx, value);  // fits in current array, use it
            } else {
                int gap = idx - table->array_count;       // gap between requested index and current end
                if (gap <= table->array_count * 2 && gap <= 1024) return table_set_int(table, idx, value);  // small gap, extend array
            }
        }
    }
    if (table->entries == NULL) {
        table->entries = (TableEntry**)calloc(table->capacity, sizeof(TableEntry*));
    }
    if ((double)(table->hash_count + 1) / table->capacity > TABLE_MAX_LOAD) {  // check load factor, resize if needed
        int old_capacity = table->capacity;           // save old capacity
        TableEntry** old_entries = table->entries;    // save old bucket array
        table->capacity = old_capacity * 2;           // double capacity
        table->entries = (TableEntry**)calloc(table->capacity, sizeof(TableEntry*));  // allocate new zeroed buckets
        table->hash_count = 0;                        // reset count, will recount during rehash
        for (int i = 0; i < old_capacity; i++) {
            TableEntry* entry = old_entries[i];       // get head of old bucket chain
            while (entry) {
                TableEntry* next = entry->next;       // save next before re-linking
                uint32_t idx = entry->hash & (uint32_t)(table->capacity - 1); // compute new bucket index (pow2 mask)
                entry->next = table->entries[idx];    // prepend to new bucket chain
                table->entries[idx] = entry;          // update new bucket head
                table->hash_count++;                  // increment count
                entry = next;                         // advance to next old entry
            }
        }
        free(old_entries);                            // free old bucket array
        table->generation++;                          // structural change: invalidate iterators
    }
    uint32_t hash = hash_value_key(key);              // compute hash for key
    uint32_t index = hash & (uint32_t)(table->capacity - 1);   // get bucket index (pow2 mask)
    TableEntry* entry = table->entries[index];        // start of bucket chain
    while (entry) {
        if (entry->hash == hash && key_equal(entry->key, key)) {  // found existing key
            value_decref(entry->value);               // release old value
            entry->value = value;                     // store new value
            value_incref(entry->value);               // bump refcount for new value
            return true;                              // updated existing entry
        }
        entry = entry->next;                          // advance to next in chain
    }
    entry = (TableEntry*)malloc(sizeof(TableEntry));  // allocate new entry
    entry->key = key;                                 // store key
    value_incref(entry->key);                         // bump refcount for stored key
    entry->hash = hash;                               // store hash for fast comparison
    entry->value = value;                             // store value
    entry->fused = false;                             // separate key allocation
    value_incref(entry->value);                       // bump refcount for stored value
    entry->next = table->entries[index];              // prepend to bucket chain
    table->entries[index] = entry;                    // update bucket head
    table->hash_count++;                              // increment hash entry count
    return true;                                      // inserted new entry
}

// retrieves a value from the table by key, returns true if found
bool table_get(Table* table, Value key, Value* out_value) {
    if (!table) return false;                      // guard against null
    if (IS_NUMBER(key)) {                          // try array part for integer keys
        double num = AS_NUMBER(key);               // unwrap number
        if (num >= 1 && num <= 2147483647.0 && (int)num == num) {  // positive integer
            int idx = (int)num - 1;                // convert to 0-based index
            if (table->array_part != NULL && idx < table->array_count) {  // within array bounds
                if (!IS_NONE(table->array_part[idx])) {                   // slot is occupied
                    if (out_value) {
                        *out_value = table->array_part[idx];              // copy value to output
                        value_incref(*out_value);  // bump refcount for caller
                    }
                    return true;                   // found in array part
                }
            }
        }
    }
    if (table->entries == NULL) return false;
    uint32_t hash = hash_value_key(key);           // compute hash for key
    uint32_t index = hash & (uint32_t)(table->capacity - 1);  // get bucket index (pow2 mask)
    TableEntry* entry = table->entries[index];     // start of bucket chain
    while (entry) {
        if (entry->hash == hash && key_equal(entry->key, key)) {  // found matching entry
            if (out_value) {
                *out_value = entry->value;         // copy value to output
                value_incref(*out_value);          // bump refcount for caller
            }
            return true;                           // found in hash part
        }
        entry = entry->next;                       // advance to next in chain
    }
    return false;                                  // key not found
}

// removes a key-value pair from the table
void table_remove(Table* table, Value key) {
    if (!table) return;                                  // guard against null
    if (IS_NUMBER(key)) {                                // try array part for integer keys
        double num = AS_NUMBER(key);                     // unwrap number
        if (num >= 1 && num == (int)num && table->array_part != NULL) {  // positive integer with existing array
            int idx = (int)num - 1;                      // convert to 0-based index
            if (idx < table->array_count) {              // within array bounds
                if (!IS_NONE(table->array_part[idx])) {  // slot is occupied
                    value_decref(table->array_part[idx]);                // release old value
                    table->array_part[idx] = MAKE_NONE();                // mark as empty
                    while (table->array_count > 0 &&                     // shrink array count if trailing empty slots
                        IS_NONE(table->array_part[table->array_count - 1])) {
                        table->array_count--;          // decrement count for trailing none slots
                    }
                    return;                            // removed from array part
                }
            }
        }
    }
    if (table->entries == NULL) return;
    uint32_t hash = hash_value_key(key);               // compute hash for key
    uint32_t index = hash & (uint32_t)(table->capacity - 1);  // get bucket index (pow2 mask)
    TableEntry* entry = table->entries[index];         // start of bucket chain
    TableEntry* prev = NULL;                           // previous entry for linked list removal
    while (entry) {
        if (entry->hash == hash && key_equal(entry->key, key)) {  // found matching entry
            if (prev) prev->next = entry->next;        // unlink from middle/end of chain
            else table->entries[index] = entry->next;  // unlink from head of chain
            Value val = entry->value;                  // snapshot: a fused block dies with its key
            bool fused = entry->fused;                 // same: read the flag before the free
            value_decref(entry->key);                  // release key (fused blocks free here)
            value_decref(val);                        // release value
            if (!fused) free(entry);                  // free entry struct unless fused
            table->hash_count--;                       // decrement hash entry count
            table->generation++;                       // invalidate active iterators
            return;                                    // done
        }
        prev = entry;                                  // advance prev
        entry = entry->next;                           // advance to next entry
    }
}

// returns the total number of entries in the table
int table_size(Table* table) {
    if (!table) return 0;                             // guard against null
    int count = table->hash_count;                    // start with hash entry count
    for (int i = 0; i < table->array_count; i++) {
        if (!IS_NONE(table->array_part[i])) count++;  // count occupied array slots
    }
    return count;                                     // return total entries
}

// returns an array of all keys in the table, caller must free and decref each key
Value* table_keys(Table* table, int* out_count) {
    if (!table || !out_count) return NULL;                // guard against null params
    int total = 0;                                        // count occupied array slots
    for (int i = 0; i < table->array_count; i++) {
        if (!IS_NONE(table->array_part[i])) total++;
    }
    total += table->hash_count;                           // add hash entry count
    if (total == 0) { *out_count = 0; return NULL; }      // empty table
    Value* keys = (Value*)malloc(sizeof(Value) * total);  // allocate keys array
    if (!keys) return NULL;                               // allocation failed
    int idx = 0;                                          // insertion index
    for (int i = 0; i < table->array_count; i++) {
        if (!IS_NONE(table->array_part[i])) {
            keys[idx] = MAKE_NUMBER(i + 1);               // store 1-based index as key (unboxed, no incref)
            idx++;
        }
    }
    if (table->entries) {
        for (int i = 0; i < table->capacity; i++) {
            TableEntry* entry = table->entries[i];            // iterate over hash buckets
            while (entry) {
                keys[idx] = entry->key;                       // copy key pointer
                value_incref(keys[idx]);                      // bump refcount for returned key
                idx++;
                entry = entry->next;                          // advance to next in chain
            }
        }
    }
    *out_count = idx;                                     // store total key count
    return keys;                                          // return caller-owned keys array
}

// recursively compares two tables for deep equality with cycle detection
static bool table_equal_values(Value va, Value vb, TablePair* stack, int depth);

static bool table_equal_rec(Table* a, Table* b, TablePair* stack, int depth) {
    if (a == b) return true;                           // same pointer, definitely equal
    if (!a || !b) return false;                        // one is null, not equal
    if (a->array_count != b->array_count) return false;  // positional extents differ
    if (table_size(a) != table_size(b)) return false;  // logical sizes differ

    for (int i = 0; i < depth; i++) {                  // if (a, b) is already on the
        if (stack[i].a == a && stack[i].b == b)        // comparison stack, we arrived here
            return true;                               // via a cycle without diverging
    }

    if (depth >= TABLE_EQ_MAX_STACK) return false;     // too deep: fail closed, never assume equal

    stack[depth].a = a;                                // push the current pair
    stack[depth].b = b;

    // walk a's own storage directly
    for (int i = 0; i < a->array_count; i++) {         // positional part
        Value va = a->array_part[i];
        if (IS_NONE(va)) continue;                     // hole: not an entry
        Value vb;
        if (!table_get(b, MAKE_NUMBER((double)(i + 1)), &vb))
            return false;                              // b misses the key
        if (!table_equal_values(va, vb, stack, depth)) {
            value_decref(vb);                          // b-side get increfs: release
            return false;
        }
        value_decref(vb);
    }
    if (a->entries != NULL) {                          // hash part
        for (uint32_t slot = 0; slot < (uint32_t)a->capacity; slot++) {
            for (TableEntry* e = a->entries[slot]; e != NULL; e = e->next) {
                Value vb;
                if (!table_get(b, e->key, &vb)) return false;   // b misses the key
                if (!table_equal_values(e->value, vb, stack, depth)) {
                    value_decref(vb);
                    return false;
                }
                value_decref(vb);
            }
        }
    }
    return true;                                       // every a entry matched in b
}

static bool table_equal_values(Value va, Value vb, TablePair* stack, int depth) {
    if (IS_NUMBER(va) && IS_NUMBER(vb)) {
        return AS_NUMBER(va) == AS_NUMBER(vb);         // numbers: numeric equality
    }
    if (IS_STRING(va) && IS_STRING(vb)) {
        return string_equal(AS_STRING(va), AS_STRING(vb));  // strings: content
    }
    if (IS_BOOL(va) && IS_BOOL(vb)) {
        return AS_BOOL(va) == AS_BOOL(vb);             // booleans: bit equality
    }
    if (IS_TABLE(va) && IS_TABLE(vb)) {
        return table_equal_rec(AS_TABLE(va), AS_TABLE(vb), stack, depth + 1);
    }
    if (IS_NONE(va) && IS_NONE(vb)) {
        return true;                                   // both none, equal
    }
    return false;                                     // different types, not equal
}

// public entry: seeds the recursion stack; exposed for the JIT base-path helper
bool table_equal(Table* a, Table* b, int depth) {
    (void)depth;                                       // depth arg kept for source compat with callers
    TablePair stack[TABLE_EQ_MAX_STACK];
    return table_equal_rec(a, b, stack, 0);
}