#include "process.h"

// TODO @since 30/11/2026 -- 00:16
// proper process creation

// process_t user_process_test;
// user_process_test.id = 0;
// user_process_test.page_table = kalloc_aligned(VMEM_PAGE_SIZE_SMALL, VMEM_PAGE_SIZE_SMALL);
// memzero(user_process_test.page_table, VMEM_PAGE_SIZE_SMALL);
// void* new_page_table_phys = vmm_virtual_to_physical((void*)user_process_test.page_table);

// vmm_map_new_page_table(user_process_test.page_table, new_page_table_phys);

// u64 flags = spinlock_lock_irqsave(&user_process_test.lock);
// void* original_page_table = cpu_select_page_table((void*)new_page_table_phys);
// virtual_heap_create((void*)USER_SPACE_HEAP_BASE, (void*)USER_SPACE_HEAP_END, VMEM_PAGE_SIZE_LARGE, &user_process_test.user_heap, VMEM_USER_DATA | VMEM_EXEC);
// (void)cpu_select_page_table(original_page_table);
// spinlock_unlock_irqrestore(&user_process_test.lock, flags);

// vthread_t user_thread;
// vthread_create_user(&user_process_test, nullptr, &user_thread);

// vthread_enqueue(&user_thread);