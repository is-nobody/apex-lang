// source/jit/jit_vec.h
// Implementation of auto-vectorization analysis types for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#ifndef APEX_JIT_VEC_H
#define APEX_JIT_VEC_H

#include "bytecode.h"

// widening used for a vectorized loop
typedef enum {
    JIT_VEC_SSE2 = 0,   // 128-bit chunks, 2 lanes per instruction
    JIT_VEC_AVX2 = 1,   // 256-bit chunks, 4 lanes per instruction
} JitVecWidth;

// recognized vector loop shapes; the emitter lowers each shape as a whole
typedef enum {
    JIT_VECSHAPE_MAP = 0,  // t[i] = f(t[i])        (in-place map or copy)
    JIT_VECSHAPE_ZIP,      // t[i] = f(a[i], b[i])  (two-source elementwise)
    JIT_VECSHAPE_FILL,     // t[i] = const          (constant fill)
    JIT_VECSHAPE_REDUCE,   // s = s + term(i)       (exact integer sum)
    JIT_VECSHAPE_COUNT,    // if cond { cnt += 1 }  (masked counter)
    JIT_VECSHAPE_SELECT,   // if cond { t[i] = f(...) }
    JIT_VECSHAPE_SEARCH,   // if cond { res = ...; break }
    JIT_VECSHAPE_ESCAPE,   // escape-time iteration across lanes
    JIT_VECSHAPE_JAM_REDUCE, // for j { s = seed; for k { s = s ± term }; row[j] = s }
} JitVecShape;

// what a search hit stores into its result slot
typedef enum {
    JIT_VECHIT_COUNTER = 0,  // res = i, the loop counter itself
    JIT_VECHIT_CONST,        // res = literal
    JIT_VECHIT_LOAD,         // res = a[i] read from a source table
} JitVecHitKind;

// upper bound on dataflow temporaries
#define JIT_VEC_MAX_NODES 12

// upper bound on escape-shape preamble ops (per-lane seed computation)
#define JIT_VEC_ESCAPE_PREAMBLE 8

// upper bound on jam-reduce descriptors
#define JIT_VEC_JAM_BASES 4
#define JIT_VEC_JAM_VTABS 2
#define JIT_VEC_JAM_TABLES 6

// maximum pre-inner instructions tolerated in a jam-reduce prologue
#define JIT_VEC_JAM_MAX_PRE 12

// one register-allocated slot of the vector body's dataflow graph
typedef struct {
    int    slot;         // frame slot this node computes (-1 for immediates)
    Opcode op;           // producing opcode
    int    lhs;          // left operand node, -1 when absent
    int    rhs;          // right operand node, -1 when absent
    int    imm;          // immediate value for *_IMM producers
    int    src_tbl;      // table slot feeding a load, -1 otherwise
    bool   has_imm;      // the producer carried an immediate operand
    bool   is_load;      // node reads a[i] / b[i]
    bool   is_livein;    // node reads a live-in scalar (param/outer var)
    bool   constant;     // node is a compile-time constant double
    double const_value;  // value when constant
    bool   lhs_const;    // left operand is a folded pool constant
    double lhs_const_v;  // its value
    bool   rhs_const;    // right operand is a folded pool constant
    double rhs_const_v;  // its value

    // jam-reduce node roles (shape == JIT_VECSHAPE_JAM_REDUCE)
    bool   jam_k_load;   // row_base[k]: lane-invariant element of a stable row
    bool   jam_row_k;    // tbl[k]: inner-counter-indexed row fetch (feeds [j])
    bool   jam_lane_j;   // row[j..j+3]: outer-counter-indexed element load;
                         // the lane-varying source the shape vectorizes over
    int    jam_row_node; // jam_lane_j: producer node of the row, -1 when the
                         // base is a stable row slot held directly
} JitVecNode;

// per-loop vectorization plan, filled by vec_analyze_loop
typedef struct {
    bool        ok;                  // the whole shape was recognized and validated
    JitVecShape shape;               // which lowering to emit

    int   dst_tbl;                   // frame slot stored to, -1 for pure reads
    int   src_tbls[2];               // frame slots of the loaded tables
    int   n_srcs;                    // 0 (fill), 1 (map/copy), or 2 (zip)

    int   n_nodes;                   // dataflow node count
    JitVecNode nodes[JIT_VEC_MAX_NODES];
    int   store_value_node;          // node whose value the store writes, -1 none
    bool  store_bool;                // stored value is a bool produced by a cmp

    // guard condition
    bool  guard_present;             // a JUMP_IF inside the body
    int   g_pred;                    // final cmppd predicate for the true-mask
    int   g_lhs_node;                // left compare operand node
    int   g_rhs_node;                // right operand node, -1 when immediate
    double g_imm;                    // immediate when g_rhs_node < 0
    bool  g_rhs_is_imm;              // compare against a literal

    int   acc_slot;                  // accumulator frame slot (reduce/count/search)
    int   red_term_node;             // reduce: node summed into the accumulator

    int   hit_slot;                  // search: slot written on a hit
    int   fill_slot;                 // live-in scalar written to every element
    bool  fill_const;                // fill value is a folded pool constant
    double fill_const_value;         // its value
    JitVecHitKind hit_kind;          // what the hit stores
    double hit_const;                // JIT_VECHIT_CONST payload
    int   hit_tbl;                   // JIT_VECHIT_LOAD source table slot

    int   scalar_cost;               // weighted cost of one scalar iteration
    int   vector_cost;               // weighted cost of one vector chunk
    int   n_min;                     // minimum trip count worth guarding for

    // jam-reduce details
    int    jam_inner_var;            // inner counter slot (k)
    bool   jam_k_first_const;         // inner start is a literal
    double jam_k_first_value;        // its value when literal
    int    jam_k_first_slot;          // stable slot holding the start otherwise
    bool   jam_k_last_const;          // inner end is a literal
    double jam_k_last_value;         // its value when literal
    int    jam_k_last_slot;           // stable slot holding the end otherwise
    int    jam_acc_slot;              // accumulator slot (s), seeded per iteration
    bool   jam_seed_const;            // seed is a literal
    double jam_seed_value;           // literal seed value
    int    jam_seed_slot;              // stable slot holding the seed otherwise
    bool   jam_sub;                   // reduction is s = s - term instead of +
    int    jam_term_node;             // term node summed into the accumulator
    bool   jam_store_fetch;           // store row is fetched: crow = tbl[key]
    int    jam_store_tbl;             // fetch source table slot
    int    jam_store_key;             // fetch key slot (stable, invariant)
    int    jam_store_row_slot;        // crow slot: fetch destination or live-in row
    int    jam_store_fetch_idx;       // >= 0: crow is jam_rowfetch[idx].dst
    bool   jam_j_end_const;            // outer end is a literal
    double jam_j_end_value;           // literal end value
    int    jam_j_end_slot;            // stable slot holding the end otherwise
    int    jam_rowfetch_n;            // invariant row fetches in the prologue
    struct {
        int dst;                      // fetch destination slot (row base)
        int tbl;                     // source table slot
        int key;                     // key slot (stable, invariant)
    } jam_rowfetch[JIT_VEC_JAM_BASES];
    int    jam_n_bases;              // resolved row bases (k-indexed elements
    struct {                         // and direct lane-varying loads)
        int slot;                    // slot holding the row table
        bool need_k;                 // serves row[k] loads: bounds vs k end
        bool need_j;                 // serves row[j] loads: bounds vs j end
        int  fetch_idx;               // >= 0: slot is jam_rowfetch[fetch_idx].dst
    } jam_base[JIT_VEC_JAM_BASES];
    int    jam_n_vtabs;               // k-indexed row tables feeding lane loads
    struct {
        int slot;                    // frame slot of the outer table tbl
        int row_node;                // producer node of tbl[k]
    } jam_vtab[JIT_VEC_JAM_VTABS];
    int    jam_n_tables;              // frame slots registered for the
    int    jam_table[JIT_VEC_JAM_TABLES]; // dispatcher's hash-part guard

    // escape-shape details
    int    esc_x_slot;               // slot holding the x state
    int    esc_y_slot;               // slot holding the y state
    int    esc_it_slot;              // slot holding the per-pixel iteration count
    int    esc_c_slot;               // slot holding the per-lane seed (x0/c)
    int    esc_y0_slot;              // live-in slot holding the row seed (y0)
    int    esc_max_slot;             // live-in slot holding max iterations
    int    esc_count_slot;           // live-in/out slot holding the set counter
    double esc_max_value;            // proven literal value of the max bound
    double esc_radius_sq;            // escape radius squared (|z|^2 bound)
    bool   esc_radius_lte;           // radius compare is <= (false when <)
    double esc_rot_factor;           // literal multiplier of x in the rotation term
    int    esc_preamble_n;           // number of seed-preamble ops
    struct {
        Opcode op;                    // OP_ADD_IMM / OP_SUB_IMM / OP_MUL_IMM / OP_DIV_IMM
        int    dst;                  // destination slot
        int    src;                  // source slot (counter when src_is_counter)
        int32_t imm;                 // literal operand
        bool   src_is_counter;       // source is the loop counter
        bool   src_is_const;         // source is a literal-loaded slot
        double src_const;            // the literal when src_is_const
    } esc_preamble[JIT_VEC_ESCAPE_PREAMBLE];
} JitVecPlan;

// fills `plan` for one loop; plan->ok reports whether the shape is vectorizable
void vec_analyze_loop(BytecodeChunk* chunk, int entry_pc, int back_edge_pc,
                      int exit_pc, int for_var_reg, int for_step_value,
                      JitVecPlan* plan);

#endif // APEX_JIT_VEC_H