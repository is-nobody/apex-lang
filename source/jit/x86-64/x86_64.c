// source/jit/x86-64/x86_64.c
// Implementation of x86-64 JIT backend glue for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "x86_64_abi.h"
#include "x86_64_emit_internal.h"

#if defined(_WIN32) || defined(_WIN64)
  extern const X86_64Abi x86_64_abi_win64;
  #define SINTER_X86_64_ABI (&x86_64_abi_win64)
#elif defined(__APPLE__)
  extern const X86_64Abi x86_64_abi_macos;
  #define SINTER_X86_64_ABI (&x86_64_abi_macos)
#elif defined(__linux__) || defined(__unix__)
  extern const X86_64Abi x86_64_abi_sysv;
  #define SINTER_X86_64_ABI (&x86_64_abi_sysv)
#else
  #error "x86-64 jit: unsupported os"
#endif

// returns the abi instance for the current compilation target
const X86_64Abi* x86_64_get_abi(void) { return SINTER_X86_64_ABI; }

// adapter: forwards to the abi-parameterised function emitter
static bool backend_emit_function(JITContext* ctx, CodeBuf* cb,
                                  int func_idx, void** out_fn) {
    return x86_64_emit_function(SINTER_X86_64_ABI, ctx, cb, func_idx, out_fn);
}

// adapter: forwards to the abi-parameterised loop emitter
static bool backend_emit_loop(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                              int step_sign, void** out_fn) {
    if (ctx->pool_nslots == 0)
        x86_pool_emit(ctx, cb);                                      // no functions emitted:
    return x86_64_emit_loop(SINTER_X86_64_ABI, ctx, cb, info, step_sign, out_fn);  // pool before loops
}

// adapter: forwards to the abi-parameterised slow-loop emitter
static bool backend_emit_loop_slow(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                                   int step_sign, void** out_fn) {
    if (ctx->pool_nslots == 0)
        x86_pool_emit(ctx, cb);                                      // no functions emitted:
    return x86_64_emit_loop_slow(SINTER_X86_64_ABI, ctx, cb, info, step_sign, out_fn);  // pool before loops
}

// adapter: forwards to the simd vectorization emitter
static bool backend_emit_loop_vec(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                                  void** out_fn) {
    if (ctx->pool_nslots == 0)
        x86_pool_emit(ctx, cb);                                      // no functions emitted:
    return x86_64_emit_vectorized_loop(SINTER_X86_64_ABI, ctx, cb, info, out_fn);  // pool before loops
}

// adapter: forwards to the gpr integer-loop emitter
static bool backend_emit_loop_gpr(JITContext* ctx, CodeBuf* cb, JitLoopInfo* info,
                                  int step_sign, void** out_fn) {
    if (ctx->pool_nslots == 0)
        x86_pool_emit(ctx, cb);                                      // no functions emitted:
    return x86_64_emit_numeric_loop_gpr(SINTER_X86_64_ABI, ctx, cb, info, step_sign, out_fn);  // pool before loops
}

// adapter: allocates executable memory through the active abi
static void* backend_alloc_exec(size_t size) {
    return SINTER_X86_64_ABI->os_alloc_exec(size);
}

// adapter: releases executable memory through the active abi
static void backend_free_exec(void* p, size_t size) {
    SINTER_X86_64_ABI->os_free_exec(p, size);
}

// adapter: flips a region rw -> rx through the active abi
static bool backend_make_exec(void* p, size_t size) {
    return SINTER_X86_64_ABI->os_make_exec(p, size);
}

// x86-64 backend dispatch table
const JitBackend jit_backend_x86_64 = {
    .name = "x86-64",
    .bytes_per_instruction = 320,
    .emit_function = backend_emit_function,
    .emit_loop = backend_emit_loop,
    .emit_loop_slow = backend_emit_loop_slow,
    .emit_loop_vec  = backend_emit_loop_vec,
    .emit_loop_gpr  = backend_emit_loop_gpr,
    .alloc_exec = backend_alloc_exec,
    .free_exec = backend_free_exec,
    .make_exec = backend_make_exec,
};