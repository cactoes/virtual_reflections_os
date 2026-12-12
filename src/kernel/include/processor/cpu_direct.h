//==========================================
/// @file       cpu_direct.h
/// @brief      abstracted cpu functions
//==========================================

#pragma once

#ifndef CPU_DIRECT_H
#define CPU_DIRECT_H

#define CPU_IRQ_TRIGGER_LEVEL   (1u << 0)
#define CPU_IRQ_POLARITY_LOW    (1u << 1)
#define CPU_IRQ_EDGE_HIGH       0u
#define CPU_IRQ_LEVEL_LOW       (CPU_IRQ_TRIGGER_LEVEL | CPU_IRQ_POLARITY_LOW)

#define CPU_ARCH_AMD64          1

#define MAX_CPUS                32
#define CPU_KERNEL_STACK_SIZE   0x4000 // 16kb, boot cpu has 2mb

#define MAX_INTERRUPT_LINES     64

#include "libtype.h"
#include "libdef.h"
#include "kbootinfo.h"

typedef void(*cpu_interrupt_handler_t)(void* ctx);

typedef struct __interrupt_handler {
    cpu_interrupt_handler_t handler;
    void* context;
} interrupt_handler_t;

typedef struct __cpu cpu_t;

struct __cpu {
    u64 kernel_rsp;
    u64 user_rsp;
    struct __cpu* self;
    u32 id;
    u32 online;
    u32 start;

    struct __vthread* current_thread;

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    u32 lapic_id;
    u32 ipi_ping_count;
#endif
};

u64 cpu_get_processor_extensions();
void cpu_enable_processor_extensions(u64 extensions);
void boot_cpu_init(kboot_info_t* kboot_info);
u64 cpu_bind_interrupt(u32 line, u32 flags, interrupt_handler_t handler);
bool cpu_unbind_interrupt(u32 line, u64 index);
const interrupt_handler_t* cpu_get_interrupt_handler(u32 line, u64 index);
const interrupt_handler_t* cpu_get_interrupt_handlers_on_line(u32 line);
cpu_t* get_current_cpu();
void cpu_enable_all_cores();
void cpu_kill_all_cores_except(u64 core);
void* cpu_select_page_table(void* new_page_table);

__noreturn
void cpu_hang();
void cpu_idle();

u64 get_cpu_count();

#endif // CPU_DIRECT_H