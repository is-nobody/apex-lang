// source/vm/vm_string.c
// Implementation of Virtual Machine for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "vm_internal.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>

// djb2 hash function for string interning
static unsigned int intern_hash(const char* chars, int length) {
    unsigned int hash = 5381;                    // djb2 initial seed
    for (int i = 0; i < length; i++) {
        hash = ((hash << 5) + hash) + (unsigned char)chars[i];  // hash * 33 + char
    }
    return hash;                                 // return computed hash
}

// initializes the string intern table with a fixed size
bool string_intern_table_init(StringInternTable* it) {
    it->capacity = INTERN_INITIAL_SIZE;          // set initial bucket count
    it->count = 0;                               // no entries yet
    it->buckets = calloc(INTERN_INITIAL_SIZE, sizeof(StringObject*));  // allocate zeroed bucket array
    if (!it->buckets) {                          // allocation failed
        it->capacity = 0;                        // leave the table unusable but consistent
        return false;                            // caller must abort
    }
    return true;                                 // ready for use
}

// frees all interned strings and the table itself
void string_intern_table_free(StringInternTable* it) {
    for (int i = 0; i < it->capacity; i++) {
        if (it->buckets[i]) {
            free(it->buckets[i]);                // free each interned string
        }
    }
    free(it->buckets);                           // free bucket array
    it->buckets = NULL;                          // clear dangling pointer
    it->capacity = 0;                            // reset capacity
    it->count = 0;                               // reset count
}

// resizes the intern table when load factor exceeds the threshold
static bool intern_table_resize(StringInternTable* it, int new_capacity) {
    StringObject** old_buckets = it->buckets;    // save old bucket array
    int old_capacity = it->capacity;             // save old capacity
    StringObject** new_buckets = calloc(new_capacity, sizeof(StringObject*));  // allocate new zeroed bucket array
    if (!new_buckets) return false;              // allocation failed: keep old table intact
    it->buckets = new_buckets;                   // install only on success
    it->capacity = new_capacity;                 // update capacity
    it->count = 0;                               // reset count, will recount during rehash
    for (int i = 0; i < old_capacity; i++) {
        StringObject* str = old_buckets[i];      // fetch string from old bucket
        if (str) {
            unsigned int idx = intern_hash(str->chars, str->length) % new_capacity;  // compute new bucket index
            while (it->buckets[idx] != NULL) {   // linear probe until empty slot
                idx = (idx + 1) % new_capacity;  // wrap around if needed
            }
            it->buckets[idx] = str;              // insert string into new bucket
            it->count++;                         // increment entry count
        }
    }
    free(old_buckets);                           // free old bucket array
    return true;                                 // resize succeeded
}

// interns a string, returning a canonical object with linear probing
StringObject* string_intern(StringInternTable* it, const char* chars, int length) {
    if (!it || !chars) return NULL;                  // guard against null params
    if (it->buckets == NULL) return NULL;            // table never initialised: report failure
    if ((double)it->count / it->capacity > INTERN_MAX_LOAD) {      // check load factor
        if (!intern_table_resize(it, it->capacity * 2)) return NULL;  // resize failed
    }
    unsigned int hash = intern_hash(chars, length);  // compute hash of input string
    unsigned int idx = hash % it->capacity;          // initial bucket index
    for (int i = 0; i < it->capacity; i++) {
        unsigned int probe_idx = (idx + i) % it->capacity;         // linear probe offset
        StringObject* existing = it->buckets[probe_idx];           // fetch existing string at slot
        if (existing == NULL) {                      // empty slot, insert new string
            StringObject* new_str = string_create(chars, length);  // allocate new string object
            if (!new_str) return NULL;               // allocation failed
            new_str->hash = hash;                    // store precomputed hash
            new_str->hash_computed = true;           // mark hash as computed
            new_str->header.ref_count = INT_MAX;     // interned strings are immortal
            it->buckets[probe_idx] = new_str;        // insert into bucket
            it->count++;                             // increment entry count
            return new_str;                          // return newly interned string
        }
        if (existing->length == length &&            // length matches
            memcmp(existing->chars, chars, length) == 0) {         // content matches
            return existing;                         // string already interned, return existing
        }
    }
    return NULL;                                     // table is full, should never happen
}

// allocates a new string object with refcount and flexible array
StringObject* string_create(const char* chars, int length) {
    StringObject* str = (StringObject*)malloc(sizeof(StringObject) + length + 1);  // alloc struct + chars + null
    if (!str) return NULL;                       // allocation failed
    str->header.ref_count = 1;                   // fresh object starts with refcount 1
    str->header.type = VAL_STRING;               // mark type as string
    str->length = length;                        // store length
    str->hash_computed = false;                  // hash not yet computed (lazy)
    str->hash = 0;                               // clear hash field
    memcpy(str->chars, chars, length);           // copy character data
    str->chars[length] = '\0';                   // null terminate
    return str;                                  // return new string object
}

// computes the hash of a string lazily
static uint32_t string_get_hash(StringObject* str) {
    if (!str->hash_computed) {                   // compute hash lazily if not yet done
        uint32_t h = 5381;                       // djb2 initial seed
        for (int i = 0; i < str->length; i++) {
            h = ((h << 5) + h) + (uint8_t)str->chars[i];  // hash * 33 + char
        }
        str->hash = h;                           // store computed hash
        str->hash_computed = true;               // mark hash as computed
    }
    return str->hash;                            // return cached or newly computed hash
}

// compares two strings by length, hash, and content
bool string_equal(StringObject* a, StringObject* b) {
    if (a == b) return true;                     // same pointer, definitely equal
    if (!a || !b) return false;                  // one is null, not equal
    if (a->length != b->length) return false;    // different lengths, not equal
    if (string_get_hash(a) != string_get_hash(b)) return false;  // different hashes, not equal
    return memcmp(a->chars, b->chars, a->length) == 0;           // compare character data byte by byte
}