// source/utils/error.c
// Implementation of Errors for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "error.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#ifdef _WIN32
#include <windows.h>
// enables ansi color codes on windows terminals
static void ensure_vt_support() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);  // get stdout handle
    DWORD dwMode = 0;                               // mode storage
    GetConsoleMode(hOut, &dwMode);                  // get current mode
    dwMode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;   // enable vt processing
    SetConsoleMode(hOut, dwMode);                   // apply new mode
}
#endif

#define ANSI_RED    "\033[31m"  // red color for errors
#define ANSI_RESET  "\033[0m"   // reset terminal color

// returns the number of bytes in a utf-8 character by its first byte
static int utf8_char_bytes(unsigned char c) {
    if (c < 0x80) return 1;            // ascii character
    if ((c & 0xE0) == 0xC0) return 2;  // 2-byte utf-8 sequence
    if ((c & 0xF0) == 0xE0) return 3;  // 3-byte utf-8 sequence
    if ((c & 0xF8) == 0xF0) return 4;  // 4-byte utf-8 sequence
    return 1;                          // fallback
}

// in-memory capture state so callers can probe for errors without printing
static bool capture_active = false;    // true while errors are captured
static char* capture_buf = NULL;       // growable buffer for captured text
static size_t capture_len = 0;         // used bytes in the buffer
static size_t capture_cap = 0;         // allocated bytes in the buffer

// routes a chunk of error output to stderr or the capture buffer
static void error_emit(const char* text, size_t len) {
    if (!capture_active) {                        // not capturing: print directly
        fwrite(text, 1, len, stderr);
        return;
    }
    if (capture_len + len + 1 > capture_cap) {    // need more room
        size_t want = capture_cap ? capture_cap : 256;   // start at 256 bytes
        while (want < capture_len + len + 1) want *= 2;  // double until it fits
        char* grown = (char*)realloc(capture_buf, want); // grow the buffer
        if (!grown) return;                       // out of memory: drop the text
        capture_buf = grown;                      // keep the new allocation
        capture_cap = want;                       // and its capacity
    }
    memcpy(capture_buf + capture_len, text, len); // append the chunk
    capture_len += len;                           // advance the length
    capture_buf[capture_len] = '\0';              // keep it null terminated
}

// formatted variant of error_emit
static void error_emitf(const char* format, ...) {
    char buf[1024];                               // bounded formatting buffer
    va_list args;                                 // variadic arguments list
    va_start(args, format);                       // start variadic processing
    int n = vsnprintf(buf, sizeof(buf), format, args);  // format into the buffer
    va_end(args);                                 // end variadic processing
    if (n < 0) return;                            // formatting failed
    if ((size_t)n >= sizeof(buf)) n = sizeof(buf) - 1;  // clamp to buffer size
    error_emit(buf, (size_t)n);                   // emit the formatted text
}

void errors_begin_capture(void) {
    capture_active = true;                        // start routing to the buffer
    capture_len = 0;                              // discard previous content
    if (capture_buf) capture_buf[0] = '\0';       // empty the string view
}

const char* errors_get_captured(size_t* out_len) {
    if (out_len) *out_len = capture_len;          // report the length
    return capture_buf ? capture_buf : "";        // never return null
}

void errors_end_capture(bool replay) {
    capture_active = false;                       // stop capturing
    if (replay && capture_buf && capture_len > 0) {  // caller wants the text shown
        fwrite(capture_buf, 1, capture_len, stderr);  // print what was captured
        fflush(stderr);                           // flush before the next prompt
    }
    capture_len = 0;                              // reset for the next capture
}

// prints a formatted error with source context and highlighted underline
void print_error_with_context(const char* filename, const char* source, 
                              int line, int col, int len, 
                              const char* type, const char* message) {
    #ifdef _WIN32
    ensure_vt_support();                                  // enable colors on windows
    #endif

    // find the line in source
    int cur_line = 1;                                     // current line counter
    const char* line_start = source;                      // start of line pointer
    const char* p = source;                               // scan pointer
    while (*p) {                                          // iterate through source
        if (cur_line == line) { line_start = p; break; }  // found target line
        if (*p == '\n') cur_line++;                       // increment line on newline
        p++;                                              // advance pointer
    }
    
    // find end of line
    const char* line_end = line_start;                                        // end of line pointer
    while (*line_end && *line_end != '\n' && *line_end != '\r') line_end++;   // find line terminator
    int line_byte_len = (int)(line_end - line_start);                         // line length in bytes
    
    // copy the line
    char* line_buf = (char*)malloc(line_byte_len + 1);                        // allocate line buffer
    if (!line_buf) return;                                                    // allocation failed
    memcpy(line_buf, line_start, line_byte_len);                              // copy line content
    line_buf[line_byte_len] = '\0';                                           // null terminate
    
    // add artificial spaces if error position extends past end of line
    if (col + len > (int)strlen(line_buf)) {
        int extra = 10;                                                       // extra spaces to append
        line_buf = (char*)realloc(line_buf, line_byte_len + extra + 1);       // resize buffer
        if (line_buf) {
            memset(line_buf + line_byte_len, ' ', extra);                     // fill with spaces
            line_buf[line_byte_len + extra] = '\0';                           // null terminate
            line_byte_len += extra;                                           // update line length
        }
    }

    error_emitf("%s in %s on line %d:\n", type, filename, line);              // error header
    
    // col and len are in characters, convert to byte offsets
    int char_count = 0;                                    // character counter
    int byte_pos = 0;                                      // byte position
    int err_start_byte = 0;                                // error start byte offset
    int err_end_byte = line_byte_len;                      // error end byte offset
    
    // find byte offset for error start (col - 1 characters from line start)
    while (byte_pos < line_byte_len && char_count < col - 1) {                // iterate to start position
        int char_bytes = utf8_char_bytes((unsigned char)line_buf[byte_pos]);  // get char byte length
        byte_pos += char_bytes;                                              // advance byte position
        char_count++;                                                        // increment char count
    }
    err_start_byte = byte_pos;                                              // store error start byte offset
    
    // find byte offset for error end (len characters from error start)
    int target_chars = char_count + len;                                    // target character position
    while (byte_pos < line_byte_len && char_count < target_chars) {          // iterate to end position
        int char_bytes = utf8_char_bytes((unsigned char)line_buf[byte_pos]); // get char byte length
        byte_pos += char_bytes;                                             // advance byte position
        char_count++;                                                       // increment char count
    }
    err_end_byte = byte_pos;                                                // store error end byte offset

    if (err_start_byte < 0) err_start_byte = 0;                               // clamp start
    if (err_end_byte > line_byte_len) err_end_byte = line_byte_len;           // clamp end
    if (err_start_byte > err_end_byte) err_start_byte = err_end_byte;         // ensure valid range

    // print the line with highlighted error region
    error_emit("    ", 4);                                                       // indent
    error_emit(line_buf, (size_t)err_start_byte);                                // print before error
    error_emit(ANSI_RED, strlen(ANSI_RED));                                      // start red color
    error_emit(line_buf + err_start_byte, (size_t)(err_end_byte - err_start_byte));  // print error region
    error_emit(ANSI_RESET, strlen(ANSI_RESET));                                  // reset color
    error_emit(line_buf + err_end_byte, (size_t)(line_byte_len - err_end_byte)); // print after error
    error_emit("\n", 1);                                                         // newline

    // print underline aligned by characters (one space per character, not byte)
    error_emit("    ", 4);                                                       // indent
    byte_pos = 0;                                                                // reset byte position
    for (int i = 0; i < col - 1; i++) {                                          // skip to error position
        if (byte_pos < line_byte_len) {                                          // check bounds
            int char_bytes = utf8_char_bytes((unsigned char)line_buf[byte_pos]); // get char byte length
            error_emit(" ", 1);                                                  // print space per character
            byte_pos += char_bytes;                                              // advance byte position
        }
    }
    
    error_emit(ANSI_RED, strlen(ANSI_RED));                        // red caret
    error_emit("^", 1);                                            // print caret at error start
    int underline = len;                                           // underline length
    if (underline < 1) underline = 1;                              // minimum length 1
    for (int i = 1; i < underline; i++) {                          // print tilde for rest
        error_emit("~", 1);                                        // one tilde per character
    }
    error_emit(ANSI_RESET, strlen(ANSI_RESET));                    // reset color
    error_emit("\n", 1);                                           // newline

    error_emitf("%s%s%s\n", ANSI_RED, message, ANSI_RESET);         // print error message

    free(line_buf);                                                // free line buffer
}