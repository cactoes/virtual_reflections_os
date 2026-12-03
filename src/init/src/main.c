#include "libtype.h"

int main() {
    return 120;
}

u32 __atomic_fetch32_impl(volatile u32* ptr) {
    (void)ptr;
    return 0;
}

void __atomic_store32_impl(volatile u32* ptr, u32 value) {
    (void)ptr;
    (void)value;
}

u32 __atomic_add32_impl(volatile u32* ptr, u32 value) {
    (void)ptr;
    (void)value;
    return 0;
}

u32 __atomic_xchg32_impl(volatile u32* ptr, u32 value) {
    (void)ptr;
    (void)value;
    return 0;
}

u64 __fprintf_impl(u64 fd, const char* string, u64 size) {
    (void)fd;
    (void)string;
    (void)size;
    return 0;
}

void* __malloc_impl(u64 size) {
    (void)size;
    return 0;
}

void __free_impl(void* ptr) {
    (void)ptr;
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

void* __memmove_impl(void* dst, const void* src, u64 size) {
    return 0;
}