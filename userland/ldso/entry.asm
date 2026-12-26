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

; SysV PLT0 pushes the object over the relocation index. Preserve the
; argument registers (including AL for variadic calls) across resolution.
global ld_trampoline:hidden
extern ld_bind
ld_trampoline:
    push rax
    push rdi
    push rsi
    push rdx
    push rcx
    push r8
    push r9
    sub rsp, 128
%assign i 0
%rep 8
    movdqu [rsp + i*16], xmm %+ i
%assign i i+1
%endrep
    mov rdi, [rsp + 184]
    mov rsi, [rsp + 192]
    call ld_bind
    mov r11, rax
%assign i 0
%rep 8
    movdqu xmm %+ i, [rsp + i*16]
%assign i i+1
%endrep
    add rsp, 128
    pop r9
    pop r8
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rax
    add rsp, 16
    jmp r11
