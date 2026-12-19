# source/vm/vm_asm_helpers.inc
# Shared helper subroutines and data constants used by the opcode handlers
# https://github.com/is-nobody/apex-lang
# MIT license

# .Ldec_ref — inline value_decref
.Ldec_ref:
    movabs $QNAN_BITS, %rax                 # self-contained: rsi may hold garbage after
    mov    %rdi, %rcx                       # a c call in the caller (rsi is caller-saved)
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
    call   .Lfor_flush                      # drop the loop cache before c code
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
    call   .Lfor_flush                      # drop the loop cache before c code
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
    sub    $8, %rsp     # align the c call (ten pushes leave rsp off by eight)
    vzeroupper
    call   .Lfor_flush  # drop the loop cache before c code
    call   value_decref@PLT
    add    $8, %rsp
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
    movabs $QNAN_BITS, %rax  # self-contained: rsi may hold garbage after
    mov    %rdi, %rcx        # a c call in the caller (rsi is caller-saved)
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
    sub    $8, %rsp  # align the c call (six pushes leave rsp off by eight)
    vzeroupper
    call   .Lfor_flush  # drop the loop cache before c code
    call   value_incref@PLT
    add    $8, %rsp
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
    call   .Lfor_flush                         # drop the loop cache before c code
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

# string content equality
.Lstr_eq:
    movabs $PTR_MASK, %rdx
    and    %rdx, %rax                         # a
    and    %rdx, %rcx                         # b
    mov    STR_length(%rax), %edx             # la
    cmp    %edx, STR_length(%rcx)             # lb == la?
    jne    .Lstr_eq_false                     # different lengths
    cmp    $8, %edx
    jb     .Lstr_eq_bytes                     # 0..7: byte loop
    cmp    $17, %edx
    jae    .Lstr_eq_long                      # 17+: memcmp
    # 8..16: two overlapping qword compares, both reads stay in bounds
    mov    STR_chars(%rax), %r8
    mov    STR_chars(%rcx), %r9
    cmp    %r8, %r9
    jne    .Lstr_eq_false
    mov    (STR_CHARS-8)(%rax,%rdx), %r8      # last qword of a
    mov    (STR_CHARS-8)(%rcx,%rdx), %r9      # last qword of b
    cmp    %r8, %r9                           # zf=1 iff fully equal
    ret
.Lstr_eq_bytes:
    test   %edx, %edx
    jz     .Lstr_eq_true                      # both empty: equal
    xor    %r8d, %r8d                         # i
1:  movzbl (STR_CHARS)(%rax,%r8,1), %r9d
    cmpb   (STR_CHARS)(%rcx,%r8,1), %r9b
    jne    .Lstr_eq_false
    inc    %r8
    cmp    %rdx, %r8
    jb     1b
.Lstr_eq_true:
    xor    %r8d, %r8d
    test   %r8d, %r8d                         # zf=1
    ret
.Lstr_eq_false:
    mov    $1, %r8d
    test   %r8d, %r8d                         # zf=0
    ret
.Lstr_eq_long:
    push   %r8
    push   %r9
    push   %rax                               # alignment pad for the libc call
    lea    STR_chars(%rax), %rdi
    lea    STR_chars(%rcx), %rsi
    mov    %edx, %edx                         # length (already matched)
    call   .Lfor_flush                        # drop the loop cache before c code
    call   memcmp@PLT
    add    $8, %rsp                           # drop pad
    pop    %r9
    pop    %r8
    movabs $QNAN_BITS, %rsi                   # restore kernel QNAN (clobbered)
    test   %eax, %eax                         # zf=1 iff equal
    ret

# memcpy helper for CONCAT
.Lcon_memcpy:
    cmp    $8, %rcx
    jb     1f
    cmp    $17, %rcx
    jae    3f
    # 8..16 bytes: first and last qword cover the whole payload
    mov    (%rdx), %rax
    mov    %rax, (%rdi)
    mov    -8(%rdx,%rcx), %rax
    mov    %rax, -8(%rdi,%rcx)
    ret
1:  # 0..7 bytes: short byte loop
    test   %rcx, %rcx
    jz     2f
    movzbl (%rdx), %eax
    mov    %al, (%rdi)
    inc    %rdx
    inc    %rdi
    dec    %rcx
    jnz    1b
2:  ret
3:  # 17+ bytes: rep movsb moves 32-64 bytes per cycle on erms hardware
    push   %rsi
    mov    %rdx, %rsi
    rep    movsb
    pop    %rsi
    ret