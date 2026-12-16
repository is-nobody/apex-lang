// source/core/table_arena.h
// Implementation of Table Arena for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef APEX_TABLE_ARENA_H
#define APEX_TABLE_ARENA_H

#include "vm_table.h"

// returns a cache-line-aligned block fit for one table header
Table* apex_table_alloc(void);

// returns a block obtained from apex_table_alloc
void apex_table_free(Table* table);

#endif