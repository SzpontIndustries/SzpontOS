[bits 64]
default rel

global arch_switch_context
global arch_enter_user_mode
global arch_thread_trampoline
extern thread_exit
extern wait_queue_wake_all

section .text

; arch_switch_context(old_rsp_ptr, new_rsp, old_fpu, new_fpu, running_cpu_ptr, retired)
; RDI: old_rsp_ptr
; RSI: new_rsp
; RDX: old_fpu (512 bytes aligned 16)
; RCX: new_fpu (512 bytes aligned 16)
arch_switch_context:
    ; Save callee-saved registers of old thread
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    pushfq

    ; Save FPU/SSE state if old_fpu is provided
    test rdx, rdx
    jz .no_save_fpu
    fxsave64 [rdx]
.no_save_fpu:

    ; Save current RSP into *old_rsp_ptr
    mov [rdi], rsp

    ; Leave the old stack before publishing that it is safe to reclaim.
    mov rsp, rsi
    test r8, r8
    jz .no_clear_flag
    mov dword [r8], -1
.no_clear_flag:

    ; R9 is the retirement queue only on a zombie's final switch. The new
    ; context has not been restored yet; preserve RCX and align for C.
    test r9, r9
    jz .no_retire
    mov rbx, rsp
    mov r12, rcx
    mov rdi, r9
    and rsp, -16
    call wait_queue_wake_all
    mov rcx, r12
    mov rsp, rbx
.no_retire:

    ; Restore FPU/SSE state if new_fpu is provided
    test rcx, rcx
    jz .no_restore_fpu
    fxrstor64 [rcx]
.no_restore_fpu:

    ; Restore callee-saved registers of new thread
    popfq
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx

    ret

; void arch_thread_trampoline(void (*entry_point)(void))
; RDI: entry_point (on initial thread stack)
arch_thread_trampoline:
    pop rdi          ; Pop function pointer
    call rdi         ; Call thread function

    ; If thread function returns, exit cleanly
    mov rdi, 0
    call thread_exit
.hang:
    hlt
    jmp .hang

; void arch_enter_user_mode(uintptr_t rip, uintptr_t rsp)
; RDI: User RIP
; RSI: User RSP
arch_enter_user_mode:
    cli

    ; Save user RIP and RSP across smp_prepare_user_mode call
    push rdi
    push rsi

    extern smp_prepare_user_mode
    call smp_prepare_user_mode

    pop rsi
    pop rdi

    ; Setup Segment Selectors for Ring 3
    ; 0x18 = User Data Selector (DPL = 3) -> 0x18 | 3 = 0x1B
    ; 0x20 = User Code Selector (DPL = 3) -> 0x20 | 3 = 0x23
    mov ax, 0x1B
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    ; Push iretq frame
    push qword 0x1B       ; SS (User Data)
    push rsi              ; RSP (User Stack)
    push qword 0x3202     ; RFLAGS (Interrupts enabled, IOPL=3, bit 1 always 1)
    push qword 0x23       ; CS (User Code)
    push rdi              ; RIP (User Entry Point)

    ; Clear general purpose registers
    xor rax, rax
    xor rbx, rbx
    xor rcx, rcx
    xor rdx, rdx
    xor rbp, rbp
    xor r8,  r8
    xor r9,  r9
    xor r10, r10
    xor r11, r11
    xor r12, r12
    xor r13, r13
    xor r14, r14
    xor r15, r15

    iretq
