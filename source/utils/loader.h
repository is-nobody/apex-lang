// source/utils/loader.h
// Implementation of Bytecode Loader for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef LOADER_H
#define LOADER_H

#include "bytecode.h"
#include <stdbool.h>

// loads a bytecode chunk from a .sinterc file, restoring all sections
BytecodeChunk* bytecode_load(const char* path);

// executes a bytecode file directly, bypassing tokenization and parsing
bool execute_bytecode_file(const char* filepath, int argc, char** argv, bool skip_script_name, int* out_exit_code);

#endif // LOADER_H