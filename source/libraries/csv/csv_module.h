// source/libraries/csv/csv_module.h
// Implementation of CSV Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef CSV_MODULE_H
#define CSV_MODULE_H

#include "vm_value.h"

// dispatcher for csv module built-in functions
bool csv_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif