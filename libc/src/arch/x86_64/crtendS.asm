; End the DSO's unwind table for __register_frame without executable CRT code.
section .eh_frame progbits alloc noexec nowrite align=4
    dd 0

section .note.GNU-stack progbits noalloc noexec nowrite
