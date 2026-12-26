bits 64
section .text

; GCC can emit these calls even in freestanding code. Bind them locally
; so bootstrap needs neither libc nor a relocated GOT.
global memset:function hidden
memset:
    cld
    mov r8, rdi
    mov eax, esi
    mov rcx, rdx
    rep stosb
    mov rax, r8
    ret

global memcpy:function hidden
memcpy:
    cld
    mov rax, rdi
    mov rcx, rdx
    rep movsb
    ret

global memmove:function hidden
memmove:
    ; Only copy backwards when src < dst < src + len.
    mov rax, rdi
    sub rax, rsi
    jbe memcpy
    cmp rax, rdx
    jae memcpy
    mov rax, rdi
    mov rcx, rdx
    lea rdi, [rdi + rdx - 1]
    lea rsi, [rsi + rdx - 1]
    std
    rep movsb
    cld
    ret

global memcmp:function hidden
memcmp:
    cld
    mov rcx, rdx
    xor eax, eax            ; ZF also covers a zero-length comparison
    repe cmpsb
    je .done
    movzx eax, byte [rdi - 1]
    movzx edx, byte [rsi - 1]
    sub eax, edx
.done:
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
