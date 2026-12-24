// source/libraries/regex/regex_module.h
// Implementation of Regex Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef REGEX_MODULE_H
#define REGEX_MODULE_H

#include "vm_value.h"

// dispatcher for regex module built-in functions
bool regex_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif