#include "processor/cpu_direct.h"
#include "io/debug.h"
#include "memory/generic.h"
#include "libmem.h"
#include "libatomic.h"

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
#include "processor/amd64_cpu.h"
#include "processor/amd64_interrupt.h"
#include "processor/amd64_gdt.h"
#include "processor/amd64_apic.h"
#include "processor/amd64_syscall.h"
#include "processor/amd64_linker.h"
#include "processor/amd64_rsdt.h"
#include "processor/amd64_msr.h"
#include "processor/amd64_port.h"
#include "processor/amd64_ap.h"
#include "processor/amd64_tlb.h"
#else
#error "undefined cpu architecture";
#endif

static interrupt_handler_t handlers[MAX_INTERRUPT_LINES][4];
cpu_t cpus[MAX_CPUS];
u64 cpu_count;

u64 cpu_get_processor_extensions() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    return amd64_get_processor_extensions();
#else
    return 0;
#endif
}

void cpu_enable_processor_extensions(u64 extensions) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    amd64_enable_processor_extensions(extensions);
#else
#endif
}

void boot_cpu_init(kboot_info_t* kboot_info) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    amd64_disable_interrupts();
    amd64_cpu_gdt_init(0, KERNEL_PHYS_TO_VIRT(KERNEL_STACK_TOP));
    amd64_cpu_idt_init();

    // on x86-64 extra value 0 is the rsdt table point (paddr)
    madt_info_t madt_info;
    (void)amd64_acpi_init(kboot_info->extra_values[0], &madt_info);

    cpu_count = madt_info.cpu_count < MAX_CPUS ? madt_info.cpu_count : MAX_CPUS;

    amd64_apic_init(&madt_info, cpus, cpu_count);

    cpu_t* base_cpu = &cpus[0];
    base_cpu->id = 0;
    base_cpu->lapic_id = amd64_lapic_id();
    base_cpu->kernel_rsp = KERNEL_PHYS_TO_VIRT(KERNEL_STACK_TOP);
    base_cpu->self = base_cpu;
    base_cpu->online = 1;

    amd64_init_syscall(base_cpu);

    amd64_tlb_init();

    amd64_lapic_timer_init(1000); // 1000hz = 1ms

    amd64_enable_interrupts();

    if (cpu_count > 1)
        amd64_ap_startup(kboot_info, cpu_count);
#else
#endif
}

u64 cpu_bind_interrupt(u32 line, u32 flags, interrupt_handler_t handler) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    if (line >= AMD64_IRQ_LINE_LIMIT || line > MAX_INTERRUPT_LINES)
        return (u32)-1;

    interrupt_handler_t* stored_handlers = handlers[line];

    for (u64 i = 0; i < 4; i++) {
        interrupt_handler_t* stored_handler = &stored_handlers[i];
        if (stored_handler->handler != nullptr)
            continue;

        *stored_handler = handler;

        u32 hw_flags = 0;
        if (flags & CPU_IRQ_TRIGGER_LEVEL)
            hw_flags |= AMD64_IRQ_TRIGGER_LEVEL;

        if (flags & CPU_IRQ_POLARITY_LOW)
            hw_flags |= AMD64_IRQ_POLARITY_LOW;

        if (!amd64_ioapic_route(line, AMD64_IRQ_VECTOR_BASE + line, hw_flags))
            return (u64)-1;

        return i;
    }

    return (u64)-1;

#else
    return false;
#endif
}

bool cpu_unbind_interrupt(u32 line, u64 index) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    if (line >= AMD64_IRQ_LINE_LIMIT || line > MAX_INTERRUPT_LINES)
        return false;

    interrupt_handler_t* stored_handlers = handlers[line];

    stored_handlers[index].handler = nullptr;
    stored_handlers[index].context = nullptr;

    bool unmask = true;
    for (u64 i = 0; i < 4; i++) {
        interrupt_handler_t stored_handler = stored_handlers[i];
        if (stored_handler.handler != nullptr) {
            unmask = false;
            break;
        }
    }

    if (unmask)
        return amd64_ioapic_mask(line, true);

    return true;
#else
    return false;
#endif
}

const interrupt_handler_t* cpu_get_interrupt_handler(u32 line, u64 index) {
    if (line >= AMD64_IRQ_LINE_LIMIT || line > MAX_INTERRUPT_LINES)
        return nullptr;

    if (handlers[line][index].handler == nullptr)
        return nullptr;

    return &handlers[line][index];
}

const interrupt_handler_t* cpu_get_interrupt_handlers_on_line(u32 line) {
    if (line >= AMD64_IRQ_LINE_LIMIT || line > MAX_INTERRUPT_LINES)
        return nullptr;

    return handlers[line];
}

cpu_t* get_current_cpu() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    cpu_t* cpu;
    __asm__ volatile ("mov %%gs:16, %0" : "=r"(cpu));
    return cpu;
#else
    return nullptr;
#endif
}

void cpu_enable_all_cores() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    for (u64 i = 1; i < cpu_count; i++)
        amd64_ap_send_ipi(i, AMD64_IPI_START_VECTOR);
#else
#endif
}

void cpu_kill_all_cores_except(u64 core) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    for (u64 i = 0; i < cpu_count; i++) {
        if (i == core)
            continue;

        amd64_ap_send_ipi(i, AMD64_IPI_KILL_VECTOR);
    }
#else
#endif
}

void* cpu_select_page_table(void* new_page_table) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    u64 old_page_table = amd64_read_cr3();
    amd64_write_cr3((u64)new_page_table);
    return (void*)old_page_table;
#else
    return nullptr;
#endif
}

__noreturn
void cpu_hang() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    amd64_disable_interrupts();
    while (true)
        amd64_halt();
#else
#endif
    while (true)
        ;
}

void cpu_idle() {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    amd64_halt();
#else
#endif
}

u64 get_cpu_count() {
    return cpu_count;
}