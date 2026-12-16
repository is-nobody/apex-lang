# source/core/vm_asm_x86-64.S
# Implementation of ASM x86-64 VM for Apex language
# https://github.com/is-nobody/apex-lang
# MIT license

# struct offsets
    .equ VM_registers,       0x28
    .equ VM_current_frame,   0x30
    .equ VM_chunk,          0x8258
    .equ VM_code,           0x8260
    .equ VM_running,        0x826C     # 33388 probed
    .equ VM_iterator_stack, 0x8278
    .equ VM_iterator_depth, 0x8280
    .equ VM_current_task,   CURRENT_TASK_OFF  # jit-dependent: probed 0x16300
# ifdef APEX_JIT_ENABLED
    .equ CURRENT_TASK_OFF,  0x162F0
    .equ VM_jit,            0x162C8    # jitcontext* jit (only when APEX_JIT_ENABLED)
# else
    .equ CURRENT_TASK_OFF,  0x162E8
    .equ VM_jit,            0x162C8    # offset unused without the jit (reads guarded)
# endif
    .equ VM_args_stack,     72         # value args_stack[64]
    .equ VM_args_top,       584        # int args_top
    .equ VM_MAX_ARGS_STACK, 64
    .equ CHUNK_constants,   0x10
    .equ CHUNK_functions,   0x30

    # VM fields (JIT-enabled layout, probes above)
    .equ VM_globals,        0x38       # value* globals
    .equ VM_register_pool,  0x0        # value* register_pool
    .equ VM_call_stack,     0x250      # inline frame array (use lea)
    .equ VM_call_depth,     0x8250     # int call_depth
    .equ VM_frame_offset,   0x8        # int* frame_offset
    .equ VM_frame_capacity, 0x10       # int* frame_capacity
    .equ VM_pool_capacity, 0x20
    .equ VM_frame_used,     0x18
    .equ VM_had_error,      0x825D     # unused dead constant
    .equ VM_table_iter_depth, 0xE290   # int table_iter_depth (58000)
    .equ VM_table_iters,     0xE288    # tableiterstate* table_iters (57992)

    # TableIterState (32 bytes)
    .equ TI_table,           0
    .equ TI_array_index,    8
    .equ TI_bucket_index,  12
    .equ TI_current_entry, 16
    .equ TI_start_gen,     24

    # CallFrame (32 bytes)
    .equ CF_return_address,  0
    .equ CF_base_iter,       4
    .equ CF_base_titer,     8
    .equ CF_frame_index,    12
    .equ CF_dest_reg,       16
    .equ CF_caller_regs,    24
    .equ CF_SIZE,            32

    # FunctionInfo (40 bytes)
    .equ FN_address,        8      # re-probed round 9
    .equ FN_max_registers, 20
    .equ FN_SIZE,           40

    # StringObject
    .equ STR_hash,          8
    .equ STR_hash_computed, 12
    .equ STR_length,        16
    .equ STR_chars,         20
    .equ STR_CHARS,         STR_chars   # alias used by concat codegen

    # Table
    .equ TBL_array_part,    24
    .equ TBL_generation,   40
    .equ TBL_hash_count,   20
    .equ TBL_array_capacity, 32
    .equ TBL_array_count,   36

    .equ QNAN_BITS,         0x7FF8000000000000
    .equ PTR_MASK,          0x0000FFFFFFFFFFFF
    .equ TAG_NONE_ENC,      0x7FF8000000000000   # MAKE_NONE()
    .equ TAG_NAN_ENC,       0x7FFE000000000000   # QNAN | TAG_NAN<<48
    .equ TAG_BOOL_ENC,      0x7FFA000000000000   # MAKE_QNAN(TAG_BOOL)
    .equ TAG_STRING_ENC,    0x7FFB000000000000   # MAKE_QNAN(TAG_STRING) = QNAN | 3<<48
    .equ TAG_TABLE_ENC,     0x7FFC000000000000   # QNAN | TAG_TABLE(4)<<48
    .equ TAG_FUNCTION_ENC,  0x7FFD000000000000   # QNAN | TAG_FUNCTION(5)<<48
    .equ TAG_BOOL_TRUE,    0x7FFA000000000001   # MAKE_BOOL(true)
    .equ TAG_BOOL_FALSE,   0x7FFA000000000000   # MAKE_BOOL(false)

# bool vm_math_amd64_handles(int opcode) — ownership query for the c side
    .globl  vm_math_amd64_handles
    .type   vm_math_amd64_handles, @function
vm_math_amd64_handles:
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
    cmpl   $61, %ecx  # OP_TABLE_GET_INT (61)
    je     8f
    cmpl   $64, %ecx  # OP_TABLE_SET_INT (64)
    je     8f
    cmpl   $75, %ecx  # OP_PUSH_ARG (75)
    je     8f
5:  cmpl   $69, %ecx  # OP_TABLE_APPEND (69)
    je     8f
    cmpl   $73, %ecx  # OP_AND (73)
    je     8f
    cmpl   $74, %ecx  # OP_OR (74)
    je     8f
6:  cmpl   $38, %ecx  # OP_JUMP_MATCH_STR (38)
    je     8f
    cmpl   $41, %ecx  # OP_JUMP_TABLE (41)
    je     8f
    cmpl   $56, %ecx  # OP_TABLE_ITER_NEXT (56)
    je     8f
    cmpl   $38, %ecx  # OP_JUMP_MATCH_STR (38)
    je     8f
    cmpl   $42, %ecx  # OP_SWITCH_STR (42)
    je     8f
    cmpl   $43, %ecx  # OP_SWITCH_NUM (43)
    je     8f
    cmpl   $81, %ecx  # OP_RETURN (81)
    je     8f
    cmpl   $82, %ecx  # OP_RETURN_NUM (82)
    je     8f
    cmpl   $83, %ecx  # OP_RETURN_NUM_IMM (83)
    je     8f
    cmpl   $84, %ecx  # OP_RETURN_BOOL (84)
    je     8f
    cmpl   $85, %ecx  # OP_RETURN_NONE (85)
    je     8f
    cmpl   $89, %ecx  # OP_LOAD_GLOBAL (89)
    je     8f
    cmpl   $90, %ecx  # OP_STORE_GLOBAL (90)
    je     8f
    cmpl   $78, %ecx  # OP_CALL_0 (78)
    je     8f
    cmpl   $79, %ecx  # OP_CALL_1 (79)
    je     8f
    cmpl   $80, %ecx  # OP_CALL_2 (80)
    je     8f
    cmpl   $55, %ecx  # OP_TABLE_ITER_INIT (55)
    je     8f
    cmpl   $56, %ecx  # OP_TABLE_ITER_NEXT (56)
    je     8f
    cmpl   $66, %ecx  # OP_TABLE_SET_INT (66)
    je     8f
    cmpl   $91, %ecx  # OP_HALT (91)
    je     8f
    cmpl   $57, %ecx  # OP_POP_ITER (57)
    je     8f
    cmpl   $58, %ecx  # OP_POP_TABLE_ITER (58)
    je     8f
    cmpl   $62, %ecx  # OP_TABLE_GET_NUM (62)
    je     8f
    cmpl   $67, %ecx  # OP_TABLE_SET_NUM (67)
    je     8f
    cmpl   $70, %ecx  # OP_NEW_TABLE (70)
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
    .size   vm_math_amd64_handles, .-vm_math_amd64_handles

# vm_asm_x86_64_run(vm, ip): consumes instructions until halt/bail/suspend
    .globl  vm_asm_x86_64_run
    .type   vm_asm_x86_64_run, @function
vm_asm_x86_64_run:
    push   %rbx
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    mov    %rdi, %r14                  # r14 = VM*
    mov    %rsi, %rbx                  # rbx = ip
    vzeroupper                         # clean AVX state left by C code
    mov    VM_registers(%r14), %r15
    movabs $QNAN_BITS, %rsi            # constants cached in volatile regs
    lea    .Lopcode_table(%rip), %r13  # r13 = dispatch table
.Ldispatch:
    mov    (%rbx), %eax                # opcode
    mov    (%r13,%rax,8), %rax
    jmp    *%rax
.Ldone:
    mov    %rbx, %rax                  # return ip for the C loop
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rbx
    ret
    .size   vm_asm_x86_64_run, .-vm_asm_x86_64_run

# nexti — advance one 16-byte instruction, decode, dispatch
    .macro NEXTI
    add    $16, %rbx
    jmp    .Ldispatch
    .endm

# try_jit_loop — at a potential native-loop entry
    .macro TRY_JIT_LOOP
# ifdef APEX_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     9f                                # no jit: scalar path
    sub    $16, %rsp                         # keep the c stack 16-aligned
    mov    %rsi, (%rsp)                      # home the QNAN constant
    vzeroupper
    mov    %r14, %rdi                        # vm
    mov    %rbx, %rsi                        # ip
    call   vm_asm_jit_loop_bridge@PLT
    mov    (%rsp), %rsi                      # restore the kernel constant
    add    $16, %rsp
    test   %rax, %rax
    jz     9f                                # no kernel covers this pc
    mov    %rax, %rbx                        # rbx = resume ip
    mov    VM_registers(%r14), %r15          # reload regs (pool may move)
    cmpb   $0, VM_running(%r14)
    je     .Ldone                            # the native loop stopped the vm
    jmp    .Ldispatch
9:
# endif
    .endm

# .Ldec_ref — inline value_decref
.Ldec_ref:
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Ldec_ret                        # plain number: no-op
    mov    %rdi, %rcx
    shr    $48, %rcx
    and    $7, %ecx
    cmpl   $3, %ecx                         # TAG_STRING
    je     .Ldec_string
    cmpl   $4, %ecx                         # TAG_TABLE
    je     .Ldec_table
    cmpl   $7, %ecx                         # TAG_FUTURE
    je     .Ldec_future
.Ldec_ret:
    ret                                     # none/BOOL/FUNCTION/NAN: no-op
.Ldec_string:
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    movabs $PTR_MASK, %rax
    and    %rax, %rdi
    mov    (%rdi), %eax                     # header.ref_count
    cmp    $0x7FFFFFFF, %eax
    je     .Ldec_string_done                # interned immortal
    sub    $1, %eax
    mov    %eax, (%rdi)
    jne    .Ldec_string_done
    vzeroupper
    push   %rsi
    call   free@PLT                         # free the string object
    pop    %rsi
.Ldec_string_done:
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    ret                                     # return to the handler
.Ldec_table:
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    movabs $PTR_MASK, %rax
    and    %rax, %rdi
    subl   $1, (%rdi)                       # --header.ref_count
    jne    .Ldec_table_done
    vzeroupper
    push   %rsi
    call   table_destroy@PLT                # destroy the table
    pop    %rsi
.Ldec_table_done:
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    ret                                     # return to the handler
.Ldec_future:
    # rare: spill kernel regs, call the C function, come back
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
    vzeroupper
    call   value_decref@PLT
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
    ret

# binop \NAME \INS — binary register math
    .macro BINOP NAME, INS
.Lop_\NAME:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # b
    vmovsd (%r15,%rcx,8), %xmm0
    vmovsd (%r15,%rdx,8), %xmm1
    mov    (%r15,%rcx,8), %r10              # av
    or     (%r15,%rdx,8), %r10              # av|bv
    \INS   %xmm1, %xmm0, %xmm0              # xmm0 = a OP b
    vmovq  %xmm0, %r12                      # raw result bits
    mov    %rsi, %rax
    mov    %r12, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Lnan_first_\NAME                # nan bits -> classify
    jmp    .Lstore_\NAME                    # plain result -> store
.Lnan_first_\NAME:
    mov    %r10, %rcx
    and    %rax, %rcx                       # (a|b) & QNAN
    cmp    %rax, %rcx
    jne    .Lnan_reenc_\NAME                # != QNAN: plain operands -> tag NaN
    movabs $TAG_NONE_ENC, %r12              # tagged operand -> NONE
    jmp    .Lstore_\NAME
.Lnan_reenc_\NAME:
    mov    %r12, %rcx
    shr    $63, %rcx                        # sign bit of hardware NaN
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12                       # TAG_NAN pattern with sign
    jmp    .Lstore_\NAME
.Lstore_\NAME:
    lea    (%r15,%r9,8), %rdi               # &regs[dst]
    mov    (%rdi), %rcx                     # old value
    mov    %rsi, %rax
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcommit_\NAME                   # old plain -> skip decref
    mov    (%rdi), %rdi                     # old value (rdi still &regs[dst])
.Ldec_\NAME:
    call   .Ldec_ref                         # rdi = old tagged value
.Lcommit_\NAME:
    mov    %r12, (%r15,%r9,8)               # regs[dst] = result bits
    NEXTI
    .endm

# OP_ADD (6)
    BINOP add, vaddsd
# OP_SUB (7)
    BINOP sub, vsubsd
# OP_MUL (8)
    BINOP mul, vmulsd
# OP_DIV (9)
    BINOP div, vdivsd

# OP_MOD (10)
.Lop_mod:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # b
    vmovq  (%r15,%rcx,8), %xmm0
    vmovq  (%r15,%rdx,8), %xmm1
    mov    (%r15,%rcx,8), %r10              # av
    or     (%r15,%rdx,8), %r10              # av|bv
    # fast exact case first: |a| < |b| (and both finite, nonzero) -> r = a
    vdivsd %xmm1, %xmm0, %xmm2              # q = a / b
    vroundsd $11, %xmm2, %xmm2, %xmm2             # n = trunc(q)  (0x0B = trunc)
    vmulsd %xmm1, %xmm2, %xmm3              # n * b
    vsubsd %xmm3, %xmm0, %xmm0              # r = a - n*b  == fmod(a,b)
    vmovq  %xmm0, %r12                      # raw result bits
    mov    %rsi, %rax
    mov    %r12, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Lnan_first_mod
    jmp    .Lstore_mod
.Lnan_first_mod:
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lnan_reenc_mod
    movabs $TAG_NONE_ENC, %r12
    jmp    .Lstore_mod
.Lnan_reenc_mod:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lstore_mod:
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcommit_mod                      # old plain -> skip decref
.Ldec_mod:
    call   .Ldec_ref
.Lcommit_mod:
    lea    (%r15,%r9,8), %rsi
    mov    %r12, (%rsi)
    movabs $QNAN_BITS, %rsi                 # restore the kernel QNAN constant
    NEXTI

# immop \NAME \INS — immediate math
    .macro IMMOP NAME, INS
.Lop_\NAME:
    movl   4(%rbx), %r9d                    # dst
    movl   8(%rbx), %ecx                    # a
    movl   12(%rbx), %edx                   # imm
    mov    (%r15,%rcx,8), %r10              # av bits
    vmovq  %r10, %xmm0
    vcvtsi2sdl %edx, %xmm2, %xmm2          # xmm2 = (double)imm
    \INS   %xmm2, %xmm0, %xmm0             # xmm0 = a OP imm
    vmovq  %xmm0, %r12
    mov    %rsi, %rax
    mov    %r12, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Lnan_first_\NAME
    jmp    .Lstore_\NAME
.Lnan_first_\NAME:
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lnan_reenc_\NAME
    movabs $TAG_NONE_ENC, %r12
    jmp    .Lstore_\NAME
.Lnan_reenc_\NAME:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lstore_\NAME:
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcommit_\NAME                   # old plain -> skip decref
.Ldec_\NAME:
    call   .Ldec_ref
.Lcommit_\NAME:
    lea    (%r15,%r9,8), %rsi
    mov    %r12, (%rsi)
    movabs $QNAN_BITS, %rsi                 # restore the kernel QNAN constant
    NEXTI
    .endm

# OP_ADD_IMM (11)
    IMMOP add_imm, vaddsd
# OP_SUB_IMM (12)
    IMMOP sub_imm, vsubsd
# OP_MUL_IMM (13)
    IMMOP mul_imm, vmulsd
# OP_DIV_IMM (14)
    IMMOP div_imm, vdivsd

# OP_MOD_IMM (15) — fmod(a, imm)
.Lop_mod_imm:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %ecx
    movl   12(%rbx), %edx
    mov    (%r15,%rcx,8), %r10              # av
    vmovq  %r10, %xmm0
    vcvtsi2sdl %edx, %xmm2, %xmm2           # xmm2 = (double)imm
    vdivsd %xmm2, %xmm0, %xmm3              # q = a / imm
    vroundsd $11, %xmm3, %xmm3, %xmm3            # n = trunc(q)
    vmulsd %xmm2, %xmm3, %xmm4              # n * imm
    vsubsd %xmm4, %xmm0, %xmm0              # r = a - n*imm
    vmovq  %xmm0, %r12
    mov    %rsi, %rax
    mov    %r12, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Lnan_first_mod_imm
    jmp    .Lstore_mod_imm
.Lnan_first_mod_imm:
    mov    %r10, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lnan_reenc_mod_imm
    movabs $TAG_NONE_ENC, %r12
    jmp    .Lstore_mod_imm
.Lnan_reenc_mod_imm:
    mov    %r12, %rcx
    shr    $63, %rcx
    movabs $TAG_NAN_ENC, %r12
    or     %rcx, %r12
.Lstore_mod_imm:
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcommit_mod_imm                  # old plain -> skip decref
.Ldec_mod_imm:
    call   .Ldec_ref
.Lcommit_mod_imm:
    lea    (%r15,%r9,8), %rsi
    mov    %r12, (%rsi)
    movabs $QNAN_BITS, %rsi                 # restore the kernel QNAN constant
    NEXTI

# OP_NEG (16)
.Lop_neg:
    movl   4(%rbx), %r9d
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %r10              # av
    mov    %r10, %rdx
    mov    %rsi, %rax
    and    %rax, %rdx
    cmp    %rax, %rdx
    jne    .Lneg_plain
    jmp    .Lneg_tagged
.Lneg_plain:
    btcq   $63, %r10                        # flip sign bit: exact -a
    mov    %r10, %r12
    jmp    .Lstore_neg
.Lneg_tagged:
    movabs $TAG_NONE_ENC, %r12
.Lstore_neg:
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lcommit_neg                     # old plain -> skip decref
.Ldec_neg:
    call   .Ldec_ref
.Lcommit_neg:
    lea    (%r15,%r9,8), %rsi
    mov    %r12, (%rsi)
    movabs $QNAN_BITS, %rsi                 # restore the kernel QNAN constant
    NEXTI

# OP_INC (17) / OP_DEC (18)
.Lop_inc:
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %r10
    mov    %r10, %rcx
    mov    %rsi, %rax
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Linc_plain
    jmp    .Linc_tagged
.Linc_plain:
    vmovq  %r10, %xmm0
    vaddsd .Lone(%rip), %xmm0, %xmm0
    vmovq  %xmm0, %r10
    mov    %r10, (%r15,%r9,8)
    NEXTI
.Linc_tagged:
    mov    (%r15,%r9,8), %rdi
    call   .Ldec_ref
    movabs $TAG_NONE_ENC, %rcx
    mov    %rcx, (%r15,%r9,8)
    NEXTI

.Lop_dec:
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %r10
    mov    %r10, %rcx
    mov    %rsi, %rax
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Ldec_plain
    jmp    .Ldec_tagged
.Ldec_plain:
    vmovq  %r10, %xmm0
    vsubsd .Lone(%rip), %xmm0, %xmm0   # a - 1.0
    vmovq  %xmm0, %r10
    mov    %r10, (%r15,%r9,8)
    NEXTI
.Ldec_tagged:
    mov    (%r15,%r9,8), %rdi
    call   .Ldec_ref
    movabs $TAG_NONE_ENC, %rcx
    mov    %rcx, (%r15,%r9,8)
    NEXTI

    .section .data
    .align 8
.Lone:
    .quad 0x3FF0000000000000  # 1.0
    .text

# OP_MOVE (0): regs[dst] = regs[src] with refcount transfer
.Lop_move:
    movl   4(%rbx), %r9d        # dst
    movl   8(%rbx), %ecx        # src
    mov    (%r15,%rcx,8), %r10  # sv
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi         # old
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lmove_store          # old plain -> skip decref
    call   .Ldec_ref
.Lmove_store:
    mov    %r10, (%r15,%r9,8)    # store sv
    mov    %r10, %rdx
    mov    %rsi, %rax
    and    %rax, %rdx
    cmp    %rax, %rdx
    jne    .Lmove_done           # sv plain -> no incref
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
    # FUTURE: call the C value_incref
    mov    (%r15,%r9,8), %rdi
    push   %rbx
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    vzeroupper
    call   value_incref@PLT
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rbx
.Lmove_done:
    NEXTI

# OP_LOAD_NUM_IMM (2)
.Lop_load_num_imm:
    movl   4(%rbx), %r9d           # dst
    movl   8(%rbx), %r8d           # imm (r8: not clobbered by ladder)
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Lldni_skip             # old plain -> skip decref
    call   .Ldec_ref
.Lldni_skip:
    vcvtsi2sdl %r8d, %xmm2, %xmm2  # (double)imm
    vmovq  %xmm2, %rcx
    mov    %rcx, (%r15,%r9,8)
    NEXTI

# OP_LOAD_NUM (3)
.Lop_load_num:
    movl   4(%rbx), %r9d                # dst
    movl   8(%rbx), %r8d                # const idx (r8: ladder-safe)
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
.Lldn_skip:
    NEXTI

# OP_LOAD_BOOL (4)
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

# OP_JUMP (19)
.Lop_jump:
    TRY_JIT_LOOP
    movl   4(%rbx), %eax        # target
    mov    VM_code(%r14), %rcx  # code base
    shl    $4, %eax             # target * 16
    add    %rax, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch

# OP_JUMP_IF_FALSE (20)
.Lop_jump_if_false:
    movl   8(%rbx), %ecx        # cond reg
    mov    (%r15,%rcx,8), %rdx
    testq  $1, %rdx             # AS_BOOL: (v & 1)
    jnz    .Ljif_false_next
    movl   4(%rbx), %eax
    shl    $4, %eax             # target * 16
    mov    VM_code(%r14), %rcx  # code base
    add    %rax, %rcx
    mov    %rcx, %rbx           # ip = code_base + target*16
    jmp    .Ldispatch
.Ljif_false_next:
    NEXTI

# cjump \NAME \CMP \NANJUMP
    .macro CJUMP NAME, CMP, NANJUMP
.Lop_\NAME:
    TRY_JIT_LOOP
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # b reg
    vmovq  (%r15,%rcx,8), %xmm0
    vmovq  (%r15,%rdx,8), %xmm1
    vucomisd %xmm1, %xmm0       # compare a vs b
    jp     \NANJUMP             # unordered: != true, others false
    \CMP   .Ljump_\NAME
    NEXTI
.Ljump_\NAME:
    shl    $4, %r9              # target * 16
    mov    VM_code(%r14), %rcx  # code base
    add    %r9, %rcx
    mov    %rcx, %rbx           # ip = code_base + target*16
    jmp    .Ldispatch
    .endm

    CJUMP eq_num,  je, 1f
    CJUMP neq_num, jne, .Ljump_neq_num
    CJUMP lt_num,  jb, 1f
    CJUMP gt_num,  ja, 1f
    CJUMP lte_num, jbe, 1f
    CJUMP gte_num, jae, 1f

# cji \NAME \CMP \NANJUMP
    .macro CJI NAME, CMP, NANJUMP
.Lop_\NAME:
    TRY_JIT_LOOP
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # imm 0..65535
    vmovq  (%r15,%rcx,8), %xmm0
    cvtsi2sd %edx, %xmm1        # (double)imm
    vucomisd %xmm1, %xmm0       # compare a vs imm
    jp     \NANJUMP
    \CMP   .Ljump_\NAME
    NEXTI
.Ljump_\NAME:
    shl    $4, %r9              # target * 16
    mov    VM_code(%r14), %rcx  # code base
    add    %r9, %rcx
    mov    %rcx, %rbx           # ip = code_base + target*16
    jmp    .Ldispatch
    .endm

    CJI eq_imm,  je, 1f
    CJI neq_imm, jne, .Ljump_neq_imm
    CJI lt_imm,  jb, 1f
    CJI gt_imm,  ja, 1f
    CJI lte_imm, jbe, 1f
    CJI gte_imm, jae, 1f

# OP_JUMP_IF_NONE (35)
.Lop_jump_if_none:
    TRY_JIT_LOOP
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # operand reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    jne    1f
    shl    $4, %r9              # target * 16
    mov    VM_code(%r14), %rcx  # code base
    add    %r9, %rcx
    mov    %rcx, %rbx           # ip = code_base + target*16
    jmp    .Ldispatch
1:  NEXTI

# OP_JUMP_IF_NOT_NONE (36)
.Lop_jump_if_not_none:
    TRY_JIT_LOOP
    movl   4(%rbx), %r9d        # target
    movl   8(%rbx), %ecx        # operand reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    je     1f
    shl    $4, %r9              # target * 16
    mov    VM_code(%r14), %rcx  # code base
    add    %r9, %rcx
    mov    %rcx, %rbx           # ip = code_base + target*16
    jmp    .Ldispatch
1:  NEXTI

# CMP \NAME \CMP \NANTRUE
    .macro CMPV NAME, CMP, NANTRUE
.Lop_\NAME:
    movl   4(%rbx), %r9d        # dst
    movl   8(%rbx), %ecx        # a reg
    movl   12(%rbx), %edx       # b reg
    # keep a/b reg indexes in call-preserved regs across the possible decref
    movl   8(%rbx), %r10d       # a reg
    movl   12(%rbx), %r11d      # b reg
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi         # old value
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f
    mov    (%r15,%r9,8), %rdi
    push   %rbx
    call   .Ldec_ref
    pop    %rbx
    movl   4(%rbx), %r9d        # reload dst (r9 preserved but be safe)
1:  movl   %r10d, %ecx          # a reg
    movl   %r11d, %edx          # b reg
    vmovq  (%r15,%rcx,8), %xmm0
    vmovq  (%r15,%rdx,8), %xmm1
    movabs $TAG_BOOL_ENC, %rax  # false
    vucomisd %xmm1, %xmm0
    jp     \NANTRUE             # unordered: != true, others false
    \CMP   2f
    jmp    3f
2:  or     $1, %rax             # true
3:  mov    %rax, (%r15,%r9,8)
    NEXTI
    .endm

    CMPV cmp_eq_num,  je, 3f
    CMPV cmp_neq_num, jne, 2f
    CMPV cmp_lt,  jb, 3f
    CMPV cmp_gt,  ja, 3f
    CMPV cmp_lte, jbe, 3f
    CMPV cmp_gte, jae, 3f

# OP_FOR_INIT (52)
.Lop_for_init:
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
    NEXTI
.Lfor_init_nonnum:
    pxor   %xmm0, %xmm0
    vmovq  %xmm0, (%rdi)
    vmovq  %xmm0, 8(%rdi)
    vmovq  %xmm0, 16(%rdi)
    NEXTI
.Lfor_init_overflow:
    subl   $1, VM_iterator_depth(%r14)
    jmp    .Ldone

    movl   4(%rbx), %r9d                    # var_reg
    movl   8(%rbx), %ecx                    # end_reg
    movl   12(%rbx), %edx                   # step_reg
    mov    VM_iterator_depth(%r14), %eax
    add    $1, %eax
    mov    %eax, VM_iterator_depth(%r14)
    cmpl   $1024, %eax                      # VM_MAX_ITER_STACK
    jae    .Lfor_init_overflow
    mov    VM_iterator_stack(%r14), %rdi    # foriter* base
    # frame address = base + depth*24 (ForIter = 3 doubles)
    imul   $3, %eax, %eax                   # depth * 3 doubles
    lea    (%rdi,%rax,8), %rdi              # &iterator_stack[depth]
    mov    (%r15,%r9,8), %r8                # vstart
    mov    (%r15,%rcx,8), %rcx              # vend
    mov    (%r15,%rdx,8), %rdx              # vstep
    # all three plain (IS_NUMBER == IS_PLAIN)?
    mov    %r8, %r10
    and    %rcx, %r10
    and    %rdx, %r10
    mov    %rsi, %r11                       # QNAN_BITS
    mov    %r10, %rax
    and    %r11, %rax
    cmp    %r11, %rax
    jne    .Lfor_init_nonnum                # some operand tagged -> 0,0,0
    vmovq  %r8, %xmm0
    vmovq  %rcx, %xmm1
    vmovq  %rdx, %xmm2
    vmovq  %xmm0, (%rdi)                    # foriter.index
    vmovq  %xmm1, 8(%rdi)                   # .end
    vmovq  %xmm2, 16(%rdi)                  # .step
    NEXTI

    .section .data
    .align 8
.Lzero:
    .quad 0x0
    .text

# helper: value_incref(v) fast path — v (rdi) is a tagged heap value
.Linc_ref:
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    .Linc_ret  # plain: no-op
    mov    %rdi, %rcx
    shr    $48, %rcx
    and    $7, %ecx
    cmpl   $3, %ecx   # TAG_STRING
    je     .Linc_str
    cmpl   $4, %ecx   # TAG_TABLE
    je     .Linc_tab
    push   %rbx       # rare type: exact c semantics
    push   %rsi       # value_incref clobbers rsi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    vzeroupper
    call   value_incref@PLT
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rsi
    pop    %rbx
.Linc_ret:
    ret
.Linc_str:
    movabs $PTR_MASK, %rax
    and    %rax, %rdi
    mov    (%rdi), %eax  # header.ref_count
    cmp    $0x7FFFFFFF, %eax
    je     .Linc_ret     # interned immortal
    add    $1, %eax
    mov    %eax, (%rdi)
    ret
.Linc_tab:
    movabs $PTR_MASK, %rax
    and    %rax, %rdi
    addl   $1, (%rdi)    # ++header.ref_count
    ret

# helper: jump to &code[op1]  (rbp = code base, cached at entry)
    .macro jump_op1
    movl   8(%rbx), %eax
    mov    VM_code(%r14), %rcx
    shl    $4, %eax
    add    %rax, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
    .endm

# forcond \NAME \ONPASS \ONFAIL
    .macro FORCOND NAME, ONPASS, ONFAIL
.Lop_\NAME:
    TRY_JIT_LOOP
    movl   4(%rbx), %r9d                  # var_reg
    xorps  %xmm3, %xmm3                   # 0.0 (regenerated: dec_ref calls may clobber)
    mov    VM_iterator_depth(%r14), %rax
    mov    VM_iterator_stack(%r14), %rdi  # foriter* base (keep QNAN rsi)
    lea    (%rax,%rax,2), %rax            # depth * 3 (three doubles per frame)
    lea    (%rdi,%rax,8), %rdi            # &iterator_stack[depth]
    vmovsd (%rdi), %xmm0                  # c
    vmovsd 8(%rdi), %xmm1                 # e
    vmovsd 16(%rdi), %xmm2                # s
    vucomisd %xmm3, %xmm2                 # s : 0.0
    jp     .Lfail_\NAME                   # s unordered (NaN) -> fail
    jne    .Ls_nonzero_\NAME              # s != 0.0 (common)
    jmp    .Lfail_\NAME                   # s == 0.0 -> fail
.Ls_nonzero_\NAME:
    vmovq  %xmm2, %r10
    btq    $63, %r10                      # cf=1 -> s negative
    jc     .Lneg_\NAME
.Lpos_\NAME:                              # s > 0: continue while c <= e
    vucomisd %xmm1, %xmm0                 # c : e
    jp     .Lfail_\NAME                   # unordered -> false in C
    ja     .Lfail_\NAME                   # c > e -> fail
    jmp    .Lpass_\NAME
.Lneg_\NAME:                              # s < 0: continue while c >= e
    vucomisd %xmm1, %xmm0                 # c : e
    jp     .Lfail_\NAME
    jb     .Lfail_\NAME                   # c < e -> fail
    jmp    .Lpass_\NAME
.Lpass_\NAME:
    vmovsd %xmm0, (%r15,%r9,8)            # regs[var] = c
    vaddsd %xmm2, %xmm0, %xmm0            # c + s
    vmovsd %xmm0, (%rdi)                  # iterator.index = c + s
    \ONPASS
.Lfail_\NAME:
    subl   $1, VM_iterator_depth(%r14)
    \ONFAIL
    .endm

# FOR_NEXT (53)
    FORCOND for_next, NEXTI, jump_op1
# FOR_NEXT_LOOP (54)
    FORCOND for_next_loop, jump_op1, NEXTI

# OP_PUSH_ARG (75)
.Lop_push_arg:
    mov    VM_args_top(%r14), %ecx
    cmpl   $VM_MAX_ARGS_STACK, %ecx
    jae    .Ldone                            # overflow: C prints + halts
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

# OP_LOAD_CONST (1)
.Lop_load_const:
    movl   4(%rbx), %r9d                       # dst
    movl   8(%rbx), %r8d                       # const idx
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
    cmpl   $1, %eax                            # const_STRING=1: incref interned
    jne    .Llc_none
    mov    $TAG_STRING_ENC, %r11               # QNAN | TAG_STRING(3)<<48
    or     CONST_cached_str(%r8), %r11         # | StringObject* (ptr already low-48)
    mov    %r11, (%r15,%r9,8)                  # store tagged first
    movabs $PTR_MASK, %rax
    and    %rax, %r11                          # back to raw ptr
    addl   $1, (%r11)                          # ++ref_count (capped at INT_MAX => immortal interned)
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

# OP_JUMP_MATCH_NUM (37)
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
    mov    VM_code(%r14), %rcx                # code base
    add    %r9, %rcx
    mov    %rcx, %rbx                         # ip = code_base + target*16
    jmp    .Ldispatch
1:  NEXTI

# OP_TABLE_GET_INT (61)
.Lop_table_get_int:
    movl   4(%rbx), %r9d                      # dst
    movl   8(%rbx), %ecx                      # table reg
    movl   12(%rbx), %r8d                     # 1-based index
    mov    (%r15,%rcx,8), %rdi                # table value
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Ldone                             # not tagged: C handles it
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

# OP_TABLE_SET_INT (64)
.Lop_table_set_int:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %r8d                      # 1-based index
    movl   12(%rbx), %edx                     # val reg
    mov    (%r15,%rcx,8), %rdi                # table value
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    je     .Ldone                             # not tagged: C handles it
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                         # table* t
    mov    TBL_array_capacity(%rdi), %eax
    leal   -1(%r8), %r11d                     # idx0
    cmpl   %eax, %r11d
    jae    .Ldone                             # beyond capacity: C grows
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

# OP_TABLE_GET_CONST (60)
    .equ VM_const_ic,         0x162A8
    .equ FUT_result,            8
    .equ FUT_state,            16
    .equ FUT_func_idx,         20
    .equ FUT_arg_count,        24
    .equ FUT_args,             32
    .equ FUT_saved_ip,         92
    .equ FUT_saved_dest_reg,   96
    .equ FUT_awaiting,        104
    .equ FUT_waiters,         112
    .equ FUT_waiter_count,    120
    .equ FUT_waiter_capacity, 124
    .equ FUT_saved_iter_depth, 128
    .equ FUT_saved_titer_depth, 132
    .equ FUT_saved_call_depth, 156
    .equ VM_const_ic_cap,     0x162B0
    .equ CONST_cached_str,    40
    .equ TBL_generation,     40
    .equ TE_value,            16
    .equ TE_key,              0
    .equ TE_hash,             8
    .equ TE_next,             24
    .equ TBL_entries,         8
    .equ TBL_capacity,        16
    # Constant (48 bytes)
    .equ CONST_number_value,  8
    .equ CONST_bool_value,   8
    .equ CONST_t_array_count,    8
    .equ CONST_t_hash_count,    12
    .equ CONST_t_key_indices,   16
    .equ CONST_t_value_indices, 24
    .equ CONST_t_array_capacity, 32
    # VM cycle tracking
    .equ VM_cycle_head,      91104
    .equ VM_cycle_lock,      91112
    .equ TBL_cycle_owner,   48
    .equ TBL_cycle_next,    56
    .equ TIC_key,             8
    .equ TIC_generation,      16
    .equ TIC_entry,           24
    .equ TIC_SIZE,            32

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
    jne    .Ldone                              # not tagged -> C handles
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Ldone                              # not table -> C
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    mov    %rax, %r12                          # keep t in r12
    # ic = vm->const_ic; guard capacity
    mov    VM_const_ic(%r14), %rdx
    test   %rdx, %rdx
    jz     .Ldone
    mov    VM_const_ic_cap(%r14), %ecx         # capacity
    # pc = ip - code
    mov    %rbx, %r8
    sub    VM_code(%r14), %r8
    sar    $4, %r8
    cmpl   %ecx, %r8d
    jae    .Ldone                              # pc out of IC range -> C
    imul   $TIC_SIZE, %r8, %r8
    add    %rdx, %r8                           # ic slot ptr
    # ic->table == t ?
    mov    (%r8), %rcx
    cmp    %r12, %rcx
    jne    .Ldone
    # key_str = constants[key_idx].cached_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    CONST_cached_str(%rdi), %r11         # key_str
    # ic->key == key_str ?
    mov    TIC_key(%r8), %rcx
    cmp    %r11, %rcx
    jne    .Ldone
    # ic->generation == t->generation ?
    mov    TIC_generation(%r8), %ecx
    cmp    TBL_generation(%r12), %ecx
    jne    .Ldone
    # entry != NULL ?
    mov    TIC_entry(%r8), %rcx
    test   %rcx, %rcx
    jz     .Ldone
    # val = entry->value
    mov    TE_value(%rcx), %rax
    # incref val if tagged
    mov    %rsi, %r10
    mov    %rax, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    1f
    push   %rax
    push   %rcx
    call   .Linc_ref
    pop    %rcx
    pop    %rax
1:  # old dest dec if tagged, store
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %rdx                  # old
    mov    %rsi, %r10
    mov    %rdx, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f
    call   .Ldec_ref
2:  mov    %rax, (%r15,%r9,8)
    NEXTI

# OP_TABLE_SET_CONST (65)
.Lop_table_set_const:
    movl   4(%rbx), %ecx                       # table reg
    mov    (%r15,%rcx,8), %rax                 # table value
    mov    %rsi, %r10
    mov    %rax, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    .Ldone                              # not tagged -> C
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Ldone                              # not table -> C
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    mov    %rax, %r12                          # t in r12
    # ic slot
    mov    VM_const_ic(%r14), %rdx
    test   %rdx, %rdx
    jz     .Ldone
    mov    VM_const_ic_cap(%r14), %ecx
    mov    %rbx, %r8
    sub    VM_code(%r14), %r8
    sar    $4, %r8
    cmpl   %ecx, %r8d
    jae    .Ldone
    imul   $TIC_SIZE, %r8, %r8
    add    %rdx, %r8                           # ic
    mov    (%r8), %rcx
    cmp    %r12, %rcx                          # ic->table == t
    jne    .Ldone
    # key_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   8(%rbx), %edx                       # key_idx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    CONST_cached_str(%rdi), %r11
    mov    TIC_key(%r8), %rcx
    cmp    %r11, %rcx
    jne    .Ldone
    mov    TIC_generation(%r8), %ecx
    cmp    TBL_generation(%r12), %ecx
    jne    .Ldone
    mov    TIC_entry(%r8), %rcx
    test   %rcx, %rcx
    jz     .Ldone
    # val = regs[val_reg]; old = entry->value; entry->value = val
    movl   12(%rbx), %edx
    mov    (%r15,%rdx,8), %rax                 # val
    mov    TE_value(%rcx), %r13                # old
    mov    %rax, TE_value(%rcx)
    # incref val if tagged
    mov    %rsi, %r10
    mov    %rax, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    push   %rax
    push   %rcx
    push   %r13
    call   .Linc_ref
    pop    %r13
    pop    %rcx
    pop    %rax
1:  # decref old if tagged
    mov    %rsi, %r10
    mov    %r13, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f
    call   .Ldec_ref
2:  NEXTI

# OP_LOAD_TABLE (71)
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
    sub    $8, %rsp                            # align: 9 pushes keep rsp%16==0 at call
    mov    %rdi, %rdi                          # chunk arg
    mov    %r8, %rsi                           # constant* arg
    call   vm_materialize_const_table@PLT
    add    $8, %rsp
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
    movl   4(%rbx), %r9d                       # dest
    mov    (%r15,%r9,8), %rdx                  # old
    mov    %rsi, %r10
    mov    %rdx, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    call   .Ldec_ref
1:  movabs $0x7FFC000000000000, %r10        # TAG_TABLE (QNAN | 4<<48)
    or     %r10, %r11
    mov    %r11, (%r15,%r9,8)
    NEXTI
    .align 8
.Lc_load_factor:
    .double 0.75

# OP_TABLE_GET (59)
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
    jne    .Ltg_hash                            # tagged key -> hash walk
    # array part fast path: num in [1, 2^31-1], whole, in range
    vmovq  %r12, %xmm0
    cvttsd2si %xmm0, %rax                       # (int)num (trunc)
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Ltg_hash                            # not whole -> hash walk
    jp     .Ltg_hash                            # nan key -> hash walk
    test   %rax, %rax
    jle    .Ltg_hash                            # num < 1 -> hash walk
    cmp    $0x7FFFFFFF, %rax
    jg     .Ltg_hash                            # num > 2^31-1 -> hash walk
    lea    -1(%rax), %r8                        # idx0
    cmp    TBL_array_count(%rdi), %r8d
    jge    .Ltg_hash                            # idx >= array_count -> hash
    mov    TBL_array_part(%rdi), %r11
    test   %r11, %r11
    jz     .Ltg_hash                            # no array part -> hash
    mov    (%r11,%r8,8), %rax                   # val = array_part[idx]
    movabs $TAG_NONE_ENC, %r10
    cmp    %r10, %rax
    je     .Ltg_hash                            # empty slot -> hash walk
    # hit: incref if tagged, then store
    mov    %rsi, %r10
    mov    %rax, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    .Ltg_store
    mov    %rax, %rdi
    call   .Linc_ref
    jmp    .Ltg_store
    # hash walk
.Ltg_hash:
    mov    TBL_entries(%rdi), %r11
    test   %r11, %r11
    jz     .Ltg_none                            # no hash part -> miss NONE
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
    # compute djb2: h = 5381; h = (h<<5)+h + c
    mov    $5381, %ecx                         # h
    movl   STR_length(%r8), %edx               # len
    xor    %r9d, %r9d                          # i
    lea    STR_chars(%r8), %r10
2:  cmpl   %edx, %r9d
    jge    3f
    movzbl (%r10,%r9,1), %eax
    shl    $5, %ecx
    add    %ecx, %ecx                           # h = h*33
    add    %eax, %ecx
    inc    %r9d
    jmp    2b
3:  movl   %ecx, STR_hash(%r8)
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
    jz     .Ltg_none                            # empty bucket -> miss
.Ltg_chain:
    cmpl   %r9d, TE_hash(%r10)
    jne    .Ltg_next
    # key_equal(entry->key, key) inline
    mov    TE_key(%r10), %rax                   # a
    # fast: bitwise equal (covers same-pointer strings & tagged pairs)
    cmp    %r12, %rax
    je     .Ltg_hit                             # a == b
    # NAN never equal
    movabs $TAG_NAN_ENC, %r11
    cmp    %r11, %rax
    je     .Ltg_next
    cmp    %r11, %r12
    je     .Ltg_next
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
    # memcmp(sa->chars, sb->chars, len)
    lea    STR_chars(%r8), %rdi                 # dst for repcmpsb
    lea    STR_chars(%rdx), %rsi                # src
    mov    %ecx, %eax
    mov    %rcx, %rcx
    repe cmpsb
    jne    .Ltg_restore_qnan                    # bytes differ
    jmp    .Ltg_hit
.Ltg_restore_qnan:
    movabs $QNAN_BITS, %rsi                     # rsi clobbered by cmpsb
    jmp    .Ltg_next
.Ltg_justnum:
    mov    %r12, %rcx
    and    %r11, %rcx
    cmp    %r11, %rcx
    jne    .Ltg_next                            # types differ
    # plain numbers: == (bit compare is what C == does for non-NaN)
    cmp    %r12, %rax
    je     .Ltg_hit
    jmp    .Ltg_next
.Ltg_maybe_num:
    # a tagged non-string; if b same-tag non-number: bitwise already false
    jmp    .Ltg_next
.Ltg_next:
    mov    TE_next(%r10), %r10
    test   %r10, %r10
    jnz    .Ltg_chain
    jmp    .Ltg_none                            # end of chain -> miss
.Ltg_hit:
    mov    %r10, %r8                            # save entry
    mov    TE_value(%r8), %rax                  # val
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ltg_store                           # plain number: no incref
    mov    %rax, %rdi
    call   .Linc_ref
    jmp    .Ltg_store
.Ltg_none:
    movabs $TAG_NONE_ENC, %rax                  # val = NONE
.Ltg_store:
    # dest reg (r9d may be clobbered by helpers): reload
    movl   4(%rbx), %r9d
    mov    (%r15,%r9,8), %r11                   # old
    mov    %rsi, %r10
    mov    %r11, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    1f
    call   .Ldec_ref
    movl   4(%rbx), %r9d
1:  mov    %rax, (%r15,%r9,8)
    NEXTI


# OP_TABLE_GET_KEY_STR (63) / OP_TABLE_SET_KEY_STR (68)
.Lop_get_key_str:
    sub    $104, %rsp                       # 96 bytes + 8 alignment pad
    mov    %rbx, 48(%rsp)
    mov    %rsi, 56(%rsp)
    mov    %r12, 64(%rsp)
    mov    %r13, 72(%rsp)
    mov    %r14, 80(%rsp)
    mov    %r15, 88(%rsp)
    # number format (whole numbers only)
    movl   12(%rbx), %r8d
    mov    %r8d, %r10d
    shr    $16, %r10d
    and    $0xFFFF, %r8d
    mov    (%r15,%r8,8), %rax
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %rax
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Lgks_bail
    jp     .Lgks_bail
    test   %rax, %rax
    js     .Lgks_bail
    movabs $0x1000000000000, %r11
    cmp    %r11, %rax
    jae    .Lgks_bail
    # uitoa: fill from buf+32 backwards
    lea    40(%rsp), %r9                       # nbuf end
    mov    %rax, %rdi
    mov    $10, %r11
1:  xor    %edx, %edx
    div    %r11
    add    $48, %dl
    dec    %r9
    mov    %dl, (%r9)
    test   %rax, %rax
    jnz    1b
    lea    40(%rsp), %r8
    sub    %r9, %r8                            # nlen in r8
    mov    %r9, 0(%rsp)                        # tail ptr in out-cell temporarily
    mov    %r8, 8(%rsp)                        # nlen in nbuf[0] cell temporarily
    # prefix (r10 free to clobber)
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %r10d
    shr    $16, %r10d
    imul   $48, %r10, %r10
    add    %rdi, %r10
    mov    CONST_cached_str(%r10), %r12         # prefix
    # table
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r11
    and    %r11, %rax                          # t
    # recompute tail+nlen from the stash: tail = 0(%rsp), nlen = 8(%rsp)
    mov    0(%rsp), %rdx                       # tail
    mov    8(%rsp), %rcx                       # nlen
    mov    %rax, %rdi                          # t
    movabs $TAG_NONE_ENC, %r10
    # out cell must NOT be tail now — put out at 16(%rsp) (nbuf[2])
    mov    %r10, 16(%rsp)                      # out = NONE
    mov    %r12, %rsi                          # prefix
    lea    16(%rsp), %r8                       # &out
    call   table_get_concat_key@PLT
    mov    16(%rsp), %r13                      # result val in r13
    mov    16(%rsp), %rax                      # result val (stash below!)
    mov    %rax, 24(%rsp)                       # safe STASH (dec_ref clobbers rax)
    mov    88(%rsp), %r15
    mov    80(%rsp), %r14
    mov    72(%rsp), %r13
    mov    64(%rsp), %r12
    mov    56(%rsp), %rsi
    mov    48(%rsp), %rbx
    movl   4(%rbx), %r9d
    # dec old dest if tagged, store out
    mov    (%r15,%r9,8), %r11
    mov    %rsi, %r10
    mov    %r11, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    2f
    call   .Ldec_ref
2:  mov    24(%rsp), %rax
    mov    %rax, (%r15,%r9,8)
    add    $104, %rsp
    NEXTI

.Lgks_bail:
    mov    88(%rsp), %r15
    mov    80(%rsp), %r14
    mov    72(%rsp), %r13
    mov    64(%rsp), %r12
    mov    56(%rsp), %rsi
    mov    48(%rsp), %rbx
    add    $104, %rsp
    jmp    .Ldone

.Lop_set_key_str:
    sub    $104, %rsp
    mov    %rbx, 48(%rsp)
    mov    %rsi, 56(%rsp)
    mov    %r12, 64(%rsp)
    mov    %r13, 72(%rsp)
    mov    %r14, 80(%rsp)
    mov    %r15, 88(%rsp)
    # number format (whole, non-negative, < 1e15) else bail
    movl   12(%rbx), %r8d
    mov    %r8d, %r10d
    shr    $16, %r10d                          # prefix_idx
    and    $0xFFFF, %r8d                       # num_reg
    mov    (%r15,%r8,8), %rax
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %rax
    cvtsi2sd %rax, %xmm1
    ucomisd %xmm1, %xmm0
    jne    .Lskss_bail
    jp     .Lskss_bail
    test   %rax, %rax
    js     .Lskss_bail
    movabs $0x1000000000000, %r11
    cmp    %r11, %rax
    jae    .Lskss_bail
    # uitoa
    lea    40(%rsp), %r9
    mov    %rax, %rdi
    mov    $10, %r11
1:  xor    %edx, %edx
    div    %r11
    add    $48, %dl
    dec    %r9
    mov    %dl, (%r9)
    test   %rax, %rax
    jnz    1b
    lea    40(%rsp), %r8
    sub    %r9, %r8                            # nlen -> keep in a callee slot
    mov    %r8, 96(%rsp)                       # save nlen
    # value first (op1 = val_reg)
    movl   8(%rbx), %edx
    mov    (%r15,%rdx,8), %rax                 # value
    mov    %rax, 0(%rsp)                       # spare cell (not used as out)
    # prefix
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %r10d
    shr    $16, %r10d
    imul   $48, %r10, %r10
    add    %rdi, %r10
    mov    CONST_cached_str(%r10), %r12        # prefix
    # table (must be a table or bail — C raises error)
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %r10
    mov    %rax, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    .Lskss_bail
    shr    $48, %rax
    and    $7, %eax
    cmp    $4, %eax
    jne    .Lskss_bail
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax                          # t
    # args: (t, prefix, tail, nlen, value)
    mov    0(%rsp), %r8                        # value
    mov    %r9, %rdx                           # tail
    mov    96(%rsp), %rcx                      # nlen
    mov    %rax, %rdi                          # t
    mov    %r12, %rsi                          # prefix
    call   table_set_concat_key@PLT
    mov    88(%rsp), %r15
    mov    80(%rsp), %r14
    mov    72(%rsp), %r13
    mov    64(%rsp), %r12
    mov    56(%rsp), %rsi
    mov    48(%rsp), %rbx
    add    $104, %rsp
    NEXTI

.Lskss_bail:
    mov    88(%rsp), %r15
    mov    80(%rsp), %r14
    mov    72(%rsp), %r13
    mov    64(%rsp), %r12
    mov    56(%rsp), %rsi
    mov    48(%rsp), %rbx
    add    $104, %rsp
    jmp    .Ldone


# OP_CALL (76)
.Lop_call:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax
    jae    .Ldone                               # overflow: c prints error
# ifdef APEX_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     1f                                  # no jit: regular call
    # native callee fast path: vm_asm_jit_call_many(vm, func_idx, dest, argc)
    sub    $32, %rsp                           # keep the c stack 16-aligned
    mov    %rsi, (%rsp)                        # home the QNAN constant
    vzeroupper
    mov    %r14, %rdi                          # vm
    movl   8(%rbx), %esi                       # func_idx
    movl   4(%rbx), %edx                       # dest_reg
    movl   12(%rbx), %ecx                      # arg_count
    call   vm_asm_jit_call_many@PLT
    mov    (%rsp), %rsi                         # restore the kernel constant
    add    $32, %rsp
    testb  %al, %al
    jz     1f                                  # not native: regular call
    cmpb   $0, VM_running(%r14)
    je     .Ldone                              # callee stopped the vm
    NEXTI
1:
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
    jnz    .Ldone                               # coroutine frames: C
    movl   VM_current_frame(%r14), %edi
    leal   1(%rdi), %r9d                        # next frame idx
    cmpl   $1024, %r9d
    jae    .Ldone
    mov    VM_frame_capacity(%r14), %r10
    mov    (%r10,%r9,4), %eax                   # cap[next]
    cmp    %r8d, %eax
    jg     .Lcall76_green
    # grow path: call the shared C helper (may realloc the pool), then retry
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
    mov    %r9, %rsi                            # frame_idx = next frame
    mov    %r8, %rdx                            # needed = max(max_regs, argc)
    mov    %r14, %rdi
    vzeroupper
    call   vm_ensure_frame_capacity@PLT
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
    jz     .Ldone                               # growth failed: halt
    mov    VM_registers(%r14), %r15             # reload regs (pool may move)
    jmp    .Lop_call                            # retry with grown capacity
.Lcall76_green:
    # push call frame
    movl   VM_call_depth(%r14), %eax
    imul   $CF_SIZE, %eax, %eax
    lea    VM_call_stack(%r14), %rdx
    add    %rdx, %rax
    mov    %rax, %r9                            # cf
    lea    16(%rbx), %rdx
    mov    VM_code(%r14), %rcx
    sub    %rcx, %rdx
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
    movl   12(%rbx), %ecx                       # argc
    movl   VM_args_top(%r14), %edx              # args_top
    sub    $32, %rsp                            # scratch: [rsp]=argc [rsp+8]=args_base [rsp+16]=i
    movl   %ecx, (%rsp)
    movl   %edx, 8(%rsp)                        # args_base = args_top - argc
    sub    %ecx, %edx
    movl   %edx, 8(%rsp)
    movq   $0, 16(%rsp)                         # i = 0
.Lc76_loop:
    mov    (%rsp), %ecx                         # argc
    cmp    %ecx, 16(%rsp)                       # i >= argc?
    jge    .Lc76_done
    # rdx = &args_stack[args_base + i]
    movl   8(%rsp), %eax                        # args_base
    add    16(%rsp), %rax                       # + i  (64-bit i in qword)
    lea    VM_args_stack(%r14), %rdx
    mov    (%rdx,%rax,8), %r12                  # _arg
    # rdx = &regs[i]
    mov    16(%rsp), %rax
    lea    (%r15,%rax,8), %rdx
    mov    (%rdx), %r11                         # _old
    mov    %r12, (%rdx)                         # regs[i] = _arg
    # dec _old if tagged
    mov    %rsi, %r10
    mov    %r11, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    .Lc76_next
    push   %r12
    push   %rdx
    call   .Ldec_ref
    pop    %rdx
    pop    %r12
.Lc76_next:
    incq   16(%rsp)
    jmp    .Lc76_loop
.Lc76_done:
    add    $32, %rsp
    # args_top -= argc
    movl   12(%rbx), %ecx
    subl   %ecx, VM_args_top(%r14)
    # jump to function body
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    mov    FN_address(%rax), %r9d
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch

# OP_CALL_BUILTIN (77)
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
    # vm_call_builtin(vm, name, argc, args, &result)
    mov    %r14, %rdi
    mov    VM_chunk(%r14), %rsi
    mov    CHUNK_constants(%rsi), %rsi
    movl   8(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rsi
    mov    8(%rsi), %rsi                         # name (StringObject*)
    movl   12(%rbx), %edx                        # argc
    mov    %rsp, %rcx                            # args*
    mov    %r10, %r8                             # r8 = saves base; &result = r10-8
    lea    -8(%r8), %r8                          # &result
    push   %r10
    push   %rax                                  # alignment pad
    call   vm_call_builtin@PLT
    movzbl %al, %eax                             # ok
    add    $8, %rsp                              # drop pad
    pop    %r10
    mov    %eax, 48(%r10)                        # stash ok
    # restore kernel regs
    mov    40(%r10), %r15
    mov    32(%r10), %r14
    mov    24(%r10), %r13
    mov    16(%r10), %r12
    mov    8(%r10), %rsi                         # restore QNAN
    mov    0(%r10), %rbx
    # decref pushed args
    movl   12(%rbx), %r8d
    movl   VM_args_top(%r14), %r9d
    sub    %r8d, %r9d                            # base
    xor    %edx, %edx
.Lcb_decref:
    cmpl   %r8d, %edx
    jge    .Lcb_popped
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r11
    mov    (%r11,%rcx,8), %rdi                   # arg
    mov    %rsi, %rax                            # QNAN scratch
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
    mov    (%r10), %rax
    movl   4(%rbx), %r9d
    mov    %rax, (%r15,%r9,8)                   # regs[dest] = result
    # free frame
    movl   12(%rbx), %ecx
    shl    $3, %rcx
    add    $72, %rcx
    and    $-16, %rcx
    add    %rcx, %rsp
    NEXTI

# OP_AWAIT (86)
.Lop_await:
    movl   8(%rbx), %ecx                       # src reg
    mov    (%r15,%rcx,8), %rax                 # v
    # tagged?
    mov    %rsi, %r10
    mov    %rax, %r8
    and    %r10, %r8
    cmp    %r10, %r8
    jne    .Ldone                               # plain value: C
    shr    $48, %rax
    and    $7, %rax
    cmp    $7, %rax
    jne    .Ldone                               # not future: C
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

# pending future: drive the scheduler in c, then store the result
.Law_pending:
    # coroutine slice? suspend exactly like the c handler
    mov    VM_current_task(%r14), %r10
    test   %r10, %r10
    jz     .Law_top
    # suspend current task
    # cur->saved_ip = (ip+1) - code  ; cur->saved_dest_reg = dest
    lea    16(%rbx), %rdx
    mov    VM_code(%r14), %rcx
    sub    %rcx, %rdx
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
    mov    (%r15,%rcx,8), %rax                 # v
    mov    %rax, 104(%r10)                    # cur->awaiting = v
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    2f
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
    call   realloc@PLT                         # rax = new array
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
    vzeroupper
    call   future_start@PLT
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
    jmp    .Ldone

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
    call   vm_drive_until@PLT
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
NEXTI

# OP_ASYNC_CALL_BUILTIN (87)
    .equ VM_builtin_async,   0x8274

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
    mov    %r14, %rdi
    mov    VM_chunk(%r14), %rsi
    mov    CHUNK_constants(%rsi), %rsi
    movl   8(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rsi
    mov    8(%rsi), %rsi
    movl   12(%rbx), %edx
    mov    %rsp, %rcx
    mov    %r10, %r8
    lea    -8(%r8), %r8
    # builtin_async = true
    movb   $1, VM_builtin_async(%r14)
    push   %r10
    push   %rax
    call   vm_call_builtin@PLT
    movzbl %al, %eax
    add    $8, %rsp
    pop    %r10
    movb   $0, VM_builtin_async(%r14)         # clear flag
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
.Lop_async_call:
    sub    $40, %rsp                            # pad 8 + saves(32) => aligned calls
    mov    %rbx, 8(%rsp)
    mov    %rsi, 16(%rsp)
    mov    %r12, 24(%rsp)
    mov    %r13, 32(%rsp)                        # r13 = DISPATCH TABLE: must survive
    # fut = malloc(160)
    mov    $160, %edi
    call   malloc@PLT
    test   %rax, %rax
    jz     .Lac88_bail
    mov    %rax, %r12                           # fut
    # fut_args = argc ? malloc(8 * argc) : NULL
    movl   12(%rbx), %ecx
    test   %ecx, %ecx
    jz     .Lac88_noargs
    movslq %ecx, %rdi
    shl    $3, %rdi
    call   malloc@PLT
    test   %rax, %rax
    jz     .Lac88_bail
    mov    %rax, %r13                           # fut_args
    jmp    .Lac88_init
.Lac88_noargs:
    xor    %r13, %r13
.Lac88_init:
    mov    %r13, 32(%r12)                       # fut->args
    movl   $1, 0(%r12)                          # ref_count
    movl   $7, 4(%r12)                          # type = VAL_FUTURE
    movabs $TAG_NONE_ENC, %r10
    mov    %r10, 8(%r12)                         # result = NONE
    movl   $0, 16(%r12)                         # state = 0 (int field)
    movl   8(%rbx), %eax
    movl   %eax, 20(%r12)                        # func_idx
    movl   12(%rbx), %eax
    movl   %eax, 24(%r12)                        # arg_count
    # zero frame/ownership/waiter blocks (40..84, 112..124, 156)
    movq   $0, 40(%r12)
    movq   $0, 48(%r12)
    movq   $0, 56(%r12)
    movq   $0, 64(%r12)
    movl   $0, 72(%r12)
    movl   $0, 76(%r12)
    movl   $0, 80(%r12)
    movb   $0, 84(%r12)
    movl   $-1, 88(%r12)                        # frame_idx
    movl   $0, 92(%r12)                          # saved_ip
    movl   $-1, 96(%r12)                        # saved_dest_reg
    mov    %r10, 104(%r12)                       # awaiting = NONE
    movq   $0, 112(%r12)                         # waiters
    movl   $0, 120(%r12)                         # waiter_count
    movl   $0, 124(%r12)                         # waiter_capacity
    movl   $-1, 128(%r12)                        # saved_iter_depth
    movl   $-1, 132(%r12)                        # saved_table_iter_depth
    movl   $0, 156(%r12)                         # saved_call_depth
    # capture args: incref tagged, copy to fut->args[i]
    movl   12(%rbx), %r8d                        # argc
    movl   VM_args_top(%r14), %r9d             # args_top
    sub    %r8d, %r9d                           # base
    xor    %edx, %edx
.Lac88_cap:
    cmpl   %r8d, %edx
    jge    .Lac88_capped
    mov    %r9, %rcx
    add    %rdx, %rcx
    lea    VM_args_stack(%r14), %r11
    mov    (%r11,%rcx,8), %rax                  # a
    mov    %rsi, %r10
    mov    %rax, %rdi
    and    %r10, %rdi
    cmp    %r10, %rdi
    jne    .Lac88_skip_inc
    push   %rdx
    push   %rax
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
2:  # store tagged fut into dest; keep r12 = UNTAGGED fut for future_start
    movabs $0x7FFF000000000000, %r10            # QNAN | TAG_FUTURE<<48
    mov    %r12, %rax
    or     %r10, %rax
    mov    %rax, (%r15,%r9,8)
    # future_start(vm, fut)
    mov    %r14, %rdi
    mov    %r12, %rsi
    call   future_start@PLT
    # restore (r13 = dispatch table back!)
    mov    8(%rsp), %rbx
    mov    16(%rsp), %rsi
    mov    24(%rsp), %r12
    mov    32(%rsp), %r13
    add    $40, %rsp
    NEXTI

.Lac88_bail:
    mov    8(%rsp), %rbx
    mov    16(%rsp), %rsi
    mov    24(%rsp), %r12
    mov    32(%rsp), %r13
    add    $40, %rsp
    jmp    .Ldone

.Lop_and:
    movl   8(%rbx), %ecx                      # a reg
    movl   12(%rbx), %edx                     # b reg
    mov    (%r15,%rcx,8), %rax
    and    (%r15,%rdx,8), %rax                 # a & b: bit0 = a&b (AND gate)
    movabs $TAG_BOOL_ENC, %rcx
    mov    %rax, %rdx
    and    $1, %rdx
    or     %rcx, %rdx                          # MAKE_BOOL(a&b)
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                        # old dest
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                  # old plain: skip
    call   .Ldec_ref
1:  mov    %rdx, (%r15,%r9,8)
    NEXTI

.Lop_or:
    movl   8(%rbx), %ecx                      # a reg
    movl   12(%rbx), %edx                     # b reg
    mov    (%r15,%rcx,8), %rax
    or     (%r15,%rdx,8), %rax                # a | b: bit0 = a|b (OR gate)
    movabs $TAG_BOOL_ENC, %rcx
    mov    %rax, %rdx
    and    $1, %rdx
    or     %rcx, %rdx                          # MAKE_BOOL(a|b)
    movl   4(%rbx), %r9d
    lea    (%r15,%r9,8), %rdi
    mov    (%rdi), %rdi                        # old dest
    mov    %rsi, %rax
    mov    %rdi, %rcx
    and    %rax, %rcx
    cmp    %rax, %rcx
    jne    1f                                  # old plain: skip
    call   .Ldec_ref
1:  mov    %rdx, (%r15,%r9,8)
    NEXTI

# OP_JUMP_MATCH_BOOL (39)
.Lop_jump_match_bool:
    movl   8(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %rax                # subject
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
    mov    VM_code(%r14), %rcx
    shl    $4, %r9
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
1:  NEXTI

# OP_JUMP_MATCH_NONE (40)
.Lop_jump_match_none:
    movl   8(%rbx), %ecx                      # subject reg
    movabs $TAG_NONE_ENC, %rax
    cmp    %rax, (%r15,%rcx,8)
    jne    1f                                  # not none: no match
    movl   4(%rbx), %r9d                       # target
    mov    VM_code(%r14), %rcx
    shl    $4, %r9
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
1:  NEXTI

# table content equality
.Ltable_eq:
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax
    and    %rdx, %rcx
    mov    %rax, %rdi                          # a
    mov    %rcx, %rsi                          # b
    xor    %edx, %edx                          # depth = 0
    sub    $8, %rsp                            # align
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    vzeroupper
    call   table_equal@PLT
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    add    $8, %rsp
    movabs $QNAN_BITS, %rsi                    # restore kernel QNAN
    # table_equal returns c-bool in AL
    movzbl %al, %eax
    xor    $1, %eax
    test   %eax, %eax                          # zf=1 iff equal
    ret

.Lstr_eq:
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                         # a
    and    %rdx, %rcx                         # b
    mov    STR_length(%rax), %edx             # la
    cmp    %edx, STR_length(%rcx)             # lb == la?
    jne    .Lstr_eq_ret                        # different lengths: ZF=0
    # memcmp(a->chars, b->chars, la)
    lea    STR_chars(%rax), %rdi
    lea    STR_chars(%rcx), %rsi
    xor    %eax, %eax                          # result storage
    sub    $8, %rsp                            # align stack for the call
    push   %r8
    push   %r9
    push   %r10
    push   %r11
    call   strcmp@PLT
    pop    %r11
    pop    %r10
    pop    %r9
    pop    %r8
    add    $8, %rsp
    movabs $QNAN_BITS, %rsi                    # restore kernel QNAN (clobbered as arg)
    test   %eax, %eax                          # zf=1 iff equal
.Lstr_eq_ret:
    ret

.Lop_jump_if_eq:
    TRY_JIT_LOOP
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l
    mov    (%r15,%rdx,8), %rcx                # r
    cmp    %rax, %rcx
    jne    .Ljie_diff                          # bits differ -> type ladder
    jmp    .Ljie_take                          # identical bits -> equal
.Ljie_diff:
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ljie_num                           # both plain numbers
    # at least one tagged: none/none?
    movabs $TAG_NONE_ENC, %r10
    cmp    %r10, %rax
    jne    1f                                  # l not none
    cmp    %r10, %rcx
    je     .Ljie_notake                        # both none: C would eq-compare
1:  # string/string or table/table pair: content comparison (no bail)
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Ljie_table                         # l not string: maybe table
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Ljie_bail                          # r not string: bail
    call   .Lstr_eq
    jne    .Ljie_notake                        # content differs
    jmp    .Ljie_take                         # content equal
.Ljie_table:
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ljie_bail                          # not table: C ladder
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ljie_bail
    call   .Ltable_eq
    jne    .Ljie_notake                        # content differs
    jmp    .Ljie_take                         # content equal
.Ljie_num:
    # both plain numbers: L == R?
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0                      # l : R
    jp     .Ljie_notake                        # nan operands: == false in C
    jne    .Ljie_notake
    jmp    .Ljie_take
.Ljie_bail:
    jmp    .Ldone                              # defer to C handler
.Ljie_take:
    movl   4(%rbx), %r9d                       # target
    mov    VM_code(%r14), %rcx
    shl    $4, %r9
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Ljie_notake:
    NEXTI

.Lop_jump_if_neq:
    TRY_JIT_LOOP
    movl   8(%rbx), %ecx                      # left reg
    movl   12(%rbx), %edx                     # right reg
    mov    (%r15,%rcx,8), %rax                # l
    mov    (%r15,%rdx,8), %rcx                # r
    cmp    %rax, %rcx
    je     .Ljne_notake                        # identical bits -> not "neq"
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ljne_num                           # both plain numbers
    # string/string or table/table: content comparison (no bail)
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Ljne_table                         # not string: maybe table
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Ljne_bail
    call   .Lstr_eq
    jne    .Ljne_take                          # contents differ: neq true
    jmp    .Ljne_notake                        # equal: neq false
.Ljne_table:
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ljne_bail                         # not table: C ladder
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ljne_bail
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
.Ljne_bail:
    jmp    .Ldone
.Ljne_take:
    movl   4(%rbx), %r9d
    mov    VM_code(%r14), %rcx
    shl    $4, %r9
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Ljne_notake:
    NEXTI

# OP_CMP_EQ (44) / OP_CMP_NEQ (45)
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
    je     .Lceq_true                          # identical bits: equal (none==none,
                                                # string ptr eq, table eq ptr, etc.)
    # string/string or table/table: content comparison (no bail)
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Lceq_table                          # not string: maybe table
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Lceq_bail
    call   .Lstr_eq
    jne    .Lceq_false                          # content differs
    jmp    .Lceq_true                          # content equal
.Lceq_table:
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Lceq_bail                          # not table: C ladder
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Lceq_bail
    call   .Ltable_eq
    jne    .Lceq_false                          # content differs
    jmp    .Lceq_true                          # content equal
.Lceq_num:
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0
    jp     .Lceq_false                         # nan == -> false
    jne    .Lceq_false
    jmp    .Lceq_true
.Lceq_bail:
    jmp    .Ldone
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
    NEXTI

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
    je     .Lcneq_false                        # identical bits -> equal -> neq false
    # string/string or table/table: content comparison (no bail)
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Lcneq_table                        # not string: maybe table
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Lcneq_bail
    call   .Lstr_eq
    jne    .Lcneq_true                          # content differs -> neq true
    jmp    .Lcneq_false                         # equal -> neq false
.Lcneq_table:
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Lcneq_bail                         # not table: C ladder
    mov    %rcx, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Lcneq_bail
    call   .Ltable_eq
    jne    .Lcneq_true                          # content differs -> neq true
    jmp    .Lcneq_false                         # equal -> neq false
.Lcneq_num:
    vmovq  %rax, %xmm0
    vmovq  %rcx, %xmm1
    vucomisd %xmm1, %xmm0
    jp     .Lcneq_true                         # nan != -> true
    jne    .Lcneq_true
    jmp    .Lcneq_false
.Lcneq_bail:
    jmp    .Ldone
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
    NEXTI

.Lop_concat:
    # operand fetch + string/string gate
    movl   4(%rbx), %r9d                      # dest
    movl   8(%rbx), %ecx                     # left reg
    movl   12(%rbx), %edx                    # right reg
    mov    (%r15,%rcx,8), %rax                # l raw
    mov    (%r15,%rdx,8), %rdx                # r raw
    # any non-(string+string) pair: shared c helper handles all mixes
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lcon_mixed
    mov    %rsi, %r10
    mov    %rdx, %r11
    and    %r10, %r11
    cmp    %r10, %r11
    jne    .Lcon_mixed
    mov    %rax, %r10
    shr    $48, %r10
    and    $7, %r10d
    cmp    $3, %r10d
    jne    .Lcon_mixed
    mov    %rdx, %r11
    shr    $48, %r11
    and    $7, %r11d
    cmp    $3, %r11d
    jne    .Lcon_mixed
    movabs $PTR_MASK, %r10
    mov    %rax, %r11
    and    %r10, %r11                          # a  (r11)
    mov    %rdx, %r12
    and    %r10, %r12                          # b  (r12)
    mov    STR_length(%r11), %r10d             # la (r10d, zero-extended)
    mov    STR_length(%r12), %r8d              # lb (r8d)
    # accumulator path: dest == left reg AND ref_count == 1
    cmpl   %ecx, %r9d
    jne    .Lcon_fresh
    cmpl   $1, 0(%r11)
    jne    .Lcon_fresh
    # realloc(a, 48 + la + lb + 1)
    mov    %r11, %rdi                          # ptr
    mov    %r10, %rax                          # la (64-bit)
    lea    (STR_CHARS+1)(%rax,%r8), %rsi        # size = header + la + lb + NUL
    push   %rbx
    push   %r12                                # [b]
    push   %r13
    push   %r14
    push   %r15
    push   %r10                                # [la] (saved across call)
    push   %r8                                 # [lb]
    vzeroupper
    call   realloc@PLT
    pop    %r8                                 # [lb]
    pop    %r10                                # [la]
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12                                # [b]
    pop    %rbx
    movabs $QNAN_BITS, %rsi
    test   %rax, %rax
    je     .Lcon_bail                          # realloc failed: C retries
    # out in rax; append b at out->chars + la; r10=la, r8=lb, r12=b restored
    push   %rax                                # [out]
    push   %r10                               # [la]
    push   %r8                                # [lb]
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
    movb   $0, STR_CHARS(%rax,%rcx)           # chars[la+lb] = 0
    # regs[dest] = MAKE_STRING(out) (overwrite, no decref)
    movabs $PTR_MASK, %r11
    and    %r11, %rax
    movabs $TAG_STRING_ENC, %r11
    or     %r11, %rax
    movl   4(%rbx), %r9d                      # dest (reloaded: r9 is volatile)
    mov    %rax, (%r15,%r9,8)
    NEXTI

.Lcon_fresh:
    # fresh exact allocation: out = malloc(48 + la + lb + 1)
    mov    %r10, %rax                          # la (64-bit)
    add    %r8, %rax                           # total = la + lb
    lea    (STR_CHARS+1)(%rax), %rdi            # + header + NUL(1)
    push   %rbx
    push   %r11                                # [a]
    push   %r12                                # [b]
    push   %r13
    push   %r14
    push   %r15
    push   %r10                                # [la]
    push   %r8                                 # [lb]
    vzeroupper
    call   malloc@PLT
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
    je     .Lcon_bail                          # malloc fail: C handles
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
    push   %r10                               # [la]
    push   %r8                                # [lb]
    lea    STR_chars(%r11), %rdx               # src = a->chars
    mov    %r10, %rcx                           # cnt = la
    lea    STR_chars(%rax), %rdi                # dst = out->chars
    call   .Lcon_memcpy
    pop    %r8
    pop    %r10
    pop    %rax                                 # out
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
    pop    %rax                                 # out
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

# mixed concat: any non-string operand pair goes through the shared c helper
.Lcon_mixed:
    # spill kernel regs, call, restore, store result
    sub    $80, %rsp                           # keeps rsp 16-aligned for the C call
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
    call   vm_concat_values@PLT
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
    jmp    .Ldone

# memcpy helper for CONCAT
.Lcon_memcpy:
    push   %r8
    xor    %eax, %eax
    test   %ecx, %ecx
    jle    2f
1:  movzbl (%rdx,%rax), %r8d
    mov    %r8b, (%rdi,%rax)
    add    $1, %eax
    cmp    %ecx, %eax
    jb     1b
2:  pop    %r8
    ret

# OP_TABLE_APPEND (69)
.Lop_table_append:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %edx                      # val reg
    mov    (%r15,%rcx,8), %rdi                 # table value
    movabs $PTR_MASK, %rax
    and    %rax, %rdi                          # table* t
    mov    TBL_array_part(%rdi), %r8           # array_part
    test   %r8, %r8
    je     .Lta_bail                           # lazy init: C
    mov    TBL_array_count(%rdi), %eax         # idx = count
    cmp    TBL_array_capacity(%rdi), %eax
    jae    .Lta_bail                           # needs grow: C
    mov    (%r15,%rdx,8), %r10                 # val
    mov    (%r8,%rax,8), %r11                  # old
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
    jmp    .Ldone

# OP_LOAD_GLOBAL (89)
.Lop_load_global:
    movl   4(%rbx), %ecx                      # dest reg
    movl   8(%rbx), %edx                      # global idx
    mov    VM_globals(%r14), %rdi
    mov    (%rdi,%rdx,8), %rax                # gv
    mov    (%r15,%rcx,8), %r8                  # old dest
    # gv tagged: incref; .Linc_ref clobbers rax: gv must survive on stack
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    push   %rax                                # [gv]
    mov    %rax, %rdi
    call   .Linc_ref
    pop    %rax                                # gv restored
    movl   4(%rbx), %ecx                      # dest reg: reload
    movl   8(%rbx), %edx                      # idx: reload
    mov    VM_globals(%r14), %rdi
    mov    (%rdi,%rdx,8), %rax                # gv re-read
1:  # old dest tagged: decref
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   4(%rbx), %ecx                      # dest reg (volatile: reload)
    mov    VM_globals(%r14), %rdi
    mov    8(%rbx), %edx
    mov    (%rdi,%rdx,8), %rax                # gv re-read (stable)
2:  mov    %rax, (%r15,%rcx,8)
    NEXTI

.Lop_store_global:
    movl   4(%rbx), %ecx                      # src reg
    movl   8(%rbx), %edx                      # global idx
    mov    (%r15,%rcx,8), %rax                # sv
    mov    VM_globals(%r14), %rdi
    mov    (%rdi,%rdx,8), %r8                  # old global
    # sv tagged: incref (inc_ref clobbers rax/rcx/rdx/rdi: reload all after)
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %rax, %rdi
    call   .Linc_ref
    movl   4(%rbx), %ecx                      # src reg: reload (volatile)
    movl   8(%rbx), %edx                      # global idx: reload
    mov    (%r15,%rcx,8), %rax                # sv re-read
1:  # old global tagged: decref
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   4(%rbx), %ecx                      # src reg: reload
    movl   8(%rbx), %edx                      # global idx: reload
    mov    (%r15,%rcx,8), %rax                # sv re-read
2:  mov    VM_globals(%r14), %rdi
    mov    %rax, (%rdi,%rdx,8)
    NEXTI

.Lop_jump_table:
    TRY_JIT_LOOP
    movl   4(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %rax
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ljt_bail                          # not number: C
    vmovq  %rax, %xmm0
    cvttsd2si %xmm0, %eax                     # (int)n
    vmovq  %rax, %xmm1
    cvtsi2sd %eax, %xmm1
    vucomisd %xmm1, %xmm0
    jne    .Ljt_bail                          # fractional: C
    movl   %eax, %r8d
    subl   8(%rbx), %r8d                       # offset = (int)n - min_val
    # constants[op2]: addresses @ +8, count @ +24 (48-byte Constant)
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    8(%rdi), %r9                        # addresses
    mov    24(%rdi), %ecx                      # count
    cmpl   %ecx, %r8d
    jae    .Ljt_fall                           # out of range: no match
    movslq %r8d, %r8
    mov    (%r9,%r8,4), %r9d                   # addresses[offset]
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Ljt_bail:
    jmp    .Ldone
.Ljt_fall:
    NEXTI

# OP_JUMP_MATCH_STR (38)
.Lop_jump_match_str:
    movl   8(%rbx), %ecx                      # subject reg
    mov    (%r15,%rcx,8), %rax
    mov    %rax, %r10                          # keep original bits in r10
    mov    %rsi, %r11
    mov    %rax, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    1f                                  # not tagged: no match
    shr    $48, %rax                          # tag from ORIGINAL bits
    and    $7, %eax
    cmp    $3, %eax
    jne    1f                                  # not a string: no match
    # re-read the subject value (rax now holds tag bits)
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    # case_obj = chunk->constants[op2].cached_str
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi
    mov    40(%rdi), %r11                      # b = case string
    mov    %rax, %r12
    movabs $PTR_MASK, %r10
    and    %r10, %r12                          # a = subject
    cmp    %r11, %r12
    je     .Ljms_match                         # identity
    mov    STR_length(%r12), %r8d
    cmp    STR_length(%r11), %r8d
    jne    1f                                  # length differs
    cmpb   $0, STR_hash_computed(%r12)
    je     .Ljms_bail                          # need lazy hash: C
    cmpb   $0, STR_hash_computed(%r11)
    je     .Ljms_bail                          # case hash not ready: C
    mov    STR_hash(%r12), %r9d
    cmp    STR_hash(%r11), %r9d
    jne    1f                                  # hash differs
    # byte compare: la = lb = r8d; rdi/rcx scratch (volatile), rsi stays QNAN
    lea    STR_chars(%r12), %rdi               # a chars
    lea    STR_chars(%r11), %rdx               # b chars
    xor    %ecx, %ecx                          # offset
2:  cmpl   %r8d, %ecx
    jae    .Ljms_match                         # all equal: match
    movzbl (%rdi,%rcx), %eax
    movzbl (%rdx,%rcx), %r10d
    cmp    %r10d, %eax
    jne    1f                                  # differ: no match
    incl   %ecx
    jmp    2b
1:  NEXTI
.Ljms_bail:
    jmp    .Ldone
.Ljms_match:
    movl   4(%rbx), %r9d                      # target
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
1:  NEXTI

# RETURN family (81..85)
.Lop_return:
    movl   4(%rbx), %ecx                      # value reg
    mov    (%r15,%rcx,8), %r12                 # ret_val
    call   .Lret_coro
    jmp    .Lret_common

.Lop_return_num:
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r12                 # number: no incref, no dest decref
    call   .Lret_coro
    jmp    .Lret_store_nodec

.Lop_return_num_imm:
    movslq 8(%rbx), %rax                      # (int)op1
    cvtsi2sd %eax, %xmm0
    vmovq  %xmm0, %r12                        # number bits: never tagged
    call   .Lret_coro
    jmp    .Lret_store_path

.Lop_return_bool:
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r12                 # bool: no incref, no dest decref
    call   .Lret_coro
    jmp    .Lret_store_nodec

.Lop_return_none:
    movabs $TAG_NONE_ENC, %r12
    call   .Lret_coro
    jmp    .Lret_store_path

# coroutine completion: shared by all RETURN variants
.Lret_coro:
    mov    VM_current_task(%r14), %r10
    test   %r10, %r10
    jz     .Lret_coro_ret
    cmpl   $0, VM_call_depth(%r14)
    jne    .Lret_coro_ret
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
    vzeroupper
    call   future_resolve@PLT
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
    movabs $QNAN_BITS, %rsi                    # restore QNAN constant
    movl   $0, VM_current_task(%r14)           # leave coroutine mode
    movb   $0, VM_running(%r14)                # stop this slice
    mov    %rbx, %rax                          # return current ip
    add    $8, %rsp                             # discard the stub return slot
    jmp    .Ldone
.Lret_coro_ret:
    ret

.Lret_common:
    # RETURN: incref ret_val if tagged
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Lret_store_path
    mov    %r12, %rdi
    call   .Linc_ref

.Lret_store_path:
    movl   VM_call_depth(%r14), %eax
    testl  %eax, %eax
    je     .Lret_bail                          # coroutine / top-level: C
    subl   $1, %eax                             # eax = call_depth - 1 (frame index to pop)
    movl   %eax, VM_call_depth(%r14)            # store decremented depth
    shl    $5, %eax                             # * 32 = CF_SIZE
    lea    VM_call_stack(%r14), %rdx   # inline array, not a pointer
    add    %rdx, %rax
    mov    %rax, %r9                            # cf
    movl   CF_frame_index(%r9), %ecx
    movl   %ecx, VM_current_frame(%r14)
    mov    CF_caller_regs(%r9), %r15           # r15 = caller regs (kernel view)
    mov    %r15, VM_registers(%r14)
    movl   CF_base_iter(%r9), %ecx
    movl   %ecx, VM_iterator_depth(%r14)
    movl   CF_base_titer(%r9), %ecx
    movl   %ecx, VM_table_iter_depth(%r14)
    movl   CF_dest_reg(%r9), %ecx
    mov    (%r15,%rcx,8), %r8                   # old dest value
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   CF_dest_reg(%r9), %ecx              # dest: reload after dec clobber
1:  mov    %r12, (%r15,%rcx,8)                 # regs[dest] = ret_val
    jmp    .Lret_jump
.Lret_store_nodec:
    movl   VM_call_depth(%r14), %eax
    testl  %eax, %eax
    je     .Lret_bail                          # coroutine / top-level: C
    subl   $1, %eax                             # eax = call_depth - 1 (frame index to pop)
    movl   %eax, VM_call_depth(%r14)            # store decremented depth
    shl    $5, %eax                             # * 32 = CF_SIZE
    lea    VM_call_stack(%r14), %rdx   # inline array, not a pointer
    add    %rdx, %rax
    mov    %rax, %r9                            # cf
    movl   CF_frame_index(%r9), %ecx
    movl   %ecx, VM_current_frame(%r14)
    mov    CF_caller_regs(%r9), %r15           # r15 = caller regs (kernel view)
    mov    %r15, VM_registers(%r14)
    movl   CF_base_iter(%r9), %ecx
    movl   %ecx, VM_iterator_depth(%r14)
    movl   CF_base_titer(%r9), %ecx
    movl   %ecx, VM_table_iter_depth(%r14)
    movl   CF_dest_reg(%r9), %ecx
    mov    %r12, (%r15,%rcx,8)                 # regs[dest] = ret_val (no decref of old)
    # fallthrough
.Lret_jump:
    movl   CF_return_address(%r9), %r9d        # return pc
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Lret_bail:
    jmp    .Ldone

# CALL family (76..80)
.Lop_call_0:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax                   # >= VM_MAX_CALL_FRAMES-1
    jae    .Lcall_bail
# ifdef APEX_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     1f                                 # no jit: regular call
    # native callee fast path: vm_asm_jit_call_0(vm, func_idx, dest_reg)
    sub    $32, %rsp
    mov    %rsi, (%rsp)
    vzeroupper
    mov    %r14, %rdi                         # vm
    movl   8(%rbx), %esi                      # func_idx
    movl   4(%rbx), %edx                      # dest_reg
    call   vm_asm_jit_call_0@PLT
    mov    (%rsp), %rsi
    add    $32, %rsp
    testb  %al, %al
    jz     1f                                 # not native: regular call
    cmpb   $0, VM_running(%r14)
    je     .Ldone                             # callee stopped the vm
    NEXTI
1:
# endif
    jmp    .Lcall_setup

.Lop_call_1:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax
    jae    .Lcall_bail
# ifdef APEX_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     1f                                 # no jit: regular call
    # native callee fast path: vm_asm_jit_call_1(vm, func_idx, dest, arg)
    sub    $32, %rsp
    mov    %rsi, (%rsp)
    vzeroupper
    mov    %r14, %rdi                         # vm
    movl   8(%rbx), %esi                      # func_idx
    movl   4(%rbx), %edx                     # dest_reg
    movl   12(%rbx), %ecx                     # arg reg index
    mov    (%r15,%rcx,8), %rcx                # arg value -> rcx
    call   vm_asm_jit_call_1@PLT
    mov    (%rsp), %rsi
    add    $32, %rsp
    testb  %al, %al
    jz     1f                                 # not native (or tagged arg): regular
    cmpb   $0, VM_running(%r14)
    je     .Ldone                             # callee stopped the vm
    NEXTI
1:
# endif
    movl   12(%rbx), %r10d                     # arg reg
    mov    (%r15,%r10,8), %r12                  # _arg snapshot (callee-saved)
    jmp    .Lcall_setup

.Lop_call_2:
    movl   VM_call_depth(%r14), %eax
    cmpl   $(1024 - 1), %eax
    jae    .Lcall_bail
# ifdef APEX_JIT_ENABLED
    mov    VM_jit(%r14), %rax
    test   %rax, %rax
    jz     1f                                 # no jit: regular call
    # native callee fast path: vm_asm_jit_call_2(vm, func_idx, dest, a1, a2)
    sub    $32, %rsp
    mov    %rsi, (%rsp)
    vzeroupper
    mov    %r14, %rdi                         # vm
    movl   8(%rbx), %esi                      # func_idx
    movl   4(%rbx), %edx                      # dest_reg
    movl   12(%rbx), %r8d                     # arg_base
    mov    (%r15,%r8,8), %rcx                 # a1 -> rcx (4th param)
    inc    %r8                                 # arg_base + 1
    mov    (%r15,%r8,8), %r8                  # a2 -> r8 (5th param)
    call   vm_asm_jit_call_2@PLT
    mov    (%rsp), %rsi
    add    $32, %rsp
    testb  %al, %al
    jz     1f                                 # not native: regular call
    cmpb   $0, VM_running(%r14)
    je     .Ldone                             # callee stopped the vm
    NEXTI
1:
# endif
    # args live in consecutive caller registers arg_base, arg_base+1
    movl   12(%rbx), %r10d                     # arg_base
    mov    (%r15,%r10,8), %rax                  # arg0
    push   %rax
    leaq   1(%r10), %r10
    mov    (%r15,%r10,8), %rax                  # arg1
    push   %rax
    jmp    .Lcall2_setup

# shared frame push; entered with eax = call_depth
.Lcall_setup:
    # pre-checks, no mutation
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx                       # next frame idx
    cmpl   $1024, %edx                         # VM_MAX_FRAMES (== CALL_FRAMES)
    jae    .Lcall_bail
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax                       # func_idx
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    mov    FN_max_registers(%rax), %edi        # needed
    mov    VM_frame_capacity(%r14), %r10
    mov    (%r10,%rdx,4), %r8d                 # frame_cap[next]
    cmpl   %edi, %r8d
    jle    .Lcall_grow                         # need C ensure_register_capacity
    # green: compute cf = &call_stack[call_depth]
    movl   VM_call_depth(%r14), %eax
    imul   $CF_SIZE, %eax, %eax
    lea    VM_call_stack(%r14), %rdx
    add    %rdx, %rax
    mov    %rax, %r9                           # cf
    # write the frame
    lea    16(%rbx), %rdx                      # ip + 1
    mov    VM_code(%r14), %rcx
    sub    %rcx, %rdx
    sar    $4, %rdx                            # byte diff -> instruction index
    movl   %edx, CF_return_address(%r9)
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
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx                       # next frame idx (recompute)
    movl   %edx, VM_current_frame(%r14)        # commit frame switch
    mov    VM_frame_offset(%r14), %r10
    mov    (%r10,%rdx,4), %r10d                # frame_offset[next]
    shl    $3, %r10
    mov    VM_register_pool(%r14), %r11
    add    %r10, %r11
    mov    %r11, %r15                          # callee regs
    mov    %r11, VM_registers(%r14)
    # CALL_1: copy _arg into regs[0] with incref/decref
    mov    (%rbx), %eax                        # opcode
    cmpl   $79, %eax
    jne    .Lcall_go
    mov    (%r15), %r8                         # old slot value
    mov    %r12, (%r15)                        # regs[0] = _arg
    mov    %rsi, %rax
    mov    %r12, %rdi
    and    %rax, %rdi
    cmp    %rax, %rdi
    jne    1f
    call   .Linc_ref
1:  mov    %rsi, %rax
    mov    %r8, %rdi
    and    %rax, %rdi
    cmp    %rax, %rdi
    jne    2f
    call   .Ldec_ref
2:  # r15 preserved by helpers (callee-saved contract)
.Lcall_go:
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    mov    FN_address(%rax), %r9d
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch

# CALL_2: same frame push with two args copied to regs[0..1]
.Lcall2_setup:
    # pre-checks, no mutation
    mov    VM_current_task(%r14), %r10
    test   %r10, %r10
    jne    .Lcall2_bail_pop2                    # coroutine: C owns it
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx                        # next frame idx
    cmpl   $1024, %edx
    jae    .Lcall2_bail_pop2
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax                       # func_idx
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    mov    FN_max_registers(%rax), %edi          # needed
    mov    VM_frame_capacity(%r14), %r10
    mov    (%r10,%rdx,4), %r8d
    cmpl   %edi, %r8d
    jle    .Lcall2_bail_pop2
    # green: compute cf = &call_stack[call_depth]
    movl   VM_call_depth(%r14), %eax
    imul   $CF_SIZE, %eax, %eax
    lea    VM_call_stack(%r14), %rdx
    add    %rdx, %rax
    mov    %rax, %r9                            # cf
    # write the frame
    lea    16(%rbx), %rdx
    mov    VM_code(%r14), %rcx
    sub    %rcx, %rdx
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
    addl   $1, VM_call_depth(%r14)              # push
    movl   VM_current_frame(%r14), %ecx
    leal   1(%ecx), %edx
    movl   %edx, VM_current_frame(%r14)
    mov    VM_frame_offset(%r14), %r10
    mov    (%r10,%rdx,4), %r10d
    shl    $3, %r10
    mov    VM_register_pool(%r14), %r11
    add    %r10, %r11
    mov    %r11, %r15                           # callee regs
    mov    %r11, VM_registers(%r14)
    # pop args: [arg1][arg0] on stack; store to regs[1], regs[0]
    pop    %rcx                                 # arg1
    mov    %rcx, %r12                           # arg1 (callee-saved)
    pop    %rax                                 # arg0
    # regs[0] = arg0
    mov    (%r15), %r8                          # old0
    mov    %rax, (%r15)
    mov    %rsi, %rdx
    mov    %rax, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    1f
    call   .Linc_ref
1:  mov    %rsi, %rdx
    mov    %r8, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    2f
    call   .Ldec_ref
2:  # regs[1] = arg1
    mov    8(%r15), %r8                          # old1
    mov    %r12, 8(%r15)
    mov    %rsi, %rdx
    mov    %r12, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    5f
    call   .Linc_ref
5:  mov    %rsi, %rdx
    mov    %r8, %rdi
    and    %rdx, %rdi
    cmp    %rdx, %rdi
    jne    6f
    call   .Ldec_ref
6:  jmp    .Lcall_go

.Lcall2_bail_pop2:
    add    $16, %rsp                            # drop the two arg snapshots
    jmp    .Ldone

# frame capacity insufficient
.Lcall_grow:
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
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_functions(%rdi), %rdi
    movl   8(%rbx), %eax                 # func_idx = op1
    imul   $FN_SIZE, %eax, %eax
    add    %rdi, %rax
    movl   FN_max_registers(%rax), %edx  # needed = FN_max_registers of callee
    mov    %r14, %rdi
    movl   VM_current_frame(%r14), %esi
    incl   %esi                          # frame_idx = current + 1
    vzeroupper
    call   vm_ensure_frame_capacity@PLT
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
    jz     .Lcall_bail               # growth failed: give up
    mov    VM_registers(%r14), %r15  # reload (pool may have moved)
    jmp    .Lcall_setup
.Lcall_bail:
    jmp    .Ldone

# OP_NEW_TABLE (70)
.Lop_new_table:
    movl   4(%rbx), %ecx                     # dest reg
    # r12 is callee-saved and survives the table_create call: stash old value
    mov    (%r15,%rcx,8), %r12               # old value
    mov    $8, %edi                          # table_create(8)
    call   table_create@PLT
    movabs $QNAN_BITS, %rsi                  # table_create clobbers rsi (caller-saved)
    movabs $0x7FFC000000000000, %r10         # QNAN | TAG_TABLE(4)<<48
    or     %rax, %r10                        # tagged table value (r10: preserved by dec)
    movl   4(%rbx), %ecx                     # dest reload: table_create clobbers ecx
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

# OP_POP_ITER (57) / OP_POP_TABLE_ITER (58)
.Lop_pop_iter:
    movl   VM_iterator_depth(%r14), %eax
    testl  %eax, %eax
    jns    1f
    subl   $1, %eax
    movl   %eax, VM_iterator_depth(%r14)
1:  NEXTI

.Lop_pop_table_iter:
    movl   VM_table_iter_depth(%r14), %eax
    testl  %eax, %eax
    jns    1f
    subl   $1, %eax
    movl   %eax, VM_table_iter_depth(%r14)
1:  NEXTI

# OP_TABLE_GET_NUM (62)
.Lop_table_get_num:
    movl   8(%rbx), %edx                      # table reg
    movl   12(%rbx), %r8d                      # key reg
    mov    (%r15,%rdx,8), %rax                # table_val
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ltcgn_bail
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ltcgn_bail
    movabs $PTR_MASK, %r10
    and    %r10, %rax                         # t
    vmovq  (%r15,%r8,8), %xmm0                # num
    cvttsd2si %xmm0, %r9d                     # (int)num
    vmovq  %r9, %xmm1
    cvtsi2sd %r9d, %xmm1                      # (double)(int)num
    vucomisd %xmm1, %xmm0
    jne    .Ltcgn_bail                        # not whole: C
    subl   $1, %r9d                           # idx
    cmpl   TBL_array_count(%rax), %r9d
    jae    .Ltcgn_bail
    cmpq   $0, TBL_array_part(%rax)
    je     .Ltcgn_bail
    mov    TBL_array_part(%rax), %rdi
    mov    (%rdi,%r9,8), %r12                 # val
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  movl   4(%rbx), %ecx                      # dest reload
    mov    (%r15,%rcx,8), %r8                  # old dest
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
    movl   4(%rbx), %ecx                      # dest reload after dec
2:  mov    %r12, (%r15,%rcx,8)
    NEXTI
.Ltcgn_bail:
    jmp    .Ldone

# OP_TABLE_SET_NUM (67)
.Lop_table_set_num:
    movl   4(%rbx), %ecx                      # table reg
    movl   8(%rbx), %edx                      # key reg
    movl   12(%rbx), %r8d                      # val reg
    mov    (%r15,%rcx,8), %rax                # table_val
    mov    %rsi, %r11
    mov    %rax, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    .Ltcsn_bail
    shr    $48, %r10
    and    $7, %r10d
    cmp    $4, %r10d
    jne    .Ltcsn_bail
    movabs $PTR_MASK, %r10
    and    %r10, %rax                         # t
    vmovq  (%r15,%rdx,8), %xmm0               # num
    cvttsd2si %xmm0, %r9d                     # (int)num
    vmovq  %r9, %xmm1
    cvtsi2sd %r9d, %xmm1
    vucomisd %xmm1, %xmm0
    jne    .Ltcsn_bail                        # not whole: C
    subl   $1, %r9d                           # idx
    cmpl   TBL_array_capacity(%rax), %r9d
    jae    .Ltcsn_bail                        # growth: C
    cmpq   $0, TBL_array_part(%rax)
    je     .Ltcsn_bail
    mov    TBL_array_part(%rax), %rdi
    mov    (%rdi,%r9,8), %r12                 # old
    mov    (%r15,%r8,8), %r10                 # val (r10 survives inc/dec)
    mov    %r10, (%rdi,%r9,8)                 # store
    # val tagged? incref
    mov    %rsi, %r11
    mov    %r10, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    1f
    mov    %r10, %rdi
    call   .Linc_ref
    # val was tagged: array_part/idx may have moved; reload base + idx
    movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r10
    and    %r10, %rax
    vmovq  (%r15,%rdx,8), %xmm0
    cvttsd2si %xmm0, %r9d
    subl   $1, %r9d
    mov    TBL_array_part(%rax), %rdi
    mov    (%rdi,%r9,8), %r12                 # old re-read
1:  # old tagged? decref
    mov    %rsi, %r11
    mov    %r12, %r9
    and    %r11, %r9
    cmp    %r11, %r9
    jne    2f
    mov    %r12, %rdi
    call   .Ldec_ref
2:  # idx+1 > array_count? update (rax still holds t for the plain path)
    leal   1(%r9), %r11d
    cmpl   TBL_array_count(%rax), %r11d
    jle    3f
    movl   %r11d, TBL_array_count(%rax)
3:  NEXTI
.Ltcsn_bail:
    jmp    .Ldone

# OP_TABLE_ITER_INIT (55)
.Lop_table_iter_init:
    movl   VM_table_iter_depth(%r14), %eax
    leal   1(%eax), %edx
    cmpl   $1024, %edx                        # VM_MAX_ITER_STACK (unsigned)
    jae    .Ltin_bail                         # overflow: C error path
    movl   %edx, VM_table_iter_depth(%r14)
    movl   4(%rbx), %ecx                      # table reg
    mov    (%r15,%rcx,8), %rax                # table value
    mov    %rax, %r10                          # keep original bits in r10
    mov    %rsi, %r11
    and    %r11, %r10                          # r10 = val & QNAN
    cmp    %r11, %r10
    jne    1f                                  # not tagged: empty iter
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
    add    %rdx, %rdi                          # iter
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
    jmp    .Ldone

.Lop_table_iter_next:
    TRY_JIT_LOOP
    movl   VM_table_iter_depth(%r14), %eax
    shl    $5, %eax
    mov    VM_table_iters(%r14), %rdi
    add    %rdi, %rax                          # iter
    mov    TI_table(%rax), %r10                 # t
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
    je     .Ltin_next_slot                    # skip hole
    # publish into regs[op0]
    movl   4(%rbx), %ecx                      # var reg
    mov    (%r15,%rcx,8), %r8                  # old
    mov    %r12, (%r15,%rcx,8)
    # val tagged? incref
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  movl   4(%rbx), %ecx                      # var reg reload
    mov    (%r15,%rcx,8), %r8                  # old (re-read)
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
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
    mov    (%r15,%rcx,8), %r8
    mov    %r12, (%r15,%rcx,8)
    mov    %rsi, %r11
    mov    %r12, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    1f
    mov    %r12, %rdi
    call   .Linc_ref
1:  movl   4(%rbx), %ecx
    mov    (%r15,%rcx,8), %r8
    mov    %rsi, %r11
    mov    %r8, %r10
    and    %r11, %r10
    cmp    %r11, %r10
    jne    2f
    mov    %r8, %rdi
    call   .Ldec_ref
2:  NEXTI
.Ltin_exit:
    # pop iterator frame and jump to exit_addr (op2)
    subl   $1, VM_table_iter_depth(%r14)
    movl   12(%rbx), %ecx                      # exit addr
    shl    $4, %ecx
    mov    VM_code(%r14), %rdx
    add    %rdx, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Ltin_hash:
    jmp    .Ldone                              # hash part: C

# OP_SWITCH_NUM (43)
.Lop_switch_num:
    movl   8(%rbx), %ecx                      # subj reg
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
    je     .Lswn_default                      # nan/inf bits: default
    movabs $0x8000000000000000, %r11
    cmp    %r11, %rax
    jne    1f
    xor    %eax, %eax                          # -0.0 -> +0.0
1:  mov    %rax, %r12                          # r12 = canonical bits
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
    movl   12(%rbx), %edx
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
    mov    %r12, %r11                          # bits (high half clobbered? r12 was shifted!)
    # r12 high-half was destroyed by the FNV shift
    movl   8(%rbx), %ecx
    mov    (%r15,%rcx,8), %rax
    movabs $0x8000000000000000, %r13
    cmp    %r13, %rax
    jne    3f
    xor    %eax, %eax
3:  cmp    %r9, %rax
    jne    .Lswn_default                       # bits differ
    # match: jump to e->target
    movslq 8(%rdi), %r9
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Lswn_default:
    # jump to c->num_switch.default_pc — reload c
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # c
    movslq 16(%rdi), %r9                       # default_pc
    shl    $4, %r9
    mov    VM_code(%r14), %rcx
    add    %r9, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch

# OP_SWITCH_STR (42)
.Lop_switch_str:
    movl   8(%rbx), %ecx                      # subj reg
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
    movl   8(%rbx), %ecx                      # reload subj reg
    mov    (%r15,%rcx,8), %rax
    movabs $PTR_MASK, %r9
    and    %r9, %rax                          # s
    mov    %rax, %r12                          # r12 = s
    # lazy djb2: h = 5381; h = h*33 + c  (h in r8d)
    cmpb   $0, STR_hash_computed(%r12)
    jne    .Lsws_h2
    mov    $5381, %r8d
    movl   STR_length(%r12), %r10d            # len
    lea    STR_chars(%r12), %rdi
    xor    %ecx, %ecx
1:  cmpl   %r10d, %ecx
    jae    2f
    movzbl (%rdi,%rcx), %eax
    mov    %r8d, %r11d
    shll   $5, %r11d                          # h<<5
    add    %r8d, %r11d                        # (h<<5)+h = h*33
    add    %eax, %r11d                        # + char
    mov    %r11d, %r8d
    incl   %ecx
    jmp    1b
2:  movl   %r8d, STR_hash(%r12)
    movb   $1, STR_hash_computed(%r12)
.Lsws_h2:
    movl   STR_hash(%r12), %r8d               # h
    # e = &constants[op1].str_switch.entries[((h^addend)&mask)*12]
    mov    VM_chunk(%r14), %rdi
    mov    CHUNK_constants(%rdi), %rdi
    movl   12(%rbx), %edx
    imul   $48, %edx, %edx
    add    %rdx, %rdi                          # &constants[op1]
    mov    %rdi, %r13                          # r13 = c
    movl   8(%r13), %r9d                       # mask
    movl   12(%r13), %r11d                     # addend
    xor    %r11d, %r8d
    and    %r9d, %r8d                         # idx
    mov    24(%r13), %rdi                      # entries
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
    # cs = constants[e->case_const_idx].cached_str (rax/rcx/rdx scratch)
    movslq 8(%rdi), %rdx                       # case_const_idx
    mov    VM_chunk(%r14), %rcx
    mov    CHUNK_constants(%rcx), %rcx
    imul   $48, %rdx, %rdx
    add    %rdx, %rcx                          # &constants[case_idx]
    mov    40(%rcx), %r13                      # r13 = cs
    cmp    %r13, %r12
    je     .Lsws_match                         # identity
    movl   STR_length(%r13), %r9d
    cmpl   STR_length(%r12), %r9d
    jne    .Lsws_default                       # length differs
    # byte compare (saves e in r14? no — kernel reg! use rdx)
    movslq 4(%rdi), %rdx                       # save e->target in rdx
    lea    STR_chars(%r12), %r10               # wait r10 was len earlier; done with it
    lea    STR_chars(%r13), %r11               # scratch
    movl   STR_length(%r12), %ecx              # len
    xor    %eax, %eax
3:  cmpl   %ecx, %eax
    jae    .Lsws_match
    movzbl (%r10,%rax), %r9d
    movzbl (%r11,%rax), %r11d
    cmpl   %r11d, %r9d
    jne    .Lsws_default
    incl   %eax
    jmp    3b
.Lsws_match:
    # rdx = e->target
    shl    $4, %rdx
    mov    VM_code(%r14), %rcx
    add    %rdx, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch
.Lsws_default:
    # jump to c->str_switch.default_pc; r13 = c
    movslq 16(%r13), %rdx                      # default_pc
    shl    $4, %rdx
    mov    VM_code(%r14), %rcx
    add    %rdx, %rcx
    mov    %rcx, %rbx
    jmp    .Ldispatch

# OP_HALT (91): vm:running = false; return ip so C runs its halt path
.Lop_halt:
    movb   $0, VM_running(%r14)
    jmp    .Ldone

# fallback: any unlisted opcode (table holes) : return ip to C

.Lop_bail:
    jmp    .Ldone

# 256-slot opcode dispatch table (unset slots : .Lop_bail)
    .section .data
    .align 16
.Lhandles_bitmap:
    .quad 4951760157141521099596496895
    .quad 0
    .align 256

# slot : handler label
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
    .quad .Lop_pop_iter            # 57
    .quad .Lop_pop_table_iter      # 58
    .quad .Lop_table_get           # 59
    .quad .Lop_table_get_const     # 60
    .quad .Lop_table_get_int       # 61
    .quad .Lop_table_get_num       # 62
    .quad .Lop_get_key_str         # 63
    .quad .Lop_table_set_int       # 64
    .quad .Lop_table_set_const     # 65
    .quad .Lop_table_set_int       # 66
    .quad .Lop_table_set_num       # 67
    .quad .Lop_set_key_str         # 68
    .quad .Lop_table_append        # 69
    .quad .Lop_new_table           # 70
    .quad .Lop_load_table          # 71
    .quad .Lop_concat              # 72
    .quad .Lop_and                 # 73
    .quad .Lop_or                  # 74
    .quad .Lop_push_arg            # 75
    .quad .Lop_call                # 76
    .quad .Lop_call_builtin        # 77
    .quad .Lop_call_0              # 78
    .quad .Lop_call_1              # 79
    .quad .Lop_call_2              # 80
    .quad .Lop_return              # 81
    .quad .Lop_return_num          # 82
    .quad .Lop_return_num_imm      # 83
    .quad .Lop_return_bool         # 84
    .quad .Lop_return_none         # 85
    .quad .Lop_await               # 86
    .quad .Lop_async_call_builtin  # 87
    .quad .Lop_async_call          # 88
    .quad .Lop_load_global         # 89
    .quad .Lop_store_global        # 90
    .quad .Lop_halt                # 91
    .quad .Lop_bail             # 92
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