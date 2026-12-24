// source/utils/emit.h
// Implementation of Bytecode Disassembler for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef EMIT_H
#define EMIT_H

// disassembles a sinter source file and prints bytecode to stdout, returns 0 on success
int emit_command(int argc, char** argv);

#endif // EMIT_H