// source/core/array_arena.h
// Implementation of Array Arena for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef APEX_ARRAY_ARENA_H
#define APEX_ARRAY_ARENA_H

#include "vm_value.h"

// allocates a block holding at least `slots` value slots (32-byte aligned)
Value* apex_array_alloc(int slots);

// returns a block obtained from apex_array_alloc
void apex_array_free(Value* block, int slots);

#endif