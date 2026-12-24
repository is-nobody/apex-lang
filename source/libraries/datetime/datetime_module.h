// source/libraries/datetime/datetime_module.h
// Implementation of Datetime Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef DATETIME_MODULE_H
#define DATETIME_MODULE_H

#include "vm_value.h"

// dispatcher for datetime module built-in functions
bool datetime_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif