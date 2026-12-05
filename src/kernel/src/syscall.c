#include "syscall.h"
#include "thread.h"
#include "processor/cpu_direct.h"
#include "filesystem/vfs.h"

__noreturn
static
u64 syscall_terminate_thread() {
    cpu_t* cpu = get_current_cpu();
    cpu->current_thread->state = VTHREAD_ZOMBIE;

    vthread_force_schedule();
}

static
u64 syscall_write(u64 fd, const char* buffer, u64 size) {
    return vfs_write(fd, buffer, size);
}

u64 syscall_dispatch(u64 n, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    switch (n) {
        case SYSCALL_TERMINATE_THREAD: return syscall_terminate_thread();
        case SYSCALL_WRITE: return syscall_write((u64)a1, (const char*)a2, (u64)a3);
        default:
            break;
    }

    return -1ull;
}