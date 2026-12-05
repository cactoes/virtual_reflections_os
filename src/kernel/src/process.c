#include "process.h"
#include "filesystem/vfs.h"
#include "io/debug.h"
#include "memory/generic.h"
#include "libmem.h"
#include "sync/spinlock.h"
#include "processor/cpu_direct.h"
#include "memory/pmm.h"
#include "memory/vmm.h"
#include "thread.h"

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
#include "processor/amd64_vmm.h"
#include "processor/amd64_tlb.h"
#include "processor/amd64_linker.h"
#include "processor/amd64_cpu.h"
#endif

static const u8 elf_expected_identity[] = {
    ELF_MAGIC_0, ELF_MAGIC_1, ELF_MAGIC_2, ELF_MAGIC_3,
    ELF_CLASS_64, ELF_DATA_ENCODING_LSB, ELF_VERSION_1
};

static
bool elf_check_file(const u8* data, u64 size, u16 bin_type) {
    if (size < sizeof(elf_header_t))
        return false;

    const elf_header_t* header = (const elf_header_t*)data;

    if (!memeq(header->identity, elf_expected_identity, sizeof(elf_expected_identity)))
        return false;

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    if (header->machine != ELF_MACHINE_X86_64)
        return false;
#else
    return false;
#endif

    if (header->type != bin_type)
        return false;

    if (header->program_header_entry_size != sizeof(elf_program_header_t))
        return false;

    if (header->program_header_count == 0xffffu)
        return false;

    const u64 table_size = (u64)header->program_header_count * header->program_header_entry_size;
    if (header->program_header_offset > size || table_size > size - header->program_header_offset)
        return false;

    return true;
}

static
void* create_process_page_table(process_t* process) {
    process->page_table = kalloc_aligned(VMEM_PAGE_SIZE_SMALL, VMEM_PAGE_SIZE_SMALL);
    if (!process->page_table)
        return nullptr;

    memzero(process->page_table, VMEM_PAGE_SIZE_SMALL);
    void* paddr = vmm_virtual_to_physical(process->page_table);
    if (!paddr) {
        kfree(process->page_table);
        process->page_table = nullptr;
        return nullptr;
    }

    vmm_map_new_page_table(process->page_table, paddr);

    return paddr;
}

static
void release_new_user_table(volatile u64* table, u32 level, u64 pml4_index, u64 pdpt_index, u64 virtual_base) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 page_size = 1ull << (12 + 9 * (level - 1));

    for (u64 i = 0; i < 512; i++) {
        const u64 entry = table[i];
        if (!(entry & AMD64_PTE_PRESENT))
            continue;

        const u64 vaddr = virtual_base + i * page_size;

        if (level == 1 || (entry & AMD64_PTE_HUGE)) {
            const u64 mask = level == 3 ? AMD64_PTE_ADDR_MASK_1G : level == 2 ? AMD64_PTE_ADDR_MASK_2M : AMD64_PTE_ADDR_MASK_4K;
            const u64 paddr = entry & mask;

            table[i] = 0;
            (void)amd64_tlb_flush_all();

            const bool borrowed_stub = level == 1 && vaddr == USER_SPACE_STUBS_START && paddr == (u64)LNK_USERSTUB_START_PHYS;
            if (!borrowed_stub)
                pmm_free_pages((void*)paddr, page_size / VMEM_PAGE_SIZE_SMALL);
        } else {
            volatile u64* child = level == 3 ? AMD64_GET_PDT_VIRT(pml4_index, i) : AMD64_GET_PT_VIRT(pml4_index, pdpt_index, i);
            release_new_user_table(child, level - 1, pml4_index, level == 3 ? i : pdpt_index, vaddr);

            table[i] = 0;
            (void)amd64_tlb_flush_all();
            pmm_free_pages((void*)(entry & AMD64_PTE_ADDR_MASK_4K), 1);
        }
    }
#else
#endif
}

static
void destroy_new_process_address_space(process_t* process, void* page_table_phys) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 flags = spinlock_lock_irqsave(&process->lock);
    void* original_page_table = cpu_select_page_table(page_table_phys);
    volatile u64* pml4 = AMD64_GET_PML4_VIRT();

    for (u64 i = 0; i < 256; i++) {
        const u64 entry = pml4[i];
        if (!(entry & AMD64_PTE_PRESENT))
            continue;

        release_new_user_table(AMD64_GET_PDPT_VIRT(i), 3, i, 0, i << 39);
        pml4[i] = 0;
        (void)amd64_tlb_flush_all();
        pmm_free_pages((void*)(entry & AMD64_PTE_ADDR_MASK_4K), 1);
    }

    (void)cpu_select_page_table(original_page_table);

    kfree(process->page_table);
    process->page_table = nullptr;
    memzero(&process->user_heap, sizeof(process->user_heap));

    spinlock_unlock_irqrestore(&process->lock, flags);
#else
#endif
}

static
bool create_process_heap(process_t* process, void* page_table_phys) {
    const u64 flags = spinlock_lock_irqsave(&process->lock);
    void* original_page_table = cpu_select_page_table(page_table_phys);

    const bool result = virtual_heap_create((void*)USER_SPACE_HEAP_BASE, (void*)USER_SPACE_HEAP_END, VMEM_PAGE_SIZE_LARGE, &process->user_heap, VMEM_USER_DATA | VMEM_EXEC);

    (void)cpu_select_page_table(original_page_table);
    spinlock_unlock_irqrestore(&process->lock, flags);

    return result;
}

static
u64 segment_vmem_flags(u32 elf_flags) {
    // return (elf_flags & ELF_PROGRAM_FLAG_EXECUTE) ? VMEM_USER_CODE : VMEM_USER_DATA;

    (void)elf_flags;
    return VMEM_USER_CODE | VMEM_WRITE;
}

static
void unmap_pages(u64 start, u64 end) {
    for (u64 page = start; page < end; page += VMEM_PAGE_SIZE_SMALL) {
        u64 paddr = 0;
        if (vmm_unmap_4kb((void*)page, &paddr))
            pmm_free_pages((void*)paddr, 1);
    }
}

static
bool map_one_page(u64 page, const u8* file_data, const elf_program_header_t* ph, u64 flags_vmem) {
    const u64 vstart = ph->virtual_address;
    const u64 file_end = vstart + ph->file_size;

    void* paddr = pmm_alloc_pages(1);
    if (!paddr)
        return false;

    if (!vmm_map_4kb((void*)page, paddr, flags_vmem)) {
        pmm_free_pages(paddr, 1);
        return false;
    }

    u8* dst = (u8*)page;
    memzero(dst, VMEM_PAGE_SIZE_SMALL);

    const u64 page_end = page + VMEM_PAGE_SIZE_SMALL;
    const u64 copy_start = page > vstart ? page : vstart;
    const u64 copy_end = page_end < file_end ? page_end : file_end;

    if (copy_start < copy_end)
        memcpy(dst + (copy_start - page), file_data + ph->file_offset + (copy_start - vstart), copy_end - copy_start);

    return true;
}

static
bool load_segment(process_t* process, void* page_table_phys, const u8* file_data, u64 file_size, const elf_program_header_t* ph) {
    if (ph->file_size > ph->memory_size)
        return false;

    if (ph->file_offset > file_size || ph->file_size > file_size - ph->file_offset)
        return false;

    if (ph->memory_size == 0)
        return true;

    const u64 vstart = ph->virtual_address;
    const u64 vend = vstart + ph->memory_size;

    if (vstart < VMEM_PAGE_SIZE_SMALL || vend < vstart || vend - 1 > USER_SPACE_END)
        return false;

    const u64 map_start = align_down(vstart, VMEM_PAGE_SIZE_SMALL);
    const u64 map_end = align_up(vend, VMEM_PAGE_SIZE_SMALL);

    if (map_start < USER_SPACE_HEAP_END && map_end > USER_SPACE_HEAP_BASE)
        return false;

    if (map_start < USER_SPACE_STUBS_END && map_end > USER_SPACE_STUBS_START)
        return false;

    const u64 flags_vmem = segment_vmem_flags(ph->flags);
    bool ok = true;
    u64 page = map_start;

    const u64 flags = spinlock_lock_irqsave(&process->lock);
    void* original_page_table = cpu_select_page_table(page_table_phys);

    for (; page < map_end; page += VMEM_PAGE_SIZE_SMALL) {
        if (!map_one_page(page, file_data, ph, flags_vmem)) {
            ok = false;
            break;
        }
    }

    if (!ok)
        unmap_pages(map_start, page);

    (void)cpu_select_page_table(original_page_table);
    spinlock_unlock_irqrestore(&process->lock, flags);

    return ok;
}

static
bool load_program_sections(const char* path, process_t* process, void* page_table_phys, const u8* file_data, u64 file_size) {
    const elf_header_t* header = (const elf_header_t*)file_data;
    bool entry_valid = false;

    for (u64 i = 0; i < header->program_header_count; i++) {
        elf_program_header_t ph;
        memcpy(&ph, file_data + header->program_header_offset + i * header->program_header_entry_size, sizeof(ph));

        if (ph.type == ELF_PROGRAM_TYPE_INTERP || ph.type == ELF_PROGRAM_TYPE_DYNAMIC || ph.type == ELF_PROGRAM_TYPE_TLS)
            return false;

        if (ph.type != ELF_PROGRAM_TYPE_LOAD)
            continue;

        kdbg_printf("[(%s)] LOAD: 0x%llx, file %llu B, mem %llu B\n", path, (unsigned long long)ph.virtual_address, (unsigned long long)ph.file_size, (unsigned long long)ph.memory_size);

        if (!load_segment(process, page_table_phys, file_data, file_size, &ph)) {
            kdbg_printf("[(%s)] failed to load segment\n", path);
            return false;
        }

        if ((ph.flags & ELF_PROGRAM_FLAG_EXECUTE) && header->entry_point >= ph.virtual_address && header->entry_point - ph.virtual_address < ph.memory_size)
            entry_valid = true;
    }

    return entry_valid;
}

static
u64 get_new_pid() {
    static u64 pid_counter = 0;
    return pid_counter++;
}

bool process_spawn(const char* path, process_t* process) {
    vfs_fd_t pfile;
    if (!vfs_open(path, VFS_OP_READ, &pfile))
        return false;

    const u64 file_size = vfs_get_size(pfile);
    if (file_size == 0) {
        vfs_close(pfile);
        return false;
    }

    u8* file_data = kalloc(file_size);
    if (!file_data) {
        vfs_close(pfile);
        return false;
    }

    if (vfs_read(pfile, file_data, file_size) != file_size) {
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    if (!elf_check_file(file_data, file_size, ELF_TYPE_EXECUTABLE)) {
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    void* page_table_phys = create_process_page_table(process);
    if (!page_table_phys) {
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    if (!create_process_heap(process, page_table_phys)) {
        destroy_new_process_address_space(process, page_table_phys);
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    if (!load_program_sections(path, process, page_table_phys, file_data, file_size)) {
        destroy_new_process_address_space(process, page_table_phys);
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    const elf_header_t* header = (const elf_header_t*)file_data;
    vthread_t* thread = kalloc(sizeof(vthread_t));
    if (!thread) {
        destroy_new_process_address_space(process, page_table_phys);
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    if (!vthread_create_user(process, (i64(*)(void))header->entry_point, thread)) {
        kfree(thread);
        destroy_new_process_address_space(process, page_table_phys);
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    if (!vthread_enqueue(thread)) {
        kfree(thread->kernel_stack_base);
        kfree(thread);
        destroy_new_process_address_space(process, page_table_phys);
        kfree(file_data);
        vfs_close(pfile);
        return false;
    }

    kfree(file_data);
    vfs_close(pfile);

    process->id = get_new_pid();
    process->main_thread = thread;
    (void)hashmap_init(&process->file_handles, 4, sizeof(void*));

    return true;
}

static
void release_user_table(volatile u64* table, u32 level, u64 pml4_index, u64 pdpt_index, u64 virtual_base) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 page_size = 1ull << (12 + 9 * (level - 1));

    for (u64 i = 0; i < 512; i++) {
        const u64 entry = table[i];
        if (!(entry & AMD64_PTE_PRESENT))
            continue;

        const u64 vaddr = virtual_base + i * page_size;

        if (level == 1 || (entry & AMD64_PTE_HUGE)) {
            const u64 mask = level == 3 ? AMD64_PTE_ADDR_MASK_1G : level == 2 ? AMD64_PTE_ADDR_MASK_2M : AMD64_PTE_ADDR_MASK_4K;
            const u64 paddr = entry & mask;

            table[i] = 0;
            (void)amd64_tlb_flush_all();

            const bool borrowed_stub = level == 1 && vaddr == USER_SPACE_STUBS_START && paddr == (u64)LNK_USERSTUB_START_PHYS;
            if (!borrowed_stub)
                pmm_free_pages((void*)paddr, page_size / VMEM_PAGE_SIZE_SMALL);
        } else {
            volatile u64* child = level == 3 ? AMD64_GET_PDT_VIRT(pml4_index, i) : AMD64_GET_PT_VIRT(pml4_index, pdpt_index, i);
            release_user_table(child, level - 1, pml4_index, level == 3 ? i : pdpt_index, vaddr);

            table[i] = 0;
            (void)amd64_tlb_flush_all();
            pmm_free_pages((void*)(entry & AMD64_PTE_ADDR_MASK_4K), 1);
        }
    }
#else
#endif
}

bool process_cleanup(process_t* process) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u64 flags = spinlock_lock_irqsave(&process->lock);

    if (process->page_table) {
        void* page_table_phys = vmm_virtual_to_physical(process->page_table);
        if (!page_table_phys) {
            spinlock_unlock_irqrestore(&process->lock, flags);
            return false;
        }

        if ((amd64_read_cr3() & AMD64_PTE_ADDR_MASK_4K) == (u64)page_table_phys) {
            spinlock_unlock_irqrestore(&process->lock, flags);
            return false;
        }

        void* original_page_table = cpu_select_page_table(page_table_phys);
        volatile u64* pml4 = AMD64_GET_PML4_VIRT();

        for (u64 i = 0; i < 256; i++) {
            const u64 entry = pml4[i];
            if (!(entry & AMD64_PTE_PRESENT))
                continue;

            release_user_table(AMD64_GET_PDPT_VIRT(i), 3, i, 0, i << 39);
            pml4[i] = 0;
            (void)amd64_tlb_flush_all();
            pmm_free_pages((void*)(entry & AMD64_PTE_ADDR_MASK_4K), 1);
        }

        (void)cpu_select_page_table(original_page_table);

        kfree(process->page_table);
        process->page_table = nullptr;
    }

    memzero(&process->user_heap, sizeof(process->user_heap));

    for (u64 i = 0; i < process->file_handles.capacity; i++) {
        hashmap_entry_t* entry = &process->file_handles.entries[i];
        if (entry->state != HASHMAP_SLOT_OCCUPIED)
            continue;

        vfs_close_ex(&process->file_handles, entry->key);
    }

    hashmap_free(&process->file_handles);
    spinlock_unlock_irqrestore(&process->lock, flags);

    return true;

#else
#endif
    return false;
}