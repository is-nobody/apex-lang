// source/core/parser.c
// Implementation of Parser for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "parser.h"
#include "execute.h"
#include "error.h"
#include "tokenizer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <limits.h>

#ifdef _WIN32
    #include <io.h>
    #include <windows.h>   // InitOnceExecuteOnce for the builtin-hash init
    #ifndef F_OK
        #define F_OK 0
    #endif
    #ifndef PATH_MAX
        #define PATH_MAX 4096
    #endif
#else
    #include <unistd.h>
    #include <pthread.h>   // pthread_once for the builtin-hash init
    #ifndef PATH_MAX
        #define PATH_MAX 4096
    #endif
#endif

#define MAX_EXPR_DEPTH 256   // cap on expression nesting to prevent stack exhaustion
#define MAX_CHAIN_DEPTH 512  // cap on single-level operator and else-if chains
#define MAX_CASE_PATTERNS 64 // cap on 'or' alternatives in a single match case

static Token* current_token(Parser* parser);                         // get current token without consuming
static ASTNode* parse_statement(Parser* parser);                     // parse a single statement
static ASTNode* parse_expression(Parser* parser);                    // parse expression using Pratt
static ASTNode* parse_block(Parser* parser, bool require_indent, const char* after_keyword);  // parse indented block
static ASTNode* parse_string_expression(Parser* parser, const char* expr_str, int line, int column);  // parse interpolated expr
static ValueType infer_expression_type(Parser* parser, ASTNode* node);  // type inference for expression
static int symbol_index_recursive(Parser* parser, const char* name);    // find symbol in any scope
static const char* binary_op_name(SinterTokenType op);                    // get string name for binary op
static ASTNode* parse_call(Parser* parser, ASTNode* callee);            // parse function call
static void parser_check_condition(Parser* parser, ASTNode* condition, const char* context);  // validate condition
static ASTNode* parse_match_statement(Parser* parser);                   // parse match/case statement

// djb2 hash function for fast string lookup in symbol hash table
static unsigned int hash_string_parser(const char* str) {
    unsigned int hash = 5381;                      // djb2 initial seed
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + c;           // hash * 33 + char
    }
    return hash;                                   // return computed hash
}

// initializes the string arena for symbol name allocation
static void arena_init(StringArena* arena) {
    arena->first = NULL;                           // no blocks yet
    arena->current = NULL;                         // no current block
}

// creates a new arena block with the given capacity
static StringArenaBlock* arena_new_block(size_t capacity) {
    StringArenaBlock* block = (StringArenaBlock*)malloc(sizeof(StringArenaBlock));  // allocate block struct
    block->data = (char*)malloc(capacity);         // allocate block buffer
    block->used = 0;                               // nothing used yet
    block->capacity = capacity;                    // store capacity
    block->next = NULL;                            // no next block yet
    return block;                                  // return new block
}

// duplicates a string into the arena, allocating new blocks as needed
static char* arena_strdup(StringArena* arena, const char* str) {
    size_t len = strlen(str) + 1;                  // include null terminator
    
    if (!arena->first) {                           // no blocks allocated yet
        arena->first = arena_new_block(64 * 1024); // create first 64KB block
        arena->current = arena->first;             // use it as current
    }
    
    if (arena->current->used + len > arena->current->capacity) {  // not enough space in current block
        size_t new_capacity = 64 * 1024;           // default new block size
        if (len > new_capacity) {                  // string larger than default block
            new_capacity = len;                    // ensure block is big enough
        }
        arena->current->next = arena_new_block(new_capacity);  // link new block
        arena->current = arena->current->next;     // use new block as current
    }
    
    char* result = arena->current->data + arena->current->used;  // allocate from current block
    memcpy(result, str, len);                      // copy string into block
    arena->current->used += len;                   // advance used pointer
    return result;                                 // return allocated string (stable pointer)
}

// frees all arena blocks and resets the arena
static void arena_destroy(StringArena* arena) {
    StringArenaBlock* block = arena->first;        // start with first block
    while (block) {                                // iterate all blocks
        StringArenaBlock* next = block->next;      // save next block before freeing
        free(block->data);                         // free block buffer
        free(block);                               // free block struct
        block = next;                              // move to next block
    }
    arena->first = NULL;                           // clear first pointer
    arena->current = NULL;                         // clear current pointer
}

// allocates a hash entry from the pool, creating new pool if needed
static SymbolHashEntry* pool_alloc(Parser* parser) {
    HashEntryPool* pool = parser->symbols.entry_pool;  // get current pool
    if (!pool || pool->count >= 1024) {            // no pool or full
        HashEntryPool* new_pool = (HashEntryPool*)malloc(sizeof(HashEntryPool));  // create new pool
        new_pool->count = 0;                       // reset count
        new_pool->next = pool;                     // link to previous pool
        parser->symbols.entry_pool = new_pool;     // set as current pool
        pool = new_pool;                           // use new pool
    }
    return &pool->entries[pool->count++];          // return next free entry
}

// frees all hash entry pools
static void pool_destroy(HashEntryPool* pool) {
    while (pool) {                                 // iterate all pools
        HashEntryPool* next = pool->next;          // save next pool
        free(pool);                                // free current pool
        pool = next;                               // move to next
    }
}

// resolves a path to its canonical absolute form so two spellings of the same file
static void canonicalize_module_path(const char* in, char* out, size_t out_size) {
    if (!out || out_size == 0) return;
#ifdef _WIN32
    if (_fullpath(out, in, out_size) != NULL) return;
#else
    if (realpath(in, out) != NULL) return;
#endif
    out[out_size - 1] = '\0';
    size_t in_len = strlen(in);
    if (in_len >= out_size) in_len = out_size - 1;
    memcpy(out, in, in_len);
    out[in_len] = '\0';
}

// frees a module cache and every entry inside it
static void module_cache_destroy(ModuleCache* cache) {
    if (!cache) return;
    CachedModule* m = cache->head;
    while (m) {
        CachedModule* next_m = m->next;
        CachedModuleSymbol* s = m->symbols;
        while (s) {
            CachedModuleSymbol* next_s = s->next;
            free(s->name);
            free(s);
            s = next_s;
        }
        free(m->canonical_path);
        free(m);
        m = next_m;
    }
    free(cache);
}

// finds a module entry by canonical path, or NULL
static CachedModule* module_cache_find(ModuleCache* cache, const char* canonical) {
    if (!cache || !canonical) return NULL;
    for (CachedModule* m = cache->head; m; m = m->next) {
        if (strcmp(m->canonical_path, canonical) == 0) return m;
    }
    return NULL;
}

// inserts a fresh in-progress entry, returns it (or NULL on OOM)
static CachedModule* module_cache_insert(ModuleCache* cache, const char* canonical) {
    if (!cache) return NULL;
    CachedModule* m = (CachedModule*)calloc(1, sizeof(CachedModule));
    if (!m) return NULL;
    m->canonical_path = strdup(canonical);
    if (!m->canonical_path) { free(m); return NULL; }
    m->state = 0;                                  // in progress
    m->symbols = NULL;
    m->next = cache->head;
    cache->head = m;
    return m;
}

// helper for counting utf-8 characters in a string
static size_t utf8_char_len(const char* s) {
    if (!s) return 0;                              // null string, zero length
    size_t len = 0;                                // character counter
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x80) s += 1;                      // ascii: 1 byte
        else if ((c & 0xE0) == 0xC0) s += 2;       // 2-byte utf-8
        else if ((c & 0xF0) == 0xE0) s += 3;       // 3-byte utf-8
        else if ((c & 0xF8) == 0xF0) s += 4;       // 4-byte utf-8
        else s += 1;                               // invalid, skip one
        len++;
    }
    return len;                                    // return character count
}

// estimates the source length of a node for error reporting (in characters)
static int get_node_len(ASTNode* node) {
    if (!node) return 1;                           // null node, default length
    switch (node->type) {
        case AST_LITERAL_STRING:
            if (node->literal_string.string_value) {
                return (int)strlen(node->literal_string.string_value) + 2;  // quotes + content
            }
            return 2;                               // empty string
        case AST_LITERAL_NONE:
            return 4;                               // "none"
        case AST_IDENTIFIER:
            return (int)utf8_char_len(node->identifier.name);  // identifier length
        case AST_LITERAL_BOOL:
            return node->literal_bool.bool_value ? 4 : 5;  // "true" or "false"
        case AST_LITERAL_NUMBER: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%g", node->literal_number.number_value);
            return (int)utf8_char_len(buf);        // formatted number length
        }
        case AST_BINARY: {
            int left_len = get_node_len(node->binary.left);
            int right_len = get_node_len(node->binary.right);
            const char* op_str = binary_op_name(node->binary.op);
            return left_len + (int)utf8_char_len(op_str) + right_len + 2;  // left + op + right + spaces
        }
        case AST_UNARY:
            return get_node_len(node->unary.operand) + 1;  // minus + operand
        case AST_AWAIT:
            return get_node_len(node->await_expr.expression) + 6;  // "await " + operand
        case AST_CALL:
            return get_node_len(node->call.callee);  // function name length
        case AST_INDEX_ACCESS: {
            if (node->access.member->type == AST_IDENTIFIER) {
                return get_node_len(node->access.object) + 1 + get_node_len(node->access.member);  // obj + . + member
            }
            return get_node_len(node->access.object) + get_node_len(node->access.member) + 2;  // obj + [ + member + ]
        }
        case AST_TABLE_LITERAL: {
            int len = 2;                           // '[' and ']'
            for (int i = 0; i < node->table_literal.items->count; i++) {
                if (i > 0) len += 2;               // comma and space
                len += get_node_len(node->table_literal.items->nodes[i]);
            }
            for (int i = 0; i < node->table_literal.key_values->count; i++) {
                if (i > 0 || node->table_literal.items->count > 0) len += 2;  // comma and space
                ASTNode* kv = node->table_literal.key_values->nodes[i];
                len += get_node_len(kv->binary.left) + 3 + get_node_len(kv->binary.right);  // key + " = " + value
            }
            return len;
        }
        case AST_STRING_INTERP: {
            int len = 2;                           // quotes
            for (int i = 0; i < node->string_interp.parts->count; i++) {
                len += get_node_len(node->string_interp.parts->nodes[i]);
            }
            return len;
        }
        default:
            return 1;                              // unknown type, default
    }
}

// built-in function signatures for argument count and type validation
typedef struct {
    const char* name;                              // function name
    int min_args;                                  // minimum required arguments
    int max_args;                                  // maximum allowed arguments
    ValueType arg_type;                            // expected argument type
} BuiltinSig;

static const BuiltinSig BUILTINS[] = {
    {"os.output",            1, 1, TYPE_ANY}, {"os.input",            1, 1, TYPE_ANY},
    {"os.wait",           1, 1, TYPE_NUMBER}, {"os.exit",          1, 1, TYPE_NUMBER},
    {"os.current_folder",    0, 0, TYPE_ANY}, {"os.change_folder", 1, 1, TYPE_STRING},
    {"os.terminate",      1, 1, TYPE_NUMBER}, {"os.execute",       1, 1, TYPE_STRING},
    {"os.read",           1, 1, TYPE_STRING}, {"os.write",         2, 2, TYPE_STRING},
    {"os.append",         2, 2, TYPE_STRING}, {"os.exists",        1, 1, TYPE_STRING},
    {"os.is_file",        1, 1, TYPE_STRING}, {"os.is_folder",     1, 1, TYPE_STRING},
    {"os.size",           1, 1, TYPE_STRING}, {"os.create_file",   1, 1, TYPE_STRING},
    {"os.create_folder",  1, 1, TYPE_STRING}, {"os.delete",        1, 1, TYPE_STRING},
    {"os.rename",         2, 2, TYPE_STRING}, {"os.move",          2, 2, TYPE_STRING},
    {"os.copy",           2, 2, TYPE_STRING}, {"os.list_folder",   0, 1, TYPE_STRING},
    {"os.parent_folder",  1, 1, TYPE_STRING}, {"os.access",        2, 2, TYPE_STRING},
    {"os.args",              0, 0, TYPE_ANY}, {"os.print",            1, 1, TYPE_ANY},
    {"os.input_hidden",      1, 1, TYPE_ANY},

    {"sys.platform",   0, 0, TYPE_ANY}, {"sys.architecture",    0, 0, TYPE_ANY},
    {"sys.host",       0, 0, TYPE_ANY}, {"sys.user",            0, 0, TYPE_ANY},
    {"sys.home",       0, 0, TYPE_ANY}, {"sys.sinter_version",    0, 0, TYPE_ANY},
    {"sys.executable", 0, 0, TYPE_ANY}, {"sys.disk",         0, 0, TYPE_STRING},
    {"sys.temp",       0, 0, TYPE_ANY}, {"sys.is_terminal",     1, 1, TYPE_ANY},
    {"sys.process_id", 0, 0, TYPE_ANY}, {"sys.environment",     0, 0, TYPE_ANY},

    
    {"math.abs",             1, 1, TYPE_NUMBER}, { "math.round_down", 1, 1, TYPE_NUMBER},
    {"math.round_up",        1, 1, TYPE_NUMBER}, {"math.round",       1, 2, TYPE_NUMBER},
    {"math.sqrt",            1, 1, TYPE_NUMBER}, {"math.exponent",    1, 1, TYPE_NUMBER},
    {"math.log",             1, 2, TYPE_NUMBER}, {"math.sin",         1, 1, TYPE_NUMBER},
    {"math.cos",             1, 1, TYPE_NUMBER}, {"math.tan",         1, 1, TYPE_NUMBER},
    {"math.asin",            1, 1, TYPE_NUMBER}, {"math.acos",        1, 1, TYPE_NUMBER},
    {"math.atan",            1, 1, TYPE_NUMBER}, {"math.pi",             0, 0, TYPE_ANY},
    {"math.e",                  0, 0, TYPE_ANY}, {"math.inf",            0, 0, TYPE_ANY},
    {"math.is_nan",          1, 1, TYPE_NUMBER}, {"math.is_inf",      1, 1, TYPE_NUMBER},
    {"math.drop_decimal",    1, 1, TYPE_NUMBER}, {"math.power",       2, 2, TYPE_NUMBER},
    {"math.atan2",           2, 2, TYPE_NUMBER}, {"math.radians",     1, 1, TYPE_NUMBER},
    {"math.degrees",         1, 1, TYPE_NUMBER}, {"math.gcd",         2, 2, TYPE_NUMBER},
    {"math.hypotenuse",      2, 2, TYPE_NUMBER}, {"math.factorial",   1, 1, TYPE_NUMBER},
    {"math.max_number",         0, 0, TYPE_ANY},

    {"string.length",  1, 1, TYPE_STRING}, {"string.lower",  1, 1, TYPE_STRING},
    {"string.upper",   1, 1, TYPE_STRING}, {"string.slice",  3, 3, TYPE_STRING},
    {"string.split",   2, 2, TYPE_STRING}, {"string.join",    2, 2, TYPE_TABLE},
    {"string.trim",    1, 1, TYPE_STRING}, {"string.find",   2, 2, TYPE_STRING},
    {"string.replace", 3, 3, TYPE_STRING}, {"string.repeat", 2, 2, TYPE_STRING},

    {"table.remove", 2, 2, TYPE_TABLE}, {"table.has",   2, 2, TYPE_TABLE},
    {"table.size",   1, 1, TYPE_TABLE}, {"table.keys",  1, 1, TYPE_TABLE},
    {"table.values", 1, 1, TYPE_TABLE}, {"table.clear", 1, 1, TYPE_TABLE},
    {"table.copy",   1, 1, TYPE_TABLE}, {"table.merge", 2, 2, TYPE_TABLE},

    {"random.float",          0, 0, TYPE_ANY}, {"random.integer",     2, 2, TYPE_NUMBER},
    {"random.choice",       1, 1, TYPE_TABLE}, {"random.shuffle",      1, 1, TYPE_TABLE},
    {"random.sample",       2, 2, TYPE_TABLE}, {"random.normal",      2, 2, TYPE_NUMBER},
    {"random.seed",        0, 1, TYPE_NUMBER}, {"random.triangular",  0, 3, TYPE_NUMBER},
    {"random.expovariate", 1, 1, TYPE_NUMBER}, {"random.betavariate", 2, 2, TYPE_NUMBER},

    {"json.decode", 1, 1, TYPE_STRING}, {"json.encode", 1, 1, TYPE_ANY},
    
    {"xml.decode", 1, 1, TYPE_STRING}, {"xml.encode",  1, 1, TYPE_TABLE},
    
    {"csv.decode", 1, 1, TYPE_STRING}, {"csv.encode",  1, 1, TYPE_TABLE},
    
    {"base.encode_64",     1, 1, TYPE_STRING}, {"base.decode_64",     1, 1, TYPE_STRING},
    {"base.encode_64url",  1, 1, TYPE_STRING}, {"base.decode_64url",  1, 1, TYPE_STRING},
    {"base.encode_16",     1, 1, TYPE_STRING}, {"base.decode_16",     1, 1, TYPE_STRING},
    {"base.encode_32",     1, 1, TYPE_STRING}, {"base.decode_32",     1, 1, TYPE_STRING},
    {"base.encode_32hex",  1, 1, TYPE_STRING}, {"base.decode_32hex",  1, 1, TYPE_STRING},
    {"base.encode_62",     1, 1, TYPE_STRING}, {"base.decode_62",     1, 1, TYPE_STRING},
    {"base.encode_85",     1, 1, TYPE_STRING}, {"base.decode_85",     1, 1, TYPE_STRING},

    {"regex.find_all", 2, 3, TYPE_STRING}, {"regex.replace", 3, 4, TYPE_STRING},
    {"regex.split",    2, 3, TYPE_STRING}, {"regex.search",  2, 3, TYPE_STRING},

    {"crypto.md5",            1, 1, TYPE_STRING}, {"crypto.sha1",            1, 1, TYPE_STRING},
    {"crypto.sha256",         1, 1, TYPE_STRING}, {"crypto.sha384",          1, 1, TYPE_STRING},
    {"crypto.sha512",         1, 1, TYPE_STRING},
    {"crypto.hmac_md5",       2, 2, TYPE_STRING}, {"crypto.hmac_sha1",       2, 2, TYPE_STRING},
    {"crypto.hmac_sha256",    2, 2, TYPE_STRING}, {"crypto.hmac_sha384",     2, 2, TYPE_STRING},
    {"crypto.hmac_sha512",    2, 2, TYPE_STRING},
    {"crypto.pbkdf2_md5",     4, 4, TYPE_STRING}, {"crypto.pbkdf2_sha1",     4, 4, TYPE_STRING},
    {"crypto.pbkdf2_sha256",  4, 4, TYPE_STRING}, {"crypto.pbkdf2_sha384",   4, 4, TYPE_STRING},
    {"crypto.pbkdf2_sha512",  4, 4, TYPE_STRING},
    {"crypto.aes128_encrypt", 2, 3, TYPE_STRING}, {"crypto.aes128_decrypt",  2, 3, TYPE_STRING},
    {"crypto.aes192_encrypt", 2, 3, TYPE_STRING}, {"crypto.aes192_decrypt",  2, 3, TYPE_STRING},
    {"crypto.aes256_encrypt", 2, 3, TYPE_STRING}, {"crypto.aes256_decrypt",  2, 3, TYPE_STRING},
    {"crypto.random_hex",     1, 1, TYPE_NUMBER}, {"crypto.compare_strings", 2, 2, TYPE_STRING},
    {"crypto.random_integer", 1, 1, TYPE_NUMBER}, {"crypto.random_float",       0, 0, TYPE_ANY},

    {"zip.pack", 1, 1, TYPE_STRING}, {"zip.unpack", 1, 1, TYPE_STRING},

    {"datetime.now",              0, 0, TYPE_ANY}, {"datetime.local",          0, 0, TYPE_ANY},
    {"datetime.timestamp",        0, 0, TYPE_ANY}, {"datetime.from_timestamp", 1, 1, TYPE_NUMBER},
    {"datetime.to_timestamp",   1, 1, TYPE_TABLE}, {"datetime.parse",          1, 1, TYPE_STRING},
    {"datetime.format",         2, 2, TYPE_TABLE}, {"datetime.add",            3, 3, TYPE_TABLE},
    {"datetime.diff",           3, 3, TYPE_TABLE},

    {"network.http_get",         1, 2, TYPE_ANY}, {"network.http_post",       2, 3, TYPE_ANY},
    {"network.http",             2, 3, TYPE_ANY}, {"network.download",        2, 2, TYPE_ANY},
    {"network.upload",           2, 3, TYPE_ANY}, {"network.resolve",          1, 1, TYPE_STRING},
    {"network.ping",             1, 2, TYPE_ANY}, {"network.local_ip",         0, 0, TYPE_ANY},
    {"network.url_encode",       1, 1, TYPE_STRING}, {"network.url_decode",     1, 1, TYPE_STRING},

// lifecycle / window management
    {"ui.init",             0, 1, TYPE_ANY},      {"ui.shutdown",         0, 0, TYPE_ANY},
    {"ui.set_title",        1, 1, TYPE_STRING},   {"ui.window_size",      0, 0, TYPE_ANY},
    {"ui.fullscreen",       0, 1, TYPE_ANY},
    // render loop / event pump
    {"ui.render",           1, 1, TYPE_ANY},      {"ui.next_event",       0, 0, TYPE_ANY},
    {"ui.run",              1, 1, TYPE_FUNCTION},
    // native pickers
    {"ui.open_file",        0, 1, TYPE_ANY},      {"ui.open_folder",      0, 1, TYPE_ANY},
    {"ui.save_as",          1, 2, TYPE_ANY},
    // overlays / menus / chrome
    {"ui.dialog",           1, 1, TYPE_ANY},      {"ui.notification",     1, 1, TYPE_ANY},
    {"ui.menubar",          0, 1, TYPE_ANY},      {"ui.context_menu",     0, 3, TYPE_ANY},
    {"ui.statusbar",        0, 1, TYPE_ANY},
    // layout containers
    {"ui.vbox",             1, 2, TYPE_ANY},      {"ui.hbox",             1, 2, TYPE_ANY},
    {"ui.panel",            1, 2, TYPE_ANY},      {"ui.vscroll",          1, 2, TYPE_ANY},
    {"ui.hscroll",          1, 2, TYPE_ANY},      {"ui.spacer",           0, 2, TYPE_ANY},
    // static display widgets
    {"ui.text",             1, 2, TYPE_ANY},      {"ui.heading",          1, 2, TYPE_ANY},
    {"ui.separator",        0, 1, TYPE_ANY},
    // input / form controls
    {"ui.button",           1, 2, TYPE_ANY},      {"ui.checkbox",         2, 3, TYPE_ANY},
    {"ui.input",            1, 2, TYPE_ANY},      {"ui.number_input",     1, 2, TYPE_ANY},
    {"ui.text_area",        1, 2, TYPE_ANY},      {"ui.dropdown",         2, 3, TYPE_ANY},
    // data views
    {"ui.table",            2, 3, TYPE_ANY},      {"ui.tree",             1, 2, TYPE_ANY},
    {"ui.tabs",             1, 2, TYPE_ANY},
    // icons
    {"ui.icon",             1, 2, TYPE_STRING},   {"ui.icon_names",       0, 0, TYPE_ANY},
    // constants
    {"ui.key",              0, 0, TYPE_ANY},

    {"number", 1, 1, TYPE_ANY}, {"string", 1, 1, TYPE_ANY}, {"type", 1, 1, TYPE_ANY}
};

// djb2 hash function for fast string lookup in builtin hash table
static unsigned int hash_string(const char* str) {
    unsigned int hash = 5381;                      // djb2 initial seed
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + c;           // hash * 33 + char
    }
    return hash;                                   // return computed hash
}

// builtin hash table size (power of 2 for fast modulo)
#define BUILTIN_HASH_SIZE 256
#define BUILTIN_HASH_MASK (BUILTIN_HASH_SIZE - 1)

// hash table entry for builtin function lookup
typedef struct BuiltinHashEntry {
    const char* name;              // builtin function name
    const BuiltinSig* sig;         // pointer to builtin signature
    struct BuiltinHashEntry* next; // for collision chaining
} BuiltinHashEntry;

// static hash table initialized once for O(1) lookup
static BuiltinHashEntry* builtin_hash_table[BUILTIN_HASH_SIZE] = {NULL};

// fills the builtin hash table; exactly one thread runs this, via the platform once-primitive below
static void builtin_hash_build(void) {
    for (size_t i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++) {
        unsigned int h = hash_string(BUILTINS[i].name) & BUILTIN_HASH_MASK;  // compute bucket

        BuiltinHashEntry* entry = (BuiltinHashEntry*)malloc(sizeof(BuiltinHashEntry));
        entry->name = BUILTINS[i].name;
        entry->sig = &BUILTINS[i];
        entry->next = builtin_hash_table[h];        // prepend to bucket chain
        builtin_hash_table[h] = entry;
    }
}

#ifdef _WIN32
static INIT_ONCE g_builtin_hash_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK builtin_hash_once_cb(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;
    builtin_hash_build();
    return TRUE;
}
static void ensure_builtin_hash(void) {
    InitOnceExecuteOnce(&g_builtin_hash_once, builtin_hash_once_cb, NULL, NULL);
}
#else
static pthread_once_t g_builtin_hash_once = PTHREAD_ONCE_INIT;
static void builtin_hash_once_cb(void) {
    builtin_hash_build();
}
static void ensure_builtin_hash(void) {
    pthread_once(&g_builtin_hash_once, builtin_hash_once_cb);
}
#endif

// looks up a built-in function signature by name using hash table
static const BuiltinSig* lookup_builtin(const char* name) {
    ensure_builtin_hash();                         // one-time thread-safe init

    unsigned int h = hash_string(name) & BUILTIN_HASH_MASK;  // compute bucket

    for (BuiltinHashEntry* entry = builtin_hash_table[h]; entry; entry = entry->next) {
        if (strcmp(entry->name, name) == 0) {        // found matching name
            return entry->sig;
        }
    }

    return NULL;                                     // not a builtin
}

// reports a parse error at a specific source position with formatting
void parser_error_at(Parser* parser, int line, int column, int len,
                     const char* format, ...) {
    for (int i = 0; i < ERROR_HISTORY_SIZE; i++) {  // check for duplicate errors
        if (parser->last_error_lines[i] == line && 
            parser->last_error_columns[i] == column) {
            return;                                 // already reported this error
        }
    }
    
    parser->last_error_lines[parser->last_error_idx] = line;     // store error line
    parser->last_error_columns[parser->last_error_idx] = column; // store error column
    parser->last_error_idx = (parser->last_error_idx + 1) % ERROR_HISTORY_SIZE;  // advance ring buffer

    char buffer[1024];                             // format buffer
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    parser->error_count++;                         // increment error counter
    print_error_with_context(parser->filename, parser->source,
                             line, column, len, "Parse Error", buffer);  // print with context
}

// reports a parse error at the current token position
void parser_error(Parser* parser, const char* message) {
    Token* token = current_token(parser);          // get current token
    int len = token->value ? (int)utf8_char_len(token->value) : 1;  // token length
    parser_error_at(parser, token->line, token->column, len, "%s", message);  // delegate
}

// returns true if any error was encountered during parsing
bool parser_had_errors(const Parser* parser) {
    return parser->error_count > 0;                // return error flag
}

// returns a string name for a value type
static const char* type_name(ValueType type) {
    switch (type) {
        case TYPE_NUMBER: return "number";
        case TYPE_STRING: return "string";
        case TYPE_NONE: return "none";
        case TYPE_BOOLEAN: return "boolean";
        case TYPE_TABLE: return "table";
        case TYPE_FUNCTION: return "function";
        case TYPE_UNKNOWN: return "unknown";
        case TYPE_ERROR: return "error";
        case TYPE_ANY: return "any";
        default: return "???";
    }
}

// checks if a type is numeric (for arithmetic operations)
static bool is_numeric_type(ValueType type) {
    return type == TYPE_NUMBER;                    // only numbers support arithmetic
}

// checks if a type supports comparison operations
static bool is_comparable_type(ValueType type) {
    return type == TYPE_NUMBER || type == TYPE_STRING || 
           type == TYPE_BOOLEAN || type == TYPE_NONE || 
           type == TYPE_TABLE;                     // types that can be compared
}

// returns the string representation of a binary operator token
static const char* binary_op_name(SinterTokenType op) {
    switch (op) {
        case TOKEN_PLUS: return "+";
        case TOKEN_MINUS: return "-";
        case TOKEN_STAR: return "*";
        case TOKEN_SLASH: return "/";
        case TOKEN_PERCENT: return "%";
        case TOKEN_EQUAL_EQUAL: return "==";
        case TOKEN_NOT_EQUAL: return "!=";
        case TOKEN_LESS: return "<";
        case TOKEN_GREATER: return ">";
        case TOKEN_LESS_EQUAL: return "<=";
        case TOKEN_GREATER_EQUAL: return ">=";
        case TOKEN_AND: return "and";
        case TOKEN_OR: return "or";
        default: return token_type_name(op);
    }
}

// sets the source directory for module resolution
static void parser_set_source_dir(Parser* parser, const char* filename) {
    parser->source_dir = (char*)malloc(PATH_MAX); // allocate path buffer
    if (!parser->source_dir) return;              // allocation failed
    
    if (!filename || filename[0] == '\0' ||
        strcmp(filename, "stdin") == 0 || strcmp(filename, "<interpolation>") == 0) {
        strcpy(parser->source_dir, ".");           // default to current directory
        return;
    }
    
    parser->source_dir[PATH_MAX - 1] = '\0';       // ensure null termination
    size_t fn_len = strlen(filename);
    if (fn_len >= PATH_MAX) fn_len = PATH_MAX - 1;
    memcpy(parser->source_dir, filename, fn_len);
    parser->source_dir[fn_len] = '\0';

    char* last_sep = strrchr(parser->source_dir, '/');  // unix path separator
    char* last_sep_win = strrchr(parser->source_dir, '\\');  // windows path separator
    
    if (last_sep_win && (!last_sep || last_sep_win > last_sep)) {
        last_sep = last_sep_win;                   // prefer windows separator
    }
    
    if (last_sep) {
        *last_sep = '\0';                          // trim to directory
    } else {
        strcpy(parser->source_dir, ".");           // no separator, use current
    }
}

// evaluates a numeric constant expression, returns true if successful
static bool evaluate_numeric_constant(Parser* parser, ASTNode* node, double* out_value) {
    if (!node) return false;                       // null node, fail
    switch (node->type) {
        case AST_LITERAL_NUMBER:
            *out_value = node->literal_number.number_value;  // direct value
            return true;
        case AST_IDENTIFIER: {
            int idx = symbol_index_recursive(parser, node->identifier.name);  // find constant
            if (idx >= 0 && parser->symbols.const_known[idx]) {
                *out_value = parser->symbols.const_values[idx];  // known constant value
                return true;
            }
            return false;
        }
        case AST_UNARY:
            if (node->unary.op == TOKEN_MINUS) {   // unary minus
                double val;
                if (evaluate_numeric_constant(parser, node->unary.operand, &val)) {
                    *out_value = -val;             // negate value
                    return true;
                }
            }
            return false;
        case AST_BINARY: {
            double lval, rval;
            if (evaluate_numeric_constant(parser, node->binary.left, &lval) &&
                evaluate_numeric_constant(parser, node->binary.right, &rval)) {
                switch (node->binary.op) {
                    case TOKEN_PLUS: *out_value = lval + rval; return true;  // addition
                    case TOKEN_MINUS: *out_value = lval - rval; return true;  // subtraction
                    case TOKEN_STAR: *out_value = lval * rval; return true;  // multiplication
                    case TOKEN_SLASH: 
                        if (rval == 0.0) { *out_value = 0.0; }  // division by zero
                        else { *out_value = lval / rval; }
                        return true;
                    case TOKEN_PERCENT:
                        if (rval == 0.0) { *out_value = 0.0; }  // modulo by zero
                        else { *out_value = fmod(lval, rval); }
                        return true;
                    default: return false;
                }
            }
            return false;
        }
        default:
            return false;                           // unsupported node type
    }
}

// checks if an expression has side effects (calls, assignments)
static bool expr_has_side_effect(ASTNode* node) {
    if (!node) return false;                       // null node, no effect
    switch (node->type) {
        case AST_CALL:
        case AST_ASSIGN:
        case AST_VAR_DECL:
            return true;                            // these always have side effects
        case AST_BINARY:
            return expr_has_side_effect(node->binary.left) ||
                   expr_has_side_effect(node->binary.right);  // check both sides
        case AST_UNARY:
            return expr_has_side_effect(node->unary.operand);  // check operand
        case AST_AWAIT:
            return true;
        case AST_INDEX_ACCESS:
            return expr_has_side_effect(node->access.object) ||
                expr_has_side_effect(node->access.member);   // key may call/await
        case AST_STRING_INTERP: {
            for (int i = 0; i < node->string_interp.parts->count; i++) {
                if (expr_has_side_effect(node->string_interp.parts->nodes[i])) {
                    return true;                    // any part has effect
                }
            }
            return false;
        }
        case AST_TABLE_LITERAL: {
            for (int i = 0; i < node->table_literal.items->count; i++) {
                if (expr_has_side_effect(node->table_literal.items->nodes[i])) {
                    return true;                    // any item has effect
                }
            }
            for (int i = 0; i < node->table_literal.key_values->count; i++) {
                ASTNode* kv = node->table_literal.key_values->nodes[i];
                if (expr_has_side_effect(kv->binary.left) || expr_has_side_effect(kv->binary.right)) {
                    return true;                    // key or value has effect
                }
            }
            return false;
        }
        default:
            return false;                           // no side effects
    }
}

// checks if a name is a known built-in module root using first-char switch
static bool is_known_builtin_module(const char* name) {
    switch (name[0]) {
        case 'o':
            return strcmp(name, "os") == 0;        // os module
        case 's':
            return strcmp(name, "sys") == 0 ||     // sys module
                   strcmp(name, "string") == 0;    // string module
        case 'm':
            return strcmp(name, "math") == 0;      // math module
        case 't':
            return strcmp(name, "table") == 0;     // table module
        case 'r':
            return strcmp(name, "random") == 0 ||  // random module
                   strcmp(name, "regex") == 0;     // regex module
        case 'c':
            return strcmp(name, "csv") == 0 ||     // csv module
                   strcmp(name, "crypto") == 0;    // crypto module
        case 'j':
            return strcmp(name, "json") == 0;      // json module
        case 'x':
            return strcmp(name, "xml") == 0;       // xml module
        case 'b':
            return strcmp(name, "base") == 0;      // base module
        case 'z':
            return strcmp(name, "zip") == 0;       // zip module
        case 'd':
            return strcmp(name, "datetime") == 0;  // datetime module
        case 'n':
            return strcmp(name, "network") == 0;  // network module
        case 'u':
            return strcmp(name, "ui") == 0;        // ui module
        default:
            return false;                          // no builtin module matches
    }
}

// sets or clears a symbol's constant value
static void parser_symbol_set_const(Parser* parser, int idx, bool known, double value) {
    if (idx < 0) return;                           // invalid index
    parser->symbols.const_known[idx] = known;      // mark known state
    parser->symbols.const_values[idx] = value;     // store value
}

static void parser_symbol_clear_const(Parser* parser, int idx) {
    parser_symbol_set_const(parser, idx, false, 0.0);  // clear constant
}

// marks or clears the async flag on a declared function symbol
static void parser_symbol_set_async(Parser* parser, int idx, bool is_async) {
    if (idx < 0) return;                           // invalid index
    parser->symbols.is_async[idx] = is_async;      // store async flag
}

// grows the symbol table when capacity is reached
static void symbols_grow(Parser* parser) {
    if (parser->symbols.count < parser->symbols.capacity) return;  // enough space
    parser->symbols.capacity = parser->symbols.capacity == 0 ? 16 : parser->symbols.capacity * 2;  // double or init
    ParserSymbolTable* s = &parser->symbols;
    s->names = (char**)realloc(s->names, sizeof(char*) * s->capacity);  // grow name array
    s->scope_levels = (int*)realloc(s->scope_levels, sizeof(int) * s->capacity);  // grow scope array
    s->kinds = (ParserSymbolKind*)realloc(s->kinds, sizeof(ParserSymbolKind) * s->capacity);  // grow kind array
    s->types = (ValueType*)realloc(s->types, sizeof(ValueType) * s->capacity);  // grow type array
    s->param_counts = (int*)realloc(s->param_counts, sizeof(int) * s->capacity);  // grow param count
    s->const_known = (bool*)realloc(s->const_known, sizeof(bool) * s->capacity);  // grow const flags
    s->const_values = (double*)realloc(s->const_values, sizeof(double) * s->capacity);  // grow const values
    s->is_constant = (bool*)realloc(s->is_constant, sizeof(bool) * s->capacity);  // grow is_constant flags
    s->is_async = (bool*)realloc(s->is_async, sizeof(bool) * s->capacity);        // grow is_async flags
    s->decl_lines = (int*)realloc(s->decl_lines, sizeof(int) * s->capacity);      // grow decl_lines array
}

// finds a symbol index in a specific scope using hash table for O(1) lookup
static int symbol_index_in_scope(Parser* parser, const char* name, int scope) {
    unsigned int h = hash_string_parser(name) & (parser->symbols.hash_size - 1);  // compute bucket
    
    for (SymbolHashEntry* entry = parser->symbols.hash_table[h]; entry; entry = entry->next) {
        if (entry->symbol_index >= 0 &&            // skip entries marked as invalid
            entry->scope_level == scope && 
            strcmp(entry->name, name) == 0) {      // matching scope and name
            return entry->symbol_index;            // return symbol index
        }
    }
    
    return -1;                                     // not found in this scope
}

// finds a symbol by name searching from innermost to outermost scope
static int symbol_index_recursive(Parser* parser, const char* name) {
    for (int scope = parser->symbols.current_scope; scope >= 0; scope--) {
        int idx = symbol_index_in_scope(parser, name, scope);  // search this scope
        if (idx >= 0) return idx;                  // found in current or outer scope
    }
    return -1;                                     // not found in any scope
}

// exits the current lexical scope, removing all symbols declared there
void parser_exit_scope(Parser* parser) {
    int scope = parser->symbols.current_scope;     // capture scope being exited
    
    // remove hash entries for this scope
    for (int bucket = 0; bucket < parser->symbols.hash_size; bucket++) {
        SymbolHashEntry* prev = NULL;              // previous entry in chain
        SymbolHashEntry* entry = parser->symbols.hash_table[bucket];  // current entry
        
        while (entry) {
            SymbolHashEntry* next = entry->next;   // save next before unlinking
            if (entry->scope_level == scope) {     // entry belongs to exited scope
                if (prev) {
                    prev->next = next;             // unlink from middle of chain
                } else {
                    parser->symbols.hash_table[bucket] = next;  // unlink from head of chain
                }
            } else {
                prev = entry;                      // keep entry, move prev forward
            }
            entry = next;                          // move to next entry
        }
    }
    
    // compact symbols array by removing symbols from this scope
    int write = 0;                                 // write index for compaction
    for (int read = 0; read < parser->symbols.count; read++) {
        if (parser->symbols.scope_levels[read] != scope) {  // keep symbol from other scope
            if (write != read) {                   // need to shift
                parser->symbols.names[write] = parser->symbols.names[read];
                parser->symbols.scope_levels[write] = parser->symbols.scope_levels[read];
                parser->symbols.kinds[write] = parser->symbols.kinds[read];
                parser->symbols.types[write] = parser->symbols.types[read];
                parser->symbols.param_counts[write] = parser->symbols.param_counts[read];
                parser->symbols.const_known[write] = parser->symbols.const_known[read];
                parser->symbols.const_values[write] = parser->symbols.const_values[read];
                parser->symbols.is_constant[write] = parser->symbols.is_constant[read];
                parser->symbols.is_async[write] = parser->symbols.is_async[read];
                parser->symbols.decl_lines[write] = parser->symbols.decl_lines[read];
            }
            write++;                               // advance write index
        }
    }
    parser->symbols.count = write;                 // update symbol count
    
    // mark hash entries pointing to removed symbols as invalid
    for (int bucket = 0; bucket < parser->symbols.hash_size; bucket++) {
        for (SymbolHashEntry* entry = parser->symbols.hash_table[bucket]; entry; entry = entry->next) {
            if (entry->symbol_index >= write) {    // index was compacted away
                entry->symbol_index = -1;          // mark as invalid
            }
        }
    }
    
    parser->symbols.current_scope--;               // decrement scope depth
}

// declares a new symbol in the current scope
bool parser_declare_symbol(Parser* parser, const char* name, ParserSymbolKind kind,
                           ValueType type, int param_count, int line, int column) {
    (void)column;                                  // unused
    
    int existing = symbol_index_in_scope(parser, name, parser->symbols.current_scope);
    if (existing >= 0) {
        return false;                              // already declared in this scope
    }
    
    symbols_grow(parser);                          // ensure capacity
    int i = parser->symbols.count++;               // allocate new slot
    parser->symbols.names[i] = arena_strdup(&parser->symbols.name_arena, name);  // copy name from arena
    parser->symbols.scope_levels[i] = parser->symbols.current_scope;  // current scope
    parser->symbols.kinds[i] = kind;               // store symbol kind
    parser->symbols.types[i] = type;               // store type
    parser->symbols.param_counts[i] = param_count; // store param count for functions
    parser->symbols.const_known[i] = false;        // not a known constant yet
    parser->symbols.const_values[i] = 0.0;         // default value
    parser->symbols.is_constant[i] = (kind == PARSER_SYM_CONSTANT);  // mark constants
    parser->symbols.is_async[i] = false;           // not async until marked
    parser->symbols.decl_lines[i] = line;          // remember declaration line for duplicate check
    unsigned int h = hash_string_parser(name) & (parser->symbols.hash_size - 1);  // compute bucket
    SymbolHashEntry* entry = pool_alloc(parser);   // allocate from pool
    entry->name = parser->symbols.names[i];
    entry->symbol_index = i;
    entry->scope_level = parser->symbols.current_scope;
    entry->next = parser->symbols.hash_table[h];   // prepend to bucket chain
    parser->symbols.hash_table[h] = entry;
    
    return true;                                   // success
}

// checks if a symbol is declared in any accessible scope
bool parser_is_declared(Parser* parser, const char* name) {
    return symbol_index_recursive(parser, name) >= 0;  // search all scopes
}

// creates a new parser instance for a token stream
Parser* parser_create(Token* tokens, int count, const char* filename, const char* source) {
    Parser* parser = (Parser*)malloc(sizeof(Parser));  // allocate parser struct
    parser->tokens = tokens;                       // store token array
    parser->count = count;                         // token count
    parser->current = 0;                           // start at first token
    parser->filename = strdup(filename);           // copy filename
    
    parser->symbols.names = NULL;                  // symbol name array
    parser->symbols.scope_levels = NULL;           // scope level array
    parser->symbols.kinds = NULL;                  // symbol kind array
    parser->symbols.types = NULL;                  // type array
    parser->symbols.param_counts = NULL;           // param count array
    parser->symbols.const_known = NULL;            // const known flags
    parser->symbols.const_values = NULL;           // const values
    parser->symbols.count = 0;                     // no symbols yet
    parser->symbols.capacity = 0;                  // no capacity yet
    parser->symbols.current_scope = 0;             // global scope
    parser->symbols.is_constant = NULL;            // is_constant flags
    parser->symbols.is_async = NULL;               // is_async flags
    parser->symbols.decl_lines = NULL;             // decl_lines array
    parser->symbols.hash_size = 64;                // hash table size
    parser->symbols.hash_table = (SymbolHashEntry**)calloc(parser->symbols.hash_size, sizeof(SymbolHashEntry*));  // allocate hash table
    arena_init(&parser->symbols.name_arena);       // initialize name arena
    parser->symbols.entry_pool = NULL;             // no hash entry pools yet
    parser->error_count = 0;                       // no errors yet
    parser->loop_depth = 0;                        // not in any loop
    parser->function_depth = 0;                    // not in any function
    parser->async_depth = 0;                       // not in any async function
    parser->top_level_depth = 1;                   // top-level starts as async context
    parser->pending_async = false;                 // no pending async marker
    parser->semantic_checks = true;                // perform semantic checks by default
    parser->expecting_indented_block = false;      // not expecting indent
    parser->expr_depth = 0;                        // no expression nesting yet
    parser->chain_depth = 0;                       // no operator/else-if chain yet
    parser->source = source;                       // store source pointer
    parser->source_dir = NULL;                     // will be set below
    parser_set_source_dir(parser, filename);       // set source directory

    for (int i = 0; i < ERROR_HISTORY_SIZE; i++) {  // init error history
        parser->last_error_lines[i] = -1;
        parser->last_error_columns[i] = -1;
    }
    parser->last_error_idx = 0;                    // start at beginning
    parser->last_error_line = -1;                  // no last error
    parser->last_error_column = -1;                // no last error

    parser->module_cache = NULL;                   // created lazily by parse_program
    parser->current_module = NULL;                 // set by caller for nested parsers
    parser->owns_module_cache = false;

    return parser;                                 // return new parser
}

// destroys a parser and frees all associated resources
void parser_destroy(Parser* parser) {
    if (parser) {
        free(parser->filename);                    // free filename
        free(parser->source_dir);                  // free source directory

        arena_destroy(&parser->symbols.name_arena);  // free name arena (frees all names)
        free(parser->symbols.names);               // free names array
        free(parser->symbols.scope_levels);        // free scope levels array
        free(parser->symbols.kinds);               // free kinds array
        free(parser->symbols.types);               // free types array
        free(parser->symbols.param_counts);        // free param counts
        free(parser->symbols.const_known);         // free const flags
        free(parser->symbols.const_values);        // free const values
        free(parser->symbols.is_constant);         // free is_constant flags
        free(parser->symbols.is_async);            // free is_async flags
        free(parser->symbols.decl_lines);          // free decl_lines array

        pool_destroy(parser->symbols.entry_pool);  // free all hash entry pools
        free(parser->symbols.hash_table);          // free hash table buckets

        if (parser->owns_module_cache && parser->module_cache) {
            module_cache_destroy(parser->module_cache);   // free shared import registry
        }
        parser->module_cache = NULL;
        parser->current_module = NULL;

        free(parser);                              // free parser itself
    }
}

// peeks at a token ahead without consuming it
static Token* peek(Parser* parser, int offset) {
    int idx = parser->current + offset;            // compute token index
    if (idx >= parser->count) return &parser->tokens[parser->count - 1];  // EOF
    return &parser->tokens[idx];                   // return token
}

// returns the current token without consuming it
static Token* current_token(Parser* parser) {
    return peek(parser, 0);                        // peek at offset 0
}

// advances to the next token and returns the previous one
static Token* advance(Parser* parser) {
    if (parser->current >= parser->count) return &parser->tokens[parser->count - 1];  // EOF
    return &parser->tokens[parser->current++];     // return current and advance
}

// checks if the current token is of the given type
static bool check(Parser* parser, SinterTokenType type) {
    if (current_token(parser)->type == TOKEN_EOF) {
        return type == TOKEN_EOF;                  // EOF matches EOF only
    }
    return current_token(parser)->type == type;    // compare types
}

// checks if the next token is of the given type
static bool check_next(Parser* parser, SinterTokenType type) {
    if (peek(parser, 1)->type == TOKEN_EOF) return false;  // next is EOF
    return peek(parser, 1)->type == type;                  // compare next token type
}

// consumes a token if it matches the expected type
static bool match(Parser* parser, SinterTokenType type) {
    if (check(parser, type)) {  // current token matches
        advance(parser);        // consume it
        return true;            // matched
    }
    return false;               // no match
}

// consumes a token or reports an error if the type doesn't match
static Token* consume(Parser* parser, SinterTokenType type, const char* message) {
    if (check(parser, type)) {                     // current token matches
        return advance(parser);                    // consume and return
    }
    parser_error(parser, message);                 // report error
    return NULL;                                   // error
}

// skips over newline tokens
static void skip_newlines(Parser* parser) {
    while (check(parser, TOKEN_NEWLINE)) {         // while newline token
        advance(parser);                           // skip it
    }
}

// checks if an expression is an explicit boolean condition
static bool is_explicit_condition(ASTNode* node) {
    if (!node) return false;                       // null node, not explicit
    
    if (node->type == AST_BINARY) {
        SinterTokenType op = node->binary.op;
        if (op == TOKEN_EQUAL_EQUAL || op == TOKEN_NOT_EQUAL || 
            op == TOKEN_LESS || op == TOKEN_GREATER || 
            op == TOKEN_LESS_EQUAL || op == TOKEN_GREATER_EQUAL) {
            return true;                           // comparison operators are explicit
        }
        if (op == TOKEN_AND || op == TOKEN_OR) {
            return is_explicit_condition(node->binary.left) && 
                   is_explicit_condition(node->binary.right);  // both sides explicit
        }
        return false;                              // other binary ops not conditions
    }
    
    return false;                                  // not a condition
}

// infers the type of a binary operation with type checking
static ValueType infer_binary_type(Parser* parser, ASTNode* node) {
    ValueType left_type = infer_expression_type(parser, node->binary.left);
    ValueType right_type = infer_expression_type(parser, node->binary.right);

    if (left_type == TYPE_ERROR || right_type == TYPE_ERROR) {
        return TYPE_ANY;                           // error already reported
    }

    if (node->binary.op == TOKEN_PLUS) {
        if (left_type == TYPE_STRING || right_type == TYPE_STRING) {
            parser_error_at(parser, node->line, node->column, get_node_len(node),
                "Arithmetic '+' requires numbers. For strings, use interpolation.");
            return TYPE_ERROR;                     // string addition not allowed
        }
    }

    if (left_type == TYPE_ANY || right_type == TYPE_ANY) {
        switch (node->binary.op) {
            case TOKEN_PLUS:
            case TOKEN_MINUS:
            case TOKEN_STAR:
            case TOKEN_SLASH:
            case TOKEN_PERCENT:
                return TYPE_NUMBER;                // arithmetic with any -> number
            case TOKEN_EQUAL_EQUAL:
            case TOKEN_NOT_EQUAL:
            case TOKEN_LESS:
            case TOKEN_GREATER:
            case TOKEN_LESS_EQUAL:
            case TOKEN_GREATER_EQUAL:
                return TYPE_BOOLEAN;               // comparison -> boolean
            case TOKEN_AND:
            case TOKEN_OR:
                return TYPE_BOOLEAN;               // logical ops -> boolean
            default:
                return TYPE_ANY;                   // unknown -> any
        }
    }

    if (left_type == TYPE_UNKNOWN || right_type == TYPE_UNKNOWN) return TYPE_UNKNOWN;  // unknown

    switch (node->binary.op) {
        case TOKEN_PLUS:
            if (left_type == TYPE_STRING || right_type == TYPE_STRING) {
                parser_error_at(parser, node->line, node->column, get_node_len(node),
                    "Arithmetic '+' requires numbers. For strings, use interpolation.");
                return TYPE_ERROR;                 // string addition not allowed
            }
            if (!is_numeric_type(left_type) || !is_numeric_type(right_type)) {
                parser_error_at(parser, node->line, node->column, get_node_len(node),
                    "Arithmetic operator '+' requires number operands, got %s and %s",
                    type_name(left_type), type_name(right_type));
                return TYPE_ERROR;                 // non-number operands
            }
            return TYPE_NUMBER;                    // number + number
        case TOKEN_MINUS: case TOKEN_STAR: case TOKEN_SLASH: case TOKEN_PERCENT:
            if (!is_numeric_type(left_type) || !is_numeric_type(right_type)) {
                parser_error_at(parser, node->line, node->column, get_node_len(node),
                    "Arithmetic operator '%s' requires number operands, got %s and %s",
                    binary_op_name(node->binary.op), type_name(left_type), type_name(right_type));
                return TYPE_ERROR;                 // non-number operands
            }
            return TYPE_NUMBER;                    // arithmetic result

        case TOKEN_EQUAL_EQUAL: case TOKEN_NOT_EQUAL:
            if (left_type == TYPE_NONE || right_type == TYPE_NONE) {
                return TYPE_BOOLEAN;               // none comparison always works
            }
            if (left_type == TYPE_TABLE && right_type == TYPE_TABLE) {
                return TYPE_BOOLEAN;               // table comparison allowed
            }
            if (!is_comparable_type(left_type) || !is_comparable_type(right_type)) {
                parser_error_at(parser, node->binary.left->line, node->binary.left->column, get_node_len(node->binary.left),
                                "Cannot compare types %s and %s", type_name(left_type), type_name(right_type));
                return TYPE_ERROR;                 // non-comparable types
            }
            if (left_type != right_type) {
                parser_error_at(parser, node->binary.left->line, node->binary.left->column, get_node_len(node->binary.left),
                                "Cannot compare %s with %s", type_name(left_type), type_name(right_type));
                return TYPE_ERROR;                 // type mismatch
            }
            return TYPE_BOOLEAN;                   // comparison result

        case TOKEN_LESS: case TOKEN_GREATER: case TOKEN_LESS_EQUAL: case TOKEN_GREATER_EQUAL:
            if (!is_numeric_type(left_type) || !is_numeric_type(right_type)) {
                parser_error_at(parser, node->line, node->column, get_node_len(node),
                    "Comparison operator '%s' requires number operands, got %s and %s",
                    binary_op_name(node->binary.op), type_name(left_type), type_name(right_type));
                return TYPE_ERROR;                 // non-number operands
            }
            return TYPE_BOOLEAN;                   // comparison result
        case TOKEN_AND: case TOKEN_OR:
            if (left_type != TYPE_BOOLEAN && left_type != TYPE_ANY && left_type != TYPE_UNKNOWN) {
                parser_error_at(parser, node->binary.left->line, node->binary.left->column, 
                            get_node_len(node->binary.left),
                            "Logical operator '%s' requires boolean operands, got %s",
                            binary_op_name(node->binary.op), type_name(left_type));
                return TYPE_ERROR;                 // non-boolean operand
            }
            if (right_type != TYPE_BOOLEAN && right_type != TYPE_ANY && right_type != TYPE_UNKNOWN) {
                parser_error_at(parser, node->binary.right->line, node->binary.right->column,
                            get_node_len(node->binary.right),
                            "Logical operator '%s' requires boolean operands, got %s",
                            binary_op_name(node->binary.op), type_name(right_type));
                return TYPE_ERROR;                 // non-boolean operand
            }
            return TYPE_BOOLEAN;                   // logical operation result
        default:
            return TYPE_ERROR;                     // unknown operator
    }
}

// infers the type of a unary operation with type checking
static ValueType infer_unary_type(Parser* parser, ASTNode* node) {
    ValueType operand_type = infer_expression_type(parser, node->unary.operand);
    if (operand_type == TYPE_ANY) {
        if (node->unary.op == TOKEN_MINUS) return TYPE_NUMBER;  // minus any -> number
    }
    if (operand_type == TYPE_UNKNOWN) return TYPE_UNKNOWN;  // unknown

    switch (node->unary.op) {
        case TOKEN_MINUS:
            if (!is_numeric_type(operand_type)) {
                parser_error_at(parser, node->unary.operand->line, node->unary.operand->column, get_node_len(node->unary.operand),
                                "Unary minus requires number operand, got %s", type_name(operand_type));
                return TYPE_ERROR;                 // non-number operand
            }
            return TYPE_NUMBER;                    // -number -> number
        default:
            return TYPE_ERROR;                     // unknown operator
    }
}

// resolves the name of a callable expression
static const char* resolve_call_name(ASTNode* callee, char* buffer, size_t buflen) {
    if (callee->type == AST_IDENTIFIER) {
        return callee->identifier.name;            // simple identifier
    }
    if (callee->type == AST_INDEX_ACCESS) {
        ASTNode* parts[32];
        int count = 0;
        ASTNode* current = callee;
        
        while (current->type == AST_INDEX_ACCESS) {
            if (count >= 31) return NULL;                        // too deep: reserve slot for root
            if (current->access.member->type == AST_IDENTIFIER) {
                parts[count++] = current->access.member;
            } else {
                return NULL;
            }
            current = current->access.object;
        }
        
        if (current->type == AST_IDENTIFIER) {
            parts[count++] = current;                            // safe: count <= 31 after loop
        } else {
            return NULL;
        }
        
        buffer[0] = '\0';                          // clear buffer
        for (int i = count - 1; i >= 0; i--) {     // build dotted name
            if (strlen(buffer) > 0) {
                strncat(buffer, ".", buflen - strlen(buffer) - 1);
            }
            strncat(buffer, parts[i]->identifier.name, buflen - strlen(buffer) - 1);
        }
        
        return buffer;                             // return dotted name
    }
    return NULL;                                   // not callable
}

static bool check_builtin_module_imported(Parser* parser, ASTNode* callee, const char* module_name) {
    if (is_known_builtin_module(module_name) && symbol_index_recursive(parser, module_name) < 0) {
        int mod_line = callee->line;
        int mod_column = callee->column;
        int mod_len = (int)utf8_char_len(module_name);
        
        if (callee->type == AST_INDEX_ACCESS) {    // find root module
            ASTNode* current = callee;
            while (current->type == AST_INDEX_ACCESS) {
                current = current->access.object;
            }
            if (current->type == AST_IDENTIFIER) {
                mod_line = current->line;
                mod_column = current->column;
                mod_len = (int)utf8_char_len(current->identifier.name);
            }
        }
        
        parser_error_at(parser, mod_line, mod_column, mod_len,
            "Built-in module '%s' must be imported with 'import %s'", module_name, module_name);  // error
        return true;                               // module not imported
    }
    return false;                                  // module imported or not builtin
}

// infers the return type of a function call with signature validation
static ValueType infer_call_type(Parser* parser, ASTNode* node) {
    ValueType callee_type = infer_expression_type(parser, node->call.callee);
    
    if (callee_type == TYPE_ERROR) {
        return TYPE_ANY;                           // error already reported
    }

    char full_name[256] = "";                      // buffer for full name
    const char* func_name = resolve_call_name(node->call.callee, full_name, sizeof(full_name));  // resolve name

    if (func_name && (strcmp(func_name, "number") == 0 || 
                      strcmp(func_name, "string") == 0 || 
                      strcmp(func_name, "type") == 0)) {  // type conversion builtins
        if (strcmp(func_name, "number") == 0) return TYPE_NUMBER;  // number() -> number
        if (strcmp(func_name, "string") == 0) return TYPE_STRING;  // string() -> string
        if (strcmp(func_name, "type") == 0) return TYPE_STRING;    // type() -> string
    }

    if (callee_type != TYPE_FUNCTION && callee_type != TYPE_ANY && 
        callee_type != TYPE_UNKNOWN) {
        int err_len = get_node_len(node->call.callee);
        parser_error_at(parser, node->call.callee->line, node->call.callee->column,
            err_len > 0 ? err_len : 1,
            "Cannot call non-function (type: %s)", type_name(callee_type));  // error
        return TYPE_ANY;
    }

    if (func_name) {
        char root[64];
        const char* dot = strchr(func_name, '.');
        if (dot) {
            size_t root_len = dot - func_name;
            if (root_len < sizeof(root)) {
                strncpy(root, func_name, root_len);
                root[root_len] = '\0';
                
                if (check_builtin_module_imported(parser, node->call.callee, root)) {  // check import
                    return TYPE_ANY;
                }
            }
        }
        
        const BuiltinSig* builtin = lookup_builtin(func_name);  // lookup builtin
        if (builtin) {
            int actual = node->call.arguments->count;
            if (actual < builtin->min_args || actual > builtin->max_args) {  // validate arg count
                int err_len = get_node_len(node->call.callee);
                parser_error_at(parser, node->call.callee->line, node->call.callee->column, err_len > 0 ? err_len : 1,
                    "Function '%s' expected %d to %d arguments, got %d",
                    func_name, builtin->min_args, builtin->max_args, actual);
            }
            if (actual >= 1 && builtin->arg_type != TYPE_ANY) {  // validate arg type
                ASTNode* arg = node->call.arguments->nodes[0];
                ValueType arg_t = infer_expression_type(parser, arg);
                if (arg_t != builtin->arg_type && arg_t != TYPE_ANY && arg_t != TYPE_UNKNOWN) {
                    int arg_len;
                    if (arg->type == AST_LITERAL_STRING) {
                        arg_len = arg->literal_string.string_value ? 
                                (int)strlen(arg->literal_string.string_value) + 2 : 2;
                    } else {
                        arg_len = get_node_len(arg);
                    }
                    parser_error_at(parser, arg->line, arg->column, arg_len,
                        "%s argument must be %s, got %s", func_name, type_name(builtin->arg_type), type_name(arg_t));
                }
            }
            return TYPE_ANY;                       // builtin return type any
        }

        // check if this is a dotted name on a known builtin module
        char root_module[64] = {0};
        const char* dot_pos = strchr(func_name, '.');
        if (dot_pos) {
            size_t root_len = dot_pos - func_name;
            if (root_len < sizeof(root_module)) {
                strncpy(root_module, func_name, root_len);
                root_module[root_len] = '\0';
                
                if (is_known_builtin_module(root_module)) {  // unknown function on builtin module
                    int err_len = get_node_len(node->call.callee);
                    parser_error_at(parser, node->call.callee->line, node->call.callee->column,
                        err_len > 0 ? err_len : 1,
                        "Unknown function '%s' in module '%s'", func_name, root_module);  // error
                    return TYPE_ANY;
                }
            }
        }

        int sym_idx = symbol_index_recursive(parser, func_name);  // find user function
        if (sym_idx >= 0 && parser->symbols.kinds[sym_idx] == PARSER_SYM_FUNCTION) {
            int expected = parser->symbols.param_counts[sym_idx];
            int actual = node->call.arguments->count;
            if (expected >= 0 && expected != actual) {  // validate arg count
                int err_len = get_node_len(node->call.callee);
                parser_error_at(parser, node->call.callee->line, node->call.callee->column, err_len > 0 ? err_len : 1,
                    "Function '%s' expected %d arguments, got %d", func_name, expected, actual);
            }
            return TYPE_ANY;                       // user function return type any
        }

        // check for variable being called as function
        if (sym_idx >= 0 && parser->symbols.kinds[sym_idx] != PARSER_SYM_FUNCTION) {
            int err_len = get_node_len(node->call.callee);
            parser_error_at(parser, node->call.callee->line, node->call.callee->column,
                err_len > 0 ? err_len : 1,
                "'%s' is not a function", func_name);  // error
            return TYPE_ANY;
        }
    }

    for (int i = 0; i < node->call.arguments->count; i++) {  // type-check each argument
        infer_expression_type(parser, node->call.arguments->nodes[i]);
    }
    
    return TYPE_UNKNOWN;                           // unknown return type
}

// infers the type of an index access expression
static ValueType infer_index_access_type(Parser* parser, ASTNode* node) {
    if (node->access.object->type == AST_IDENTIFIER && 
        node->access.member->type == AST_IDENTIFIER) {
        const char* mod_name = node->access.object->identifier.name;
        
        if (check_builtin_module_imported(parser, node, mod_name)) {  // check module import
            return TYPE_ANY;
        }
        return TYPE_ANY;                           // module access
    }
    
    ValueType object_type = infer_expression_type(parser, node->access.object);
    if (object_type == TYPE_ERROR) return TYPE_ANY;  // error already reported
    if (object_type != TYPE_TABLE && object_type != TYPE_UNKNOWN && object_type != TYPE_ANY) {
        int obj_len = (node->access.object->type == AST_IDENTIFIER) ? 
                      (int)utf8_char_len(node->access.object->identifier.name) : 0;
        parser_error_at(parser, node->line, node->column, obj_len,
            "Cannot access element of non-table type %s", type_name(object_type));  // error
        return TYPE_ANY;
    }
    infer_expression_type(parser, node->access.member);  // type-check member
    return TYPE_UNKNOWN;                           // table access type unknown
}

// main type inference dispatcher for all expression types
static ValueType infer_expression_type(Parser* parser, ASTNode* node) {
    if (!node) return TYPE_UNKNOWN;                // null node
    switch (node->type) {
        case AST_LITERAL_NUMBER: return TYPE_NUMBER;  // number literal
        case AST_LITERAL_STRING: return TYPE_STRING;  // string literal
        case AST_LITERAL_NONE: return TYPE_NONE;      // none literal
        case AST_LITERAL_BOOL: return TYPE_BOOLEAN;   // boolean literal
        case AST_ASSIGN:
        case AST_VAR_DECL:
            return infer_expression_type(parser, node->var_assign.value);  // value type
        case AST_IDENTIFIER: {
            const char* name = node->identifier.name;
            int idx = symbol_index_recursive(parser, name);  // find symbol
            if (idx >= 0) {
                return parser->symbols.types[idx];   // return symbol type
            }
            if (lookup_builtin(name)) {
                return TYPE_FUNCTION;                // builtin function
            }
            if (is_known_builtin_module(name)) {
                return TYPE_UNKNOWN;                 // builtin module
            }
            int len = (int)utf8_char_len(name);
            parser_error_at(parser, node->line, node->column, len,
                            "Undefined variable or function '%s'", name);  // error
            return TYPE_ERROR;
        }
        case AST_BINARY: return infer_binary_type(parser, node);
        case AST_UNARY: return infer_unary_type(parser, node);
        case AST_CALL: return infer_call_type(parser, node);
        case AST_INDEX_ACCESS: {
            char full_name[512];
            const char* resolved = resolve_call_name(node, full_name, sizeof(full_name));
            if (resolved) {
                int idx = symbol_index_recursive(parser, resolved);
                if (idx >= 0) {
                    return parser->symbols.types[idx];  // symbol type
                }
                const BuiltinSig* builtin = lookup_builtin(resolved);
                if (builtin) {
                    return TYPE_FUNCTION;            // builtin function
                }
            }
            return infer_index_access_type(parser, node);
        }
        case AST_TABLE_LITERAL: {
            for (int i = 0; i < node->table_literal.items->count; i++) {
                infer_expression_type(parser, node->table_literal.items->nodes[i]);  // type-check items
            }
            for (int i = 0; i < node->table_literal.key_values->count; i++) {
                ASTNode* kv = node->table_literal.key_values->nodes[i];
                infer_expression_type(parser, kv->binary.right);  // type-check values
            }
            return TYPE_TABLE;                       // table literal type
        }
        case AST_STRING_INTERP: {
            for (int i = 0; i < node->string_interp.parts->count; i++) {
                ASTNode* part = node->string_interp.parts->nodes[i];
                if (part->type != AST_LITERAL_STRING) {
                    infer_expression_type(parser, part);  // type-check interpolated exprs
                }
            }
            return TYPE_STRING;                      // interpolation result is string
        }
        case AST_TERNARY: {
            ValueType true_type = infer_expression_type(parser, node->ternary.true_expr);
            ValueType false_type = infer_expression_type(parser, node->ternary.false_expr);
            
            parser_check_condition(parser, node->ternary.condition, "Ternary");  // validate condition
            
            if (true_type == false_type) {
                return true_type;                    // both branches same type
            }
            if (true_type == TYPE_ANY || false_type == TYPE_ANY) {
                return TYPE_ANY;                     // any type
            }
            return TYPE_UNKNOWN;                     // different types
        }
        case AST_AWAIT:
            infer_expression_type(parser, node->await_expr.expression); // type-check inner expression
            return TYPE_ANY;                                             // await result type is opaque
        case AST_FUNCTION_DECL: return TYPE_FUNCTION;  // function declaration
        default:
            return TYPE_ERROR;                       // unknown node type
    }
}

// validates that a condition expression is boolean and explicit
static void parser_check_condition(Parser* parser, ASTNode* condition, const char* context) {
    if (!parser->semantic_checks) return;          // no checks
    if (!condition) return;                        // no condition
    
    if (condition->type == AST_BINARY && 
        (condition->binary.op == TOKEN_AND || condition->binary.op == TOKEN_OR)) {
        return;                                    // errors already reported by infer_binary_type
    }
    
    if (!is_explicit_condition(condition)) {
        ValueType cond_type = infer_expression_type(parser, condition);
        parser_error_at(parser, condition->line, condition->column, get_node_len(condition),
            "%s requires a comparison, got %s",
            context, type_name(cond_type));        // error
    }
}

// validates that an expression is a number
static void parser_check_number_expr(Parser* parser, ASTNode* expr, const char* context) {
    if (!parser->semantic_checks) return;          // no checks
    ValueType t = infer_expression_type(parser, expr);
    if (t != TYPE_NUMBER && t != TYPE_ANY && t != TYPE_UNKNOWN) {
        parser_error_at(parser, expr->line, expr->column, get_node_len(expr),
                        "%s must be a number, got %s", context, type_name(t));  // error
    }
}

// returns the length of a source line for error reporting
static int get_line_length(const char* source, int line_num) {
    if (!source) return 0;                         // no source
    int current_line = 1;                          // line counter
    int i = 0;                                     // position in source
    while (source[i] != '\0') {
        if (current_line == line_num) {            // found target line
            int start = i;
            while (source[i] != '\0' && source[i] != '\n' && source[i] != '\r') {
                i++;                               // skip to end of line
            }
            return i - start;                      // return line length
        }
        if (source[i] == '\n') {
            current_line++;                        // next line
        }
        i++;
    }
    return 0;                                      // line not found
}

// Pratt parser precedence levels
typedef enum {
    PREC_NONE,
    PREC_ASSIGNMENT,
    PREC_OR,
    PREC_AND,
    PREC_EQUALITY,
    PREC_COMPARISON,
    PREC_TERM,
    PREC_FACTOR,
    PREC_UNARY,
    PREC_CALL,
    PREC_PRIMARY
} Precedence;

// returns the precedence of a token type for Pratt parsing
static Precedence get_precedence(SinterTokenType type) {
    switch (type) {
        case TOKEN_EQUAL: return PREC_ASSIGNMENT;    // lowest precedence
        case TOKEN_OR: return PREC_OR;               // logical or
        case TOKEN_AND: return PREC_AND;             // logical and
        case TOKEN_IF: return PREC_OR;               // ternary
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_NOT_EQUAL: return PREC_EQUALITY;  // equality
        case TOKEN_LESS:
        case TOKEN_GREATER:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL: return PREC_COMPARISON;  // comparison
        case TOKEN_PLUS:
        case TOKEN_MINUS: return PREC_TERM;          // addition/subtraction
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT: return PREC_FACTOR;      // multiplication/division
        default: return PREC_NONE;                   // no precedence
    }
}

static ASTNode* parse_prefix(Parser* parser);
static ASTNode* parse_infix(Parser* parser, ASTNode* left);
static ASTNode* parse_precedence(Parser* parser, Precedence precedence);

// parses a number literal token
static ASTNode* parse_number(Parser* parser) {
    Token* token = advance(parser);                // consume number token
    double value = atof(token->value);             // convert to double
    return ast_create_literal_number(value, token->line, token->column);  // create node
}

static const char* find_closing_brace(const char* str) {
    int brace_count = 0;                           // nested brace counter
    bool in_double_quotes = false;                 // inside double quotes
    bool in_single_quotes = false;                 // inside single quotes
    
    while (*str) {
        if (in_double_quotes) {
            if (*str == '\\' && *(str + 1)) {
                str += 2;                           // skip escaped char
                continue;
            }
            if (*str == '"') {
                in_double_quotes = false;           // exit double quotes
            }
        } else if (in_single_quotes) {
            if (*str == '\\' && *(str + 1)) {
                str += 2;                           // skip escaped char
                continue;
            }
            if (*str == '\'') {
                in_single_quotes = false;           // exit single quotes
            }
        } else {
            if (*str == '"') {
                in_double_quotes = true;            // enter double quotes
            } else if (*str == '\'') {
                in_single_quotes = true;            // enter single quotes
            } else if (*str == '{') {
                brace_count++;                       // nested opening
            } else if (*str == '}') {
                if (brace_count == 0) {
                    return str;                      // found matching closing brace
                }
                brace_count--;                       // nested closing
            }
        }
        str++;
    }
    return NULL;                                     // no matching brace found
}
// parses a string expression with interpolation support
static ASTNode* parse_string_expression(Parser* parser, const char* expr_str, int line, int column) {
    if (parser->expr_depth >= MAX_EXPR_DEPTH) {     // dos guard: nested string interpolation
        parser_error_at(parser, line, column, 1,
                        "Expression nesting too deep (max %d)", MAX_EXPR_DEPTH);
        return NULL;
    }
    Tokenizer* temp_tokenizer = tokenizer_create(expr_str, "<interpolation>");  // create temp tokenizer

    int temp_count = 0;
    Token* temp_tokens = tokenizer_tokenize(temp_tokenizer, &temp_count);  // tokenize interpolated expr

    if (!temp_tokens || tokenizer_has_error(temp_tokenizer)) {
        parser->error_count++;                     // signal outer parser to stop
        tokenizer_destroy(temp_tokenizer);         // clean up temp tokenizer
        return NULL;                               // abort interpolation parse
    }

    int base_column = column;                      // base column offset

    for (int i = 0; i < temp_count; i++) {
        int token_line = temp_tokens[i].line;
        int token_col = temp_tokens[i].column;

        if (token_line == 1) {
            temp_tokens[i].line = line;            // same line as string start
            temp_tokens[i].column = base_column + token_col;  // adjust column
        } else {
            temp_tokens[i].line = line + (token_line - 1);  // relative line offset
        }
    }

    Parser* temp_parser = parser_create(temp_tokens, temp_count, "<interpolation>", parser->source);
    temp_parser->semantic_checks = false;          // disable type checking
    temp_parser->expr_depth = parser->expr_depth;  // inherit parent depth: caps total nesting
    temp_parser->chain_depth = parser->chain_depth;// inherit parent chain budget

    free(temp_parser->source_dir);
    temp_parser->source_dir = strdup(parser->source_dir);  // inherit source dir

    for (int i = 0; i < parser->symbols.count; i++) {  // copy symbols from parent
        if (parser->symbols.scope_levels[i] <= parser->symbols.current_scope) {
            parser_declare_symbol(temp_parser,
                                  parser->symbols.names[i],
                                  parser->symbols.kinds[i],
                                  parser->symbols.types[i],
                                  parser->symbols.param_counts[i],
                                  0, 0);

            int new_idx = temp_parser->symbols.count - 1;
            temp_parser->symbols.const_known[new_idx] = parser->symbols.const_known[i];
            temp_parser->symbols.const_values[new_idx] = parser->symbols.const_values[i];
            temp_parser->symbols.is_constant[new_idx] = parser->symbols.is_constant[i];
            temp_parser->symbols.is_async[new_idx] = parser->symbols.is_async[i];
        }
    }
    temp_parser->symbols.current_scope = parser->symbols.current_scope;  // match scope

    ASTNode* expr = parse_expression(temp_parser);  // parse the expression

    if (parser_had_errors(temp_parser)) {
        parser->error_count += temp_parser->error_count;  // bubble up error count
        if (expr) ast_free_node(expr);             // discard partial ast
        parser_destroy(temp_parser);               // clean up temp parser
        tokenizer_destroy(temp_tokenizer);         // clean up temp tokenizer
        return NULL;                               // abort interpolation parse
    }

    if (expr) {                                    // mark all nodes as in interpolation
        ASTNodeList* work = ast_list_create();
        ast_list_add(work, expr);

        while (work->count > 0) {
            ASTNode* node = work->nodes[--work->count];
            if (!node) continue;

            node->in_interpolation = true;         // mark for error context

            switch (node->type) {
                case AST_BINARY:
                    ast_list_add(work, node->binary.right);
                    ast_list_add(work, node->binary.left);
                    break;
                case AST_UNARY:
                    ast_list_add(work, node->unary.operand);
                    break;
                case AST_CALL:
                    for (int i = 0; i < node->call.arguments->count; i++) {
                        ast_list_add(work, node->call.arguments->nodes[i]);
                    }
                    ast_list_add(work, node->call.callee);
                    break;
                case AST_INDEX_ACCESS:
                    ast_list_add(work, node->access.member);
                    ast_list_add(work, node->access.object);
                    break;
                case AST_TERNARY:
                    ast_list_add(work, node->ternary.false_expr);
                    ast_list_add(work, node->ternary.true_expr);
                    ast_list_add(work, node->ternary.condition);
                    break;
                case AST_TABLE_LITERAL:
                    for (int i = 0; i < node->table_literal.items->count; i++) {
                        ast_list_add(work, node->table_literal.items->nodes[i]);
                    }
                    for (int i = 0; i < node->table_literal.key_values->count; i++) {
                        ASTNode* kv = node->table_literal.key_values->nodes[i];
                        ast_list_add(work, kv->binary.right);
                        ast_list_add(work, kv->binary.left);
                    }
                    break;
                default:
                    break;
            }
        }

        ast_list_free(work);
    }
    
    parser_destroy(temp_parser);                   // clean up temp parser
    tokenizer_destroy(temp_tokenizer);             // clean up tokenizer
    return expr;                                   // return parsed expression
}

// parses a string literal with interpolation detection
static ASTNode* parse_string(Parser* parser) {
    Token* token = advance(parser);                // consume string token
    const char* value = token->value;              // string content
    
    if (!strchr(value, '{')) {                     // no interpolation
        return ast_create_literal_string(value, token->line, token->column);  // simple string
    }

    ASTNodeList* parts = ast_list_create();        // list of string parts
    const char* p = value;                          // current position
    const char* start = value;                      // start of current segment

    while (*p) {
        if (*p == '\\' && *(p + 1) != '\0') {      // skip escaped chars
            p += 2;
            continue;
        }

        if (*p == '{') {                            // start of interpolation
            if (p > start) {                        // literal text before interpolation
                size_t len = p - start;
                char* text = (char*)malloc(len + 1);
                memcpy(text, start, len);
                text[len] = '\0';
                
                char* processed = (char*)malloc(len + 1);  // process escapes
                size_t j = 0;
                for (size_t i = 0; i < len; i++) {
                    if (text[i] == '\\' && i + 1 < len) {
                        char next = text[i + 1];
                        if (next == '{' || next == '}') {
                            processed[j++] = next;   // unescape
                            i++;
                        } else {
                            processed[j++] = text[i];
                        }
                    } else {
                        processed[j++] = text[i];
                    }
                }
                processed[j] = '\0';
                
                ASTNode* str_node = ast_create_literal_string(
                    processed, token->line, token->column + (int)(start - value));
                ast_list_add(parts, str_node);      // add literal part
                free(processed);
                free(text);
            }

            const char* expr_start = p + 1;         // start of expression
            const char* expr_end = find_closing_brace(expr_start);  // find matching '}'
            
            if (expr_end) {
                size_t expr_len = expr_end - expr_start;
                char* expr_str = (char*)malloc(expr_len + 1);
                memcpy(expr_str, expr_start, expr_len);
                expr_str[expr_len] = '\0';
                
                int expr_column = token->column;    // compute column position
                for (const char* p = value; p < expr_start; p++) {
                    if ((*p & 0xC0) != 0x80) expr_column++;
                }
                
                ASTNode* expr_node = parse_string_expression(   // parse interpolated expr
                    parser, expr_str,
                    token->line,
                    expr_column);
                
                if (expr_node) {
                    ast_list_add(parts, expr_node);  // add expression part
                }
                
                free(expr_str);
                p = expr_end + 1;                   // skip past '}'
                start = p;                           // start new segment
            } else {
                p++;
            }
        } else {
            p++;
        }
    }
    
    if (p > start) {                                // trailing literal text
        size_t len = p - start;
        char* text = (char*)malloc(len + 1);
        memcpy(text, start, len);
        text[len] = '\0';
        
        char* processed = (char*)malloc(len + 1);  // process escapes
        size_t j = 0;
        for (size_t i = 0; i < len; i++) {
            if (text[i] == '\\' && i + 1 < len) {
                char next = text[i + 1];
                if (next == '{' || next == '}') {
                    processed[j++] = next;           // unescape
                    i++;
                } else {
                    processed[j++] = text[i];
                }
            } else {
                processed[j++] = text[i];
            }
        }
        processed[j] = '\0';
        
        ASTNode* str_node = ast_create_literal_string(
            processed, token->line, token->column + (int)(start - value));
        ast_list_add(parts, str_node);              // add trailing literal
        free(processed);
        free(text);
    }
    
    return ast_create_string_interp(parts);         // create interpolation node
}

// parses a none/null literal
static ASTNode* parse_none(Parser* parser) {
    Token* token = advance(parser);                // consume 'none' token
    return ast_create_literal_none(token->line, token->column);
}

// parses a boolean literal
static ASTNode* parse_bool(Parser* parser) {
    Token* token = advance(parser);                // consume 'true' or 'false'
    return ast_create_literal_bool(
        token->type == TOKEN_TRUE, token->line, token->column);
}

// parses an identifier
static ASTNode* parse_identifier(Parser* parser) {
    Token* token = advance(parser);                // consume identifier token
    return ast_create_identifier(token->value, token->line, token->column);
}

// parses a table literal with positional items and key-value pairs
static ASTNode* parse_table_literal(Parser* parser) {
    Token* open_bracket = advance(parser);         // consume '['
    int line = open_bracket->line;
    int column = open_bracket->column;

    ASTNodeList* items = ast_list_create();        // positional items list
    ASTNodeList* key_values = ast_list_create();   // key-value pairs list

    skip_newlines(parser);                         // skip whitespace

    if (!check(parser, TOKEN_RBRACKET)) {          // not empty table
        while (true) {
            skip_newlines(parser);

            bool is_key = (check(parser, TOKEN_STRING) || check(parser, TOKEN_NUMBER)) &&
                          check_next(parser, TOKEN_EQUAL);  // detect key-value

            if (is_key) {
                Token* key_token = advance(parser);
                advance(parser);                    // '='

                ASTNode* key_node;
                if (key_token->type == TOKEN_NUMBER) {
                    key_node = ast_create_literal_number(
                        atof(key_token->value),     // numeric key stays numeric
                        key_token->line, key_token->column);
                } else {
                    key_node = ast_create_literal_string(
                        key_token->value,           // string key stays string
                        key_token->line, key_token->column);
                }

                ASTNode* value = parse_expression(parser);
                ASTNode* kv_node = ast_create_binary(TOKEN_EQUAL, key_node, value);
                ast_list_add(key_values, kv_node);  // add key-value pair
            } else {
                if (check(parser, TOKEN_IDENTIFIER) && check_next(parser, TOKEN_EQUAL)) {
                    Token* id_token = advance(parser);
                    advance(parser);
                    
                    int len = id_token->value ? (int)utf8_char_len(id_token->value) : 1;
                    parser_error_at(parser, id_token->line, id_token->column, len,
                                    "Table keys must be strings, got identifier '%s'. Use \"%s\" instead",
                                    id_token->value, id_token->value);  // error
                    
                    parse_expression(parser);      // skip value
                } else {
                    ASTNode* item = parse_expression(parser);
                    ast_list_add(items, item);      // add positional item
                }
            }

            skip_newlines(parser);
            
            if (check(parser, TOKEN_COMMA)) {      // comma separator
                Token* comma_token = current_token(parser);
                advance(parser);
                
                skip_newlines(parser);
                
                if (check(parser, TOKEN_RBRACKET)) {  // trailing comma
                    parser_error_at(parser, comma_token->line, comma_token->column, 1,
                                    "Extra comma at the end of the table");
                    break;
                }
            } else {
                break;                              // end of table
            }
        }
    }

    skip_newlines(parser);
    consume(parser, TOKEN_RBRACKET, "Expected ']' after table literal");  // closing bracket

    return ast_create_table_literal(items, key_values, line, column);
}

// parses a parenthesized expression
static ASTNode* parse_group(Parser* parser) {
    advance(parser);                               // consume '('
    skip_newlines(parser);
    ASTNode* expr = parse_expression(parser);      // parse inner expression
    skip_newlines(parser);
    consume(parser, TOKEN_RPAREN, "Expected ')' after expression");  // closing paren
    return expr;                                   // return inner expression
}

// parses index access using brackets
static ASTNode* parse_index_access(Parser* parser, ASTNode* object) {
    advance(parser);                               // consume '['
    skip_newlines(parser);
    ASTNode* index = parse_expression(parser);     // parse index expression
    skip_newlines(parser);
    consume(parser, TOKEN_RBRACKET, "Expected ']' after index");  // closing bracket
    return ast_create_index_access(object, index); // create access node
}

// parses dot member access with module validation
static ASTNode* parse_member_access(Parser* parser, ASTNode* object) {
    advance(parser);                               // consume '.'
    Token* token = current_token(parser);
    
    // Check if object is a module
    if (object->type == AST_IDENTIFIER) {
        int idx = symbol_index_recursive(parser, object->identifier.name);
        if (!((idx >= 0 && parser->symbols.kinds[idx] == PARSER_SYM_MODULE) ||
              is_known_builtin_module(object->identifier.name))) {
            parser->current--;                      // not a module, backtrack
            return NULL;
        }
    } else if (object->type == AST_INDEX_ACCESS) {
        ASTNode* current = object;
        while (current->type == AST_INDEX_ACCESS) { // traverse to root
            current = current->access.object;
        }
        
        if (current->type == AST_IDENTIFIER) {
            int idx = symbol_index_recursive(parser, current->identifier.name);
            if (!((idx >= 0 && parser->symbols.kinds[idx] == PARSER_SYM_MODULE) ||
                  is_known_builtin_module(current->identifier.name))) {
                parser->current--;                  // not a module, backtrack
                return NULL;
            }
        } else {
            parser->current--;                      // not a module, backtrack
            return NULL;
        }
    } else {
        parser->current--;                          // not a module, backtrack
        return NULL;
    }

    if (token->type == TOKEN_IDENTIFIER || token->type == TOKEN_NUMBER || 
        (token->type >= TOKEN_FUNCTION && token->type <= TOKEN_FALSE)) {
        
        int member_line = token->line;
        int member_col = token->column;
        char* member_name = strdup(token->value);
        
        advance(parser);                           // consume member token
        ASTNode* member_node = ast_create_identifier(member_name, member_line, member_col);
        ASTNode* access_node = ast_create_index_access(object, member_node);
        
        char full_name[512] = "";
        
        ASTNode* temp = access_node;
        char* parts[32];
        int part_count = 0;
        
        while (temp->type == AST_INDEX_ACCESS) {    // collect path parts
            if (part_count >= 31) {                 // too deep: reserve slot for root
                part_count = 0;                     // invalid
                break;                              // exit loop
            }
            if (temp->access.member->type == AST_IDENTIFIER) {
                parts[part_count++] = temp->access.member->identifier.name;
            }
            temp = temp->access.object;
        }
        if (part_count > 0 && temp->type == AST_IDENTIFIER) {
            parts[part_count++] = temp->identifier.name;   // safe: count <= 31
        }
        
        size_t used = 0;                                          // bytes written so far
        for (int i = part_count - 1; i >= 0; i--) {               // build dotted name
            const char* piece = parts[i];                         // next path segment
            size_t piece_len = strlen(piece);                     // its length
            size_t need = piece_len + (used > 0 ? 1 : 0);         // + dot if not first
            if (used + need + 1 >= sizeof(full_name)) break;      // no room: truncate safely
            if (used > 0) full_name[used++] = '.';                // add dot separator
            memcpy(full_name + used, piece, piece_len);           // append segment
            used += piece_len;                                    // advance write cursor
            full_name[used] = '\0';                               // null terminate
        }
        
        const BuiltinSig* builtin = lookup_builtin(full_name);
        int sym_idx = symbol_index_recursive(parser, full_name);
        
        bool is_function = (builtin != NULL) || 
                          (sym_idx >= 0 && parser->symbols.kinds[sym_idx] == PARSER_SYM_FUNCTION);
        bool is_variable = (sym_idx >= 0 && 
                           (parser->symbols.kinds[sym_idx] == PARSER_SYM_VARIABLE ||
                            parser->symbols.kinds[sym_idx] == PARSER_SYM_PARAMETER));
        
        if (is_function) {
            if (check(parser, TOKEN_LPAREN)) {
                free(member_name);
                return parse_call(parser, access_node);  // function call
            } else if (builtin != NULL && check(parser, TOKEN_LBRACKET)) {
                // allow `builtin[index]` as sugar for `builtin()[index]`
                free(member_name);
                return ast_create_call(access_node, NULL);
            } else {
                parser_error_at(parser, member_line, member_col, 
                              (int)utf8_char_len(member_name),
                              "Function '%s' must be called with parentheses '()'",
                              full_name);          // error
                free(member_name);
                return access_node;
            }
        } else if (is_variable) {
            if (check(parser, TOKEN_LPAREN)) {
                parser_error_at(parser, member_line, member_col, 
                              (int)utf8_char_len(member_name),
                              "Variable '%s' cannot be called with parentheses",
                              full_name);          // error
                free(member_name);
                return access_node;
            }
            free(member_name);
            return access_node;                      // variable access
        } else {
            if (check(parser, TOKEN_LPAREN)) {
                free(member_name);
                return parse_call(parser, access_node);  // unknown call
            }
            free(member_name);
            return access_node;                      // unknown access
        }
    }
    
    Token* dot_token = &parser->tokens[parser->current - 1];
    parser_error_at(parser, dot_token->line, dot_token->column, 1,
                    "Expected member name after '.'");  // error
    return object;
}

// parses a prefix expression (primary or unary)
static ASTNode* parse_prefix(Parser* parser) {
    Token* token = current_token(parser);
    switch (token->type) {
        case TOKEN_NUMBER:     return parse_number(parser);
        case TOKEN_STRING:     return parse_string(parser);
        case TOKEN_NONE:       return parse_none(parser);
        case TOKEN_TRUE:
        case TOKEN_FALSE:      return parse_bool(parser);
        case TOKEN_IDENTIFIER: return parse_identifier(parser);
        case TOKEN_LBRACKET:   return parse_table_literal(parser);
        case TOKEN_LPAREN:     return parse_group(parser);
        case TOKEN_MINUS: {
            advance(parser);                           // consume '-'
            ASTNode* operand = parse_precedence(parser, PREC_UNARY);  // parse operand
            if (!operand) {
                parser_error(parser, "Expected expression after unary minus");
                return NULL;
            }
            return ast_create_unary(TOKEN_MINUS, operand);
        }
        case TOKEN_AWAIT: {
            Token* await_kw = advance(parser);                          // consume 'await'
            if (parser->semantic_checks && parser->async_depth == 0 &&
                parser->top_level_depth == 0) {
                parser_error_at(parser, await_kw->line, await_kw->column, 5,
                    "'await' outside of async function");               // error
            }
            ASTNode* operand = parse_precedence(parser, PREC_UNARY);    // parse the awaited expression
            if (!operand) {
                parser_error_at(parser, await_kw->line, await_kw->column + 5, 1,
                    "Expected expression after 'await'");               // error
                return NULL;
            }
            if (parser->semantic_checks) {                              // validate await target
                bool awaitable = false;                                 // whether operand may produce a future
                if (operand->type == AST_CALL) {
                    char full_name[256] = "";                           // resolved call name buffer
                    const char* func_name = resolve_call_name(operand->call.callee,
                                                              full_name, sizeof(full_name));
                    if (func_name) {
                        if (lookup_builtin(func_name)) {
                            awaitable = true;                           // any builtin returns a future
                        } else {
                            int sym_idx = symbol_index_recursive(parser, func_name);
                            if (sym_idx >= 0 && parser->symbols.is_async[sym_idx]) {
                                awaitable = true;                       // user async function
                            }
                        }
                    }
                }
                if (!awaitable) {
                    int err_len = get_node_len(operand);
                    if (err_len < 1) err_len = 1;
                    parser_error_at(parser, operand->line, operand->column, err_len,
                        "'await' requires a call to an async function or builtin");  // error
                }
            }
            return ast_create_await(operand);                           // wrap in await node
        }
        case TOKEN_EOF:
        case TOKEN_NEWLINE:
            return NULL;                             // no expression
        default:
            parser_error(parser, "Expected expression");
            return NULL;
    }
}

// parses a function call
static ASTNode* parse_call(Parser* parser, ASTNode* callee) {
    advance(parser);                               // consume '('
    ASTNodeList* arguments = ast_list_create();     // argument list
    
    skip_newlines(parser);
    if (!check(parser, TOKEN_RPAREN)) {
        while (true) {
            skip_newlines(parser);
            ast_list_add(arguments, parse_expression(parser));  // parse argument
            
            skip_newlines(parser);
            if (!match(parser, TOKEN_COMMA)) break;  // no more args
            
            skip_newlines(parser);
            if (check(parser, TOKEN_RPAREN)) {       // check for trailing comma
                Token* comma_token = &parser->tokens[parser->current - 1];  // the comma we just consumed
                parser_error_at(parser, comma_token->line, comma_token->column, 1,
                               "Extra comma at the end of the arguments");
                break;
            }
        }
    }
    skip_newlines(parser);
    consume(parser, TOKEN_RPAREN, "Expected ')' after arguments");  // closing paren
    return ast_create_call(callee, arguments);      // create call node
}

// parses an infix expression (binary, call, or access)
static ASTNode* parse_infix(Parser* parser, ASTNode* left) {
    Token* token = current_token(parser);

    switch (token->type) {
        case TOKEN_LPAREN:
            return parse_call(parser, left);         // function call
        case TOKEN_LBRACKET:
            return parse_index_access(parser, left); // index access
        case TOKEN_DOT: {
            int pos_before = parser->current;
            ASTNode* result = parse_member_access(parser, left);  // member access
            if (!result || parser->current == pos_before) {
                return left;                         // not a member access
            }
            return result;
        }
        
        case TOKEN_IF: {
            Token* if_token = advance(parser);       // consume 'if'
            
            ASTNode* condition = parse_expression(parser);  // parse condition
            
            if (!condition) {
                parser_error_at(parser, if_token->line, if_token->column, 2,
                                "Expected condition after 'if'");
                return left;
            }

            parser_check_condition(parser, condition, "Ternary");  // validate condition
            
            consume(parser, TOKEN_ELSE, "Expected 'else' in ternary expression");  // 'else'
            
            ASTNode* false_expr = parse_precedence(parser, PREC_OR);  // false branch
            
            if (check(parser, TOKEN_ELSE) || check(parser, TOKEN_IF)) {
                Token* next_token = current_token(parser);
                int remaining_len = get_line_length(parser->source, next_token->line) - (next_token->column - 1);
                if (remaining_len < 1) remaining_len = 1;
                parser_error_at(parser, next_token->line, next_token->column, remaining_len,
                    "Only one 'else' allowed in ternary expression. Use if/else if/else for multiple conditions");
                while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) advance(parser);
                return ast_create_ternary(condition, left, false_expr, if_token->line, if_token->column);
            }
            return ast_create_ternary(condition, left, false_expr, if_token->line, if_token->column);
        }

        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_NOT_EQUAL:
        case TOKEN_LESS:
        case TOKEN_GREATER:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:
        case TOKEN_AND:
        case TOKEN_OR: {
            advance(parser);                           // consume operator
            Precedence prec = get_precedence(token->type);
            ASTNode* right = parse_precedence(parser, prec);  // parse right operand
            
            if (!right) {
                return left;
            }
            
            if (parser->semantic_checks && 
                (token->type == TOKEN_AND || token->type == TOKEN_OR)) {
                if (!is_explicit_condition(left)) {
                    parser_error_at(parser, left->line, left->column, get_node_len(left),
                        "Logical operator '%s' requires explicit condition",
                        binary_op_name(token->type));  // error
                }
                if (!is_explicit_condition(right)) {
                    parser_error_at(parser, right->line, right->column, get_node_len(right),
                        "Logical operator '%s' requires explicit condition",
                        binary_op_name(token->type));  // error
                }
            }
            
            return ast_create_binary(token->type, left, right);
        }
        case TOKEN_EQUAL: {
            advance(parser);                           // consume '='
            ASTNode* right = parse_precedence(parser, PREC_ASSIGNMENT - 1);  // parse value
            if (left->type == AST_IDENTIFIER) {
                int idx = symbol_index_recursive(parser, left->identifier.name);
                if (idx >= 0 && parser->symbols.is_constant[idx]) {
                    parser_error_at(parser, left->line, left->column, 
                                (int)utf8_char_len(left->identifier.name),
                                "Cannot reassign constant '%s'", left->identifier.name);  // error
                }
                return ast_create_var_assign(
                    left->identifier.name, right, false, NULL,
                    token->line, token->column);
            } else if (left->type == AST_INDEX_ACCESS) {
                // walk the entire access chain down to the root node
                ASTNode* root = left;
                while (root->type == AST_INDEX_ACCESS) {
                    root = root->access.object;
                }

                char* name = NULL;
                if (root->type == AST_IDENTIFIER) {
                    name = root->identifier.name;
                    int idx = symbol_index_recursive(parser, name);
                    if (idx >= 0 && parser->symbols.is_constant[idx]) {
                        parser_error_at(parser, root->line, root->column,
                                    (int)utf8_char_len(name),
                                    "Cannot modify element of constant '%s'", name);  // error
                    }
                }
                return ast_create_var_assign(
                    name, right, false, left,
                    token->line, token->column);
            }
            parser_error_at(parser, left->line, left->column, get_node_len(left),
                            "Invalid assignment target");
            return NULL;
        }
        default:
            return NULL;                             // not an infix operator
    }
}

// core pratt parser that handles precedence climbing
static ASTNode* parse_precedence(Parser* parser, Precedence precedence) {
    if (parser->expr_depth >= MAX_EXPR_DEPTH) {     // dos guard: nested parens/tables/unary
        Token* tok = current_token(parser);
        parser_error_at(parser, tok->line, tok->column,
                        tok->value ? (int)utf8_char_len(tok->value) : 1,
                        "Expression nesting too deep (max %d)", MAX_EXPR_DEPTH);
        return NULL;
    }
    parser->expr_depth++;                           // enter one Pratt level

    ASTNode* left = parse_prefix(parser);           // parse prefix expression
    
    if (!left) {
        parser->expr_depth--;                       // unwind before early return
        return NULL;                                // no expression
    }
    
    int prev_pos = -1;                              // prevent infinite loops
    
    while (true) {
        if (parser->current == prev_pos) {
            break;                                  // stuck, exit
        }
        prev_pos = parser->current;

        if (++parser->chain_depth > MAX_CHAIN_DEPTH) {   // DoS guard: 1+1+1+... or a.b.c...
            Token* tk = current_token(parser);
            parser_error_at(parser, tk->line, tk->column,
                            tk->value ? (int)utf8_char_len(tk->value) : 1,
                            "Operator chain too long (max %d)", MAX_CHAIN_DEPTH);
            parser->chain_depth = 0;
            parser->expr_depth--;
            return left;                            // keep partial tree linked in
        }

        Token* token = current_token(parser);
        Precedence current_prec = get_precedence(token->type);
        if (token->type == TOKEN_LPAREN || token->type == TOKEN_LBRACKET || token->type == TOKEN_DOT) {
            current_prec = PREC_CALL;               // call precedence
        }
        if (current_prec <= precedence) break;      // stop if lower precedence
        
        ASTNode* new_left = parse_infix(parser, left);  // parse infix
        
        if (!new_left) {
            parser->expr_depth--;                   // unwind before early return
            return left;                            // no more infix
        }
        
        left = new_left;                            // continue with new left
    }
    parser->chain_depth = 0;                        // reset for sibling expressions
    parser->expr_depth--;                           // leave Pratt level
    return left;
}

// checks if a token type can start an expression
static bool is_valid_expr_start(SinterTokenType type) {
    return type == TOKEN_IDENTIFIER ||
           type == TOKEN_NUMBER ||
           type == TOKEN_STRING ||
           type == TOKEN_NONE ||
           type == TOKEN_TRUE ||
           type == TOKEN_FALSE ||
           type == TOKEN_LPAREN ||
           type == TOKEN_LBRACKET ||
           type == TOKEN_MINUS ||
           type == TOKEN_AWAIT;
}

static ASTNode* parse_constant_declaration(Parser* parser) {
    Token* const_kw = advance(parser);             // consume 'constant'
    
    if (!check(parser, TOKEN_IDENTIFIER)) {
        parser_error_at(parser, const_kw->line, const_kw->column + 9, 1,
                       "Expected variable name after 'constant'");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);                        // skip to line end
        }
        return NULL;
    }
    
    Token* name = advance(parser);                 // consume name
    
    if (!match(parser, TOKEN_EQUAL)) {
        parser_error_at(parser, name->line, name->column, 
                       (int)utf8_char_len(name->value),
                       "Constant must be initialized with '='");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);                        // skip to line end
        }
        return NULL;
    }
    
    if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF)) {
        parser_error_at(parser, name->line, 
                       name->column + (int)utf8_char_len(name->value) + 1, 
                       1,
                       "Expected expression after '='");  // error
        
        parser_declare_symbol(parser, name->value, PARSER_SYM_CONSTANT,
                            TYPE_ANY, 0, name->line, name->column);  // declare anyway
        
        return NULL;
    }
    
    if (!is_valid_expr_start(current_token(parser)->type)) {
        Token* bad_token = current_token(parser);
        
        if (bad_token->type == TOKEN_CONSTANT) {
            parser_error_at(parser, bad_token->line, 
                        bad_token->column + (int)utf8_char_len(bad_token->value) + 1, 
                        1,
                        "Expected variable name after 'constant'");  // error
        }
        
        parser_declare_symbol(parser, name->value, PARSER_SYM_CONSTANT,
                            TYPE_ANY, 0, name->line, name->column);  // declare anyway
        
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);                        // skip to line end
        }
        return NULL;
    }
    
    ASTNode* value = parse_expression(parser);     // parse constant value
    if (!value) {
        parser_declare_symbol(parser, name->value, PARSER_SYM_CONSTANT,
                            TYPE_ANY, 0, name->line, name->column);  // declare anyway
        return NULL;
    }
    
    ValueType value_type = parser->semantic_checks ? infer_expression_type(parser, value) : TYPE_ANY;
    if (value_type == TYPE_ERROR) value_type = TYPE_ANY;
    
    parser_declare_symbol(parser, name->value, PARSER_SYM_CONSTANT,
                         value_type, 0, name->line, name->column);  // declare constant
    
    if (value->type == AST_LITERAL_NUMBER) {       // store known constant value
        int idx = symbol_index_in_scope(parser, name->value, parser->symbols.current_scope);
        if (idx >= 0) {
            parser_symbol_set_const(parser, idx, true, value->literal_number.number_value);
        }
    }
    
    return ast_create_var_assign(name->value, value, true, NULL, 
                                name->line, name->column);
}

// parses an expression using Pratt parser
static ASTNode* parse_expression(Parser* parser) {
    skip_newlines(parser);                         // skip whitespace
    if (check(parser, TOKEN_EOF)) {
        return NULL;                                // no expression
    }
    ASTNode* expr = parse_precedence(parser, PREC_NONE);  // parse with lowest precedence
    if (expr && parser->semantic_checks) {
        infer_expression_type(parser, expr);       // type-check expression
    }
    return expr;
}

// parses a variable declaration or assignment
static ASTNode* parse_var_decl_or_assign(Parser* parser) {
    Token* idents[32];                             // identifiers for multi-assignment
    int ident_count = 0;
    
    idents[ident_count++] = current_token(parser);  // first identifier
    advance(parser);
    
    bool had_comma = false;
    while (match(parser, TOKEN_COMMA)) {           // check for comma
        had_comma = true;
        if (check(parser, TOKEN_IDENTIFIER)) {
            idents[ident_count++] = current_token(parser);
            advance(parser);
        } else {
            break;
        }
    }
    
    if (ident_count > 1) {
        for (int i = 0; i < ident_count; i++) {    // declare all variables
            if (!parser_is_declared(parser, idents[i]->value)) {
                parser_declare_symbol(parser, idents[i]->value, PARSER_SYM_VARIABLE,
                                    TYPE_ANY, 0, idents[i]->line, idents[i]->column);
            }
        }
        parser_error_at(parser, idents[1]->line, idents[1]->column,
                      (int)utf8_char_len(idents[1]->value),
                      "Multiple assignment is restricted");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) advance(parser);
        return NULL;
    }
    
    if (had_comma) {
        if (!parser_is_declared(parser, idents[0]->value)) {
            parser_declare_symbol(parser, idents[0]->value, PARSER_SYM_VARIABLE,
                                TYPE_ANY, 0, idents[0]->line, idents[0]->column);
        }
        parser_error_at(parser, idents[0]->line, 
                      idents[0]->column + (int)utf8_char_len(idents[0]->value), 1,
                       "Extra comma at the end of assignment");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) advance(parser);
        return NULL;
    }
    
    Token* name = idents[0];
    consume(parser, TOKEN_EQUAL, "Expected '=' in assignment");  // '='
    
    if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF)) {
        parser_error_at(parser, name->line, name->column + (int)utf8_char_len(name->value) + 1, 1,
                       "Expected expression after '='");  // error
        return ast_create_var_assign(name->value, NULL, !parser_is_declared(parser, name->value), NULL,
                                    name->line, name->column);
    }
    
    ASTNode* value = parse_expression(parser);
    bool is_declaration = !parser_is_declared(parser, name->value);
    
    if (!is_declaration) {
        int idx = symbol_index_recursive(parser, name->value);
        if (idx >= 0 && parser->symbols.is_constant[idx]) {
            parser_error_at(parser, name->line, name->column, 
                          (int)utf8_char_len(name->value),
                          "Cannot reassign constant '%s'", name->value);  // error
        }
    }
    
    if (match(parser, TOKEN_COMMA)) {              // trailing comma
        if (check(parser, TOKEN_NEWLINE)) {
            if (is_declaration) {
                parser_declare_symbol(parser, name->value, PARSER_SYM_VARIABLE,
                                    TYPE_ANY, 0, name->line, name->column);
            }
            Token* comma = &parser->tokens[parser->current - 1];
            parser_error_at(parser, comma->line, comma->column, 1,
                           "Extra comma at the end of the statement");  // error
            return ast_create_var_assign(name->value, value, false, NULL, name->line, name->column);
        }
        
        if (is_declaration) {
            parser_declare_symbol(parser, name->value, PARSER_SYM_VARIABLE,
                                TYPE_ANY, 0, name->line, name->column);
            is_declaration = false;
        }
        ASTNode* second = parse_expression(parser);
        int len = second ? get_node_len(second) : 1;
        parser_error_at(parser, second->line, second->column, len,
                       "Multiple return values are restricted");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) advance(parser);
        return ast_create_var_assign(name->value, value, false, NULL, name->line, name->column);
    }
    
    if (!parser->semantic_checks) {
        return ast_create_var_assign(name->value, value, is_declaration, NULL,
                                    name->line, name->column);
    }

    if (is_declaration) {
        if (value) {
            ValueType value_type = infer_expression_type(parser, value);
            if (value_type != TYPE_ERROR) {
                parser_declare_symbol(parser, name->value, PARSER_SYM_VARIABLE,
                                    value_type, 0, name->line, name->column);  // declare with inferred type
                int idx = symbol_index_recursive(parser, name->value);
                if (idx >= 0 && value->type == AST_LITERAL_NUMBER) {
                    parser_symbol_set_const(parser, idx, true, value->literal_number.number_value);
                }
            }
        }
    } else {
        int idx = symbol_index_recursive(parser, name->value);
        if (parser->symbols.kinds[idx] != PARSER_SYM_VARIABLE &&
            parser->symbols.kinds[idx] != PARSER_SYM_PARAMETER) {
            parser_error_at(parser, name->line, name->column, (int)utf8_char_len(name->value),
                "Cannot assign to '%s' (not a variable)", name->value);  // error
        } else if (value) {
            ValueType new_type = infer_expression_type(parser, value);
            parser->symbols.types[idx] = (new_type != TYPE_ERROR && new_type != TYPE_UNKNOWN) 
                                        ? new_type : parser->symbols.types[idx];  // update type
            parser_symbol_clear_const(parser, idx);
            if (value->type == AST_LITERAL_NUMBER) {
                parser_symbol_set_const(parser, idx, true, value->literal_number.number_value);
            }
        }
    }

    return ast_create_var_assign(name->value, value, is_declaration, NULL,
                                 name->line, name->column);
}

// parses a function declaration with parameters and body
static ASTNode* parse_function(Parser* parser) {
    advance(parser);                               // consume 'function'
    Token* name = consume(parser, TOKEN_IDENTIFIER, "Expected function name");
    if (!name) return NULL;

    consume(parser, TOKEN_LPAREN, "Expected '(' after function name");  // '('
    ASTNodeList* params = ast_list_create();        // parameter list
    if (!check(parser, TOKEN_RPAREN)) {
        while (true) {
            if (check(parser, TOKEN_RPAREN) || check(parser, TOKEN_EOF)) {
                break;                              // end of params
            }
            
            Token* param_name = consume(parser, TOKEN_IDENTIFIER, "Expected parameter name");
            if (!param_name) {
                break;                              // error
            }
            
            ASTNode* param = ast_create_param(param_name->value, param_name->line, param_name->column);
            ast_list_add(params, param);            // add parameter
            
            if (!match(parser, TOKEN_COMMA)) break;  // no more params
        }
    }
    consume(parser, TOKEN_RPAREN, "Expected ')' after parameters");  // ')'

    // reject duplicate function declarations in the same scope
    int existing = symbol_index_in_scope(parser, name->value, parser->symbols.current_scope);
    if (existing >= 0 &&
        parser->symbols.kinds[existing] == PARSER_SYM_FUNCTION &&
        parser->symbols.decl_lines[existing] != name->line) {
        parser_error_at(parser, name->line, name->column,
                       (int)utf8_char_len(name->value),
                       "Duplicate function '%s'", name->value);    // report duplicate
    }

    parser_declare_symbol(parser, name->value, PARSER_SYM_FUNCTION,
                          TYPE_FUNCTION, params->count, name->line, name->column);  // declare function (no-op on duplicate)

    int func_sym_idx = symbol_index_in_scope(parser, name->value, parser->symbols.current_scope);  // resolve just-declared symbol in current scope
    if (func_sym_idx >= 0) parser_symbol_set_async(parser, func_sym_idx, parser->pending_async);  // mark async

    parser->function_depth++;                       // enter function
    parser->top_level_depth--;                      // no longer top-level
    if (parser->pending_async) parser->async_depth++;  // enter async context
    parser->symbols.current_scope++;                // new scope for params

    for (int i = 0; i < params->count; i++) {
        ASTNode* param = params->nodes[i];
        parser_declare_symbol(parser, param->param.name, PARSER_SYM_PARAMETER,
                              TYPE_ANY, 0, param->line, param->column);  // declare parameter
    }

    parser->expecting_indented_block = true;
    ASTNode* body = parse_block(parser, true, "function");  // parse function body

    parser_exit_scope(parser);                     // exit parameter scope
    if (parser->pending_async) parser->async_depth--;  // exit async context
    parser->top_level_depth++;                      // back to top-level
    parser->function_depth--;                       // exit function

    return ast_create_function(name->value, params, body, name->line, name->column);
}

// parses an if statement with else if and else clauses
static ASTNode* parse_if_statement(Parser* parser) {
    Token* kw_token = advance(parser);              // consume if
    
    if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) || 
        check(parser, TOKEN_INDENT)) {
        parser_error_at(parser, kw_token->line, kw_token->column + 2,
                      1, "Expected condition after 'if'");  // error
        
        skip_newlines(parser);
        if (match(parser, TOKEN_INDENT)) {         // skip indented block if any
            int depth = 1;
            while (depth > 0 && !check(parser, TOKEN_EOF)) {
                if (check(parser, TOKEN_INDENT)) depth++;
                if (check(parser, TOKEN_DEDENT)) depth--;
                advance(parser);
            }
        }
        return NULL;
    }
    
    ASTNode* condition = parse_expression(parser); // parse condition
    if (!condition) {
        int remaining_len = get_line_length(parser->source, kw_token->line) - (kw_token->column - 1);
        if (remaining_len < 1) remaining_len = 1;
        parser_error_at(parser, kw_token->line, kw_token->column + 2,
                     remaining_len, "Expected condition after 'if'");  // error
        return NULL;
    }

    parser_check_condition(parser, condition, "If");  // validate condition

    parser->expecting_indented_block = true;
    parser->symbols.current_scope++;                // new scope for then branch
    ASTNode* then_branch = parse_block(parser, true, "if");  // parse then branch
    parser_exit_scope(parser);                      // exit then branch scope
    
    ASTNode* elif_chain = NULL;                    // chain of else if clauses
    ASTNode* else_branch = NULL;                   // else clause
    
    skip_newlines(parser);
    
    ASTNode* elif_tail = NULL;
    
    while (match(parser, TOKEN_ELSE)) {            // check for else
        Token* else_kw_token = &parser->tokens[parser->current - 1];  // the 'else' token
        if (++parser->chain_depth > MAX_CHAIN_DEPTH) {   // DoS guard: if/else if/else if/...
            parser_error_at(parser, else_kw_token->line, else_kw_token->column, 4,
                            "Else-if chain too long (max %d)", MAX_CHAIN_DEPTH);
            parser->chain_depth = 0;
            break;
        }
        if (match(parser, TOKEN_IF)) {             // this is else if on same line
            Token* else_if_token = &parser->tokens[parser->current - 1];  // the if token
            
            if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) || 
                check(parser, TOKEN_INDENT)) {
                parser_error_at(parser, else_if_token->line, else_if_token->column + 2,
                              1, "Expected condition after 'if'");  // error
                
                skip_newlines(parser);
                if (match(parser, TOKEN_INDENT)) {  // skip indented block if any
                    int depth = 1;
                    while (depth > 0 && !check(parser, TOKEN_EOF)) {
                        if (check(parser, TOKEN_INDENT)) depth++;
                        if (check(parser, TOKEN_DEDENT)) depth--;
                        advance(parser);
                    }
                }
                break;
            }
            
            ASTNode* elif_condition = parse_expression(parser);  // parse else if condition
            if (!elif_condition) {
                int remaining_len = get_line_length(parser->source, else_if_token->line) - (else_if_token->column - 1);
                if (remaining_len < 1) remaining_len = 1;
                parser_error_at(parser, else_if_token->line, else_if_token->column + 2,
                             remaining_len, "Expected condition after 'if'");  // error
                break;
            }
            
            parser_check_condition(parser, elif_condition, "If");  // validate condition
            
            parser->expecting_indented_block = true;
            parser->symbols.current_scope++;        // new scope for else if branch
            ASTNode* elif_then = parse_block(parser, true, "if");  // parse else if then branch
            parser_exit_scope(parser);              // exit else if branch scope
            
            ASTNode* elif_node = ast_create_if(elif_condition, elif_then, NULL, NULL);  // use ast_create_if instead of manual malloc
            
            if (!elif_chain) {                     // first else if
                elif_chain = elif_node;
                elif_tail = elif_node;
            } else {                               // append to chain
                elif_tail->if_stmt.elif_chain = elif_node;
                elif_tail = elif_node;
            }
            
            skip_newlines(parser);
        } else {
            skip_newlines(parser);                 // allow newline before indented block
            parser->expecting_indented_block = true;
            parser->symbols.current_scope++;        // new scope for else branch
            else_branch = parse_block(parser, true, "else");  // parse else block
            parser_exit_scope(parser);              // exit else branch scope
            if (elif_tail) {
                elif_tail->if_stmt.else_branch = else_branch;  // only on last elif
            }
            break;                                 // else must be last
        }
    }
    
    parser->chain_depth = 0;                       // reset for sibling statements

    if (elif_chain) {
        return ast_create_if(condition, then_branch, elif_chain, NULL);  // else branch on last elif
    } else {
        return ast_create_if(condition, then_branch, NULL, else_branch);  // else branch directly on if
    }
}

// checks if a node is a valid constant case pattern
static bool is_valid_case_pattern(ASTNode* node) {
    if (!node) return false;                                        // null is invalid
    if (node->type == AST_LITERAL_NUMBER ||
        node->type == AST_LITERAL_STRING ||
        node->type == AST_LITERAL_BOOL ||
        node->type == AST_LITERAL_NONE) return true;                // direct literal
    if (node->type == AST_UNARY && node->unary.op == TOKEN_MINUS &&
        node->unary.operand->type == AST_LITERAL_NUMBER) return true;  // negative number
    return false;                                                   // tables/functions/etc are invalid
}

// checks if a token type is a valid import segment
static bool is_valid_import_segment(SinterTokenType type) {
    if (type == TOKEN_IDENTIFIER) return true;
    if (type >= TOKEN_FUNCTION && type <= TOKEN_FALSE) return true;
    if (type == TOKEN_NUMBER || type == TOKEN_STRING) return true;
    return false;
}

// parses match variable with indented case branches
static ASTNode* parse_match_statement(Parser* parser) {
    Token* match_kw = advance(parser);                              // consume 'match'
    if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) ||
        check(parser, TOKEN_INDENT)) {
        parser_error_at(parser, match_kw->line, match_kw->column + 5, 1,
                        "Expected expression after 'match'");       // missing subject
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) advance(parser);
        return NULL;
    }

    ASTNode* subject = parse_expression(parser);                    // parse subject expression
    if (!subject) {
        parser_error_at(parser, match_kw->line, match_kw->column + 5, 1,
                        "Expected expression after 'match'");       // invalid subject
        return NULL;
    }

    ValueType subject_type = TYPE_ANY;                              // inferred subject type
    bool subject_type_ok = true;                                    // whether subject passed check
    if (parser->semantic_checks) {
        subject_type = infer_expression_type(parser, subject);      // infer subject type
        if (subject_type == TYPE_TABLE || subject_type == TYPE_FUNCTION) {
            parser_error_at(parser, subject->line, subject->column,
                            get_node_len(subject),
                            "Match subject must be a number, string, boolean, or none, got %s",
                            type_name(subject_type));               // unsupported subject type
            subject_type_ok = false;                                // suppress per-case checks
        } else if (subject_type == TYPE_ERROR) {
            subject_type_ok = false;                                // suppress per-case checks
        }
    }

    skip_newlines(parser);
    if (!match(parser, TOKEN_INDENT)) {
        parser_error_at(parser, match_kw->line, match_kw->column, 1,
                        "Expected indented block after 'match'");   // missing match block
        return NULL;
    }

    ASTNodeList* cases = ast_list_create();                         // non-default cases
    ASTNode* default_case = NULL;                                   // optional default case

    while (!check(parser, TOKEN_EOF) && !check(parser, TOKEN_DEDENT)) {
        skip_newlines(parser);
        if (check(parser, TOKEN_DEDENT) || check(parser, TOKEN_EOF)) break;

        if (!check(parser, TOKEN_CASE)) {
            Token* tok = current_token(parser);
            parser_error_at(parser, tok->line, tok->column,
                            tok->value ? (int)utf8_char_len(tok->value) : 1,
                            "Expected 'case' in match block");      // not a case
            while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF) &&
                   !check(parser, TOKEN_DEDENT)) advance(parser);
            continue;
        }

        Token* case_kw = advance(parser);                           // consume 'case'
        ASTNodeList* patterns = ast_list_create();                  // empty list means default

        if (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF) &&
            !check(parser, TOKEN_INDENT)) {
            while (true) {
                ASTNode* pattern = parse_precedence(parser, PREC_OR);  // parse one constant pattern
                if (!pattern) break;                                   // no pattern on this line

                if (!is_valid_case_pattern(pattern)) {
                    parser_error_at(parser, pattern->line, pattern->column, get_node_len(pattern),
                                    "Match case pattern must be a number, string, boolean, or none constant");
                } else if (subject_type_ok && parser->semantic_checks &&
                           subject_type != TYPE_ANY && subject_type != TYPE_UNKNOWN) {
                    ValueType pat_type = infer_expression_type(parser, pattern);  // infer pattern type
                    if (pat_type != TYPE_ANY && pat_type != TYPE_UNKNOWN &&
                        pat_type != TYPE_ERROR && pat_type != subject_type) {
                        parser_error_at(parser, pattern->line, pattern->column,
                                        get_node_len(pattern),
                                        "Match case pattern type %s can never match subject type %s",
                                        type_name(pat_type), type_name(subject_type));  // unreachable case
                    }
                }
                ast_list_add(patterns, pattern);                      // store this alternative

                if (!match(parser, TOKEN_OR)) break;                  // no 'or' separator, list done
                Token* or_kw = &parser->tokens[parser->current - 1];  // the 'or' just consumed

                if (patterns->count >= MAX_CASE_PATTERNS) {           // 'or' chain too long
                    parser_error_at(parser, or_kw->line, or_kw->column, 2,
                                    "Too many 'or' patterns in a case (max %d)",
                                    MAX_CASE_PATTERNS);
                    while (!check(parser, TOKEN_NEWLINE) &&           // skip leftover alternatives
                           !check(parser, TOKEN_EOF)) advance(parser);
                    break;
                }

                skip_newlines(parser);                                // allow 'or' to start a new line
                if (!is_valid_expr_start(current_token(parser)->type)) {
                    parser_error_at(parser, or_kw->line, or_kw->column, 2,
                                    "Expected constant pattern after 'or'");  // dangling 'or'
                    break;
                }
            }
        }

        parser->symbols.current_scope++;                            // new scope for case body
        ASTNode* body = parse_block(parser, true, "case");          // parse indented case body
        parser_exit_scope(parser);                                  // exit case body scope
        ASTNode* case_node = ast_create_case(patterns, body,
                                             case_kw->line, case_kw->column);

        if (patterns->count == 0) {                                 // default case
            if (default_case) {
                parser_error_at(parser, case_kw->line, case_kw->column, 4,
                                "Only one default 'case' allowed");  // duplicate default
            } else {
                default_case = case_node;                           // store default case

                skip_newlines(parser);                              // look past blank lines
                if (check(parser, TOKEN_CASE)) {                    // another case follows default
                    Token* next_case = current_token(parser);
                    parser_error_at(parser, next_case->line, next_case->column, 4,
                                    "Default 'case' must be the last case");  // default not last

                    int depth = 0;                                  // indent nesting for recovery
                    while (!check(parser, TOKEN_EOF)) {
                        if (check(parser, TOKEN_INDENT)) {
                            depth++;                                // enter nested block
                        } else if (check(parser, TOKEN_DEDENT)) {
                            if (depth == 0) break;                  // match-level DEDENT reached
                            depth--;                                // exit nested block
                        }
                        advance(parser);                            // skip this token
                    }
                    ast_free_node(case_node);                       // discard orphaned default
                    default_case = NULL;                            // reset, nothing stored
                    break;                                          // exit match loop
                }
            }
        } else {
            ast_list_add(cases, case_node);                         // add non-default case
        }

        skip_newlines(parser);
    }

    match(parser, TOKEN_DEDENT);                                    // consume match block dedent
    return ast_create_match(subject, cases, default_case,
                            match_kw->line, match_kw->column);
}

// parses a for loop with range, table, or condition-based iteration
static ASTNode* parse_for_statement(Parser* parser) {
    Token* for_kw = advance(parser);               // consume 'for'
    skip_newlines(parser);

    ASTNode* condition = NULL;
    char* var_name = NULL;
    ASTNode* start = NULL, *end = NULL, *step = NULL;
    int var_line = for_kw->line;
    int var_col = for_kw->column;
    bool is_table_iter = false;
    ASTNode* var_expr = NULL;

    if (!check(parser, TOKEN_IDENTIFIER) && !check(parser, TOKEN_LBRACKET)) {        // not an identifier or bracket
        Token* bad_token = current_token(parser);
        int len = bad_token->value ? (int)utf8_char_len(bad_token->value) : 1;
        if (bad_token->type == TOKEN_STRING) {
            len += 2;
        }
        const char* got = NULL;
        switch (bad_token->type) {
            case TOKEN_NUMBER: got = "number"; break;
            case TOKEN_STRING: got = "string"; break;
            case TOKEN_TRUE:
            case TOKEN_FALSE: got = "boolean"; break;
            default: got = token_type_name(bad_token->type); break;
        }
        parser_error_at(parser, bad_token->line, bad_token->column, len,
                        "Expected variable name or condition, got %s", got);  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);
        }
        return NULL;
    }

    bool is_range_loop = false;
    bool is_table_loop = false;
    char* key_name = NULL;                          // optional "for k, v in table" key variable
    int key_line = var_line, key_col = var_col;    // key variable source position
    if (check_next(parser, TOKEN_COMMA)) {          // "for k, v in table" key-value form
        if (peek(parser, 2)->type != TOKEN_IDENTIFIER ||
            peek(parser, 3)->type != TOKEN_IN) {   // shape must be ident , ident in
            Token* bad = peek(parser, 1);
            parser_error_at(parser, bad->line, bad->column, bad->value ? (int)utf8_char_len(bad->value) : 1,
                            "Expected 'variable, in' after 'for' key variable");
            while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                advance(parser);
            }
            return NULL;
        }
        is_table_loop = true;
        Token* key_tok = advance(parser);            // consume key variable name
        key_line = key_tok->line;
        key_col = key_tok->column;
        key_name = strdup(key_tok->value);
        advance(parser);                            // consume ','
        Token* id_tok = advance(parser);            // consume value variable name
        var_line = id_tok->line;
        var_col = id_tok->column;
        var_name = strdup(id_tok->value);
        advance(parser);                            // consume 'in'
    } else if (check_next(parser, TOKEN_EQUAL)) {
        is_range_loop = true;
        Token* id_tok = advance(parser);            // consume variable name
        var_line = id_tok->line;
        var_col = id_tok->column;
        var_name = strdup(id_tok->value);
        advance(parser);                            // consume '='
    } else if (check_next(parser, TOKEN_IN)) {
        is_table_loop = true;
        Token* id_tok = advance(parser);            // consume variable name
        var_line = id_tok->line;
        var_col = id_tok->column;
        var_name = strdup(id_tok->value);
        advance(parser);                            // consume 'in'
    } else if (check_next(parser, TOKEN_LBRACKET)) {
        int saved_pos = parser->current;
        ASTNode* target = parse_prefix(parser);
        while (check(parser, TOKEN_LBRACKET)) {
            target = parse_index_access(parser, target);
        }
        if (check(parser, TOKEN_EQUAL)) {
            is_range_loop = true;
            var_expr = target;
            var_line = target->line;
            var_col = target->column;
            advance(parser); // consume '='
        } else if (check(parser, TOKEN_IN)) {
            is_table_loop = true;
            var_expr = target;
            var_line = target->line;
            var_col = target->column;
            advance(parser); // consume 'in'
        } else {
            parser->current = saved_pos;
            if (target) ast_free_node(target);
        }
    }
    if (is_range_loop || is_table_loop) {
        if (is_table_loop) {
            start = parse_expression(parser);       // parse table expression
            is_table_iter = true;                   // table iteration
            if (start && parser->semantic_checks) {
                ValueType start_type = infer_expression_type(parser, start);
                if (start_type != TYPE_TABLE && start_type != TYPE_ANY && start_type != TYPE_UNKNOWN) {
                    parser_error_at(parser, start->line, start->column, get_node_len(start),
                                "For loop table must be a table, got %s", type_name(start_type));  // error
                }
            }
        } else {
            start = parse_expression(parser);       // parse start value
            if (start) {
                parser_check_number_expr(parser, start, "For loop start");  // validate number
            }
            if (check(parser, TOKEN_COMMA)) {
                Token* comma_token = advance(parser);    // consume comma
                if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) || 
                    check(parser, TOKEN_INDENT)) {
                    parser_error_at(parser, comma_token->line, comma_token->column + 2, 1,
                                "Expected end value after ','");  // error
                    if (var_name) free(var_name);
                    if (var_expr) ast_free_node(var_expr);
                    var_name = NULL;
                    var_expr = NULL;
                } else {
                    end = parse_expression(parser);     // parse end value
                    if (end) {
                        parser_check_number_expr(parser, end, "For loop end");  // validate number
                    }
                    if ((var_name || var_expr) && match(parser, TOKEN_COMMA)) {  // optional step
                        Token* comma2_token = &parser->tokens[parser->current - 1];
                        if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) || 
                            check(parser, TOKEN_INDENT)) {
                            parser_error_at(parser, comma2_token->line, comma2_token->column + 2, 1,
                                        "Expected step value after ','");  // error
                        } else {
                            step = parse_expression(parser);  // parse step
                            if (step) {
                                parser_check_number_expr(parser, step, "For loop step");  // validate number
                                double step_val;
                                if (step && evaluate_numeric_constant(parser, step, &step_val) && step_val == 0.0) {
                                    parser_error_at(parser, step->line, step->column, 0, "For loop step cannot be zero");  // error
                                }
                            }
                        }
                    }
                }
            } else {
                parser_error_at(parser, start->line, start->column + get_node_len(start), 1,
                                "Expected comma after start value");  // error
                if (var_name) free(var_name);
                if (var_expr) ast_free_node(var_expr);
                var_name = NULL;
                var_expr = NULL;
            }
        }
    } else {
        condition = parse_expression(parser);       // parse condition
        if (condition) {
            parser_check_condition(parser, condition, "For");  // validate condition
        }
    }

    parser->loop_depth++;                           // enter loop

    parser->symbols.current_scope++;                // new scope for loop variable
    if (var_name) {
        ValueType vtype = is_table_iter ? TYPE_ANY : TYPE_NUMBER;
        parser_declare_symbol(parser, var_name, PARSER_SYM_VARIABLE, vtype, 0, var_line, var_col);  // declare variable
    }
    if (key_name) {                                // "for k, v in table": key declared alongside value
        parser_declare_symbol(parser, key_name, PARSER_SYM_VARIABLE, TYPE_ANY, 0, key_line, key_col);  // declare key
    }
    parser->expecting_indented_block = true;
    ASTNode* body = parse_block(parser, true, "for");  // parse loop body
    parser_exit_scope(parser);                     // exit loop scope
    parser->loop_depth--;                           // exit loop

    ASTNode* result = ast_create_for(var_name, key_name, var_expr, condition, start, end, step, body, for_kw->line, for_kw->column);
    if (var_name) free(var_name);                   // free variable name
    if (key_name) free(key_name);                   // free key variable name
    return result;
}

// parses an import statement with module file loading and optional alias
static ASTNode* parse_import_statement(Parser* parser) {
    Token* import_kw = advance(parser);             // consume 'import'
    char* module_path = (char*)malloc(128);         // module path buffer
    int path_len = 0, path_cap = 128;
    module_path[0] = '\0';

#define APPEND_PATH(s) do { \
    int slen = (int)strlen(s); \
    if (path_len + slen + 2 >= path_cap) { \
        path_cap = (path_len + slen + 2) * 2; \
        module_path = (char*)realloc(module_path, path_cap); \
    } \
    strcat(module_path, s); \
    path_len += slen; \
} while(0)

    Token* first = current_token(parser);
    
    if (first->type == TOKEN_NEWLINE || first->type == TOKEN_EOF) {
        parser_error_at(parser, import_kw->line, import_kw->column + 7, 1,
                       "Expected module name");      // error
        free(module_path);
        return NULL;
    }
    
    if (!is_valid_import_segment(first->type)) {
        int len = first->value ? (int)utf8_char_len(first->value) : 1;
        const char* token_str = first->value ? first->value : token_type_name(first->type);
        parser_error_at(parser, first->line, first->column, len,
                       "Unexpected token '%s' after import", token_str);  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);
        }
        free(module_path);
        return NULL;
    }
    APPEND_PATH(first->value);                      // add first segment
    advance(parser);

    bool is_builtin = is_known_builtin_module(first->value) && 
                      !check(parser, TOKEN_SLASH) && !check(parser, TOKEN_DOT);

    if (!is_builtin) {
        while (match(parser, TOKEN_SLASH)) {        // handle path separators
            Token* sep = &parser->tokens[parser->current - 1];
            APPEND_PATH("/");
            Token* next = current_token(parser);
            if (is_valid_import_segment(next->type)) {
                APPEND_PATH(next->value);
                advance(parser);
            } else {
                parser_error_at(parser, sep->line, sep->column + 1, 1,
                              "Expected module name after '/'");  // error
                while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                    advance(parser);
                }
                free(module_path);
                return NULL;
            }
        }

        if (check(parser, TOKEN_DOT)) {            // '.sinter' extension
            Token* dot_token = current_token(parser);
            advance(parser);
            APPEND_PATH(".");
            Token* next = current_token(parser);
            if (next->type != TOKEN_EOF && next->type == TOKEN_IDENTIFIER && strcmp(next->value, "sinter") == 0) {
                APPEND_PATH("sinter");
                advance(parser);
            } else {
                parser_error_at(parser, dot_token->line, dot_token->column, 1,
                              "Import path must end with '.sinter'");  // error
                while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                    advance(parser);
                }
                free(module_path);
                return NULL;
            }
        } else {
            parser_error_at(parser, first->line, first->column, (int)utf8_char_len(module_path),
                            "Import path must end with '.sinter'");  // error
            while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                advance(parser);
            }
            free(module_path);
            return NULL;
        }
    }

    char* alias_name = NULL;
    if (match(parser, TOKEN_AS)) {
        if (is_builtin) {
            Token* as_token = &parser->tokens[parser->current - 1];  // the 'as' token
            parser_error_at(parser, as_token->line, as_token->column, 2,
                          "Cannot use 'as' alias with built-in module '%s'", first->value);  // error
            // skip the rest of the line
            while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                advance(parser);
            }
            free(module_path);
            return NULL;
        }
        
        Token* alias_token = current_token(parser);
        if (!is_valid_import_segment(alias_token->type)) {
            int len = alias_token->value ? (int)utf8_char_len(alias_token->value) : 1;
            if (alias_token->type == TOKEN_STRING) {
                len += 2;
            }
            parser_error_at(parser, alias_token->line, alias_token->column, len,
                           "Expected alias name after 'as'");  // error
            free(module_path);
            return NULL;
        }
        
        if (alias_token->type == TOKEN_IDENTIFIER || 
            (alias_token->type >= TOKEN_FUNCTION && alias_token->type <= TOKEN_FALSE)) {
            alias_name = strdup(alias_token->value);
            advance(parser);
        } else {
            int len = alias_token->value ? (int)utf8_char_len(alias_token->value) : 1;
            if (alias_token->type == TOKEN_STRING) {
                len += 2;
            }
            parser_error_at(parser, alias_token->line, alias_token->column, 
                          len,
                          "Invalid alias name");  // error
            free(module_path);
            return NULL;
        }
    }

    if (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
        Token* extra = current_token(parser);
        int len = extra->value ? (int)utf8_char_len(extra->value) : 1;
        parser_error_at(parser, extra->line, extra->column, len,
                       "Unexpected token after import");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);
        }
        free(module_path);
        if (alias_name) free(alias_name);
        return NULL;
    }

    char* dot_name;
    if (alias_name) {
        dot_name = strdup(alias_name);
        free(alias_name);
    } else {
        dot_name = (char*)malloc(strlen(module_path) + 1);
        strcpy(dot_name, module_path);
        if (!is_builtin) {
            dot_name[strlen(dot_name) - strlen(".sinter")] = '\0';  // remove '.sinter'
        }
    }

    for (char* p = dot_name; *p; p++) {
        if (*p == '/') *p = '.';                    // convert '/' to '.'
    }

    ASTNode* import_node = ast_create_import(dot_name, import_kw->line, import_kw->column);

    {
        char path_copy[1024];
        strncpy(path_copy, dot_name, sizeof(path_copy) - 1);
        path_copy[sizeof(path_copy) - 1] = '\0';
        
        char* segment = strtok(path_copy, ".");     // split by '.'
        char accumulated[1024] = "";
        
        while (segment) {
            if (strlen(accumulated) > 0) {
                strcat(accumulated, ".");
            }
            strcat(accumulated, segment);
            
            if (symbol_index_recursive(parser, accumulated) < 0) {
                parser_declare_symbol(parser, accumulated, PARSER_SYM_MODULE, 
                                    TYPE_TABLE, 0, import_kw->line, import_kw->column);  // declare module
            }
            
            segment = strtok(NULL, ".");
        }
    }

    if (is_builtin) {                               // builtin module, no file to load
        free(module_path);
        free(dot_name);
        return import_node;
    }

    char full_path[PATH_MAX];
    snprintf(full_path, sizeof(full_path), "%s/%s", parser->source_dir, module_path);  // build full path

    // dedupe by canonical path: a file already parsed earlier is reused
    char canonical[PATH_MAX];
    canonicalize_module_path(full_path, canonical, sizeof(canonical));
    CachedModule* cached = module_cache_find(parser->module_cache, canonical);
    if (cached) {                                    // hit: state 0 (cycle) or 1 (done)
        for (CachedModuleSymbol* s = cached->symbols; s; s = s->next) {
            char full_name[1024];
            snprintf(full_name, sizeof(full_name), "%s.%s", dot_name, s->name);
            if (symbol_index_recursive(parser, full_name) < 0) {
                parser_declare_symbol(parser, full_name, s->kind, s->type,
                                      s->param_count, import_kw->line, import_kw->column);
                if (s->is_async) {
                    int idx = symbol_index_recursive(parser, full_name);
                    if (idx >= 0) parser_symbol_set_async(parser, idx, true);
                }
            }
        }
        free(module_path);
        free(dot_name);
        return import_node;                          // placeholder; body already emitted elsewhere
    }

    FILE* f = fopen(full_path, "rb");               // try to open file
    if (!f) {
        parser_error_at(parser, first->line, first->column, (int)utf8_char_len(module_path),
                        "Module '%s' not found (expected '%s')", dot_name, full_path);  // error
        free(module_path);
        free(dot_name);
        return import_node;
    }
    fseek(f, 0, SEEK_END);                         // seek to end
    long size = ftell(f);                           // get file size
    fseek(f, 0, SEEK_SET);                         // seek to start
    char* source = (char*)malloc(size + 1);         // allocate buffer
    size_t bytes_read = fread(source, 1, size, f);  // read file
    (void)bytes_read;
    source[size] = '\0';                            // null terminate
    fclose(f);

    Tokenizer* mod_tok = tokenizer_create(source, full_path);  // tokenize module
    int mod_count;
    Token* mod_tokens = tokenizer_tokenize(mod_tok, &mod_count);

    // register this file as in-progress before parsing its body
    CachedModule* new_entry = module_cache_insert(parser->module_cache, canonical);

    Parser* mod_parser = parser_create(mod_tokens, mod_count, full_path, source);
    mod_parser->semantic_checks = parser->semantic_checks;  // inherit semantic checks
    mod_parser->module_cache = parser->module_cache;         // share the import cache
    mod_parser->current_module = new_entry;                  // publish exports into this entry
    mod_parser->owns_module_cache = false;                   // borrowed, not owned
    free(mod_parser->source_dir);
    mod_parser->source_dir = strdup(parser->source_dir);  // inherit source dir

    ASTNode* mod_ast = parse_program(mod_parser);   // parse module

    if (parser_had_errors(mod_parser)) {
        parser->error_count += mod_parser->error_count;  // accumulate errors
    }

    for (int i = 0; i < mod_parser->symbols.count; i++) {  // import symbols
        if (mod_parser->symbols.scope_levels[i] == 0) {
            char full_name[1024];
            snprintf(full_name, sizeof(full_name), "%s.%s", 
                     dot_name, mod_parser->symbols.names[i]);  // prefix with alias/module name
            
            if (symbol_index_recursive(parser, full_name) < 0) {
                parser_declare_symbol(parser, full_name, 
                                    mod_parser->symbols.kinds[i],
                                    mod_parser->symbols.types[i],
                                    mod_parser->symbols.param_counts[i],
                                    import_kw->line, import_kw->column);  // declare imported symbol
                if (mod_parser->symbols.is_async[i]) {
                    int idx = symbol_index_recursive(parser, full_name);
                    if (idx >= 0) parser_symbol_set_async(parser, idx, true);
                }
            }
            
            if (mod_parser->symbols.kinds[i] == PARSER_SYM_MODULE) {  // nested modules
                char module_prefix[1024];
                snprintf(module_prefix, sizeof(module_prefix), "%s.", 
                         mod_parser->symbols.names[i]);
                
                for (int j = 0; j < mod_parser->symbols.count; j++) {
                    if (j != i && mod_parser->symbols.scope_levels[j] == 0) {
                        if (strncmp(mod_parser->symbols.names[j], module_prefix, 
                                   strlen(module_prefix)) == 0) {
                            char sub_full_name[1024];
                            snprintf(sub_full_name, sizeof(sub_full_name), "%s.%s", 
                                     dot_name, mod_parser->symbols.names[j]);
                            
                            if (symbol_index_recursive(parser, sub_full_name) < 0) {
                                parser_declare_symbol(parser, sub_full_name, 
                                                    mod_parser->symbols.kinds[j],
                                                    mod_parser->symbols.types[j],
                                                    mod_parser->symbols.param_counts[j],
                                                    import_kw->line, import_kw->column);  // declare nested symbol
                            }
                        }
                    }
                }
            }
        }
    }

    parser_destroy(mod_parser);                    // clean up module parser
    tokenizer_destroy(mod_tok);                    // clean up tokenizer
    free(source);                                  // free source buffer
    
    char* saved_dot_name = strdup(dot_name);
    free(module_path);
    free(dot_name);
#undef APPEND_PATH

    if (!mod_ast) {
        free(saved_dot_name);
        return import_node;
    }

    ast_free_node(import_node);                    // free placeholder import
    ASTNode* result = ast_create_module_block(saved_dot_name, mod_ast, import_kw->line, import_kw->column);
    free(saved_dot_name);
    return result;
}

// parses a return statement
static ASTNode* parse_return_statement(Parser* parser) {
    Token* return_kw = advance(parser);            // consume 'return'

    if (parser->semantic_checks && parser->function_depth == 0) {
        parser_error_at(parser, return_kw->line, return_kw->column, 6,
            "'return' outside of function");        // error
    }

    if (check(parser, TOKEN_NEWLINE) || check(parser, TOKEN_EOF) || 
        check(parser, TOKEN_DEDENT)) {
        parser_error_at(parser, return_kw->line, return_kw->column + 7, 1,
                       "Expected return value");    // error
        return ast_create_return(NULL, return_kw->line, return_kw->column);
    }

    if (!is_valid_expr_start(current_token(parser)->type)) {
        Token* token = current_token(parser);
        int len = token->value ? (int)utf8_char_len(token->value) : 1;
        parser_error_at(parser, token->line, token->column, len,
                       "Unexpected token after return");  // error
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);
        }
        return ast_create_return(NULL, return_kw->line, return_kw->column);
    }

    ASTNode* value = parse_expression(parser);     // parse return value

    if (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF) && 
        !check(parser, TOKEN_DEDENT)) {
        
        Token* extra = current_token(parser);
        int len = extra->value ? (int)utf8_char_len(extra->value) : 1;
        
        if (extra->type == TOKEN_COMMA && is_valid_expr_start(peek(parser, 1)->type)) {
            parser_error_at(parser, extra->line, extra->column, len,
                           "Multiple return values are restricted");  // error
        } else {
            parser_error_at(parser, extra->line, extra->column, len,
                           "Unexpected token after return");  // error
        }
        
        while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
            advance(parser);
        }
    }
    
    return ast_create_return(value, return_kw->line, return_kw->column);
}

// parses a break statement
static ASTNode* parse_break_statement(Parser* parser) {
    Token* break_kw = advance(parser);             // consume 'break'
    if (parser->semantic_checks && parser->loop_depth == 0) {
        parser_error_at(parser, break_kw->line, break_kw->column, 5,
            "'break' outside of loop");            // error
    }
    return ast_create_node(AST_BREAK_STMT, break_kw->line, break_kw->column);
}

// parses a continue statement
static ASTNode* parse_continue_statement(Parser* parser) {
    Token* cont_kw = advance(parser);              // consume 'continue'
    if (parser->semantic_checks && parser->loop_depth == 0) {
        parser_error_at(parser, cont_kw->line, cont_kw->column, 8,
            "'continue' outside of loop");         // error
    }
    return ast_create_node(AST_CONTINUE_STMT, cont_kw->line, cont_kw->column);
}

// warns about expression statements that have no effect
static void parser_check_expr_statement(Parser* parser, ASTNode* expr) {
    if (!parser->semantic_checks || !expr) return;
    
    if (!expr_has_side_effect(expr)) {             // expression has no effect
        int line_len = get_line_length(parser->source, expr->line);
        int len = line_len - (expr->column - 1);
        if (len < 1) len = 1;
        
        parser_error_at(parser, expr->line, expr->column, len,
                        "Expression statement has no effect");  // warning
    }
}

// parses a single statement, dispatching by token type
static ASTNode* parse_statement(Parser* parser) {
    skip_newlines(parser);                         // skip whitespace

    if (check(parser, TOKEN_EOF)) {
        return NULL;                                // no more tokens
    }
    
    Token* token = current_token(parser);
    
    switch (token->type) {
        case TOKEN_EOF:
            return NULL;
            
        case TOKEN_NEWLINE:
            advance(parser);
            return NULL;                             // empty line
            
        case TOKEN_IMPORT:
            return parse_import_statement(parser);
            
        case TOKEN_CONSTANT:
            return parse_constant_declaration(parser);
            
        case TOKEN_FUNCTION:
            return parse_function(parser);
            
        case TOKEN_ASYNC: {
            Token* async_kw = advance(parser);         // consume 'async'
            if (!check(parser, TOKEN_FUNCTION)) {
                parser_error_at(parser, async_kw->line, async_kw->column, 5,
                    "Expected 'function' after 'async'");  // error
                return NULL;
            }
            parser->pending_async = true;              // mark next function as async
            ASTNode* fn = parse_function(parser);      // parse the function normally
            parser->pending_async = false;             // clear flag
            if (fn) fn->function_decl.is_async = true; // mark it async
            return fn;                                 // return async function node
        }

        case TOKEN_IF:
            return parse_if_statement(parser);
            
        case TOKEN_ELSE: {
            advance(parser);
            parser->expecting_indented_block = true;
            return parse_block(parser, true, "else");  // else block
        }

        case TOKEN_FOR:
            return parse_for_statement(parser);
            
        case TOKEN_RETURN:
            return parse_return_statement(parser);
            
        case TOKEN_BREAK:
            return parse_break_statement(parser);
            
        case TOKEN_CONTINUE:
            return parse_continue_statement(parser);
            
        case TOKEN_MATCH:
            return parse_match_statement(parser);

        case TOKEN_IDENTIFIER: {
            if (peek(parser, 1)->type == TOKEN_EQUAL || peek(parser, 1)->type == TOKEN_COMMA) {
                ASTNode* node = parse_var_decl_or_assign(parser);  // variable declaration or assignment
                if (node) return node;
                return NULL;
            }
            
            ASTNode* expr = parse_expression(parser);
            if (expr) {
                if (check(parser, TOKEN_DOT)) {    // dot access in statement - error
                    Token* dot = current_token(parser);
                    int dot_line = dot->line;
                    int dot_col = dot->column;
                    advance(parser);
                    
                    Token* member = current_token(parser);
                    if (member->type == TOKEN_IDENTIFIER || member->type == TOKEN_NUMBER || 
                        (member->type >= TOKEN_FUNCTION && member->type <= TOKEN_FALSE)) {
                        parser_error_at(parser, member->line, member->column,
                                    member->value ? (int)utf8_char_len(member->value) : 1,
                            "Dot access is restricted to imported modules. Use bracket notation '[]' for table access.");  // error
                        advance(parser);
                    } else {
                        parser_error_at(parser, dot_line, dot_col, 1,
                            "Dot access is restricted to imported modules. Use bracket notation '[]' for table access.");  // error
                    }
                    
                    while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                        advance(parser);
                    }
                }
                
                parser_check_expr_statement(parser, expr);  // check for side effects
                return ast_create_expr_stmt(expr);
            }
            return NULL;
        }
        
        case TOKEN_INDENT:
        case TOKEN_DEDENT:
            advance(parser);
            return NULL;                             // indentation tokens

        default: {
            ASTNode* expr = parse_expression(parser);
            if (expr) {
                if (check(parser, TOKEN_DOT)) {    // dot access in statement - error
                    Token* dot = current_token(parser);
                    int dot_line = dot->line;
                    int dot_col = dot->column;
                    advance(parser);
                    
                    Token* member = current_token(parser);
                    if (member->type == TOKEN_IDENTIFIER || member->type == TOKEN_NUMBER || 
                        (member->type >= TOKEN_FUNCTION && member->type <= TOKEN_FALSE)) {
                        parser_error_at(parser, member->line, member->column,
                                    member->value ? (int)utf8_char_len(member->value) : 1,
                            "Dot access is restricted to imported modules. Use bracket notation '[]' for table access.");  // error
                        advance(parser);
                    } else {
                        parser_error_at(parser, dot_line, dot_col, 1,
                            "Dot access is restricted to imported modules. Use bracket notation '[]' for table access.");  // error
                    }
                    
                    while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                        advance(parser);
                    }
                }
                
                parser_check_expr_statement(parser, expr);  // check for side effects
                return ast_create_expr_stmt(expr);
            }
            advance(parser);
            return NULL;
        }
    }
}

// parses a block of statements with indentation
static ASTNode* parse_block(Parser* parser, bool require_indent, const char* after_keyword) {
    ASTNodeList* statements = ast_list_create();   // statement list
    
    if (require_indent) {
        skip_newlines(parser);
        if (!match(parser, TOKEN_INDENT)) {        // missing indent
            Token* tok = current_token(parser);
            int line_len = get_line_length(parser->source, tok->line);
            if (line_len == 0) {
                line_len = get_line_length(parser->source, tok->line - 1);
            }
            int len = line_len - tok->column + 1;
            if (len < 1) len = 1;
            
            parser_error_at(parser, tok->line, tok->column, len,
                            "Expected indented block after '%s'", after_keyword ? after_keyword : "block");  // error
            
            while (!check(parser, TOKEN_NEWLINE) && !check(parser, TOKEN_EOF)) {
                advance(parser);
            }
            
            return ast_create_block(statements);
        }
        parser->expecting_indented_block = false;
    }

    while (!check(parser, TOKEN_EOF) && !check(parser, TOKEN_DEDENT)) {
        if (check(parser, TOKEN_INDENT)) {         // unexpected indent
            if (!parser->expecting_indented_block) {
                Token* indent = current_token(parser);
                
                int line_len = get_line_length(parser->source, indent->line) - indent->column + 1;
                if (line_len < 1) line_len = 1;
                
                parser_error_at(parser, indent->line, indent->column,
                              line_len,
                              "Unexpected indentation");  // error
                
                advance(parser);
                ASTNode* stmt = parse_statement(parser);
                if (stmt) {
                    ast_free_node(stmt);            // free skipped statement
                }
                continue;
            }
            advance(parser);
            continue;
        }

        if (statements->count > 0) {               // check for unreachable code
            ASTNode* last = statements->nodes[statements->count - 1];
            bool is_unreachable = (last->type == AST_BREAK_STMT) ||
                                (last->type == AST_CONTINUE_STMT) ||
                                (last->type == AST_RETURN_STMT && last->return_stmt.value != NULL);
            if (is_unreachable) {
                Token* tok = current_token(parser);
                parser_error_at(parser, tok->line, tok->column, 
                            tok->value ? (int)utf8_char_len(tok->value) : 1,
                            "Unreachable code after control flow statement");  // warning
            }
        }

        ASTNode* stmt = parse_statement(parser);    // parse next statement
        if (stmt) {
            ast_list_add(statements, stmt);         // add to block
            parser->expecting_indented_block = false;
        }
        skip_newlines(parser);
    }
    match(parser, TOKEN_DEDENT);                   // consume dedent
    return ast_create_block(statements);           // return block node
}

// pre-scan pass that registers top-level function and constant names before the main parse
static void prescan_declarations(Parser* parser) {
    int saved_pos = parser->current;               // save parse position to restore afterward
    int depth = 0;                                 // indent depth tracked via INDENT/DEDENT tokens

    while (parser->current < parser->count) {
        Token* token = &parser->tokens[parser->current];

        if (token->type == TOKEN_EOF) break;       // end of token stream

        if (token->type == TOKEN_INDENT) {         // entering nested block
            depth++;
            parser->current++;
            continue;
        }
        if (token->type == TOKEN_DEDENT) {         // leaving nested block
            if (depth > 0) depth--;
            parser->current++;
            continue;
        }

        if (depth == 0 && token->type == TOKEN_FUNCTION) {  // top-level function declaration
            int j = parser->current + 1;
            if (j < parser->count && parser->tokens[j].type == TOKEN_IDENTIFIER) {
                Token* name_tok = &parser->tokens[j];        // function name token
                int param_count = 0;                          // parameter counter
                j++;
                if (j < parser->count && parser->tokens[j].type == TOKEN_LPAREN) {
                    j++;
                    bool expect_param = true;                 // expecting a parameter name next
                    while (j < parser->count &&
                           parser->tokens[j].type != TOKEN_RPAREN &&
                           parser->tokens[j].type != TOKEN_EOF) {
                        if (parser->tokens[j].type == TOKEN_IDENTIFIER && expect_param) {
                            param_count++;                    // count parameter name
                            expect_param = false;
                        } else if (parser->tokens[j].type == TOKEN_COMMA) {
                            expect_param = true;              // next identifier is a parameter
                        }
                        j++;
                    }
                }

                if (symbol_index_in_scope(parser, name_tok->value, 0) < 0) {
                    parser_declare_symbol(parser, name_tok->value, PARSER_SYM_FUNCTION,
                                          TYPE_FUNCTION, param_count,
                                          name_tok->line, name_tok->column);  // pre-register function
                }
            }
        } else if (depth == 0 && token->type == TOKEN_CONSTANT) {  // top-level constant declaration
            int j = parser->current + 1;
            if (j < parser->count && parser->tokens[j].type == TOKEN_IDENTIFIER) {
                Token* name_tok = &parser->tokens[j];  // constant name token
                if (symbol_index_in_scope(parser, name_tok->value, 0) < 0) {
                    parser_declare_symbol(parser, name_tok->value, PARSER_SYM_CONSTANT,
                                          TYPE_ANY, 0,
                                          name_tok->line, name_tok->column);  // pre-register constant
                }
            }
        }

        parser->current++;
    }

    parser->current = saved_pos;                   // restore parse position
}

// parses the entire program as a sequence of statements
ASTNode* parse_program(Parser* parser) {
    // the outermost parse_program owns the shared import cache
    if (!parser->module_cache) {
        parser->module_cache = (ModuleCache*)calloc(1, sizeof(ModuleCache));
        parser->owns_module_cache = true;
    }

    // a top-level parse (no current_module yet)
    if (!parser->current_module && parser->filename && parser->filename[0] != '\0' &&
        parser->filename[0] != '<') {
        char canonical[PATH_MAX];
        canonicalize_module_path(parser->filename, canonical, sizeof(canonical));
        parser->current_module = module_cache_insert(parser->module_cache, canonical);
    }

    prescan_declarations(parser);  // first pass: register forward declarations

    // publish pre-scan declarations into the cache
    if (parser->current_module) {
        for (int i = 0; i < parser->symbols.count; i++) {
            if (parser->symbols.scope_levels[i] != 0) continue;
            CachedModuleSymbol* s = (CachedModuleSymbol*)calloc(1, sizeof(CachedModuleSymbol));
            if (!s) continue;
            s->name = strdup(parser->symbols.names[i]);
            s->kind = parser->symbols.kinds[i];
            s->type = parser->symbols.types[i];
            s->param_count = parser->symbols.param_counts[i];
            s->is_async = parser->symbols.is_async[i];
            s->next = parser->current_module->symbols;
            parser->current_module->symbols = s;
        }
    }

    ASTNodeList* statements = ast_list_create();   // program statements
    
    int prev_pos = -1;                              // prevent infinite loops
    
    while (!check(parser, TOKEN_EOF)) {
        if (parser->current == prev_pos) {
            break;                                  // stuck, exit
        }
        prev_pos = parser->current;
        
        ASTNode* stmt = parse_statement(parser);    // parse each statement
        if (stmt) {
            ast_list_add(statements, stmt);         // add to program
        }
        
        skip_newlines(parser);
    }

    // mark fully parsed so future imports replay symbols instead of reparsing
    if (parser->current_module) {
        parser->current_module->state = 1;
    }

    ASTNode* program = ast_create_block(statements);
    program->type = AST_PROGRAM;                    // mark as program root
    return program;
}