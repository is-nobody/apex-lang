// source/libraries/math/math_module.h
// Implementation of Math Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef MATH_MODULE_H
#define MATH_MODULE_H

#include "vm_value.h"

// dispatcher for math module built-in functions
bool math_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif