global _entry
extern main

section .text
_entry:
    call main

    mov rdi, rax
    mov rax, 1
    syscall