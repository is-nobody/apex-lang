// source/core/array_arena.h
// Implementation of Array Arena for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_ARRAY_ARENA_H
#define SINTER_ARRAY_ARENA_H

#include "vm_value.h"

// allocates a block holding at least `slots` value slots (32-byte aligned)
Value* sinter_array_alloc(int slots);

// returns a block obtained from sinter_array_alloc
void sinter_array_free(Value* block, int slots);

#endif