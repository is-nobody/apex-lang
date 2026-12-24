// source/core/table_arena.h
// Implementation of Table Arena for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SINTER_TABLE_ARENA_H
#define SINTER_TABLE_ARENA_H

#include "vm_table.h"

// returns a cache-line-aligned block fit for one table header
Table* sinter_table_alloc(void);

// returns a block obtained from sinter_table_alloc
void sinter_table_free(Table* table);

#endif