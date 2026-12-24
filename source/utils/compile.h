// source/utils/compile.h
// Implementation of Compiler for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef COMPILE_H
#define COMPILE_H

// compiles a sinter source file to bytecode (.sinterc), returns 0 on success
int compile_command(int argc, char** argv);

#endif // COMPILE_H