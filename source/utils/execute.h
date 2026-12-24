// source/utils/execute.h
// Implementation of Execute for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef EXECUTE_H
#define EXECUTE_H

#include "tokenizer.h"
#include "parser.h"
#include "ast.h"
#include "bytecode.h"
#include "codegen.h"
#include "vm_value.h"
#include <stdbool.h>
#include <stdarg.h>

// prints a red-colored error message with formatting
void print_error(const char* format, ...);

// executes source code from a file path with command line arguments
bool execute_source(const char* source, const char* filename, int argc, char** argv, bool skip_script_name, int* out_exit_code);

// cleans up all allocated resources in reverse order
void cleanup_all(Tokenizer* tok, Parser* par, ASTNode* ast,
                 CodeGenerator* cg, BytecodeChunk* chunk, VM* vm,
                 char* source);

#endif // EXECUTE_H