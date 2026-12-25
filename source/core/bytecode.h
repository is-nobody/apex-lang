// source/core/bytecode.h
// Implementation of Bytecode for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef BYTECODE_H
#define BYTECODE_H

#include <stdint.h>
#include <stdbool.h>

// all supported vm opcodes, grouped by functionality for clarity
typedef enum {
    OP_MOVE,               // copies a value from one register to another
    OP_LOAD_CONST,         // loads a constant from the pool into a register
    OP_LOAD_NUM_IMM,       // load small integer (0-65535) directly from instruction operand
    OP_LOAD_NUM,           // load full double precision number from constant pool
    OP_LOAD_BOOL,          // loads true/false directly with an immediate operand
    OP_LOAD_NONE,          // load none/null value into register without constant pool access

    OP_ADD,                // arithmetic addition: rdst = rleft + rright
    OP_SUB,                // subtraction: rdst = rleft - rright
    OP_MUL,                // multiplication: rdst = rleft * rright
    OP_DIV,                // division: rdst = rleft / rright
    OP_MOD,                // modulo: rdst = rleft % rright
    OP_ADD_IMM,            // addition with immediate integer: rdst = rleft + imm (0-65535)
    OP_SUB_IMM,            // subtraction with immediate integer: rdst = rleft - imm (0-65535)
    OP_MUL_IMM,            // multiplication with immediate integer: rdst = rleft * imm (0-65535)
    OP_DIV_IMM,            // division with immediate integer: rdst = rleft / imm (0-65535)
    OP_MOD_IMM,            // modulo with immediate integer: rdst = rleft % imm (0-65535)
    OP_NEG,                // unary negation: rdst = -rsrc
    OP_INC,                // increment number in register by 1
    OP_DEC,                // decrement number in register by 1

    OP_JUMP,               // unconditional branch to address
    OP_JUMP_IF_FALSE,      // branch if rcond is falsy
    OP_JUMP_IF_EQ,         // branch if r[op1] == r[op2]
    OP_JUMP_IF_NEQ,        // branch if r[op1] != r[op2]
    OP_JUMP_IF_EQ_NUM,     // jump if two numbers are equal (unboxed, no type checks)
    OP_JUMP_IF_NEQ_NUM,    // jump if two numbers are not equal (unboxed, no type checks)
    OP_JUMP_IF_LT,         // branch if r[op1] < r[op2] (for range loops)
    OP_JUMP_IF_GT,         // branch if r[op1] > r[op2]
    OP_JUMP_IF_LTE,        // branch if r[op1] <= r[op2]
    OP_JUMP_IF_GTE,        // branch if r[op1] >= r[op2]
    OP_JUMP_IF_EQ_IMM,     // branch if r[op1] == imm (numeric compare)
    OP_JUMP_IF_NEQ_IMM,    // branch if r[op1] != imm (numeric compare)
    OP_JUMP_IF_LT_IMM,     // branch if r[op1] <  imm (numeric compare)
    OP_JUMP_IF_GT_IMM,     // branch if r[op1] >  imm (numeric compare)
    OP_JUMP_IF_LTE_IMM,    // branch if r[op1] <= imm (numeric compare)
    OP_JUMP_IF_GTE_IMM,    // branch if r[op1] >= imm (numeric compare)

    OP_JUMP_IF_NONE,       // jump if r[op1] is none (exact bit compare)
    OP_JUMP_IF_NOT_NONE,   // jump if r[op1] is not none (exact bit compare)

    OP_JUMP_MATCH_NUM,     // jump if subject equals number constant
    OP_JUMP_MATCH_STR,     // jump if subject equals string constant
    OP_JUMP_MATCH_BOOL,    // jump if subject equals boolean constant
    OP_JUMP_MATCH_NONE,    // jump if subject is none
    OP_JUMP_TABLE,         // jump to jump_table[subject - min]
    OP_SWITCH_STR,         // perfect-hash dispatch over string cases
    OP_SWITCH_NUM,         // perfect-hash dispatch over numeric cases (sparse/fractional)

    OP_CMP_EQ,             // equality comparison: rdst = (rleft == rright)
    OP_CMP_NEQ,            // inequality: rdst = (rleft != rright)
    OP_CMP_EQ_NUM,         // compare two numbers for equality (unboxed, no type checks)
    OP_CMP_NEQ_NUM,        // compare two numbers for inequality (unboxed, no type checks)
    OP_CMP_LT,             // less-than: rdst = (rleft < rright)
    OP_CMP_GT,             // greater-than: rdst = (rleft > rright)
    OP_CMP_LTE,            // less-or-equal: rdst = (rleft <= rright)
    OP_CMP_GTE,            // greater-or-equal: rdst = (rleft >= rright)

    OP_FOR_INIT,           // initializes a numeric for-loop state
    OP_FOR_NEXT,           // advances loop; falls through on success, jumps to exit on fail
    OP_FOR_NEXT_LOOP,      // loop-inverted variant: jumps back to body on success, falls through to exit on fail
    OP_TABLE_ITER_INIT,    // initialize table iterator for "for value in table" loops
    OP_TABLE_ITER_NEXT,    // advance table iterator, yield next key into register
    OP_TABLE_ITER_NEXT_KV, // advance table iterator, yield key into op0 and value into op1 (for k, v in table)
    OP_POP_ITER,           // cleans up numeric iterator state when leaving a loop
    OP_POP_TABLE_ITER,     // cleans up table iterator state when leaving a for-value-in-table loop

    OP_TABLE_GET,          // rdst = table[key_reg]
    OP_TABLE_GET_CONST,    // rdst = table[constant_key]
    OP_TABLE_GET_INT,      // get value from table by integer index (direct array_part access)
    OP_TABLE_GET_NUM,      // rdst = table[key_reg], key proven numeric (inline fast path)
    OP_TABLE_GET_KEY_STR,  // rdst = table["prefix" .. num]; packed op2 = (prefix_idx<<16)|num_reg
    OP_TABLE_SET,          // table[key_reg] = value_reg
    OP_TABLE_SET_CONST,    // table[constant_key] = value_reg
    OP_TABLE_SET_INT,      // set value in table by integer index (direct array_part access)
    OP_TABLE_SET_NUM,      // table[key_reg] = value_reg, key proven numeric (inline fast path)
    OP_TABLE_SET_KEY_STR,  // table["prefix" .. num] = value; packed op2 = (prefix_idx<<16)|num_reg
    OP_TABLE_APPEND,       // appends a value to a table as a positional item
    OP_NEW_TABLE,          // creates a new empty table in rdst
    OP_LOAD_TABLE,         // materializes a compile-time table literal into rdst

    OP_CONCAT,             // string concatenation: rdst = rleft + rright

    OP_AND,                // logical and: rdst = rleft && rright
    OP_OR,                 // logical or: rdst = rleft || rright

    OP_PUSH_ARG,           // pushes an argument onto the call stack
    OP_CALL,               // calls a function at address, result goes to rdst
    OP_CALL_BUILTIN,       // calls a built-in by index, result to rdst
    OP_CALL_0,             // calling a function with 0 arguments (fast way)
    OP_CALL_1,             // calling a function with 1 arguments (fast way)
    OP_CALL_2,             // calling a function with 2 arguments (fast way)
    OP_RETURN,             // returns a value from the current function
    OP_RETURN_NUM,         // return a number (without refcounting)
    OP_RETURN_NUM_IMM,     // return a small integer (0-65535) directly from the instruction
    OP_RETURN_BOOL,        // return a boolean (without refcounting)
    OP_RETURN_NONE,        // return none value

    OP_AWAIT,              // resumes a pending future or unwraps a resolved one
    OP_ASYNC_CALL_BUILTIN, // calls a built-in asynchronously (returns a future)
    OP_ASYNC_CALL,         // captures args into a pending future, does not run the body

    OP_LOAD_GLOBAL,        // loads a global variable into a register
    OP_STORE_GLOBAL,       // stores a register value into a global variable

    OP_HALT,               // stops vm execution
} Opcode;

// fixed-size 16-byte instruction (opcode + three 32-bit operands) for fast decoding
typedef struct {
    Opcode opcode;               // instruction type (ADD, LOAD_CONST, CALL, etc.)
    int32_t operands[3];         // operands: dst register, src register, and extra (jump target, constant index, etc.)
} Instruction;

// convenience macros for constructing instructions with varying operand counts
#define INST(op, a, b, c) ((Instruction){op, {a, b, c}})
#define INST2(op, a, b)   ((Instruction){op, {a, b, 0}})
#define INST1(op, a)      ((Instruction){op, {a, 0, 0}})
#define INST0(op)         ((Instruction){op, {0, 0, 0}})

// types of values that can be stored in the constant pool
typedef enum {
    CONST_NUMBER,        // double-precision floating point
    CONST_STRING,        // interned string pointer
    CONST_NONE,          // none/null constant
    CONST_BOOL,          // boolean true/false
    CONST_FUNCTION,      // function index into the function table
    CONST_TABLE,         // compile-time table literal
    CONST_JUMP_TABLE,    // dense integer match dispatch table
    CONST_STR_SWITCH,    // perfect-hash string switch
    CONST_NUM_SWITCH,    // perfect-hash numeric switch
} ConstantType;

// one slot in a perfect-hash string switch table
typedef struct StringSwitchEntry {
    uint32_t hash;            // original djb2 hash of the case string (pre-XOR)
    int      target;          // case body pc, or -1 for empty slot
    int      case_const_idx;  // pool index of the CONST_STRING for this case
} StringSwitchEntry;

// one slot in a perfect-hash numeric switch table
typedef struct NumSwitchEntry {
    uint64_t bits;            // canonical IEEE-754 bits (see canonical_double_bits)
    int      target;          // case body pc, or -1 for empty slot
} NumSwitchEntry;

// a constant pool entry with a type and a type-specific value
typedef struct {
    ConstantType type;           // discriminator for the union below
    union {
        double number_value;     // numeric constant (integers and floats)
        char* string_value;      // string constant (interned, pointer to string pool)
        bool bool_value;         // boolean constant (true/false)
        int function_index;      // function constant (index into functions table)
        struct {
            int* addresses;      // owned array of code offsets, one per slot
            int  count;          // number of slots in the table
        } jump_table;            // CONST_JUMP_TABLE: dense integer dispatch
        struct {
            int  array_count;    // number of positional items
            int  hash_count;     // number of key-value pairs
            int* key_indices;    // const pool indices of keys, NULL when hash_count is zero
            int* value_indices;  // const pool indices, first array_count positional, then hash_count kv
            int  array_capacity; // hint for table_create/array_part_grow
        } table;                 // CONST_TABLE: compile-time table literal
        struct {
            int      mask;        // capacity - 1 (capacity is a power of two)
            uint32_t addend;      // XOR addend searched at compile time
            int      count;       // number of live cases
            int      default_pc;  // fall-through target (patched after bodies are emitted)
            StringSwitchEntry* entries;  // size == mask + 1
        } str_switch;             // CONST_STR_SWITCH
        struct {
            int      mask;        // capacity - 1 (capacity is a power of two)
            uint32_t addend;      // XOR addend searched at compile time
            int      count;       // number of live cases
            int      default_pc;  // fall-through target (patched after bodies are emitted)
            NumSwitchEntry* entries;  // size == mask + 1
        } num_switch;             // CONST_NUM_SWITCH
    };
    void* cached_str;             // cached StringObject* for CONST_STRING, set at vm_execute
} Constant;

// global variable entry with a name and its index in the globals table
typedef struct {
    char* name;                  // global variable name for lookup
    int index;                   // unique index assigned to this global
} GlobalVar;

// local variable entry with name, slot, and scope depth for debug info
typedef struct {
    char* name;                  // local variable name
    int slot;                    // register slot where the variable resides
    int scope_level;             // lexical scope depth for debug information
} LocalVar;

// function metadata: name, entry address, arity, and local variable info
typedef struct {
    char* name;                  // function name for debugging and call resolution
    int address;                 // bytecode offset where the function begins
    int arity;                   // number of parameters the function expects
    int local_count;             // number of local variables in the function
    int max_registers;           // max registers used
    char** local_names;          // local variable names for debugging (debug info)
    bool is_async;               // true when declared with 'async function'
    char stride_pad[24];         // pads the record to 64 bytes: the asm kernel
                                 // scales function indexes with a single shift
                                 // instead of an imul on the call hot path
} FunctionInfo;

// the asm kernel's FN_SIZE constant must track this padding
_Static_assert(sizeof(FunctionInfo) == 64, "asm vm FN_SIZE expects 64-byte records");

// hash table entry for fast string interning lookup
typedef struct StringHashEntry {
    const char* str;              // pointer to interned string
    int const_index;              // cached constant pool index for this string (-1 if not added yet)
    struct StringHashEntry* next; // for collision chaining
} StringHashEntry;

// bytecode chunk holds all code, constants, globals, functions, and debug data
typedef struct {
    Instruction* code;           // dynamically growing array of bytecode instructions
    int code_capacity;           // allocated capacity of the code array
    int code_count;              // number of instructions currently emitted

    Constant* constants;         // constant pool (numbers, strings, functions, etc.)
    int const_capacity;          // allocated capacity of the constants array
    int const_count;             // number of constants stored

    GlobalVar* globals;          // global variable table with names and indices
    int global_capacity;         // allocated capacity of the globals array
    int global_count;            // number of global variables registered

    FunctionInfo* functions;     // function metadata (name, address, arity, locals)
    int func_capacity;           // allocated capacity of the functions array
    int func_count;              // number of functions defined in this chunk

    int current_function;        // index of the function currently being compiled

    int* line_info;              // source line numbers for each instruction (debugging)
    int line_capacity;           // allocated capacity of the line_info array
    int line_count;              // number of line entries (matches code_count)

    struct {
        char** strings;          // string interning pool for deduplication
        int count;               // number of interned strings
        int capacity;            // allocated capacity of the string pool
        
        // hash table for O(1) string lookup
        StringHashEntry** hash_table;  // array of hash buckets
        int hash_size;                 // number of buckets (power of 2)
    } string_pool;               // shared string storage to reduce memory duplication

    bool uses_ui;                // true when the source imports the "ui" library

    // one-entry lookup cache for bytecode_get_global
    int last_global_index;       // cached index, -1 when empty
} BytecodeChunk;

// creates a new bytecode chunk with default capacities
BytecodeChunk* bytecode_create();

// frees all memory used by a bytecode chunk
void bytecode_destroy(BytecodeChunk* chunk);

// emits an instruction, returning its offset in the code buffer
int bytecode_emit(BytecodeChunk* chunk, Instruction inst);

// emits an instruction with source line info for debugging
int bytecode_emit_line(BytecodeChunk* chunk, Instruction inst, int line);

// adds a constant to the pool, deduplicating identical values
int bytecode_add_constant(BytecodeChunk* chunk, Constant constant);

// convenience wrappers for adding typed constants
int bytecode_add_number_constant(BytecodeChunk* chunk, double value);
int bytecode_add_string_constant(BytecodeChunk* chunk, const char* value);
int bytecode_add_none_constant(BytecodeChunk* chunk);
int bytecode_add_bool_constant(BytecodeChunk* chunk, bool value);

// adds or retrieves a global variable by name
int bytecode_add_global(BytecodeChunk* chunk, const char* name);
int bytecode_get_global(BytecodeChunk* chunk, const char* name);

// registers a function with its name and arity
int bytecode_add_function(BytecodeChunk* chunk, const char* name, int arity);

// interns a string in the pool to share identical string instances
const char* bytecode_intern_string(BytecodeChunk* chunk, const char* str);

// patches a jump instruction to a resolved target address
void bytecode_patch_jump(BytecodeChunk* chunk, int jump_instruction, int target_address);

// returns the current code offset (useful for jump targets)
int bytecode_current_offset(BytecodeChunk* chunk);

// returns the human-readable name of an opcode
const char* opcode_name(Opcode op);

#endif // BYTECODE_H