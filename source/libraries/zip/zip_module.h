// source/libraries/zip/zip_module.h
// Implementation of Zip Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef ZIP_MODULE_H
#define ZIP_MODULE_H

#include "vm_value.h"

// dispatcher for zip module built-in functions
bool zip_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif