// source/utils/repl.c
// Implementation of REPL for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "repl.h"
#include "platform.h"
#include "error.h"
#include "execute.h"
#include "tokenizer.h"
#include "parser.h"
#include "ast.h"
#include "bytecode.h"
#include "codegen.h"
#include "vm_value.h"
#include "vm_string.h"
#include "vm_table.h"
#include "vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <ctype.h>
#include <math.h>

#ifdef _WIN32
#include <io.h>
#define REPL_ISATTY() (_isatty(_fileno(stdout)) != 0)     // tty check on windows
#else
#include <unistd.h>
#define REPL_ISATTY() (isatty(STDOUT_FILENO) != 0)         // tty check on posix
#endif

#define SINTER_REPL_VERSION "27.03"      // version shown in the banner
#define MAX_LINE 4096                  // maximum bytes in one editor line
#define MAX_DOC_LINES 1024             // maximum lines in one buffered command
#define MAX_INPUT 65536                // maximum bytes in one buffered command
#define HISTORY_MAX 1000               // maximum history entries kept on disk
#define HISTORY_FILE ".sinter_repl_history"  // history file name in the home directory

// special key codes returned by read_key, all negative so bytes stay positive
enum {
    KEY_EOF = -1,        // input stream closed
    KEY_ESC = -2,        // lone escape press
    KEY_UP = -3,         // arrow up
    KEY_DOWN = -4,       // arrow down
    KEY_LEFT = -5,       // arrow left
    KEY_RIGHT = -6,      // arrow right
    KEY_HOME = -7,       // home key
    KEY_END = -8,        // end key
    KEY_DELETE = -9,     // delete key (forward delete)
    KEY_WORD_LEFT = -10, // alt+b or ctrl+left
    KEY_WORD_RIGHT = -11 // alt+f or ctrl+right
};

// ansi color wrappers used by the editor and the result printer
static const char* COL_RESET = "\033[0m";    // default color
static const char* COL_CYAN   = "\033[36m";  // keywords, like node's "special"
static const char* COL_GREEN  = "\033[32m";  // strings
static const char* COL_YELLOW = "\033[33m";  // numbers and booleans
static const char* COL_GREY   = "\033[90m";  // comments, none, and functions

static bool g_color = false;          // colors enabled for this terminal
static bool g_should_exit = false;    // external signal requested exit
static char g_killbuf[MAX_LINE];      // last killed text for potential yank

// forward declarations for the sections below
typedef struct Editor Editor;
typedef struct Session Session;
typedef struct History History;
typedef struct ReplState ReplState;

// returns the number of bytes in a utf-8 character by its first byte
static int utf8_char_bytes(unsigned char c) {
    if (c < 0x80) return 1;            // ascii character
    if ((c & 0xE0) == 0xC0) return 2;  // 2-byte utf-8 sequence
    if ((c & 0xF0) == 0xE0) return 3;  // 3-byte utf-8 sequence
    if ((c & 0xF8) == 0xF0) return 4;  // 4-byte utf-8 sequence
    return 1;                          // fallback
}

// decodes one utf-8 code point starting at s, returns it and stores its length
static unsigned int utf8_decode(const char* s, int* out_len) {
    unsigned char c = (unsigned char)s[0];     // lead byte
    int n = utf8_char_bytes(c);                // sequence length
    if (out_len) *out_len = n;                 // report length
    if (n == 1 || s[1] == '\0') return c;      // ascii or truncated sequence
    unsigned int cp = 0;                       // decoded code point
    cp = (unsigned)(c & (0xFFu >> (n + 1)));   // lead byte payload bits
    for (int i = 1; i < n; i++) {              // continuation bytes
        unsigned char cc = (unsigned char)s[i];
        if ((cc & 0xC0) != 0x80) return c;     // malformed: treat lead as ascii
        cp = (cp << 6) | (cc & 0x3F);          // accumulate six payload bits
    }
    return cp;                                 // full code point
}

// conservative east-asian width check: wide ranges count as two cells
static int codepoint_width(unsigned int cp) {
    if ((cp >= 0x1100 && cp <= 0x115F) ||      // hangul jamo
        (cp >= 0x2E80 && cp <= 0x303E) ||      // cjk radicals and punctuation
        (cp >= 0x3041 && cp <= 0x33FF) ||      // kana and cjk extensions
        (cp >= 0x3400 && cp <= 0x4DBF) ||      // cjk extension a
        (cp >= 0x4E00 && cp <= 0x9FFF) ||      // cjk unified ideographs
        (cp >= 0xAC00 && cp <= 0xD7A3) ||      // hangul syllables
        (cp >= 0xF900 && cp <= 0xFAFF) ||      // cjk compatibility ideographs
        (cp >= 0xFE30 && cp <= 0xFE6F) ||      // cjk compatibility forms
        (cp >= 0xFF00 && cp <= 0xFF60) ||      // fullwidth forms
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {    // cjk extension b and beyond
        return 2;                              // occupies two terminal cells
    }
    return 1;                                  // narrow character
}

// measures the display width of the first len bytes of s
static int display_width(const char* s, int len) {
    int cells = 0;                             // total cell count
    int i = 0;                                 // byte index
    while (i < len && s[i]) {                  // iterate characters
        int n = 0;                             // sequence length
        unsigned int cp = utf8_decode(s + i, &n);  // decode one character
        cells += codepoint_width(cp);          // add its cell count
        i += n;                                // skip its bytes
    }
    return cells;                              // total width
}

// allocates a copy of the first n bytes of s, always null terminated
static char* dup_text(const char* s, size_t n) {
    char* out = (char*)malloc(n + 1);              // allocate with room for terminator
    if (!out) return NULL;                         // allocation failed
    if (n) memcpy(out, s, n);                      // copy payload
    out[n] = '\0';                                 // terminate
    return out;                                    // return the copy
}

// ring of recently typed commands, persisted across sessions
struct History {
    char** entries;                     // each entry is one full command
    int count;                          // number of stored entries
    int cap;                            // allocated entry slots
};

// appends a command, skipping consecutive duplicates and overflow
static void history_add(History* h, const char* entry) {
    if (!entry || !entry[0]) return;                     // nothing to store
    if (h->count > 0 &&                                 // have a previous entry
        strcmp(h->entries[h->count - 1], entry) == 0) {  // identical to the last
        return;                                         // skip like readline does
    }
    if (h->count == HISTORY_MAX) {                      // list is full
        free(h->entries[0]);                            // drop the oldest entry
        memmove(h->entries, h->entries + 1,             // shift the rest down
                sizeof(char*) * (h->count - 1));
        h->count--;                                     // one fewer entry
    }
    if (h->count == h->cap) {                           // need more slots
        h->cap = h->cap ? h->cap * 2 : 32;              // double the capacity
        h->entries = (char**)realloc(h->entries, sizeof(char*) * h->cap);
        if (!h->entries) { h->count = h->cap = 0; return; }  // out of memory
    }
    h->entries[h->count] = strdup(entry);               // store the command
    if (h->entries[h->count]) h->count++;               // count it when stored
}

// releases every stored entry
static void history_free(History* h) {
    for (int i = 0; i < h->count; i++) free(h->entries[i]);  // free each string
    free(h->entries);                                   // free the array
    h->entries = NULL;                                  // clear the pointer
    h->count = h->cap = 0;                              // reset the counters
}

// builds the history file path in the user home directory
static void history_path(char* out, size_t size) {
    const char* home = getenv("HOME");                  // posix home directory
    if (!home) home = getenv("USERPROFILE");            // windows home directory
    if (!home || !home[0]) {                            // no home known
        snprintf(out, size, "%s", HISTORY_FILE);        // fall back to cwd
        return;                                         // done
    }
    snprintf(out, size, "%s/%s", home, HISTORY_FILE);   // home + file name
}

// writes an entry to the history file, escaping newlines and backslashes
static void history_write_entry(FILE* f, const char* entry) {
    for (const char* p = entry; *p; p++) {              // walk the entry text
        if (*p == '\n') {                               // embedded newline
            fputs("\\n", f);                            // escape it
        } else if (*p == '\\') {                        // literal backslash
            fputs("\\\\", f);                           // escape it
        } else {
            fputc(*p, f);                               // plain byte
        }
    }
    fputc('\n', f);                                     // one entry per line
}

// reads one escaped entry line, returns the unescaped text or NULL at EOF
static char* history_read_entry(FILE* f) {
    char raw[MAX_INPUT];                                // raw file line
    if (!fgets(raw, sizeof(raw), f)) return NULL;       // end of file
    size_t n = strlen(raw);                             // line length
    while (n > 0 && (raw[n-1] == '\n' || raw[n-1] == '\r')) raw[--n] = '\0';  // strip newline
    if (n == 0) return NULL;                            // skip empty lines
    char* out = (char*)malloc(n + 1);                   // output buffer
    if (!out) return NULL;                              // out of memory
    size_t o = 0;                                       // output index
    for (size_t i = 0; i < n; i++) {                    // walk the raw text
        if (raw[i] == '\\' && i + 1 < n) {              // escape sequence
            if (raw[i+1] == 'n') { out[o++] = '\n'; i++; }        // newline
            else if (raw[i+1] == '\\') { out[o++] = '\\'; i++; }  // backslash
            else out[o++] = raw[i];                     // lone backslash
        } else {
            out[o++] = raw[i];                          // plain byte
        }
    }
    out[o] = '\0';                                      // terminate
    return out;                                         // hand back the entry
}

// loads persisted history from disk, ignoring any read errors
static void history_load(History* h) {
    char path[1024];                                    // history file path
    history_path(path, sizeof(path));                   // resolve it
    FILE* f = fopen(path, "r");                         // open for reading
    if (!f) return;                                     // no history yet
    char* entry;                                        // one loaded entry
    while ((entry = history_read_entry(f)) != NULL) {   // read all entries
        history_add(h, entry);                          // store in order
        free(entry);                                    // entry text was copied
    }
    fclose(f);                                          // release the file
}

// writes the whole history to disk, errors are reported but not fatal
static void history_save(History* h) {
    if (h->count == 0) return;                          // nothing to write
    char path[1024];                                    // history file path
    history_path(path, sizeof(path));                   // resolve it
    FILE* f = fopen(path, "w");                         // open for writing
    if (!f) return;                                     // cannot write, skip
    for (int i = 0; i < h->count; i++) {                // every entry in order
        history_write_entry(f, h->entries[i]);          // escaped on one line
    }
    fclose(f);                                          // flush and release
}

// language keywords recognized by the tokenizer, used for highlight and tab
static const char* KEYWORDS[] = {
    "function", "if", "else", "for", "match", "case", "break", "continue",
    "return", "import", "as", "constant", "in", "async", "await",
    "and", "or", "none", "true", "false",
};

// standard library module names, completed at the start of a word
static const char* MODULES[] = {
    "os", "sys", "math", "string", "table", "random", "json", "xml",
    "csv", "base", "regex", "crypto", "zip", "datetime", "network",
};

// module members as "module.function" pairs from the library reference
static const char* MEMBERS[] = {
    "base.decode_16", "base.decode_32", "base.decode_32hex", "base.decode_62",
    "base.decode_64", "base.decode_64url", "base.decode_85", "base.encode_16",
    "base.encode_32", "base.encode_32hex", "base.encode_62", "base.encode_64",
    "base.encode_64url", "base.encode_85",
    "crypto.aes128_decrypt", "crypto.aes128_encrypt", "crypto.aes192_decrypt",
    "crypto.aes192_encrypt", "crypto.aes256_decrypt", "crypto.aes256_encrypt",
    "crypto.compare_strings", "crypto.hmac_md5", "crypto.hmac_sha1",
    "crypto.hmac_sha256", "crypto.hmac_sha384", "crypto.hmac_sha512",
    "crypto.md5", "crypto.pbkdf2_md5", "crypto.pbkdf2_sha1",
    "crypto.pbkdf2_sha256", "crypto.pbkdf2_sha384", "crypto.pbkdf2_sha512",
    "crypto.random_float", "crypto.random_hex", "crypto.random_integer",
    "crypto.sha1", "crypto.sha256", "crypto.sha384", "crypto.sha512",
    "csv.decode", "csv.encode",
    "datetime.add", "datetime.diff", "datetime.format", "datetime.from_timestamp",
    "datetime.local", "datetime.now", "datetime.parse", "datetime.timestamp",
    "datetime.to_timestamp",
    "json.decode", "json.encode",
    "math.abs", "math.acos", "math.asin", "math.atan", "math.atan2", "math.cos",
    "math.degrees", "math.drop_decimal", "math.e", "math.exponent",
    "math.factorial", "math.gcd", "math.hypotenuse", "math.inf", "math.is_inf",
    "math.is_nan", "math.log", "math.pi", "math.power", "math.radians",
    "math.round", "math.round_down", "math.round_up", "math.sin", "math.sqrt",
    "math.tan",
    "network.download", "network.http", "network.http_get", "network.http_post",
    "network.local_ip", "network.ping", "network.resolve", "network.upload",
    "network.url_decode", "network.url_encode",
    "os.access", "os.append", "os.args", "os.change_folder", "os.copy",
    "os.create_file", "os.create_folder", "os.current_folder", "os.delete",
    "os.execute", "os.exists", "os.exit", "os.input", "os.input_hidden",
    "os.is_file", "os.is_folder", "os.list_folder", "os.move", "os.output",
    "os.parent_folder", "os.print", "os.read", "os.rename", "os.size",
    "os.terminate", "os.wait", "os.write",
    "random.betavariate", "random.choice", "random.expovariate", "random.float",
    "random.integer", "random.normal", "random.sample", "random.seed",
    "random.shuffle", "random.triangular",
    "string.find", "string.join", "string.length", "string.lower",
    "string.repeat", "string.replace", "string.slice", "string.split",
    "string.trim", "string.upper",
    "sys.sinter_version", "sys.architecture", "sys.disk", "sys.environment",
    "sys.executable", "sys.home", "sys.host", "sys.is_terminal", "sys.platform",
    "sys.process_id", "sys.temp", "sys.user",
    "table.clear", "table.copy", "table.has", "table.keys", "table.merge",
    "table.remove", "table.size", "table.values",
    "xml.decode", "xml.encode",
    "zip.pack", "zip.unpack",
};

// checks whether a word is a language keyword
static bool is_keyword(const char* word, size_t len) {
    for (size_t i = 0; i < sizeof(KEYWORDS) / sizeof(KEYWORDS[0]); i++) {
        if (strlen(KEYWORDS[i]) == len && strncmp(KEYWORDS[i], word, len) == 0) {
            return true;                                // exact keyword match
        }
    }
    return false;                                       // not a keyword
}

// prints one plain token, optionally wrapped in a color
static void emit_token(const char* text, size_t len, const char* color) {
    if (g_color && color) fputs(color, stdout);         // start the color
    fwrite(text, 1, len, stdout);                       // print the bytes
    if (g_color && color) fputs(COL_RESET, stdout);     // end the color
}

// prints a source line with node-like token colors while typing
static void write_highlighted(const char* s) {
    size_t i = 0;                                       // scan position
    size_t n = strlen(s);                               // line length
    while (i < n) {                                     // walk the line
        char c = s[i];                                  // current byte
        if (c == '/' && i + 1 < n && s[i+1] == '/') {   // line comment
            emit_token(s + i, n - i, COL_GREY);         // grey until the end
            return;                                     // nothing can follow
        }
        if (c == '"' || c == '\'') {                    // string literal
            size_t j = i + 1;                           // scan inside the string
            while (j < n) {                             // find the closing quote
                if (s[j] == '\\' && j + 1 < n) { j += 2; continue; }  // skip escape
                if (s[j] == c) { j++; break; }          // closing quote found
                j++;                                    // ordinary byte
            }
            if (j > n) j = n;                           // clamp unterminated string
            emit_token(s + i, j - i, COL_GREEN);        // green string text
            i = j;                                      // continue after it
            continue;                                   // next token
        }
        if (isalpha((unsigned char)c) || c == '_') {    // identifier or keyword
            size_t j = i;                               // scan the identifier
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            if (is_keyword(s + i, j - i)) {             // language keyword
                emit_token(s + i, j - i, COL_CYAN);     // cyan like node "special"
            } else if (j - i == 4 && strncmp(s + i, "none", 4) == 0) {
                emit_token(s + i, j - i, COL_GREY);     // grey none literal
            } else if ((j - i == 4 && strncmp(s + i, "true", 4) == 0) ||
                       (j - i == 5 && strncmp(s + i, "false", 5) == 0)) {
                emit_token(s + i, j - i, COL_YELLOW);   // yellow booleans
            } else {
                emit_token(s + i, j - i, NULL);         // plain identifier
            }
            i = j;                                      // continue after it
            continue;                                   // next token
        }
        if (isdigit((unsigned char)c)) {                // number literal
            size_t j = i;                               // scan the number
            while (j < n && (isdigit((unsigned char)s[j]) || s[j] == '.')) j++;
            emit_token(s + i, j - i, COL_YELLOW);       // yellow number text
            i = j;                                      // continue after it
            continue;                                   // next token
        }
        emit_token(s + i, 1, NULL);                     // plain punctuation byte
        i++;                                            // advance one byte
    }
}

// multi-line document editor for the current command, node style:
// line 0 is shown after "> ", further lines after "... "
struct Editor {
    char** lines;                       // document lines, each a malloc string
    int line_count;                      // number of lines in the document
    int line_cap;                        // allocated line slots
    int cur;                             // line the cursor is editing
    int byte_pos;                        // cursor byte offset in lines[cur]
    int anchor_rows;                     // rows between doc start and cursor
};

// frees every line in the document
static void editor_reset(Editor* ed) {
    for (int i = 0; i < ed->line_count; i++) free(ed->lines[i]);  // free lines
    ed->line_count = 0;                  // no lines left
    ed->cur = 0;                         // first line
    ed->byte_pos = 0;                    // start of line
}

// replaces the whole document with text split on newlines
static void editor_set_text(Editor* ed, const char* text) {
    editor_reset(ed);                    // clear the old document
    const char* p = text;                // scan pointer
    for (;;) {                           // one iteration per line
        const char* nl = strchr(p, '\n');// next newline, may be NULL
        size_t len = nl ? (size_t)(nl - p) : strlen(p);  // line length
        if (ed->line_count == ed->line_cap) {  // need more line slots
            ed->line_cap = ed->line_cap ? ed->line_cap * 2 : 8;  // double
            ed->lines = (char**)realloc(ed->lines, sizeof(char*) * ed->line_cap);
        }
        ed->lines[ed->line_count++] = dup_text(p, len);  // store the line
        if (!nl) break;                  // last line reached
        p = nl + 1;                      // skip the newline
    }
    if (ed->line_count == 0) {           // empty text yields one empty line
        if (ed->line_cap == 0) {         // ensure one slot exists
            ed->line_cap = 4;
            ed->lines = (char**)realloc(ed->lines, sizeof(char*) * ed->line_cap);
        }
        ed->lines[ed->line_count++] = strdup("");  // single empty line
    }
    ed->cur = ed->line_count - 1;        // edit the last line
    ed->byte_pos = (int)strlen(ed->lines[ed->cur]);  // cursor at its end
}

// joins the document into one newline separated command
static void editor_get_text(const Editor* ed, char* out, size_t cap) {
    size_t used = 0;                     // bytes written so far
    out[0] = '\0';                       // start with an empty string
    for (int i = 0; i < ed->line_count; i++) {  // append every line
        size_t len = strlen(ed->lines[i]);      // line length
        if (used + len + 2 >= cap) break;       // respect the cap
        memcpy(out + used, ed->lines[i], len);  // copy the line
        used += len;                             // advance
        out[used++] = '\n';                      // newline separator
        out[used] = '\0';                        // keep terminated
    }
}

// starts a fresh empty line below the cursor (continuation or editor mode)
static void editor_newline(Editor* ed) {
    if (ed->line_count >= MAX_DOC_LINES) return;  // document line cap reached
    if (ed->line_count == ed->line_cap) {         // grow the line array
        ed->line_cap = ed->line_cap ? ed->line_cap * 2 : 8;
        ed->lines = (char**)realloc(ed->lines, sizeof(char*) * ed->line_cap);
    }
    // split the current line at the cursor and carry the tail to the new line
    char* line = ed->lines[ed->cur];              // current line text
    int tail_len = (int)strlen(line) - ed->byte_pos;  // bytes after the cursor
    char* tail = dup_text(line + ed->byte_pos, tail_len > 0 ? (size_t)tail_len : 0);
    line[ed->byte_pos] = '\0';                    // truncate the head line
    if (!tail) return;                            // out of memory, keep line
    memmove(ed->lines + ed->cur + 2, ed->lines + ed->cur + 1,  // make two slots
            sizeof(char*) * (size_t)(ed->line_count - ed->cur - 1));
    ed->lines[ed->cur + 1] = tail;                // inserted tail line
    ed->line_count++;                             // one more line
    ed->cur++;                                    // cursor moves down
    ed->byte_pos = 0;                             // at start of the new line
}

// current line convenience accessor
static char* editor_line(Editor* ed) {
    return ed->lines[ed->cur];          // line being edited
}

// inserts len bytes at the cursor of the current line
static void editor_insert(Editor* ed, const char* bytes, size_t len) {
    char* line = editor_line(ed);               // current line text
    size_t old_len = strlen(line);              // length before insert
    if (old_len + len + 1 >= MAX_LINE) return;  // line too long, drop input
    line = (char*)realloc(line, old_len + len + 1);  // grow the line buffer
    if (!line) return;                          // out of memory, drop input
    ed->lines[ed->cur] = line;                  // store the new pointer
    memmove(line + ed->byte_pos + len, line + ed->byte_pos,  // shift tail right
            old_len - ed->byte_pos + 1);
    memcpy(line + ed->byte_pos, bytes, len);    // copy in the new bytes
    ed->byte_pos += (int)len;                   // cursor advances past them
}

// deletes the character before the cursor, returns true when something moved
static bool editor_backspace(Editor* ed) {
    if (ed->byte_pos == 0) {                    // nothing before the cursor
        if (ed->cur > 0) {                      // join with the previous line
            char* line = editor_line(ed);       // current line text
            char* prev = ed->lines[ed->cur - 1];  // previous line text
            size_t plen = strlen(prev);         // previous line length
            size_t llen = strlen(line);         // current line length
            char* joined = (char*)realloc(prev, plen + llen + 1);  // merge buffers
            if (!joined) return false;          // out of memory
            memcpy(joined + plen, line, llen + 1);  // append current line
            free(line);                         // current line is gone
            memmove(ed->lines + ed->cur, ed->lines + ed->cur + 1,  // close gap
                    sizeof(char*) * (size_t)(ed->line_count - ed->cur - 1));
            ed->line_count--;                   // one fewer line
            ed->cur--;                          // cursor moves up
            ed->byte_pos = (int)plen;           // at the join point
            return true;                        // joined
        }
        return false;                           // nothing to delete
    }
    char* line = editor_line(ed);               // current line text
    int start = ed->byte_pos - 1;               // last byte of previous char
    while (start > 0 &&                          // walk to the char start
           ((unsigned char)line[start] & 0xC0) == 0x80) start--;
    memmove(line + start, line + ed->byte_pos,   // shift tail left
            strlen(line) - ed->byte_pos + 1);
    ed->byte_pos = start;                        // cursor moves back
    return true;                                 // deleted
}

// deletes the character under the cursor, returns true when something moved
static bool editor_delete(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int len = (int)strlen(line);                // current line length
    if (ed->byte_pos >= len) return false;      // nothing under the cursor
    int n = utf8_char_bytes((unsigned char)line[ed->byte_pos]);  // char width
    if (ed->byte_pos + n > len) n = len - ed->byte_pos;  // clamp
    memmove(line + ed->byte_pos, line + ed->byte_pos + n,  // shift tail left
            (size_t)(len - ed->byte_pos - n + 1));
    return true;                                // deleted
}

// moves the cursor one character left, joining lines at the start
static void editor_left(Editor* ed) {
    if (ed->byte_pos > 0) {                     // room to the left
        ed->byte_pos--;                         // step one byte
        while (ed->byte_pos > 0 &&              // settle on a char start
               ((unsigned char)editor_line(ed)[ed->byte_pos] & 0xC0) == 0x80) {
            ed->byte_pos--;
        }
        return;                                 // done
    }
    if (ed->cur > 0) {                          // move to previous line end
        ed->cur--;                              // one line up
        ed->byte_pos = (int)strlen(editor_line(ed));  // end of that line
    }
}

// moves the cursor one character right, joining lines at the end
static void editor_right(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int len = (int)strlen(line);                // current line length
    if (ed->byte_pos < len) {                   // room to the right
        ed->byte_pos += utf8_char_bytes((unsigned char)line[ed->byte_pos]);
        return;                                 // done
    }
    if (ed->cur < ed->line_count - 1) {         // move to next line start
        ed->cur++;                              // one line down
        ed->byte_pos = 0;                       // start of that line
    }
}

// moves to the start or end of the current line
static void editor_home(Editor* ed) { ed->byte_pos = 0; }          // line start
static void editor_end(Editor* ed) { ed->byte_pos = (int)strlen(editor_line(ed)); }  // line end

// finds the start of the word left of the cursor
static int editor_word_start(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int i = ed->byte_pos;                       // scan from the cursor
    while (i > 0 && line[i-1] == ' ') i--;      // skip spaces to the left
    while (i > 0 &&                             // skip word characters
           (isalnum((unsigned char)line[i-1]) || line[i-1] == '_')) i--;
    return i;                                   // word start byte offset
}

// moves the cursor one word left or right
static void editor_word_left(Editor* ed) { ed->byte_pos = editor_word_start(ed); }
static void editor_word_right(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int len = (int)strlen(line);                // line length
    int i = ed->byte_pos;                       // scan from the cursor
    while (i < len && line[i] == ' ') i++;      // skip spaces to the right
    while (i < len &&                           // skip word characters
           (isalnum((unsigned char)line[i]) || line[i] == '_')) i++;
    ed->byte_pos = i;                           // land after the word
}

// kills from the cursor to the line end into the kill buffer
static void editor_kill_to_end(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int len = (int)strlen(line);                // line length
    int n = len - ed->byte_pos;                 // bytes to kill
    if (n <= 0) return;                         // nothing to kill
    if (n >= MAX_LINE) n = MAX_LINE - 1;        // clamp the kill buffer
    memcpy(g_killbuf, line + ed->byte_pos, (size_t)n);  // save the text
    g_killbuf[n] = '\0';                        // terminate it
    line[ed->byte_pos] = '\0';                  // truncate the line
}

// kills from the line start to the cursor into the kill buffer
static void editor_kill_to_start(Editor* ed) {
    char* line = editor_line(ed);               // current line text
    int n = ed->byte_pos;                       // bytes to kill
    if (n <= 0) return;                         // nothing to kill
    if (n >= MAX_LINE) n = MAX_LINE - 1;        // clamp the kill buffer
    memcpy(g_killbuf, line, (size_t)n);         // save the text
    g_killbuf[n] = '\0';                        // terminate it
    memmove(line, line + n, strlen(line) - (size_t)n + 1);  // shift tail left
    ed->byte_pos = 0;                           // cursor at line start
}

// kills the word left of the cursor into the kill buffer
static void editor_kill_word(Editor* ed) {
    int start = editor_word_start(ed);          // word start byte offset
    char* line = editor_line(ed);               // current line text
    int n = ed->byte_pos - start;               // bytes to kill
    if (n <= 0) return;                         // nothing to kill
    if (n >= MAX_LINE) n = MAX_LINE - 1;        // clamp the kill buffer
    memcpy(g_killbuf, line + start, (size_t)n); // save the text
    g_killbuf[n] = '\0';                        // terminate it
    memmove(line + start, line + ed->byte_pos,  // shift tail left
            strlen(line) - ed->byte_pos + 1);
    ed->byte_pos = start;                       // cursor at word start
}

// rows one line occupies with its prompt, accounting for wrapping
static int line_row_count(const char* prompt, const char* line, int width) {
    int cells = (int)strlen(prompt) + display_width(line, (int)strlen(line));
    if (cells <= 0) return 1;                   // empty line still takes a row
    return 1 + (cells - 1) / width;             // wrapped rows, pending wrap safe
}

// redraws the whole document with prompts, colors, and a correct cursor
static void editor_render(Editor* ed, const char* first_prompt,
                          const char* cont_prompt) {
    int width = terminal_width();               // terminal columns
    if (width < 10) width = 10;                 // sanity floor
    if (ed->anchor_rows > 0) {                  // climb to the doc start row
        printf("\033[%dA", ed->anchor_rows);    // move up to it
    }
    printf("\r\033[J");                         // clear the old doc region
    int total_rows = 0;                          // rows the doc will occupy
    int rows_above = 0;                          // rows above the cursor line
    for (int i = 0; i < ed->line_count; i++) {  // measure before drawing
        int rows = line_row_count((i == 0) ? first_prompt : cont_prompt,
                                  ed->lines[i], width);  // this line's rows
        if (i < ed->cur) rows_above += rows;     // above the cursor line
        total_rows += rows;                      // accumulate the total
    }
    for (int i = 0; i < ed->line_count; i++) {  // draw every line
        const char* prompt = (i == 0) ? first_prompt : cont_prompt;  // per line
        fputs(prompt, stdout);                  // plain prompt text
        write_highlighted(ed->lines[i]);        // colored source text
        if (i != ed->line_count - 1) {          // separator between lines
            fputs("\n", stdout);                // newline (onlcr adds the cr)
        }
    }
    if (ed->line_count == 0) {                  // nothing to position on
        ed->anchor_rows = 0;                    // reset the anchor too
        fflush(stdout);                         // push it out now
        return;                                 // done
    }
    // the cursor sits after the last character of the last line; walk it
    // back to the edited line and column with wrap-aware math
    const char* pl = (ed->cur == 0) ? first_prompt : cont_prompt;  // cursor line prompt
    int plen = (int)strlen(pl);                 // prompt cell width
    const char* cl = ed->lines[ed->cur];        // cursor line text
    int cur_cells = plen + display_width(cl, ed->byte_pos);  // cursor cell
    int cursor_row = rows_above;                // row of the cursor line start
    int col = 0;                                // target column
    if (cur_cells == 0) {                       // at the line start
        col = 0;                                // column zero
    } else if (cur_cells % width == 0) {        // exactly at a wrap boundary
        cursor_row += cur_cells / width - 1;    // pending wrap keeps the row
        col = width - 1;                        // last column of that row
    } else {                                    // ordinary wrapped position
        cursor_row += cur_cells / width;        // rows below the line start
        col = cur_cells % width;                // column within the row
    }
    int after_row = total_rows - 1;             // row after drawing the doc
    if (after_row > cursor_row) {               // cursor is above the end
        printf("\033[%dA", after_row - cursor_row);  // move up to the row
    }
    printf("\r");                               // column zero
    if (col > 0) printf("\033[%dC", col);       // move right to the column
    ed->anchor_rows = cursor_row;                // remember for the next render
    fflush(stdout);                             // push it out now
}

// reads one key press, translating escape sequences to special key codes
static int read_key(void) {
    char c;                                     // raw byte
    ssize_t n = terminal_read_blocking(&c);     // blocking read
    if (n == 0) return KEY_EOF;                 // end of input
    if (n < 0) {                                // read error
#ifndef _WIN32
        if (errno == EINTR) {                   // interrupted by a signal
            return g_should_exit ? KEY_EOF : 0; // abort or retry marker
        }
#endif
        return KEY_EOF;                         // treat as end of input
    }
    unsigned char u = (unsigned char)c;         // byte value
    if (u != 27) return u;                      // plain byte, ctrl or printable
    if (!terminal_has_input()) return KEY_ESC;  // lone escape press
    char t;                                     // byte after escape
    if (terminal_read_blocking(&t) <= 0) return KEY_ESC;  // nothing follows
    if (t == 'b') return KEY_WORD_LEFT;         // alt+b
    if (t == 'f') return KEY_WORD_RIGHT;        // alt+f
    if (t != '[' && t != 'O') return KEY_ESC;   // unknown escape sequence
    char params[16];                            // sequence parameters
    int pi = 0;                                 // parameter length
    char final = 0;                             // final byte
    if (t == 'O') {                             // ss3 style sequence
        char f;                                 // final byte directly
        if (terminal_read_blocking(&f) <= 0) return KEY_ESC;  // truncated
        final = f;                              // treat like csi final
    } else {                                    // csi style sequence
        while (terminal_has_input()) {          // consume until final byte
            char ch;                            // next byte
            if (terminal_read_blocking(&ch) <= 0) break;  // truncated
            if (ch >= 0x40 && ch <= 0x7E) {     // final byte range
                final = ch;                     // remember it
                break;                          // stop reading
            }
            if (pi < (int)sizeof(params) - 1) { // store parameter bytes
                params[pi++] = ch;
            } else {
                break;                          // sequence too long, bail
            }
        }
    }
    params[pi] = '\0';                          // terminate the parameter text
    bool ctrl_mod = pi >= 3 && params[0] == '1' &&  // modifier parameter present
                    params[1] == ';' && (params[2] == '5' || params[2] == '3');
    switch (final) {                            // dispatch on the final byte
        case 'A': return ctrl_mod ? 0 : KEY_UP;         // up (ctrl+up ignored)
        case 'B': return ctrl_mod ? 0 : KEY_DOWN;       // down
        case 'C': return ctrl_mod ? KEY_WORD_RIGHT : KEY_RIGHT;  // right
        case 'D': return ctrl_mod ? KEY_WORD_LEFT : KEY_LEFT;    // left
        case 'H': return KEY_HOME;              // home
        case 'F': return KEY_END;               // end
        case '~': {                             // tilde style finals
            if (strcmp(params, "3") == 0) return KEY_DELETE;   // delete key
            if (strcmp(params, "1") == 0 || strcmp(params, "7") == 0) {
                return KEY_HOME;                // home variants
            }
            if (strcmp(params, "4") == 0 || strcmp(params, "8") == 0) {
                return KEY_END;                 // end variants
            }
            if (strcmp(params, "200") == 0 ||   // bracketed paste markers,
                strcmp(params, "201") == 0) {   // consume silently
                while (terminal_has_input()) {  // drain until the end marker
                    char ch;                    // next byte
                    if (terminal_read_blocking(&ch) <= 0) break;
                    if (ch == '~') break;       // end marker found
                }
                return 0;                       // ignored key
            }
            return 0;                           // unknown tilde sequence
        }
        default: return 0;                      // unknown sequence
    }
}

// reads the continuation bytes of a utf-8 sequence and inserts them all
static void read_and_insert_utf8(Editor* ed, unsigned char lead) {
    char seq[5];                                // room for 4 bytes and terminator
    int n = utf8_char_bytes(lead);              // expected length
    seq[0] = (char)lead;                        // store the lead byte
    for (int i = 1; i < n; i++) {               // fetch continuation bytes
        char c;                                 // one byte
        if (terminal_read_blocking(&c) <= 0) {  // stream ended mid sequence
            editor_insert(ed, seq, (size_t)i);  // insert what arrived
            return;                             // done
        }
        seq[i] = c;                             // store the byte
    }
    editor_insert(ed, seq, (size_t)n);          // insert the full sequence
}

// one name that survives between evaluations: its symbol kind and value
typedef struct SessionGlobal {
    char* name;                         // global name, possibly module qualified
    ParserSymbolKind kind;              // how the parser should treat the name
    int param_count;                    // arity when kind is a function
    Value value;                        // last stored value, session owned
    struct SessionGlobal* next;         // linked list link
} SessionGlobal;

// interpreter state that persists across every repl evaluation
struct Session {
    VM* vm;                             // one vm for the whole session
    SessionGlobal* globals;             // harvested names and values
    char** lines;                       // every evaluated command, for .save
    int line_count;                     // number of stored lines
    int line_cap;                       // allocated line slots
    struct PrologueEntry* prologue;     // function and import sources to replay
};

// one top-level definition replayed before every later evaluation:
// a function declaration or a user module import, so code that calls them
// resolves against real bytecode in the fresh chunk
typedef struct PrologueEntry {
    char* name;                         // function or imported module name
    char* source;                       // statement text replayed verbatim
    struct PrologueEntry* next;         // linked list link
} PrologueEntry;

// temporary extraction of the definitions found in one submitted command
typedef struct DefEntry {
    char* name;                         // function or imported module name
    char* source;                       // statement text found in the input
    struct DefEntry* next;              // linked list link
} DefEntry;

// frees a temporary definition list
static void deflist_free(DefEntry* d) {
    while (d) {                         // walk the list
        DefEntry* next = d->next;       // save the link
        free(d->name);                  // free the name
        free(d->source);                // free the source text
        free(d);                        // free the entry
        d = next;                       // advance
    }
}

// releases the prologue list
static void prologue_free(Session* s) {
    PrologueEntry* e = s->prologue;     // list head
    while (e) {                         // walk the list
        PrologueEntry* next = e->next;  // save the link
        free(e->name);                  // free the name
        free(e->source);                // free the source text
        free(e);                        // free the entry
        e = next;                       // advance
    }
    s->prologue = NULL;                 // list is empty now
}

// replaces or appends one prologue entry by name
static void prologue_set(Session* s, const char* name, const char* source) {
    PrologueEntry** slot = &s->prologue;            // walk pointer to pointer
    while (*slot) {                                 // scan the list
        if (strcmp((*slot)->name, name) == 0) {     // same name again
            free((*slot)->source);                  // drop the old source
            (*slot)->source = strdup(source);       // keep the new version
            return;                                 // replacement done
        }
        slot = &(*slot)->next;                      // advance
    }
    PrologueEntry* e = (PrologueEntry*)calloc(1, sizeof(PrologueEntry));
    if (!e) return;                                 // out of memory
    e->name = strdup(name);                         // copy the name
    e->source = strdup(source);                     // copy the source
    if (!e->name || !e->source) {                   // allocation failed
        free(e->name);                              // free whatever landed
        free(e->source);                            // free whatever landed
        free(e);                                    // free the entry
        return;                                     // skip this definition
    }
    *slot = e;                                      // append to the list
}

// true when the name is defined by the temporary list
static bool deflist_has(const DefEntry* d, const char* name) {
    for (; d; d = d->next) {                        // walk the list
        if (strcmp(d->name, name) == 0) return true;  // name found
    }
    return false;                                   // not in the list
}

// builds the source for the next compile: every prologue entry that the
// input does not redefine, followed by the input itself; the caller frees
static char* build_source(Session* s, const char* code, const DefEntry* defs,
                          int* out_prologue_lines) {
    size_t total = strlen(code) + 2;                // input and terminator
    int lines = 0;                                  // prologue line count
    for (PrologueEntry* e = s->prologue; e; e = e->next) {  // measure entries
        if (deflist_has(defs, e->name)) continue;   // redefined: skip it
        total += strlen(e->source) + 1;             // room for the entry
        for (const char* p = e->source; *p; p++) {  // count its lines
            if (*p == '\n') lines++;                // one per newline
        }
    }
    char* out = (char*)malloc(total);               // combined source buffer
    if (!out) return NULL;                          // out of memory
    out[0] = '\0';                                  // start empty
    for (PrologueEntry* e = s->prologue; e; e = e->next) {  // replay entries
        if (deflist_has(defs, e->name)) continue;   // redefined: skip it
        strcat(out, e->source);                     // append the entry text
        if (out[strlen(out) - 1] != '\n') {         // ensure line separation
            strcat(out, "\n");                      // add the newline
        }
    }
    strcat(out, code);                              // the input goes last
    if (out_prologue_lines) *out_prologue_lines = lines;  // report the shift
    return out;                                     // combined source
}

// rewrites "on line N" headers in a captured error text, shifting the line
// numbers down by the prologue length so they match the user's own input
static void adjust_error_lines(char* text, int delta) {
    if (delta <= 0) return;                         // nothing to shift
    const char* marker = " on line ";               // error header marker
    char* p = strstr(text, marker);                 // first occurrence
    while (p) {                                     // rewrite each header
        char* num = p + strlen(marker);             // digits start here
        if (isdigit((unsigned char)*num)) {         // a number follows
            long line = strtol(num, &num, 10);      // parse it
            line -= delta;                          // shift down
            if (line < 1) line = 1;                 // clamp to the input
            char replacement[32];                   // formatted replacement
            snprintf(replacement, sizeof(replacement), " on line %ld:", line);
            size_t prefix = (size_t)(p - text);     // bytes before the marker
            char* close = strchr(p, ':');           // header terminator
            size_t consumed = close ? (size_t)(close - p) + 1 : strlen(p);  // span
            char tail[1024];                        // text after the header
            snprintf(tail, sizeof(tail), "%s", p + consumed);
            snprintf(text + prefix, strlen(text) - prefix, "%s%s",
                     replacement, tail);            // splice the new number
            p = strstr(text + prefix + strlen(replacement), marker);  // next
        } else {
            p = strstr(p + 1, marker);              // not a number: skip it
        }
    }
}

// finds a session global by name, creating it when missing
static SessionGlobal* session_find(Session* s, const char* name) {
    SessionGlobal** slot = &s->globals;         // walk pointer to pointer
    while (*slot) {                             // scan the list
        if (strcmp((*slot)->name, name) == 0) { // name already known
            return *slot;                       // existing entry
        }
        slot = &(*slot)->next;                  // advance
    }
    SessionGlobal* g = (SessionGlobal*)calloc(1, sizeof(SessionGlobal));  // new
    if (!g) return NULL;                        // out of memory
    g->name = strdup(name);                     // copy the name
    if (!g->name) { free(g); return NULL; }     // out of memory
    g->value = MAKE_NONE();                     // start as none
    *slot = g;                                  // append to the list
    return g;                                   // the new entry
}

// releases the globals list and every reference it holds
static void session_free_globals(Session* s) {
    SessionGlobal* g = s->globals;              // list head
    while (g) {                                 // walk the list
        SessionGlobal* next = g->next;          // save the link
        value_decref(g->value);                 // release the held reference
        free(g->name);                          // free the name text
        free(g);                                // free the entry
        g = next;                               // advance
    }
    s->globals = NULL;                          // list is empty now
}

// resets the session like node's .clear: fresh vm and no remembered names
static void session_clear(Session* s) {
    session_free_globals(s);                    // drop all remembered names
    prologue_free(s);                           // drop all replayed definitions
    if (s->vm) vm_destroy(s->vm);               // tear down the interpreter
    s->vm = vm_create("");                      // build a fresh one
    if (s->vm) vm_set_args(s->vm, 0, NULL, false);  // repl runs without args
}

// records a command text for a later .save
static void session_record_line(Session* s, const char* text) {
    if (!text || !text[0]) return;              // skip empty commands
    if (s->line_count == s->line_cap) {         // need more slots
        s->line_cap = s->line_cap ? s->line_cap * 2 : 16;  // double
        s->lines = (char**)realloc(s->lines, sizeof(char*) * s->line_cap);
    }
    s->lines[s->line_count++] = strdup(text);   // store the command
}

// everything a successful compilation produces, freed by cleanup_compile
typedef struct CompileResult {
    Tokenizer* tok;                     // tokenizer instance
    Parser* par;                        // parser instance
    ASTNode* ast;                       // ast root
    CodeGenerator* cg;                  // code generator instance
    BytecodeChunk* chunk;               // generated bytecode
} CompileResult;

// destroys a compile result in reverse creation order
static void cleanup_compile(CompileResult* cr) {
    if (cr->cg) codegen_destroy(cr->cg);        // free the code generator
    if (cr->chunk) bytecode_destroy(cr->chunk); // free the bytecode
    if (cr->ast) ast_free_node(cr->ast);        // free the ast
    if (cr->par) parser_destroy(cr->par);       // free the parser
    if (cr->tok) tokenizer_destroy(cr->tok);    // free the tokenizer
    memset(cr, 0, sizeof(*cr));                 // clear the handles
}

// true when the prologue already provides a definition for the name
static bool prologue_has(const Session* s, const char* name) {
    for (PrologueEntry* e = s->prologue; e; e = e->next) {  // scan entries
        if (strcmp(e->name, name) == 0) return true;  // provided already
    }
    return false;                                // not in the prologue
}

// seeds the parser with every remembered name so they resolve again;
// names that the current input redefines are skipped, and so are names
// that the replayed prologue redeclares when the source contains it
static void session_seed(Session* s, Parser* par, const DefEntry* defs,
                         bool with_prologue) {
    for (SessionGlobal* g = s->globals; g; g = g->next) {  // every name
        if (defs && deflist_has(defs, g->name)) continue;  // input redefines
        if (with_prologue && prologue_has(s, g->name)) continue;  // replayed
        ParserSymbolKind kind = g->kind;        // remember how it was declared
        ValueType vt = TYPE_ANY;                // permissive default for names
        int params = 0;                         // arity for functions
        if (kind == PARSER_SYM_MODULE) {        // modules seed as modules
            vt = TYPE_TABLE;                    // they present as tables
        } else if (kind == PARSER_SYM_FUNCTION) {  // functions keep their kind
            vt = TYPE_FUNCTION;                 // calls validate against it
            params = g->param_count;            // and their arity
        }
        parser_declare_symbol(par, g->name, kind, vt,  // declare it
                              params, 0, 0);
    }
}

// tokenizes, parses, and generates code without printing any errors,
// returns true and fills cr on success, callers must call cleanup_compile;
// defs lists the names the source itself redeclares, they stay unseeded,
// with_prologue tells whether the source already contains the prologue
static bool try_compile(Session* s, const char* code, const DefEntry* defs,
                        bool with_prologue, CompileResult* cr) {
    memset(cr, 0, sizeof(*cr));                 // start with empty handles
    Tokenizer* tok = tokenizer_create(code, "REPL");  // lexer for the input
    if (!tok) return false;                     // allocation failed
    int tcount = 0;                             // token count output
    Token* tokens = tokenizer_tokenize(tok, &tcount);  // run the lexer
    if (!tokens || tokenizer_has_error(tok)) {  // lexical error
        tokenizer_destroy(tok);                 // free the tokenizer
        return false;                           // compilation failed
    }
    Parser* par = parser_create(tokens, tcount, "REPL", code);  // parser
    if (!par) {                                 // allocation failed
        tokenizer_destroy(tok);                 // free the tokenizer
        return false;                           // compilation failed
    }
    session_seed(s, par, defs, with_prologue);   // re-declare known names
    ASTNode* ast = parse_program(par);          // build the ast
    if (!ast || parser_had_errors(par)) {       // syntax error
        parser_destroy(par);                    // free the parser
        tokenizer_destroy(tok);                 // free the tokenizer
        return false;                           // compilation failed
    }
    BytecodeChunk* chunk = bytecode_create();   // fresh bytecode chunk
    CodeGenerator* cg = chunk ? codegen_create(chunk) : NULL;  // code generator
    if (!chunk || !cg || !codegen_generate(cg, ast)) {  // codegen failure
        if (cg) codegen_destroy(cg);            // free the generator
        if (chunk) bytecode_destroy(chunk);     // free the chunk
        ast_free_node(ast);                     // free the ast
        parser_destroy(par);                    // free the parser
        tokenizer_destroy(tok);                 // free the tokenizer
        return false;                           // compilation failed
    }
    cr->tok = tok;                              // hand out every handle
    cr->par = par;                              // parser for symbol harvest
    cr->ast = ast;                              // ast root
    cr->cg = cg;                                // code generator
    cr->chunk = chunk;                          // generated bytecode
    return true;                                // compilation succeeded
}

// copies the values and names of a finished run into the session
static void session_harvest(Session* s, Parser* par, BytecodeChunk* chunk) {
    for (int i = 0; i < par->symbols.count; i++) {      // walk parser symbols
        if (par->symbols.scope_levels[i] != 0) continue; // only top level
        const char* name = par->symbols.names[i];       // symbol name
        if (!name || strncmp(name, "__repl", 6) == 0) continue;  // internals
        SessionGlobal* g = session_find(s, name);       // find or create
        if (!g) continue;                               // out of memory
        ParserSymbolKind kind = par->symbols.kinds[i];  // declared kind
        if (kind == PARSER_SYM_PARAMETER) continue;     // never at top level
        // constants become plain variables: a repl may rebind them again
        g->kind = (kind == PARSER_SYM_CONSTANT) ? PARSER_SYM_VARIABLE : kind;
        g->param_count = par->symbols.param_counts[i];  // arity for functions
    }
    for (int i = 0; i < chunk->global_count; i++) {     // walk chunk globals
        const char* name = chunk->globals[i].name;      // global name
        if (!name || strncmp(name, "__repl", 6) == 0) continue;  // internals
        int idx = chunk->globals[i].index;              // vm slot index
        if (idx < 0 || idx >= s->vm->global_capacity) continue;  // guard
        SessionGlobal* g = session_find(s, name);       // find or create
        if (!g) continue;                               // out of memory
        Value v = s->vm->globals[idx];                  // value left by the run
        value_incref(v);                                // session holds a reference
        value_decref(g->value);                         // release the previous
        g->value = v;                                   // remember the value
        if (g->kind == PARSER_SYM_VARIABLE) {           // default kind when new
            g->kind = IS_FUNCTION(v) ? PARSER_SYM_FUNCTION : PARSER_SYM_VARIABLE;
        }
    }
}

// prints a result value the way node echoes expressions, with colors
static void print_result(VM* vm, BytecodeChunk* chunk, Value v) {
    (void)vm;                                   // vm kept for future formatting
    if (IS_NUMBER(v)) {                         // numbers
        double d = AS_NUMBER(v);                // unpack the double
        fputs(g_color ? COL_YELLOW : "", stdout);  // node colors numbers
        if (d == (long long)d && fabs(d) < 1e15) {
            printf("%.0f", d);                  // integral value
        } else {
            printf("%.17g", d);                 // shortest round trip
        }
        fputs(g_color ? COL_RESET : "", stdout);  // end the color
    } else if (IS_BOOL(v)) {                    // booleans
        fputs(g_color ? COL_YELLOW : "", stdout);  // node colors booleans
        printf("%s", AS_BOOL(v) ? "true" : "false");  // literal text
        fputs(g_color ? COL_RESET : "", stdout);  // end the color
    } else if (IS_NONE(v)) {                    // none
        fputs(g_color ? COL_GREY : "", stdout); // node greys undefined
        printf("none");                         // sinter spells it none
        fputs(g_color ? COL_RESET : "", stdout);  // end the color
    } else if (IS_STRING(v)) {                  // strings
        StringObject* str = AS_STRING(v);       // unpack the string
        fputs(g_color ? COL_GREEN : "", stdout);  // node colors strings
        printf("'%s'", str->chars);             // single quoted like node
        fputs(g_color ? COL_RESET : "", stdout);  // end the color
    } else if (IS_FUNCTION(v)) {                // functions
        int idx = AS_FUNCTION(v);               // function table index
        const char* name = NULL;                // resolved function name
        if (chunk && idx >= 0 && idx < chunk->func_count) {
            name = chunk->functions[idx].name;  // lookup in this chunk
        }
        fputs(g_color ? COL_GREY : "", stdout); // node greys functions
        if (name) printf("[Function: %s]", name);  // named function
        else printf("[Function]");              // anonymous slot
        fputs(g_color ? COL_RESET : "", stdout);  // end the color
    } else if (IS_NAN(v)) {                     // nan payload
        printf("%s", (v & 1) ? "-nan" : "nan"); // sign tagged payload
    } else {
        vm_print_value(v);                      // tables and futures, plain
    }
    printf("\n");                               // one result per line
}

// outcome of one evaluation
typedef enum {
    EVAL_OK,                            // ran without runtime errors
    EVAL_ERROR,                         // failed, errors already printed
    EVAL_EXIT                           // os.exit() was requested
} EvalStatus;

// installs session values into a compiled chunk and runs it on the session vm
static EvalStatus run_compiled(Session* s, CompileResult* cr, bool echo,
                               int* out_exit_code) {
    VM* vm = s->vm;                             // session interpreter
    BytecodeChunk* chunk = cr->chunk;           // compiled program
    EvalStatus status = EVAL_ERROR;             // assume failure
    if (!vm_ensure_globals(vm, chunk->global_count)) {  // grow the slots
        print_error("Failed to allocate globals for REPL input");  // report
        goto done;                              // cleanup and finish
    }
    for (int i = 0; i < vm->global_capacity; i++) {  // reset every slot
        Value old = vm->globals[i];             // previous slot value
        if ((old & QNAN) == QNAN) value_decref(old);  // release its reference
        vm->globals[i] = MAKE_NONE();           // start from none
    }
    for (SessionGlobal* g = s->globals; g; g = g->next) {  // reinstall values
        int idx = bytecode_add_global(chunk, g->name);  // map name to a slot
        if (idx < 0 || idx >= vm->global_capacity) continue;  // defensive
        Value old = vm->globals[idx];           // previous slot value
        vm->globals[idx] = g->value;            // install the remembered value
        if ((g->value & QNAN) == QNAN) value_incref(g->value);  // vm reference
        if ((old & QNAN) == QNAN) value_decref(old);  // release replaced
    }
    vm->preserve_globals = true;                // keep them across vm_execute
    vm->exit_requested = false;                 // clear stale exit requests
    vm->exit_code = 0;                          // and the exit code
    vm_execute(vm, chunk);                      // run the program
    if (vm->exit_requested) {                   // os.exit() inside the input
        *out_exit_code = vm->exit_code;         // propagate its code
        status = EVAL_EXIT;                     // leave the repl
        goto done;                              // cleanup and finish
    }
    if (echo) {                                 // expression echo requested
        int idx = bytecode_get_global(chunk, "__repl_result");  // result slot
        if (idx >= 0 && idx < vm->global_count) {  // slot exists
            Value v = vm->globals[idx];         // the result wrapper table
            if (IS_TABLE(v)) {                  // wrapper stores [1]
                Value out = MAKE_NONE();        // extracted result value
                if (table_get(AS_TABLE(v), MAKE_NUMBER(1), &out)) {
                    print_result(vm, chunk, out);  // print like node
                    value_decref(out);          // release the read reference
                }
            }
        }
    }
    if (!vm->had_error) {                       // keep the state only on success
        session_harvest(s, cr->par, chunk);     // remember names and values
        status = EVAL_OK;                       // ran cleanly
    }
done:
    cleanup_compile(cr);                        // free compile artifacts
    return status;                              // report the outcome
}

// true when the ast is exactly one expression statement, like a call or a
// bare identifier: node echoes the completion value of such input
static bool is_single_expr_stmt(const ASTNode* ast) {
    if (!ast) return false;                     // nothing to inspect
    if (ast->type != AST_PROGRAM) {             // single statement program
        return ast->type == AST_EXPR_STMT;      // is it an expression?
    }
    const ASTNodeList* stmts = ast->block.statements;  // top level statements
    if (!stmts || stmts->count != 1) return false;  // zero or several
    return stmts->nodes[0]->type == AST_EXPR_STMT;  // one lone expression
}

// true when the text contains a line comment outside a string: wrapping it
// in parentheses would swallow the closing paren inside the comment
static bool contains_line_comment(const char* text) {
    char quote = 0;                             // active string quote or zero
    for (const char* p = text; *p; p++) {       // walk the text
        if (quote) {                            // inside a string literal
            if (*p == '\\') {                   // escape sequence
                p++;                            // skip the escaped byte
            } else if (*p == quote) {           // string closes
                quote = 0;                      // back to code
            }
            continue;                           // string bytes are not comments
        }
        if (*p == '"' || *p == '\'') {          // string opens
            quote = *p;                         // remember the quote
        } else if (*p == '/' && p[1] == '/') {  // line comment found
            return true;                        // wrapping would break it
        }
    }
    return false;                               // no comments in the way
}

// true when the name matches one of the standard library modules
static bool is_std_module_name(const char* name, size_t len) {
    for (size_t i = 0; i < sizeof(MODULES) / sizeof(MODULES[0]); i++) {
        if (strlen(MODULES[i]) == len && strncmp(MODULES[i], name, len) == 0) {
            return true;                         // standard library module
        }
    }
    return false;                                // user module or not a module
}

// extracts top-level function declarations and user module imports from the
// submitted text: function spans run from the header line through the last
// indented body line, imports are single lines
static DefEntry* extract_definitions(const char* code) {
    DefEntry* head = NULL;                       // extracted definition list
    DefEntry** tail = &head;                     // append position
    const char* p = code;                        // line scan pointer
    while (p && *p) {                            // one iteration per line
        const char* nl = strchr(p, '\n');        // line end or null
        size_t len = nl ? (size_t)(nl - p) : strlen(p);  // line length
        size_t lead = 0;                         // leading whitespace width
        while (lead < len && (p[lead] == ' ' || p[lead] == '\t')) lead++;
        bool is_func = (lead == 0 && len >= 9 && strncmp(p, "function ", 9) == 0);
        bool is_import = (lead == 0 && len >= 7 && strncmp(p, "import ", 7) == 0);
        const char* span_end = NULL;             // end of the definition span
        const char* name_start = NULL;           // name start inside the line
        size_t name_len = 0;                     // name length
        if (is_func) {                           // function declaration header
            name_start = p + 9;                  // after the keyword
            while (name_start < p + len && *name_start == ' ') name_start++;
            const char* nend = name_start;       // scan the name
            while (nend < p + len &&             // identifier characters
                   (isalnum((unsigned char)*nend) || *nend == '_')) nend++;
            name_len = (size_t)(nend - name_start);
            // the body covers every following blank or indented line and
            // stops before the first column zero non-blank line
            const char* q = nl ? nl + 1 : p + len;  // first body line
            span_end = nl ? nl + 1 : p + len;    // span at least the header
            while (q && *q) {                    // scan the body lines
                const char* qnl = strchr(q, '\n');  // body line end
                size_t qlen = qnl ? (size_t)(qnl - q) : strlen(q);
                size_t qlead = 0;                // body line indentation
                while (qlead < qlen && (q[qlead] == ' ' || q[qlead] == '\t')) qlead++;
                if (qlead < qlen && qlead == 0) break;  // dedent: body over
                if (qlead < qlen) {              // indented body line
                    span_end = qnl ? qnl + 1 : q + qlen;  // extend the span
                }
                q = qnl ? qnl + 1 : q + qlen;    // next body line
            }
        } else if (is_import) {                  // import statement line
            name_start = p + 7;                  // after the keyword
            while (name_start < p + len && *name_start == ' ') name_start++;
            const char* nend = name_start;       // scan the module name
            while (nend < p + len &&             // identifier characters
                   (isalnum((unsigned char)*nend) || *nend == '_')) nend++;
            name_len = (size_t)(nend - name_start);
            if (name_len > 0 && is_std_module_name(name_start, name_len)) {
                name_len = 0;                    // std imports need no replay
            } else {
                // an aliased import binds the alias, not the module name
                const char* rest = nend;         // after the module name
                while (rest < p + len && (*rest == ' ' || *rest == '\t')) rest++;
                if (rest + 2 <= p + len && strncmp(rest, "as", 2) == 0) {
                    const char* ap = rest + 2;   // after the as keyword
                    while (ap < p + len && (*ap == ' ' || *ap == '\t')) ap++;
                    const char* aend = ap;       // scan the alias
                    while (aend < p + len &&
                           (isalnum((unsigned char)*aend) || *aend == '_')) aend++;
                    if (aend > ap) {             // alias found
                        name_start = ap;         // bind by the alias
                        name_len = (size_t)(aend - ap);
                    }
                }
                span_end = nl ? nl + 1 : p + len;  // the import line alone
            }
        }
        if (name_len > 0 && span_end && span_end > p) {  // found a definition
            DefEntry* d = (DefEntry*)calloc(1, sizeof(DefEntry));  // new
            if (d) {                             // allocation worked
                d->name = dup_text(name_start, name_len);  // copy the name
                d->source = dup_text(p, (size_t)(span_end - p));  // and text
                if (d->name && d->source) {      // both copies landed
                    *tail = d;                   // append to the list
                    tail = &d->next;             // advance the tail
                } else {                         // allocation failed
                    free(d->name);               // free whatever landed
                    free(d->source);             // free whatever landed
                    free(d);                     // free the entry
                }
            }
            p = span_end;                        // continue after the span
            continue;                            // next definition
        }
        p = nl ? nl + 1 : p + len;               // next line
    }
    return head;                                 // hand back the list
}

// evaluates one complete command, echoing a trailing expression like node:
// the session prologue is replayed first so earlier definitions resolve,
// and a lone expression is wrapped as __repl_result = (code) for the echo
static EvalStatus session_eval(Session* s, const char* code, int* out_exit_code) {
    DefEntry* defs = extract_definitions(code);  // definitions in this input
    int delta = 0;                               // prologue line number shift
    char* full = build_source(s, code, defs, &delta);  // prologue plus input
    if (!full) {                                 // out of memory
        deflist_free(defs);                      // free the definitions
        return EVAL_ERROR;                       // cannot evaluate
    }
    EvalStatus st = EVAL_ERROR;                  // outcome of this evaluation

    // classification probe on the bare input: a call or lone expression that
    // parses on its own still needs the wrapper to capture its value
    bool echo_expr = false;                      // echo the wrapped value
    CompileResult probe;                         // probe artifacts
    errors_begin_capture();                      // silent classification
    if (try_compile(s, code, defs, false, &probe)) {  // parses standalone
        echo_expr = is_single_expr_stmt(probe.ast) &&  // one expression stmt
                    !contains_line_comment(code);      // wrapper stays safe
        cleanup_compile(&probe);                 // discard the artifacts
    }
    errors_end_capture(false);                   // stay silent

    CompileResult cr;                            // compile artifacts
    errors_begin_capture();                      // silence the diagnostics
    bool ok = try_compile(s, full, defs, true, &cr);  // prologue + input
    if (ok && !echo_expr) {                      // plain program, run as is
        errors_end_capture(false);               // nothing was captured
        st = run_compiled(s, &cr, false, out_exit_code);  // run it
        goto finish;                             // common cleanup path
    }
    if (ok) {                                    // compiled, wrapper comes next
        cleanup_compile(&cr);                    // discard the direct artifacts
    }
    size_t cap_len = 0;                          // captured diagnostic length
    const char* cap = errors_get_captured(&cap_len);  // peek at them
    char* original = ok ? NULL : dup_text(cap, cap_len);  // keep a copy
    errors_end_capture(false);                   // done with the capture

    // wrap attempt: the input lands in __repl_result[1], a reader function
    // references the table through the global so the optimizer keeps the
    // store alive, and its call runs after the assignment
    size_t len = strlen(code);                   // input length
    while (len > 0 && (code[len-1] == '\n' || code[len-1] == '\r' ||
                       code[len-1] == ' ' || code[len-1] == '\t')) {
        len--;                                   // trim trailing whitespace
    }
    size_t prologue_bytes = 0;                   // prologue size to reserve
    for (PrologueEntry* e = s->prologue; e; e = e->next) {  // measure entries
        prologue_bytes += strlen(e->source) + 2; // text plus separator
    }
    char* full_wrap = (char*)malloc(len + prologue_bytes + 128);  // wrap buffer
    if (full_wrap) {                             // allocation worked
        strcpy(full_wrap, "__repl_result = [0]\n"          // wrapper table
               "function __repl_read()\n"                   // reader head
               "    number(__repl_result[1])\n");           // reader body
        for (PrologueEntry* e = s->prologue; e; e = e->next) {  // replay defs
            strcat(full_wrap, e->source);        // append the entry text
            if (full_wrap[strlen(full_wrap)-1] != '\n') {  // ensure newline
                strcat(full_wrap, "\n");        // separator
            }
        }
        strcat(full_wrap, "__repl_result[1] = (");  // assignment target
        strncat(full_wrap, code, len);           // the original input
        strcat(full_wrap, ")\n__repl_read()\n");  // reader call, then end
        errors_begin_capture();                  // silence again
        ok = try_compile(s, full_wrap, NULL, true, &cr);  // wrapped compile
        errors_end_capture(false);               // silent as well
        if (ok) {                                // the input is an expression
            free(original);                      // no diagnostics needed
            original = NULL;                     // clear the pointer
            st = run_compiled(s, &cr, true, out_exit_code);  // run and echo
            free(full_wrap);                     // free the wrapped source
            goto finish;                         // common cleanup path
        }
        free(full_wrap);                         // free the wrapped source
    }

    if (original) {                              // the as-written diagnostics
        if (original[0]) {                       // something was captured
            adjust_error_lines(original, delta); // shift lines to the input
            fwrite(original, 1, strlen(original), stderr);  // replay them
            fflush(stderr);                      // flush before the prompt
        }
        free(original);                          // free the copy
        goto finish;                             // common cleanup path
    }
    // the input compiled as written but the wrapper failed unexpectedly:
    // fall back to running it without the echo
    errors_begin_capture();                      // silence one more probe
    ok = try_compile(s, full, defs, true, &cr);  // recompile as written
    errors_end_capture(false);                   // it worked before
    if (ok) {                                    // it works again
        st = run_compiled(s, &cr, false, out_exit_code);  // no echo
    }

finish:
    if (st == EVAL_OK) {                         // keep definitions that ran
        for (DefEntry* d = defs; d; d = d->next) {  // every definition
            prologue_set(s, d->name, d->source); // replace or append it
        }
    }
    deflist_free(defs);                          // free the temporary list
    free(full);                                  // free the combined source
    return st;                                   // report the outcome
}

// outcome of the input completeness probe
typedef enum {
    INPUT_COMPLETE,                     // ready to evaluate right now
    INPUT_INCOMPLETE,                   // more lines are expected
    INPUT_ERROR                         // broken input, report the errors
} InputStatus;

// cheap scan for obviously unfinished input: open brackets, open strings,
// or a trailing operator or connective word keeps the buffer going
static bool quick_scan_incomplete(const char* text) {
    int depth = 0;                              // bracket nesting depth
    char quote = 0;                             // active string quote or zero
    char last = 0;                              // last non-space byte
    char word[16];                              // trailing identifier
    int word_len = 0;                           // its length
    for (const char* p = text; *p; p++) {       // walk the text
        char c = *p;                            // current byte
        if (quote) {                            // inside a string literal
            if (c == '\\') {                    // escape sequence
                p++;                            // skip the escaped byte
                continue;                       // next byte
            }
            if (c == quote) quote = 0;          // string closes
            continue;                           // bytes do not nest
        }
        if (c == '/' && p[1] == '/') {          // line comment
            while (*p && *p != '\n') p++;       // skip to the end of line
            continue;                           // resume after it
        }
        if (c == '"' || c == '\'') {            // string opens
            quote = c;                          // remember the quote
            last = c;                           // it is also the last byte
            continue;                           // scan inside
        }
        if (c == '(' || c == '[' || c == '{') { // opening bracket
            depth++;                            // nest deeper
        } else if (c == ')' || c == ']' || c == '}') {  // closing bracket
            depth--;                            // nest shallower
        }
        if (c == '\n' || c == '\r') {           // newline resets the word
            word_len = 0;                       // trailing word spans lines? no
        } else if (isalnum((unsigned char)c) || c == '_') {  // word byte
            if (word_len < (int)sizeof(word) - 1) {  // room left
                word[word_len++] = c;           // extend the word
            } else {
                word_len = (int)sizeof(word);   // mark as too long
            }
        } else {
            word_len = 0;                       // word broken by punctuation
        }
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            last = c;                           // remember significant byte
        }
    }
    if (quote) return true;                     // unterminated string
    if (depth > 0) return true;                 // unclosed brackets
    if (strchr("+-*/%,=<>(", last) != NULL) {   // trailing operator
        return true;                            // expression continues
    }
    if (last == '.' || last == '[') return true;  // member access continues
    if (word_len > 0 && word_len < (int)sizeof(word)) {  // trailing word
        word[word_len] = '\0';                  // terminate it
        if (strcmp(word, "and") == 0 ||         // connective keywords keep
            strcmp(word, "or") == 0 ||          // an expression open on
            strcmp(word, "in") == 0 ||          // the next line, like
            strcmp(word, "as") == 0) {          // node's continuation
            return true;                        // keep waiting for input
        }
    }
    return false;                               // nothing obviously open
}

// true when the last non-blank line is indented: its block may still grow
static bool last_line_indented(const char* text) {
    const char* last = NULL;                    // last non-blank line start
    const char* p = text;                       // scan pointer
    while (*p) {                                // walk the lines
        const char* line = p;                   // line start
        const char* nl = strchr(p, '\n');       // line end or null
        const char* end = nl ? nl : p + strlen(p);  // exclusive end
        bool blank = true;                      // assume blank
        for (const char* q = line; q < end; q++) {  // scan the line
            if (*q != ' ' && *q != '\t' && *q != '\r') {  // significant byte
                blank = false;                  // not blank
                break;                          // done scanning
            }
        }
        if (!blank) last = line;                // remember the last real line
        if (!nl) break;                         // no more lines
        p = nl + 1;                             // next line
    }
    if (!last) return false;                    // no real lines at all
    return last[0] == ' ' || last[0] == '\t';   // indented block body
}

// true when the text ends with a blank line: the user closed the block,
// editor text always carries one trailing newline from the last enter
static bool ends_with_blank_line(const char* text) {
    size_t n = strlen(text);                    // total length
    if (n < 2) return false;                    // too short to end blank
    if (text[n-1] != '\n') return false;        // enter has not happened yet
    return text[n-2] == '\n' ||                 // "\n\n": the line was empty
           text[n-2] == '\r';                   // tolerate crlf leftovers
}

// decides whether the buffered input is ready to run, probing silently:
// a padded body line or an expression wrapper both count as "keep waiting"
static InputStatus check_input(Session* s, const char* text) {
    if (quick_scan_incomplete(text)) {          // obviously unfinished
        return INPUT_INCOMPLETE;                // wait for more lines
    }
    DefEntry* defs = extract_definitions(text);  // definitions in the buffer
    char* full = build_source(s, text, defs, NULL);  // prologue plus buffer
    if (!full) {                                // out of memory
        deflist_free(defs);                     // free the definitions
        return INPUT_COMPLETE;                  // let evaluation report it
    }
    CompileResult cr;                           // probe artifacts
    errors_begin_capture();                     // silent probe
    bool ok = try_compile(s, full, defs, true, &cr);  // compile as written?
    errors_end_capture(false);                  // stay silent
    if (ok) {                                   // the program is valid
        cleanup_compile(&cr);                   // discard the artifacts
        free(full);                             // free the combined source
        deflist_free(defs);                     // free the definitions
        if (ends_with_blank_line(text)) {       // blank line closes the block
            return INPUT_COMPLETE;              // evaluate the buffer now
        }
        if (last_line_indented(text)) {         // body line still growing
            return INPUT_INCOMPLETE;            // block may continue
        }
        return INPUT_COMPLETE;                  // evaluate now
    }
    // pad probe: a dummy indented line turns "expected indented block"
    // errors into success exactly when a block header is waiting for a body
    const char* pad = "\n    __repl_pad = none\n";  // synthesized body line
    size_t len = strlen(full) + strlen(pad) + 1;    // combined length
    char* padded = (char*)malloc(len);          // probe buffer
    if (padded) {                               // allocation worked
        snprintf(padded, len, "%s%s", full, pad);  // input plus padding
        errors_begin_capture();                 // silent probe
        ok = try_compile(s, padded, defs, true, &cr);  // body fixes it?
        errors_end_capture(false);              // stay silent
        free(padded);                           // free the probe buffer
        if (ok) {                               // a block body was expected
            cleanup_compile(&cr);               // discard the artifacts
            free(full);                         // free the combined source
            deflist_free(defs);                 // free the definitions
            return INPUT_INCOMPLETE;            // wait for the body
        }
    }
    // wrap probe: a pure expression only compiles when assigned somewhere
    len = strlen(text) + 24;                    // wrapper overhead
    char* wrap = (char*)malloc(len);            // probe buffer
    char* full_wrap = NULL;                     // prologue plus wrapper
    if (wrap) {                                 // allocation worked
        snprintf(wrap, len, "__repl_result = (%s)", text);  // wrapped form
        full_wrap = build_source(s, wrap, NULL, NULL);  // prologue plus it
        errors_begin_capture();                 // silent probe
        ok = full_wrap ? try_compile(s, full_wrap, NULL, true, &cr) : false;  // compiles?
        errors_end_capture(false);              // stay silent
        free(wrap);                             // free the probe wrapper
        free(full_wrap);                        // free the combined probe
        if (ok) {                               // yes: an echo candidate
            cleanup_compile(&cr);               // discard the artifacts
            free(full);                         // free the combined source
            deflist_free(defs);                 // free the definitions
            return INPUT_COMPLETE;              // session_eval will echo it
        }
    }
    free(full);                                 // free the combined source
    deflist_free(defs);                         // free the definitions
    return INPUT_ERROR;                         // real syntax problem
}

// replaces the word before the cursor with the completed candidate
static void apply_completion(Editor* ed, int word_start, const char* cand) {
    char* line = editor_line(ed);               // current line text
    int after = ed->byte_pos;                   // byte after the word
    size_t cand_len = strlen(cand);             // candidate length
    size_t tail_len = strlen(line + after);     // bytes after the cursor
    size_t keep = (size_t)word_start;           // bytes kept before the word
    char* fresh = (char*)malloc(keep + cand_len + tail_len + 1);  // new line
    if (!fresh) return;                         // out of memory
    memcpy(fresh, line, keep);                  // copy the head
    memcpy(fresh + keep, cand, cand_len);       // copy the completion
    memcpy(fresh + keep + cand_len, line + after, tail_len + 1);  // tail
    free(line);                                 // free the old line
    ed->lines[ed->cur] = fresh;                 // install the new line
    ed->byte_pos = (int)(keep + cand_len);      // cursor after the completion
}

// tab completion over keywords, modules, session names, and members
static void do_completion(Editor* ed, Session* s) {
    char* line = editor_line(ed);               // current line text
    int start = ed->byte_pos;                   // scan from the cursor
    while (start > 0 &&                         // walk back over the word
           (isalnum((unsigned char)line[start-1]) || line[start-1] == '_')) {
        start--;                                // include word bytes
    }
    bool member = false;                        // word contains a dot
    int dot = start;                            // dot scan position
    while (dot > 0 && line[dot-1] == '.') {     // include leading dots
        start = dot - 1;                        // word starts before the dot
        dot = start;                            // continue scanning back
        member = true;                          // member completion mode
        while (dot > 0 &&                       // back over the module name
               (isalnum((unsigned char)line[dot-1]) || line[dot-1] == '_')) {
            dot--;                              // include name bytes
        }
    }
    char word[256];                             // the prefix to complete
    int word_len = ed->byte_pos - start;        // prefix length
    if (word_len <= 0 || word_len >= (int)sizeof(word)) {
        printf("\a");                           // nothing under the cursor
        fflush(stdout);                         // ring the bell now
        return;                                 // no completion attempted
    }
    memcpy(word, line + start, (size_t)word_len);  // copy the prefix
    word[word_len] = '\0';                      // terminate it
    const char* cands[256];                     // matching candidates
    int count = 0;                              // number of matches
    if (member) {                               // module member completion
        for (size_t i = 0; i < sizeof(MEMBERS) / sizeof(MEMBERS[0]); i++) {
            if (strncmp(MEMBERS[i], word, (size_t)word_len) == 0) {
                if (count < 256) cands[count++] = MEMBERS[i];  // match
            }
        }
    } else {                                    // plain word completion
        for (size_t i = 0; i < sizeof(KEYWORDS) / sizeof(KEYWORDS[0]); i++) {
            if (strncmp(KEYWORDS[i], word, (size_t)word_len) == 0) {
                if (count < 256) cands[count++] = KEYWORDS[i];  // keyword
            }
        }
        for (size_t i = 0; i < sizeof(MODULES) / sizeof(MODULES[0]); i++) {
            if (strncmp(MODULES[i], word, (size_t)word_len) == 0) {
                if (count < 256) cands[count++] = MODULES[i];   // module
            }
        }
        for (SessionGlobal* g = s->globals; g; g = g->next) {  // session names
            if (strncmp(g->name, "__repl", 6) == 0) continue;  // hide internals
            if (strncmp(g->name, word, (size_t)word_len) == 0) {
                if (count < 256) cands[count++] = g->name;     // remembered
            }
        }
    }
    if (count == 0) {                           // no candidates at all
        printf("\a");                           // ring the bell
        fflush(stdout);                         // push it now
        return;                                 // done
    }
    if (count == 1) {                           // single match completes
        apply_completion(ed, start, cands[0]);  // insert it
        return;                                 // done
    }
    size_t common = strlen(cands[0]);           // common prefix length
    for (int i = 1; i < count; i++) {           // compare all candidates
        size_t j = 0;                           // comparison index
        while (j < common && j < strlen(cands[i]) &&
               cands[i][j] == cands[0][j]) j++;  // equal prefix bytes
        common = j;                             // shrink to the match
    }
    if (common > (size_t)word_len) {            // prefix extends the word
        char prefix[256];                       // common prefix text
        memcpy(prefix, cands[0], common);       // copy the shared bytes
        prefix[common] = '\0';                  // terminate
        apply_completion(ed, start, prefix);    // insert the shared part
        return;                                 // done
    }
    // several candidates share the prefix: list them like a double tab
    int width = 0;                              // widest candidate
    for (int i = 0; i < count; i++) {           // measure them
        int w = (int)strlen(cands[i]);          // candidate width
        if (w > width) width = w;               // track the maximum
    }
    width += 2;                                 // column spacing
    int cols = terminal_width() / width;        // columns that fit
    if (cols < 1) cols = 1;                     // at least one column
    printf("\n");                               // leave the input line
    for (int i = 0; i < count; i++) {           // print the grid
        printf("%-*s", width, cands[i]);        // padded cell
        if ((i + 1) % cols == 0) printf("\n");  // row boundary
    }
    if (count % cols != 0) printf("\n");        // finish the last row
    fflush(stdout);                             // push the list out
}

// built-in dot commands, node's set adapted to sinter
static const struct {
    const char* name;                   // command word after the dot
    const char* help;                   // one line help text
} REPL_COMMANDS[] = {
    {"break",  "Sometimes you get stuck, this gets you out"},
    {"clear",  "Break, and also clear the local context"},
    {"editor", "Enter editor mode"},
    {"exit",   "Exit the REPL"},
    {"help",   "Print this help message"},
    {"load",   "Load Sinter code from a file into the REPL session"},
    {"save",   "Save all evaluated commands in this REPL session to a file"},
};

// running state of the whole read-eval-print loop
struct ReplState {
    Editor ed;                          // multi-line command editor
    History h;                          // command history
    Session s;                          // persistent interpreter session
    bool editor_mode;                   // .editor is collecting a program
    bool loading;                       // .load is feeding input right now
    bool done;                          // leave the main loop
    int nav;                            // history navigation index, -1 inactive
    char* nav_saved;                    // in-progress text saved while browsing
    int exit_code;                      // propagated os.exit() code
};

// interactive ctrl+R history search, returns true when a match was accepted
static bool reverse_search(ReplState* st) {
    History* h = &st->h;                        // history shortcut
    Editor* ed = &st->ed;                       // editor shortcut
    char query[MAX_LINE];                       // search text
    query[0] = '\0';                            // starts empty
    int match = -1;                             // current history index
    int prev_rows = 1;                          // rows the search line occupies
    if (ed->anchor_rows > 0) {                  // climb to the doc start row
        printf("\033[%dA", ed->anchor_rows);    // move up to it
    }
    printf("\r\033[J");                         // clear the doc region
    for (;;) {                                  // search interaction loop
        const char* shown = "";                 // default when nothing matches
        if (match >= 0 && match < h->count) {   // have a current match
            shown = h->entries[match];          // show the matched entry
        }
        if (prev_rows > 1) {                    // search line wrapped earlier
            printf("\033[%dA", prev_rows - 1);  // climb to its start row
        }
        printf("\r\033[J(reverse-i-search)'%s': ", query);  // search prompt
        fputs(shown, stdout);                   // plain text, colors off
        int width = terminal_width();           // terminal columns
        if (width < 10) width = 10;             // sanity floor
        int cells = (int)strlen(query) + display_width(shown, (int)strlen(shown)) + 21;
        prev_rows = 1 + (cells > 0 ? (cells - 1) / width : 0);  // wrapped rows
        fflush(stdout);                         // push the line out
        int k = read_key();                     // next key
        if (k == KEY_EOF || k == 3 || k == 4 || k == 26) {  // exit keys
            ed->anchor_rows = prev_rows - 1;    // search line start anchor
            st->done = true;                    // leave the repl right now
            st->exit_code = 0;                  // clean exit code
            return false;                       // no match accepted
        }
        if (k == 27) {                          // esc only cancels the search
            ed->anchor_rows = prev_rows - 1;    // search line start anchor
            return false;                       // cancel the search
        }
        if (k == '\r' || k == '\n') {           // enter accepts the match
            ed->anchor_rows = prev_rows - 1;    // search line start anchor
            if (match >= 0 && match < h->count) {
                editor_set_text(ed, h->entries[match]);  // load into the editor
            }
            return match >= 0;                  // accepted only with a match
        }
        if (k == 127 || k == 8) {               // backspace shrinks the query
            size_t len = strlen(query);         // current query length
            if (len > 0) {                      // something to remove
                len--;                          // drop the last byte
                while (len > 0 &&               // settle on a char start
                       ((unsigned char)query[len] & 0xC0) == 0x80) len--;
                query[len] = '\0';              // truncate
            }
            match = -1;                         // invalidate the match
        } else if (k == 18) {                   // ctrl+R again: older match
            int start = (match >= 0) ? match - 1 : h->count - 1;  // scan start
            for (int i = start; i >= 0; i--) {  // walk history backwards
                if (strstr(h->entries[i], query) != NULL) {  // query substring
                    match = i;                  // remember the hit
                    break;                      // stop at the newest older hit
                }
            }
        } else if (k >= 32 && k < 127) {        // printable query character
            size_t len = strlen(query);         // current length
            if (len + 1 < sizeof(query)) {      // room for one more
                query[len++] = (char)k;         // append it
                query[len] = '\0';              // terminate
            }
            match = -1;                         // invalidate the match
        }
        if (match < 0 && query[0]) {            // query changed, re-search
            for (int i = h->count - 1; i >= 0; i--) {  // newest match wins
                if (strstr(h->entries[i], query) != NULL) {  // substring hit
                    match = i;                  // remember it
                    break;                      // stop
                }
            }
        }
        if (!query[0]) match = -1;              // empty query matches nothing
    }
}

static void handle_enter(ReplState* st);                    // forward
static bool run_dot_command(ReplState* st, const char* line);  // forward

// cancels history navigation and restores nothing
static void nav_cancel(ReplState* st) {
    free(st->nav_saved);                 // drop the saved draft
    st->nav_saved = NULL;                // clear the pointer
    st->nav = -1;                        // navigation off
}

// recalls a history entry into the editor
static void history_recall(ReplState* st, int idx) {
    if (idx >= 0 && idx < st->h.count) { // index in range
        editor_set_text(&st->ed, st->h.entries[idx]);  // load the command
    }
}

// arrow up: move inside the document, or browse older history
static void history_up(ReplState* st) {
    Editor* ed = &st->ed;                // editor shortcut
    if (ed->cur > 0) {                   // still lines above in the document
        ed->cur--;                       // one line up
        ed->byte_pos = (int)strlen(ed->lines[ed->cur]);  // end of that line
        return;                          // done
    }
    if (st->h.count == 0) {              // no history to browse
        printf("\a");                    // ring the bell
        return;                          // done
    }
    if (st->nav < 0) {                   // navigation starts now
        char text[MAX_INPUT];            // current draft text
        editor_get_text(ed, text, sizeof(text));  // snapshot it
        st->nav_saved = strdup(text);    // keep it for the way back
        st->nav = st->h.count;           // position after the newest entry
    }
    if (st->nav > 0) {                   // an older entry exists
        st->nav--;                       // step to it
        history_recall(st, st->nav);     // show it
    } else {
        printf("\a");                    // already at the oldest entry
    }
}

// arrow down: move inside the document, or browse newer history
static void history_down(ReplState* st) {
    Editor* ed = &st->ed;                // editor shortcut
    if (ed->cur < ed->line_count - 1) {  // still lines below in the document
        ed->cur++;                       // one line down
        ed->byte_pos = 0;                // start of that line
        return;                          // done
    }
    if (st->nav < 0) {                   // not navigating history
        printf("\a");                    // ring the bell
        return;                          // done
    }
    st->nav++;                           // step toward newer entries
    if (st->nav >= st->h.count) {        // stepped past the newest entry
        editor_set_text(ed, st->nav_saved ? st->nav_saved : "");  // restore
        nav_cancel(st);                  // navigation ends
    } else {
        history_recall(st, st->nav);     // show the newer entry
    }
}

// submits the current document text: history, session lines, evaluation
static void finalize_submission(ReplState* st, const char* text) {
    printf("\n");                       // leave the submitted line behind
    session_record_line(&st->s, text);   // remember for .save
    history_add(&st->h, text);           // remember for arrow keys
    int code = 0;                        // os.exit() code when requested
    EvalStatus es = session_eval(&st->s, text, &code);  // run it
    if (es == EVAL_EXIT) {               // os.exit() ends the session
        st->done = true;                 // leave the loop
        st->exit_code = code;            // with its code
    }
    editor_reset(&st->ed);               // clear the document
    editor_set_text(&st->ed, "");        // one fresh empty line
    st->ed.anchor_rows = 0;              // the prompt follows fresh output
    editor_render(&st->ed, "> ", "... "); // fresh prompt
}

// enter pressed: dot command, continuation, or a full submission
static void handle_enter(ReplState* st) {
    Editor* ed = &st->ed;                // editor shortcut
    if (st->editor_mode) {               // .editor collects raw lines
        editor_newline(ed);              // just add the line
        editor_render(ed, "", "");       // no prompts in editor mode
        return;                          // no evaluation yet
    }
    if (ed->line_count == 1) {           // fresh single line prompt
        const char* t = ed->lines[0];    // line text
        while (*t == ' ' || *t == '\t') t++;  // skip leading spaces
        if (t[0] == '.') {               // dot command candidate
            printf("\n");               // leave the command line behind
            bool exit_req = run_dot_command(st, t);  // dispatch it
            nav_cancel(st);              // stop any navigation
            editor_reset(ed);            // clear the line
            editor_set_text(ed, "");     // one fresh empty line
            ed->anchor_rows = 0;         // output may have scrolled
            if (exit_req) {              // .exit requested
                st->done = true;         // leave the loop
                return;                  // no prompt redraw
            }
            editor_render(ed, "> ", "... ");  // fresh prompt
            return;                      // done
        }
    }
    char text[MAX_INPUT];                // joined document text
    editor_get_text(ed, text, sizeof(text));  // lines joined with \n
    bool blank = true;                   // assume the text is blank
    for (const char* p = text; *p; p++) {  // scan for anything significant
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            blank = false;               // found real content
            break;                       // stop scanning
        }
    }
    if (blank && ed->line_count == 1) {  // empty line on a fresh prompt
        printf("\n");                   // keep the prompt line in scrollback
        nav_cancel(st);                  // stop any navigation
        editor_reset(ed);                // clear the line
        editor_set_text(ed, "");         // one fresh empty line
        ed->anchor_rows = 0;             // the prompt starts on a new row
        editor_render(ed, "> ", "... "); // fresh prompt
        return;                          // nothing evaluated
    }
    nav_cancel(st);                      // submitting stops navigation
    InputStatus status = check_input(&st->s, text);  // completeness probe
    if (status == INPUT_INCOMPLETE) {    // more input expected
        editor_newline(ed);              // open the next line
        editor_render(ed, "> ", "... "); // continuation prompt
        return;                          // wait for the body
    }
    finalize_submission(st, text);       // complete or broken: evaluate
}

// ctrl+C: exit the repl right now, no questions asked
static void handle_ctrl_c(ReplState* st) {
    st->done = true;                     // leave the loop immediately
    st->exit_code = 0;                   // clean exit code
}

// ctrl+D: exit the repl right now, except in editor mode where it
// finishes the buffered program as the .editor message promises
static void handle_ctrl_d(ReplState* st) {
    Editor* ed = &st->ed;                // editor shortcut
    if (st->editor_mode) {               // .editor finishes on ctrl+D
        st->editor_mode = false;         // back to normal mode
        char text[MAX_INPUT];            // collected program text
        editor_get_text(ed, text, sizeof(text));  // join the lines
        finalize_submission(st, text);   // evaluate all of it
        return;                          // done
    }
    st->done = true;                     // leave the loop immediately
    st->exit_code = 0;                   // clean exit code
}

// executes one dot command, returns true when the repl should exit
static bool run_dot_command(ReplState* st, const char* line) {
    char name[32];                       // command word after the dot
    size_t ni = 0;                       // name length
    const char* p = line + 1;            // skip the leading dot
    while (*p && *p != ' ' && *p != '\t' && ni < sizeof(name) - 1) {
        name[ni++] = *p++;               // copy the command word
    }
    name[ni] = '\0';                     // terminate it
    while (*p == ' ' || *p == '\t') p++; // skip argument separators
    const char* arg = p;                 // remaining argument text
    if (strcmp(name, "help") == 0) {     // list every command
        size_t longest = 0;              // widest command name
        for (size_t i = 0; i < sizeof(REPL_COMMANDS) / sizeof(REPL_COMMANDS[0]); i++) {
            size_t l = strlen(REPL_COMMANDS[i].name);  // this name's length
            if (l > longest) longest = l;  // track the maximum
        }
        for (size_t i = 0; i < sizeof(REPL_COMMANDS) / sizeof(REPL_COMMANDS[0]); i++) {
            printf(".%s", REPL_COMMANDS[i].name);     // command name
            for (size_t pad = strlen(REPL_COMMANDS[i].name); pad < longest + 3; pad++) {
                putchar(' ');                         // aligned help column
            }
            printf("%s\n", REPL_COMMANDS[i].help);    // help text
        }
        printf("\nPress Ctrl+C, Ctrl+Z, or Ctrl+D to exit the REPL\n");
        return false;                   // keep running
    }
    if (strcmp(name, "break") == 0) {   // discard the buffered command
        return false;                   // caller already reset the editor
    }
    if (strcmp(name, "clear") == 0) {   // reset the whole session
        printf("Clearing context...\n");
        session_clear(&st->s);          // fresh vm and no globals
        return false;                   // keep running
    }
    if (strcmp(name, "editor") == 0) {  // start editor mode
        st->editor_mode = true;         // collect lines until ctrl+D
        printf("// Entering editor mode (Ctrl+D to finish, Ctrl+C to exit)\n");
        return false;                   // keep running
    }
    if (strcmp(name, "exit") == 0) {    // leave the repl
        return true;                    // caller exits cleanly
    }
    if (strcmp(name, "save") == 0) {    // write the session lines out
        if (!arg[0]) {                  // missing file argument
            printf("Failed to save: no file specified\n");
            return false;               // keep running
        }
        FILE* f = fopen(arg, "w");      // open the target file
        if (!f) {                       // cannot write there
            printf("Failed to save: %s\n", arg);
            return false;               // keep running
        }
        for (int i = 0; i < st->s.line_count; i++) {  // every recorded command
            fprintf(f, "%s\n", st->s.lines[i]);       // one per line
        }
        fclose(f);                      // flush and release
        printf("Session saved to: %s\n", arg);
        return false;                   // keep running
    }
    if (strcmp(name, "load") == 0) {    // replay a file into the session
        if (!arg[0]) {                  // missing file argument
            printf("Failed to load: no file specified\n");
            return false;               // keep running
        }
        if (st->loading) {              // nested .load would recurse forever
            printf("Failed to load: already loading a file\n");
            return false;               // keep running
        }
        FILE* f = fopen(arg, "r");      // open the source file
        if (!f) {                       // cannot read there
            printf("Failed to load: %s\n", arg);
            return false;               // keep running
        }
        st->loading = true;             // guard against nested loads
        char ln[MAX_LINE];              // one file line
        while (fgets(ln, sizeof(ln), f)) {  // read every line
            size_t n = strlen(ln);      // line length
            while (n > 0 && (ln[n-1] == '\n' || ln[n-1] == '\r')) ln[--n] = '\0';
            editor_insert(&st->ed, ln, n);  // type it into the editor
            handle_enter(st);           // and press enter for it
            if (st->done) break;        // os.exit inside the loaded code
        }
        fclose(f);                      // release the file
        st->loading = false;            // lift the guard
        return false;                   // keep running
    }
    printf("Invalid REPL keyword\n");   // unknown dot command
    return false;                       // keep running
}

// sets the exit flag on external termination signals
static __attribute__((unused)) void signal_handler(int sig) {
    (void)sig;                           // unused parameter
    g_should_exit = 1;                   // request a clean exit
}

static void setup_signals(void) {
#ifndef _WIN32
    struct sigaction sa;                 // signal action struct
    memset(&sa, 0, sizeof(sa));          // zero initialize
    sa.sa_handler = signal_handler;      // set handler
    sigemptyset(&sa.sa_mask);            // clear signal mask
    sa.sa_flags = 0;                     // no flags
    sigaction(SIGINT, &sa, NULL);        // external ctrl+c style kill
    sigaction(SIGTSTP, &sa, NULL);       // external suspend request
#endif
}

// decides whether colors are safe on this terminal
static bool detect_color(void) {
    const char* no_color = getenv("NO_COLOR");  // explicit opt out
    if (no_color && no_color[0]) return false;  // respect it
    const char* term = getenv("TERM");          // terminal type
    if (term && strcmp(term, "dumb") == 0) return false;  // dumb terminal
    return REPL_ISATTY();                       // colors need a real tty
}

// runs the interactive read-eval-print loop, node look and feel
int repl_run(void) {
    setup_signals();                     // catch external signals
    g_color = detect_color();            // color support for this terminal
    ReplState st;                        // whole loop state
    memset(&st, 0, sizeof(st));          // zero it out
    st.nav = -1;                         // history navigation off
    history_load(&st.h);                 // persisted commands
    st.s.vm = vm_create("");             // one vm for the whole session
    if (st.s.vm) vm_set_args(st.s.vm, 0, NULL, false);  // repl has no args
    editor_set_text(&st.ed, "");         // one empty line to start

    printf("Welcome to Sinter %s.\n", SINTER_REPL_VERSION);  // node style banner
    printf("Type \".help\" for more information.\n");

    terminal_enable_raw_mode();          // character by character input
    editor_render(&st.ed, "> ", "... "); // first prompt

    while (!st.done && !g_should_exit) { // main input loop
        int k = read_key();              // one key press
        if (k == 0) continue;            // ignored or ambiguous sequence
        if (k == KEY_EOF) {              // input closed: exit right now
            st.done = true;              // leave the loop
            st.exit_code = 0;            // clean exit code
            continue;                    // next key
        }
        switch (k) {                     // dispatch the key
            case '\r':                   // enter
            case '\n':
                handle_enter(&st);       // submit or continue
                break;                   // done
            case 127:                    // backspace
            case 8:
                nav_cancel(&st);         // editing leaves navigation
                if (editor_backspace(&st.ed)) {
                    editor_render(&st.ed, st.editor_mode ? "" : "> ",
                                  st.editor_mode ? "" : "... ");
                }
                break;                   // done
            case '\t':                   // tab completion
                do_completion(&st.ed, &st.s);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 3:                      // ctrl+C exits now
            case 26:                     // ctrl+Z exits now
                handle_ctrl_c(&st);      // immediate clean exit
                break;                   // done
            case 4:                      // ctrl+D exits, finishes in editor
                handle_ctrl_d(&st);      // immediate exit or submit
                break;                   // done
            case 1:                      // ctrl+A: line start
                editor_home(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 5:                      // ctrl+E: line end
                editor_end(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 2:                      // ctrl+B: left
                editor_left(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 6:                      // ctrl+F: right
                editor_right(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 11:                     // ctrl+K: kill to line end
                nav_cancel(&st);
                editor_kill_to_end(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 12:                     // ctrl+L: clear the screen
                printf("\033[2J\033[H");
                st.ed.anchor_rows = 0;   // the doc starts at the screen top
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 14:                     // ctrl+N: newer history
                history_down(&st);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 16:                     // ctrl+P: older history
                history_up(&st);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 18:                     // ctrl+R: reverse search
                reverse_search(&st);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 21:                     // ctrl+U: kill to line start
                nav_cancel(&st);
                editor_kill_to_start(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case 23:                     // ctrl+W: kill the word left
                nav_cancel(&st);
                editor_kill_word(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_UP:                 // arrow up
                history_up(&st);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_DOWN:               // arrow down
                history_down(&st);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_LEFT:               // arrow left
                editor_left(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_RIGHT:              // arrow right
                editor_right(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_HOME:               // home
                editor_home(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_END:                // end
                editor_end(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_DELETE:             // forward delete
                nav_cancel(&st);
                editor_delete(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_WORD_LEFT:          // word left
                editor_word_left(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_WORD_RIGHT:         // word right
                editor_word_right(&st.ed);
                editor_render(&st.ed, st.editor_mode ? "" : "> ",
                              st.editor_mode ? "" : "... ");
                break;                   // done
            case KEY_ESC:                // lone escape: ignored
                break;                   // done
            default:
                if (k >= 32 && k < 127) {  // printable ascii
                    nav_cancel(&st);     // editing leaves navigation
                    char c = (char)k;    // one byte
                    editor_insert(&st.ed, &c, 1);  // insert it
                    editor_render(&st.ed, st.editor_mode ? "" : "> ",
                                  st.editor_mode ? "" : "... ");
                } else if (k >= 0x80) {  // utf-8 lead byte
                    nav_cancel(&st);     // editing leaves navigation
                    read_and_insert_utf8(&st.ed, (unsigned char)k);
                    editor_render(&st.ed, st.editor_mode ? "" : "> ",
                                  st.editor_mode ? "" : "... ");
                }
                break;                   // done
        }
    }

    terminal_disable_raw_mode();         // restore the terminal
    printf("\n");                        // leave the line tidy
    history_save(&st.h);                 // persist history
    history_free(&st.h);                 // free the entries
    nav_cancel(&st);                     // free the saved draft
    session_free_globals(&st.s);         // release session references
    if (st.s.vm) vm_destroy(st.s.vm);    // tear down the interpreter
    for (int i = 0; i < st.s.line_count; i++) free(st.s.lines[i]);  // .save lines
    free(st.s.lines);                    // free the line array
    for (int i = 0; i < st.ed.line_count; i++) free(st.ed.lines[i]);  // editor
    free(st.ed.lines);                   // free the line array
    return st.exit_code;                 // 0 clean, or an os.exit() code
}



