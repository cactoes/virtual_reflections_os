#include "syscall.h"
#include "thread.h"
#include "processor/cpu_direct.h"

u64 syscall_terminate_thread() {
    cpu_t* cpu = get_current_cpu();
    cpu->current_thread->state = VTHREAD_ZOMBIE;
    return SYSCALL_OK;
}

u64 syscall_dispatch(u64 n, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    switch (n) {
        case SYSCALL_TERMINATE_THREAD: return syscall_terminate_thread();
        default:
            break;
    }

    return -1ull;
}