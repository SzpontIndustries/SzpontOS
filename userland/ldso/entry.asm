bits 64
default rel
global _start
extern ld_start
section .text
_start:
    cld
    mov r12, rsp
    mov rdi, rsp
    and rsp, -16
    call ld_start
    mov rsp, r12
    xor ebp, ebp
    xor edx, edx
    jmp rax
