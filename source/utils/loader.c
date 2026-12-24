// source/utils/loader.c
// Implementation of Bytecode Loader for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "loader.h"
#include "execute.h"
#include "bytecode.h"
#include "vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

// magic number for .sinterc files ("SINTER" in hex)
#define SINTERC_MAGIC 0x41504558

// union for type-punning double to uint64_t without strict-aliasing violations
typedef union {
    double d;
    uint64_t u;
} DoubleUnion;

// reads a uint32_t in little-endian order
static uint32_t read_u32(FILE* f) {
    uint8_t buf[4];
    if (fread(buf, 1, 4, f) != 4) return 0;  // read 4 bytes or fail
    return (uint32_t)buf[0] |                // reconstruct little-endian
           ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) |
           ((uint32_t)buf[3] << 24);
}

// reads a uint64_t in little-endian order
static uint64_t read_u64(FILE* f) {
    uint8_t buf[8];
    if (fread(buf, 1, 8, f) != 8) return 0;  // read 8 bytes or fail
    return (uint64_t)buf[0] |                // reconstruct little-endian
           ((uint64_t)buf[1] << 8) |
           ((uint64_t)buf[2] << 16) |
           ((uint64_t)buf[3] << 24) |
           ((uint64_t)buf[4] << 32) |
           ((uint64_t)buf[5] << 40) |
           ((uint64_t)buf[6] << 48) |
           ((uint64_t)buf[7] << 56);
}

// returns true when `count` items of `item_bytes` each still fit before the end of the file
static bool fits_in_file(FILE* f, long file_size, uint64_t count, uint64_t item_bytes) {
    long pos = ftell(f);
    if (pos < 0 || file_size < pos) return false;
    uint64_t remaining = (uint64_t)(file_size - pos);
    if (item_bytes != 0 && count > remaining / item_bytes) return false;
    return true;
}

// reads a string prefixed with its length, returns empty string for length 0
static char* read_string(FILE* f, long file_size) {
    uint32_t len = read_u32(f);                  // read length prefix
    if (len == 0) {                              // empty string
        char* str = (char*)malloc(1);            // allocate empty string
        if (str) str[0] = '\0';
        return str;
    }
    // sanity: the declared length must not exceed the bytes left in the file
    if (!fits_in_file(f, file_size, len, 1)) {
        return NULL;
    }
    char* str = (char*)malloc((size_t)len + 1);  // allocate buffer
    if (!str) return NULL;
    if (fread(str, 1, len, f) != len) {          // read string data
        free(str);
        return NULL;
    }
    str[len] = '\0';                             // null terminate
    return str;
}

// reads a single instruction from file
static Instruction read_instruction(FILE* f) {
    Instruction inst = {0};                   // zero-init padding and any future fields
    inst.opcode = (Opcode)read_u32(f);        // read opcode
    inst.operands[0] = (int32_t)read_u32(f);  // read operand 1
    inst.operands[1] = (int32_t)read_u32(f);  // read operand 2
    inst.operands[2] = (int32_t)read_u32(f);  // read operand 3
    return inst;
}

// reads a constant pool entry from file. file_size is used to reject forged
static Constant read_constant(FILE* f, long file_size) {
    Constant c;
    memset(&c, 0, sizeof(c));                     // clear all fields including cached_str
    c.type = (ConstantType)read_u32(f);           // read type discriminator
    switch (c.type) {
        case CONST_NUMBER: {
            DoubleUnion du;
            du.u = read_u64(f);                   // read uint64 bits
            c.number_value = du.d;                // convert to double
            break;
        }
        case CONST_STRING: {
            c.string_value = read_string(f, file_size);  // read string with prefix
            break;
        }
        case CONST_BOOL: {
            c.bool_value = read_u32(f) != 0;      // read bool as 0/1
            break;
        }
        case CONST_FUNCTION: {
            c.function_index = (int)read_u32(f);  // read function index
            break;
        }
        case CONST_NONE: {
            break;                                // none has no data
        }
        case CONST_JUMP_TABLE: {
            uint32_t count = read_u32(f);                       // slot count
            if (!fits_in_file(f, file_size, count, 4)) {        // 4 bytes per target pc
                c.type = CONST_NONE;                            // forged or truncated: reject
                break;
            }
            c.jump_table.count = (int)count;
            c.jump_table.addresses = NULL;
            if (count > 0) {
                c.jump_table.addresses = (int*)malloc(sizeof(int) * count);   // target pc array
                if (!c.jump_table.addresses) {                  // OOM: reject
                    c.type = CONST_NONE;
                    c.jump_table.count = 0;
                    break;
                }
            }
            for (uint32_t i = 0; i < count; i++) {
                c.jump_table.addresses[i] = (int)read_u32(f);   // each target pc
            }
            break;
        }
        case CONST_TABLE: {
            uint32_t n_arr = read_u32(f);                       // positional count
            uint32_t n_kv  = read_u32(f);                       // kv count
            uint32_t cap   = read_u32(f);                       // growth hint

            // total indices read = n_kv keys + (n_arr + n_kv) values, 4 bytes each
            uint64_t total_values = (uint64_t)n_arr + (uint64_t)n_kv;    // detect wrap
            if (total_values > 0xFFFFFFFFULL) {                          // wrapped sum: reject
                c.type = CONST_NONE;
                break;
            }
            uint64_t total_reads = (uint64_t)n_kv + total_values;        // key + value indices
            if (!fits_in_file(f, file_size, total_reads, 4)) {           // 4 bytes each
                c.type = CONST_NONE;
                break;
            }

            c.table.array_count    = (int)n_arr;
            c.table.hash_count     = (int)n_kv;
            c.table.array_capacity = (int)cap;
            c.table.key_indices    = NULL;
            c.table.value_indices  = NULL;

            if (n_kv > 0) {
                c.table.key_indices = (int*)malloc(sizeof(int) * n_kv);  // kv key pool indices
                if (!c.table.key_indices) {                              // OOM: reject
                    c.type = CONST_NONE;
                    c.table.array_count = 0;
                    c.table.hash_count  = 0;
                    c.table.array_capacity = 0;
                    break;
                }
            }
            if (total_values > 0) {
                c.table.value_indices = (int*)malloc(sizeof(int) * (size_t)total_values);  // value pool indices
                if (!c.table.value_indices) {                            // OOM: free + reject
                    free(c.table.key_indices);
                    c.table.key_indices = NULL;
                    c.type = CONST_NONE;
                    c.table.array_count = 0;
                    c.table.hash_count  = 0;
                    c.table.array_capacity = 0;
                    break;
                }
            }
            for (uint32_t i = 0; i < n_kv; i++) {
                c.table.key_indices[i] = (int)read_u32(f);              // each key pool index
            }
            for (uint32_t i = 0; i < total_values; i++) {
                c.table.value_indices[i] = (int)read_u32(f);            // each value pool index
            }
            break;
        }
        case CONST_STR_SWITCH: {
            uint32_t mask   = read_u32(f);
            uint32_t addend = read_u32(f);
            uint32_t count  = read_u32(f);
            uint32_t defpc  = read_u32(f);
            if (mask == 0 || ((mask + 1) & mask) != 0 || count > mask + 1) {
                c.type = CONST_NONE;                            // malformed: reject
                break;
            }
            if (!fits_in_file(f, file_size, count, 12)) {       // 3 u32 per live entry
                c.type = CONST_NONE;
                break;
            }
            int cap = (int)mask + 1;
            StringSwitchEntry* entries = (StringSwitchEntry*)malloc(
                sizeof(StringSwitchEntry) * cap);
            if (!entries) { c.type = CONST_NONE; break; }
            for (int i = 0; i < cap; i++) {                     // init all slots empty
                entries[i].hash = 0;
                entries[i].target = -1;
                entries[i].case_const_idx = -1;
            }
            bool bad = false;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t h = read_u32(f);
                int tgt    = (int)read_u32(f);
                int cidx   = (int)read_u32(f);
                uint32_t idx = (h ^ addend) & mask;             // reconstruct slot
                if (entries[idx].target >= 0) bad = true;       // collision: forged file
                entries[idx].hash         = h;
                entries[idx].target       = tgt;
                entries[idx].case_const_idx = cidx;
            }
            if (bad) { free(entries); c.type = CONST_NONE; break; }
            c.str_switch.mask        = (int)mask;
            c.str_switch.addend      = addend;
            c.str_switch.count       = (int)count;
            c.str_switch.default_pc  = (int)defpc;
            c.str_switch.entries     = entries;
            break;
        }
        case CONST_NUM_SWITCH: {
            uint32_t mask   = read_u32(f);
            uint32_t addend = read_u32(f);
            uint32_t count  = read_u32(f);
            uint32_t defpc  = read_u32(f);
            if (mask == 0 || ((mask + 1) & mask) != 0 || count > mask + 1) {
                c.type = CONST_NONE;
                break;
            }
            if (!fits_in_file(f, file_size, count, 12)) {       // 3 u32 per live entry
                c.type = CONST_NONE;
                break;
            }
            int cap = (int)mask + 1;
            NumSwitchEntry* entries = (NumSwitchEntry*)malloc(
                sizeof(NumSwitchEntry) * cap);
            if (!entries) { c.type = CONST_NONE; break; }
            for (int i = 0; i < cap; i++) {
                entries[i].bits = 0;
                entries[i].target = -1;
            }
            bool bad = false;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t lo = read_u32(f);
                uint32_t hi = read_u32(f);
                int tgt     = (int)read_u32(f);
                uint64_t bits = ((uint64_t)hi << 32) | (uint64_t)lo;
                uint32_t h = 2166136261u;                       // must match num_sw_hash
                h ^= (uint32_t)bits;             h *= 16777619u;
                h ^= (uint32_t)(bits >> 32);     h *= 16777619u;
                h ^= h >> 15;                                   // avalanche (must match num_sw_hash)
                h *= 2246822519u;
                h ^= h >> 13;
                uint32_t idx = (h ^ addend) & mask;
                if (entries[idx].target >= 0) bad = true;        // collision: forged file
                entries[idx].bits   = bits;
                entries[idx].target = tgt;
            }
            if (bad) { free(entries); c.type = CONST_NONE; break; }
            c.num_switch.mask        = (int)mask;
            c.num_switch.addend      = addend;
            c.num_switch.count       = (int)count;
            c.num_switch.default_pc  = (int)defpc;
            c.num_switch.entries     = entries;
            break;
        }
        default: {
            c.type = CONST_NONE;                  // fallback for unknown
            break;
        }
    }
    return c;                                     // cached_str is guaranteed NULL
}

// loads a bytecode chunk from a .sinterc file, restoring all sections
BytecodeChunk* bytecode_load(const char* path) {
    FILE* f = fopen(path, "rb");                                // open bytecode file
    if (!f) {
        print_error("Cannot open bytecode file '%s'", path);
        return NULL;
    }

    // capture the total file size once; every section count is validated
    // against what remains, so forged or truncated counts are rejected
    // before any allocation or loop runs
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long file_size = ftell(f);
    if (file_size < 8) {                                        // need at least magic + one count
        print_error("Invalid bytecode file: too short");
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }

    // verify header: magic number must match
    uint32_t magic = read_u32(f);                               // read magic number
    if (magic != SINTERC_MAGIC) {                                 // verify "SINTER"
        print_error("Invalid bytecode file: bad magic number (expected SINTER)");
        fclose(f);
        return NULL;
    }

    uint32_t flags = read_u32(f);                               // bit 0: uses_ui

    BytecodeChunk* chunk = bytecode_create();                   // create empty chunk
    if (!chunk) {
        fclose(f);
        return NULL;
    }
    chunk->uses_ui = (flags & 1u) != 0;                         // restore ui-usage bit
    
    // load code section: all instructions
    uint32_t code_count = read_u32(f);                          // read instruction count
    if (!fits_in_file(f, file_size, code_count, 16)) {          // 16 bytes per instruction
        print_error("Invalid bytecode: code section exceeds file size");
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < code_count; i++) {
        Instruction inst = read_instruction(f);                 // read each instruction
        bytecode_emit(chunk, inst);                             // add to chunk
    }
    
    // load constants section: all constants from the pool
    uint32_t const_count = read_u32(f);                         // read constant count
    if (!fits_in_file(f, file_size, const_count, 4)) {          // 4 bytes minimum per constant
        print_error("Invalid bytecode: constant section exceeds file size");
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < const_count; i++) {
        Constant c = read_constant(f, file_size);               // read each constant (bounds-checked)
        bytecode_add_constant(chunk, c);                        // add to chunk
    }
    
    // load globals section: all global variables
    uint32_t global_count = read_u32(f);                        // read global count
    if (global_count > VM_MAX_GLOBALS) {                        // hard cap: matches vm globals array
        print_error("Invalid bytecode: too many globals (%u > %d)", global_count, VM_MAX_GLOBALS);
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    if (!fits_in_file(f, file_size, global_count, 8)) {         // min 4-byte length + 4-byte index
        print_error("Invalid bytecode: globals section exceeds file size");
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < global_count; i++) {
        char* name = read_string(f, file_size);                 // read global name
        if (name) {
            bytecode_add_global(chunk, name);                   // add to chunk
            free(name);                                         // free temporary name
        }
        read_u32(f);                                            // skip stored index (recalculated)
    }
    
    // load functions section: all function metadata
    uint32_t func_count = read_u32(f);                          // read function count
    if (!fits_in_file(f, file_size, func_count, 24)) {          // name-len + 5 * u32 = 24 bytes minimum
        print_error("Invalid bytecode: functions section exceeds file size");
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < func_count; i++) {
        char* name = read_string(f, file_size);                 // read function name
        uint32_t address = read_u32(f);                         // read entry address
        uint32_t arity = read_u32(f);                           // read parameter count
        uint32_t local_count = read_u32(f);                     // read local count
        uint32_t max_registers = read_u32(f);                   // read max registers
        
        int func_idx = bytecode_add_function(chunk, name ? name : "(anonymous)", (int)arity);  // add function
        if (func_idx >= 0 && func_idx < chunk->func_count) {    // success
            chunk->functions[func_idx].address = (int)address;  // restore address
            chunk->functions[func_idx].local_count = (int)local_count;      // restore local count
            chunk->functions[func_idx].max_registers = (int)max_registers;  // restore max regs
        }
        
        free(name);                                             // free temporary name
    }
    
    // load string pool: interned strings for deduplication
    uint32_t string_count = read_u32(f);                        // read string pool count
    if (!fits_in_file(f, file_size, string_count, 4)) {         // 4 bytes for each length prefix
        print_error("Invalid bytecode: string pool section exceeds file size");
        bytecode_destroy(chunk);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < string_count; i++) {
        char* str = read_string(f, file_size);                  // read pooled string
        if (str) {
            bytecode_intern_string(chunk, str);                 // intern into chunk
            free(str);                                          // free temporary string
        }
    }
    
    fclose(f);                                                  // close file
    return chunk;                                               // return loaded chunk
}

// executes a bytecode file directly, bypassing tokenization and parsing
bool execute_bytecode_file(const char* filepath, int argc, char** argv, bool skip_script_name, int* out_exit_code) {
    if (!filepath) return false;                                // validate path
    
    BytecodeChunk* chunk = bytecode_load(filepath);
    if (!chunk) {                                               // load failed
        print_error("Failed to load bytecode from '%s'", filepath);
        return false;
    }
    
    if (chunk->func_count == 0) {                               // no functions found
        print_error("Invalid bytecode: no functions found");
        bytecode_destroy(chunk);
        return false;
    }
    
    VM* vm = vm_create("");                                     // empty source for bytecode
    if (!vm) {                                                  // vm creation failed
        bytecode_destroy(chunk);
        print_error("Failed to create VM");
        return false;
    }
    
    vm_set_args(vm, argc, argv, skip_script_name);              // set cli args
    
    if (chunk->functions[0].max_registers == 0) {               // not set
        chunk->functions[0].max_registers = 16;                 // set default minimum
    }
    
    bool ok = vm_execute(vm, chunk);                            // run vm

    bool want_exit = vm->exit_requested;                        // capture before vm_destroy
    int  exit_code = vm->exit_code;                             // capture before vm_destroy

    vm_destroy(vm);                                             // free vm
    bytecode_destroy(chunk);                                    // free chunk

    if (out_exit_code) *out_exit_code = want_exit ? exit_code : -1;  // publish requested code
    return ok;                                                  // return execution result
}