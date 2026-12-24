// source/libraries/os/os_module.h
// Implementation of OS Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef OS_MODULE_H
#define OS_MODULE_H

#include "vm_value.h"

// dispatcher for os module built-in functions
bool os_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif