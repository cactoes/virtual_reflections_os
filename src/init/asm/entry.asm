global _entry
extern main

section .text
_entry:
    call main

    mov rax, 0
    syscall