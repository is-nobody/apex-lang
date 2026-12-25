# source/vm/vm_asm_x86-64.S
# Implementation of ASM x86-64 VM for Sinter language
# https://github.com/is-nobody/sinter-language
# MIT license

# cross-platform layer, resolved by the C preprocessor on every host:
#   EXT(name)  exported symbol: Mach-O prefixes C symbols with _
#   CC(name)   call target: Windows routes through the sysv_abi shims in
#              vm_asm_glue.c so the kernel keeps the System V convention;
#              Linux and macOS call the C function directly (the bare call
#              relaxes to a PLT32 relocation on ELF, so no @PLT suffix)
#   CJ(name)   jump-table spelling of CC (same expansion today)
#ifdef __APPLE__
#define EXT(n) _##n
#else
#define EXT(n) n
#endif
#ifdef _WIN32
#define CC(n) sinter_asm_##n
#define CJ(n) sinter_asm_##n
#else
#define CC(n) n
#define CJ(n) n
#endif

# struct offsets shared by the dispatcher, handlers, and helpers
#include "vm_asm_offsets.inc"

# bool vm_asm_x86_64_handles(int opcode) — ownership query for the c side
    .globl  EXT(vm_asm_x86_64_handles)
#if defined(__ELF__)
    .type   vm_asm_x86_64_handles, @function
#endif
EXT(vm_asm_x86_64_handles):
    mov    %edi, %ecx
    xor    %eax, %eax
    # 6..18 (arith) and 23..36 (jumps) and 46..54 (cmp+for) as ranges
    cmpl   $6, %ecx
    jb     1f
    cmpl   $18, %ecx                        # 6..18 arith
    jbe    8f
    cmpl   $23, %ecx
    jb     2f
    cmpl   $36, %ecx                        # 23..36 jumps
    jbe    8f
    cmpl   $46, %ecx
    jb     3f
    cmpl   $54, %ecx                        # 46..54 cmp + for family
    jbe    8f
    ret
2:  # 19..22: all four ours now
    cmpl   $19, %ecx
    je     8f
    cmpl   $20, %ecx
    je     8f
    cmpl   $21, %ecx
    je     8f
    cmpl   $22, %ecx
    je     8f
    cmpl   $62, %ecx  # OP_TABLE_GET_INT (62)
    je     8f
    cmpl   $65, %ecx  # OP_TABLE_SET_INT (65)
    je     8f
    cmpl   $76, %ecx  # OP_PUSH_ARG (76)
    je     8f
5:  cmpl   $70, %ecx  # OP_TABLE_APPEND (70)
    je     8f
    cmpl   $74, %ecx  # OP_AND (74)
    je     8f
    cmpl   $75, %ecx  # OP_OR (75)
    je     8f
6:  cmpl   $38, %ecx  # OP_JUMP_MATCH_STR (38)
    je     8f
    cmpl   $41, %ecx  # OP_JUMP_TABLE (41)
    je     8f
    cmpl   $56, %ecx  # OP_TABLE_ITER_NEXT (56)
    je     8f
    cmpl   $57, %ecx  # OP_TABLE_ITER_NEXT_KV (57)
    je     8f
    cmpl   $38, %ecx  # OP_JUMP_MATCH_STR (38)
    je     8f
    cmpl   $42, %ecx  # OP_SWITCH_STR (42)
    je     8f
    cmpl   $43, %ecx  # OP_SWITCH_NUM (43)
    je     8f
    cmpl   $82, %ecx  # OP_RETURN (82)
    je     8f
    cmpl   $83, %ecx  # OP_RETURN_NUM (83)
    je     8f
    cmpl   $84, %ecx  # OP_RETURN_NUM_IMM (84)
    je     8f
    cmpl   $85, %ecx  # OP_RETURN_BOOL (85)
    je     8f
    cmpl   $86, %ecx  # OP_RETURN_NONE (86)
    je     8f
    cmpl   $90, %ecx  # OP_LOAD_GLOBAL (90)
    je     8f
    cmpl   $91, %ecx  # OP_STORE_GLOBAL (91)
    je     8f
    cmpl   $79, %ecx  # OP_CALL_0 (79)
    je     8f
    cmpl   $80, %ecx  # OP_CALL_1 (80)
    je     8f
    cmpl   $81, %ecx  # OP_CALL_2 (81)
    je     8f
    cmpl   $55, %ecx  # OP_TABLE_ITER_INIT (55)
    je     8f
    cmpl   $56, %ecx  # OP_TABLE_ITER_NEXT (56)
    je     8f
    cmpl   $67, %ecx  # OP_TABLE_SET_INT (67)
    je     8f
    cmpl   $92, %ecx  # OP_HALT (92)
    je     8f
    cmpl   $58, %ecx  # OP_POP_ITER (58)
    je     8f
    cmpl   $59, %ecx  # OP_POP_TABLE_ITER (59)
    je     8f
    cmpl   $63, %ecx  # OP_TABLE_GET_NUM (63)
    je     8f
    cmpl   $68, %ecx  # OP_TABLE_SET_NUM (68)
    je     8f
    cmpl   $71, %ecx  # OP_NEW_TABLE (71)
    je     8f
    ret
3:  # 37..45: 37, 39, 40, 44, 45 ours
    cmpl   $37, %ecx
    je     8f
    cmpl   $39, %ecx
    je     8f
    cmpl   $40, %ecx
    je     8f
    cmpl   $44, %ecx
    je     8f
    cmpl   $45, %ecx
    je     8f
    ret
1:  cmpl   $0, %ecx  # OP_MOVE
    je     8f
    cmpl   $1, %ecx  # OP_LOAD_CONST (number fast path)
    je     8f
    cmpl   $2, %ecx  # OP_LOAD_NUM_IMM
    je     8f
    cmpl   $3, %ecx  # OP_LOAD_NUM
    je     8f
    cmpl   $4, %ecx  # OP_LOAD_BOOL
    je     8f
    cmpl   $5, %ecx  # OP_LOAD_NONE
    je     8f
    ret              # not ours -> eax = 0
8:  mov    $1, %eax
    ret
#if defined(__ELF__)
    .size EXT(vm_asm_x86_64_handles), .-vm_asm_x86_64_handles
#endif

# vm_asm_x86_64_run(vm, ip): consumes instructions until halt/bail/suspend
    .globl  EXT(vm_asm_x86_64_run)
#if defined(__ELF__)
    .type   vm_asm_x86_64_run, @function
#endif
EXT(vm_asm_x86_64_run):
    push   %rbx
    push   %rbp                        # the kernel caches the code base in rbp
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    push   %rax                        # alignment pad: keep rsp 16-aligned in the body
    mov    %rdi, %r14                  # r14 = VM*
    mov    %rsi, %rbx                  # rbx = ip
    vzeroupper                         # clean AVX state left by C code
    mov    VM_registers(%r14), %r15
    mov    VM_code(%r14), %rbp         # code base: reused by every jump target
    movabs $QNAN_BITS, %rsi            # constants cached in volatile regs
    lea    EXT(vm_asm_opcode_table)(%rip), %r13  # r13 = dispatch table
    movb   $0, VM_asm_for_flags(%r14)  # loop cache starts each slice cold
.Ldispatch:
    # entry point only: per-slice, not per-instruction, so the shared site
    # costs nothing here
    mov    (%rbx), %eax                # opcode
    jmp    *(%r13,%rax,8)
asm_kernel_done:
    # publish the cached loop index before parking
    cmpb   $0, VM_asm_for_flags(%r14)
    je     1f
    mov    VM_iterator_top(%r14), %rdi
    vmovsd %xmm8, (%rdi)               # iterator_top->index = cached c
    movb   $0, VM_asm_for_flags(%r14)  # cache dies with the slice
1:  mov    %rbx, %rax                  # return ip for the C loop
    add    $8, %rsp                    # drop the alignment pad
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rbp                        # restore the caller's rbp
    pop    %rbx
    ret
#if defined(__ELF__)
    .size EXT(vm_asm_x86_64_run), .-vm_asm_x86_64_run
#endif

# dispatch — decode and jump to the next handler. replicated at every call
# site instead of shared: each instantiation gets its own indirect jump and
# therefore its own btb entry, so opcode transitions stop aliasing through one
# history slot
    .macro DISPATCH
    mov    (%rbx), %eax                # dispatch from the jump target
    jmp    *(%r13,%rax,8)
    .endm

# nexti — advance one 16-byte instruction, decode, dispatch
    .macro NEXTI
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)     # own dispatch site per handler: own btb slot,
    .endm                      # a cycling opcode mix stops aliasing one entry

# try_jit_loop \NAME — at a potential native-loop entry
    .macro TRY_JIT_LOOP NAME
# ifdef SINTER_JIT_ENABLED
    cmpq   $0, VM_jit(%r14)                   # one fused memory compare gates
    jz     .Lop_\NAME\()_ngate                # no jit: scalar path
    mov    VM_jit_loop_bitmap(%r14), %rax     # one bit per pc, set = covered
    test   %rax, %rax
    jz     .Lop_\NAME\()_ngate               # no native loops at all
    mov    %rbx, %rcx
    sub    %rbp, %rcx
    sar    $4, %rcx                           # pc
    bt     %rcx, (%rax)                       # memory bit-string form: the
    jnc    .Lop_\NAME\()_ngate                # word fetch folds into the bt; not a loop entry: skip the call
    sub    $16, %rsp                          # keep the c stack 16-aligned
    mov    %rsi, (%rsp)                       # home the QNAN constant
    vzeroupper
    mov    %r14, %rdi                         # vm
    mov    %rbx, %rsi                         # ip
    call   .Lfor_flush                        # drop the loop cache before c code
    call   CC(vm_asm_jit_loop_bridge)
    movabs $QNAN_BITS, %rsi                   # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                       # restore the kernel constant
    add    $16, %rsp
    test   %rax, %rax
    jz     .Lop_\NAME\()_ngate                # no kernel covers this pc
    mov    %rax, %rbx                         # rbx = resume ip
    mov    VM_registers(%r14), %r15           # reload regs (pool may move)
    cmpb   $0, VM_running(%r14)
    je     asm_kernel_done                             # the native loop stopped the vm
    mov    (%rbx), %eax                       # dispatch from the jump target
    jmp    *(%r13,%rax,8)
.Lop_\NAME\()_ngate:
# endif
    .endm

# shared helper subroutines and data constants
#include "vm_asm_helpers.inc"

# .Lfor_flush — publish the cached loop index and drop the cache
.Lfor_flush:
    push   %rax
    push   %rcx
    cmpb   $0, VM_asm_for_flags(%r14)
    je     1f
    mov    VM_iterator_top(%r14), %rcx
    vmovsd %xmm8, (%rcx)               # iterator_top->index = cached c
    movb   $0, VM_asm_for_flags(%r14)
1:  pop    %rcx
    pop    %rax
    ret

# handler template macros, instantiated below in opcode order binop \NAME \INS
    .macro BINOP NAME, INS
.Lop_\NAME:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # b
    vmovsd (%r15,%rcx,8), %xmm0             # a — memory form, no gpr detour
    \INS   (%r15,%rdx,8), %xmm0, %xmm0     # xmm0 = a OP b (b fused load)
    # one self-compare sieves NaN results out: unordered sets PF, and a
    # plain result falls straight into the store with no taken jump
    vucomisd %xmm0, %xmm0
    jp     .Lnan_\NAME                      # rare: classify below
    mov    (%r15,%r9,8), %rcx               # old value — test copy only
    and    %rsi, %rcx                       # rsi is the mask itself
    cmp    %rsi, %rcx
    je     .Ldecold_\NAME                   # rare: tagged old -> deferred store
    vmovsd %xmm0, (%r15,%r9,8)              # regs[dst] = result, straight from xmm
    NEXTI
.Ldecold_\NAME:                             # old was heap; slot still untouched
    mov    (%r15,%r9,8), %rdi               # re-read the old value before storing
    vmovq  %xmm0, %r12                      # park the result across the call
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    mov    %r12, (%r15,%r9,8)
    NEXTI
.Lnan_\NAME:                                # cold: the result is NaN
    vmovq  %xmm0, %r12                      # raw NaN bits
    mov    (%r15,%rcx,8), %r10              # av — indices still live here
    or     (%r15,%rdx,8), %r10              # av|bv
    and    %rsi, %r10                       # (av|bv) & QNAN
    cmp    %rsi, %r10
    jne    .Lnan_reenc_\NAME                # != QNAN: plain operands -> tag NaN
    movabs $TAG_NONE_ENC, %r12              # tagged operand -> NONE
    jmp    .Lnan_store_\NAME
.Lnan_reenc_\NAME:
    mov    %r12, %rcx
    shr    $63, %rcx                        # sign bit of hardware NaN
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12                       # TAG_NAN pattern with sign
.Lnan_store_\NAME:
    mov    (%r15,%r9,8), %rdi               # old value — re-read, slot untouched
    mov    %rdi, %r10
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    1f                               # plain old: store only
    call   .Ldec_ref                        # rdi = tagged old
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
1:  mov    %r12, (%r15,%r9,8)
    NEXTI
    .endm

# immop \NAME \INS — immediate math
    .macro IMMOP NAME, INS
.Lop_\NAME:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # imm
    vmovsd (%r15,%rcx,8), %xmm0             # a — memory form, no gpr detour
    vxorpd %xmm2, %xmm2, %xmm2             # break the convert's false register
    vcvtsi2sdl %edx, %xmm2, %xmm2          # xmm2 = (double)imm — dependence
    \INS   %xmm2, %xmm0, %xmm0             # xmm0 = a OP imm
    vucomisd %xmm0, %xmm0                   # unordered iff the result is NaN
    jp     .Lnan_\NAME                      # rare: classify below
    mov    (%r15,%r9,8), %rcx               # old value — test copy only
    and    %rsi, %rcx
    cmp    %rsi, %rcx
    je     .Ldecold_\NAME                  # rare: tagged old -> deferred store
    vmovsd %xmm0, (%r15,%r9,8)              # regs[dst] = result, straight from xmm
    NEXTI
.Ldecold_\NAME:                             # old was heap; slot still untouched
    mov    (%r15,%r9,8), %rdi               # re-read the old value before storing
    vmovq  %xmm0, %r12                      # park the result across the call
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    mov    %r12, (%r15,%r9,8)
    NEXTI
.Lnan_\NAME:                                 # cold: the result is NaN
    vmovq  %xmm0, %r12                      # raw NaN bits
    mov    (%r15,%rcx,8), %r10              # av bits — index still live here
    and    %rsi, %r10                       # av & QNAN
    cmp    %rsi, %r10
    jne    .Lnan_reenc_\NAME
    movabs $TAG_NONE_ENC, %r12              # tagged operand -> NONE
    jmp    .Lnan_store_\NAME
.Lnan_reenc_\NAME:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lnan_store_\NAME:
    mov    (%r15,%r9,8), %rdi               # old value — re-read, slot untouched
    mov    %rdi, %r10
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    1f                                # plain old: store only
    call   .Ldec_ref                         # rdi = tagged old
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
1:  mov    %r12, (%r15,%r9,8)
    NEXTI
    .endm

# cjump \NAME \CMP \NANJUMP — register compares
    .macro CJUMP NAME, CMP, NANJ, SWAP
.Lop_\NAME:
    TRY_JIT_LOOP \NAME
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # b reg
    .if \SWAP
    vmovq  (%r15,%rdx,8), %xmm0
    vucomisd (%r15,%rcx,8), %xmm0   # b : a  (lt/lte via ja/jae, NaN falls through)
    .else
    vmovq  (%r15,%rcx,8), %xmm0
    vucomisd (%r15,%rdx,8), %xmm0   # a : b
    .endif
    .ifnb \NANJ
    jp     \NANJ                # only eq/neq need the PF guard
    .endif
    \CMP   .Ljump_\NAME
.Lfall_\NAME:
    NEXTI
.Ljump_\NAME:
    movl   4(%rbx), %r9d
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
    .endm

# cji \NAME \CMP \NANJUMP — immediate compares
    .macro CJI NAME, CMP, NANJ, SWAP
.Lop_\NAME:
    TRY_JIT_LOOP \NAME
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # imm 0..65535
    vxorpd %xmm1, %xmm1, %xmm1
    vcvtsi2sdl %edx, %xmm1, %xmm1   # (double)imm
    vmovq  (%r15,%rcx,8), %xmm0
    .if \SWAP
    vucomisd %xmm0, %xmm1       # imm : a  (lt/lte via ja/jae)
    .else
    vucomisd %xmm1, %xmm0       # a : imm
    .endif
    .ifnb \NANJ
    jp     \NANJ
    .endif
    \CMP   .Ljump_\NAME
.Lfall_\NAME:
    NEXTI
.Ljump_\NAME:
    movl   4(%rbx), %r9d
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
    .endm

# ordered compares: NaN sets CF=1, so setcc yields false with no jp
    .macro CMPV NAME, SETCC, SWAP
.Lop_\NAME:
    movl   4(%rbx), %r9d        # dst
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # b reg
    xor    %r10d, %r10d         # zero-idiom; before the compare so flags survive
    .if \SWAP
    vmovq  (%r15,%rdx,8), %xmm0
    vucomisd (%r15,%rcx,8), %xmm0   # b : a
    .else
    vmovq  (%r15,%rcx,8), %xmm0
    vucomisd (%r15,%rdx,8), %xmm0   # a : b
    .endif
    \SETCC %r10b
    movabs $TAG_BOOL_ENC, %rax
    or     %r10, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI
    .endm

# eq/neq: unordered sets ZF=1, so fold PF in with a second setcc (still branchless)
    .macro CMPV_NAN NAME, SETCC, SETPF, COMBINE
.Lop_\NAME:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %ecx
    movl   12(%rbx), %edx
    vmovq  (%r15,%rcx,8), %xmm0
    vucomisd (%r15,%rdx,8), %xmm0
    \SETCC %r10b
    \SETPF %r11b
    \COMBINE %r11b, %r10b
    movzbl %r10b, %r10d
    movabs $TAG_BOOL_ENC, %rax
    or     %r10, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI
    .endm

# helper: jump to &code[op1]  (rbp = code base, cached at entry)
    .macro jump_op1
    movl   8(%rbx), %eax
    shl    $4, %eax
    lea    (%rbp,%rax), %rbx  # code base cached in rbp
    mov    (%rbx), %eax       # dispatch from the jump target
    jmp    *(%r13,%rax,8)
    .endm

# forcond \NAME \ONPASS \ONFAIL — loop test with the index cached in fp registers
    .macro FORCOND NAME, ONPASS, ONFAIL
.Lop_\NAME:
    TRY_JIT_LOOP \NAME
    movl   4(%rbx), %r9d                  # var_reg
    cmpb   $1, VM_asm_for_flags(%r14)
    jne    .Lsplit_\NAME                  # cold: not the plain s > 0 case
    # hot: flags == 1 — s > 0, in bounds while c <= e. the reversed
    # compare(e, c) lets one branch catch both the bounds exit and NaN
    vucomisd %xmm8, %xmm9                 # compare(e, c)
    jb     .Lfail_\NAME                   # e < c or unordered -> fail
    vmovsd %xmm8, (%r15,%r9,8)            # regs[var] = c
    vaddsd %xmm10, %xmm8, %xmm8           # c += s, stays cached
    \ONPASS
.Lsplit_\NAME:
    cmpb   $0, VM_asm_for_flags(%r14)
    je     .Lreload_\NAME                 # cache empty: refill and classify
    # flags == 2 or 3: negative, zero or nan step
    cmpb   $2, VM_asm_for_flags(%r14)
    jne    .Lfail_\NAME                   # zero/nan step: exit immediately
    # s < 0: in bounds while c >= e; compare(c, e) with jb catches c < e
    # and unordered in one branch, mirroring the positive path
    vucomisd %xmm9, %xmm8                 # compare(c, e)
    jb     .Lfail_\NAME                   # c < e or unordered -> fail
    vmovsd %xmm8, (%r15,%r9,8)            # regs[var] = c
    vaddsd %xmm10, %xmm8, %xmm8           # c += s
    \ONPASS
.Lreload_\NAME:
    mov    VM_iterator_top(%r14), %rdi    # cache miss: pull index/end/step once,
    vmovsd (%rdi), %xmm8                  # classify the step direction, and let
    vmovsd 8(%rdi), %xmm9                 # the hot bodies run from registers
    vmovsd 16(%rdi), %xmm10
    xorps  %xmm3, %xmm3                   # 0.0
    vucomisd %xmm3, %xmm10                # compare(s, 0)
    movb   $1, VM_asm_for_flags(%r14)     # assume s > 0
    ja     2f
    movb   $2, VM_asm_for_flags(%r14)     # assume s < 0
    jp     .Ldead_\NAME                   # unordered: step is NaN
    jb     3f
    # s == 0: exit now and mark the cache dead so the next test fails at once
.Ldead_\NAME:
    movb   $3, VM_asm_for_flags(%r14)
    jmp    .Lfail_\NAME
2:  # s > 0: same one-branch bounds test as the hot path
    vucomisd %xmm8, %xmm9                 # compare(e, c)
    jb     .Lfail_\NAME
    vmovsd %xmm8, (%r15,%r9,8)
    vaddsd %xmm10, %xmm8, %xmm8
    \ONPASS
3:  # s < 0
    vucomisd %xmm9, %xmm8                 # compare(c, e)
    jb     .Lfail_\NAME
    vmovsd %xmm8, (%r15,%r9,8)
    vaddsd %xmm10, %xmm8, %xmm8
    \ONPASS
.Lfail_\NAME:
    movb   $0, VM_asm_for_flags(%r14)     # frame pops: the cached copy dies
    subl   $1, VM_iterator_depth(%r14)
    subq   $24, VM_iterator_top(%r14)     # keep the cached frame in step
    \ONFAIL
    .endm

# OP_MOVE (0): regs[dst] = regs[src] with refcount transfer
    .p2align 4
.Lop_move:
    movl   4(%rbx), %r9d         # dst
    movl   8(%rbx), %ecx         # src
    mov    (%r15,%rcx,8), %r10   # sv
    mov    (%r15,%r9,8), %rdi    # old
    mov    %rdi, %rcx
    and    %rsi, %rcx
    cmp    %rsi, %rcx
    je     .Lmove_decold         # rare: old tagged -> release (not-taken when plain)
.Lmove_store:
    mov    %r10, (%r15,%r9,8)    # store sv
    mov    %r10, %rdx
    and    %rsi, %rdx
    cmp    %rsi, %rdx
    je     .Lmove_incnew         # rare: sv tagged -> incref (not-taken when plain)
    NEXTI
.Lmove_decold:
    call   .Ldec_ref
    jmp    .Lmove_store
.Lmove_incnew:
    mov    %r10, %rcx            # extract tag (tagged values only)
    shr    $48, %rcx
    and    $7, %ecx
    cmpl   $3, %ecx
    je     .Lmove_istr           # string
    cmpl   $4, %ecx
    je     .Lmove_itab           # table
    cmpl   $7, %ecx
    je     .Lmove_ifut           # future -> C incref
    jmp    .Lmove_done           # others carry no heap object
.Lmove_istr:
    movabs $PTR_MASK, %rax
    and    %rax, %r10            # pointer
    mov    (%r10), %eax          # header.ref_count
    cmp    $0x7FFFFFFF, %eax
    je     .Lmove_done           # immortal interned
    add    $1, %eax
    mov    %eax, (%r10)
    jmp    .Lmove_done
.Lmove_itab:
    movabs $PTR_MASK, %rax
    and    %rax, %r10
    addl   $1, (%r10)            # ++header.ref_count
    jmp    .Lmove_done
.Lmove_ifut:
    # FUTURE: call the C CC(value_incref)
    mov    (%r15,%r9,8), %rdi
    push   %rbx
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    sub    $8, %rsp  # align the c call (five pushes leave rsp off by eight)
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(value_incref)
    movabs $QNAN_BITS, %rsi         # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rbx
.Lmove_done:
    NEXTI

# OP_LOAD_CONST (1)
    .p2align 4
.Lop_load_const:
    movl   4(%rbx), %r9d                       # dst
    movl   8(%rbx), %r8d                       # const idx
    # pre-decoded constant mirror: a boxed ready-to-store value per slot
    mov    VM_const_value_cache(%r14), %rax
    test   %rax, %rax
    jz     .Llc_decode                         # mirrors not built: decode
    cmpl   VM_const_cache_count(%r14), %r8d    # (unsigned) idx bound
    jae    .Llc_decode
    mov    (%rax,%r8,8), %r11                  # boxed bits (0 = no shortcut)
    test   %r11, %r11
    jz     .Llc_decode
    # interned strings ride in the mirror without any refcount traffic
    mov    (%r15,%r9,8), %r10                  # old value in dst
    mov    %r11, (%r15,%r9,8)                  # store boxed constant
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                  # old plain: skip decref
    mov    %r10, %rdi
    call   .Ldec_ref
1:  NEXTI
.Llc_decode:                                   # table/switch kinds and cold fills
    mov    VM_chunk(%r14), %rax
    mov    CHUNK_constants(%rax), %rcx
    imul   $48, %r8d, %r8d
    add    %rcx, %r8                           # r8 = &constants[idx]
    mov    (%r8), %eax                         # constant.type
    mov    (%r15,%r9,8), %r10                  # old value in dst
    cmpl   $0, %eax                            # const_NUMBER=0: unboxed double
    jne    .Llc_tagged
    mov    8(%r8), %r11                        # number_value bits
    mov    %r11, (%r15,%r9,8)                  # store plain number
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                  # old plain: skip decref
    mov    %r10, %rdi
    call   .Ldec_ref
1:  NEXTI
.Llc_tagged:                                   # string/NONE/BOOL/FUNCTION/
    cmpl   $1, %eax                            # const_STRING=1: immortal interned
    jne    .Llc_none
    mov    $TAG_STRING_ENC, %r11               # QNAN | TAG_STRING(3)<<48
    or     CONST_cached_str(%r8), %r11          # | StringObject* (ptr already low-48)
    mov    %r11, (%r15,%r9,8)                  # store tagged; no incref: constants
                                               # are immortal the way c treats them
    jmp    .Llc_dec_old
.Llc_none:
    cmpl   $4, %eax                            # const_FUNCTION=4: index tagged
    jne    .Llc_bool
    mov    $TAG_FUNCTION_ENC, %r11             # QNAN | TAG_FUNCTION(5)<<48
    mov    8(%r8), %ecx                        # function_index
    or     %rcx, %r11                          # MAKE_FUNCTION
    mov    %r11, (%r15,%r9,8)
    jmp    .Llc_dec_old
.Llc_bool:
    cmpl   $3, %eax                            # const_BOOL=3
    jne    .Llc_isnone
    mov    $TAG_BOOL_ENC, %r11
    mov    8(%r8), %ecx                        # bool bits (0/1)
    and    $1, %ecx
    or     %rcx, %r11                          # MAKE_BOOL
    mov    %r11, (%r15,%r9,8)
    jmp    .Llc_dec_old
.Llc_isnone:                                   # const_NONE=2 and cold kinds
    mov    %rsi, (%r15,%r9,8)                  # MAKE_NONE() == QNAN bits
    # fall into decref of the old value
.Llc_dec_old:
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                  # old plain number: no-op
    mov    %r10, %rdi
    call   .Ldec_ref
1:  NEXTI

# OP_LOAD_NUM_IMM (2)
    .p2align 4
.Lop_load_num_imm:
    movl   4(%rbx), %r9d           # dst
    movl   8(%rbx), %r8d           # imm (r8: preserved by dec_ref)
    mov    (%r15,%r9,8), %rdi      # old
    mov    %rdi, %rcx
    and    %rsi, %rcx
    cmp    %rsi, %rcx
    je     .Lldni_decold           # rare: old tagged (not-taken when plain)
.Lldni_skip:
    vxorpd %xmm2, %xmm2, %xmm2
    vcvtsi2sdl %r8d, %xmm2, %xmm2
    vmovsd %xmm2, (%r15,%r9,8)
    NEXTI
.Lldni_decold:
    call   .Ldec_ref
    jmp    .Lldni_skip

# OP_LOAD_NUM (3)
    .p2align 4
.Lop_load_num:
    movl   4(%rbx), %r9d                 # dst
    movl   8(%rbx), %r8d                 # const idx (r8: ladder-safe)
    # number constants always carry a mirror entry
    mov    VM_const_value_cache(%r14), %rax
    test   %rax, %rax
    jz     .Lldn_decode                  # mirrors not built: decode
    cmpl   VM_const_cache_count(%r14), %r8d
    jae    .Lldn_decode
    mov    (%rax,%r8,8), %r11            # .number_value bits (0 = +0.0, valid)
    mov    (%r15,%r9,8), %r10            # old value
    mov    %r11, (%r15,%r9,8)            # store new first
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lldn_skip                    # old plain -> no decref
    mov    %r10, %rdi
    call   .Ldec_ref
.Lldn_skip:
    NEXTI
.Lldn_decode:
    mov    VM_chunk(%r14), %rax         # chunk
    mov    CHUNK_constants(%rax), %rcx  # constants base
    imul   $48, %r8d, %r8d              # byte offset of constants[idx]
    mov    8(%rcx,%r8), %r11            # .number_value (union at +8)
    mov    (%r15,%r9,8), %r10           # old value
    mov    %r11, (%r15,%r9,8)           # store new first
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lldn_skip                   # old plain -> no decref
    mov    %r10, %rdi
    call   .Ldec_ref
    NEXTI

# OP_LOAD_BOOL (4)
    .p2align 4
.Lop_load_bool:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %r8d                 # imm (dec_ref preserves r8)
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lldb_skip
    call   .Ldec_ref
.Lldb_skip:
    movabs $TAG_BOOL_ENC, %rax
    testl  %r8d, %r8d
    jz     .Lldb_false
    or     $1, %rax
.Lldb_false:
    mov    %rax, (%r15,%r9,8)
    NEXTI

# OP_LOAD_NONE (5)
    .p2align 4
.Lop_load_none:
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lldnone_skip
    call   .Ldec_ref
.Lldnone_skip:
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI

# OP_ADD (6)
    BINOP add, vaddsd
# OP_SUB (7)
    BINOP sub, vsubsd
# OP_MUL (8)
    BINOP mul, vmulsd
# OP_DIV (9)
    BINOP div, vdivsd

# OP_MOD (10)
    .p2align 4
.Lop_mod:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # b
    vmovq  (%r15,%rcx,8), %xmm0
    vmovq  (%r15,%rdx,8), %xmm1
    # fmod via trunc-remainder: r = a - trunc(a/b)*b, exact in double
    vdivsd %xmm1, %xmm0, %xmm2              # q = a / b
    vroundsd $11, %xmm2, %xmm2, %xmm2             # n = trunc(q)  (0x0B = trunc)
    vmulsd %xmm1, %xmm2, %xmm3              # n * b
    vsubsd %xmm3, %xmm0, %xmm0              # r = a - n*b  == fmod(a,b)
    vucomisd %xmm0, %xmm0                   # unordered iff the result is NaN
    jp     .Lnan_mod                        # rare: classify below
    mov    (%r15,%r9,8), %rcx               # old value — test copy only
    and    %rsi, %rcx
    cmp    %rsi, %rcx
    je     .Ldecold_mod                     # rare: tagged old -> deferred store
    vmovsd %xmm0, (%r15,%r9,8)              # store straight from xmm
    NEXTI
.Ldecold_mod:                               # old was heap; slot still untouched
    mov    (%r15,%r9,8), %rdi               # re-read the old value before storing
    vmovq  %xmm0, %r12                      # park the result across the call
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    mov    %r12, (%r15,%r9,8)
    NEXTI
.Lnan_mod:                                  # cold: the result is NaN
    vmovq  %xmm0, %r12
    mov    (%r15,%rcx,8), %r10              # av — indices still live here
    or     (%r15,%rdx,8), %r10              # av|bv
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    .Lnan_reenc_mod
    movabs $TAG_NONE_ENC, %r12
    jmp    .Lnan_store_mod
.Lnan_reenc_mod:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lnan_store_mod:
    mov    (%r15,%r9,8), %rdi               # old value — re-read, slot untouched
    mov    %rdi, %r10
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    1f
    call   .Ldec_ref                        # rdi = tagged old
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
1:  mov    %r12, (%r15,%r9,8)
    NEXTI

# OP_ADD_IMM (11)
    IMMOP add_imm, vaddsd
# OP_SUB_IMM (12)
    IMMOP sub_imm, vsubsd
# OP_MUL_IMM (13)
    IMMOP mul_imm, vmulsd
# OP_DIV_IMM (14)
    IMMOP div_imm, vdivsd

# OP_MOD_IMM (15)
    .p2align 4
.Lop_mod_imm:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %ecx
    movl   12(%rbx), %edx
    vmovsd (%r15,%rcx,8), %xmm0             # a — memory form, no gpr detour
    vxorpd %xmm2, %xmm2, %xmm2              # break the convert's false register
    vcvtsi2sdl %edx, %xmm2, %xmm2           # xmm2 = (double)imm — dependence
    vdivsd %xmm2, %xmm0, %xmm3              # q = a / imm
    vroundsd $11, %xmm3, %xmm3, %xmm3            # n = trunc(q)
    vmulsd %xmm2, %xmm3, %xmm4              # n * imm
    vsubsd %xmm4, %xmm0, %xmm0              # r = a - n*imm
    vucomisd %xmm0, %xmm0                   # unordered iff the result is NaN
    jp     .Lnan_mod_imm                    # rare: classify below
    mov    (%r15,%r9,8), %rcx               # old value — test copy only
    and    %rsi, %rcx
    cmp    %rsi, %rcx
    je     .Ldecold_mod_imm                 # rare: tagged old -> deferred store
    vmovsd %xmm0, (%r15,%r9,8)              # store straight from xmm
    NEXTI
.Ldecold_mod_imm:                           # old was heap; slot still untouched
    mov    (%r15,%r9,8), %rdi               # re-read the old value before storing
    vmovq  %xmm0, %r12                      # park the result across the call
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    mov    %r12, (%r15,%r9,8)
    NEXTI
.Lnan_mod_imm:                              # cold: the result is NaN
    vmovq  %xmm0, %r12
    mov    (%r15,%rcx,8), %r10              # av bits — index still live here
    and    %rsi, %r10                       # av & QNAN
    cmp    %rsi, %r10
    jne    .Lnan_reenc_mod_imm
    movabs $TAG_NONE_ENC, %r12
    jmp    .Lnan_store_mod_imm
.Lnan_reenc_mod_imm:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lnan_store_mod_imm:
    mov    (%r15,%r9,8), %rdi               # old value — re-read, slot untouched
    mov    %rdi, %r10
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    1f
    call   .Ldec_ref                        # rdi = tagged old
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
1:  mov    %r12, (%r15,%r9,8)
    NEXTI

# OP_NEG (16)
    .p2align 4
.Lop_neg:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %r10              # av bits — kept for the flip
    mov    %r10, %rdx
    and    %rsi, %rdx
    cmp    %rsi, %rdx
    jne    .Lneg_plain                       # av plain (hot)
    jmp    .Lneg_tagged                      # av tagged: c yields none
.Lneg_plain:
    btcq   $63, %r10                         # flip sign bit: exact -a
    mov    (%r15,%r9,8), %rcx               # old value — a-index done now
    mov    %rcx, %rdx
    and    %rsi, %rdx
    cmp    %rsi, %rdx
    je     .Lneg_dec                         # old tagged: release before store
    mov    %r10, (%r15,%r9,8)               # store the flipped bits
    NEXTI
.Lneg_dec:                                   # old was heap; slot untouched
    mov    %rcx, %rdi                         # old copy is intact
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    mov    %r10, (%r15,%r9,8)
    NEXTI
.Lneg_tagged:                                # av tagged: c yields none
    mov    (%r15,%r9,8), %rcx               # old value
    mov    %rcx, %rdx
    and    %rsi, %rdx
    cmp    %rsi, %rdx
    je     1f                                 # old tagged: release
    movabs $TAG_NONE_ENC, %r10
    mov    %r10, (%r15,%r9,8)
    NEXTI
1:  mov    %rcx, %rdi                         # old copy is intact
    call   .Ldec_ref
    movabs $QNAN_BITS, %rsi                 # the call clobbers the constant
    movabs $TAG_NONE_ENC, %r10
    mov    %r10, (%r15,%r9,8)
    NEXTI

# OP_INC (17) / OP_DEC (18) — whole op stays in the fp domain: load as a
# scalar double, tag-test by self-compare (raw numbers are never NaN, so
# unordered <=> tagged), add/subtract, store. the old code detoured the
# value through a gpr for the tag test and back with vmovq — two domain
# crossings that each cost latency on every loop counter bump
    .p2align 4
.Lop_inc:
    movl   4(%rbx), %r9d
    vmovsd (%r15,%r9,8), %xmm0      # fp load: no gpr detour, no crossing
    vucomisd %xmm0, %xmm0           # unordered <=> the slot holds a tag
    jp     .Linc_tagged
    vaddsd .Lone(%rip), %xmm0, %xmm0    # a + 1.0
    vmovsd %xmm0, (%r15,%r9,8)      # store straight from xmm
    NEXTI
.Linc_tagged:
    mov    (%r15,%r9,8), %rdi       # value (dec_ref arg)
    call   .Ldec_ref
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI

    .p2align 4
.Lop_dec:
    movl   4(%rbx), %r9d
    vmovsd (%r15,%r9,8), %xmm0      # fp load: no gpr detour, no crossing
    vucomisd %xmm0, %xmm0           # unordered <=> the slot holds a tag
    jp     .Ldec_tagged
    vsubsd .Lone(%rip), %xmm0, %xmm0    # a - 1.0
    vmovsd %xmm0, (%r15,%r9,8)
    NEXTI
.Ldec_tagged:
    mov    (%r15,%r9,8), %rdi       # value (dec_ref arg)
    call   .Ldec_ref
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI

# OP_JUMP (19)
    .p2align 4
.Lop_jump:
    TRY_JIT_LOOP jump
    movl   4(%rbx), %eax        # target
    shl    $4, %eax             # target * 16
    lea    (%rbp,%rax), %rbx    # code base cached in rbp
    mov    (%rbx), %eax         # dispatch from the jump target
    jmp    *(%r13,%rax,8)

# OP_JUMP_IF_FALSE (20)
.p2align 4
.Lop_jump_if_false:
    movl   8(%rbx), %ecx        # cond reg
    mov    (%r15,%rcx,8), %rdx
    testq  $1, %rdx             # AS_BOOL: (v & 1)
    jz     .Ljif_take           # rare: condition false -> jump to target
    add    $16, %rbx            # common: fall through, not-taken
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Ljif_take:
    movl   4(%rbx), %eax
    shl    $4, %eax
    lea    (%rbp,%rax), %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

    .p2align 4
.Lop_jump_if_eq:
    TRY_JIT_LOOP jump_if_eq
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l
    mov    (%r15,%rdx,8), %rcx                # r
    cmp    %rax, %rcx
    jne    .Ljie_diff                         # bits differ -> type ladder
    # identical bits: the NaN value never equals itself, matching c semantics
    vmovq  %rax, %xmm0
    vucomisd %xmm0, %xmm0
    jnp    .Ljie_take
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $6, %r10d
    je     .Ljie_notake                       # tagged NaN: never equal
    jmp    .Ljie_take
.Ljie_diff:
    # bits differ
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ljie_num                           # both plain numbers
    # at least one tagged
    movabs $TAG_NONE_ENC, %r8
    cmp    %r8, %rax
    je     .Ljie_notake                     # l is none, r is not: unequal
    cmp    %r8, %rcx
    je     .Ljie_notake                     # r is none, l is not: unequal
    # a plain number against a tagged value matches
    mov    %rsi, %r8
    mov    %rax, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Ljie_notake                     # l plain: uncovered pair
    mov    %rcx, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Ljie_notake                     # r plain: uncovered pair
    # both tagged with differing bits
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d                        # ltag
    mov    %rcx, %r11
    shr    $48, %r11
    and    $7, %r11d                        # rtag
    cmp    %r10d, %r11d
    jne    .Ljie_notake                     # different tags: unequal
    cmpl   $3, %r10d
    je     .Ljie_str                        # string/string: content
    cmpl   $4, %r10d
    je     .Ljie_tab                        # table/table: content
    jmp    .Ljie_notake                     # bool true/false, distinct
                                            # functions, nan payloads: unequal
.Ljie_str:
    call   .Lstr_eq
    jne    .Ljie_notake                      # content differs
    jmp    .Ljie_take                        # content equal
.Ljie_tab:
    call   .Ltable_eq
    jne    .Ljie_notake
    jmp    .Ljie_take
.Ljie_num:
    # both plain numbers: L == R?
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0                      # l : R
    jp     .Ljie_notake                        # nan operands: == false in C
    jne    .Ljie_notake
    jmp    .Ljie_take
.Ljie_take:
    movl   4(%rbx), %r9d                       # target
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Ljie_notake:
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

    .p2align 4
.Lop_jump_if_neq:
    TRY_JIT_LOOP jump_if_neq
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l
    mov    (%r15,%rdx,8), %rcx                # r
    cmp    %rax, %rcx
    jne    .Ljne_diff                         # bits differ -> type ladder
    # identical bits: the NaN value still compares unequal, matching c semantics
    vmovq  %rax, %xmm0
    vucomisd %xmm0, %xmm0
    jnp    .Ljne_notake
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $6, %r10d
    je     .Ljne_take                          # tagged NaN: neq true
    jmp    .Ljne_notake
.Ljne_diff:
    # bits differ; both-plain pairs split off first
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ljne_num                           # both plain numbers
    # at least one tagged. the c handler leaves jump=false
    movabs $TAG_NONE_ENC, %r8
    cmp    %r8, %rax
    je     .Ljne_take                          # l is none, r is not: neq
    cmp    %r8, %rcx
    je     .Ljne_take                          # r is none, l is not: neq
    mov    %rsi, %r8
    mov    %rax, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Ljne_notake                        # l plain: uncovered pair
    mov    %rcx, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Ljne_notake                        # r plain: uncovered pair
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d                           # ltag
    mov    %rcx, %r11
    shr    $48, %r11
    and    $7, %r11d                           # rtag
    cmp    %r10d, %r11d
    jne    .Ljne_notake                        # different tags: uncovered
    cmpl   $3, %r10d
    je     .Ljne_str                           # string/string: content
    cmpl   $4, %r10d
    je     .Ljne_tab                           # table/table: content
    cmpl   $2, %r10d
    je     .Ljne_take                          # true vs false: neq
    jmp    .Ljne_notake                        # functions, nan payloads: uncovered
.Ljne_str:
    call   .Lstr_eq
    jne    .Ljne_take                          # contents differ: neq true
    jmp    .Ljne_notake                        # equal: neq false
.Ljne_tab:
    call   .Ltable_eq
    jne    .Ljne_take                          # contents differ: neq true
    jmp    .Ljne_notake                        # equal: neq false
.Ljne_num:
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0
    jp     .Ljne_take                          # nan != anything -> true
    jne    .Ljne_take                          # numeric differ -> take
    jmp    .Ljne_notake
.Ljne_take:
    movl   4(%rbx), %r9d
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Ljne_notake:
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

    CJUMP eq_num,  je,  .Lfall_eq_num,  0
    CJUMP neq_num, jne, .Ljump_neq_num, 0
    CJUMP lt_num,  ja,  , 1
    CJUMP gt_num,  ja,  , 0
    CJUMP lte_num, jae, , 1
    CJUMP gte_num, jae, , 0

    CJI eq_imm,  je,  .Lfall_eq_imm,  0
    CJI neq_imm, jne, .Ljump_neq_imm, 0
    CJI lt_imm,  ja,  , 1
    CJI gt_imm,  ja,  , 0
    CJI lte_imm, jae, , 1
    CJI gte_imm, jae, , 0

# OP_JUMP_IF_NONE (35)
    .p2align 4
.Lop_jump_if_none:
    TRY_JIT_LOOP jump_if_none
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # operand reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    jne    1f
    shl    $4, %r9              # target * 16
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

# OP_JUMP_IF_NOT_NONE (36)
    .p2align 4
.Lop_jump_if_not_none:
    TRY_JIT_LOOP jump_if_not_none
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # operand reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    je     1f
    shl    $4, %r9              # target * 16
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

# OP_JUMP_MATCH_NUM (37)
    .p2align 4
.Lop_jump_match_num:
    movl   8(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %r10                # subject bits
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Ljmn_plain                        # plain number subject
    NEXTI                                     # tagged subject: no match
.Ljmn_plain:
    movl   12(%rbx), %r8d                     # const idx
    mov    VM_chunk(%r14), %rax
    mov    CHUNK_constants(%rax), %rcx
    imul   $48, %r8d, %r8d
    vmovsd 8(%rcx,%r8), %xmm0                 # case value
    vmovq  %r10, %xmm1                        # subject
    vucomisd %xmm0, %xmm1                     # subject : case
    jp     1f                                 # unordered (NaN): no match
    jne    1f                                 # not equal: no match
    movl   4(%rbx), %r9d                      # target
    shl    $4, %r9                            # target * 16
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

# OP_JUMP_MATCH_STR (38)
    .p2align 4
.Lop_jump_match_str:
    movl   8(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %rax
    mov    %rax, %r10                         # keep original bits in r10
    mov    %rsi, %r11
    mov    %rax, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    1f                                 # not tagged: no match
    shr    $48, %rax                          # tag from ORIGINAL bits
    and    $7, %eax
    cmp    $3, %eax
    jne    1f                                 # not a string: no match
    # re-read the subject value (rax now holds tag bits)
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    # case_obj = chunk->constants[op2].cached_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    40(%rdi), %r11                     # b = case string
    mov    %rax, %r12
    movabs $PTR_MASK, %r10
    and    %r10, %r12                         # a = subject
    cmp    %r11, %r12
    je     .Ljms_match                        # identity
    mov    STR_length(%r12), %r8d
    cmp    STR_length(%r11), %r8d
    jne    1f                                 # length differs
    cmpb   $0, STR_hash_computed(%r12)
    jne    2f
    # lazy djb2 for the subject (the interned case string always has its
    # hash ready): h = h*33 + c, serial tail kept simple for short subjects
    mov    $5381, %r10d                        # h
    xor    %ecx, %ecx                          # i
5:  cmpl   %r8d, %ecx
    jae    6f
    movzbl (STR_CHARS)(%r12,%rcx,1), %eax      # c
    imul   $33, %r10d, %r10d                   # h*33
    add    %eax, %r10d                         # + c
    incl   %ecx
    jmp    5b
6:  movl   %r10d, STR_hash(%r12)
    movb   $1, STR_hash_computed(%r12)
2:  mov    STR_hash(%r12), %r9d
    cmp    STR_hash(%r11), %r9d
    jne    1f                                  # hash differs
    # content compare in qword chunks: la = lb = r8d (hash already matched),
    # rdi/rcx/rdx/rdx scratch, rsi stays QNAN
    test   %r8d, %r8d
    jz     .Ljms_match                         # both empty: match
    cmp    $8, %r8d
    ja     2f
    # 1..8: one qword, garbage tail masked away
    mov    STR_chars(%r12), %rax               # a first 8 bytes
    xor    STR_chars(%r11), %rax               # diff; garbage in low bytes
    shl    $3, %r8d                            # 8*len
    neg    %r8d
    add    $64, %r8d                           # cl = 64 - 8*len
    shl    %cl, %rax                           # garbage shifts out the top
    jne    1f                                  # differ: no match
    jmp    .Ljms_match
2:  cmp    $16, %r8d
    ja     3f
    # 9..16: first and last qword, both fully in bounds
    mov    STR_chars(%r12), %rax
    cmp    STR_chars(%r11), %rax
    jne    1f
    movl   STR_length(%r12), %ecx             # len again (r8d was scaled)
    mov    (STR_CHARS-8)(%r12,%rcx), %rax     # last qword of a
    cmp    (STR_CHARS-8)(%r11,%rcx), %rax     # last qword of b
    jne    1f
    jmp    .Ljms_match
3:  # longer: CC(memcmp)
    push   %r8
    push   %r11
    push   %r12
    sub    $8, %rsp                            # align the libc call
    lea    STR_chars(%r12), %rdi
    lea    STR_chars(%r11), %rsi
    movl   STR_length(%r12), %edx
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(memcmp)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r12
    pop    %r11
    pop    %r8
    movabs $QNAN_BITS, %rsi                    # restore the kernel constant
    test   %eax, %eax
    jne    1f                                  # differ: no match
    jmp    .Ljms_match
1:  NEXTI
.Ljms_match:
    movl   4(%rbx), %r9d                       # target
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

# OP_JUMP_MATCH_BOOL (39)
    .p2align 4
.Lop_jump_match_bool:
    movl   8(%rbx), %ecx                       # subject reg
    mov    (%r15,%rcx,8), %rax                 # subject
    movabs $TAG_BOOL_ENC, %rcx
    mov    %rcx, %rdx
    add    $1, %rdx                            # enc+1 = true encoding
    # subject must be exactly ENC (false) or ENC+1 (true)
    cmp    %rcx, %rax
    je     .Ljmb_check                         # subject == false encoding
    cmp    %rdx, %rax
    jne    1f                                  # neither: no match
.Ljmb_check:
    movl   12(%rbx), %edx                      # expected bit
    and    $1, %eax                            # subject bit0
    and    $1, %edx
    cmp    %edx, %eax
    jne    1f                                  # different bit: no match
    movl   4(%rbx), %r9d                       # target
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

# OP_JUMP_MATCH_NONE (40)
    .p2align 4
.Lop_jump_match_none:
    movl   8(%rbx), %ecx                       # subject reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    jne    1f                                  # not none: no match
    movl   4(%rbx), %r9d                       # target
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
1:  NEXTI

    .p2align 4
.Lop_jump_table:
    TRY_JIT_LOOP jump_table
    movl   4(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    je     .Ljt_bail                          # tagged subject: not a number
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %eax                     # (int)n
    vmovq  %rax, %xmm1
    cvtsi2sd %eax, %xmm1
    vucomisd %xmm1, %xmm0
    jne    .Ljt_bail                          # fractional or out-of-range: fall
    movl   %eax, %r8d
    subl   8(%rbx), %r8d                       # offset = (int)n - min_val
    # constants[op2]: addresses @ +8, count @ +16 (48-byte Constant)
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    8(%rdi), %r9                        # addresses
    mov    16(%rdi), %ecx                      # count
    cmpl   %ecx, %r8d
    jae    .Ljt_fall                           # out of range: no match
    movslq %r8d, %r8
    mov    (%r9,%r8,4), %r9d                   # addresses[offset]
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Ljt_bail:
    # non-number or fractional subject
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Ljt_fall:
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

# OP_SWITCH_STR (42)
    .p2align 4
.Lop_switch_str:
    movl   4(%rbx), %ecx                      # subj reg (op0)
    mov    (%r15,%rcx,8), %rax                # subj value
    mov    %rsi, %r11
    mov    %rax, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    .Lsws_default                      # not tagged: default
    shr    $48, %rax                          # tag from ORIGINAL bits
    and    $7, %eax
    cmp    $3, %eax
    jne    .Lsws_default                      # not string: default
    movl   4(%rbx), %ecx                      # reload subj reg (op0)
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r9
    and    %r9, %rax                          # s
    mov    %rax, %r12                          # r12 = s
    # lazy djb2: h = h*33 + c (h in r8d)
    cmpb   $0, STR_hash_computed(%r12)
    jne    .Lsws_h2
    mov    $5381, %r8d
    movl   STR_length(%r12), %r10d            # len
    lea    STR_chars(%r12), %rdi
    xor    %ecx, %ecx
1:  mov    %r10d, %eax                        # len - i >= 4?
    sub    %ecx, %eax
    cmp    $4, %eax
    jl     5f
    movzbl (%rdi,%rcx), %r11d                 # c0
    imul   $35937, %r11d, %r11d               # c0 * 33^3
    movzbl 1(%rdi,%rcx), %eax                 # c1
    imul   $1089, %eax, %eax                  # c1 * 33^2
    add    %eax, %r11d
    movzbl 2(%rdi,%rcx), %eax                 # c2
    imul   $33, %eax, %eax                    # c2 * 33
    add    %eax, %r11d
    movzbl 3(%rdi,%rcx), %eax                 # c3
    add    %eax, %r11d                        # r11d = c0*35937+c1*1089+c2*33+c3
    imul   $1185921, %r8d, %eax               # h * 33^4
    add    %r11d, %eax
    mov    %eax, %r8d                         # h = group hash
    add    $4, %ecx
    jmp    1b
5:  cmpl   %r10d, %ecx                        # tail: up to three bytes
    jae    2f
    movzbl (%rdi,%rcx), %eax
    imul   $33, %r8d, %r8d                    # h = h*33 + c
    add    %eax, %r8d
    incl   %ecx
    jmp    5b
2:  movl   %r8d, STR_hash(%r12)
    movb   $1, STR_hash_computed(%r12)
.Lsws_h2:
    movl   STR_hash(%r12), %r8d               # h
    # e = &constants[op1].str_switch.entries[((h^addend)&mask)*12]
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   8(%rbx), %edx                      # table idx (op1)
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # &constants[op1]
    mov    %rdi, %r10                          # r10 = c (r13 = dispatch table: keep)
    movl   8(%r10), %r9d                       # mask
    movl   12(%r10), %r11d                     # addend
    xor    %r11d, %r8d
    and    %r9d, %r8d                         # idx
    mov    24(%r10), %rdi                      # entries
    mov    %r8d, %eax
    imul   $12, %eax, %eax                     # idx * 12 (sign-extended below)
    movslq %eax, %rax
    add    %rax, %rdi                          # e (rdi kept from here)
    cmpl   $0, 4(%rdi)                         # e->target >= 0?
    jl     .Lsws_default
    movl   (%rdi), %r9d                        # e->hash
    movl   STR_hash(%r12), %r11d               # h again
    cmpl   %r9d, %r11d
    jne    .Lsws_default                       # hash differs
    movslq 4(%rdi), %rdx                       # rdx = e->target, saved before idx math
    # cs = constants[e->case_const_idx].cached_str (rax/rcx/rdx scratch)
    movslq 8(%rdi), %rax                       # case_const_idx (rdx now holds target)
    mov    VM_chunk(%r14), %rcx
    mov    CHUNK_constants(%rcx), %rcx
    imul   $48, %rax, %rax
    add    %rax, %rcx                          # &constants[case_idx]
    mov    40(%rcx), %r11                      # r11 = cs
    cmp    %r11, %r12
    je     .Lsws_match                         # identity
    movl   STR_length(%r11), %r9d
    cmpl   STR_length(%r12), %r9d
    jne    .Lsws_default                       # length differs
    # content compare in qword chunks (e->target saved in rdx)
    movl   STR_length(%r12), %ecx              # len (r9d already held it)
    test   %ecx, %ecx
    jz     .Lsws_match                         # both empty: match
    cmp    $8, %ecx
    ja     3f
    # 1..8: one qword, garbage tail masked away
    mov    STR_chars(%r12), %rax               # subject's first 8 bytes
    xor    STR_chars(%r11), %rax               # diff; garbage in low bytes
    shl    $3, %ecx                            # 8*len
    neg    %ecx
    add    $64, %ecx                           # cl = 64 - 8*len
    shl    %cl, %rax                           # garbage shifts out the top
    jne    .Lsws_default                       # differs: default
    jmp    .Lsws_match
3:  cmp    $16, %ecx
    ja     4f
    # 9..16: first and last qword, both fully in bounds
    mov    STR_chars(%r12), %rax
    cmp    STR_chars(%r11), %rax
    jne    .Lsws_default
    mov    (STR_CHARS-8)(%r12,%rcx), %rax      # last qword of subject
    cmp    (STR_CHARS-8)(%r11,%rcx), %rax      # last qword of case
    jne    .Lsws_default
    jmp    .Lsws_match
4:  # longer: CC(memcmp) with the live scratch registers spilled
    push   %r12
    push   %r10
    push   %rdx                                # e->target
    sub    $8, %rsp                            # align the libc call
    lea    STR_chars(%r12), %rdi
    lea    STR_chars(%r11), %rsi
    movl   STR_length(%r12), %edx
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(memcmp)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %rdx
    pop    %r10
    pop    %r12
    movabs $QNAN_BITS, %rsi                    # restore the kernel constant
    test   %eax, %eax
    jne    .Lsws_default                       # differs: default
    jmp    .Lsws_match
.Lsws_match:
    # rdx = e->target
    shl    $4, %rdx
    lea    (%rbp,%rdx), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Lsws_default:
    # jump to c->str_switch.default_pc; reload c (r10 dead on early bails / after CC(memcmp))
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   8(%rbx), %edx                      # table idx (op1)
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # c
    movslq 20(%rdi), %rdx                      # default_pc
    shl    $4, %rdx
    lea    (%rbp,%rdx), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

# OP_SWITCH_NUM (43)
    .p2align 4
.Lop_switch_num:
    movl   4(%rbx), %ecx                      # subj reg (op0)
    mov    (%r15,%rcx,8), %rax                # subj value
    mov    %rsi, %r11
    mov    %rax, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    je     .Lswn_default                      # tagged: default
    movabs $0x7FF0000000000000, %r11
    mov    %rax, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    2f                                  # ordinary finite number
    # exponent all ones: infinity stays a valid switch subject
    movabs $0x000FFFFFFFFFFFFF, %r9
    and    %r9, %rax
    jnz    .Lswn_default                       # nan: default
2:  movabs $0x8000000000000000, %r11
    cmp    %r11, %rax
    jne    1f
    xor    %eax, %eax                          # -0.0 -> +0.0
1:  mov    %rax, %r12                          # r12 = canonical bits
    mov    %rax, %r8                           # kept whole: the FNV shift below
                                               # only consumes r12's low half
    # FNV-1a
    mov    $2166136261, %r10d
    mov    %r12d, %r9d
    xor    %r9d, %r10d
    imul   $16777619, %r10d, %r10d
    shr    $32, %r12
    xor    %r12d, %r10d
    imul   $16777619, %r10d, %r10d
    # avalanche
    mov    %r10d, %r9d
    shr    $15, %r9d
    xor    %r9d, %r10d
    imul   $2246822519, %r10d, %r10d
    mov    %r10d, %r9d
    shr    $13, %r9d
    xor    %r9d, %r10d                         # r10d = final h
    # constants table
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   8(%rbx), %edx                      # table idx (op1)
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # c
    movl   8(%rdi), %r9d                       # mask
    movl   12(%rdi), %r11d                     # addend
    xor    %r11d, %r10d
    and    %r9d, %r10d                         # idx
    mov    24(%rdi), %rdi                      # entries
    mov    %r10, %r9
    shl    $4, %r9                             # idx * 16
    add    %r9, %rdi                           # e
    cmpl   $0, 8(%rdi)
    jl     .Lswn_default                       # empty slot
    mov    (%rdi), %r9                         # e->bits
    cmp    %r9, %r8                           # canonical bits kept in r8
    jne    .Lswn_default                       # bits differ
    # match: jump to e->target
    movslq 8(%rdi), %r9
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)
.Lswn_default:
    # jump to c->num_switch.default_pc — reload c
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   8(%rbx), %edx                      # table idx (op1)
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # c
    movslq 20(%rdi), %r9                       # default_pc
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

# OP_CMP_EQ (44) / OP_CMP_NEQ (45)
    .p2align 4
.Lop_cmp_eq:
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l
    mov    (%r15,%rdx,8), %rcx                # r
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lceq_num                           # both plain numbers
    # one or both tagged:
    cmp    %rax, %rcx
    jne    .Lceq_content                        # bits differ: content comparison
    # identical tagged bits
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $6, %r10d
    je     .Lceq_false                         # tagged NaN: never equal
    jmp    .Lceq_true                          # none==none, string ptr eq, etc.
.Lceq_content:
    # bits differ with at least one tagged operand
    movabs $TAG_NONE_ENC, %r8
    cmp    %r8, %rax
    je     .Lceq_false                       # l is none, r is not
    cmp    %r8, %rcx
    je     .Lceq_false                       # r is none, l is not
    mov    %rsi, %r8
    mov    %rax, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Lceq_false                       # l plain: uncovered pair
    mov    %rcx, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Lceq_false                       # r plain: uncovered pair
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d                         # ltag
    mov    %rcx, %r11
    shr    $48, %r11
    and    $7, %r11d                         # rtag
    cmp    %r10d, %r11d
    jne    .Lceq_false                       # different tags: false
    cmpl   $3, %r10d
    je     .Lceq_str                         # string/string: content
    cmpl   $4, %r10d
    je     .Lceq_tab                         # table/table: content
    jmp    .Lceq_false                       # bool true/false, distinct
                                             # functions, nan payloads: false
.Lceq_str:
    call   .Lstr_eq
    jne    .Lceq_false                       # content differs
    jmp    .Lceq_true                        # content equal
.Lceq_tab:
    call   .Ltable_eq
    jne    .Lceq_false                        # content differs
    jmp    .Lceq_true                         # content equal
.Lceq_num:
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0
    jp     .Lceq_false                         # nan == -> false
    jne    .Lceq_false
    jmp    .Lceq_true
.Lceq_true:
    movabs $TAG_BOOL_ENC, %r12
    or     $1, %r12                            # MAKE_BOOL(true)
    jmp    .Lceq_store
.Lceq_false:
    movabs $TAG_BOOL_ENC, %r12                 # MAKE_BOOL(false)
.Lceq_store:
    movl   4(%rbx), %r9d                       # dest
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                        # old
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    call   .Ldec_ref
1:  mov    %r12, (%r15,%r9,8)
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

    .p2align 4
.Lop_cmp_neq:
    movl   8(%rbx), %ecx
    movl   12(%rbx), %edx
    mov    (%r15,%rcx,8), %rax                 # l
    mov    (%r15,%rdx,8), %rcx                 # r
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lcneq_num                          # both plain numbers
    cmp    %rax, %rcx
    jne    .Lcneq_content                      # bits differ: content comparison
    # identical tagged bits: the NaN value still compares unequal; the other
    # tagged values are equal to themselves, so neq is false
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $6, %r10d
    je     .Lcneq_true                         # tagged NaN: neq true
    jmp    .Lcneq_false
.Lcneq_content:
    # bits differ with at least one tagged operand
    movabs $TAG_NONE_ENC, %r8
    cmp    %r8, %rax
    je     .Lcneq_true                       # l is none, r is not: neq
    cmp    %r8, %rcx
    je     .Lcneq_true                       # r is none, l is not: neq
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d                         # ltag (garbage when l plain: see below)
    mov    %rsi, %r8
    mov    %rax, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Lcneq_true                       # l plain: uncovered -> neq
    mov    %rcx, %r9
    and    %r8, %r9
    cmp    %r8, %r9
    jne    .Lcneq_true                       # r plain: uncovered -> neq
    mov    %rcx, %r11
    shr    $48, %r11
    and    $7, %r11d                         # rtag
    cmp    %r10d, %r11d
    jne    .Lcneq_true                       # different tags: uncovered -> neq
    cmpl   $3, %r10d
    je     .Lcneq_str                        # string/string: content
    cmpl   $4, %r10d
    je     .Lcneq_tab                        # table/table: content
    jmp    .Lcneq_true                       # bool true/false, functions, nan: neq
.Lcneq_str:
    call   .Lstr_eq
    jne    .Lcneq_true                       # contents differ -> neq true
    jmp    .Lcneq_false                      # equal -> neq false
.Lcneq_tab:
    call   .Ltable_eq
    jne    .Lcneq_true                       # contents differ -> neq true
    jmp    .Lcneq_false                      # equal -> neq false
.Lcneq_num:
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0
    jp     .Lcneq_true                         # nan != -> true
    jne    .Lcneq_true
    jmp    .Lcneq_false
.Lcneq_true:
    movabs $TAG_BOOL_ENC, %r12
    or     $1, %r12
    jmp    .Lcneq_store
.Lcneq_false:
    movabs $TAG_BOOL_ENC, %r12
.Lcneq_store:
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    call   .Ldec_ref
1:  mov    %r12, (%r15,%r9,8)
    add    $16, %rbx
    mov    (%rbx), %eax
    jmp    *(%r13,%rax,8)

    CMPV_NAN cmp_eq_num,  sete,  setnp, and   # equal && ordered
    CMPV_NAN cmp_neq_num, setne, setp,  or    # neq || unordered
    CMPV cmp_lt,  seta,  1
    CMPV cmp_gt,  seta,  0
    CMPV cmp_lte, setae, 1
    CMPV cmp_gte, setae, 0

# OP_FOR_INIT (52)
    .p2align 4
.Lop_for_init:
    call   .Lfor_flush                     # outer loop's cached index must be
    # published before the push: the inner frame takes over iterator_top
    movl   4(%rbx), %r9d                    # var_reg
    movl   8(%rbx), %ecx                    # end_reg
    movl   12(%rbx), %edx                   # step_reg
    mov    VM_iterator_depth(%r14), %eax
    add    $1, %eax
    mov    %eax, VM_iterator_depth(%r14)
    cmpl   $1024, %eax                      # VM_MAX_ITER_STACK
    jae    .Lfor_init_overflow
    mov    VM_iterator_stack(%r14), %rdi    # foriter* base (QNAN rsi kept)
    lea    (%rax,%rax,2), %rax              # depth * 3 (three doubles per frame)
    lea    (%rdi,%rax,8), %rdi              # &iterator_stack[depth]
    mov    (%r15,%r9,8), %r8                # vstart
    mov    (%r15,%rcx,8), %rcx              # vend
    mov    (%r15,%rdx,8), %rdx              # vstep
    # any of the three tagged? test each operand separately
    mov    %rsi, %r11                       # QNAN_BITS
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    je     .Lfor_init_nonnum                # start tagged
    mov    %rcx, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    je     .Lfor_init_nonnum                # end tagged
    mov    %rdx, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    je     .Lfor_init_nonnum                # step tagged
    vmovq  %r8, %xmm0
    vmovq  %rcx, %xmm1
    vmovq  %rdx, %xmm2
    vmovq  %xmm0, (%rdi)                    # foriter.index
    vmovq  %xmm1, 8(%rdi)                   # .end
    vmovq  %xmm2, 16(%rdi)                  # .step
    mov    %rdi, VM_iterator_top(%r14)      # publish the new active frame
    NEXTI
.Lfor_init_nonnum:
    pxor   %xmm0, %xmm0
    vmovq  %xmm0, (%rdi)
    vmovq  %xmm0, 8(%rdi)
    vmovq  %xmm0, 16(%rdi)
    mov    %rdi, VM_iterator_top(%r14)      # publish the new active frame
    NEXTI
.Lfor_init_overflow:
    subl   $1, VM_iterator_depth(%r14)
    subq   $24, VM_iterator_top(%r14)      # keep the cached frame in step
    jmp    asm_kernel_done

# FOR_NEXT (53)
    FORCOND for_next, NEXTI, jump_op1
# FOR_NEXT_LOOP (54)
    FORCOND for_next_loop, jump_op1, NEXTI

# OP_TABLE_ITER_INIT (55)
    .p2align 4
.Lop_table_iter_init:
    movl   VM_table_iter_depth(%r14), %eax
    leal   1(%eax), %edx
    cmpl   $1024, %edx                        # VM_MAX_ITER_STACK (unsigned)
    jae    .Ltin_bail                         # overflow: C error path
    movl   %edx, VM_table_iter_depth(%r14)
    movl   4(%rbx), %ecx                      # table reg
    mov    (%r15,%rcx,8), %rax                # table value
    mov    %rax, %r10                         # keep original bits in r10
    mov    %rsi, %r11
    and    %r11, %r10                         # r10 = val & QNAN
    cmp    %r11, %r10
    jne    1f                                 # not tagged: empty iter
    shr    $48, %rax                          # tag from ORIGINAL bits (rax intact path)
    and    $7, %eax
    cmp    $4, %eax
    jne    1f                                  # not table: empty iter
    # rebuild pointer: rax currently holds tag bits; re-read value
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax                # table value (fresh)
    movabs $PTR_MASK, %r10
    and    %r10, %rax                         # t
    mov    VM_table_iters(%r14), %rdi
    movl   VM_table_iter_depth(%r14), %edx
    movslq %edx, %rdx
    shl    $5, %rdx
    add    %rdx, %rdi                         # iter
    mov    %rax, TI_table(%rdi)
    movl   $0, TI_array_index(%rdi)
    movl   $0, TI_bucket_index(%rdi)
    movq   $0, TI_current_entry(%rdi)
    mov    TBL_generation(%rax), %eax
    mov    %eax, TI_start_gen(%rdi)
    NEXTI
1:  # empty iterator
    mov    VM_table_iters(%r14), %rdi
    movl   VM_table_iter_depth(%r14), %edx
    movslq %edx, %rdx
    shl    $5, %rdx
    add    %rdx, %rdi
    movq   $0, TI_table(%rdi)
    movl   $0, TI_array_index(%rdi)
    movl   $0, TI_bucket_index(%rdi)
    movq   $0, TI_current_entry(%rdi)
    NEXTI
.Ltin_bail:
    jmp    asm_kernel_done

    .p2align 4
.Lop_table_iter_next:
    TRY_JIT_LOOP table_iter_next
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax                          # iter
    mov    TI_table(%rax), %r10                # t
    testq  %r10, %r10
    je     .Ltin_exit                          # empty: pop + exit
    # generation guard
    mov    TBL_generation(%r10), %ecx
    cmp    TI_start_gen(%rax), %ecx
    jne    .Ltin_exit                          # mutated: pop + exit
    # array part loop
    movl   TI_array_index(%rax), %ecx
    cmpl   TBL_array_count(%r10), %ecx
    jae    .Ltin_hash                          # exhausted: C
    # idx = array_index++
    leal   1(%ecx), %edx
    movl   %edx, TI_array_index(%rax)
    mov    TBL_array_part(%r10), %rdi
    mov    (%rdi,%rcx,8), %r12                 # candidate value
    # NONE slot? (bits == TAG_NONE_ENC)
    movabs $TAG_NONE_ENC, %r11
    cmp    %r11, %r12
    je     .Ltin_next_slot                     # skip hole
    # publish into regs[op0]: release the old value BEFORE the store — r8 is
    # volatile across .Linc_ref, and a post-store re-read would decref the
    # freshly published candidate instead of the value it replaced
    movl   4(%rbx), %ecx                       # var reg
    mov    (%r15,%rcx,8), %r8                  # old
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r8, %rdi
    call   .Ldec_ref
1:  movl   4(%rbx), %ecx                       # var reg reload after the call
    mov    %r12, (%r15,%rcx,8)                 # slot = candidate value
    # val tagged? incref
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r12, %rdi
    call   .Linc_ref
2:  NEXTI
.Ltin_next_slot:
    # advance array_index past a hole: loop back to the array-part check
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax
    mov    TI_table(%rax), %r10
    mov    TBL_generation(%r10), %ecx
    cmp    TI_start_gen(%rax), %ecx
    jne    .Ltin_exit
    movl   TI_array_index(%rax), %ecx
    cmpl   TBL_array_count(%r10), %ecx
    jae    .Ltin_hash
    leal   1(%ecx), %edx
    movl   %edx, TI_array_index(%rax)
    mov    TBL_array_part(%r10), %rdi
    mov    (%rdi,%rcx,8), %r12
    movabs $TAG_NONE_ENC, %r11
    cmp    %r11, %r12
    je     .Ltin_next_slot
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r8                  # old: release BEFORE the store
    mov    %rsi, %r11                          # (a re-read after it would see
    mov    %r8, %r10                           #  the new candidate instead)
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r8, %rdi
    call   .Ldec_ref
1:  movl   4(%rbx), %ecx                       # var reg reload after the call
    mov    %r12, (%r15,%rcx,8)                 # slot = candidate value
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r12, %rdi
    call   .Linc_ref
2:  NEXTI
.Ltin_exit:
    # pop iterator frame and jump to exit_addr (op2)
    subl   $1, VM_table_iter_depth(%r14)
    movl   12(%rbx), %ecx                      # exit addr
    shl    $4, %ecx
    lea    (%rbp,%rcx), %rbx                   # code base cached in rbp
    mov    (%rbx), %eax                # dispatch from the jump target
    jmp    *(%r13,%rax,8)
.Ltin_hash:
    # hash part: the same bucket-walk the c handler runs
    mov    TBL_entries(%r10), %r11
    test   %r11, %r11
    jz     .Ltin_exit                          # no hash part: pop + exit
.Ltin_hloop:
    movl   TI_bucket_index(%rax), %ecx         # while (bi < cap || ce)
    cmpl   TBL_capacity(%r10), %ecx
    jl     .Ltin_hbody
    cmpq   $0, TI_current_entry(%rax)
    jne    .Ltin_hbody
    jmp    .Ltin_exit                          # scan finished: pop + exit
.Ltin_hbody:
    cmpq   $0, TI_current_entry(%rax)
    jne    .Ltin_hyield
    mov    (%r11,%rcx,8), %r8                  # ce = entries[bi]
    mov    %r8, TI_current_entry(%rax)
    incl   TI_bucket_index(%rax)               # bi++
    jmp    .Ltin_hloop
.Ltin_hyield:
    mov    TI_current_entry(%rax), %r11        # entry
    mov    TE_next(%r11), %r8
    mov    %r8, TI_current_entry(%rax)         # advance the chain cursor
    mov    TE_value(%r11), %r12                # value in r12: survives helpers
    mov    %rsi, %r10                          # t is dead from here on
    mov    %r12, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f                                  # plain value: no incref
    mov    %r12, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  movl   4(%rbx), %ecx                       # var reg
    mov    (%r15,%rcx,8), %r8                  # old
    mov    %rsi, %r10
    mov    %r8, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f                                  # old plain: no decref
    mov    %r8, %rdi                           # the test clobbered rdi: reload
    call   .Ldec_ref
    movl   4(%rbx), %ecx                       # var reg reload
2:  mov    %r12, (%r15,%rcx,8)
    NEXTI

# OP_TABLE_ITER_NEXT_KV (59) — "for k, v in table": key into op0, value into op1
    .p2align 4
.Lop_table_iter_next_kv:
    TRY_JIT_LOOP table_iter_next_kv
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax                          # iter
    mov    TI_table(%rax), %r10                # t
    testq  %r10, %r10
    je     .Ltkv_exit                         # empty: pop + exit
    # generation guard
    mov    TBL_generation(%r10), %ecx
    cmp    TI_start_gen(%rax), %ecx
    jne    .Ltkv_exit                         # mutated: pop + exit
    # array part loop
    movl   TI_array_index(%rax), %ecx
    cmpl   TBL_array_count(%r10), %ecx
    jae    .Ltkv_hash                         # exhausted: hash part
    # idx = array_index++
    leal   1(%ecx), %edx
    movl   %edx, TI_array_index(%rax)
    mov    TBL_array_part(%r10), %rdi
    mov    (%rdi,%rcx,8), %r12                 # candidate value
    # NONE slot? (bits == TAG_NONE_ENC)
    movabs $TAG_NONE_ENC, %r11
    cmp    %r11, %r12
    je     .Ltkv_next_slot                    # skip hole
    # publish key = idx + 1 (1-based) into regs[op0]: a plain double, no refcount,
    # but the old key in the register may be a tagged value: release it first
    vcvtsi2sd %ecx, %xmm0, %xmm0               # xmm0 = (double)(idx)
    movl   4(%rbx), %ecx                      # key reg
    mov    (%r15,%rcx,8), %r8                 # old key
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f                                  # old key plain: no decref
    call   .Ldec_ref
    movl   4(%rbx), %ecx                       # key reg reload after the call
1:  vaddsd .Lone(%rip), %xmm0, %xmm0          # xmm0 = (double)(idx + 1)
    vmovq  %xmm0, %r8                         # raw double bits of the key
    mov    %r8, (%r15,%rcx,8)                 # store the key
    # publish value into regs[op1]: release the old BEFORE the store
    movl   8(%rbx), %ecx                      # var (value) reg
    mov    (%r15,%rcx,8), %r8                 # old value
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f
    call   .Ldec_ref
    movl   8(%rbx), %ecx                       # value reg reload after the call
1:  mov    %r12, (%r15,%rcx,8)                # slot = candidate value
    # value tagged? incref
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  NEXTI
.Ltkv_next_slot:
    # advance array_index past a hole: loop back to the array-part check
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax
    mov    TI_table(%rax), %r10
    mov    TBL_generation(%r10), %ecx
    cmp    TI_start_gen(%rax), %ecx
    jne    .Ltkv_exit
    movl   TI_array_index(%rax), %ecx
    cmpl   TBL_array_count(%r10), %ecx
    jae    .Ltkv_hash
    leal   1(%ecx), %edx
    movl   %edx, TI_array_index(%rax)
    mov    TBL_array_part(%r10), %rdi
    mov    (%rdi,%rcx,8), %r12
    movabs $TAG_NONE_ENC, %r11
    cmp    %r11, %r12
    je     .Ltkv_next_slot
    # occupied slot after a hole: re-run the main array publish path
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax
    mov    TI_array_index(%rax), %ecx
    vcvtsi2sd %ecx, %xmm0, %xmm0
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r8
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f
    call   .Ldec_ref
    movl   4(%rbx), %ecx
1:  vaddsd .Lone(%rip), %xmm0, %xmm0
    vmovq  %xmm0, %r8
    mov    %r8, (%r15,%rcx,8)
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %r8
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f
    call   .Ldec_ref
    movl   8(%rbx), %ecx
1:  mov    %r12, (%r15,%rcx,8)
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  NEXTI
.Ltkv_hash:
    # hash part: the same bucket-walk the c handler runs, yielding key + value
    mov    TBL_entries(%r10), %r11
    test   %r11, %r11
    jz     .Ltkv_exit                          # no hash part: pop + exit
.Ltkv_hloop:
    movl   TI_bucket_index(%rax), %ecx         # while (bi < cap || ce)
    cmpl   TBL_capacity(%r10), %ecx
    jl     .Ltkv_hbody
    cmpq   $0, TI_current_entry(%rax)
    jne    .Ltkv_hbody
    jmp    .Ltkv_exit                          # scan finished: pop + exit
.Ltkv_hbody:
    cmpq   $0, TI_current_entry(%rax)
    jne    .Ltkv_hyield
    mov    (%r11,%rcx,8), %r8                  # ce = entries[bi]
    mov    %r8, TI_current_entry(%rax)
    incl   TI_bucket_index(%rax)               # bi++
    jmp    .Ltkv_hloop
.Ltkv_hyield:
    mov    TI_current_entry(%rax), %r11        # entry
    mov    TE_next(%r11), %r8
    mov    %r8, TI_current_entry(%rax)         # advance the chain cursor
    mov    TE_key(%r11), %r9                   # string key in r9: survives helpers
    mov    TE_value(%r11), %r12                # value in r12: survives helpers
    mov    %rsi, %r10                          # t is dead from here on
    # publish key into regs[op0]: string keys are tagged, incref the new key first
    mov    %r9, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f                                  # plain key: no incref (defensive)
    mov    %r9, %rdi                           # the test clobbered rdi: reload
    call   .Linc_ref
1:  movl   4(%rbx), %ecx                       # key reg
    mov    (%r15,%rcx,8), %r8                  # old key
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    2f                                  # old key plain: no decref
    mov    %r8, %rdi                           # the test clobbered rdi: reload
    call   .Ldec_ref
    movl   4(%rbx), %ecx                       # key reg reload after the call
2:  mov    %r9, (%r15,%rcx,8)                   # slot = string key
    # publish value into regs[op1]
    mov    %r12, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f                                  # plain value: no incref
    mov    %r12, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  movl   8(%rbx), %ecx                       # var (value) reg
    mov    (%r15,%rcx,8), %r8                  # old value
    mov    %rsi, %r11
    mov    %r8, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    2f                                  # old plain: no decref
    mov    %r8, %rdi                           # the test clobbered rdi: reload
    call   .Ldec_ref
    movl   8(%rbx), %ecx                       # var reg reload after the call
2:  mov    %r12, (%r15,%rcx,8)                 # slot = value
    NEXTI
.Ltkv_exit:
    # pop iterator frame and jump to exit_addr (op2)
    subl   $1, VM_table_iter_depth(%r14)
    movl   12(%rbx), %ecx                      # exit addr
    shl    $4, %ecx
    lea    (%rbp,%rcx), %rbx                   # code base cached in rbp
    mov    (%rbx), %eax                # dispatch from the jump target
    jmp    *(%r13,%rax,8)
# OP_POP_ITER (58) / OP_POP_TABLE_ITER (59)
    .p2align 4
.Lop_pop_iter:
    movb   $0, VM_asm_for_flags(%r14)      # popped frame: cached copy dies
    movl   VM_iterator_depth(%r14), %eax
    testl  %eax, %eax
    js     1f                              # negative: nothing to pop (c semantics)
    subl   $1, %eax                        # depth >= 0: pop the frame
    movl   %eax, VM_iterator_depth(%r14)
    subq   $24, VM_iterator_top(%r14)      # keep the cached frame in step
1:  NEXTI

    .p2align 4
.Lop_pop_table_iter:
    movl   VM_table_iter_depth(%r14), %eax
    testl  %eax, %eax
    jns    1f
    subl   $1, %eax
    movl   %eax, VM_table_iter_depth(%r14)
1:  NEXTI

# OP_TABLE_GET (59)
    .p2align 4
.Lop_table_get:
    movl   4(%rbx), %r9d                        # dest
    movl   8(%rbx), %ecx                        # table reg
    movl   12(%rbx), %edx                       # key reg
    mov    (%r15,%rcx,8), %rdi                  # table val
    mov    %rsi, %r10
    mov    %rdi, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    .Ltg_none                            # not tagged -> NONE
    shr    $48, %rdi
    and    $7, %edi
    cmp    $4, %edi
    jne    .Ltg_none                            # not table -> NONE
    mov    (%r15,%rcx,8), %rdi
    movabs $PTR_MASK, %r10
    and    %r10, %rdi                           # rdi = Table*
    mov    (%r15,%rdx,8), %r12                  # r12 = key Value
    # IS_NUMBER(key)?
    mov    %rsi, %r10
    mov    %r12, %rax
    and    %r10, %rax
    cmp    %r10, %rax
    je     .Ltg_hash                             # tagged key -> hash walk
    # array part fast path: num in [1, 2^31-1], whole, in range
    vmovq  %r12, %xmm0
    cvttsd2si %xmm0, %rax                        # (int)num (trunc)
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Ltg_hash                             # not whole -> hash walk
    jp     .Ltg_hash                             # nan key -> hash walk
    test   %rax, %rax
    jle    .Ltg_hash                             # num < 1 -> hash walk
    cmp    $0x7FFFFFFF, %rax
    jg     .Ltg_hash                             # num > 2^31-1 -> hash walk
    lea    -1(%rax), %r8                         # idx0
    cmp    TBL_array_count(%rdi), %r8d
    jge    .Ltg_hash                             # idx >= array_count -> hash
    mov    TBL_array_part(%rdi), %r11
    test   %r11, %r11
    jz     .Ltg_hash                             # no array part -> hash
    mov    (%r11,%r8,8), %r12                    # val = array_part[idx] (r12 survives helpers)
    movabs $TAG_NONE_ENC, %r10
    cmp    %r10, %r12
    je     .Ltg_hash                             # empty slot -> hash walk
    # hit: incref if tagged, then store
    mov    %rsi, %r10
    mov    %r12, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    .Ltg_store
    mov    %r12, %rdi
    call   .Linc_ref
    jmp    .Ltg_store
.Ltg_hash:
    mov    TBL_entries(%rdi), %r11
    test   %r11, %r11
    jz     .Ltg_n1                              # no hash part -> miss NONE
    # hash_value_key inline
    mov    %rsi, %r10
    mov    %r12, %rax
    and    %r10, %rax
    cmp    %r10, %rax
    jne    .Ltg_numhash                         # plain number -> fnv
    # string key: lazy djb2
    mov    %r12, %rcx
    shr    $48, %rcx
    and    $7, %ecx
    cmp    $3, %ecx
    je     .Ltg_strhash
    xor    %eax, %eax                           # unhashable tag: hash = 0
    jmp    .Ltg_walk
.Ltg_strhash:
    mov    %r12, %r8
    movabs $PTR_MASK, %r10
    and    %r10, %r8                            # stringobject*
    movzbl STR_hash_computed(%r8), %eax
    testl  %eax, %eax
    jnz    1f
    # lazy djb2: h = h*33 + c, unrolled four bytes at a time
    mov    $5381, %ecx                         # h
    movl   STR_length(%r8), %edx               # len
    xor    %r9d, %r9d                          # i
    lea    STR_chars(%r8), %r10
2:  mov    %edx, %eax                          # len - i >= 4?
    sub    %r9d, %eax
    cmp    $4, %eax
    jl     3f
    movzbl (%r10,%r9,1), %r11d                 # c0
    imul   $35937, %r11d, %r11d                # c0 * 33^3
    movzbl 1(%r10,%r9,1), %eax                 # c1
    imul   $1089, %eax, %eax                   # c1 * 33^2
    add    %eax, %r11d
    movzbl 2(%r10,%r9,1), %eax                 # c2
    imul   $33, %eax, %eax                     # c2 * 33
    add    %eax, %r11d
    movzbl 3(%r10,%r9,1), %eax                 # c3
    add    %eax, %r11d                         # r11d = c0*35937+c1*1089+c2*33+c3
    imul   $1185921, %ecx, %eax                # h * 33^4
    add    %r11d, %eax
    mov    %eax, %ecx                          # h = group hash
    add    $4, %r9d
    jmp    2b
3:  cmpl   %edx, %r9d                          # tail: up to three bytes
    jge    4f
    movzbl (%r10,%r9,1), %eax
    imul   $33, %ecx, %ecx                     # h = h*33 + c
    add    %eax, %ecx
    inc    %r9d
    jmp    3b
4:  movl   %ecx, STR_hash(%r8)
    movb   $1, STR_hash_computed(%r8)
    mov    %ecx, %eax
1:  movl   STR_hash(%r8), %eax                 # hash
    jmp    .Ltg_walk
.Ltg_numhash:
    # fnv over the double bits; -0.0 normalizes to +0.0 by the add
    movabs $2166136261, %rax                    # fnv basis
    vmovq  %r12, %xmm0
    xorpd  %xmm1, %xmm1
    addsd  %xmm1, %xmm0                         # num + 0.0 kills -0.0 sign
    vmovq  %xmm0, %r12                          # re-read normalized bits
    mov    %r12, %rdx
    mov    %r12, %rcx
    shr    $32, %rdx                            # high 32
    mov    %rax, %r11                           # h
    xor    %ecx, %r11d                          # h ^= low32
    imul   $16777619, %r11d, %r11d              # h *= prime
    xor    %edx, %r11d                          # h ^= high32
    imul   $16777619, %r11d, %r11d              # h *= prime
    mov    %r11d, %eax                          # hash
.Ltg_walk:
    mov    %eax, %r9d                           # hash (32-bit)

    mov    TBL_capacity(%rdi), %ecx             # capacity (pow2)
    dec    %ecx
    and    %ecx, %eax                           # index = hash & (cap-1)
    mov    TBL_entries(%rdi), %r11
    mov    (%r11,%rax,8), %r10                  # entry = entries[index]
    test   %r10, %r10
    jz     .Ltg_n2                              # empty bucket -> miss
.Ltg_chain:
    cmpl   %r9d, TE_hash(%r10)
    jne    .Ltg_next
.Ltg_keq:
    # key_equal(entry->key, key) inline
    mov    TE_key(%r10), %rax                   # a
    # NaN never equals: the tag test masks away the payload bits, matching the
    # c semantics for tagged NaN values of any sign/payload
    movabs $(QNAN_BITS | (7 << 48)), %r11
    movabs $TAG_NAN_ENC, %rdx
    mov    %rax, %rcx
    and    %r11, %rcx
    cmp    %rdx, %rcx
    je     .Ltg_next                            # a is a tagged NaN
    mov    %r12, %rcx
    and    %r11, %rcx
    cmp    %rdx, %rcx
    je     .Ltg_next                            # b is a tagged NaN
    # fast: bitwise equal (covers same-pointer strings & tagged pairs)
    cmp    %r12, %rax
    jne    .Ltg_b1
    # tagged: same object; plain: NaN self-compare comes back unordered
    mov    %rsi, %r11
    mov    %rax, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    je     .Ltg_hit
    vmovq  %rax, %xmm0
    vucomisd %xmm0, %xmm0
    jp     .Ltg_next
    jmp    .Ltg_hit
.Ltg_b1:
    # both strings? (a tagged string && b tagged string)
    mov    %rsi, %r11
    mov    %rax, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    .Ltg_justnum                         # a plain: b plain? numbers
    shr    $48, %rax
    and    $7, %eax
    cmp    $3, %eax
    jne    .Ltg_maybe_num                       # a not string -> other cmps
    # a is string; b must be string too
    mov    %r12, %rcx
    shr    $48, %rcx
    and    $7, %ecx
    cmp    $3, %ecx
    jne    .Ltg_next                            # string vs non-string
    mov    TE_key(%r10), %r8
    movabs $PTR_MASK, %r11
    and    %r11, %r8                            # sa
    mov    %r12, %rdx
    and    %r11, %rdx                           # sb
    movl   STR_length(%r8), %ecx
    cmpl   %ecx, STR_length(%rdx)
    jne    .Ltg_next                            # len differ
    # key compare: qword chunks inline, CC(memcmp) only for long keys
    test   %ecx, %ecx
    jz     .Ltg_hit                             # both empty keys: equal
    cmp    $8, %ecx
    ja     1f
    # 1..8 bytes: one qword, garbage tail masked off
    mov    STR_chars(%r8), %rax                 # first 8 bytes of sa
    xor    STR_chars(%rdx), %rax                # diff; garbage in the low bytes
    shl    $3, %ecx                             # 8*len
    neg    %ecx
    add    $64, %ecx                            # cl = 64 - 8*len
    shl    %cl, %rax                            # garbage shifts out the top
    jne    .Ltg_next                            # differs somewhere in [0,len)
    jmp    .Ltg_hit
1:  cmp    $16, %ecx
    ja     .Ltg_scmp_long                       # > 16: CC(memcmp)
    # 9..16: first and last qword, both fully in bounds
    mov    STR_chars(%r8), %rax
    cmp    STR_chars(%rdx), %rax
    jne    .Ltg_next
    mov    (STR_CHARS-8)(%r8,%rcx), %rax        # last qword of sa
    cmp    (STR_CHARS-8)(%rdx,%rcx), %rax       # last qword of sb
    jne    .Ltg_next
    jmp    .Ltg_hit
.Ltg_justnum:
    mov    %r12, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    je     .Ltg_next                            # b tagged: types differ
    # plain numbers: fp compare gives c == semantics (covers -0.0 vs +0.0)
    vmovq  %rax, %xmm0
    vmovq  %r12, %xmm1
    ucomisd %xmm1, %xmm0
    jp     .Ltg_next                            # NaN: never equal
    jne    .Ltg_next
    jmp    .Ltg_hit
.Ltg_maybe_num:
    # a tagged non-string; if b same-tag non-number: bitwise already false
    jmp    .Ltg_next
.Ltg_scmp_long:
    # key longer than sixteen bytes
    sub    $32, %rsp
    mov    %r9, 0(%rsp)                          # hash
    mov    %r10, 8(%rsp)                          # chain entry
    mov    %rsi, 16(%rsp)                         # kernel QNAN constant
    lea    STR_chars(%r8), %rdi                   # sa chars
    lea    STR_chars(%rdx), %rsi                  # sb chars
    mov    %ecx, %edx                             # len
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(memcmp)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    mov    0(%rsp), %r9
    mov    8(%rsp), %r10
    mov    16(%rsp), %rsi
    add    $32, %rsp
    test   %eax, %eax                            # zf=1 iff equal
    jne    .Ltg_next
    jmp    .Ltg_hit
.Ltg_next:
    mov    TE_next(%r10), %r10
    test   %r10, %r10
    jnz    .Ltg_chain
    jmp    .Ltg_n3                              # end of chain -> miss
.Ltg_hit:
    mov    %r10, %r8                            # save entry
    mov    TE_value(%r8), %r12                  # val in r12 (survives helpers)
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ltg_store                           # plain number: no incref
    mov    %r12, %rdi
    call   .Linc_ref
    jmp    .Ltg_store
.Ltg_n1:
.Ltg_n2:
.Ltg_n3:
.Ltg_none:
    movabs $TAG_NONE_ENC, %r12                  # val = NONE
.Ltg_store:
    # dest reg (r9d may be clobbered by helpers): reload
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %rdi                   # old — kept intact for dec_ref
    mov    %rdi, %r10                           # scratch: r10 is dead here
    and    %rsi, %r10                           # rsi = the mask itself: no copy
    cmp    %rsi, %r10
    jne    1f                                   # (old & QNAN) != QNAN: plain, skip
    call   .Ldec_ref
    movl   4(%rbx), %r9d                        # dest: reload after the call
1:  mov    %r12, (%r15,%r9,8)
    NEXTI

# OP_TABLE_GET_CONST (60)
    .p2align 4
.Lop_table_get_const:
    movl   4(%rbx), %r9d                       # dest
    movl   8(%rbx), %ecx                       # table reg
    movl   12(%rbx), %edx                      # key const idx
    mov    (%r15,%rcx,8), %rax                 # table value
    # table tag check
    mov    %rsi, %r10
    mov    %rax, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    .Ltgc_none                          # not tagged: result is none
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Ltgc_none                          # not table: result is none
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    mov    %rax, %r12                          # keep t in r12 (survives the helper)
    # key_str through the interned-string mirror
    mov    VM_const_str_cache(%r14), %r11
    test   %r11, %r11
    jz     1f
    mov    (%r11,%rdx,8), %r11                 # key_str
    test   %r11, %r11
    jnz    2f
1:  # mirror miss or unfilled: decode constants[key_idx].cached_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    CONST_cached_str(%rdi), %r11         # key_str
2:  # ic slot: pc = (ip - code) / 16; a null ic just skips the refill
    mov    VM_const_ic(%r14), %rdx
    xor    %r9, %r9                             # ic = NULL default (r9 carries it)
    test   %rdx, %rdx
    jz     .Ltgc_miss                          # no IC array at all: slow, no refill
    mov    VM_const_ic_cap(%r14), %ecx          # capacity
    mov    %rbx, %r8
    sub    %rbp, %r8
    sar    $4, %r8
    cmpl   %ecx, %r8d
    jae    .Ltgc_miss                          # pc out of IC range: slow, no refill
    imul   $TIC_SIZE, %r8, %r8
    add    %rdx, %r8                           # base + pc*TIC_SIZE
    mov    %r8, %r9                             # ic slot ptr
.Ltgc_check:
    # table/key/generation/entry still describe this exact lookup?
    mov    (%r9), %rcx
    cmp    %r12, %rcx
    jne    .Ltgc_miss
    mov    TIC_key(%r9), %rcx
    cmp    %r11, %rcx
    jne    .Ltgc_miss
    mov    TIC_generation(%r9), %ecx
    cmp    TBL_generation(%r12), %ecx
    jne    .Ltgc_miss
    mov    TIC_entry(%r9), %rcx
    test   %rcx, %rcx
    jz     .Ltgc_miss                          # cold slot: slow path refills it
    # hit: val = entry->value; incref when tagged
    mov    TE_value(%rcx), %rax
    mov    %rsi, %r10
    mov    %rax, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    1f
    mov    %rax, %rdi                          # the incref takes the value itself
    push   %rax
    push   %rcx
    call   .Linc_ref
    pop    %rcx
    pop    %rax
1:  jmp    .Ltgc_store
.Ltgc_miss:
    # inline-cache miss
    sub    $16, %rsp
    mov    %rsi, (%rsp)                        # home the QNAN constant
    mov    %r14, %rdi                          # vm
    mov    %r12, %rsi                          # table
    mov    %r11, %rdx                          # key_str
    mov    %r9, %rcx                           # ic (null when out of range)
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_asm_ic_get_slow)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                        # restore the kernel constant
    add    $16, %rsp
    # rax = value (already incref'd on hit)
.Ltgc_store:
    movl   4(%rbx), %r9d                       # dest (reload: volatile)
    mov    (%r15,%r9,8), %rdx                  # old
    mov    %rsi, %r10
    mov    %rdx, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f
    mov    %rax, %r12                          # the table pointer is dead here: use r12
    mov    %rdx, %rdi                          # the test clobbered rdi: reload
    call   .Ldec_ref                           # to carry the value across the decref
    mov    %r12, %rax
2:  mov    %rax, (%r15,%r9,8)
    NEXTI
.Ltgc_none:
    # not a table: the c handler answers none
    movl   4(%rbx), %r9d                       # dest
    mov    (%r15,%r9,8), %rdx                  # old
    mov    %rsi, %r10
    mov    %rdx, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    mov    %rdx, %rdi                          # the test clobbered rdi: reload
    call   .Ldec_ref
    movl   4(%rbx), %r9d                       # dest reload after the call
1:  movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI

# OP_TABLE_GET_INT (61)
    .p2align 4
.Lop_table_get_int:
    movl   4(%rbx), %r9d                      # dst
    movl   8(%rbx), %ecx                      # table reg
    movl   12(%rbx), %r8d                     # 1-based index
    mov    (%r15,%rcx,8), %rdi                # table value
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    asm_kernel_done                             # plain value: C handles it
    shr    $48, %rdi
    and    $7, %edi
    cmpl   $4, %edi                           # defensive tag check: a non-table
    jne    asm_kernel_done                             # tagged value must go to C
    movl   8(%rbx), %ecx                      # reload table reg
    mov    (%r15,%rcx,8), %rdi                # table value (fresh)
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                         # table* t
    mov    TBL_array_count(%rdi), %eax
    leal   -1(%r8), %r11d                     # idx0 = index - 1
    cmpl   %eax, %r11d
    jae    .Ltgi_none                         # idx0 >= count -> NONE
    mov    TBL_array_part(%rdi), %rdi
    mov    (%rdi,%r11,8), %r10                # val
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Ltgi_store                        # plain val: no incref
    mov    %r10, %rdi
    call   .Linc_ref                          # tagged val: incref
.Ltgi_store:
    mov    (%r15,%r9,8), %r11                 # old dest
    mov    %r10, (%r15,%r9,8)
    mov    %rsi, %rax
    mov    %r11, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                 # old plain: skip
    mov    %r11, %rdi
    call   .Ldec_ref
1:  NEXTI
.Ltgi_none:
    movabs $TAG_NONE_ENC, %r10                # out of range: NONE, no incref
    jmp    .Ltgi_store

# OP_TABLE_GET_NUM (62)
    .p2align 4
.Lop_table_get_num:
    movl   8(%rbx), %edx                      # table reg
    movl   12(%rbx), %r8d                     # key reg
    mov    (%r15,%rdx,8), %rax                # table_val
    # one-shot table test: every TAG_TABLE value has top16 == 0x7FFC.
    # narrower than c's IS_TABLE only for sign-bit-set patterns, and those
    # bail to c below — never a false positive.
    mov    %rax, %rdx
    shr    $48, %rdx
    cmpl   $0x7FFC, %edx                      # QNAN | TAG_TABLE(4)<<48
    jne    .Ltcgn_bail
    movabs $PTR_MASK, %r10
    and    %r10, %rax                         # t
    vmovq  (%r15,%r8,8), %xmm0                # num
    vcvttsd2si %xmm0, %r9d                    # (int)num, VEX form
    vxorpd %xmm1, %xmm1, %xmm1                # break the convert's merge dep
    vcvtsi2sdl %r9d, %xmm1, %xmm1             # (double)(int)num
    vucomisd %xmm1, %xmm0
    jne    .Ltcgn_bail                        # not whole: C
    subl   $1, %r9d                           # idx
    cmpl   TBL_array_count(%rax), %r9d
    jae    .Ltcgn_bail
    mov    TBL_array_part(%rax), %rdi         # one load, not load + reload
    test   %rdi, %rdi
    jz     .Ltcgn_bail
    mov    (%rdi,%r9,8), %r12                 # val
    mov    %r12, %r10
    and    %rsi, %r10                         # rsi is the mask itself
    cmp    %rsi, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  movl   4(%rbx), %ecx                      # dest reload
    mov    (%r15,%rcx,8), %r8                 # old dest
    mov    %r8, %r10
    and    %rsi, %r10
    cmp    %rsi, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   4(%rbx), %ecx                      # dest reload after dec
2:  mov    %r12, (%r15,%rcx,8)
    NEXTI
.Ltcgn_bail:
    jmp    asm_kernel_done

# OP_TABLE_GET_KEY_STR (63)
    .p2align 4
.Lop_get_key_str:
    sub    $112, %rsp
    movl   12(%rbx), %eax                   # packed operand
    mov    %eax, %r10d
    shr    $16, %r10d                       # prefix pool index
    and    $0xFFFF, %eax                    # number register
    mov    VM_const_str_cache(%r14), %rdx
    test   %rdx, %rdx
    jz     .Lgks_bail                       # no mirrors: c decodes the slow way
    mov    (%rdx,%r10,8), %r11              # interned prefix
    test   %r11, %r11
    jz     .Lgks_bail                       # not a string constant: c
    mov    %r11, 88(%rsp)                   # prefix stash for the c-call path
    mov    (%r15,%rax,8), %rax              # number bits
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %rax
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Lgks_bail                       # fractional: c formats via snprintf
    jp     .Lgks_bail                       # nan: c
    test   %rax, %rax
    js     .Lgks_bail                       # negative: c formats the sign
    movabs $0x1000000000000, %rcx           # whole-number cap
    cmp    %rcx, %rax
    jae    .Lgks_bail
    movl   STR_length(%r11), %r12d          # prefix length
    cmp    $48, %r12d
    ja     .Lgks_bail                       # oversized prefix: c
    # format the numeric tail backwards from the end of its scratch area
    # (before the prefix copy: the copy helper clobbers rax, which holds n).
    # divide by ten through the reciprocal multiply: ~3 cycles per digit
    # instead of the ~30 a hardware div costs
    lea    15(%rsp,%r12), %r9               # digits end = key + prefix_len + 15
    movabs $0xCCCCCCCCCCCCCCCD, %rcx        # ceil(2^67 / 10)
1:  mov    %rax, %r8                        # n
    mulq   %rcx                             # rdx:rax = n * magic
    shr    $3, %rdx                         # q = n / 10
    mov    %rdx, %rax                       # next n
    imul   $10, %rdx, %rdx                  # q * 10
    sub    %rdx, %r8                        # r = n - 10q (0..9)
    add    $48, %r8b                        # digit character
    dec    %r9
    mov    %r8b, (%r9)
    test   %rax, %rax
    jnz    1b
    # copy the prefix into the combined-key scratch inline
    cmp    $16, %r12d
    ja     7f
    cmp    $8, %r12d
    jb     8f
    mov    STR_chars(%r11), %rax            # first qword of the prefix
    mov    %rax, (%rsp)
    mov    (STR_CHARS-8)(%r11,%r12), %rax   # last qword of the prefix
    mov    %rax, -8(%rsp,%r12)
    jmp    9f
8:  # 1..7 byte prefix
    xor    %ecx, %ecx
1:  cmp    %r12d, %ecx
    jae    9f
    movzbl (STR_CHARS)(%r11,%rcx,1), %eax
    mov    %al, (%rsp,%rcx,1)
    inc    %ecx
    jmp    1b
7:  # long prefix: the copy helper
    lea    STR_chars(%r11), %rdx
    mov    %rsp, %rdi
    mov    %r12, %rcx
    call   .Lcon_memcpy
9:
    # slide the digits down so they sit flush behind the prefix
    lea    15(%rsp,%r12), %rax
    sub    %r9, %rax                        # nlen
    mov    %rax, 64(%rsp)                   # nlen stash for the c-call path
    lea    (%rsp,%r12), %r10
    mov    %r10, 104(%rsp)                  # tail stash = key + prefix_len
    lea    (%rsp,%r12), %r8                 # dst cursor
    lea    15(%rsp,%r12), %r10              # src-end sentinel
2:  cmp    %r10, %r9
    jge    3f
    movzbl (%r9), %eax
    mov    %al, (%r8)
    inc    %r9
    inc    %r8
    jmp    2b
3:  # total = dst cursor - keybuf
    mov    %r8, %r12
    sub    %rsp, %r12
    cmp    $16, %r12d
    ja     .Lgks_helper                     # too long for the inline compares
    # hash: the constant fill precomputed the prefix hash; continue over the digits
    mov    104(%rsp), %r9                   # hash start = digits behind the prefix
    mov    %r8, %r10                        # hash end
    movl   STR_hash(%r11), %r8d             # h
    # djb2 tail: h = h*33 + c, unrolled four bytes at a time (the four char
    # terms of a group are independent multiplies, only the h*33^4 term chains)
4:  mov    %r10, %rax
    sub    %r9, %rax
    cmp    $4, %rax
    jl     5f
    movzbl (%r9), %ecx
    imul   $35937, %ecx, %ecx               # c0 * 33^3
    movzbl 1(%r9), %eax
    imul   $1089, %eax, %eax                # c1 * 33^2
    add    %eax, %ecx
    movzbl 2(%r9), %eax
    imul   $33, %eax, %eax                  # c2 * 33
    add    %eax, %ecx
    movzbl 3(%r9), %eax
    add    %eax, %ecx                       # c3
    imul   $1185921, %r8d, %eax             # h * 33^4
    add    %ecx, %eax
    mov    %eax, %r8d
    add    $4, %r9
    jmp    4b
5:  cmp    %r10, %r9
    jge    6f
    movzbl (%r9), %eax
    imul   $33, %r8d, %r8d                  # h = h*33 + c
    add    %eax, %r8d
    inc    %r9
    jmp    5b
6:  # the slot must hold a table; anything else is a plain miss
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    .Lgks_store_none
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Lgks_store_none
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %rcx
    and    %rcx, %rax                       # t
    mov    TBL_entries(%rax), %r10          # bucket array
    test   %r10, %r10
    jz     .Lgks_store_none                 # no hash part: miss
    mov    TBL_capacity(%rax), %ecx
    dec    %ecx
    and    %r8d, %ecx                       # bucket index
    mov    (%r10,%rcx,8), %rdx              # e = bucket head
    test   %rdx, %rdx
    jz     .Lgks_store_none                 # empty bucket: miss
.Lgks_walk:
    cmpl   %r8d, TE_hash(%rdx)              # hash matches?
    jne    .Lgks_next
    mov    TE_key(%rdx), %rax
    movabs $PTR_MASK, %rcx
    and    %rcx, %rax                       # stored key string
    cmpl   %r12d, STR_length(%rax)          # same total length?
    jne    .Lgks_next
    cmp    $8, %r12d
    jb     .Lgks_cbytes                     # 1..7 bytes: byte loop
    mov    STR_chars(%rax), %rcx            # first qword of the stored key
    mov    (%rsp), %rdi                     # first qword of the scratch key
    cmp    %rcx, %rdi
    jne    .Lgks_next
    mov    -8(%rsp,%r12), %rcx              # last qword of the scratch key
    mov    (STR_CHARS-8)(%rax,%r12), %rdi   # last qword of the stored key
    cmp    %rcx, %rdi
    jne    .Lgks_next
    jmp    .Lgks_hit                        # 8..16 bytes: both qwords matched
.Lgks_cbytes:
    xor    %ecx, %ecx
5:  movzbl (%rsp,%rcx), %edi
    cmpb   %dil, (STR_CHARS)(%rax,%rcx,1)
    jne    .Lgks_next
    inc    %rcx
    cmp    %r12d, %ecx
    jb     5b
    jmp    .Lgks_hit
.Lgks_next:
    mov    TE_next(%rdx), %rdx
    test   %rdx, %rdx
    jz     .Lgks_store_none
    jmp    .Lgks_walk
.Lgks_hit:
    mov    TE_value(%rdx), %r12             # hit value
    mov    %rsi, %rcx
    mov    %r12, %rdi
    and    %rcx, %rdi
    cmp    %rcx, %rdi
    jne    1f
    mov    %r12, %rdi                       # the test clobbered rdi: reload
    call   .Linc_ref                        # the caller owns a new reference
1:  jmp    .Lgks_store
.Lgks_store_none:
    movabs $TAG_NONE_ENC, %r12              # miss result
.Lgks_store:
    movl   4(%rbx), %eax                    # dest register
    mov    (%r15,%rax,8), %rdi              # old value
    mov    %rsi, %rcx
    mov    %rdi, %rdx
    and    %rcx, %rdx
    cmp    %rcx, %rdx
    jne    1f
    call   .Ldec_ref
    movl   4(%rbx), %eax                    # dest reload (the helper clobbers rax)
1:  mov    %r12, (%r15,%rax,8)
    add    $112, %rsp
    NEXTI

# combined key longer than sixteen bytes: one c call with the scratch digits as the tail
.Lgks_helper:
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    .Lgks_store_none                 # not a table: miss
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Lgks_store_none
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                       # t
    movabs $TAG_NONE_ENC, %rdx
    mov    %rdx, 80(%rsp)                   # out defaults to none; set on hit
    mov    104(%rsp), %rdx                  # tail
    mov    64(%rsp), %rcx                   # nlen
    mov    %rax, %rdi                        # t
    mov    88(%rsp), %rsi                   # prefix (kernel QNAN reloaded after)
    lea    80(%rsp), %r8                    # &out
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(table_get_concat_key)
    movabs $QNAN_BITS, %rsi
    mov    80(%rsp), %r12
    movl   4(%rbx), %eax                    # dest
    mov    (%r15,%rax,8), %rdi              # old
    mov    %rsi, %rcx
    mov    %rdi, %rdx
    and    %rcx, %rdx
    cmp    %rcx, %rdx
    jne    1f
    call   .Ldec_ref
    movl   4(%rbx), %eax
1:  mov    %r12, (%r15,%rax,8)
    add    $112, %rsp
    NEXTI

.Lgks_bail:
    add    $112, %rsp
    jmp    asm_kernel_done

# OP_TABLE_SET (64)
    .p2align 4
.Lop_table_set:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %edx                      # key reg
    movl   12(%rbx), %r8d                     # val reg
    mov    (%r15,%rcx,8), %rax                # table_val
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lts_bail                           # not tagged: c error semantics
    mov    %rax, %rcx                          # tag extraction through a dead scratch
    shr    $48, %rcx
    and    $7, %ecx
    cmp    $4, %ecx
    jne    .Lts_bail                           # not a table
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    mov    (%r15,%rdx,8), %r12                 # key
    mov    %rsi, %r10
    mov    %r12, %r9
    and    %r10, %r9
    cmp    %r10, %r9
    je     .Lts_bail                           # tagged key: full c semantics
    vmovq  %r12, %xmm0
    cvttsd2si %xmm0, %r9d                      # (int)num
    vmovq  %r9, %xmm1
    cvtsi2sd %r9d, %xmm1
    vucomisd %xmm1, %xmm0
    jne    .Lts_bail                           # fractional: c
    jp     .Lts_bail                           # nan key: c
    test   %r9d, %r9d
    jle    .Lts_bail                           # < 1: c
    cmp    $0x7FFFFFFF, %r9d
    jg     .Lts_bail                           # > 2^31-1: c
    lea    -1(%r9), %ecx                       # idx0
    cmp    TBL_array_count(%rax), %ecx
    jge    .Lts_bail                           # beyond the extent: c handles gaps/growth
    cmpq   $0, TBL_array_part(%rax)
    je     .Lts_bail
    mov    TBL_array_part(%rax), %rdi
    mov    (%rdi,%rcx,8), %r12                 # old (r12 survives the helpers)
    mov    (%r15,%r8,8), %r10                  # val
    mov    %r10, (%rdi,%rcx,8)                 # store
    # incref val if tagged (val spilled to the stack across the call)
    mov    %rsi, %r11
    mov    %r10, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    1f
    sub    $16, %rsp
    mov    %r10, (%rsp)
    mov    %r10, %rdi
    call   .Linc_ref
    mov    (%rsp), %r10
    add    $16, %rsp
1:  # decref old if tagged
    mov    %rsi, %r11
    mov    %r12, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    2f
    mov    %r12, %rdi
    call   .Ldec_ref
2:  NEXTI
.Lts_bail:
    jmp    asm_kernel_done

# OP_TABLE_SET_INT (64x shared)
    .p2align 4
.Lop_table_set_int:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %r8d                      # 1-based index
    movl   12(%rbx), %edx                     # val reg
    mov    (%r15,%rcx,8), %rdi                # table value
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    asm_kernel_done                             # plain value: C handles it
    shr    $48, %rdi
    and    $7, %edi
    cmpl   $4, %edi                           # defensive tag check: a non-table
    jne    asm_kernel_done                             # tagged value must go to C
    movl   4(%rbx), %ecx                      # reload table reg
    mov    (%r15,%rcx,8), %rdi                # table value (fresh)
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                         # table* t
    mov    TBL_array_capacity(%rdi), %eax
    leal   -1(%r8), %r11d                     # idx0
    cmpl   %eax, %r11d
    jae    asm_kernel_done                             # beyond capacity: C grows
    mov    (%r15,%rdx,8), %r10                # val
    mov    TBL_array_part(%rdi), %rdi         # array_part base
    mov    (%rdi,%r11,8), %r8                 # old
    mov    %r10, (%rdi,%r11,8)                # store val
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                 # val plain: skip incref
    mov    %r10, %rdi
    call   .Linc_ref
1:  mov    %rsi, %rax                         # decref old if tagged
    mov    %r8, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    2f                                 # old plain: skip
    mov    %r8, %rdi
    call   .Ldec_ref
2:  # index > array_count ? extend the logical count
    movl   4(%rbx), %edx                      # table reg (reloaded)
    mov    (%r15,%rdx,8), %rdi                # table value
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                         # table* t
    movl   8(%rbx), %r8d                      # index (reloaded)
    cmpl   TBL_array_count(%rdi), %r8d
    jle    3f                                 # index <= count: nothing to do
    movl   %r8d, TBL_array_count(%rdi)        # array_count = index
3:  NEXTI

# OP_TABLE_SET_CONST (65)
    .p2align 4
.Lop_table_set_const:
    movl   4(%rbx), %ecx                       # table reg
    mov    (%r15,%rcx,8), %rax                 # table value
    mov    %rsi, %r10
    mov    %rax, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    .Ltsc_skip                          # not a table: c skips the store
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Ltsc_skip                          # not table: c skips the store
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    mov    %rax, %r12                          # t in r12 (survives the helper)
    # key_str through the interned-string mirror
    mov    VM_const_str_cache(%r14), %r11
    movl   8(%rbx), %edx                       # key_idx
    test   %r11, %r11
    jz     1f
    mov    (%r11,%rdx,8), %r11                 # key_str
    test   %r11, %r11
    jnz    2f
1:  # mirror miss or unfilled: decode constants[key_idx].cached_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    CONST_cached_str(%rdi), %r11         # key_str
2:  # ic slot: pc = (ip - code) / 16; a null ic just skips the refill
    mov    VM_const_ic(%r14), %rdx
    xor    %r9, %r9                             # ic = NULL default (r9 carries it)
    test   %rdx, %rdx
    jz     .Ltsc_miss                          # no IC array: slow, no refill
    mov    VM_const_ic_cap(%r14), %ecx
    mov    %rbx, %r8
    sub    %rbp, %r8
    sar    $4, %r8
    cmpl   %ecx, %r8d
    jae    .Ltsc_miss                          # pc out of range: slow, no refill
    imul   $TIC_SIZE, %r8, %r8
    add    %rdx, %r8                           # ic
    mov    %r8, %r9
    mov    (%r8), %rcx
    cmp    %r12, %rcx                          # ic->table == t
    jne    .Ltsc_miss
    mov    TIC_key(%r8), %rcx
    cmp    %r11, %rcx
    jne    .Ltsc_miss
    mov    TIC_generation(%r8), %ecx
    cmp    TBL_generation(%r12), %ecx
    jne    .Ltsc_miss
    mov    TIC_entry(%r8), %rcx
    test   %rcx, %rcx
    jz     .Ltsc_miss
    # val = regs[val_reg]; old = entry->value; entry->value = val
    movl   12(%rbx), %edx
    mov    (%r15,%rdx,8), %rax                 # val
    mov    TE_value(%rcx), %r9                  # old in a scratch preserved by helpers
    mov    %rax, TE_value(%rcx)
    # incref val if tagged
    mov    %rsi, %r10
    mov    %rax, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    push   %rax
    push   %rcx
    mov    %rax, %rdi                       # the test clobbered rdi: reload
    call   .Linc_ref
    pop    %rcx
    pop    %rax
1:  # decref old if tagged
    mov    %rsi, %r10
    mov    %r9, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f
    mov    %r9, %rdi                        # the test clobbered rdi: reload
    call   .Ldec_ref
2:  NEXTI
.Ltsc_miss:
    # inline-cache miss: the c helper performs the update-or-insert with full
    # refcount semantics and refills the slot; the kernel keeps dispatching
    sub    $16, %rsp
    mov    %rsi, (%rsp)                        # home the QNAN constant
    movl   12(%rbx), %edx                      # val reg
    mov    (%r15,%rdx,8), %r8                  # val
    mov    %r14, %rdi                          # vm
    mov    %r12, %rsi                          # table
    mov    %r11, %rdx                          # key_str
    mov    %r9, %rcx                           # ic (null when out of range)
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_asm_ic_set_slow)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                        # restore the kernel constant
    add    $16, %rsp
    NEXTI
.Ltsc_skip:
    # not a table: the c handler performs no store and just moves on
    NEXTI

# OP_TABLE_SET_NUM (67)
    .p2align 4
.Lop_table_set_num:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %edx                      # key reg
    movl   12(%rbx), %r8d                     # val reg
    mov    (%r15,%rcx,8), %rax                # table_val
    mov    %rax, %rcx                         # top16 == 0x7FFC <=> TAG_TABLE
    shr    $48, %rcx
    cmpl   $0x7FFC, %ecx
    jne    .Ltcsn_bail
    movabs $PTR_MASK, %r10
    and    %r10, %rax                         #  t
    vmovq  (%r15,%rdx,8), %xmm0               # num
    vcvttsd2si %xmm0, %r9d                    # (int)num, VEX form
    vxorpd %xmm1, %xmm1, %xmm1                # zero-idiom: no gpr->xmm move
    vcvtsi2sdl %r9d, %xmm1, %xmm1             # VEX 3-operand: no merge dep
    vucomisd %xmm1, %xmm0
    jne    .Ltcsn_hashset                     # fractional: hash insert via the c writer
    subl   $1, %r9d                           # idx
    testl  %r9d, %r9d
    js     .Ltcsn_hashset                     # key  < 1: hash insert via the c writer
    cmpl   TBL_array_capacity(%rax), %r9d
    jae    .Ltcsn_grow                        # growth: c writer, kernel stays live
    mov    TBL_array_part(%rax), %rdi         # one load, not load + reload
    test   %rdi, %rdi
    jz     .Ltcsn_grow
    mov    (%rdi,%r9,8), %r12                 # old in r12: survives the helpers
    mov    (%r15,%r8,8), %r10                 # val
    mov    %r10, (%rdi,%r9,8)                 # store
    # logical count update before any helper call: rax still holds t here
    leal   1(%r9), %ecx
    cmpl   TBL_array_count(%rax), %ecx
    jle    1f
    movl   %ecx, TBL_array_count(%rax)
1:  # val tagged? incref (val spilled to the stack across the call)
    mov    %rsi, %r11
    mov    %r10, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    2f
    sub    $16, %rsp
    mov    %r10, (%rsp)
    mov    %r10, %rdi
    call   .Linc_ref
    mov    (%rsp), %r10
    add    $16, %rsp
2:  # old tagged? decref (old already lives in r12)
    mov    %rsi, %r11
    mov    %r12, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    3f
    mov    %r12, %rdi
    call   .Ldec_ref
3:  NEXTI
.Ltcsn_bail:
    jmp    asm_kernel_done
.Ltcsn_grow:
    # index beyond the array part
    sub    $16, %rsp
    mov    %rsi, (%rsp)                        # home the QNAN constant
    mov    %rax, %rdi                          # t
    mov    %r9d, %esi                         # 0-based index
    mov    (%r15,%r8,8), %rdx                  # val
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(table_set_int)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                        # restore the kernel constant
    add    $16, %rsp
    NEXTI
.Ltcsn_hashset:
    # fractional or sub-1 key
    sub    $16, %rsp
    mov    %rsi, (%rsp)                        # home the QNAN constant
    mov    (%r15,%rdx,8), %rsi                 # key value (rdx = key reg)
    mov    (%r15,%r8,8), %rdx                  # val (r8 = val reg)
    mov    %rax, %rdi                          # t
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(table_set)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                        # restore the kernel constant
    add    $16, %rsp
    NEXTI

# OP_TABLE_SET_KEY_STR (68)
    .p2align 4
.Lop_set_key_str:
    sub    $112, %rsp
    movl   12(%rbx), %eax
    mov    %eax, %r10d
    shr    $16, %r10d                       # prefix pool index
    and    $0xFFFF, %eax                    # number register
    mov    VM_const_str_cache(%r14), %rdx
    test   %rdx, %rdx
    jz     .Lskss_bail
    mov    (%rdx,%r10,8), %r11              # interned prefix
    test   %r11, %r11
    jz     .Lskss_bail
    mov    %r11, 88(%rsp)
    mov    (%r15,%rax,8), %rax              # number bits
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %rax
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Lskss_bail                      # fractional: c formats it
    jp     .Lskss_bail
    test   %rax, %rax
    js     .Lskss_bail                      # negative: c
    movabs $0x1000000000000, %rcx
    cmp    %rcx, %rax
    jae    .Lskss_bail
    movl   8(%rbx), %ecx                    # value register
    mov    (%r15,%rcx,8), %rdi              # through rdi: rax still holds n
    mov    %rdi, 80(%rsp)                   # value stash (survives every call)
    movl   STR_length(%r11), %r12d          # prefix length
    cmp    $48, %r12d
    ja     .Lskss_bail                      # oversized prefix: c
    # format the numeric tail before the prefix copy (the helper clobbers rax).
    # reciprocal-multiply division by ten: ~3 cycles per digit, not ~30
    lea    15(%rsp,%r12), %r9               # digits end
    movabs $0xCCCCCCCCCCCCCCCD, %rcx        # ceil(2^67 / 10)
1:  mov    %rax, %r8                        # n
    mulq   %rcx                             # rdx:rax = n * magic
    shr    $3, %rdx                         # q = n / 10
    mov    %rdx, %rax                       # next n
    imul   $10, %rdx, %rdx                  # q * 10
    sub    %rdx, %r8                        # r = n - 10q (0..9)
    add    $48, %r8b                        # digit character
    dec    %r9
    mov    %r8b, (%r9)
    test   %rax, %rax
    jnz    1b
    # copy the prefix into the combined-key scratch
    cmp    $16, %r12d
    ja     7f
    cmp    $8, %r12d
    jb     8f
    mov    STR_chars(%r11), %rax            # first qword of the prefix
    mov    %rax, (%rsp)
    mov    (STR_CHARS-8)(%r11,%r12), %rax   # last qword of the prefix
    mov    %rax, -8(%rsp,%r12)
    jmp    9f
8:  # 1..7 byte prefix
    xor    %ecx, %ecx
1:  cmp    %r12d, %ecx
    jae    9f
    movzbl (STR_CHARS)(%r11,%rcx,1), %eax
    mov    %al, (%rsp,%rcx,1)
    inc    %ecx
    jmp    1b
7:  # long prefix: the copy helper
    lea    STR_chars(%r11), %rdx
    mov    %rsp, %rdi
    mov    %r12, %rcx
    call   .Lcon_memcpy
9:
    # slide the digits down flush behind the prefix (dst < src: overlap-safe)
    lea    15(%rsp,%r12), %rax
    sub    %r9, %rax                        # nlen
    mov    %rax, 64(%rsp)                   # nlen stash
    lea    (%rsp,%r12), %r10
    mov    %r10, 104(%rsp)                  # tail stash = key + prefix_len
    lea    (%rsp,%r12), %r8                 # dst cursor
    lea    15(%rsp,%r12), %r10              # src-end sentinel
2:  cmp    %r10, %r9
    jge    3f
    movzbl (%r9), %eax
    mov    %al, (%r8)
    inc    %r9
    inc    %r8
    jmp    2b
3:  mov    %r8, %r12                        # total = dst cursor - keybuf
    sub    %rsp, %r12
    cmp    $16, %r12d
    ja     .Lskss_helper                    # too long for inline compares
    mov    104(%rsp), %r9                   # hash start = digits behind the prefix
    mov    %r8, %r10                        # hash end
    movl   STR_hash(%r11), %r8d             # h = precomputed prefix hash
4:  mov    %r10, %rax
    sub    %r9, %rax
    cmp    $4, %rax
    jl     5f
    movzbl (%r9), %ecx
    imul   $35937, %ecx, %ecx               # c0 * 33^3
    movzbl 1(%r9), %eax
    imul   $1089, %eax, %eax                # c1 * 33^2
    add    %eax, %ecx
    movzbl 2(%r9), %eax
    imul   $33, %eax, %eax                  # c2 * 33
    add    %eax, %ecx
    movzbl 3(%r9), %eax
    add    %eax, %ecx
    imul   $1185921, %r8d, %eax             # h * 33^4
    add    %ecx, %eax
    mov    %eax, %r8d
    add    $4, %r9
    jmp    4b
5:  cmp    %r10, %r9
    jge    6f
    movzbl (%r9), %eax
    imul   $33, %r8d, %r8d                  # h = h*33 + c
    add    %eax, %r8d
    inc    %r9
    jmp    5b
6:  # the slot must hold a table; the c step raises the type error otherwise
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    .Lskss_bail
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Lskss_bail
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                       # t
    mov    %rax, 96(%rsp)                   # table stash
    mov    TBL_entries(%rax), %r10
    test   %r10, %r10
    jz     .Lskss_helper                    # lazy bucket allocation: c
    # load factor gate before the walk, exactly where the c helper has it
    movl   TBL_hash_count(%rax), %edx
    lea    1(%rdx), %edx
    shl    $2, %edx
    movl   TBL_capacity(%rax), %ecx
    lea    (%rcx,%rcx,2), %ecx
    cmp    %ecx, %edx
    jg     .Lskss_helper                    # rehash owns the update path too
    mov    TBL_capacity(%rax), %ecx
    dec    %ecx
    and    %r8d, %ecx                       # bucket index
    mov    %r12, %r9                         # total -> r9 for the walk
    mov    (%r10,%rcx,8), %r12               # e = bucket head
    test   %r12, %r12
    jz     .Lskss_insert
.Lskss_walk:
    cmpl   %r8d, TE_hash(%r12)
    jne    .Lskss_next
    mov    TE_key(%r12), %rax
    movabs $PTR_MASK, %rcx
    and    %rcx, %rax
    cmpl   %r9d, STR_length(%rax)
    jne    .Lskss_next
    cmp    $8, %r9d
    jb     .Lskss_cbytes
    mov    STR_chars(%rax), %rcx
    mov    (%rsp), %rdi
    cmp    %rcx, %rdi
    jne    .Lskss_next
    mov    -8(%rsp,%r9), %rcx
    mov    (STR_CHARS-8)(%rax,%r9), %rdi
    cmp    %rcx, %rdi
    jne    .Lskss_next
    jmp    .Lskss_hit
.Lskss_cbytes:
    xor    %ecx, %ecx
5:  movzbl (%rsp,%rcx), %edi
    cmpb   %dil, (STR_CHARS)(%rax,%rcx,1)
    jne    .Lskss_next
    inc    %rcx
    cmp    %r9d, %ecx
    jb     5b
    jmp    .Lskss_hit
.Lskss_next:
    mov    TE_next(%r12), %r12
    test   %r12, %r12
    jz     .Lskss_insert
    jmp    .Lskss_walk
.Lskss_hit:
    mov    TE_value(%r12), %rdi              # old value
    call   .Ldec_ref                         # release the old reference
    mov    80(%rsp), %rax
    mov    %rax, TE_value(%r12)              # publish the new value
    mov    80(%rsp), %rdi
    call   .Linc_ref                         # the table owns a new reference
    add    $112, %rsp
    NEXTI

# miss: fused allocation — the key string and its entry share one CC(malloc) block
.Lskss_insert:
    mov    96(%rsp), %rax                   # t
    mov    %r8, 72(%rsp)                    # h stash (CC(malloc) clobbers r8)
    mov    %r9, 104(%rsp)                   # total stash
    lea    28(%r9), %rdi                    # 20 (string header) + total + 1 + 7
    and    $-8, %rdi                        # padded key block
    add    $40, %rdi                        # + sizeof(TableEntry) (40)
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(malloc)
    movabs $QNAN_BITS, %rsi                 # rsi is clobbered by the c call above
    test   %rax, %rax
    jz     .Lskss_lost                      # allocation failed: drop like the c helper
    mov    %rax, 64(%rsp)                   # block stash
    movl   $1, 0(%rax)                      # ref_count = 1
    movl   $1, 4(%rax)                      # type = VAL_STRING
    mov    72(%rsp), %rcx
    movl   %ecx, 8(%rax)                    # hash
    movb   $1, 12(%rax)                     # hash_computed
    movq   104(%rsp), %rcx                  # total
    movl   %ecx, 16(%rax)                   # length
    # copy the combined key into the block inline: total <= 16 here, so two
    # overlapping qwords cover it with no call and no byte loop
    mov    64(%rsp), %rax                   # block (safe home across the copy)
    cmp    $8, %rcx
    jb     2f
    mov    (%rsp), %rdx                     # first qword of the key
    mov    %rdx, STR_chars(%rax)
    mov    -8(%rsp,%rcx), %rdx              # last qword of the key
    mov    %rdx, (STR_CHARS-8)(%rax,%rcx)
    jmp    3f
2:  # 1..7 byte key
    xor    %edx, %edx
1:  cmp    %ecx, %edx
    jae    3f
    movzbl (%rsp,%rdx,1), %edi
    mov    %dil, (STR_CHARS)(%rax,%rdx,1)
    inc    %edx
    jmp    1b
3:  mov    64(%rsp), %rax
    movq   104(%rsp), %rcx                  # total
    movb   $0, (STR_CHARS)(%rax,%rcx,1)     # terminating nul
    lea    28(%rcx), %rdx
    and    $-8, %rdx                        # padded
    lea    (%rax,%rdx), %r11                # ne = block + padded
    movabs $TAG_STRING_ENC, %rdx
    or     %rax, %rdx                       # boxed key
    mov    %rdx, TE_key(%r11)
    mov    72(%rsp), %rcx
    movl   %ecx, TE_hash(%r11)
    mov    80(%rsp), %rdx
    mov    %rdx, TE_value(%r11)
    movb   $1, TE_fused(%r11)               # fused: key and entry share the block
    mov    96(%rsp), %rax                   # t
    mov    TBL_entries(%rax), %rdi
    mov    TBL_capacity(%rax), %ecx
    dec    %ecx
    mov    72(%rsp), %rdx                   # h
    and    %edx, %ecx                       # bucket index
    mov    (%rdi,%rcx,8), %rdx              # old bucket head
    mov    %rdx, TE_next(%r11)
    mov    %r11, (%rdi,%rcx,8)              # publish as the new head
    incl   TBL_hash_count(%rax)
    mov    80(%rsp), %rdi
    call   .Linc_ref                        # the table owns a new reference
    add    $112, %rsp
    NEXTI

.Lskss_lost:
    add    $112, %rsp
    NEXTI

# long key, lazy bucket init, or rehash point: the c helper owns those
.Lskss_helper:
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    .Lskss_bail                       # not a table: c raises the error
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Lskss_bail
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                       # t
    mov    104(%rsp), %rdx                  # tail
    mov    64(%rsp), %rcx                   # nlen
    mov    80(%rsp), %r8                    # value
    mov    88(%rsp), %rsi                   # prefix (kernel QNAN reloaded after)
    mov    %rax, %rdi                       # t
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(table_set_concat_key)
    movabs $QNAN_BITS, %rsi
    add    $112, %rsp
    NEXTI

.Lskss_bail:
    add    $112, %rsp
    jmp    asm_kernel_done

# OP_TABLE_APPEND (69)
    .p2align 4
.Lop_table_append:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %edx                      # val reg
    mov    (%r15,%rcx,8), %rdi                # table value
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                         # table* t
    mov    TBL_array_part(%rdi), %r8          # array_part
    test   %r8, %r8
    je     .Lta_bail                          # lazy init: C
    mov    TBL_array_count(%rdi), %eax        # idx = count
    cmp    TBL_array_capacity(%rdi), %eax
    jae    .Lta_bail                          # needs grow: C
    mov    (%r15,%rdx,8), %r10                # val
    mov    (%r8,%rax,8), %r11                 # old
    mov    %r10, (%r8,%rax,8)                 # store
    # incref val if tagged
    mov    %rsi, %rax
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    mov    %r10, %rdi
    call   .Linc_ref
1:  # decref old if tagged
    mov    %rsi, %rax
    mov    %r11, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    2f
    mov    %r11, %rdi
    call   .Ldec_ref
2:  # array_count++
    movl   4(%rbx), %ecx                      # table reg (reloaded)
    mov    (%r15,%rcx,8), %rdi
    movabs $PTR_MASK, %rax
    and    %rax, %rdi
    addl   $1, TBL_array_count(%rdi)
    NEXTI
.Lta_bail:
    jmp    asm_kernel_done

# OP_NEW_TABLE (70)
    .p2align 4
.Lop_new_table:
    movl   4(%rbx), %ecx                     # dest reg
    # r12 is callee-saved and survives the CC(table_create) call: stash old value
    mov    (%r15,%rcx,8), %r12               # old value
    mov    $8, %edi                          # table_create(8)
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(table_create)
    movabs $QNAN_BITS, %rsi                  # CC(table_create) clobbers rsi (caller-saved)
    movabs $0x7FFC000000000000, %r10         # QNAN | TAG_TABLE(4)<<48
    or     %rax, %r10                        # tagged table value (r10: preserved by dec)
    movl   4(%rbx), %ecx                     # dest reload: CC(table_create) clobbers ecx
    mov    %rsi, %r11
    mov    %r12, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    1f
    mov    %r12, %rdi
    call   .Ldec_ref
    movl   4(%rbx), %ecx                     # dest reload again after dec_ref
1:  mov    %r10, (%r15,%rcx,8)
    NEXTI

# OP_LOAD_TABLE (71)
    .p2align 4
.Lop_load_table:
    mov    VM_chunk(%r14), %rdi                # chunk
    mov    CHUNK_constants(%rdi), %r8
    movl   8(%rbx), %edx                       # idx
    imul   $48, %edx, %edx
    add    %rdx, %r8                           # &constants[idx]
    push   %rbx
    push   %rsi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    push   %r8
    push   %rdi
    # eight aligned pushes: the c call below lands 16-aligned as-is
    mov    %rdi, %rdi                      # chunk arg
    mov    %r8, %rsi                       # constant* arg
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_materialize_const_table)
    movabs $QNAN_BITS, %rsi                # rsi is clobbered by the c call above
    pop    %rdi
    pop    %r8
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rsi
    pop    %rbx
    # rax = Table*
    mov    %rax, %r11
    movl   4(%rbx), %r9d              # dest
    mov    (%r15,%r9,8), %rdx         # old
    mov    %rsi, %r10
    mov    %rdx, %rdi
    and    %r10, %rdi                 # scratch mask for the tag test
    cmp    %r10, %rdi
    jne    1f
    mov    %rdx, %rdi                 # full old value for the decref
    call   .Ldec_ref
1:  movabs $0x7FFC000000000000, %r10  # TAG_TABLE (QNAN | 4<<48)
    or     %r10, %r11
    mov    %r11, (%r15,%r9,8)
    NEXTI

    .p2align 4
.Lop_concat:
    # operand fetch + string/string gate
    movl   4(%rbx), %r9d                      # dest
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l raw
    mov    (%r15,%rdx,8), %rdx                # r raw
    # left must be a tagged string; a plain number on the right opens the
    # uitoa fast path below, everything else falls to the c helper
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lcon_mixed                        # left plain: c helper
    shr    $48, %rax
    and    $7, %eax
    cmp    $3, %eax
    jne    .Lcon_mixed                        # left not a string: c helper
    mov    %rsi, %r10
    mov    %rdx, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    .Lcon_num                          # right plain: uitoa fast path
    shr    $48, %rdx
    and    $7, %edx
    cmp    $3, %edx
    jne    .Lcon_mixed                        # right tagged but not a string
    movabs $PTR_MASK, %r10
    movl   8(%rbx), %ecx                      # left reg (rax was tag-split)
    mov    (%r15,%rcx,8), %rax
    mov    %rax, %r11
    and    %r10, %r11                         # a  (r11)
    movl   12(%rbx), %ecx                     # right reg (rdx was tag-split)
    mov    (%r15,%rcx,8), %rdx
    mov    %rdx, %r12
    and    %r10, %r12                         # b  (r12)
    mov    STR_length(%r11), %r10d            # la (r10d, zero-extended)
    mov    STR_length(%r12), %r8d             # lb (r8d)
    # accumulator path: dest == left reg AND ref_count == 1
    movl   8(%rbx), %eax                      # left reg index (ecx holds right)
    cmpl   %eax, %r9d
    jne    .Lcon_fresh
    cmpl   $1, 0(%r11)
    jne    .Lcon_fresh
    # realloc(a, 48 + la + lb + 1)
    mov    %r11, %rdi                          # ptr
    mov    %r10, %rax                          # la (64-bit)
    lea    (STR_CHARS+1)(%rax,%r8), %rsi       # size = header + la + lb + NUL
    push   %rbx
    push   %r12                                # [b]
    push   %r13
    push   %r14
    push   %r15
    push   %r10                                # [la] (saved across call)
    push   %r8                                 # [lb]
    sub    $8, %rsp                            # align the c call
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(realloc)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r8                                 # [lb]
    pop    %r10                                # [la]
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12                                # [b]
    pop    %rbx
    movabs $QNAN_BITS, %rsi
    test   %rax, %rax
    je     .Lcon_bail                          # CC(realloc) failed: C retries
    # out in rax; append b at out->chars + la; r10=la, r8=lb, r12=b restored
    push   %rax                                # [out]
    push   %r10                                # [la]
    push   %r8                                 # [lb]
    push   %r12                                # [b]
    lea    STR_CHARS(%rax), %rdi               # rdi = &out->chars[0]
    add    %r10, %rdi                          # rdi += la  (64-bit)
    lea    STR_chars(%r12), %rdx               # rdx = b->chars (src)
    mov    %r8, %rcx                           # rcx = lb
    call   .Lcon_memcpy
    pop    %r12                                # [b]
    pop    %r8                                 # [lb]
    pop    %r10                                # [la]
    pop    %rax                                # [out]
    # out->length = la + lb ; invalidate hash ; NUL-terminate
    mov    %r10, %rcx
    add    %r8, %rcx                           # rcx = la + lb
    mov    %ecx, STR_length(%rax)
    movb   $0, STR_hash_computed(%rax)
    movb   $0, STR_CHARS(%rax,%rcx)            # chars[la+lb] = 0
    # regs[dest] = MAKE_STRING(out) (overwrite, no decref)
    movabs $PTR_MASK, %r11
    and    %r11, %rax
    movabs $TAG_STRING_ENC, %r11
    or     %r11, %rax
    movl   4(%rbx), %r9d                       # dest (reloaded: r9 is volatile)
    mov    %rax, (%r15,%r9,8)
    NEXTI

.Lcon_fresh:
    # fresh exact allocation: out = malloc(48 + la + lb + 1)
    mov    %r10, %rax                          # la (64-bit)
    add    %r8, %rax                           # total = la + lb
    lea    (STR_CHARS+1)(%rax), %rdi           # + header + NUL(1)
    push   %rbx
    push   %r11                                # [a]
    push   %r12                                # [b]
    push   %r13
    push   %r14
    push   %r15
    push   %r10                                # [la]
    push   %r8                                 # [lb]
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(malloc)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    pop    %r8                                 # [lb]
    pop    %r10                                # [la]
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12                                # [b]
    pop    %r11                                # [a]
    pop    %rbx
    movabs $QNAN_BITS, %rsi
    test   %rax, %rax
    je     .Lcon_bail                          # CC(malloc) fail: C handles
    # init header (r11=a, r12=b, r10=la, r8=lb restored)
    movl   $1, 0(%rax)                         # ref_count = 1
    movl   $1, 4(%rax)                         # type = VAL_STRING
    movl   $0, STR_hash(%rax)
    movb   $0, STR_hash_computed(%rax)
    mov    %r10, %rcx
    add    %r8, %rcx                           # total = la + lb
    mov    %ecx, STR_length(%rax)
    # copy a: [out] on stack; dst=out->chars, src=a->chars, cnt=la
    push   %rax                                # [out]
    push   %r10                                # [la]
    push   %r8                                 # [lb]
    lea    STR_chars(%r11), %rdx               # src = a->chars
    mov    %r10, %rcx                          # cnt = la
    lea    STR_chars(%rax), %rdi               # dst = out->chars
    call   .Lcon_memcpy
    pop    %r8
    pop    %r10
    pop    %rax                                # out
    # copy b: dst = out->chars + la
    push   %rax                                # [out]
    push   %r10
    push   %r8
    lea    STR_CHARS(%rax), %rdi               # rdi = out->chars
    add    %r10, %rdi                          # rdi += la
    lea    STR_chars(%r12), %rdx               # src = b->chars
    mov    %r8, %rcx                           # cnt = lb
    call   .Lcon_memcpy
    pop    %r8
    pop    %r10
    pop    %rax                                # out
    # NUL-terminate at out->chars[la+lb]
    mov    %r10, %rcx
    add    %r8, %rcx
    movb   $0, STR_CHARS(%rax,%rcx)
    # regs[dest] = MAKE_STRING(out) with old-dest decref
    movabs $PTR_MASK, %r11
    and    %r11, %rax
    movabs $TAG_STRING_ENC, %r11
    or     %r11, %rax
    push   %rax                                # [tagged]
    movl   4(%rbx), %r9d                       # dest (reloaded)
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                        # old
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    call   .Ldec_ref
1:  pop    %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI

# string + plain number
.Lcon_num:
    test   %rdx, %rdx                         # negative double (incl. -0.0)
    js     .Lcon_mixed                        # needs the c formatting path
    vmovq  %rdx, %xmm0
    cvttsd2si %xmm0, %rax                     # (long long)n
    vmovq  %rax, %xmm1
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Lcon_mixed                        # fractional: %.15g in c
    movabs $0x1000000000000, %r11             # 2^48: %.0f stays exact here
    cmp    %r11, %rax
    jae    .Lcon_mixed
    sub    $48, %rsp                          # frame: [rsp]=nlen, digits at +8..40
    lea    40(%rsp), %r8                      # digit fill cursor (backwards)
    mov    %rax, %rdi
    mov    $10, %rcx
1:  xor    %edx, %edx
    div    %rcx
    add    $48, %dl
    dec    %r8
    mov    %dl, (%r8)
    test   %rax, %rax
    jnz    1b
    lea    40(%rsp), %rax
    sub    %r8, %rax                          # nlen
    mov    %rax, 0(%rsp)                      # stash the length
    # a (left string) and la
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r11
    and    %r11, %rax
    mov    %rax, %r12                         # a in r12 (survives the copies)
    mov    STR_length(%r12), %r10d            # la
    mov    0(%rsp), %r8                       # nlen
    # out = malloc(48 + la + nlen + 1)
    mov    %r10, %rax
    add    %r8, %rax
    lea    (STR_CHARS+1)(%rax), %rdi
    push   %rbx
    push   %rsi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    push   %r10                                # [la]
    push   %r8                                 # [nlen]
    sub    $8, %rsp                            # align the c call
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(malloc)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r8                                 # [nlen]
    pop    %r10                                # [la]
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12                                # [a]
    pop    %rsi
    pop    %rbx
    movabs $QNAN_BITS, %rsi
    test   %rax, %rax
    jz     .Lcon_num_fail                     # oom: hand it to the c helper
    # header
    movl   $1, 0(%rax)                        # ref_count
    movl   $1, 4(%rax)                        # type = VAL_STRING
    movl   $0, STR_hash(%rax)
    movb   $0, STR_hash_computed(%rax)
    mov    %r10, %rcx
    add    %r8, %rcx
    mov    %ecx, STR_length(%rax)             # total = la + nlen
    # copy a's chars
    lea    STR_chars(%r12), %rdx              # src
    lea    STR_CHARS(%rax), %rdi              # dst
    mov    %r10, %rcx                         # cnt = la
    push   %rax
    call   .Lcon_memcpy                       # internal: no alignment rules
    pop    %rax
    # copy the digits after a's chars
    lea    40(%rsp), %rdx                     # digits end (frame base intact)
    sub    %r8, %rdx                          # digits start
    lea    (STR_CHARS)(%rax,%r10,1), %rdi     # dst = out->chars + la
    mov    %r8, %rcx                          # cnt = nlen
    push   %rax
    call   .Lcon_memcpy
    pop    %rax
    # NUL-terminate and publish
    mov    %r10, %rcx
    add    %r8, %rcx
    movb   $0, STR_CHARS(%rax,%rcx)
    add    $48, %rsp                          # drop the uitoa frame
    movabs $PTR_MASK, %r11
    and    %r11, %rax
    movabs $TAG_STRING_ENC, %r11
    or     %r11, %rax                         # tagged result
    push   %rax                               # [tagged] across the decref
    movl   4(%rbx), %r9d                      # dest (r9 survives the helper)
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                       # old
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                 # old plain: skip
    call   .Ldec_ref
1:  pop    %rax
    mov    %rax, (%r15,%r9,8)
    NEXTI
.Lcon_num_fail:
    add    $48, %rsp                          # drop the uitoa frame
    jmp    .Lcon_mixed                        # c helper retries / answers none

# mixed concat: any non-string operand pair goes through the shared c helper
.Lcon_mixed:
    # spill kernel regs, call, restore, store result
    sub    $80, %rsp                          # keeps rsp 16-aligned for the C call
    mov    %rbx, 0(%rsp)
    mov    %rsi, 8(%rsp)
    mov    %r12, 16(%rsp)
    mov    %r13, 24(%rsp)
    mov    %r14, 32(%rsp)
    mov    %r15, 40(%rsp)
    movl   8(%rbx), %ecx                      # left reg
    mov    (%r15,%rcx,8), %rdi                # left Value
    movl   12(%rbx), %ecx                     # right reg
    mov    (%r15,%rcx,8), %rsi                # right Value
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_concat_values)
    movabs $QNAN_BITS, %rsi                   # rsi is clobbered by the c call above
    mov    0(%rsp), %rbx
    mov    8(%rsp), %rsi
    mov    16(%rsp), %r12
    mov    24(%rsp), %r13
    mov    32(%rsp), %r14
    mov    40(%rsp), %r15
    add    $80, %rsp
    # rax = tagged result (or NONE on oom)
    mov    %rax, %r11                         # new value
    movl   4(%rbx), %r9d                      # dest
    mov    (%r15,%r9,8), %rdi                 # old
    mov    %rsi, %r10
    mov    %rdi, %rcx
    and    %r10, %rcx
    cmp    %r10, %rcx
    jne    1f
    call   .Ldec_ref
1:  mov    %r11, (%r15,%r9,8)
    NEXTI

.Lcon_bail:
    jmp    asm_kernel_done

    .p2align 4
.Lop_and:
    movl   8(%rbx), %ecx                      # a reg
    movl   12(%rbx), %edx                     # b reg
    mov    (%r15,%rcx,8), %rax
    and    (%r15,%rdx,8), %rax                # a & b: bit0 = a&b (AND gate)
    movabs $TAG_BOOL_ENC, %rcx
    mov    %rax, %rdx
    and    $1, %rdx
    or     %rcx, %rdx                         # MAKE_BOOL(a&b)
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                       # old dest
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                 # old plain: skip
    call   .Ldec_ref
1:  mov    %rdx, (%r15,%r9,8)
    NEXTI

    .p2align 4
.Lop_or:
    movl   8(%rbx), %ecx                      # a reg
    movl   12(%rbx), %edx                     # b reg
    mov    (%r15,%rcx,8), %rax
    or     (%r15,%rdx,8), %rax                # a | b: bit0 = a|b (OR gate)
    movabs $TAG_BOOL_ENC, %rcx
    mov    %rax, %rdx
    and    $1, %rdx
    or     %rcx, %rdx                         # MAKE_BOOL(a|b)
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                       # old dest
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                 # old plain: skip
    call   .Ldec_ref
1:  mov    %rdx, (%r15,%r9,8)
    NEXTI

# OP_PUSH_ARG (75)
    .p2align 4
.Lop_push_arg:
    mov    VM_args_top(%r14), %ecx
    cmpl   $VM_MAX_ARGS_STACK, %ecx
    jae    asm_kernel_done                            # overflow: C prints + halts
    movl   4(%rbx), %edx                     # arg reg
    mov    (%r15,%rdx,8), %rdi               # src value
    mov    %rdi, VM_args_stack(%r14,%rcx,8)  # args_stack[args_top] = src
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lpa_done                         # plain: no incref
    call   .Linc_ref                         # tagged: incref
.Lpa_done:
    addl   $1, VM_args_top(%r14)
    NEXTI

# OP_CALL (76)
    .p2align 4
.Lop_call:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax
    jae    asm_kernel_done                              # overflow: c prints error
    call   .Lfor_flush               # callee loops must not read this cache
# ifdef SINTER_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     .Lop_call_ngate                     # no jit: regular call
    # native callee fast path: vm_asm_jit_call_many(vm, func_idx, dest, argc)
    sub    $32, %rsp                           # keep the c stack 16-aligned
    mov    %rsi, (%rsp)                        # home the QNAN constant
    vzeroupper
    mov    %r14, %rdi                          # vm
    movl   8(%rbx), %esi                       # func_idx
    movl   4(%rbx), %edx                       # dest_reg
    movl   12(%rbx), %ecx                      # arg_count
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_asm_jit_call_many)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    mov    (%rsp), %rsi                        # restore the kernel constant
    add    $32, %rsp
    testb  %al, %al
    jz     .Lop_call_ngate                     # not native: regular call
    cmpb   $0, VM_running(%r14)
    je     asm_kernel_done                              # callee stopped the vm
    NEXTI
.Lop_call_ngate:
# endif
    movl   8(%rbx), %edx                        # func_idx
    # needed = max(max_registers, arg_count)
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    imul   $FN_SIZE, %edx, %eax
    add    %rdi, %rax
    mov    FN_max_registers(%rax), %r8d         # max_regs
    movl   12(%rbx), %ecx                       # arg_count
    cmp    %ecx, %r8d
    jge    1f
    mov    %ecx, %r8d                           # needed = arg_count
1:  # capacity: current_task frames or 1024
    mov    VM_current_task(%r14), %r10
    test   %r10, %r10
    jnz    asm_kernel_done                               # coroutine frames: C
    movl   VM_current_frame(%r14), %edi
    leal   1(%rdi), %r9d                        # next frame idx
    cmpl   $1024, %r9d
    jae    asm_kernel_done
    mov    VM_frame_capacity(%r14), %r10
    mov    (%r10,%r9,4), %eax                   # cap[next]
    cmp    %r8d, %eax
    jg     .Lcall76_green
    # grow path: call the shared C helper (may CC(realloc) the pool), then retry
    push   %rbx
    push   %rsi
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    mov    %r9, %rsi                     # frame_idx = next frame
    mov    %r8, %rdx                     # needed = max(max_regs, argc)
    mov    %r14, %rdi
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_ensure_frame_capacity)
    movabs $QNAN_BITS, %rsi              # rsi is clobbered by the c call above
    testb  %al, %al
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    pop    %rsi
    pop    %rbx
    jz     asm_kernel_done                    # growth failed: halt
    mov    VM_registers(%r14), %r15  # reload regs (pool may move)
    jmp    .Lop_call                 # retry with grown capacity
.Lcall76_green:
    # push call frame
    movl   VM_call_depth(%r14), %eax
    imul   $CF_SIZE, %eax, %eax
    lea    VM_call_stack(%r14), %rdx
    add    %rdx, %rax
    mov    %rax, %r9                 # cf
    lea    16(%rbx), %rdx
    sub    %rbp, %rdx
    sar    $4, %rdx
    movl   %edx, CF_return_address(%r9)
    movl   4(%rbx), %ecx
    movl   %ecx, CF_dest_reg(%r9)
    movl   VM_current_frame(%r14), %ecx
    movl   %ecx, CF_frame_index(%r9)
    movl   VM_iterator_depth(%r14), %ecx
    movl   %ecx, CF_base_iter(%r9)
    movl   VM_table_iter_depth(%r14), %ecx
    movl   %ecx, CF_base_titer(%r9)
    mov    %r15, CF_caller_regs(%r9)
    addl   $1, VM_call_depth(%r14)
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx
    movl   %edx, VM_current_frame(%r14)
    # switch frame
    mov    VM_frame_offset(%r14), %r10
    mov    (%r10,%rdx,4), %r10d
    shl    $3, %r10
    mov    VM_register_pool(%r14), %r11
    add    %r10, %r11
    mov    %r11, %r15
    mov    %r11, VM_registers(%r14)
    # copy args: regs[i] = args_stack[args_top - argc + i]
    movl   12(%rbx), %r9d                      # argc (r9: preserved by dec_ref)
    movl   VM_args_top(%r14), %r8d             # args_base = args_top - argc
    sub    %r9d, %r8d                          # (r8: preserved by dec_ref)
    xor    %r10d, %r10d                        # i (r10: preserved by dec_ref)
.Lc76_loop:
    cmp    %r9d, %r10d                         # i >= argc?
    jae    .Lc76_done
    lea    (%r8,%r10), %rax                    # args_base + i
    mov    VM_args_stack(%r14,%rax,8), %r12    # _arg (r12: survives the helper)
    lea    (%r15,%r10,8), %rdx                 # &regs[i]
    mov    (%rdx), %r11                        # _old
    mov    %r12, (%rdx)                        # regs[i] = _arg
    # dec _old if tagged
    mov    %rsi, %rax
    mov    %r11, %rdi
    and    %rax, %rdi
    cmp    %rax, %rdi
    jne    .Lc76_next
    mov    %r11, %rdi                          # the test clobbered rdi: reload
    call   .Ldec_ref                           # r9/r10/r12 all preserved
.Lc76_next:
    inc    %r10
    jmp    .Lc76_loop
.Lc76_done:
    # args_top -= argc (r9d still live: dec_ref preserves it)
    subl   %r9d, VM_args_top(%r14)
    # jump to function body
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    mov    FN_address(%rax), %r9d
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    mov    (%rbx), %eax                # dispatch from the jump target
    jmp    *(%r13,%rax,8)

# OP_CALL_BUILTIN (77)
    .p2align 4
.Lop_call_builtin:
    movl   12(%rbx), %eax                       # argc
    shl    $3, %rax                             # argc*8
    add    $72, %rax                            # result(8)+saves(48)+ok(8)+pad(8)
    and    $-16, %rax
    sub    %rax, %rsp
    movl   12(%rbx), %r8d                       # argc
    movl   VM_args_top(%r14), %r9d              # args_top
    sub    %r8d, %r9d                           # base
    xor    %edx, %edx                           # i
.Lcb_copy:
    cmpl   %r8d, %edx
    jge    .Lcb_copied
    mov    %r9, %rcx
    add    %rdx, %rcx                           # base+i
    lea    VM_args_stack(%r14), %r10
    mov    (%r10,%rcx,8), %r11
    mov    %r11, (%rsp,%rdx,8)                  # args[i]
    inc    %edx
    jmp    .Lcb_copy
.Lcb_copied:
    movl   12(%rbx), %ecx
    shl    $3, %rcx                             # argc*8
    lea    8(%rsp,%rcx), %r10                   # saves base (r10)
    mov    %rbx, 0(%r10)
    mov    %rsi, 8(%r10)
    mov    %r12, 16(%r10)
    mov    %r13, 24(%r10)
    mov    %r14, 32(%r10)
    mov    %r15, 40(%r10)
    movabs $TAG_NONE_ENC, %r11
    mov    %r11, -8(%r10)                       # result = NONE
    # name from the constant pool (needed by every dispatch path)
    mov    VM_chunk(%r14), %r11
    mov    CHUNK_constants(%r11), %r11
    movl   8(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %r11
    mov    8(%r11), %r11                         # name (char*)
    # per-pc handler cache
    mov    %rbx, %rax
    sub    %rbp, %rax
    sar    $4, %rax                              # pc
    mov    VM_builtin_cache(%r14), %rcx
    test   %rcx, %rcx
    jz     .Lcb_resolve                          # cache not built: resolve
    cmpl   VM_builtin_cache_cap(%r14), %eax
    jae    .Lcb_plain                            # pc out of range: full router
    mov    (%rcx,%rax,8), %r9                    # cached entry
    cmpq   $1, %r9
    je     .Lcb_plain                            # plain builtin: full router
    test   %r9, %r9
    jz     .Lcb_resolve                          # unresolved: resolve + fill
    # cached module handler: the same five-argument contract
    mov    %r14, %rdi
    mov    %r11, %rsi                            # name
    movl   12(%rbx), %edx                        # argc
    mov    %rsp, %rcx                            # args*
    lea    -8(%r10), %r8                         # &result
    push   %r10
    push   %rax                                  # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
#ifdef _WIN32
    # native-abi fn pointer: reshuffle the SysV layout into the shim's
    # (fn, vm, name, argc, args, result) argument order
    mov    %r9, %rax
    mov    %r8, %r9
    mov    %rcx, %r8
    mov    %rdx, %rcx
    mov    %rsi, %rdx
    mov    %rdi, %rsi
    mov    %rax, %rdi
    call   CC(builtin_indirect)
#else
    call   *%r9
#endif
    movzbl %al, %eax                             # ok
    add    $8, %rsp                              # drop pad
    pop    %r10
    jmp    .Lcb_stash
.Lcb_resolve:
    # first execution at this pc: dispatch through c and remember the handler
    mov    %r14, %rdi
    mov    %rax, %rsi                           # pc
    mov    %r11, %rdx                           # name
    movl   12(%rbx), %ecx                       # argc
    mov    %rsp, %r8                            # args*
    lea    -8(%r10), %r9                        # &result
    push   %r10
    push   %rax                                 # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_asm_builtin_slow)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    movzbl %al, %eax                            # ok
    add    $8, %rsp                             # drop pad
    pop    %r10
    jmp    .Lcb_stash
.Lcb_plain:
    # plain builtin or out-of-range pc: the full c router
    mov    %r14, %rdi
    mov    %r11, %rsi                           # name
    movl   12(%rbx), %edx                       # argc
    mov    %rsp, %rcx                           # args*
    lea    -8(%r10), %r8                        # &result
    push   %r10
    push   %rax                                 # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_call_builtin)
    movabs $QNAN_BITS, %rsi                     # rsi is clobbered by the c call above
    movzbl %al, %eax                            # ok
    add    $8, %rsp                             # drop pad
    pop    %r10
.Lcb_stash:
    mov    %eax, 48(%r10)                       # stash ok
    # restore kernel regs
    mov    40(%r10), %r15
    mov    32(%r10), %r14
    mov    24(%r10), %r13
    mov    16(%r10), %r12
    mov    8(%r10), %rsi                        # restore QNAN
    mov    0(%r10), %rbx
    # decref pushed args
    movl   12(%rbx), %r8d
    movl   VM_args_top(%r14), %r9d
    sub    %r8d, %r9d                           # base
    xor    %edx, %edx
.Lcb_decref:
    cmpl   %r8d, %edx
    jge    .Lcb_popped
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r11
    mov    (%r11,%rcx,8), %rdi                  # arg
    mov    %rsi, %rax                           # QNAN scratch
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcb_nodec
    push   %rdx
    push   %r8
    push   %r9
    push   %r10
    call   .Ldec_ref
    pop    %r10
    pop    %r9
    pop    %r8
    pop    %rdx
.Lcb_nodec:
    inc    %edx
    jmp    .Lcb_decref
.Lcb_popped:
    movl   12(%rbx), %ecx
    subl   %ecx, VM_args_top(%r14)              # args_top -= argc
    # frame_used bump
    movl   4(%rbx), %eax                        # dest
    mov    VM_frame_used(%r14), %r11
    mov    VM_current_frame(%r14), %ecx
    mov    (%r11,%rcx,4), %edx
    cmp    %edx, %eax
    jl     .Lcb_noFU
    mov    %eax, %edx
    addl   $1, %edx
    mov    %edx, (%r11,%rcx,4)
.Lcb_noFU:
    # store result / NONE
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    lea    (%rsp,%rcx), %r10
    mov    48(%r10), %eax                       # stashed ok
    test   %eax, %eax
    jnz    .Lcb_ok
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r10)                         # !ok -> result = NONE
.Lcb_ok:
    # release the old dest value before the overwrite, mirroring the c vm
    # and .Ltg_store: a builtin result landing in a slot that already owns
    # a mortal ref (e.g. `t = string.split(...)` each loop round) must
    # decref the previous value or it leaks with the slot's next reuse
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %rdi                  # rdi = old regs[dest]
    mov    %rdi, %rcx
    and    %rsi, %rcx                          # tagged? (rsi = QNAN_BITS)
    cmp    %rsi, %rcx
    jne    1f                                  # plain number: nothing to release
    call   .Ldec_ref                           # decref the old slot value
    movl   4(%rbx), %r9d                       # reload dest after the call
1:  mov    (%r10), %rax
    mov    %rax, (%r15,%r9,8)                   # regs[dest] = result
    # CC(free) frame
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    add    $72, %rcx
    and    $-16, %rcx
    add    %rcx, %rsp
    NEXTI

# CALL family (76..80)
    .macro CALLIMM NAME, ARGC
    .p2align 4
.Lop_\NAME:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax                   # >= VM_MAX_CALL_FRAMES-1
    jae    .Lcall_bail
# ifdef SINTER_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     .Lop_\NAME\()_njit                 # no jit: regular call
    # native callee fast path: vm_asm_jit_call_N(vm, func_idx, dest, args...)
    sub    $32, %rsp
    mov    %rsi, (%rsp)
    vzeroupper
    mov    %r14, %rdi                         # vm
    movl   8(%rbx), %esi                      # func_idx
    movl   4(%rbx), %edx                      # dest_reg
    .if \ARGC == 1
    movl   12(%rbx), %ecx                     # arg reg index
    mov    (%r15,%rcx,8), %rcx                # arg value -> rcx
    .endif
    .if \ARGC == 2
    movl   12(%rbx), %r8d                     # arg_base
    mov    (%r15,%r8,8), %rcx                 # a1 -> rcx (4th param)
    inc    %r8                                # arg_base + 1
    mov    (%r15,%r8,8), %r8                  # a2 -> r8 (5th param)
    .endif
    .if \ARGC == 0
    call   .Lfor_flush                        # drop the loop cache before c code
    call   CC(vm_asm_jit_call_0)
    .endif
    .if \ARGC == 1
    call   .Lfor_flush                        # drop the loop cache before c code
    call   CC(vm_asm_jit_call_1)
    .endif
    .if \ARGC == 2
    call   .Lfor_flush                        # drop the loop cache before c code
    call   CC(vm_asm_jit_call_2)
    .endif
    movabs $QNAN_BITS, %rsi                   # rsi is clobbered by the c call above
    mov    (%rsp), %rsi
    add    $32, %rsp
    testb  %al, %al
    jz     .Lop_\NAME\()_njit                 # not native (or tagged arg): regular
    cmpb   $0, VM_running(%r14)
    je     asm_kernel_done                             # callee stopped the vm
    NEXTI
.Lop_\NAME\()_njit:
# endif
    # argument snapshots first: r12 (callee-saved) for one arg, the c stack for two
    .if \ARGC == 1
    movl   12(%rbx), %r10d                     # arg reg
    mov    (%r15,%r10,8), %r12                 # _arg snapshot (callee-saved)
    .endif
    .if \ARGC == 2
    movl   12(%rbx), %r10d                     # arg_base
    mov    (%r15,%r10,8), %rax                 # arg0
    push   %rax
    inc    %r10
    mov    (%r15,%r10,8), %rax                 # arg1
    push   %rax
    .endif
    mov    VM_current_task(%r14), %r10         # coroutines: C owns the frame stack
    test   %r10, %r10
    .if \ARGC == 2
    jnz    .Lcall2_bail_pop2
    .else
    jnz    .Lcall_bail
    .endif
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx                       # next frame idx
    cmpl   $1024, %edx                         # VM_MAX_FRAMES (== CALL_FRAMES)
    .if \ARGC == 2
    jae    .Lcall2_bail_pop2
    .else
    jae    .Lcall_bail
    .endif
    # one lookup serves the capacity check, the frame push and the entry
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax                       # func_idx
    imul   $FN_SIZE, %rax, %rax
    add    %rdi, %rax                          # rax = &functions[idx]
    movl   FN_max_registers(%rax), %edi        # needed
    mov    VM_frame_capacity(%r14), %r10
    mov    (%r10,%rdx,4), %r8d                 # frame_cap[next]
    cmpl   %edi, %r8d
    .if \ARGC == 2
    jle    .Lcall2_grow_pop2                   # rare: grow the pool in C
    .else
    jle    .Lcall_grow                         # rare: grow the pool in C
    .endif
    movl   VM_call_depth(%r14), %r11d
    imul   $CF_SIZE, %r11d, %r11d
    lea    VM_call_stack(%r14,%r11), %r9       # cf = &call_stack[call_depth]
    # write the frame
    lea    16(%rbx), %rcx                      # ip + 1
    sub    %rbp, %rcx
    sar    $4, %rcx                            # byte diff -> instruction index
    movl   %ecx, CF_return_address(%r9)
    movl   4(%rbx), %ecx                       # dest_reg = op0
    movl   %ecx, CF_dest_reg(%r9)
    movl   VM_current_frame(%r14), %ecx
    movl   %ecx, CF_frame_index(%r9)
    movl   VM_iterator_depth(%r14), %ecx
    movl   %ecx, CF_base_iter(%r9)
    movl   VM_table_iter_depth(%r14), %ecx
    movl   %ecx, CF_base_titer(%r9)
    mov    %r15, CF_caller_regs(%r9)
    addl   $1, VM_call_depth(%r14)             # push
    movl   %edx, VM_current_frame(%r14)        # commit frame switch
    mov    VM_frame_offset(%r14), %r10
    mov    (%r10,%rdx,4), %r10d                # frame_offset[next]
    shl    $3, %r10
    mov    VM_register_pool(%r14), %r11
    add    %r10, %r11
    mov    %r11, %r15                          # callee regs
    mov    %r11, VM_registers(%r14)
    # callee entry: consumed here while rax still holds &functions[idx]
    movl   FN_address(%rax), %r9d
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx  # code base cached in rbp
    .if \ARGC == 1
    # regs[0] = _arg with incref/decref
    mov    (%r15), %r8                         # old slot value
    mov    %r12, (%r15)                        # regs[0] = _arg
    mov    %r12, %rdi
    and    %rsi, %rdi                          # rsi is the mask itself: no copy
    cmp    %rsi, %rdi
    jne    1f
    mov    %r12, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  mov    %r8, %rdi
    and    %rsi, %rdi
    cmp    %rsi, %rdi
    jne    2f
    mov    %r8, %rdi                           # the test clobbered rdi: reload
    call   .Ldec_ref
2:  # r15 preserved by helpers (callee-saved contract)
    .endif
    .if \ARGC == 2
    # pop args: [arg1][arg0] on stack; store to regs[0], regs[1]
    pop    %rcx                                # arg1
    mov    %rcx, %r12                         # arg1 (callee-saved)
    pop    %rax                                # arg0
    mov    (%r15), %r8                        # old0
    mov    %rax, (%r15)
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    1f
    mov    %rax, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  mov    %rsi, %rdx
    mov    %r8, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    2f
    mov    %r8, %rdi                          # the test clobbered rdi: reload
    call   .Ldec_ref
2:  # regs[1] = arg1
    mov    8(%r15), %r8                        # old1
    mov    %r12, 8(%r15)
    mov    %rsi, %rdx
    mov    %r12, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    3f
    mov    %r12, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
3:  mov    %rsi, %rdx
    mov    %r8, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    4f
    mov    %r8, %rdi                           # the test clobbered rdi: reload
    call   .Ldec_ref
4:  # r15 preserved by helpers (callee-saved contract)
    .endif
    mov    (%rbx), %eax      # dispatch from the jump target
    jmp    *(%r13,%rax,8)
    .endm

    CALLIMM call_0, 0
    CALLIMM call_1, 1
    CALLIMM call_2, 2

.Lcall2_bail_pop2:
    add    $16, %rsp                            # drop the two arg snapshots
    jmp    asm_kernel_done

# frame capacity insufficient — entered with rax = &functions[func_idx]
.Lcall2_grow_pop2:
    add    $16, %rsp                            # drop the two arg snapshots
.Lcall_grow:
    sub    $16, %rsp                            # keep the c stack 16-aligned
    mov    %rsi, (%rsp)                         # home the QNAN constant
    mov    %r14, %rdi                           # vm
    movl   VM_current_frame(%r14), %esi         # frame_idx
    incl   %esi                                 # frame_idx = current + 1
    movl   FN_max_registers(%rax), %edx         # needed
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_ensure_frame_capacity)
    mov    (%rsp), %rsi                         # restore the kernel constant
    add    $16, %rsp
    testb  %al, %al
    jz     .Lcall_bail                          # growth failed: give up
    mov    VM_registers(%r14), %r15             # reload (pool may have moved)
    mov    (%rbx), %eax                         # re-dispatch this call
    jmp    *(%r13,%rax,8)
.Lcall_bail:
    jmp    asm_kernel_done

# RETURN family (81..85)
    .p2align 4
.Lop_return:
    movl   4(%rbx), %ecx                       # value reg
    mov    (%r15,%rcx,8), %r12                 # ret_val
    cmpq   $0, VM_current_task(%r14)
    je     .Lret_common                        # ordinary return: no call
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_common                        # coroutine with frames: ditto
    jmp    .Lret_coro                          # coroutine top level: complete

    .p2align 4
.Lop_return_num:
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r12                 # number: no incref, no dest decref
    cmpq   $0, VM_current_task(%r14)
    je     .Lret_store_nodec
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_store_nodec
    jmp    .Lret_coro

    .p2align 4
.Lop_return_num_imm:
    movslq 8(%rbx), %rax                      # (int)op1
    vxorpd %xmm0, %xmm0, %xmm0                # break the convert's merge dep
    vcvtsi2sdl %eax, %xmm0, %xmm0             # (double)imm, VEX form
    vmovq  %xmm0, %r12                        # number bits: never tagged
    cmpq   $0, VM_current_task(%r14)
    je     .Lret_store_path
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_store_path
    jmp    .Lret_coro

    .p2align 4
.Lop_return_bool:
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r12                 # bool: no incref, no dest decref
    cmpq   $0, VM_current_task(%r14)
    je     .Lret_store_nodec
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_store_nodec
    jmp    .Lret_coro

    .p2align 4
.Lop_return_none:
    movabs $TAG_NONE_ENC, %r12
    cmpq   $0, VM_current_task(%r14)
    je     .Lret_store_path
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_store_path
    jmp    .Lret_coro

# coroutine completion
.Lret_coro:
    movb   $0, VM_asm_for_flags(%r14)      # task ends: the cache dies
    mov    VM_current_task(%r14), %r10
    # future_resolve(vm, cur, r12)
    mov    %r14, %rdi
    mov    %r10, %rsi
    mov    %r12, %rdx
    push   %rax
    push   %rcx
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    sub    $8, %rsp                    # align the resolve call
    vzeroupper
    call   .Lfor_flush                 # drop the loop cache before c code
    call   CC(future_resolve)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    pop    %rcx
    pop    %rax
    movabs $QNAN_BITS, %rsi           # restore QNAN constant
    movl   $0, VM_current_task(%r14)  # leave coroutine mode
    movb   $0, VM_running(%r14)       # stop this slice
    mov    %rbx, %rax                 # return current ip
    jmp    asm_kernel_done

.Lret_common:
    # RETURN: incref ret_val if tagged (flags clear happens at .Lret_store_path)
    mov    %r12, %r10
    and    %rsi, %r10                      # rsi is the mask itself: no copy
    cmp    %rsi, %r10
    jne    .Lret_store_path
    mov    %r12, %rdi
    call   .Linc_ref

.Lret_store_path:
    movb   $0, VM_asm_for_flags(%r14)      # callee loop cache dies on return
    movl   VM_call_depth(%r14), %eax
    testl  %eax, %eax
    je     .Lret_bail                       # coroutine / top-level: C
    subl   $1, %eax                         # eax = call_depth - 1 (frame index to pop)
    movl   %eax, VM_call_depth(%r14)        # store decremented depth
    shl    $5, %eax                         # * 32 = CF_SIZE
    lea    VM_call_stack(%r14), %rdx        # inline array, not a pointer
    add    %rdx, %rax
    mov    %rax, %r9                        # cf
    movl   CF_frame_index(%r9), %ecx
    movl   %ecx, VM_current_frame(%r14)
    mov    CF_caller_regs(%r9), %r15        # r15 = caller regs (kernel view)
    mov    %r15, VM_registers(%r14)
    movslq CF_base_iter(%r9), %rcx
    movl   %ecx, VM_iterator_depth(%r14)
    mov    VM_iterator_stack(%r14), %rdx
    lea    (%rcx,%rcx,2), %eax              # depth * 3 (three doubles per frame)
    lea    (%rdx,%rax,8), %rdx              # &iterator_stack[depth]
    mov    %rdx, VM_iterator_top(%r14)      # keep the cached frame in step
    movl   CF_base_titer(%r9), %ecx
    movl   %ecx, VM_table_iter_depth(%r14)
    movl   CF_dest_reg(%r9), %ecx
    mov    (%r15,%rcx,8), %r8               # old dest value
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   CF_dest_reg(%r9), %ecx           # dest: reload after dec clobber
1:  mov    %r12, (%r15,%rcx,8)              # regs[dest] = ret_val
    jmp    .Lret_jump
.Lret_store_nodec:
    movb   $0, VM_asm_for_flags(%r14)       # callee loop cache dies on return
    movl   VM_call_depth(%r14), %eax
    testl  %eax, %eax
    je     .Lret_bail                       # coroutine / top-level: C
    subl   $1, %eax                         # eax = call_depth - 1 (frame index to pop)
    movl   %eax, VM_call_depth(%r14)        # store decremented depth
    shl    $5, %eax                         # * 32 = CF_SIZE
    lea    VM_call_stack(%r14), %rdx        # inline array, not a pointer
    add    %rdx, %rax
    mov    %rax, %r9                        # cf
    movl   CF_frame_index(%r9), %ecx
    movl   %ecx, VM_current_frame(%r14)
    mov    CF_caller_regs(%r9), %r15        # r15 = caller regs (kernel view)
    mov    %r15, VM_registers(%r14)
    movslq CF_base_iter(%r9), %rcx
    movl   %ecx, VM_iterator_depth(%r14)
    mov    VM_iterator_stack(%r14), %rdx
    lea    (%rcx,%rcx,2), %eax              # depth * 3 (three doubles per frame)
    lea    (%rdx,%rax,8), %rdx              # &iterator_stack[depth]
    mov    %rdx, VM_iterator_top(%r14)      # keep the cached frame in step
    movl   CF_base_titer(%r9), %ecx
    movl   %ecx, VM_table_iter_depth(%r14)
    movl   CF_dest_reg(%r9), %ecx
    mov    %r12, (%r15,%rcx,8)              # regs[dest] = ret_val (no decref of old)
    # fallthrough
.Lret_jump:
    movl   CF_return_address(%r9), %r9d     # return pc
    shl    $4, %r9
    lea    (%rbp,%r9), %rbx                 # code base cached in rbp
    mov    (%rbx), %eax                     # dispatch from the jump target
    jmp    *(%r13,%rax,8)
.Lret_bail:
    jmp    asm_kernel_done

# OP_AWAIT (86)
    .p2align 4
.Lop_await:
    movl   8(%rbx), %ecx                       # src reg
    mov    (%r15,%rcx,8), %rax                 # v
    # tagged?
    mov    %rsi, %r10
    mov    %rax, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    asm_kernel_done                              # plain value: C
    shr    $48, %rax
    and    $7, %rax
    cmp    $7, %rax
    jne    asm_kernel_done                              # not future: C
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # fut
    cmpl   $1, 16(%rax)                        # fut->state == 1?
    jne    .Law_pending                        # pending: drive scheduler
    mov    8(%rax), %r11                       # result
    # incref result if tagged
    mov    %rsi, %r10
    mov    %r11, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    mov    %r11, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  # decref old dest if tagged, store
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %rdi                  # old
    mov    %rsi, %r10
    mov    %rdi, %rcx
    and    %r10, %rcx
    cmp    %r10, %rcx
    jne    2f
    push   %r11
    call   .Ldec_ref
    pop    %r11
2:  mov    %r11, (%r15,%r9,8)
    NEXTI

# pending future: drive the scheduler in c, then store the result
.Law_pending:
    # coroutine slice? suspend exactly like the c handler
    mov    VM_current_task(%r14), %r10
    test   %r10, %r10
    jz     .Law_top
    # suspend current task
    # cur->saved_ip = (ip+1) - code  ; cur->saved_dest_reg = dest
    lea    16(%rbx), %rdx
    sub    %rbp, %rdx
    sar    $4, %rdx
    movl   %edx, 92(%r10)                      # cur->saved_ip
    movl   4(%rbx), %ecx
    movl   %ecx, 96(%r10)                      # cur->saved_dest_reg
    # value_decref(cur->awaiting); cur->awaiting = v; value_incref(v)
    mov    104(%r10), %rdi                     # cur->awaiting
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    call   .Ldec_ref
1:  movl   8(%rbx), %ecx                      # src reg
    mov    (%r15,%rcx,8), %rax                # v
    mov    %rax, 104(%r10)                    # cur->awaiting = v
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    2f
    mov    %rax, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
2:  # cur->saved_iter_depth / table_iter_depth / call_depth
    movl   VM_iterator_depth(%r14), %ecx
    movl   %ecx, 136(%r10)
    movl   VM_table_iter_depth(%r14), %ecx
    movl   %ecx, 152(%r10)
    movl   VM_call_depth(%r14), %ecx
    movl   %ecx, 156(%r10)
    # inline future_add_waiter(fut, cur):
    #   grow waiters[] if full, append, incref waiter
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax                 # v (tagged future)
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                          # rax = raw fut
    mov    %rax, %rdi                          # keep fut
    movl   120(%rax), %edx                     # waiter_count
    cmpl   124(%rax), %edx                     # >= waiter_capacity?
    jl     .Laww_append
    # grow: cap = cap ? cap*2 : 4 ; realloc(waiters, 8*cap)
    movl   124(%rax), %esi
    testl  %esi, %esi
    jz     .Laww_cap4
    shll   $1, %esi
    jmp    .Laww_realloc
.Laww_cap4:
    movl   $4, %esi
.Laww_realloc:
    # rax = fut, r10 = cur, rsi = new capacity
    movl   %esi, 124(%rax)                     # fut->waiter_capacity = cap
    push   %rax                                # [fut]
    push   %r10                                # [cur]
    push   %rsi                                # [cap]
    push   %rax                                # pad: align the C call
    mov    112(%rax), %rdi                     # old waiters
    movslq %esi, %rsi
    shl    $3, %rsi                            # 8 * cap
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(realloc)                         # rax = new array
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    pop    %rax                                # drop pad
    pop    %rsi                                # [cap] (unused now)
    pop    %r10                                # cur
    pop    %r11                                # fut (into r11)
    movabs $QNAN_BITS, %rsi                    # restore QNAN constant
    mov    %rax, 112(%r11)                     # fut->waiters = new array
    mov    %r11, %rax                          # rax = fut again
.Laww_append:
    # waiters[count] = cur ; count++
    mov    112(%rax), %r11                     # waiters base
    movl   120(%rax), %edx                     # count
    movslq %edx, %rdx
    mov    %r10, (%r11,%rdx,8)                 # append cur
    incl   %edx
    movl   %edx, 120(%rax)                     # waiter_count++
    # value_incref(MAKE_FUTURE(cur)): tagged cur = QNAN|7<<48|ptr
    movabs $0x7FFF000000000000, %r11           # QNAN | TAG_FUTURE(7)<<48
    or     %r10, %r11                          # tagged waiter value
    mov    %r11, %rdi
    mov    %rsi, %r8                           # save QNAN (inc clobbers? uses rdi only)
    call   .Linc_ref
    mov    %rsi, %r8
    mov    %r10, %rdi                          # r10 = cur preserved
    # pending future with no pool: future_start(vm, fut)
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax
    cmpq   $0, 40(%rax)                        # fut->register_pool @40
    jne    .Law_susp_done
    mov    %r14, %rdi
    mov    %rax, %rsi
    push   %rax
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    sub    $8, %rsp                            # align the c call
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(future_start)
    movabs $QNAN_BITS, %rsi                    # rsi is clobbered by the c call above
    add    $8, %rsp
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    pop    %rax
    movabs $QNAN_BITS, %rsi
.Law_susp_done:
    movl   $0, VM_current_task(%r14)  # leave coroutine mode
    movb   $0, VM_running(%r14)       # stop this slice
    mov    %rbx, %rax                 # return ip (C halt-tail reschedules)
    jmp    asm_kernel_done

.Law_top:
    # top-level await: drive the scheduler in C
    sub    $80, %rsp                           # saves@0..40, result@48 (16-aligned)
    mov    %rbx, 0(%rsp)
    mov    %rsi, 8(%rsp)
    mov    %r12, 16(%rsp)
    mov    %r13, 24(%rsp)
    mov    %r14, 32(%rsp)
    mov    %r15, 40(%rsp)
    movl   8(%rbx), %ecx                      # src reg
    mov    (%r15,%rcx,8), %rsi                # v (target)
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, 48(%rsp)                     # result = NONE
    lea    48(%rsp), %rdx                     # &result
    mov    %r14, %rdi                         # vm
    vzeroupper
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_drive_until)
    movabs $QNAN_BITS, %rsi                   # rsi is clobbered by the c call above
    mov    0(%rsp), %rbx
    mov    8(%rsp), %rsi
    mov    16(%rsp), %r12
    mov    24(%rsp), %r13
    mov    32(%rsp), %r14
    mov    40(%rsp), %r15
    mov    VM_registers(%r14), %r15           # pool may have moved
    testb  %al, %al
    jz     .Law_pending_done
    mov    48(%rsp), %r11                     # result value
    mov    %rsi, %r10
    mov    %r11, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    mov    %r11, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
1:  movl   4(%rbx), %r9d                      # dest
    mov    (%r15,%r9,8), %rdi
    mov    %rsi, %r10
    mov    %rdi, %rcx
    and    %r10, %rcx
    cmp    %r10, %rcx
    jne    2f
    call   .Ldec_ref
2:  mov    %r11, (%r15,%r9,8)
.Law_pending_done:
    add    $80, %rsp
    NEXTI

# OP_ASYNC_CALL_BUILTIN (87)

    .p2align 4
.Lop_async_call_builtin:
    movl   12(%rbx), %eax                      # argc
    shl    $3, %rax
    add    $72, %rax
    and    $-16, %rax
    sub    %rax, %rsp
    movl   12(%rbx), %r8d
    movl   VM_args_top(%r14), %r9d
    sub    %r8d, %r9d
    xor    %edx, %edx
.Lacb_copy:
    cmpl   %r8d, %edx
    jge    .Lacb_copied
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r10
    mov    (%r10,%rcx,8), %r11
    mov    %r11, (%rsp,%rdx,8)
    inc    %edx
    jmp    .Lacb_copy
.Lacb_copied:
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    lea    8(%rsp,%rcx), %r10
    mov    %rbx, 0(%r10)
    mov    %rsi, 8(%r10)
    mov    %r12, 16(%r10)
    mov    %r13, 24(%r10)
    mov    %r14, 32(%r10)
    mov    %r15, 40(%r10)
    movabs $TAG_NONE_ENC, %r11
    mov    %r11, -8(%r10)
    # name from the constant pool (needed by every dispatch path)
    mov    VM_chunk(%r14), %r11
    mov    CHUNK_constants(%r11), %r11
    movl   8(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %r11
    mov    8(%r11), %r11                         # name (char*)
    # per-pc handler cache (same gate as the synchronous call site)
    mov    %rbx, %rax
    sub    %rbp, %rax
    sar    $4, %rax                              # pc
    mov    VM_builtin_cache(%r14), %rcx
    test   %rcx, %rcx
    jz     .Lacb_resolve
    cmpl   VM_builtin_cache_cap(%r14), %eax
    jae    .Lacb_plain
    mov    (%rcx,%rax,8), %r9
    cmpq   $1, %r9
    je     .Lacb_plain
    test   %r9, %r9
    jz     .Lacb_resolve
    movb   $1, VM_builtin_async(%r14)          # builtin_async = true
    mov    %r14, %rdi
    mov    %r11, %rsi                           # name
    movl   12(%rbx), %edx                       # argc
    mov    %rsp, %rcx                           # args*
    lea    -8(%r10), %r8                        # &result
    push   %r10
    push   %rax                                  # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
#ifdef _WIN32
    # native-abi fn pointer: reshuffle the SysV layout into the shim's
    # (fn, vm, name, argc, args, result) argument order
    mov    %r9, %rax
    mov    %r8, %r9
    mov    %rcx, %r8
    mov    %rdx, %rcx
    mov    %rsi, %rdx
    mov    %rdi, %rsi
    mov    %rax, %rdi
    call   CC(builtin_indirect)
#else
    call   *%r9
#endif
    movzbl %al, %eax
    add    $8, %rsp
    pop    %r10
    movb   $0, VM_builtin_async(%r14)         # clear flag
    jmp    .Lacb_stash
.Lacb_resolve:
    movb   $1, VM_builtin_async(%r14)          # builtin_async = true
    mov    %r14, %rdi
    mov    %rax, %rsi                           # pc
    mov    %r11, %rdx                           # name
    movl   12(%rbx), %ecx                       # argc
    mov    %rsp, %r8                            # args*
    lea    -8(%r10), %r9                        # &result
    push   %r10
    push   %rax                                  # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_asm_builtin_slow)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    movzbl %al, %eax
    add    $8, %rsp
    pop    %r10
    movb   $0, VM_builtin_async(%r14)         # clear flag
    jmp    .Lacb_stash
.Lacb_plain:
    movb   $1, VM_builtin_async(%r14)          # builtin_async = true
    mov    %r14, %rdi
    mov    %r11, %rsi                           # name
    movl   12(%rbx), %edx                       # argc
    mov    %rsp, %rcx                           # args*
    lea    -8(%r10), %r8                        # &result
    push   %r10
    push   %rax                                  # alignment pad
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(vm_call_builtin)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    movzbl %al, %eax
    add    $8, %rsp
    pop    %r10
    movb   $0, VM_builtin_async(%r14)         # clear flag
.Lacb_stash:
    mov    %eax, 48(%r10)
    mov    40(%r10), %r15
    mov    32(%r10), %r14
    mov    24(%r10), %r13
    mov    16(%r10), %r12
    mov    8(%r10), %rsi
    mov    0(%r10), %rbx
    movl   12(%rbx), %r8d
    movl   VM_args_top(%r14), %r9d
    sub    %r8d, %r9d
    xor    %edx, %edx
.Lacb_decref:
    cmpl   %r8d, %edx
    jge    .Lacb_popped
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r11
    mov    (%r11,%rcx,8), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lacb_nodec
    push   %rdx
    push   %r8
    push   %r9
    push   %r10
    call   .Ldec_ref
    pop    %r10
    pop    %r9
    pop    %r8
    pop    %rdx
.Lacb_nodec:
    inc    %edx
    jmp    .Lacb_decref
.Lacb_popped:
    movl   12(%rbx), %ecx
    subl   %ecx, VM_args_top(%r14)
    movl   4(%rbx), %eax
    mov    VM_frame_used(%r14), %r11
    mov    VM_current_frame(%r14), %ecx
    mov    (%r11,%rcx,4), %edx
    cmp    %edx, %eax
    jl     .Lacb_noFU
    mov    %eax, %edx
    addl   $1, %edx
    mov    %edx, (%r11,%rcx,4)
.Lacb_noFU:
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    lea    (%rsp,%rcx), %r10
    mov    48(%r10), %eax
    test   %eax, %eax
    jnz    .Lacb_ok
    movabs $TAG_NONE_ENC, %rax
    mov    %rax, (%r10)
.Lacb_ok:
    mov    (%r10), %rax
    movl   4(%rbx), %r9d
    # dec old dest if tagged
    mov    (%r15,%r9,8), %rdi
    mov    %rsi, %r10
    mov    %rdi, %rcx
    and    %r10, %rcx
    cmp    %r10, %rcx
    jne    1f
    push   %rax
    call   .Ldec_ref
    pop    %rax
1:  mov    %rax, (%r15,%r9,8)
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    add    $72, %rcx
    and    $-16, %rcx
    add    %rcx, %rsp
    NEXTI

# OP_ASYNC_CALL (88)
    .p2align 4
.Lop_async_call:
    sub    $48, %rsp                   # pad 16 + saves(32) => aligned calls
    mov    %rbx, 8(%rsp)
    mov    %rsi, 16(%rsp)
    mov    %r12, 24(%rsp)
    mov    %r13, 32(%rsp)              # r13 = DISPATCH TABLE: must survive
    # fut = malloc(160)
    mov    $160, %edi
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(malloc)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    test   %rax, %rax
    jz     .Lac88_bail
    mov    %rax, %r12                  # fut
    # fut_args = argc ? malloc(8 * argc) : NULL
    movl   12(%rbx), %ecx
    test   %ecx, %ecx
    jz     .Lac88_noargs
    movslq %ecx, %rdi
    shl    $3, %rdi
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(malloc)
    movabs $QNAN_BITS, %rsi            # rsi is clobbered by the c call above
    test   %rax, %rax
    jz     .Lac88_bail
    mov    %rax, %r13                  # fut_args
    jmp    .Lac88_init
.Lac88_noargs:
    xor    %r13, %r13
.Lac88_init:
    mov    %r13, 32(%r12)               # fut->args
    movl   $1, 0(%r12)                  # ref_count
    movl   $7, 4(%r12)                  # type = VAL_FUTURE
    movabs $TAG_NONE_ENC, %r10
    mov    %r10, 8(%r12)                # result = NONE
    movl   $0, 16(%r12)                 # state = 0 (int field)
    movl   8(%rbx), %eax
    movl   %eax, 20(%r12)               # func_idx
    movl   12(%rbx), %eax
    movl   %eax, 24(%r12)               # arg_count
    # zero frame/ownership/waiter blocks (40..84, 112..124, 156)
    movq   $0, 40(%r12)
    movq   $0, 48(%r12)
    movq   $0, 56(%r12)
    movq   $0, 64(%r12)
    movl   $0, 72(%r12)
    movl   $0, 76(%r12)
    movl   $0, 80(%r12)
    movb   $0, 84(%r12)
    movl   $-1, 88(%r12)                         # frame_idx
    movl   $0, 92(%r12)                          # saved_ip
    movl   $-1, 96(%r12)                         # saved_dest_reg
    mov    %r10, 104(%r12)                       # awaiting = NONE
    movq   $0, 112(%r12)                         # waiters
    movl   $0, 120(%r12)                         # waiter_count
    movl   $0, 124(%r12)                         # waiter_capacity
    movl   $-1, 128(%r12)                        # saved_iter_depth
    movl   $-1, 132(%r12)                        # saved_table_iter_depth
    movl   $0, 156(%r12)                         # saved_call_depth
    # capture args: incref tagged, copy to fut->args[i]
    movl   12(%rbx), %r8d                        # argc
    movl   VM_args_top(%r14), %r9d               # args_top
    sub    %r8d, %r9d                            # base
    xor    %edx, %edx
.Lac88_cap:
    cmpl   %r8d, %edx
    jge    .Lac88_capped
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r11
    mov    (%r11,%rcx,8), %rax                   # a
    mov    %rsi, %r10
    mov    %rax, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    .Lac88_skip_inc
    push   %rdx
    push   %rax
    mov    %rax, %rdi                          # the test clobbered rdi: reload
    call   .Linc_ref
    pop    %rax
    pop    %rdx
.Lac88_skip_inc:
    mov    %r13, %rcx
    mov    %rax, (%rcx,%rdx,8)                 # fut->args[i] = a
    inc    %edx
    jmp    .Lac88_cap
.Lac88_capped:
    movl   12(%rbx), %ecx
    subl   %ecx, VM_args_top(%r14)
    # dec old dest if tagged; store MAKE_FUTURE(fut)
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %rdi
    mov    %rsi, %r10
    mov    %rdi, %rax
    and    %r10, %rax
    cmp    %r10, %rax
    jne    2f
    call   .Ldec_ref
2:  # store tagged fut into dest; keep r12 = UNTAGGED fut for CC(future_start)
    movabs $0x7FFF000000000000, %r10  # QNAN | TAG_FUTURE<<48
    mov    %r12, %rax
    or     %r10, %rax
    mov    %rax, (%r15,%r9,8)
    # future_start(vm, fut)
    mov    %r14, %rdi
    mov    %r12, %rsi
    call   .Lfor_flush              # drop the loop cache before c code
    call   CC(future_start)
    movabs $QNAN_BITS, %rsi           # rsi is clobbered by the c call above
    # restore (r13 = dispatch table back!)
    mov    8(%rsp), %rbx
    mov    16(%rsp), %rsi
    mov    24(%rsp), %r12
    mov    32(%rsp), %r13
    add    $48, %rsp
    NEXTI

.Lac88_bail:
    mov    8(%rsp), %rbx
    mov    16(%rsp), %rsi
    mov    24(%rsp), %r12
    mov    32(%rsp), %r13
    add    $48, %rsp
    jmp    asm_kernel_done

# OP_LOAD_GLOBAL (89)
    .p2align 4
.Lop_load_global:
    movl   4(%rbx), %r9d                      # dest reg
    movl   8(%rbx), %edx                      # global idx
    mov    VM_globals(%r14), %rdi
    mov    (%rdi,%rdx,8), %r12                # gv in a callee-saved register
    mov    %rsi, %r11
    mov    %r12, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f                                 # plain global: no incref
    mov    %r12, %rdi                         # the test clobbered rdi: reload
    call   .Linc_ref                          # r12 survives the helper
1:  movl   4(%rbx), %r9d                      # dest reg (r9 is volatile)
    mov    (%r15,%r9,8), %rdi                 # old value in the dest slot
    mov    %rsi, %r11
    mov    %rdi, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    2f
    call   .Ldec_ref                          # tagged old: r12 still safe
2:  mov    %r12, (%r15,%r9,8)                 # publish the global
    NEXTI

# mirror of load
    .p2align 4
.Lop_store_global:
    movl   4(%rbx), %ecx                      # src reg
    movl   8(%rbx), %edx                      # global idx
    mov    (%r15,%rcx,8), %r12                # sv in a callee-saved register
    mov    %rsi, %r11
    mov    %r12, %rdi
    and    %r11, %rdi
    cmp    %r11, %rdi
    jne    1f
    mov    %r12, %rdi                         # the test clobbered rdi: reload
    call   .Linc_ref                          # r12 survives the helper
1:  movl   8(%rbx), %edx                      # idx (volatile: reload)
    mov    VM_globals(%r14), %rdi
    mov    (%rdi,%rdx,8), %rdi                # old global
    mov    %rsi, %r11
    mov    %rdi, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    2f
    call   .Ldec_ref                          # tagged old: r12 still safe
2:  movl   8(%rbx), %edx                      # idx: reload after the call
    mov    VM_globals(%r14), %rdi
    mov    %r12, (%rdi,%rdx,8)               # store the source value
    NEXTI

# OP_HALT (91)
    .p2align 4
.Lop_halt:
    movb   $0, VM_running(%r14)
    jmp    asm_kernel_done

# fallback: any unlisted opcode (table holes) : return ip to C

    .p2align 4
.Lop_bail:
    jmp    asm_kernel_done

# 256-slot opcode dispatch table (unset slots : .Lop_bail)
    .data
    .balign 16
.Lhandles_bitmap:
    .quad -1                                # same 0xffff..ffff bytes as the
    .quad 0                                 # upstream filler, without the
                                            # assembler's truncation warning
    .balign 256

# slot : handler label. writable and exported: the c side swaps the
# gate-affected slots between the bridged and bridge-CC(free) handler variants
# whenever the jit context appears or goes away (vm_asm_set_jit_gates)
    .globl  EXT(vm_asm_opcode_table)
EXT(vm_asm_opcode_table):
.Lopcode_table:
    .quad .Lop_move                # 0
    .quad .Lop_load_const          # 1
    .quad .Lop_load_num_imm        # 2
    .quad .Lop_load_num            # 3
    .quad .Lop_load_bool           # 4
    .quad .Lop_load_none           # 5
    .quad .Lop_add                 # 6
    .quad .Lop_sub                 # 7
    .quad .Lop_mul                 # 8
    .quad .Lop_div                 # 9
    .quad .Lop_mod                 # 10
    .quad .Lop_add_imm             # 11
    .quad .Lop_sub_imm             # 12
    .quad .Lop_mul_imm             # 13
    .quad .Lop_div_imm             # 14
    .quad .Lop_mod_imm             # 15
    .quad .Lop_neg                 # 16
    .quad .Lop_inc                 # 17
    .quad .Lop_dec                 # 18
    .quad .Lop_jump                # 19
    .quad .Lop_jump_if_false       # 20
    .quad .Lop_jump_if_eq          # 21
    .quad .Lop_jump_if_neq         # 22
    .quad .Lop_eq_num              # 23
    .quad .Lop_neq_num             # 24
    .quad .Lop_lt_num              # 25
    .quad .Lop_gt_num              # 26
    .quad .Lop_lte_num             # 27
    .quad .Lop_gte_num             # 28
    .quad .Lop_eq_imm              # 29
    .quad .Lop_neq_imm             # 30
    .quad .Lop_lt_imm              # 31
    .quad .Lop_gt_imm              # 32
    .quad .Lop_lte_imm             # 33
    .quad .Lop_gte_imm             # 34
    .quad .Lop_jump_if_none        # 35
    .quad .Lop_jump_if_not_none    # 36
    .quad .Lop_jump_match_num      # 37
    .quad .Lop_jump_match_str      # 38
    .quad .Lop_jump_match_bool     # 39
    .quad .Lop_jump_match_none     # 40
    .quad .Lop_jump_table          # 41
    .quad .Lop_switch_str          # 42
    .quad .Lop_switch_num          # 43
    .quad .Lop_cmp_eq              # 44
    .quad .Lop_cmp_neq             # 45
    .quad .Lop_cmp_eq_num          # 46
    .quad .Lop_cmp_neq_num         # 47
    .quad .Lop_cmp_lt              # 48
    .quad .Lop_cmp_gt              # 49
    .quad .Lop_cmp_lte             # 50
    .quad .Lop_cmp_gte             # 51
    .quad .Lop_for_init            # 52
    .quad .Lop_for_next            # 53
    .quad .Lop_for_next_loop       # 54
    .quad .Lop_table_iter_init     # 55
    .quad .Lop_table_iter_next     # 56
    .quad .Lop_table_iter_next_kv  # 57
    .quad .Lop_pop_iter            # 59
    .quad .Lop_pop_table_iter      # 59
    .quad .Lop_table_get           # 60
    .quad .Lop_table_get_const     # 61
    .quad .Lop_table_get_int       # 62
    .quad .Lop_table_get_num       # 63
    .quad .Lop_get_key_str         # 64
    .quad .Lop_table_set           # 65
    .quad .Lop_table_set_const     # 66
    .quad .Lop_table_set_int       # 67
    .quad .Lop_table_set_num       # 68
    .quad .Lop_set_key_str         # 69
    .quad .Lop_table_append        # 70
    .quad .Lop_new_table           # 71
    .quad .Lop_load_table          # 72
    .quad .Lop_concat              # 73
    .quad .Lop_and                 # 74
    .quad .Lop_or                  # 75
    .quad .Lop_push_arg            # 76
    .quad .Lop_call                # 77
    .quad .Lop_call_builtin        # 78
    .quad .Lop_call_0              # 79
    .quad .Lop_call_1              # 80
    .quad .Lop_call_2              # 81
    .quad .Lop_return              # 82
    .quad .Lop_return_num          # 83
    .quad .Lop_return_num_imm      # 84
    .quad .Lop_return_bool         # 85
    .quad .Lop_return_none         # 86
    .quad .Lop_await               # 87
    .quad .Lop_async_call_builtin  # 88
    .quad .Lop_async_call          # 89
    .quad .Lop_load_global         # 90
    .quad .Lop_store_global        # 91
    .quad .Lop_halt                # 92
    .quad .Lop_bail             # 93
    .quad .Lop_bail             # 94
    .quad .Lop_bail             # 95
    .quad .Lop_bail             # 96
    .quad .Lop_bail             # 97
    .quad .Lop_bail             # 98
    .quad .Lop_bail             # 99
    .quad .Lop_bail             # 100
    .quad .Lop_bail             # 101
    .quad .Lop_bail             # 102
    .quad .Lop_bail             # 103
    .quad .Lop_bail             # 104
    .quad .Lop_bail             # 105
    .quad .Lop_bail             # 106
    .quad .Lop_bail             # 107
    .quad .Lop_bail             # 108
    .quad .Lop_bail             # 109
    .quad .Lop_bail             # 110
    .quad .Lop_bail             # 111
    .quad .Lop_bail             # 112
    .quad .Lop_bail             # 113
    .quad .Lop_bail             # 114
    .quad .Lop_bail             # 115
    .quad .Lop_bail             # 116
    .quad .Lop_bail             # 117
    .quad .Lop_bail             # 118
    .quad .Lop_bail             # 119
    .quad .Lop_bail             # 120
    .quad .Lop_bail             # 121
    .quad .Lop_bail             # 122
    .quad .Lop_bail             # 123
    .quad .Lop_bail             # 124
    .quad .Lop_bail             # 125
    .quad .Lop_bail             # 126
    .quad .Lop_bail             # 127
    .quad .Lop_bail             # 128
    .quad .Lop_bail             # 129
    .quad .Lop_bail             # 130
    .quad .Lop_bail             # 131
    .quad .Lop_bail             # 132
    .quad .Lop_bail             # 133
    .quad .Lop_bail             # 134
    .quad .Lop_bail             # 135
    .quad .Lop_bail             # 136
    .quad .Lop_bail             # 137
    .quad .Lop_bail             # 138
    .quad .Lop_bail             # 139
    .quad .Lop_bail             # 140
    .quad .Lop_bail             # 141
    .quad .Lop_bail             # 142
    .quad .Lop_bail             # 143
    .quad .Lop_bail             # 144
    .quad .Lop_bail             # 145
    .quad .Lop_bail             # 146
    .quad .Lop_bail             # 147
    .quad .Lop_bail             # 148
    .quad .Lop_bail             # 149
    .quad .Lop_bail             # 150
    .quad .Lop_bail             # 151
    .quad .Lop_bail             # 152
    .quad .Lop_bail             # 153
    .quad .Lop_bail             # 154
    .quad .Lop_bail             # 155
    .quad .Lop_bail             # 156
    .quad .Lop_bail             # 157
    .quad .Lop_bail             # 158
    .quad .Lop_bail             # 159
    .quad .Lop_bail             # 160
    .quad .Lop_bail             # 161
    .quad .Lop_bail             # 162
    .quad .Lop_bail             # 163
    .quad .Lop_bail             # 164
    .quad .Lop_bail             # 165
    .quad .Lop_bail             # 166
    .quad .Lop_bail             # 167
    .quad .Lop_bail             # 168
    .quad .Lop_bail             # 169
    .quad .Lop_bail             # 170
    .quad .Lop_bail             # 171
    .quad .Lop_bail             # 172
    .quad .Lop_bail             # 173
    .quad .Lop_bail             # 174
    .quad .Lop_bail             # 175
    .quad .Lop_bail             # 176
    .quad .Lop_bail             # 177
    .quad .Lop_bail             # 178
    .quad .Lop_bail             # 179
    .quad .Lop_bail             # 180
    .quad .Lop_bail             # 181
    .quad .Lop_bail             # 182
    .quad .Lop_bail             # 183
    .quad .Lop_bail             # 184
    .quad .Lop_bail             # 185
    .quad .Lop_bail             # 186
    .quad .Lop_bail             # 187
    .quad .Lop_bail             # 188
    .quad .Lop_bail             # 189
    .quad .Lop_bail             # 190
    .quad .Lop_bail             # 191
    .quad .Lop_bail             # 192
    .quad .Lop_bail             # 193
    .quad .Lop_bail             # 194
    .quad .Lop_bail             # 195
    .quad .Lop_bail             # 196
    .quad .Lop_bail             # 197
    .quad .Lop_bail             # 198
    .quad .Lop_bail             # 199
    .quad .Lop_bail             # 200
    .quad .Lop_bail             # 201
    .quad .Lop_bail             # 202
    .quad .Lop_bail             # 203
    .quad .Lop_bail             # 204
    .quad .Lop_bail             # 205
    .quad .Lop_bail             # 206
    .quad .Lop_bail             # 207
    .quad .Lop_bail             # 208
    .quad .Lop_bail             # 209
    .quad .Lop_bail             # 210
    .quad .Lop_bail             # 211
    .quad .Lop_bail             # 212
    .quad .Lop_bail             # 213
    .quad .Lop_bail             # 214
    .quad .Lop_bail             # 215
    .quad .Lop_bail             # 216
    .quad .Lop_bail             # 217
    .quad .Lop_bail             # 218
    .quad .Lop_bail             # 219
    .quad .Lop_bail             # 220
    .quad .Lop_bail             # 221
    .quad .Lop_bail             # 222
    .quad .Lop_bail             # 223
    .quad .Lop_bail             # 224
    .quad .Lop_bail             # 225
    .quad .Lop_bail             # 226
    .quad .Lop_bail             # 227
    .quad .Lop_bail             # 228
    .quad .Lop_bail             # 229
    .quad .Lop_bail             # 230
    .quad .Lop_bail             # 231
    .quad .Lop_bail             # 232
    .quad .Lop_bail             # 233
    .quad .Lop_bail             # 234
    .quad .Lop_bail             # 235
    .quad .Lop_bail             # 236
    .quad .Lop_bail             # 237
    .quad .Lop_bail             # 238
    .quad .Lop_bail             # 239
    .quad .Lop_bail             # 240
    .quad .Lop_bail             # 241
    .quad .Lop_bail             # 242
    .quad .Lop_bail             # 243
    .quad .Lop_bail             # 244
    .quad .Lop_bail             # 245
    .quad .Lop_bail             # 246
    .quad .Lop_bail             # 247
    .quad .Lop_bail             # 248
    .quad .Lop_bail             # 249
    .quad .Lop_bail             # 250
    .quad .Lop_bail             # 251
    .quad .Lop_bail             # 252
    .quad .Lop_bail             # 253
    .quad .Lop_bail             # 254
    .quad .Lop_bail             # 255

# vm_asm_gate_pairs — {opcode, gated entry, gate-CC(free) entry}
# ifdef SINTER_JIT_ENABLED
    .globl  EXT(vm_asm_gate_pairs)
    .balign 8
EXT(vm_asm_gate_pairs):
    .quad 19,  .Lop_jump,                .Lop_jump_ngate
    .quad 21,  .Lop_jump_if_eq,          .Lop_jump_if_eq_ngate
    .quad 22,  .Lop_jump_if_neq,         .Lop_jump_if_neq_ngate
    .quad 23,  .Lop_eq_num,               .Lop_eq_num_ngate
    .quad 24,  .Lop_neq_num,             .Lop_neq_num_ngate
    .quad 25,  .Lop_lt_num,               .Lop_lt_num_ngate
    .quad 26,  .Lop_gt_num,               .Lop_gt_num_ngate
    .quad 27,  .Lop_lte_num,             .Lop_lte_num_ngate
    .quad 28,  .Lop_gte_num,             .Lop_gte_num_ngate
    .quad 29,  .Lop_eq_imm,               .Lop_eq_imm_ngate
    .quad 30,  .Lop_neq_imm,             .Lop_neq_imm_ngate
    .quad 31,  .Lop_lt_imm,               .Lop_lt_imm_ngate
    .quad 32,  .Lop_gt_imm,               .Lop_gt_imm_ngate
    .quad 33,  .Lop_lte_imm,             .Lop_lte_imm_ngate
    .quad 34,  .Lop_gte_imm,             .Lop_gte_imm_ngate
    .quad 35,  .Lop_jump_if_none,        .Lop_jump_if_none_ngate
    .quad 36,  .Lop_jump_if_not_none,    .Lop_jump_if_not_none_ngate
    .quad 41,  .Lop_jump_table,          .Lop_jump_table_ngate
    .quad 53,  .Lop_for_next,           .Lop_for_next_ngate
    .quad 54,  .Lop_for_next_loop,      .Lop_for_next_loop_ngate
    .quad 56,  .Lop_table_iter_next,    .Lop_table_iter_next_ngate
    .quad 57,  .Lop_table_iter_next_kv, .Lop_table_iter_next_kv_ngate
    .quad 77,  .Lop_call,               .Lop_call_ngate
    .quad 79,  .Lop_call_0,             .Lop_call_0_njit
    .quad 80,  .Lop_call_1,             .Lop_call_1_njit
    .quad 81,  .Lop_call_2,             .Lop_call_2_njit
    .quad -1,  0, 0
# endif

# mark the stack non-executable
#if defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
