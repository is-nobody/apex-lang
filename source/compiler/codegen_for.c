// source/compiler/codegen_for.c
// For-loop codegen: numeric range and table iteration
// https://github.com/is-nobody/sinter-language
// MIT license

#include "codegen_internal.h"
#include "codegen_internal.h"
#include <stdlib.h>
#include <string.h>

// true when `cond` reads any name that `body` assigns; conservative on calls
static bool cond_reads_assigned(ASTNode* cond, ASTNode* body) {
    if (!cond || !body) return true;                            // conservative
    switch (cond->type) {
        case AST_LITERAL_NUMBER:
        case AST_LITERAL_STRING:
        case AST_LITERAL_BOOL:
        case AST_LITERAL_NONE:
            return false;
        case AST_IDENTIFIER:
            return body_assigns_name(body, cond->identifier.name);
        case AST_BINARY:
            return cond_reads_assigned(cond->binary.left, body) ||
                   cond_reads_assigned(cond->binary.right, body);
        case AST_UNARY:
            return cond_reads_assigned(cond->unary.operand, body);
        case AST_INDEX_ACCESS:
            return cond_reads_assigned(cond->access.object, body) ||
                   cond_reads_assigned(cond->access.member, body);
        case AST_TERNARY:
            return cond_reads_assigned(cond->ternary.condition, body) ||
                   cond_reads_assigned(cond->ternary.true_expr, body) ||
                   cond_reads_assigned(cond->ternary.false_expr, body);
        case AST_STRING_INTERP:
            for (int i = 0; i < cond->string_interp.parts->count; i++) {
                if (cond_reads_assigned(cond->string_interp.parts->nodes[i], body)) return true;
            }
            return false;
        default:
            return true;                                        // calls, awaits, unknown: reject
    }
}

// true when `cond` is loop-invariant: reads neither the loop variable nor anything the body assigns
static bool cond_is_loop_invariant(ASTNode* cond, ASTNode* body, const char* loop_var) {
    if (!cond) return false;
    if (loop_var && ast_references_local(cond, loop_var)) return false;
    if (cond_reads_assigned(cond, body)) return false;
    return true;
}

// finds the first top-level if whose condition is loop-invariant; returns index or -1
static int find_unswitchable_if(ASTNode* body, const char* loop_var) {
    if (!body || (body->type != AST_BLOCK && body->type != AST_PROGRAM)) return -1;
    if (body_unsafe_for_licm(body)) return -1;                  // calls, awaits, indexed assigns
    if (body->block.statements->count - 1 > 6) return -1;       // code-bloat cap on pre+post
    for (int i = 0; i < body->block.statements->count; i++) {
        ASTNode* stmt = body->block.statements->nodes[i];
        if (!stmt || stmt->type != AST_IF_STMT) continue;
        if (stmt->if_stmt.elif_chain) continue;                 // elif chains not supported
        if (!cond_is_loop_invariant(stmt->if_stmt.condition, body, loop_var)) continue;
        return i;
    }
    return -1;
}

// builds a statement list = pre + branch content + post, dropping the if itself
static ASTNodeList* build_split_stmts(ASTNode* body, int if_idx, ASTNode* branch) {
    ASTNodeList* result = ast_list_create();
    ASTNodeList* src = body->block.statements;
    for (int i = 0; i < src->count; i++) {
        if (i == if_idx) {
            if (branch && (branch->type == AST_BLOCK || branch->type == AST_PROGRAM)) {
                ASTNodeList* bl = branch->block.statements;
                for (int j = 0; j < bl->count; j++) ast_list_add(result, bl->nodes[j]);
            }
        } else {
            ast_list_add(result, src->nodes[i]);
        }
    }
    return result;
}

// emits two duplicated loops guarded by the invariant condition
static void emit_unswitched_for(CodeGenerator* cg, ASTNode* node, int if_idx) {
    ASTNode* body = node->for_stmt.body;
    ASTNodeList* orig = body->block.statements;
    ASTNode* if_node = orig->nodes[if_idx];
    ASTNode* cond = if_node->if_stmt.condition;
    ASTNode* then_br = if_node->if_stmt.then_branch;
    ASTNode* else_br = if_node->if_stmt.else_branch;

    ASTNodeList* then_stmts = build_split_stmts(body, if_idx, then_br);

    bool else_is_empty = (else_br == NULL) && (if_idx == 0) && (orig->count == 1);

    LocalNumSnap pre = snap_numbers(cg);
    int saved_num = cg->num_cache.count;
    int saved_str = cg->str_cache.count;

    int jump_false = codegen_optimized_condition(cg, cond, if_node->line);   // invariant: evaluate once
    if (jump_false < 0) {                                                    // fallback: non-comparison condition
        int cond_reg = codegen_expression(cg, cond);
        jump_false = emit(cg, INST(OP_JUMP_IF_FALSE, 0, cond_reg, 0), if_node->line);
        free_register(cg, cond_reg);
    }

    body->block.statements = then_stmts;                        // temporary body swap
    cg->unswitch_depth++;
    codegen_for_statement(cg, node);
    cg->unswitch_depth--;
    body->block.statements = orig;                              // restore
    ast_list_free(then_stmts);                                  // free the transient list container

    if (else_is_empty) {                                        // no else: fall through
        PATCH_JUMP(cg, jump_false, bytecode_current_offset(cg->chunk));
        free_snap(pre);
        return;
    }

    ASTNodeList* else_stmts = build_split_stmts(body, if_idx, else_br);

    int jump_end = bytecode_current_offset(cg->chunk);
    emit(cg, INST(OP_JUMP, 0, 0, 0), if_node->line);            // skip else-loop

    PATCH_JUMP(cg, jump_false, bytecode_current_offset(cg->chunk));

    num_cache_truncate(cg, saved_num);                          // else path: drop then-side caches
    str_cache_truncate(cg, saved_str);
    restore_numbers(cg, pre);

    body->block.statements = else_stmts;                        // temporary body swap
    cg->unswitch_depth++;
    codegen_for_statement(cg, node);
    cg->unswitch_depth--;
    body->block.statements = orig;
    ast_list_free(else_stmts);                                  // free the transient list container

    PATCH_JUMP(cg, jump_end, bytecode_current_offset(cg->chunk));

    free_snap(pre);
}

// true when any statement in `node` is a `continue` that targets the current loop
static bool body_has_continue(ASTNode* node) {
    if (!node) return false;
    switch (node->type) {
        case AST_CONTINUE_STMT: return true;
        case AST_FOR_STMT:      return false;                   // nested loop's continue targets itself
        case AST_FUNCTION_DECL: return false;                   // nested function has own control flow
        case AST_BLOCK:
        case AST_PROGRAM:
            for (int i = 0; i < node->block.statements->count; i++) {
                if (body_has_continue(node->block.statements->nodes[i])) return true;
            }
            return false;
        case AST_IF_STMT:
            return body_has_continue(node->if_stmt.then_branch) ||
                   body_has_continue(node->if_stmt.elif_chain) ||
                   body_has_continue(node->if_stmt.else_branch);
        case AST_MATCH_STMT:
            if (node->match_stmt.cases) {
                for (int i = 0; i < node->match_stmt.cases->count; i++) {
                    if (body_has_continue(node->match_stmt.cases->nodes[i])) return true;
                }
            }
            return body_has_continue(node->match_stmt.default_case);
        case AST_CASE:
            return body_has_continue(node->case_stmt.body);
        default:
            return false;
    }
}

// true when any statement in `node` is a `break` or `continue` targeting the current loop
static bool body_has_break_or_continue(ASTNode* node) {
    if (!node) return false;
    switch (node->type) {
        case AST_BREAK_STMT:
        case AST_CONTINUE_STMT: return true;
        case AST_FOR_STMT:      return false;                   // nested loop owns its own break/continue
        case AST_FUNCTION_DECL: return false;
        case AST_BLOCK:
        case AST_PROGRAM:
            for (int i = 0; i < node->block.statements->count; i++) {
                if (body_has_break_or_continue(node->block.statements->nodes[i])) return true;
            }
            return false;
        case AST_IF_STMT:
            return body_has_break_or_continue(node->if_stmt.then_branch) ||
                   body_has_break_or_continue(node->if_stmt.elif_chain) ||
                   body_has_break_or_continue(node->if_stmt.else_branch);
        case AST_MATCH_STMT:
            if (node->match_stmt.cases) {
                for (int i = 0; i < node->match_stmt.cases->count; i++) {
                    if (body_has_break_or_continue(node->match_stmt.cases->nodes[i])) return true;
                }
            }
            return body_has_break_or_continue(node->match_stmt.default_case);
        case AST_CASE:
            return body_has_break_or_continue(node->case_stmt.body);
        default:
            return false;
    }
}

// top-level statement count of the body block; rough code-bloat proxy
static int body_stmt_count(ASTNode* body) {
    if (!body || (body->type != AST_BLOCK && body->type != AST_PROGRAM)) return 0;
    return body->block.statements->count;
}

// true when the body contains control flow the while-shaped lowering compiles into internal conditional jumps
static bool body_has_internal_branches(ASTNode* node) {
    if (!node) return false;
    switch (node->type) {
        case AST_IF_STMT:                                      // if/else-if chains
        case AST_MATCH_STMT:                                   // match dispatch
        case AST_TERNARY:                                      // ternary expressions
            return true;
        case AST_BINARY:
            if (node->binary.op == TOKEN_AND || node->binary.op == TOKEN_OR)
                return true;                                   // short-circuit evaluation
            return body_has_internal_branches(node->binary.left) ||
                   body_has_internal_branches(node->binary.right);
        case AST_EXPR_STMT:
            return body_has_internal_branches(node->expr_stmt.expression);
        case AST_VAR_DECL:
        case AST_ASSIGN:
            return body_has_internal_branches(node->var_assign.value) ||
                   body_has_internal_branches(node->var_assign.access_path);
        case AST_RETURN_STMT:
            return body_has_internal_branches(node->return_stmt.value);
        case AST_UNARY:
            return body_has_internal_branches(node->unary.operand);
        case AST_INDEX_ACCESS:
            return body_has_internal_branches(node->access.object) ||
                   body_has_internal_branches(node->access.member);
        case AST_STRING_INTERP:
            for (int i = 0; i < node->string_interp.parts->count; i++)
                if (body_has_internal_branches(node->string_interp.parts->nodes[i])) return true;
            return false;
        case AST_CALL:
            for (int i = 0; i < node->call.arguments->count; i++)
                if (body_has_internal_branches(node->call.arguments->nodes[i])) return true;
            return body_has_internal_branches(node->call.callee);
        case AST_BLOCK:
        case AST_PROGRAM:
            for (int i = 0; i < node->block.statements->count; i++)
                if (body_has_internal_branches(node->block.statements->nodes[i])) return true;
            return false;
        case AST_CASE:
            return body_has_internal_branches(node->case_stmt.body);
        case AST_FOR_STMT:                                      // nested loops own their shape
            return false;
        default:
            return false;
    }
}

// names every local the condition may read (idents only, conservative for calls)
static void cond_collect_reads(ASTNode* cond, const char** names, int* count, int cap);

// helper for cond_collect_reads: appends a name unless already present
static void cond_add_read(const char* name, const char** names, int* count, int cap) {
    if (!name || *count >= cap) return;                         // null or full
    for (int i = 0; i < *count; i++)
        if (strcmp(names[i], name) == 0) return;               // dedupe
    names[(*count)++] = name;
}

// collects identifier names read by the condition (cap-limited, conservative)
static void cond_collect_reads(ASTNode* cond, const char** names, int* count, int cap) {
    if (!cond) return;
    switch (cond->type) {
        case AST_IDENTIFIER:
            cond_add_read(cond->identifier.name, names, count, cap);
            return;
        case AST_BINARY:
            cond_collect_reads(cond->binary.left, names, count, cap);
            cond_collect_reads(cond->binary.right, names, count, cap);
            return;
        case AST_UNARY:
            cond_collect_reads(cond->unary.operand, names, count, cap);
            return;
        case AST_TERNARY:
            cond_collect_reads(cond->ternary.condition, names, count, cap);
            cond_collect_reads(cond->ternary.true_expr, names, count, cap);
            cond_collect_reads(cond->ternary.false_expr, names, count, cap);
            return;
        case AST_INDEX_ACCESS:
            cond_collect_reads(cond->access.object, names, count, cap);
            cond_collect_reads(cond->access.member, names, count, cap);
            return;
        case AST_STRING_INTERP:
            for (int i = 0; i < cond->string_interp.parts->count; i++)
                cond_collect_reads(cond->string_interp.parts->nodes[i], names, count, cap);
            return;
        case AST_CALL:
            cond_collect_reads(cond->call.callee, names, count, cap);
            for (int i = 0; i < cond->call.arguments->count; i++)
                cond_collect_reads(cond->call.arguments->nodes[i], names, count, cap);
            return;
        default:
            return;                                             // literals, awaits: nothing
    }
}

// true when the loop condition reads any name the body assigns
static bool cond_reads_body_assigned(CodeGenerator* cg, ASTNode* cond, ASTNode* body) {
    (void)cg;                                                   // parity with sibling passes
    const char* names[16];
    int count = 0;
    cond_collect_reads(cond, names, &count, 16);
    if (count == 0) return false;                               // reads nothing local
    for (int i = 0; i < count; i++)
        if (body_assigns_name(body, names[i])) return true;    // body mutates a read
    return false;
}

// returns the trip count when the loop bound is a small foldable constant
// range, or -1 when the loop cannot be unrolled
static int unrollable_trip_count(CodeGenerator* cg, ASTNode* node,
                                  double* out_start, double* out_step) {
    if (!node->for_stmt.var_name) return -1;                 // table iteration
    if (!node->for_stmt.end) return -1;                      // table iteration
    if (node->for_stmt.condition) return -1;                 // condition loop

    double sv, ev, stv = 1.0;
    if (!try_fold_number(cg, node->for_stmt.start, &sv)) return -1;
    if (!try_fold_number(cg, node->for_stmt.end,   &ev)) return -1;
    if (node->for_stmt.step &&
        !try_fold_number(cg, node->for_stmt.step, &stv)) return -1;
    if (stv == 0.0) return -1;                               // already handled by for_is_zero_trip
    if (sv != (double)(long long)sv) return -1;              // integer bounds only
    if (ev != (double)(long long)ev) return -1;
    if (stv != (double)(long long)stv) return -1;

    int count = 0;
    double v = sv;
    if (stv > 0) {
        while (v <= ev) {
            count++;
            if (count > 8) return -1;                        // too many trips
            v += stv;
        }
    } else {
        while (v >= ev) {
            count++;
            if (count > 8) return -1;
            v += stv;
        }
    }
    if (count == 0) return -1;                               // empty loop
    *out_start = sv;
    *out_step  = stv;
    return count;
}

// emits the loop body once per iteration with the loop var pinned to a constant
static void emit_unrolled_for(CodeGenerator* cg, ASTNode* node,
                              double start_v, double step_v, int count) {
    const char* var = node->for_stmt.var_name;
    int saved_locals_count = cg->locals.count;
    int saved_next_register = cg->next_register;
    cg->for_scope_depth++;
    cg->unroll_depth++;

    int var_reg = add_local(cg, var);
    int slot = find_local_slot(cg, var);
    cg->locals.is_number[slot] = true;

    bool uses_var = stmt_references_local(node->for_stmt.body, var);  // skip loads when var is never referenced

    for (int it = 0; it < count; it++) {
        double v = start_v + it * step_v;
        if (uses_var) {
            if (v == (double)(int)v && v >= 0 && v <= 65535) {   // fits in immediate
                emit(cg, INST(OP_LOAD_NUM_IMM, var_reg, (int)v, 0), node->line);
            } else {                                             // full double
                int ci = bytecode_add_number_constant(cg->chunk, v);
                emit(cg, INST(OP_LOAD_NUM, var_reg, ci, 0), node->line);
            }
        }
        cg->locals.is_integer[slot]  = true;
        cg->locals.const_known[slot] = true;                     // fold all reads of `var`
        cg->locals.const_value[slot] = v;

        codegen_block(cg, node->for_stmt.body);                  // emit one iteration
    }

    cg->unroll_depth--;
    cg->for_scope_depth--;

    for (int i = saved_locals_count; i < cg->locals.count; i++) {
        free(cg->locals.names[i]);
    }
    cg->locals.count = saved_locals_count;
    cg->next_register = saved_next_register;
}

// collects unique `loop_var OP c` candidates; deduped by (op, value)
static void collect_iv_candidates(CodeGenerator* cg, ASTNode* node, const char* loop_var,
                                   Opcode* ops, double* vals, int* count, int max) {
    if (!node || *count >= max) return;
    if (node->type == AST_BINARY) {
        SinterTokenType bop = node->binary.op;
        Opcode red = (bop == TOKEN_STAR) ? OP_MUL :
                     (bop == TOKEN_PLUS) ? OP_ADD : OP_MOVE;
        if (red != OP_MOVE) {
            ASTNode* cn = NULL;
            if (node->binary.left->type == AST_IDENTIFIER &&
                strcmp(node->binary.left->identifier.name, loop_var) == 0) {
                cn = node->binary.right;
            } else if (node->binary.right->type == AST_IDENTIFIER &&
                       strcmp(node->binary.right->identifier.name, loop_var) == 0) {
                cn = node->binary.left;
            }
            if (cn) {
                double cv;
                if (try_fold_number(cg, cn, &cv)) {
                    bool dup = false;
                    for (int k = 0; k < *count; k++) {
                        if (ops[k] == red && vals[k] == cv) { dup = true; break; }
                    }
                    if (!dup) {
                        ops[*count] = red;
                        vals[*count] = cv;
                        (*count)++;
                    }
                }
            }
        }
        collect_iv_candidates(cg, node->binary.left,  loop_var, ops, vals, count, max);
        collect_iv_candidates(cg, node->binary.right, loop_var, ops, vals, count, max);
        return;
    }
    switch (node->type) {
        case AST_UNARY:
            collect_iv_candidates(cg, node->unary.operand, loop_var, ops, vals, count, max);
            break;
        case AST_CALL:
            for (int i = 0; i < node->call.arguments->count; i++)
                collect_iv_candidates(cg, node->call.arguments->nodes[i], loop_var, ops, vals, count, max);
            break;
        case AST_INDEX_ACCESS:
            collect_iv_candidates(cg, node->access.object, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->access.member, loop_var, ops, vals, count, max);
            break;
        case AST_TERNARY:
            collect_iv_candidates(cg, node->ternary.condition, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->ternary.true_expr, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->ternary.false_expr, loop_var, ops, vals, count, max);
            break;
        case AST_STRING_INTERP:
            for (int i = 0; i < node->string_interp.parts->count; i++)
                collect_iv_candidates(cg, node->string_interp.parts->nodes[i], loop_var, ops, vals, count, max);
            break;
        case AST_TABLE_LITERAL:
            for (int i = 0; i < node->table_literal.items->count; i++)
                collect_iv_candidates(cg, node->table_literal.items->nodes[i], loop_var, ops, vals, count, max);
            for (int i = 0; i < node->table_literal.key_values->count; i++) {
                ASTNode* kv = node->table_literal.key_values->nodes[i];
                collect_iv_candidates(cg, kv->binary.left,  loop_var, ops, vals, count, max);
                collect_iv_candidates(cg, kv->binary.right, loop_var, ops, vals, count, max);
            }
            break;
        case AST_ASSIGN:
        case AST_VAR_DECL:
            collect_iv_candidates(cg, node->var_assign.value, loop_var, ops, vals, count, max);
            break;
        case AST_EXPR_STMT:
            collect_iv_candidates(cg, node->expr_stmt.expression, loop_var, ops, vals, count, max);
            break;
        case AST_RETURN_STMT:
            collect_iv_candidates(cg, node->return_stmt.value, loop_var, ops, vals, count, max);
            break;
        case AST_BLOCK:
        case AST_PROGRAM:
            for (int i = 0; i < node->block.statements->count; i++)
                collect_iv_candidates(cg, node->block.statements->nodes[i], loop_var, ops, vals, count, max);
            break;
        case AST_IF_STMT:
            collect_iv_candidates(cg, node->if_stmt.condition, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->if_stmt.then_branch, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->if_stmt.elif_chain, loop_var, ops, vals, count, max);
            collect_iv_candidates(cg, node->if_stmt.else_branch, loop_var, ops, vals, count, max);
            break;
        case AST_FOR_STMT:
            break;                                              // nested loop has own induction var context
        case AST_MATCH_STMT:
            collect_iv_candidates(cg, node->match_stmt.subject, loop_var, ops, vals, count, max);
            if (node->match_stmt.cases) {
                for (int i = 0; i < node->match_stmt.cases->count; i++)
                    collect_iv_candidates(cg, node->match_stmt.cases->nodes[i], loop_var, ops, vals, count, max);
            }
            collect_iv_candidates(cg, node->match_stmt.default_case, loop_var, ops, vals, count, max);
            break;
        case AST_CASE:
            collect_iv_candidates(cg, node->case_stmt.body, loop_var, ops, vals, count, max);
            break;
        default:
            break;
    }
}

// extracts a dotted callee name ("string.length") from an identifier or a chain of AST_INDEX_ACCESS nodes
static const char* call_callee_name(ASTNode* callee, char* buf, size_t buflen) {
    if (callee->type == AST_IDENTIFIER) {                          // bare name
        return callee->identifier.name;
    }
    if (callee->type != AST_INDEX_ACCESS) return NULL;             // not a dotted path
    ASTNode* parts[8];
    int n = 0;
    ASTNode* cur = callee;
    while (cur->type == AST_INDEX_ACCESS) {                        // walk down to the root
        if (n >= 8) return NULL;
        if (cur->access.member->type != AST_IDENTIFIER) return NULL;
        parts[n++] = cur->access.member;
        cur = cur->access.object;
    }
    if (cur->type != AST_IDENTIFIER) return NULL;
    if (n >= 8) return NULL;
    parts[n++] = cur;
    buf[0] = '\0';
    for (int i = n - 1; i >= 0; i--) {                             // join right-to-left
        size_t cur_len = strlen(buf);
        if (i < n - 1) {
            if (cur_len + 1 >= buflen) return NULL;                // no room for '.' + null
            strcat(buf, ".");
        }
        cur_len = strlen(buf);
        size_t add_len = strlen(parts[i]->identifier.name);
        if (cur_len + add_len >= buflen) return NULL;              // no room for name + null
        strcat(buf, parts[i]->identifier.name);
    }
    return buf;
}

// true when `node` is a pure expression tree with no loop_var and no body-assigned names
static bool expr_is_hoistable(ASTNode* node, ASTNode* body, const char* loop_var) {
    if (!node) return false;
    switch (node->type) {
        case AST_LITERAL_NUMBER:
        case AST_LITERAL_STRING:
        case AST_LITERAL_BOOL:
        case AST_LITERAL_NONE:
            return true;
        case AST_IDENTIFIER: {
            const char* nm = node->identifier.name;
            if (loop_var && strcmp(nm, loop_var) == 0) return false;
            if (body_assigns_name(body, nm)) return false;
            return true;
        }
        case AST_BINARY:
            return expr_is_hoistable(node->binary.left,  body, loop_var) &&
                   expr_is_hoistable(node->binary.right, body, loop_var);
        case AST_UNARY:
            return expr_is_hoistable(node->unary.operand, body, loop_var);
        case AST_INDEX_ACCESS: {
            // t[CONST] is handled by collect_hoistable_table_gets; skip to avoid double hoisting
            if (node->access.object->type == AST_IDENTIFIER &&
                node->access.member->type == AST_LITERAL_NUMBER) {
                double idx = node->access.member->literal_number.number_value;
                if (idx == (int)idx && idx >= 1 && idx <= 65535) return false;
            }
            return expr_is_hoistable(node->access.object, body, loop_var) &&
                   expr_is_hoistable(node->access.member, body, loop_var);
        }
        case AST_CALL: {
            char name_buf[256];
            const char* fname = call_callee_name(node->call.callee,  // resolve callee name
                                                 name_buf, sizeof(name_buf));
            if (!fname) return false;                                // unknown callee shape
            if (!builtin_is_pure(fname)) return false;               // not on the pure whitelist
            for (int i = 0; i < node->call.arguments->count; i++) {  // all args must be pure
                if (!expr_is_hoistable(node->call.arguments->nodes[i], body, loop_var)) return false;
            }
            return true;                                             // pure call, all args invariant
        }
        default:
            return false;                                       // awaits, ternary, tables, interps: skip
    }
}

// collects hoistable pure expressions top-down; deduped by structural equality
static void collect_hoistable_exprs(ASTNode* node, ASTNode* body, const char* loop_var,
                                     ASTNode* cands[], int* count, int max) {
    if (!node || *count >= max) return;

    // comparisons and logical operators are never hoisted as whole atoms
    bool is_condition = false;
    if (node->type == AST_BINARY) {
        SinterTokenType op = node->binary.op;
        is_condition = (op == TOKEN_EQUAL_EQUAL || op == TOKEN_NOT_EQUAL ||
                        op == TOKEN_LESS         || op == TOKEN_GREATER ||
                        op == TOKEN_LESS_EQUAL   || op == TOKEN_GREATER_EQUAL ||
                        op == TOKEN_AND          || op == TOKEN_OR);
    }

    if (!is_condition &&
        (node->type == AST_BINARY || node->type == AST_UNARY ||
         node->type == AST_INDEX_ACCESS || node->type == AST_CALL) &&
        expr_is_hoistable(node, body, loop_var)) {
        bool dup = false;
        for (int i = 0; i < *count; i++) {
            if (expr_struct_eq(cands[i], node)) { dup = true; break; }
        }
        if (!dup) {
            cands[*count] = node;
            (*count)++;
        }
        return;                                                 // don't descend: whole subtree is covered
    }

    switch (node->type) {
        case AST_BINARY:
            collect_hoistable_exprs(node->binary.left,  body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->binary.right, body, loop_var, cands, count, max);
            break;
        case AST_UNARY:
            collect_hoistable_exprs(node->unary.operand, body, loop_var, cands, count, max);
            break;
        case AST_INDEX_ACCESS:
            collect_hoistable_exprs(node->access.object, body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->access.member, body, loop_var, cands, count, max);
            break;
        case AST_CALL:
            for (int i = 0; i < node->call.arguments->count; i++)
                collect_hoistable_exprs(node->call.arguments->nodes[i], body, loop_var, cands, count, max);
            break;
        case AST_ASSIGN:
        case AST_VAR_DECL:
            collect_hoistable_exprs(node->var_assign.value, body, loop_var, cands, count, max);
            break;
        case AST_EXPR_STMT:
            collect_hoistable_exprs(node->expr_stmt.expression, body, loop_var, cands, count, max);
            break;
        case AST_RETURN_STMT:
            collect_hoistable_exprs(node->return_stmt.value, body, loop_var, cands, count, max);
            break;
        case AST_BLOCK:
        case AST_PROGRAM:
            for (int i = 0; i < node->block.statements->count; i++)
                collect_hoistable_exprs(node->block.statements->nodes[i], body, loop_var, cands, count, max);
            break;
        case AST_IF_STMT:
            collect_hoistable_exprs(node->if_stmt.condition,   body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->if_stmt.then_branch, body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->if_stmt.elif_chain,  body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->if_stmt.else_branch, body, loop_var, cands, count, max);
            break;
        case AST_FOR_STMT:
            break;                                              // nested loop: skip
        case AST_MATCH_STMT:
            collect_hoistable_exprs(node->match_stmt.subject, body, loop_var, cands, count, max);
            if (node->match_stmt.cases) {
                for (int i = 0; i < node->match_stmt.cases->count; i++)
                    collect_hoistable_exprs(node->match_stmt.cases->nodes[i], body, loop_var, cands, count, max);
            }
            collect_hoistable_exprs(node->match_stmt.default_case, body, loop_var, cands, count, max);
            break;
        case AST_CASE:
            collect_hoistable_exprs(node->case_stmt.body, body, loop_var, cands, count, max);
            break;
        case AST_STRING_INTERP:
            for (int i = 0; i < node->string_interp.parts->count; i++)
                collect_hoistable_exprs(node->string_interp.parts->nodes[i], body, loop_var, cands, count, max);
            break;
        case AST_TABLE_LITERAL:
            for (int i = 0; i < node->table_literal.items->count; i++)
                collect_hoistable_exprs(node->table_literal.items->nodes[i], body, loop_var, cands, count, max);
            for (int i = 0; i < node->table_literal.key_values->count; i++) {
                ASTNode* kv = node->table_literal.key_values->nodes[i];
                collect_hoistable_exprs(kv->binary.left,  body, loop_var, cands, count, max);
                collect_hoistable_exprs(kv->binary.right, body, loop_var, cands, count, max);
            }
            break;
        case AST_TERNARY:
            collect_hoistable_exprs(node->ternary.condition,  body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->ternary.true_expr,  body, loop_var, cands, count, max);
            collect_hoistable_exprs(node->ternary.false_expr, body, loop_var, cands, count, max);
            break;
        default:
            break;
    }
}

// emits a condition loop rotated into do-while form
static void emit_condition_loop_rotated(CodeGenerator* cg, ASTNode* node) {
    ASTNode* condition = node->for_stmt.condition;
    ASTNode* body      = node->for_stmt.body;

    int saved_locals_count  = cg->locals.count;                 // capture for-scope boundary
    int saved_next_register = cg->next_register;
    cg->for_scope_depth++;                                      // enter for-scope

    LocalNumSnap cond_entry = snap_numbers(cg);                 // snapshot before condition

    int guard_jump = -1;
    bool cv;
    if (!try_fold_bool(cg, condition, &cv)) {                   // unknown at compile time:
        guard_jump = codegen_optimized_condition(cg, condition, node->line);  // fused compare+jump
        if (guard_jump < 0) {                                   // not a comparison: plain eval
            int cond_reg = codegen_expression(cg, condition);
            guard_jump = emit(cg, INST(OP_JUMP_IF_FALSE, 0, cond_reg, 0), node->line);
            free_register(cg, cond_reg);
        }
    } else if (cv) {
        guard_jump = -1;                                        // provably true: guard folded away
    } else {
        free_snap(cond_entry);                                  // provably false: no code at all
        cg->for_scope_depth--;                                  // exit for-scope
        cg->imm_lvn.count = 0;                                  // merge point hygiene
        return;
    }

    int body_start = bytecode_current_offset(cg->chunk);         // rotated body entry
    mark_jump_target(cg, body_start);                            // jump target bookkeeping

    cg->loop_stack.continue_addr = -2;                           // continue: patch to the exit test
    int prev_continue_jump_count = cg->loop_stack.continue_jump_count;
    int prev_floor = cg->register_floor;

    cg->imm_lvn.count = 0;                                       // body: back-edge merge point
    int saved_num_cache = cg->num_cache.count;
    int saved_str_cache = cg->str_cache.count;
    LocalNumSnap loop_entry = snap_numbers(cg);                  // snapshot before body

    codegen_block(cg, body);                                     // emit body once

    cg->for_scope_depth--;                                       // exit for-scope
    for (int i = saved_locals_count; i < cg->locals.count; i++) // drop body locals
        free(cg->locals.names[i]);
    cg->locals.count = saved_locals_count;
    cg->next_register = saved_next_register;

    int exit_test = bytecode_current_offset(cg->chunk);          // continue lands here
    for (int i = prev_continue_jump_count; i < cg->loop_stack.continue_jump_count; i++)
        PATCH_JUMP(cg, cg->loop_stack.continue_jumps[i], exit_test);   // continue -> re-test
    cg->loop_stack.continue_jump_count = prev_continue_jump_count;      // scope pop

    LocalNumSnap loop_exit = snap_numbers(cg);                   // snapshot after body
    int merge_n = loop_entry.count < loop_exit.count ? loop_entry.count : loop_exit.count;
    for (int i = 0; i < merge_n; i++)                            // intersect entry and exit
        cg->locals.is_number[i] = loop_entry.flags[i] && loop_exit.flags[i];
    free_snap(loop_entry);
    free_snap(loop_exit);

    int exit_jump = codegen_optimized_condition(cg, condition, node->line);  // fused exit test
    if (exit_jump < 0) {                                          // not a comparison: plain eval
        int cond_reg = codegen_expression(cg, condition);
        exit_jump = emit(cg, INST(OP_JUMP_IF_FALSE, 0, cond_reg, 0), node->line);
        free_register(cg, cond_reg);
    }

    emit(cg, INST(OP_JUMP, body_start, 0, 0), node->line);      // unconditional back edge

    cg->register_floor = prev_floor;                             // restore floor
    num_cache_truncate(cg, saved_num_cache);                     // loop may not have run
    str_cache_truncate(cg, saved_str_cache);
    free_snap(cond_entry);

    int end_addr = bytecode_current_offset(cg->chunk);           // exit landing
    if (guard_jump >= 0)
        PATCH_JUMP(cg, guard_jump, end_addr);                    // zero-trip guard
    PATCH_JUMP(cg, exit_jump, end_addr);                         // exit test

    for (int i = 0; i < cg->loop_stack.break_count; i++)         // patch breaks
        PATCH_JUMP(cg, cg->loop_stack.break_jumps[i], end_addr);

    cg->imm_lvn.count = 0;                                       // loop exit is a merge point
}

// emits for loops, supporting both range loops and table iteration
void codegen_for_statement(CodeGenerator* cg, ASTNode* node) {
    // zero-trip range loop: body never runs, so drop the whole statement
    if (for_is_zero_trip(cg, node)) return;

    // universal symbolic interpreter for constant range loops
    if (try_emit_symbolic_loop(cg, node)) return;

    // small constant-trip range loop: unroll entirely
    if (cg->unroll_depth == 0 && cg->unswitch_depth == 0) {
        double unroll_start = 0.0, unroll_step = 1.0;
        int trips = unrollable_trip_count(cg, node, &unroll_start, &unroll_step);
        if (trips > 0) {
            int body_size = body_stmt_count(node->for_stmt.body);
            if (body_size > 0 && body_size * trips <= 16 &&
                !body_has_break_or_continue(node->for_stmt.body)) {
                emit_unrolled_for(cg, node, unroll_start, unroll_step, trips);
                return;
            }
        }
    }

    // loop unswitching: hoist an invariant `if` out of the loop body
    if (cg->unswitch_depth == 0 && node->for_stmt.var_name) {
        int if_idx = find_unswitchable_if(node->for_stmt.body, node->for_stmt.var_name);
        if (if_idx >= 0) {
            emit_unswitched_for(cg, node, if_idx);
            return;
        }
    }

    // the body and the (re-evaluated) condition see the loop's per-iteration value
    invalidate_loop_consts(cg, node->for_stmt.body, node->for_stmt.var_name);

    // save outer iv_reduce state (nested loops may shadow the loop var)
    const char* prev_iv_var = cg->iv_reduce.loop_var;
    int prev_iv_count = cg->iv_reduce.count;
    struct { Opcode op; double value; int reg; } prev_iv_entries[8];
    memcpy(prev_iv_entries, cg->iv_reduce.entries, sizeof(prev_iv_entries));
    cg->iv_reduce.loop_var = NULL;
    cg->iv_reduce.count = 0;

    int prev_break_count = cg->loop_stack.break_count;
    int prev_continue_addr = cg->loop_stack.continue_addr;                         // save continue addr
    bool prev_is_fast = cg->loop_stack.is_fast;                                    // save fast flag
    bool prev_is_table_iter = cg->loop_stack.is_table_iter;                        // save table-iter flag
    cg->loop_depth++;                                                              // disable copy propagation inside loops

    cg->loop_stack.is_fast = (node->for_stmt.var_name != NULL);                    // set fast flag
    cg->loop_stack.is_table_iter = false;                                          // default: not a table loop

    if (node->for_stmt.var_name) {                                                 // named variable loop
        if (node->for_stmt.end == NULL && !node->for_stmt.condition) {             // table iteration
            int saved_locals_count = cg->locals.count;                              // capture for-scope boundary
            int saved_next_register = cg->next_register;
            int prev_loop_floor = cg->register_floor;                              // save outer floor
            cg->for_scope_depth++;                                                  // enter for-scope

            LocalNumSnap table_entry = snap_numbers(cg);                           // snapshot before body
            int table_reg = codegen_expression(cg, node->for_stmt.start);          // evaluate table
            int var_reg = add_local(cg, node->for_stmt.var_name);                  // add loop variable
            int key_reg = -1;                                                       // "for k, v in table": key register
            if (node->for_stmt.key_name) {
                key_reg = add_local(cg, node->for_stmt.key_name);                   // add key variable
            }

            emit(cg, INST(OP_TABLE_ITER_INIT, table_reg, 0, 0), node->line);       // init iterator

            // pin table_reg across the body
            int pin_floor = table_reg + 1;
            if (pin_floor < var_reg + 1) pin_floor = var_reg + 1;
            if (key_reg >= 0 && pin_floor < key_reg + 1) pin_floor = key_reg + 1;  // key must survive too
            if (pin_floor < prev_loop_floor) pin_floor = prev_loop_floor;
            cg->register_floor = pin_floor;

            int loop_start = bytecode_current_offset(cg->chunk);                   // loop start
            cg->loop_stack.continue_addr = loop_start;                             // set continue

            int iter_next_instr = bytecode_current_offset(cg->chunk);              // iter instruction
            if (key_reg >= 0) {                                                     // key-value iteration
                emit(cg, INST(OP_TABLE_ITER_NEXT_KV, key_reg, var_reg, 0), node->line);  // get next key+value
            } else {                                                               // value-only iteration
                emit(cg, INST(OP_TABLE_ITER_NEXT, var_reg, 0, 0), node->line);     // get next item
            }

            int saved_num_cache = cg->num_cache.count;                             // snapshot caches at loop entry
            int saved_str_cache = cg->str_cache.count;

            cg->imm_lvn.count = 0;                                                 // body: back-edge merge point
            codegen_block(cg, node->for_stmt.body);                                // emit body
            cg->register_floor = prev_loop_floor;                                  // restore outer floor
            restore_numbers(cg, table_entry);                                      // body may reassign: reset flags

            num_cache_truncate(cg, saved_num_cache);                               // loop may not have run: discard body-added entries
            str_cache_truncate(cg, saved_str_cache);

            emit(cg, INST(OP_JUMP, loop_start, 0, 0), node->line);                 // jump back

            int exit_addr = bytecode_current_offset(cg->chunk);                    // exit address
            cg->chunk->code[iter_next_instr].operands[2] = exit_addr;              // patch exit (both variants)
            mark_jump_target(cg, exit_addr);                                       // record in bitset

            cg->for_scope_depth--;                                                  // exit for-scope
            for (int i = saved_locals_count; i < cg->locals.count; i++) {           // drop loop var + body locals
                free(cg->locals.names[i]);
            }
            cg->locals.count = saved_locals_count;
            cg->next_register = saved_next_register;

            free_snap(table_entry);                                                // release snapshot

            for (int i = prev_break_count; i < cg->loop_stack.break_count; i++) {  // patch breaks
                PATCH_JUMP(cg, cg->loop_stack.break_jumps[i], exit_addr);
            }
        } else {                                                                    // numeric range loop
            int saved_locals_count = cg->locals.count;                              // capture for-scope boundary
            int saved_next_register = cg->next_register;
            cg->for_scope_depth++;                                                  // enter for-scope

            int var_reg = add_local(cg, node->for_stmt.var_name);                   // allocate loop variable first
            codegen_expression_into(cg, node->for_stmt.start, var_reg);             // write start directly into var_reg
            int end_reg = alloc_register(cg);                                       // fresh register for the loop bound
            codegen_expression_into(cg, node->for_stmt.end, end_reg);               // spill: bound fixed at loop entry
            int step_reg;                                                           // step register
            if (node->for_stmt.step) {                                              // custom step
                step_reg = alloc_register(cg);                                      // fresh register for the step
                codegen_expression_into(cg, node->for_stmt.step, step_reg);         // spill: step fixed at loop entry
            } else {                                                                // default step = 1
                step_reg = alloc_register(cg);                                      // allocate register
                emit(cg, INST(OP_LOAD_NUM_IMM, step_reg, 1, 0), node->line);        // load 1 immediate
            }

            // save current hoist scope and install a fresh one for this loop
            bool prev_hoist_active = cg->hoist.active;
            double* prev_hoist_values = cg->hoist.values;
            int* prev_hoist_regs = cg->hoist.regs;
            int prev_hoist_count = cg->hoist.count;
            int prev_hoist_capacity = cg->hoist.capacity;
            const char** prev_get_names    = cg->hoist.get_names;
            double*      prev_get_indices  = cg->hoist.get_indices;
            int*         prev_get_regs     = cg->hoist.get_regs;
            int          prev_get_count    = cg->hoist.get_count;
            int          prev_get_capacity = cg->hoist.get_capacity;
            ASTNode* prev_hoist_exprs[8];
            int      prev_hoist_expr_regs[8];
            int      prev_hoist_expr_count = cg->hoist.expr_count;
            memcpy(prev_hoist_exprs,     cg->hoist.exprs,     sizeof(prev_hoist_exprs));
            memcpy(prev_hoist_expr_regs, cg->hoist.expr_regs, sizeof(prev_hoist_expr_regs));

            cg->hoist.active = false;                                               // fresh scope
            cg->hoist.values = NULL;
            cg->hoist.regs = NULL;
            cg->hoist.count = 0;
            cg->hoist.capacity = 0;
            cg->hoist.get_names    = NULL;
            cg->hoist.get_indices  = NULL;
            cg->hoist.get_regs     = NULL;
            cg->hoist.get_count    = 0;
            cg->hoist.get_capacity = 0;
            cg->hoist.expr_count   = 0;

            // iv strength reduction: analyze body FIRST so constants consumed by
            // IV accumulators aren't re-hoisted as dead registers below
            int iv_count = 0;
            double iv_step = 1.0;
            Opcode iv_ops[8];
            double iv_vals[8];
            if (!body_assigns_name(node->for_stmt.body, node->for_stmt.var_name) &&
                !body_has_continue(node->for_stmt.body)) {
                bool step_const = true;
                if (node->for_stmt.step) {
                    if (!try_fold_number(cg, node->for_stmt.step, &iv_step)) step_const = false;
                }
                if (step_const) {
                    collect_iv_candidates(cg, node->for_stmt.body, node->for_stmt.var_name,
                                          iv_ops, iv_vals, &iv_count, 8);
                }
            }

            collect_hoistable_numbers(cg, node->for_stmt.body);                     // scan body for constants

            // drop hoist entries whose value went into an IV accumulator
            if (iv_count > 0 && cg->hoist.count > 0) {
                int w = 0;
                for (int r = 0; r < cg->hoist.count; r++) {
                    bool consumed = false;
                    for (int k = 0; k < iv_count; k++) {
                        if (cg->hoist.values[r] == iv_vals[k]) { consumed = true; break; }
                    }
                    if (!consumed) {
                        if (w != r) cg->hoist.values[w] = cg->hoist.values[r];
                        w++;
                    }
                }
                cg->hoist.count = w;
            }

            for (int i = 0; i < cg->hoist.count; i++) {                             // allocate a register per constant
                int reg = alloc_register(cg);
                cg->hoist.regs[i] = reg;
                double v = cg->hoist.values[i];
                if (v == (int)v && v >= 0 && v <= 65535) {                          // fits in immediate
                    emit(cg, INST(OP_LOAD_NUM_IMM, reg, (int)v, 0), node->line);    // load immediate once
                } else {                                                            // full double
                    int ci = bytecode_add_number_constant(cg->chunk, v);            // add to constant pool
                    emit(cg, INST(OP_LOAD_NUM, reg, ci, 0), node->line);            // load once
                }
            }
            if (cg->hoist.count > 0) cg->hoist.active = true;                       // enable reuse in the body

            // licm: hoist loop-invariant t[CONST] reads and global loads
            collect_hoistable_table_gets(cg, node->for_stmt.body);
            for (int i = 0; i < cg->hoist.get_count; i++) {
                int dst = alloc_register(cg);
                if (cg->hoist.get_indices[i] < 0) {
                    const char* gname = cg->hoist.get_names[i];
                    int gidx = bytecode_get_global(cg->chunk, gname);
                    if (gidx < 0) gidx = bytecode_add_global(cg->chunk, gname);
                    emit(cg, INST(OP_LOAD_GLOBAL, dst, gidx, 0), node->line);
                } else {
                    int tslot = find_local_slot(cg, cg->hoist.get_names[i]);
                    int t_reg = cg->locals.registers[tslot];
                    int idx   = (int)cg->hoist.get_indices[i];
                    emit(cg, INST(OP_TABLE_GET_INT, dst, t_reg, idx), node->line);
                }
                cg->hoist.get_regs[i] = dst;
            }
            if (cg->hoist.get_count > 0) cg->hoist.active = true;

            // extended licm: hoist arbitrary pure loop-invariant expressions
            ASTNode* expr_cands[8];
            int expr_count = 0;
            collect_hoistable_exprs(node->for_stmt.body, node->for_stmt.body,
                                     node->for_stmt.var_name, expr_cands, &expr_count, 8);
            if (expr_count > 0) {
                cg->hoist.active = true;                                            // enable substitution
                for (int i = 0; i < expr_count; i++) {
                    int reg = alloc_register(cg);
                    cg->hoist.exprs[i] = expr_cands[i];
                    codegen_expression_into(cg, expr_cands[i], reg);                // emits into reg
                    cg->hoist.expr_regs[i] = reg;
                    cg->hoist.expr_count = i + 1;                                   // now visible for later exprs
                }
            }

            // emit IV accumulator initializers (analysis done above)
            for (int i = 0; i < iv_count; i++) {
                int acc = alloc_register(cg);
                Opcode red = iv_ops[i];
                double c = iv_vals[i];
                if (c == (int)c && c >= 0 && c <= 65535) {                          // fits in immediate
                    Opcode iop = (red == OP_MUL) ? OP_MUL_IMM : OP_ADD_IMM;
                    emit(cg, INST(iop, acc, var_reg, (int)c), node->line);
                } else {                                                            // full double constant
                    int cidx = bytecode_add_number_constant(cg->chunk, c);
                    int creg = alloc_register(cg);
                    emit(cg, INST(OP_LOAD_NUM, creg, cidx, 0), node->line);
                    emit(cg, INST(red, acc, var_reg, creg), node->line);
                    free_register(cg, creg);
                }
                cg->iv_reduce.entries[i].op    = red;
                cg->iv_reduce.entries[i].value = c;
                cg->iv_reduce.entries[i].reg   = acc;
            }
            if (iv_count > 0) {
                cg->iv_reduce.loop_var = node->for_stmt.var_name;
                cg->iv_reduce.count    = iv_count;
            }

            emit(cg, INST(OP_FOR_INIT, var_reg, end_reg, step_reg), node->line);    // init for (no MOVE needed)

            int loop_var_slot = find_local_slot(cg, node->for_stmt.var_name);       // slot of loop variable
            if (loop_var_slot >= 0) {
                cg->locals.is_number[loop_var_slot] = true;                        // FOR_NEXT keeps it numeric
                bool int_start = node->for_stmt.start                              // start whole-number?
                                 ? is_integer_expression(cg, node->for_stmt.start) // uses tracked flags
                                 : false;
                bool int_step = node->for_stmt.step                                // custom step?
                                ? is_integer_expression(cg, node->for_stmt.step)   // same predicate
                                : true;                                            // default step 1 is whole
                if (int_start && int_step) {
                    cg->locals.is_integer[loop_var_slot] = true;                   // whole-number loop var
                }
            }
            int saved_num_cache = cg->num_cache.count;                              // snapshot caches at loop entry
            int saved_str_cache = cg->str_cache.count;

            LocalNumSnap loop_entry = snap_numbers(cg);                             // snapshot before body

            int loop_start = bytecode_current_offset(cg->chunk);                    // loop start
            cg->loop_stack.continue_addr = loop_start;                              // continue re-enters the test

            int for_next_instr = bytecode_current_offset(cg->chunk);                // first test pc
            emit(cg, INST(OP_FOR_NEXT, var_reg, 0, 0), node->line);                 // first test; fail -> exit

            int body_start = bytecode_current_offset(cg->chunk);                    // body start pc

            cg->imm_lvn.count = 0;                                                  // body: back-edge merge point

            int prev_loop_floor = cg->register_floor;                               // save floor
            if (cg->hoist.count > 0 || cg->hoist.get_count > 0 ||
                cg->hoist.expr_count > 0 || iv_count > 0) {                         // pin hoisted + iv regs
                int highest = 0;                                                    // highest hoisted reg
                for (int i = 0; i < cg->hoist.count; i++) {
                    if (cg->hoist.regs[i] > highest) highest = cg->hoist.regs[i];
                }
                for (int i = 0; i < cg->hoist.get_count; i++) {
                    if (cg->hoist.get_regs[i] > highest) highest = cg->hoist.get_regs[i];
                }
                for (int i = 0; i < cg->hoist.expr_count; i++) {
                    if (cg->hoist.expr_regs[i] > highest) highest = cg->hoist.expr_regs[i];
                }
                for (int i = 0; i < iv_count; i++) {
                    if (cg->iv_reduce.entries[i].reg > highest) highest = cg->iv_reduce.entries[i].reg;
                }
                cg->register_floor = highest + 1;                                   // body temps start above
            }

            codegen_block(cg, node->for_stmt.body);                                 // emit body
            cg->register_floor = prev_loop_floor;                                   // restore floor after body

            if (iv_count > 0) {                                                     // iv strength reduction: advance accumulators
                for (int i = 0; i < iv_count; i++) {
                    Opcode red = cg->iv_reduce.entries[i].op;
                    double c   = cg->iv_reduce.entries[i].value;
                    int acc    = cg->iv_reduce.entries[i].reg;
                    double inc = (red == OP_MUL) ? c * iv_step : iv_step;
                    if (inc == (int)inc && inc >= 0 && inc <= 65535) {              // fits in immediate
                        emit(cg, INST(OP_ADD_IMM, acc, acc, (int)inc), node->line);
                    } else {                                                        // full double constant
                        int cidx = bytecode_add_number_constant(cg->chunk, inc);
                        int creg = alloc_register(cg);
                        emit(cg, INST(OP_LOAD_NUM, creg, cidx, 0), node->line);
                        emit(cg, INST(OP_ADD, acc, acc, creg), node->line);
                        free_register(cg, creg);
                    }
                }
                cg->iv_reduce.loop_var = NULL;                                      // deactivate before register reset
                cg->iv_reduce.count    = 0;
            }

            cg->for_scope_depth--;                                                  // exit for-scope
            for (int i = saved_locals_count; i < cg->locals.count; i++) {           // drop loop var + body locals
                free(cg->locals.names[i]);
            }
            cg->locals.count = saved_locals_count;
            cg->next_register = saved_next_register;                                // reclaim var/end/step/hoisted at once

            LocalNumSnap loop_exit = snap_numbers(cg);                              // snapshot after body

            int merge_n = loop_entry.count < loop_exit.count ? loop_entry.count : loop_exit.count;
            for (int i = 0; i < merge_n; i++) {                                     // intersect entry and exit
                cg->locals.is_number[i] = loop_entry.flags[i] && loop_exit.flags[i];
            }
            free_snap(loop_entry);                                                  // release snapshots
            free_snap(loop_exit);

            // loop-inverted back edge: jumps to body_start on success, falls through on exit
            emit(cg, INST(OP_FOR_NEXT_LOOP, var_reg, body_start, 0), node->line);   // back-edge

            num_cache_truncate(cg, saved_num_cache);                                // loop may not have run: discard body-added entries
            str_cache_truncate(cg, saved_str_cache);

            int exit_addr = bytecode_current_offset(cg->chunk);                     // exit address
            cg->chunk->code[for_next_instr].operands[1] = exit_addr;                // patch first test's exit
            mark_jump_target(cg, exit_addr);                                        // record in bitset

            free(cg->hoist.values);                                                 // release hoist arrays
            free(cg->hoist.regs);
            free(cg->hoist.get_names);
            free(cg->hoist.get_indices);
            free(cg->hoist.get_regs);

            cg->hoist.active = prev_hoist_active;                                   // restore previous scope
            cg->hoist.values = prev_hoist_values;
            cg->hoist.regs = prev_hoist_regs;
            cg->hoist.count = prev_hoist_count;
            cg->hoist.capacity = prev_hoist_capacity;
            cg->hoist.get_names    = prev_get_names;
            cg->hoist.get_indices  = prev_get_indices;
            cg->hoist.get_regs     = prev_get_regs;
            cg->hoist.get_count    = prev_get_count;
            cg->hoist.get_capacity = prev_get_capacity;
            memcpy(cg->hoist.exprs,     prev_hoist_exprs,     sizeof(prev_hoist_exprs));
            memcpy(cg->hoist.expr_regs, prev_hoist_expr_regs, sizeof(prev_hoist_expr_regs));
            cg->hoist.expr_count   = prev_hoist_expr_count;
        }

        int exit_addr = bytecode_current_offset(cg->chunk);                         // exit address
        for (int i = prev_break_count; i < cg->loop_stack.break_count; i++) {       // patch all breaks
            PATCH_JUMP(cg, cg->loop_stack.break_jumps[i], exit_addr);
        }
    } else if (node->for_stmt.var_expr) {                                           // expression loop variable (e.g., table["key"])
        int saved_locals_count = cg->locals.count;                                  // capture for-scope boundary
        int saved_next_register = cg->next_register;
        cg->for_scope_depth++;                                                      // enter for-scope

        // evaluate start value and store into var_expr target
        int start_val_reg = codegen_expression(cg, node->for_stmt.start);
        ASTNode* expr = node->for_stmt.var_expr;
        if (expr->type == AST_INDEX_ACCESS) {
            int obj_reg = codegen_expression(cg, expr->access.object);
            int key_reg = codegen_expression(cg, expr->access.member);
            emit(cg, INST(OP_TABLE_SET, obj_reg, key_reg, start_val_reg), node->line);
            free_register(cg, key_reg);
            free_register(cg, obj_reg);
        }
        free_register(cg, start_val_reg);

        // fold the step when possible: negative steps iterate while cur >= end
        double step_const;
        bool step_is_const = node->for_stmt.step &&
                             try_fold_number(cg, node->for_stmt.step, &step_const);
        if (step_is_const && step_const == 0.0) return;          // zero step: loop never runs

        // set up end value register
        int end_reg = alloc_register(cg);
        codegen_expression_into(cg, node->for_stmt.end, end_reg);
        
        // set up step value register
        int step_reg = alloc_register(cg);
        if (node->for_stmt.step) {
            codegen_expression_into(cg, node->for_stmt.step, step_reg);
        } else {
            emit(cg, INST(OP_LOAD_NUM_IMM, step_reg, 1, 0), node->line);
        }

        // end_reg/step_reg are re-read every iteration
        int prev_var_expr_floor = cg->register_floor;
        if (step_reg + 1 > cg->register_floor) cg->register_floor = step_reg + 1;

        // loop start label
        int loop_start = bytecode_current_offset(cg->chunk);
        cg->loop_stack.continue_addr = -2;                       // continue must reach the increment
        int prev_continue_jump_count = cg->loop_stack.continue_jump_count;
        
        // load current counter value: temp_cur = var_expr
        int cur_val_reg = alloc_register(cg);
        if (expr->type == AST_INDEX_ACCESS) {
            int obj_reg = codegen_expression(cg, expr->access.object);
            int key_reg = codegen_expression(cg, expr->access.member);
            emit(cg, INST(OP_TABLE_GET, cur_val_reg, obj_reg, key_reg), node->line);
            free_register(cg, key_reg);
            free_register(cg, obj_reg);
        }
        
        // compare: forward loops continue while cur <= end, backward while cur >= end
        int cmp_reg = alloc_register(cg);
        Opcode cmp_op = (step_is_const && step_const < 0.0) ? OP_CMP_GTE : OP_CMP_LTE;
        emit(cg, INST(cmp_op, cmp_reg, cur_val_reg, end_reg), node->line);
        int jump_to_exit = emit(cg, INST(OP_JUMP_IF_FALSE, 0, cmp_reg, 0), node->line);
        free_register(cg, cmp_reg);
        free_register(cg, cur_val_reg);
        
        // body
        codegen_block(cg, node->for_stmt.body);

        // increment: var_expr = var_expr + step (continue targets this)
        int inc_addr = bytecode_current_offset(cg->chunk);
        for (int i = prev_continue_jump_count; i < cg->loop_stack.continue_jump_count; i++) {
            PATCH_JUMP(cg, cg->loop_stack.continue_jumps[i], inc_addr);           // continue -> increment
        }
        cg->loop_stack.continue_jump_count = prev_continue_jump_count;           // scope pop
        int inc_cur_reg = alloc_register(cg);
        if (expr->type == AST_INDEX_ACCESS) {
            int obj_reg = codegen_expression(cg, expr->access.object);
            int key_reg = codegen_expression(cg, expr->access.member);
            emit(cg, INST(OP_TABLE_GET, inc_cur_reg, obj_reg, key_reg), node->line);
            free_register(cg, key_reg);
            free_register(cg, obj_reg);
        }
        
        int new_val_reg = alloc_register(cg);
        emit(cg, INST(OP_ADD, new_val_reg, inc_cur_reg, step_reg), node->line);
        free_register(cg, inc_cur_reg);
        
        // store back
        if (expr->type == AST_INDEX_ACCESS) {
            int obj_reg = codegen_expression(cg, expr->access.object);
            int key_reg = codegen_expression(cg, expr->access.member);
            emit(cg, INST(OP_TABLE_SET, obj_reg, key_reg, new_val_reg), node->line);
            free_register(cg, key_reg);
            free_register(cg, obj_reg);
        }
        free_register(cg, new_val_reg);
        
        // jump back to start
        emit(cg, INST(OP_JUMP, loop_start, 0, 0), node->line);
        
        // patch exit jump
        int exit_addr = bytecode_current_offset(cg->chunk);
        PATCH_JUMP(cg, jump_to_exit, exit_addr);
        
        // cleanup
        free_register(cg, step_reg);
        free_register(cg, end_reg);
        cg->register_floor = prev_var_expr_floor;                                       // restore pinned floor

        cg->for_scope_depth--;
        for (int i = saved_locals_count; i < cg->locals.count; i++) {
            free(cg->locals.names[i]);
        }
        cg->locals.count = saved_locals_count;
        cg->next_register = saved_next_register;
        
        int final_exit_addr = bytecode_current_offset(cg->chunk);
        for (int i = prev_break_count; i < cg->loop_stack.break_count; i++) {
            PATCH_JUMP(cg, cg->loop_stack.break_jumps[i], final_exit_addr);
        }
    } else {                                                                        // no variable, condition loop
        // constant false condition: the body never runs, drop the whole loop
        if (node->for_stmt.condition) {
            bool cv;
            if (try_fold_bool(cg, node->for_stmt.condition, &cv) && !cv) return;
        }

        // do-while rotation
        if (cg->rotate_depth == 0 &&
            node->for_stmt.condition && node->for_stmt.body &&
            body_has_internal_branches(node->for_stmt.body) &&
            !body_unsafe_for_licm(node->for_stmt.body) &&
            !body_has_break_or_continue(node->for_stmt.body) &&
            cond_reads_body_assigned(cg, node->for_stmt.condition, node->for_stmt.body)) {
            cg->rotate_depth++;                                  // recursion guard
            emit_condition_loop_rotated(cg, node);
            cg->rotate_depth--;                                  // restore

            cg->loop_stack.break_count = prev_break_count;       // restore loop state
            cg->loop_stack.continue_addr = prev_continue_addr;
            cg->loop_stack.is_fast = prev_is_fast;
            cg->loop_stack.is_table_iter = prev_is_table_iter;
            cg->loop_depth--;                                   // re-enable copy propagation
            cg->imm_lvn.count = 0;                              // loop exit is a merge point
            return;
        }

        int saved_locals_count = cg->locals.count;                                  // capture for-scope boundary
        int saved_next_register = cg->next_register;
        cg->for_scope_depth++;                                                      // enter for-scope

            ASTNode* condition = node->for_stmt.condition;                          // condition
        int left_reg = -1;                                                          // left operand reg
        int right_reg = -1;                                                         // right operand reg
        bool optimized = false;                                                     // optimized flag
        bool has_imm = false;                                                       // true when an IMM variant exists
        bool right_hoisted = false;                                                 // hoisted right
        bool imm_jump_ready = false;                                                // right folds to small int
        double imm_val_for_cond = 0;                                                // folded immediate value
        Opcode jump_op = OP_JUMP;                                                   // jump opcode
        Opcode jump_op_imm = OP_JUMP;                                               // jump opcode with immediate
        bool fused_none = false;                                                    // true: condition is `x == none` / `x != none`
        ASTNode* none_value_operand = NULL;                                         // non-none side of the comparison

        LocalNumSnap cond_entry = snap_numbers(cg);                                 // snapshot before condition

        if (condition) {                                                            // has condition
            if (condition->type == AST_BINARY) {                                    // binary condition
                SinterTokenType op = condition->binary.op;                            // operator
                bool both_numbers = is_number_expression(cg, condition->binary.left) &&  // check both operands known numeric
                                    is_number_expression(cg, condition->binary.right);

                if (op == TOKEN_EQUAL_EQUAL || op == TOKEN_NOT_EQUAL) {
                    if (condition->binary.right->type == AST_LITERAL_NONE) {
                        none_value_operand = condition->binary.left;
                    } else if (condition->binary.left->type == AST_LITERAL_NONE) {
                        none_value_operand = condition->binary.right;
                    }
                    if (none_value_operand) {
                        fused_none = true;
                        jump_op = (op == TOKEN_EQUAL_EQUAL)
                                  ? OP_JUMP_IF_NOT_NONE
                                  : OP_JUMP_IF_NONE;
                    }
                }

                if (!fused_none) {                                                  // general comparison path unchanged
                    switch (op) {                                                   // map to jump op
                        case TOKEN_LESS:          jump_op = OP_JUMP_IF_GTE; jump_op_imm = OP_JUMP_IF_GTE_IMM; has_imm = true; optimized = true; break;
                        case TOKEN_LESS_EQUAL:    jump_op = OP_JUMP_IF_GT;  jump_op_imm = OP_JUMP_IF_GT_IMM;  has_imm = true; optimized = true; break;
                        case TOKEN_GREATER:       jump_op = OP_JUMP_IF_LTE; jump_op_imm = OP_JUMP_IF_LTE_IMM; has_imm = true; optimized = true; break;
                        case TOKEN_GREATER_EQUAL: jump_op = OP_JUMP_IF_LT;  jump_op_imm = OP_JUMP_IF_LT_IMM;  has_imm = true; optimized = true; break;
                        case TOKEN_EQUAL_EQUAL:   jump_op = both_numbers ? OP_JUMP_IF_NEQ_NUM : OP_JUMP_IF_NEQ; jump_op_imm = OP_JUMP_IF_NEQ_IMM; has_imm = true; optimized = true; break;
                        case TOKEN_NOT_EQUAL:     jump_op = both_numbers ? OP_JUMP_IF_EQ_NUM : OP_JUMP_IF_EQ;   jump_op_imm = OP_JUMP_IF_EQ_IMM;   has_imm = true; optimized = true; break;
                        default: break;
                    }
                    if (has_imm && try_fold_number(cg, condition->binary.right, &imm_val_for_cond) &&
                        imm_val_for_cond == (int)imm_val_for_cond &&
                        imm_val_for_cond >= 0 && imm_val_for_cond <= 65535) {
                        imm_jump_ready = true;
                    }
                    if (optimized && !imm_jump_ready) {                             // can optimize and not already folded
                        ASTNode* right_node = condition->binary.right;              // right side
                        if (right_node->type == AST_LITERAL_NUMBER ||               // constant right
                            right_node->type == AST_LITERAL_STRING ||
                            right_node->type == AST_LITERAL_BOOL) {
                            right_reg = codegen_expression(cg, right_node);         // evaluate
                            right_hoisted = true;                                   // mark hoisted
                        }
                    }
                }
            }
        }

        cg->imm_lvn.count = 0;                                                      // loop top: back-edge merge point

        int loop_start = bytecode_current_offset(cg->chunk);                        // loop start
        cg->loop_stack.continue_addr = loop_start;                                  // set continue

        int jump_to_end = -1;                                                       // jump to end instr
        if (condition) {                                                            // has condition
            if (fused_none) {                                                       // x == none / x != none
                int reg = codegen_expression(cg, none_value_operand);               // evaluate only the value side
                jump_to_end = emit(cg, INST(jump_op, 0, reg, 0), node->line);       // fused none-test jump
                free_register(cg, reg);                                             // free operand
            } else if (optimized) {                                                 // optimized condition
                left_reg = codegen_expression(cg, condition->binary.left);          // evaluate left
                if (imm_jump_ready) {                                               // right folds to a small int
                    jump_to_end = emit(cg, INST(jump_op_imm, 0, left_reg, (int)imm_val_for_cond), node->line);
                } else {                                                            // register-register compare
                    if (!right_hoisted) {                                           // not hoisted
                        right_reg = codegen_expression(cg, condition->binary.right);  // evaluate right
                    }
                    jump_to_end = emit(cg, INST(jump_op, 0, left_reg, right_reg), node->line);  // emit jump
                    if (!right_hoisted) free_register(cg, right_reg);               // free right
                }
                free_register(cg, left_reg);                                        // free left
            } else {                                                                // normal condition
                int cond_reg = codegen_expression(cg, condition);                   // evaluate condition
                jump_to_end = emit(cg, INST(OP_JUMP_IF_FALSE, 0, cond_reg, 0), node->line);
                free_register(cg, cond_reg);                                        // free condition
            }
        }

        int saved_num_cache = cg->num_cache.count;                                  // snapshot caches at loop entry
        int saved_str_cache = cg->str_cache.count;
        LocalNumSnap loop_entry = snap_numbers(cg);                                 // snapshot before body
        int prev_floor = cg->register_floor;                                        // save floor
        if (right_hoisted) {                                                        // right_reg must survive
            int new_floor = right_reg + 1;                                          // pin it above body temps
            if (new_floor < prev_floor) new_floor = prev_floor;                     // never lower an outer floor
            cg->register_floor = new_floor;
        }
        codegen_block(cg, node->for_stmt.body);                                     // emit body
        LocalNumSnap loop_exit = snap_numbers(cg);                                  // snapshot after body

        cg->for_scope_depth--;                                                      // exit for-scope
        for (int i = saved_locals_count; i < cg->locals.count; i++) {               // drop body locals
            free(cg->locals.names[i]);
        }
        cg->locals.count = saved_locals_count;
        cg->next_register = saved_next_register;

        int merge_n = loop_entry.count < loop_exit.count ? loop_entry.count : loop_exit.count;
        for (int i = 0; i < merge_n; i++) {                                         // intersect entry and exit
            cg->locals.is_number[i] = loop_entry.flags[i] && loop_exit.flags[i];
        }
        free_snap(loop_entry);                                                      // release snapshots
        free_snap(loop_exit);
        free_snap(cond_entry);

        cg->register_floor = prev_floor;                                            // restore floor
        emit(cg, INST(OP_JUMP, loop_start, 0, 0), node->line);                      // jump back

        num_cache_truncate(cg, saved_num_cache);                                    // loop may not have run: discard body-added entries
        str_cache_truncate(cg, saved_str_cache);

        int end_addr = bytecode_current_offset(cg->chunk);                          // end address
        if (jump_to_end >= 0)                                                       // patch jump
            PATCH_JUMP(cg, jump_to_end, end_addr);

        for (int i = 0; i < cg->loop_stack.break_count; i++)                        // patch breaks
            PATCH_JUMP(cg, cg->loop_stack.break_jumps[i], end_addr);
    }

    cg->loop_stack.break_count = prev_break_count;                                  // restore break count
    cg->loop_stack.continue_addr = prev_continue_addr;                              // restore continue
    cg->loop_stack.is_fast = prev_is_fast;                                          // restore fast flag
    cg->loop_stack.is_table_iter = prev_is_table_iter;                              // restore table-iter flag
    cg->loop_depth--;                                                               // re-enable copy propagation

    cg->imm_lvn.count = 0;                                                          // loop exit is a merge point

    cg->iv_reduce.loop_var = prev_iv_var;                                           // restore outer iv_reduce
    cg->iv_reduce.count    = prev_iv_count;
    memcpy(cg->iv_reduce.entries, prev_iv_entries, sizeof(prev_iv_entries));
}