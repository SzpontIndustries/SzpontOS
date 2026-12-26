bits 64
default rel
global _start
extern ld_start
extern ld_fini
extern __ehdr_start
; Identify a standalone self-relocator to the legacy kernel ELF loader.
section .note.szpontos note alloc noexec nowrite align=4
    dd 9, 0, 0x535a4c44
    db 'SzpontOS', 0, 0, 0, 0
section .text
_start:
    cld
    mov r12, rsp
    mov rdi, rsp
    lea rsi, [rel __ehdr_start]
    and rsp, -16
    call ld_start
    mov rsp, r12
    xor ebp, ebp
    lea rdx, [rel ld_fini]   ; SysV rtld_fini
    mov r8d, 0x535a4c44     ; distinguish legacy kernel entry
    jmp rax
