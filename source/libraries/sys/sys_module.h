// source/libraries/sys/sys_module.h
// Implementation of Sys Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef SYS_MODULE_H
#define SYS_MODULE_H

#include "vm_value.h"

// dispatcher for system module built-in functions
bool sys_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif