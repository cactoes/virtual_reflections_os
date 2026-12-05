#include "libtype.h"

static inline
u64 syscall0(u64 n) {
    __asm__ volatile(
        "syscall"
        : "+a"(n)
        :
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall1(u64 n, u64 a1) {
    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1)
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall2(u64 n, u64 a1, u64 a2) {
    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1), "S"(a2)
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall3(u64 n, u64 a1, u64 a2, u64 a3) {
    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1), "S"(a2), "d"(a3)
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall4(u64 n, u64 a1, u64 a2, u64 a3, u64 a4) {
    register u64 r10 __asm__("r10") = a4;

    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1), "S"(a2), "d"(a3), "r"(r10)
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall5(u64 n, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    register u64 r10 __asm__("r10") = a4;
    register u64 r8  __asm__("r8")  = a5;

    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
        : "rcx", "r11", "memory"
    );
    return n;
}

static inline
u64 syscall6(u64 n, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6) {
    register u64 r10 __asm__("r10") = a4;
    register u64 r8  __asm__("r8")  = a5;
    register u64 r9  __asm__("r9")  = a6;

    __asm__ volatile(
        "syscall"
        : "+a"(n)
        : "D"(a1), "S"(a2), "d"(a3),
          "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
    return n;
}

#include "libio.h"

int main() {
    const char message[] = "succesfully booted!\n -> no keyboard yet ...\n";
    syscall3(2, (u64)stdout, (u64)message, (u64)sizeof(message));
    return 0;
}

u32 __atomic_fetch32_impl(volatile u32*) {
    return 0;
}

u64 __atomic_fetch64_impl(volatile u64*) {
    return 0;
}

void __atomic_store64_impl(volatile u64*, u32) {
}

void __atomic_store32_impl(volatile u32*, u32) {
}

u32 __atomic_add32_impl(volatile u32*, u32) {
    return 0;
}

u32 __atomic_xchg32_impl(volatile u32*, u32) {
    return 0;
}

u64 __fprintf_impl(u64, const char*, u64) {
    return 0;
}

void* __malloc_impl(u64) {
    return 0;
}

void __free_impl(void*) {
}

void* __memzero_impl(void*, u64) {
    return 0;
}

void* __memset_impl(void*, u8, u64) {
    return 0;
}

void* __memcpy_impl(void*, const void*, u64) {
    return 0;
}

bool __memeq_impl(const void*, const void*, u64) {
    return false;
}

void* __memmove_impl(void*, const void*, u64) {
    return 0;
}