//==========================================
/// @file       thread.h
/// @brief      
//==========================================

#pragma once

#ifndef THREAD_H
#define THREAD_H

#define VTHREAD_STACK_SIZE 0x1000

#define SCHEDULER_VECTOR 0x81

#include "libtype.h"
#include "libdef.h"
#include "process.h"

typedef u64 vthread_handle_t;

typedef enum __vthread_state {
    VTHREAD_UNKNOWN = 0,
    VTHREAD_READY,
    VTHREAD_RUNNING,
    VTHREAD_BLOCKED,
    VTHREAD_SLEEPING,
    VTHREAD_ZOMBIE
} vthread_state_t;

typedef enum __thread_context_type {
    VTHREAD_CONTEXT_KERNEL = 0,
    VTHREAD_CONTEXT_USER
} thread_context_type_t;

typedef struct __vthread vthread_t;

struct __vthread {
    vthread_handle_t handle;
    vthread_state_t state;
    
    process_t* process;

    void* stack_base;
    void* stack_top;
    void* context;
    void* entry;

    thread_context_type_t context_type;
    // if context == kernel these 2 will be valid
    void* kernel_stack_base;
    void* kernel_stack_top;

    struct __vthread* next;
};

typedef struct __vthread_queue {
    vthread_t* head;
    vthread_t* tail;
} vthread_queue_t;

bool vthread_scheduler_init();

bool vthread_enqueue(vthread_t* thread);

void* vthread_schedule(void* frame);
bool vthread_scheduler_init_local(vthread_t* initial_thread, vthread_t* idle_thread);
bool vthread_create_kernel(process_t* process, i64(*entry)(void*), vthread_t* vthread, void* ctx);
bool vthread_create_user(process_t* process, i64(*entry)(void), vthread_t* vthread);

__noreturn
void vthread_force_schedule();

#endif // THREAD_H