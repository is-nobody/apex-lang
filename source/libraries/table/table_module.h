// source/libraries/table/table_module.h
// Implementation of Table Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef TABLE_MODULE_H
#define TABLE_MODULE_H

#include "vm_value.h"

// dispatcher for table module built-in functions
bool table_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

// comparator for sorting table keys (used by table.keys and table.values)
int compare_keys(const void* a, const void* b);

#endif