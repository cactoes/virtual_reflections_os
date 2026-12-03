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

    const u64 table_size = (u64)header->program_header_count * header->program_header_entry_size;
    if (header->program_header_offset > size || table_size > size - header->program_header_offset)
        return false;

    return true;
}

static
void* create_process_page_table(process_t* process) {
    process->page_table = kalloc_aligned(VMEM_PAGE_SIZE_SMALL, VMEM_PAGE_SIZE_SMALL);
    if (!process->page_table)
        return false;

    memzero(process->page_table, VMEM_PAGE_SIZE_SMALL);
    void* paddr = vmm_virtual_to_physical(process->page_table);

    vmm_map_new_page_table(process->page_table, paddr);

    return paddr;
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
        void* paddr = vmm_virtual_to_physical((void*)page);
        vmm_unmap_4kb((void*)page, nullptr);
        pmm_free_pages(paddr, 1);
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

    const u64 vstart = ph->virtual_address;
    const u64 vend = vstart + ph->memory_size;
    if (vend < vstart || vend > USER_SPACE_END)
        return false;

    const u64 map_start = align_down(vstart, VMEM_PAGE_SIZE_SMALL);
    const u64 map_end = align_up(vend, VMEM_PAGE_SIZE_SMALL);
    const u64 flags_vmem = segment_vmem_flags(ph->flags);

    bool ok = true;
    u64 page = map_start;

    const u64 irq_flags = spinlock_lock_irqsave(&process->lock);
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
    spinlock_unlock_irqrestore(&process->lock, irq_flags);

    return ok;
}

static
bool load_program_sections(const char* path, process_t* process, void* process_page_table_phys, const u8* file_data, u64 file_size) {
    const elf_header_t* header = (const elf_header_t*)file_data;
    const elf_program_header_t* program_headers = (const elf_program_header_t*)(file_data + header->program_header_offset);

    for (u64 i = 0; i < header->program_header_count; i++) {
        const elf_program_header_t* program_header = &program_headers[i];

        switch (program_header->type) {
            case ELF_PROGRAM_TYPE_LOAD:
                kdbg_printf("[(%s)] program section (%u): target 0x%llx (%uB)\n", path, program_header->type, program_header->virtual_address, program_header->memory_size);

                if (!load_segment(process, process_page_table_phys, file_data, file_size, program_header)) {
                    kdbg_printf("[(%s)] program section (%u): failed to load segment\n", path, program_header->type);
                    break;
                }

                kdbg_printf("[(%s)] LOAD: 0x%llx, file %llu B, mem %llu B\n", path, program_header->virtual_address, program_header->file_size, program_header->memory_size);

                break;
            default:
                kdbg_printf("[(%s)] skipped program section: %u\n", path, program_header->type);
                break;
        }
    }
}

bool start_remote_process_fresh(const char* path, process_t* process) {
    // TODO @since 03/12/2026 -- 21:13
    // proper page table cleanup
    // proper physical page cleanup

    vfs_fd_t pfile;
    if (!vfs_open(path, VFS_OP_READ, &pfile))
        return false;

    const u64 file_size = vfs_get_size(pfile);
    if (file_size == 0) {
        vfs_close(pfile);
        return false;
    }

    const u8* file_data = (u8*)kalloc(file_size);
    if (vfs_read(pfile, (void*)file_data, file_size) != file_size) {
        vfs_close(pfile);
        return false;
    }

    if (!elf_check_file(file_data, file_size, ELF_TYPE_EXECUTABLE)) {
        kfree((void*)file_data);
        vfs_close(pfile);
        return false;
    }

    void* process_page_table_phys = create_process_page_table(process);
    if (!process_page_table_phys) {
        kfree((void*)file_data);
        vfs_close(pfile);
        return false;
    }

    if (!create_process_heap(process, process_page_table_phys)) {
        kfree(process->page_table);
        kfree((void*)file_data);
        vfs_close(pfile);
        return false;
    }

    kdbg_printf("[(%s)] elf header valid\n", path);

    const elf_header_t* header = (const elf_header_t*)file_data;
    const elf_program_header_t* program_headers = (const elf_program_header_t*)(file_data + header->program_header_offset);

    if (!load_program_sections(path, process, process_page_table_phys, file_data, file_size)) {
        kfree(process->page_table);
        kfree((void*)file_data);
        vfs_close(pfile);
        return false;
    }

    process->id = 0;

    vthread_t* thread = kalloc(sizeof(vthread_t));
    vthread_create_user(process, (i64(*)(void))header->entry_point, thread);
    vthread_enqueue(thread);

    vfs_close(pfile);
    return true;
}