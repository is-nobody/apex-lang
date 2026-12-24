// source/compiler/codegen_match.c
// Match statement codegen with fused constant checks
// https://github.com/is-nobody/sinter-language
// MIT license

#include "codegen_internal.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

// emits a fused match check that jumps to a target when the subject matches
int emit_match_check(CodeGenerator* cg, int subject_reg, ASTNode* pattern, int line) {
    if (pattern->type == AST_LITERAL_NUMBER) {
        int idx = bytecode_add_number_constant(cg->chunk,
                                               pattern->literal_number.number_value);
        return emit(cg, INST(OP_JUMP_MATCH_NUM, 0, subject_reg, idx), line);
    }
    if (pattern->type == AST_LITERAL_STRING) {
        int idx = bytecode_add_string_constant(cg->chunk,
                                               pattern->literal_string.string_value);
        return emit(cg, INST(OP_JUMP_MATCH_STR, 0, subject_reg, idx), line);
    }
    if (pattern->type == AST_LITERAL_BOOL) {
        return emit(cg, INST(OP_JUMP_MATCH_BOOL, 0, subject_reg,
                             pattern->literal_bool.bool_value ? 1 : 0), line);
    }
    if (pattern->type == AST_LITERAL_NONE) {
        return emit(cg, INST(OP_JUMP_MATCH_NONE, 0, subject_reg, 0), line);
    }
    if (pattern->type == AST_UNARY && pattern->unary.op == TOKEN_MINUS &&
        pattern->unary.operand->type == AST_LITERAL_NUMBER) {
        double val = -pattern->unary.operand->literal_number.number_value;
        int idx = bytecode_add_number_constant(cg->chunk, val);
        return emit(cg, INST(OP_JUMP_MATCH_NUM, 0, subject_reg, idx), line);
    }
    return -1;  // parser already reported invalid pattern
}

// clears const-known for any local that `body` assigns; leaves other flags alone
static void invalidate_consts_for_body(CodeGenerator* cg, ASTNode* body) {
    if (!body) return;
    for (int i = 0; i < cg->locals.count; i++) {
        if (body_assigns_name(body, cg->locals.names[i])) {
            cg->locals.const_known[i] = false;
        }
    }
}

// minimum case count to justify building a perfect-hash switch table
#define MATCH_SWITCH_THRESHOLD 4

// djb2 hash matching intern_hash / string_get_hash (must stay identical)
static uint32_t sw_djb2(const char* s, int len) {
    uint32_t h = 5381;
    for (int i = 0; i < len; i++) h = ((h << 5) + h) + (uint8_t)s[i];
    return h;
}

// search for an XOR addend such that (hash ^ addend) & mask is injective over `hashes`
static bool sw_find_perfect_addend(const uint32_t* hashes, int n, uint32_t mask,
                                    uint32_t* out_addend) {
    for (uint32_t addend = 0; addend < 65536u; addend++) {       // wider cap: masks can now grow
        bool ok = true;
        for (int i = 0; i < n && ok; i++) {
            uint32_t hi = (hashes[i] ^ addend) & mask;
            for (int j = 0; j < i; j++) {
                uint32_t hj = (hashes[j] ^ addend) & mask;
                if (hi == hj) { ok = false; break; }
            }
        }
        if (ok) { *out_addend = addend; return true; }
    }
    return false;
}

// canonical IEEE-754 bits: collapse -0.0 to +0.0
static uint64_t canonical_double_bits(double n) {
    if (n == 0.0) n = 0.0;
    uint64_t bits; memcpy(&bits, &n, 8);
    return bits;
}

// fnv-1a over the 64-bit bit pattern; must match hash_value_key's numeric branch
static uint32_t num_sw_hash(uint64_t bits) {
    uint32_t h = 2166136261u;
    h ^= (uint32_t)bits;             h *= 16777619u;
    h ^= (uint32_t)(bits >> 32);     h *= 16777619u;
    h ^= h >> 15;                              // final avalanche step
    h *= 2246822519u;
    h ^= h >> 13;
    return h;
}

// extract a double from a constant numeric pattern (literal or -literal)
static bool pattern_num_value(ASTNode* pattern, double* out) {
    if (pattern->type == AST_LITERAL_NUMBER) {
        *out = pattern->literal_number.number_value;
        return true;
    }
    if (pattern->type == AST_UNARY && pattern->unary.op == TOKEN_MINUS &&
        pattern->unary.operand->type == AST_LITERAL_NUMBER) {
        *out = -pattern->unary.operand->literal_number.number_value;
        return true;
    }
    return false;
}

// extracts an integer from a constant match pattern; returns false for anything else
static bool pattern_int_value(ASTNode* pattern, int* out) {
    double v;
    if (pattern->type == AST_LITERAL_NUMBER) {
        v = pattern->literal_number.number_value;
    } else if (pattern->type == AST_UNARY && pattern->unary.op == TOKEN_MINUS &&
               pattern->unary.operand->type == AST_LITERAL_NUMBER) {
        v = -pattern->unary.operand->literal_number.number_value;
    } else {
        return false;
    }
    if (v != (double)(long long)v) return false;
    if (v < (double)INT_MIN || v > (double)INT_MAX) return false;
    *out = (int)v;
    return true;
}

// emits a jump-table dispatch when the case patterns are dense integer constants
static bool try_match_jump_table(CodeGenerator* cg, int subject_reg,
                                 ASTNodeList* cases, ASTNode* default_case,
                                 int case_count, int line,
                                 LocalNumSnap match_before,
                                 int saved_num_count, int saved_str_count) {
    if (case_count < 3) return false;                            // chain is cheaper for tiny matches

    int pat_count = 0;                                           // total 'or' alternatives
    for (int i = 0; i < case_count; i++)
        pat_count += cases->nodes[i]->case_stmt.patterns->count;

    int* values = (int*)malloc(sizeof(int) * pat_count);          // extracted integer per pattern
    int* owner  = (int*)malloc(sizeof(int) * pat_count);          // case owning each pattern
    int min_v = INT_MAX, max_v = INT_MIN;
    int p = 0;
    for (int i = 0; i < case_count; i++) {
        ASTNodeList* pats = cases->nodes[i]->case_stmt.patterns;
        for (int j = 0; j < pats->count; j++, p++) {
            if (!pattern_int_value(pats->nodes[j], &values[p])) {
                free(values); free(owner);
                return false;                                    // non-integer pattern: bail
            }
            owner[p] = i;                                        // remember owning case
            if (values[p] < min_v) min_v = values[p];
            if (values[p] > max_v) max_v = values[p];
        }
    }
    for (int i = 0; i < pat_count; i++) {                        // reject duplicate values
        for (int j = i + 1; j < pat_count; j++) {
            if (values[i] == values[j]) { free(values); free(owner); return false; }
        }
    }

    long long range = (long long)max_v - (long long)min_v + 1;
    if (range > 16LL * pat_count || range > 512) {               // density and absolute caps
        free(values);
        free(owner);
        return false;
    }

    int* addresses = (int*)malloc(sizeof(int) * (size_t)range);  // owned by the constant
    for (long long i = 0; i < range; i++) addresses[i] = -1;     // filled in after bodies

    Constant c;
    memset(&c, 0, sizeof(c));
    c.type = CONST_JUMP_TABLE;
    c.jump_table.addresses = addresses;
    c.jump_table.count     = (int)range;
    int table_idx = bytecode_add_constant(cg->chunk, c);

    emit(cg, INST(OP_JUMP_TABLE, subject_reg, min_v, table_idx), line);  // fused dispatch
    int no_match_jump = emit(cg, INST(OP_JUMP, 0, 0, 0), line);          // out-of-range / hole

    int prev_floor = cg->register_floor;
    int new_floor = subject_reg + 1;                             // pin subject across all bodies
    if (new_floor < prev_floor) new_floor = prev_floor;
    cg->register_floor = new_floor;

    int* case_addrs = (int*)malloc(sizeof(int) * case_count);    // body start per case
    int* end_jumps  = (int*)malloc(sizeof(int) * (case_count + 2));
    int  end_jump_count = 0;

    for (int i = 0; i < case_count; i++) {                       // emit case bodies
        ASTNode* case_node = cases->nodes[i];
        restore_numbers(cg, match_before);
            num_cache_truncate(cg, saved_num_count);             // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);             // discard then-branch string cache
        case_addrs[i] = bytecode_current_offset(cg->chunk);
        codegen_block(cg, case_node->case_stmt.body);
        if (!stmt_always_exits(case_node->case_stmt.body)) {     // dead JUMP after return/break/continue
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }

    int default_addr = -1;
    if (default_case) {                                          // optional default body
        restore_numbers(cg, match_before);
            num_cache_truncate(cg, saved_num_count);             // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);             // discard then-branch string cache
        default_addr = bytecode_current_offset(cg->chunk);
        codegen_block(cg, default_case->case_stmt.body);
        if (!stmt_always_exits(default_case->case_stmt.body)) {
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }

    cg->register_floor = prev_floor;

    restore_numbers(cg, match_before);                           // merge: clobber consts each body touches
    for (int i = 0; i < case_count; i++) {
        invalidate_consts_for_body(cg, cases->nodes[i]->case_stmt.body);
    }
    if (default_case) {
        invalidate_consts_for_body(cg, default_case->case_stmt.body);
    }
            num_cache_truncate(cg, saved_num_count);             // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);             // discard then-branch string cache

    int end_addr = bytecode_current_offset(cg->chunk);
    int fallback = (default_addr >= 0) ? default_addr : end_addr;

    for (int i = 0; i < pat_count; i++) {                        // populate table slots
        addresses[values[i] - min_v] = case_addrs[owner[i]];     // every alternative hits its owner's body
    }
    for (long long i = 0; i < range; i++) {                      // holes route to default/end
        if (addresses[i] == -1) addresses[i] = fallback;
        mark_jump_target(cg, addresses[i]);
    }

    PATCH_JUMP(cg, no_match_jump, fallback);                     // out-of-range fallthrough
    for (int i = 0; i < end_jump_count; i++) {
        PATCH_JUMP(cg, end_jumps[i], end_addr);
    }

    free(values);
    free(owner);
    free(case_addrs);
    free(end_jumps);

    free_register(cg, subject_reg);
    cg->imm_lvn.count = 0;                                       // match end is a merge point
    return true;
}

// emits an OP_SWITCH_STR dispatch when all cases are string literals
static bool try_match_str_switch(CodeGenerator* cg, int subject_reg,
                                 ASTNodeList* cases, ASTNode* default_case,
                                 int case_count, int line,
                                 LocalNumSnap match_before,
                                 int saved_num_count, int saved_str_count) {
    if (case_count < MATCH_SWITCH_THRESHOLD) return false;

    int pat_count = 0;                                            // total 'or' alternatives
    for (int i = 0; i < case_count; i++)
        for (int j = 0; j < cases->nodes[i]->case_stmt.patterns->count; j++)
            if (cases->nodes[i]->case_stmt.patterns->nodes[j]->type != AST_LITERAL_STRING) return false;
            else pat_count++;

    uint32_t* hashes = (uint32_t*)malloc(sizeof(uint32_t) * pat_count);
    int*      consts = (int*)malloc(sizeof(int) * pat_count);
    int*      owner  = (int*)malloc(sizeof(int) * pat_count);     // case owning each pattern
    int p = 0;
    for (int i = 0; i < case_count; i++) {
        ASTNodeList* pats = cases->nodes[i]->case_stmt.patterns;
        for (int j = 0; j < pats->count; j++, p++) {
            const char* s = pats->nodes[j]->literal_string.string_value;
            int len = (int)strlen(s);
            hashes[p] = sw_djb2(s, len);
            consts[p] = bytecode_add_string_constant(cg->chunk, s);
            owner[p]  = i;                                        // remember owning case
        }
    }

    int cap = 8;
    while (cap < pat_count * 4) cap <<= 1;
    uint32_t addend = 0;
    uint32_t mask = (uint32_t)cap - 1;
    bool found = false;
    for (int bump = 0; bump < 10; bump++) {                  // 10 bumps = up to mask 32767
        if (sw_find_perfect_addend(hashes, pat_count, mask, &addend)) {
            found = true;
            break;
        }
        cap <<= 1;
        mask = (uint32_t)cap - 1;
        if (cap > 4096) break;                               // absolute cap: 4096 slots max
    }
    if (!found) { free(hashes); free(consts); free(owner); return false; }

    StringSwitchEntry* entries = (StringSwitchEntry*)malloc(sizeof(StringSwitchEntry) * cap);
    for (int i = 0; i < cap; i++) {
        entries[i].hash = 0;
        entries[i].target = -1;
        entries[i].case_const_idx = -1;
    }
    for (int i = 0; i < pat_count; i++) {
        uint32_t idx = (hashes[i] ^ addend) & mask;
        entries[idx].hash = hashes[i];
        entries[idx].case_const_idx = consts[i];
    }

    Constant cc;
    memset(&cc, 0, sizeof(cc));
    cc.type              = CONST_STR_SWITCH;
    cc.str_switch.mask        = (int)mask;
    cc.str_switch.addend      = addend;
    cc.str_switch.count       = pat_count;
    cc.str_switch.entries     = entries;
    cc.str_switch.default_pc  = -1;                             // patched after bodies
    int table_idx = bytecode_add_constant(cg->chunk, cc);

    emit(cg, INST(OP_SWITCH_STR, subject_reg, table_idx, 0), line);

    int prev_floor = cg->register_floor;
    int new_floor = subject_reg + 1;
    if (new_floor < prev_floor) new_floor = prev_floor;
    cg->register_floor = new_floor;

    int* end_jumps = (int*)malloc(sizeof(int) * (case_count + 2));
    int  end_jump_count = 0;

    int* case_addrs = (int*)malloc(sizeof(int) * case_count);    // body start per case
    for (int i = 0; i < case_count; i++) {
        ASTNode* case_node = cases->nodes[i];
        restore_numbers(cg, match_before);
        num_cache_truncate(cg, saved_num_count);
        str_cache_truncate(cg, saved_str_count);

        case_addrs[i] = bytecode_current_offset(cg->chunk);
        codegen_block(cg, case_node->case_stmt.body);
        if (!stmt_always_exits(case_node->case_stmt.body)) {
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }
    for (int i = 0; i < pat_count; i++) {                        // publish each pattern's slot target
        uint32_t idx = (hashes[i] ^ addend) & mask;
        entries[idx].target = case_addrs[owner[i]];              // point slot at owner's body
    }

    int default_addr = -1;
    if (default_case) {
        restore_numbers(cg, match_before);
        num_cache_truncate(cg, saved_num_count);
        str_cache_truncate(cg, saved_str_count);
        default_addr = bytecode_current_offset(cg->chunk);
        codegen_block(cg, default_case->case_stmt.body);
        if (!stmt_always_exits(default_case->case_stmt.body)) {
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }

    cg->register_floor = prev_floor;

    restore_numbers(cg, match_before);
    for (int i = 0; i < case_count; i++)
        invalidate_consts_for_body(cg, cases->nodes[i]->case_stmt.body);
    if (default_case) invalidate_consts_for_body(cg, default_case->case_stmt.body);
    num_cache_truncate(cg, saved_num_count);
    str_cache_truncate(cg, saved_str_count);

    int end_addr = bytecode_current_offset(cg->chunk);
    int fallback = (default_addr >= 0) ? default_addr : end_addr;
    cg->chunk->constants[table_idx].str_switch.default_pc = fallback;

    for (int i = 0; i < end_jump_count; i++) PATCH_JUMP(cg, end_jumps[i], end_addr);

    free(hashes); free(consts); free(owner); free(case_addrs); free(end_jumps);
    free_register(cg, subject_reg);
    cg->imm_lvn.count = 0;
    return true;
}

// emits an OP_SWITCH_NUM dispatch when all cases are numeric literals
static bool try_match_num_switch(CodeGenerator* cg, int subject_reg,
                                 ASTNodeList* cases, ASTNode* default_case,
                                 int case_count, int line,
                                 LocalNumSnap match_before,
                                 int saved_num_count, int saved_str_count) {
    if (case_count < MATCH_SWITCH_THRESHOLD) return false;

    int pat_count = 0;                                            // total 'or' alternatives
    for (int i = 0; i < case_count; i++)
        pat_count += cases->nodes[i]->case_stmt.patterns->count;

    double* values = (double*)malloc(sizeof(double) * pat_count);
    for (int i = 0, p = 0; i < case_count; i++) {
        ASTNodeList* pats = cases->nodes[i]->case_stmt.patterns;
        for (int j = 0; j < pats->count; j++, p++) {
            if (!pattern_num_value(pats->nodes[j], &values[p])) {
                free(values); return false;
            }
            if (values[p] != values[p]) { free(values); return false; }   // reject NaN
        }
    }
    for (int i = 0; i < pat_count; i++) {                               // reject duplicates
        for (int j = i + 1; j < pat_count; j++) {
            if (canonical_double_bits(values[i]) == canonical_double_bits(values[j])) {
                free(values); return false;
            }
        }
    }

    int cap = 8;
    while (cap < pat_count * 4) cap <<= 1;
    uint32_t mask = (uint32_t)cap - 1;

    uint32_t* hashes  = (uint32_t*)malloc(sizeof(uint32_t) * pat_count);
    uint64_t* bitsarr = (uint64_t*)malloc(sizeof(uint64_t) * pat_count);
    int*      owner   = (int*)malloc(sizeof(int) * pat_count);    // case owning each pattern
    for (int i = 0, p = 0; i < case_count; i++) {
        ASTNodeList* pats = cases->nodes[i]->case_stmt.patterns;
        for (int j = 0; j < pats->count; j++, p++) {
            bitsarr[p] = canonical_double_bits(values[p]);
            hashes[p]  = num_sw_hash(bitsarr[p]);
            owner[p]   = i;                                       // remember owning case
        }
    }

    uint32_t addend = 0;
    bool found = false;
    for (int bump = 0; bump < 10; bump++) {
        if (sw_find_perfect_addend(hashes, pat_count, mask, &addend)) {
            found = true;
            break;
        }
        cap <<= 1;
        mask = (uint32_t)cap - 1;
        if (cap > 4096) break;
    }
    if (!found) { free(values); free(hashes); free(bitsarr); free(owner); return false; }

    NumSwitchEntry* entries = (NumSwitchEntry*)malloc(sizeof(NumSwitchEntry) * cap);
    for (int i = 0; i < cap; i++) { entries[i].bits = 0; entries[i].target = -1; }
    for (int i = 0; i < pat_count; i++) {
        uint32_t idx = (hashes[i] ^ addend) & mask;
        entries[idx].bits = bitsarr[i];
    }

    Constant cc;
    memset(&cc, 0, sizeof(cc));
    cc.type                    = CONST_NUM_SWITCH;
    cc.num_switch.mask         = (int)mask;
    cc.num_switch.addend       = addend;
    cc.num_switch.count        = pat_count;
    cc.num_switch.entries      = entries;
    cc.num_switch.default_pc   = -1;
    int table_idx = bytecode_add_constant(cg->chunk, cc);

    emit(cg, INST(OP_SWITCH_NUM, subject_reg, table_idx, 0), line);

    int prev_floor = cg->register_floor;
    int new_floor = subject_reg + 1;
    if (new_floor < prev_floor) new_floor = prev_floor;
    cg->register_floor = new_floor;

    int* end_jumps = (int*)malloc(sizeof(int) * (case_count + 2));
    int  end_jump_count = 0;

    int* case_addrs = (int*)malloc(sizeof(int) * case_count);    // body start per case
    for (int i = 0; i < case_count; i++) {
        ASTNode* case_node = cases->nodes[i];
        restore_numbers(cg, match_before);
        num_cache_truncate(cg, saved_num_count);
        str_cache_truncate(cg, saved_str_count);

        case_addrs[i] = bytecode_current_offset(cg->chunk);
        codegen_block(cg, case_node->case_stmt.body);
        if (!stmt_always_exits(case_node->case_stmt.body)) {
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }
    for (int i = 0; i < pat_count; i++) {                        // publish each pattern's slot target
        uint32_t idx = (hashes[i] ^ addend) & mask;
        entries[idx].target = case_addrs[owner[i]];              // point slot at owner's body
    }

    int default_addr = -1;
    if (default_case) {
        restore_numbers(cg, match_before);
        num_cache_truncate(cg, saved_num_count);
        str_cache_truncate(cg, saved_str_count);
        default_addr = bytecode_current_offset(cg->chunk);
        codegen_block(cg, default_case->case_stmt.body);
        if (!stmt_always_exits(default_case->case_stmt.body)) {
            end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);
        }
    }

    cg->register_floor = prev_floor;
    restore_numbers(cg, match_before);
    for (int i = 0; i < case_count; i++)
        invalidate_consts_for_body(cg, cases->nodes[i]->case_stmt.body);
    if (default_case) invalidate_consts_for_body(cg, default_case->case_stmt.body);
    num_cache_truncate(cg, saved_num_count);
    str_cache_truncate(cg, saved_str_count);

    int end_addr = bytecode_current_offset(cg->chunk);
    int fallback = (default_addr >= 0) ? default_addr : end_addr;
    cg->chunk->constants[table_idx].num_switch.default_pc = fallback;

    for (int i = 0; i < end_jump_count; i++) PATCH_JUMP(cg, end_jumps[i], end_addr);

    free(values); free(hashes); free(bitsarr); free(owner); free(case_addrs); free(end_jumps);
    free_register(cg, subject_reg);
    cg->imm_lvn.count = 0;
    return true;
}

// emits a match statement as a chain of fused constant checks and jumps
void codegen_match_statement(CodeGenerator* cg, ASTNode* node) {
    LocalNumSnap match_before = snap_numbers(cg);                        // snapshot before any case body

    int saved_num_count = cg->num_cache.count;
    int saved_str_count = cg->str_cache.count;

    int subject_reg = codegen_expression(cg, node->match_stmt.subject);  // evaluate subject
    ASTNodeList* cases = node->match_stmt.cases;                         // non-default cases
    ASTNode* default_case = node->match_stmt.default_case;               // optional default
    int case_count = cases->count;                                       // number of non-default cases
    int line = node->line;                                               // source line for debug info

    // dense integer cases: fuse into a single dispatch table
    if (try_match_jump_table(cg, subject_reg, cases, default_case,
                             case_count, line, match_before,
                             saved_num_count, saved_str_count)) {
        free_snap(match_before);                                         // helper consumed everything
        return;
    }

    // all-string cases: perfect-hash dispatch
    if (try_match_str_switch(cg, subject_reg, cases, default_case,
                             case_count, line, match_before,
                             saved_num_count, saved_str_count)) {
        free_snap(match_before);
        return;
    }

    // all-numeric cases (non-dense or fractional): perfect-hash dispatch
    if (try_match_num_switch(cg, subject_reg, cases, default_case,
                             case_count, line, match_before,
                             saved_num_count, saved_str_count)) {
        free_snap(match_before);
        return;
    }

    int total_pats = 0;                                                    // total 'or' alternatives
    for (int i = 0; i < case_count; i++)
        total_pats += cases->nodes[i]->case_stmt.patterns->count;

    int* match_jumps = (int*)malloc(sizeof(int) * (total_pats > 0 ? total_pats : 1));  // jump offsets per pattern
    int* pat_owner   = (int*)malloc(sizeof(int) * (total_pats > 0 ? total_pats : 1));  // case owning each pattern
    int* end_jumps = (int*)malloc(sizeof(int) * (case_count + 2));       // jumps to match end
    int end_jump_count = 0;                                              // number of end jumps emitted

    for (int i = 0, p = 0; i < case_count; i++) {                        // emit all pattern checks first
        ASTNodeList* pats = cases->nodes[i]->case_stmt.patterns;
        for (int j = 0; j < pats->count; j++, p++) {
            match_jumps[p] = emit_match_check(cg, subject_reg, pats->nodes[j], line);
            pat_owner[p]   = i;                                          // remember owning case
        }
    }
    int no_match_jump = emit(cg, INST(OP_JUMP, 0, 0, 0), line);          // jump when no case matched

    int prev_floor = cg->register_floor;                                 // save floor
    int new_floor = subject_reg + 1;                                     // pin subject across cases
    if (new_floor < prev_floor) new_floor = prev_floor;                  // never lower an outer floor
    cg->register_floor = new_floor;
    for (int i = 0; i < case_count; i++) {                               // emit each case body once
        ASTNode* case_node = cases->nodes[i];
        restore_numbers(cg, match_before);                               // reset flags before each case body
            num_cache_truncate(cg, saved_num_count);                     // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);                     // discard then-branch string cache
        int body_start = bytecode_current_offset(cg->chunk);             // body start address
        for (int p = 0; p < total_pats; p++) {                           // patch every alternative
            if (pat_owner[p] == i) {
                PATCH_JUMP(cg, match_jumps[p], body_start);              // all alternatives share one body
            }
        }
        codegen_block(cg, case_node->case_stmt.body);                    // emit body block
        end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);  // jump to end
    }

    if (default_case) {                                                  // emit default body
        restore_numbers(cg, match_before);                               // reset flags before default body
            num_cache_truncate(cg, saved_num_count);                     // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);                     // discard then-branch string cache
        int default_start = bytecode_current_offset(cg->chunk);          // default body start
        PATCH_JUMP(cg, no_match_jump, default_start);                    // patch no-match jump
        codegen_block(cg, default_case->case_stmt.body);                 // emit default body
        end_jumps[end_jump_count++] = emit(cg, INST(OP_JUMP, 0, 0, 0), line);  // jump to end
    }
    cg->register_floor = prev_floor;                                     // restore floor after match

    // restore numeric flags to the pre-match state, but clear const-known for any local a case body
    restore_numbers(cg, match_before);
    for (int i = 0; i < case_count; i++) {
        invalidate_consts_for_body(cg, cases->nodes[i]->case_stmt.body);
    }
    if (default_case) {
        invalidate_consts_for_body(cg, default_case->case_stmt.body);
    }

    // after the match, register contents depend on which case ran
            num_cache_truncate(cg, saved_num_count);                     // discard then-branch numeric cache
            str_cache_truncate(cg, saved_str_count);                     // discard then-branch string cache

    int end_addr = bytecode_current_offset(cg->chunk);                   // match end address
    if (!default_case) {
        PATCH_JUMP(cg, no_match_jump, end_addr);                         // no default: go to end
    }
    for (int i = 0; i < end_jump_count; i++) {                           // patch all end jumps
        PATCH_JUMP(cg, end_jumps[i], end_addr);
    }

    free(match_jumps);
    free(pat_owner);
    free(end_jumps);
    free_snap(match_before);                                             // release snapshot
    free_register(cg, subject_reg);                                      // release subject register

    cg->imm_lvn.count = 0;                                               // match end is a merge point
}