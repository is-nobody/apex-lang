// source/core/parser.h
// Implementation of Parser for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef PARSER_H
#define PARSER_H
#define ERROR_HISTORY_SIZE 16
#include "ast.h"
#include <stdbool.h>

// type annotations for semantic checking and type inference
typedef enum {
    TYPE_UNKNOWN,        // type not yet determined
    TYPE_NUMBER,         // numeric values (integers and floats)
    TYPE_STRING,         // string values
    TYPE_NONE,           // none/null type
    TYPE_BOOLEAN,        // true/false
    TYPE_TABLE,          // table/array/dictionary
    TYPE_FUNCTION,       // callable function
    TYPE_ERROR,          // type error marker for recovery
    TYPE_ANY,            // any type, used for generic contexts
} ValueType;

// kinds of symbols tracked in the parser's symbol table
typedef enum {
    PARSER_SYM_VARIABLE,     // local or global variable
    PARSER_SYM_CONSTANT,     // constant variable
    PARSER_SYM_FUNCTION,     // function declaration
    PARSER_SYM_PARAMETER,    // function parameter
    PARSER_SYM_MODULE,       // imported module
} ParserSymbolKind;

// hash table entry for fast symbol lookup
typedef struct SymbolHashEntry {
    char* name;                    // symbol name for hash lookup
    int symbol_index;              // index into the symbol arrays
    int scope_level;               // scope depth for this entry
    struct SymbolHashEntry* next;  // for collision chaining
} SymbolHashEntry;

// arena block for string allocation (fixed size, no realloc)
typedef struct StringArenaBlock {
    char* data;                                    // block buffer
    size_t used;                                   // bytes used in this block
    size_t capacity;                               // capacity of this block
    struct StringArenaBlock* next;                 // next block
} StringArenaBlock;

// arena for string allocation to avoid strdup per symbol
typedef struct StringArena {
    StringArenaBlock* first;                       // first block
    StringArenaBlock* current;                     // current block for allocation
} StringArena;

// pool for hash entries to avoid malloc per entry
typedef struct HashEntryPool {
    SymbolHashEntry entries[1024];                 // fixed-size entry array
    int count;                                     // entries used
    struct HashEntryPool* next;                    // next pool chunk
} HashEntryPool;

// one symbol exported by a parsed module (raw name, no module prefix)
typedef struct CachedModuleSymbol {
    char* name;                          // symbol name as declared inside the module
    ParserSymbolKind kind;               // variable, function, constant, module
    ValueType type;                      // inferred type
    int param_count;                     // for functions: arity
    bool is_async;                       // for functions: async flag, so imports keep it
    struct CachedModuleSymbol* next;     // linked list
} CachedModuleSymbol;

// one file registered in the shared import cache
typedef struct CachedModule {
    char* canonical_path;                // resolved path, dedup key
    int state;                           // 0 = currently parsing, 1 = parsed
    CachedModuleSymbol* symbols;         // exports captured so far
    struct CachedModule* next;           // linked list
} CachedModule;

// shared import registry, created by the outermost parse_program call
typedef struct ModuleCache {
    CachedModule* head;                  // linked list of entries
} ModuleCache;

// symbol table entry with name, scope, kind, type, and constant folding data
typedef struct {
    char** names;            // symbol names (dynamically allocated)
    int* scope_levels;       // lexical scope depth where the symbol was declared
    ParserSymbolKind* kinds; // symbol kind (variable, function, parameter, module)
    ValueType* types;        // inferred or declared type of the symbol
    int* param_counts;       // for functions: number of parameters (0 for non-functions)
    bool* const_known;       // whether the symbol has a known compile-time constant value
    double* const_values;    // constant value if const_known is true (for numeric folding)
    bool* is_constant;       // whether the variable was declared with 'constant' keyword
    bool* is_async;          // whether the function was declared with 'async' keyword
    int* decl_lines;         // source line where each symbol was declared
    int count;               // number of symbols currently stored
    int capacity;            // allocated capacity of the symbol arrays
    int current_scope;       // current lexical scope depth for symbol lookup
    int hash_size;           // number of buckets (power of 2)
    SymbolHashEntry** hash_table;  // hash table buckets
    StringArena name_arena;        // arena for symbol names
    HashEntryPool* entry_pool;     // pool for hash entries
} ParserSymbolTable;

// forward declaration so the struct can reference itself in function signatures
typedef struct Parser Parser;

// main parser context tracking tokens, symbols, errors, and nesting levels
struct Parser {
    Token* tokens;                  // array of tokens from the tokenizer
    int count;                      // total number of tokens
    int current;                    // current token index being parsed

    char* filename;                 // source file name for error reporting
    char* source_dir;               // directory of the source file for module resolution
    const char* source;             // raw source code for error context display

    ParserSymbolTable symbols;      // symbol table for scope and type tracking
    int error_count;                // total number of errors encountered during parsing
    int loop_depth;                 // nesting depth of loops (for break/continue validation)
    int function_depth;             // nesting depth of functions (for return validation)
    int async_depth;                // nesting depth of async functions (for await validation)
    int top_level_depth;            // 1 while parsing top-level statements, 0 inside any function
    bool pending_async;             // true while parsing the body of an async function
    bool semantic_checks;           // whether to perform type checking and constant folding
    bool expecting_indented_block;  // true if previous statement opened a block (if/else if/else/for/function)
    int expr_depth;                 // current expression nesting depth (dos guard)
    int chain_depth;                // current operator/else-if chain length (dos guard)

    int last_error_line;            // most recent error position for duplicate detection
    int last_error_column;          // most recent error column for duplicate detection

    int last_error_lines[ERROR_HISTORY_SIZE];    // circular buffer of recent error lines
    int last_error_columns[ERROR_HISTORY_SIZE];  // circular buffer of recent error columns
    int last_error_idx;             // current index into the error history buffer

    ModuleCache* module_cache;      // shared import cache, NULL until parse_program
    CachedModule* current_module;   // entry for the file this parser is parsing
    bool owns_module_cache;         // true only for the parser that allocated it
};

// creates a parser instance for the given token stream and source info
Parser* parser_create(Token* tokens, int count, const char* filename, const char* source);

// frees all parser resources
void parser_destroy(Parser* parser);

// parses the token stream into an ast, returns the root program node
ASTNode* parse_program(Parser* parser);

// returns true if any syntax or semantic error was encountered
bool parser_had_errors(const Parser* parser);

// reports an error at the current token position
void parser_error(Parser* parser, const char* message);

// reports an error at a specific source location with formatting
void parser_error_at(Parser* parser, int line, int column, int len,
                     const char* format, ...);

// exits the current scope, discarding symbols declared inside it
void parser_exit_scope(Parser* parser);

// declares a new symbol in the current scope, returns false if already declared
bool parser_declare_symbol(Parser* parser, const char* name, ParserSymbolKind kind,
                           ValueType type, int param_count, int line, int column);

// checks whether a symbol is declared in any accessible scope
bool parser_is_declared(Parser* parser, const char* name);

#endif // PARSER_H