// source/utils/build.h
// Implementation of Build System for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef BUILD_H
#define BUILD_H

// builds a standalone executable from a sinter source file, returns 0 on success
int build_command(int argc, char** argv);

#endif // BUILD_H