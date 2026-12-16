# source/vm/vm_asm_helpers.inc
# Shared helper subroutines and data constants used by the opcode handlers
# https://github.com/is-nobody/apex-lang
# MIT license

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

    .section .data
    .align 8
.Lone:
    .quad 0x3FF0000000000000  # 1.0
    .text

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

    .align 8
.Lc_load_factor:
    .double 0.75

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