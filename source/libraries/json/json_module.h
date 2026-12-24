// source/libraries/json/json_module.h
// Implementation of JSON Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef JSON_MODULE_H
#define JSON_MODULE_H

#include "vm_value.h"

// dispatcher for json module built-in functions
bool json_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif