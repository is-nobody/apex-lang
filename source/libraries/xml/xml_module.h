// source/libraries/xml/xml_module.h
// Implementation of XML Module for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef XML_MODULE_H
#define XML_MODULE_H

#include "vm_value.h"

// dispatcher for xml module built-in functions
bool xml_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

#endif