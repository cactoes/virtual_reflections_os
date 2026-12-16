#include "thread.h"
#include "memory/vmm.h"
#include "libmem.h"
#include "processor/cpu_direct.h"
#include "sync/spinlock.h"
#include "memory/generic.h"

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
#include "processor/amd64_interrupt.h"
#include "processor/amd64_linker.h"
#include "processor/amd64_cpu.h"
#include "processor/amd64_gdt.h"
#endif

static vthread_queue_t ready_queue;
static spinlock_t scheduler_lock;
static bool scheduler_initialized;

static vthread_t* current_vthread[MAX_CPUS];
static vthread_t* idle_vthread[MAX_CPUS];
static bool scheduler_cpu_initialized[MAX_CPUS];

// this functions gets mapped into user space
// so DONT use any external mappings
__noreturn
static
__section_userstub
void vthread_user_entry(i64(*entry)(void)) {
    // call syscall THREAD EXIT instead later

    i64 result = 0;
    if (entry)
        result = entry();

    (void)result;

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    // call syscall thread exit
    __asm__ volatile (
        "mov $1, %%eax\n\t"
        "syscall"
        :
        :
        : "rax", "rcx", "r11", "memory", "cc"
    );

    while (true)
        __asm__ volatile ("pause" ::: "memory");
#else
    while (true)
        ;
#endif
}

__noreturn
static
void vthread_exit_current(vthread_t* thread) {
    const u64 flags = spinlock_lock_irqsave(&scheduler_lock);
    thread->state = VTHREAD_ZOMBIE;
    spinlock_unlock_irqrestore(&scheduler_lock, flags);

    for (;;)
        cpu_idle();
}

static
void vthread_kernel_entry(void* __function_ptr, void* ctx) {
    cpu_t* cpu = get_current_cpu();
    vthread_t* thread = current_vthread[cpu->id];
    ((i64(*)(void*))thread->entry)(ctx);
    vthread_exit_current(thread);
}

static
void vthread_queue_push(vthread_queue_t* queue, vthread_t* thread) {
    thread->next = nullptr;

    if (queue->tail)
        queue->tail->next = thread;
    else
        queue->head = thread;

    queue->tail = thread;
}

static
vthread_t* vthread_queue_pop(vthread_queue_t* queue) {
    vthread_t* thread = queue->head;
    if (!thread)
        return nullptr;

    queue->head = thread->next;
    if (!queue->head)
        queue->tail = nullptr;

    thread->next = nullptr;
    return thread;
}

static
bool is_idle_thread_locked(const vthread_t* thread) {
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (scheduler_cpu_initialized[i] && idle_vthread[i] == thread)
            return true;
    }

    return false;
}

bool vthread_scheduler_init() {
    ready_queue.head = nullptr;
    ready_queue.tail = nullptr;
    scheduler_lock.value = 0;

    for (u32 i = 0; i < MAX_CPUS; i++) {
        current_vthread[i] = nullptr;
        idle_vthread[i] = nullptr;
        scheduler_cpu_initialized[i] = false;
    }

    scheduler_initialized = true;
    return true;
}

bool vthread_enqueue(vthread_t* thread) {
    if (!scheduler_initialized)
        return false;

    const u64 flags = spinlock_lock_irqsave(&scheduler_lock);
    bool queued = false;

    if (!is_idle_thread_locked(thread) &&
        thread->state != VTHREAD_READY &&
        thread->state != VTHREAD_RUNNING &&
        thread->state != VTHREAD_ZOMBIE) {
        thread->state = VTHREAD_READY;
        vthread_queue_push(&ready_queue, thread);
        queued = true;
    }

    spinlock_unlock_irqrestore(&scheduler_lock, flags);
    return queued;
}

bool vthread_scheduler_init_local(vthread_t* initial_thread, vthread_t* idle_thread) {
    cpu_t* cpu = get_current_cpu();
 
    if (!scheduler_initialized)
        return false;

    const u32 cpu_index = cpu->id;
    const u64 flags = spinlock_lock_irqsave(&scheduler_lock);

    if (scheduler_cpu_initialized[cpu_index]) {
        spinlock_unlock_irqrestore(&scheduler_lock, flags);
        return false;
    }

    initial_thread->context = nullptr;
    initial_thread->next = nullptr;
    initial_thread->state = VTHREAD_RUNNING;

    idle_thread->next = nullptr;
    idle_thread->state = VTHREAD_READY;

    current_vthread[cpu_index] = initial_thread;
    idle_vthread[cpu_index] = idle_thread;
    scheduler_cpu_initialized[cpu_index] = true;

    spinlock_unlock_irqrestore(&scheduler_lock, flags);
    return true;
}

void* vthread_schedule(void* frame) {
    if (!scheduler_initialized)
        return frame;

    cpu_t* cpu = get_current_cpu();
    const u32 cpu_index = cpu->id;
    if (!scheduler_cpu_initialized[cpu_index])
        return frame;

    const u64 flags = spinlock_lock_irqsave(&scheduler_lock);

    vthread_t* current = current_vthread[cpu_index];
    vthread_t* idle = idle_vthread[cpu_index];
    if (!current || !idle) {
        spinlock_unlock_irqrestore(&scheduler_lock, flags);
        return frame;
    }

    current->context = frame;

    if (current == idle) {
        if (current->state == VTHREAD_RUNNING)
            current->state = VTHREAD_READY;
    } else if (current->state == VTHREAD_RUNNING) {
        current->state = VTHREAD_READY;
        vthread_queue_push(&ready_queue, current);
    }

    vthread_t* next = vthread_queue_pop(&ready_queue);
    if (!next)
        next = idle;

    next->state = VTHREAD_RUNNING;
    current_vthread[cpu_index] = next;

    void* next_context = next->context;

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 page_table_target = next->process ? (u64)vmm_virtual_to_physical(next->process->page_table) : amd64_read_cr3();
    const u64 kstack_top = (u64)next->kernel_stack_top;

    cpu->kernel_rsp = kstack_top;
    amd64_get_tss_for_cpu(cpu->id)->rsp[0] = kstack_top;

    amd64_write_cr3(page_table_target);
#else
#endif

    // TODO @since 29/11/2026 -- 23:00
    // tls

    cpu->current_thread = next;

    spinlock_unlock_irqrestore(&scheduler_lock, flags);
    return next_context;
}

bool vthread_create_kernel(process_t* process, i64(*entry)(void*), vthread_t* vthread, void* ctx) {
    void* stack_base = kalloc_aligned(VTHREAD_STACK_SIZE, 16);
    if (!stack_base)
        return false;

    memzero(stack_base, VTHREAD_STACK_SIZE);

    u64* top = (u64*)((u64)stack_base + VTHREAD_STACK_SIZE);

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    u64* sp = amd64_insert_kernel_trap_frame(top, vthread_kernel_entry, ctx);
#else
    u64* sp = top;
#endif

    memzero(vthread, sizeof(vthread_t));
    vthread->handle = (vthread_handle_t)vthread;
    vthread->state = VTHREAD_UNKNOWN;
    vthread->process = process;
    vthread->entry = entry;
    vthread->context = sp;
    vthread->stack_base = stack_base;
    vthread->stack_top = (void*)top;
    vthread->context_type = VTHREAD_CONTEXT_KERNEL;

    return true;
}

bool vthread_create_user(process_t* process, i64(*entry)(void), vthread_t* vthread) {
    void* kernel_stack_base = kalloc_aligned(VTHREAD_STACK_SIZE, 16);
    if (!kernel_stack_base)
        return false;

    memzero(kernel_stack_base, VTHREAD_STACK_SIZE);

    u64 flags = spinlock_lock_irqsave(&process->lock);
    void* page_table_phys = vmm_virtual_to_physical((void*)process->page_table);

    void* original_page_table = cpu_select_page_table(page_table_phys);
    void* user_stack_base = virtual_alloc_aligned(&process->user_heap, VTHREAD_STACK_SIZE, 16);
    if (!user_stack_base) {
        (void)cpu_select_page_table(original_page_table);
        spinlock_unlock_irqrestore(&process->lock, flags);
        kfree(kernel_stack_base);
        return false;
    }
    memzero(user_stack_base, VTHREAD_STACK_SIZE);

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    if (!vmm_map_4kb((void*)USER_SPACE_STUBS_START, (void*)LNK_USERSTUB_START_PHYS, VMEM_USER_CODE)) {
        (void)virtual_free(&process->user_heap, user_stack_base);
        (void)cpu_select_page_table(original_page_table);
        spinlock_unlock_irqrestore(&process->lock, flags);
        kfree(kernel_stack_base);
        return false;
    }
#else
#endif

    u64* kernel_stack_top = (u64*)((u64)kernel_stack_base + VTHREAD_STACK_SIZE);
    u64* user_stack_top = (u64*)((u64)user_stack_base + VTHREAD_STACK_SIZE);

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 stub_offset = (u64)KERNEL_VIRT_TO_PHYS(vthread_user_entry) - (u64)LNK_USERSTUB_START_PHYS;
    u64* sp = amd64_insert_user_trap_frame(kernel_stack_top, user_stack_top, (void*)((u64)USER_SPACE_STUBS_START + stub_offset), (void*)entry);
#else
    u64* sp = user_stack_top;
#endif

    (void)cpu_select_page_table(original_page_table);
    spinlock_unlock_irqrestore(&process->lock, flags);

    memzero(vthread, sizeof(vthread_t));
    vthread->handle = (vthread_handle_t)vthread;
    vthread->state = VTHREAD_UNKNOWN;
    vthread->process = process;
    vthread->entry = (void*)entry;
    vthread->context = sp;
    vthread->stack_base = (void*)user_stack_top;
    vthread->stack_top = (void*)user_stack_top;
    vthread->context_type = VTHREAD_CONTEXT_USER;
    vthread->kernel_stack_base = (void*)kernel_stack_base;
    vthread->kernel_stack_top = (void*)kernel_stack_top;

    return true;
}

__noreturn
void vthread_force_schedule() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    __asm__ volatile ("int %0" :: "i"(SCHEDULER_VECTOR) : "memory");
#else
#endif
    while (true)
        ;
}