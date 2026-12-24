// source/libraries/network/network_module.h
// Implementation of Network Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef NETWORK_MODULE_H
#define NETWORK_MODULE_H

#include "vm_value.h"

// dispatcher for network module built-in functions
bool network_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif