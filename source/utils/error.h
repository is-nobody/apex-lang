// source/utils/error.h
// Implementation of Errors for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef ERROR_H
#define ERROR_H

#include <stdbool.h>
#include <stddef.h>

// prints a formatted error message with source line highlighting and an underline
void print_error_with_context(const char* filename, const char* source, 
                              int line, int col, int len, 
                              const char* type, const char* message);

// starts capturing error output in memory instead of writing it to stderr
// used by the repl to probe pending input for completeness without printing
void errors_begin_capture(void);

// returns the text captured so far; valid only while capturing
// out_len may be null when only a null-termination check is needed
const char* errors_get_captured(size_t* out_len);

// stops capturing; when replay is true the captured text is written to stderr
void errors_end_capture(bool replay);

#endif // ERROR_H