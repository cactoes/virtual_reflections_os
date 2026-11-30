#include "driver/nvme.h"
#include "libmem.h"
#include "processor/amd64_pit.h"
#include "processor/cpu_direct.h"
#include "timer.h"

static
bool pci_modify_command(const pci_device_t* pci, u16 clear, u16 set) {
    const u32 current = pci_config_read(pci, PCI_COMMAND);
    if (current == 0xffffffffu)
        return false;

    const u16 command = (u16)((((u16)current) & (u16)~clear) | set);
    pci_config_write(pci, PCI_COMMAND, (u32)command);
    const u32 actual = pci_config_read(pci, PCI_COMMAND);
    return actual != 0xffffffffu && (u16)actual == command;
}

static
void pci_disable_bus_mastering(const pci_device_t* pci) {
    (void)pci_modify_command(pci, PCI_CMD_BUS_MASTERING, 0u);
}

static
bool pci_read_identity(const pci_device_t* pci, u32* identity, u32* class_info) {
    *identity = pci_config_read(pci, 0u);
    *class_info = pci_config_read(pci, 8u);
    return (*identity & 0xffffu) != 0xffffu;
}

static
bool pci_probe_mem_bar(const pci_device_t* pci, u8 bar, u64* address, u64* size) {
    if (bar > 5u)
        return false;

    const u32 low = pci_read_bar(pci, bar);
    if (low == 0xffffffffu || (low & 1u))
        return false;

    const u32 type = (low >> 1) & 3u;
    if (type != 0u && type != 2u)
        return false;

    const bool is64 = type == 2u;
    if (is64 && bar > 4u)
        return false;

    const u32 high = is64 ? pci_read_bar(pci, bar + 1u) : 0u;
    *address = ((u64)high << 32) | (u64)(low & 0xfffffff0u);
    if (*address == 0 || (*address & 0xfffull))
        return false;

    if (!pci_modify_command(pci, PCI_CMD_IO_ENABLE | PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING, 0u))
        return false;

    pci_config_write(pci, PCI_GET_BAR_OFFSET(bar), 0xffffffffu);
    if (is64)
        pci_config_write(pci, PCI_GET_BAR_OFFSET(bar + 1u), 0xffffffffu);

    const u32 mask_low = pci_read_bar(pci, bar) & 0xfffffff0u;
    const u32 mask_high = is64 ? pci_read_bar(pci, bar + 1u) : 0u;

    if (is64)
        pci_config_write(pci, PCI_GET_BAR_OFFSET(bar + 1u), high);
    pci_config_write(pci, PCI_GET_BAR_OFFSET(bar), low);

    if (pci_read_bar(pci, bar) != low ||
        (is64 && pci_read_bar(pci, bar + 1u) != high))
        return false;

    const u64 mask = ((u64)mask_high << 32) | mask_low;
    if (!mask)
        return false;

    *size = is64 ? (~mask + 1ull) : ((u64)(~mask_low) + 1ull);
    return *size >= 0x2000ull && !(*size & (*size - 1ull)) && !(*address & (*size - 1ull)) && *size - 1ull <= DMA_LIMIT_ANY - *address;
}

static
bool pci_disable_message_interrupts(const pci_device_t* pci) {
    const u32 command_status = pci_config_read(pci, PCI_COMMAND);
    if (command_status == 0xffffffffu)
        return false;

    if (!(command_status & PCI_STATUS_CAP_LIST))
        return true;

    const u32 pointer = pci_config_read(pci, PCI_CAP_PTR);
    if (pointer == 0xffffffffu)
        return false;

    u32 offset = pointer & 0xffu;

    for (u32 hop = 0; offset && hop < 48u; hop++) {
        if (offset < 0x40u || offset > 0xfcu || (offset & 3u))
            return false;

        u32 capability = pci_config_read(pci, offset);
        if (capability == 0xffffffffu)
            return false;

        const u32 id = capability & 0xffu;
        if (id == PCI_CAP_ID_MSI || id == PCI_CAP_ID_MSIX) {
            const u32 enable = id == PCI_CAP_ID_MSI ? PCI_MSI_ENABLE : PCI_MSIX_ENABLE;
            capability &= ~enable;
            if (id == PCI_CAP_ID_MSIX)
                capability |= PCI_MSIX_FUNCTION_MASK;

            pci_config_write(pci, offset, capability);
            const u32 actual = pci_config_read(pci, offset);
            if (actual == 0xffffffffu || (actual & enable))
                return false;
        }

        offset = (capability >> 8) & 0xffu;
    }

    return offset == 0;
}

bool is_nvme_device(const pci_device_t* device) {
    return device->class_info.class_code == NVME_PCI_CLASS &&
           device->class_info.sub_class == NVME_PCI_SUBCLASS &&
           device->class_info.prog_if == NVME_PCI_PROGIF;
}

static
bool nvme_pci_prepare(const pci_device_t* pci, u64* bar_address, u64* bar_size) {
    return pci_probe_mem_bar(pci, 0u, bar_address, bar_size) &&
           pci_modify_command(pci, 0u, PCI_CMD_MMIO | PCI_CMD_INTX_DISABLE) &&
           pci_disable_message_interrupts(pci);
}

static
bool nvme_irqs_enabled() {
    u64 flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) : : "memory");
    return (flags & (1ull << 9)) != 0;
}

static
void nvme_barrier() {
    __asm__ volatile("mfence" : : : "memory");
}

static
bool nvme_mark_failed(nvme_driver_ctx_t* ctx) {
    ctx->ready = false;
    ctx->failed = true;
    return false;
}

static
bool nvme_controller_ready(nvme_driver_ctx_t* ctx) {
    if (!ctx || !ctx->ready || ctx->failed || !ctx->regs)
        return false;

    const u32 status = ctx->regs->csts;
    if (status == NVME_REG_INVALID || (status & NVME_CSTS_CFS) || !(status & NVME_CSTS_RDY))
        return nvme_mark_failed(ctx);

    return true;
}

static
int nvme_csts_poll(u32 status, bool want_ready) {
    if (status == NVME_REG_INVALID || (want_ready && (status & NVME_CSTS_CFS)))
        return -1;

    return ((status & NVME_CSTS_RDY) != 0) == want_ready;
}

bool nvme_wait_ready_lapic(nvme_driver_ctx_t* ctx, bool ready) {
    if (!ctx || !ctx->regs || !ctx->ready_timeout_ms || !nvme_irqs_enabled())
        return false;

    cpu_t* cpu = get_current_cpu();
    if (!cpu)
        return false;

    const u32 cpu_id = cpu->id;
    const u64 start = get_local_timer_ticks();
    for (;;) {
        cpu = get_current_cpu();
        if (!cpu || cpu->id != cpu_id || !nvme_irqs_enabled())
            return false;

        const int state = nvme_csts_poll(ctx->regs->csts, ready);
        if (state)
            return state > 0;
            
        if (get_local_timer_ticks() - start >= ctx->ready_timeout_ms)
            return false;

        __asm__ volatile("pause" : : : "memory");
    }
}

static
bool nvme_wait_ready(nvme_driver_ctx_t* ctx, bool ready) {
    for (u32 waited = 0;; waited++) {
        const int state = nvme_csts_poll(ctx->regs->csts, ready);
        if (state)
            return state > 0;
        if (waited >= ctx->ready_timeout_ms || !pit_delay_us(1000u))
            return false;
    }
}

static
bool nvme_queue_alloc(nvme_queue_t* queue, u32 depth) {
    return kdma_alloc_ex((u64)depth * sizeof(nvme_command_t), NVME_PAGE_BYTES, DMA_PAGE_4K, DMA_LIMIT_ANY, &queue->sq_dma) &&
           kdma_alloc_ex((u64)depth * sizeof(nvme_completion_t), NVME_PAGE_BYTES, DMA_PAGE_4K, DMA_LIMIT_ANY, &queue->cq_dma);
}

static
void nvme_queue_setup(nvme_driver_ctx_t* ctx, nvme_queue_t* queue, u32 qid, u32 depth) {
    queue->sq = (nvme_command_t*)queue->sq_dma.cpu_address;
    queue->cq = (volatile nvme_completion_t*)queue->cq_dma.cpu_address;
    memzero(queue->sq_dma.cpu_address, queue->sq_dma.mapped_size);
    memzero(queue->cq_dma.cpu_address, queue->cq_dma.mapped_size);
    queue->qid = qid;
    queue->depth = depth;
    queue->sq_tail = 0;
    queue->cq_head = 0;
    queue->cq_phase = 1;
    queue->next_cid = 1;
    queue->sq_doorbell = (volatile u32*)((volatile u8*)ctx->mmio_base + NVME_SQ_DOORBELL_OFFSET(qid, ctx->doorbell_stride));
    queue->cq_doorbell = (volatile u32*)((volatile u8*)ctx->mmio_base + NVME_CQ_DOORBELL_OFFSET(qid, ctx->doorbell_stride));
}

bool nvme_submit_sync(nvme_driver_ctx_t* ctx, nvme_queue_t* queue, const nvme_command_t* command, nvme_completion_t* completion, u32 timeout_ms) {
    if (!command || !queue || !completion || !timeout_ms || !nvme_irqs_enabled() || !nvme_controller_ready(ctx))
        return false;

    if ((queue != &ctx->admin_q && queue != &ctx->io_q) ||
        !queue->sq || !queue->cq || !queue->sq_doorbell || !queue->cq_doorbell ||
        queue->depth < 2u || queue->depth > NVME_MAX_QUEUE_DEPTH ||
        queue->sq_tail >= queue->depth || queue->cq_head >= queue->depth)
        return false;

    cpu_t* cpu = get_current_cpu();
    if (!cpu)
        return false;

    const u32 cpu_id = cpu->id;
    const u64 start = get_local_timer_ticks();
    cpu = get_current_cpu();
    if (!cpu || cpu->id != cpu_id)
        return false;

    memzero(completion, sizeof(*completion));
    if (NVME_CQE_PHASE(queue->cq[queue->cq_head].status) == queue->cq_phase)
        return nvme_mark_failed(ctx);

    nvme_command_t submitted = *command;
    const u16 cid = queue->next_cid++;
    submitted.cdw0 = (submitted.cdw0 & 0xffffu) | ((u32)cid << 16);
    queue->sq[queue->sq_tail] = submitted;
    const u32 tail = (u32)queue->sq_tail + 1u;
    queue->sq_tail = (u16)(tail == queue->depth ? 0u : tail);
    nvme_barrier();
    *queue->sq_doorbell = queue->sq_tail;
    (void)ctx->regs->csts;

    for (;;) {
        cpu = get_current_cpu();
        if (!cpu || cpu->id != cpu_id || !nvme_irqs_enabled())
            return nvme_mark_failed(ctx);

        if (!nvme_controller_ready(ctx))
            return false;

        volatile nvme_completion_t* entry = &queue->cq[queue->cq_head];
        const u16 status = entry->status;
        if (NVME_CQE_PHASE(status) == queue->cq_phase) {
            nvme_barrier();
            nvme_completion_t result;
            result.dw0 = entry->dw0;
            result.dw1 = entry->dw1;
            result.sq_head = entry->sq_head;
            result.sq_id = entry->sq_id;
            result.cid = entry->cid;
            result.status = status;
            if (result.cid != cid || result.sq_id != queue->qid ||
                result.sq_head >= queue->depth)
                return nvme_mark_failed(ctx);

            *completion = result;
            const u32 head = (u32)queue->cq_head + 1u;
            if (head == queue->depth) {
                queue->cq_head = 0;
                queue->cq_phase ^= 1u;
            } else {
                queue->cq_head = (u16)head;
            }
            nvme_barrier();
            *queue->cq_doorbell = queue->cq_head;
            (void)ctx->regs->csts;
            return NVME_CQE_CODE(status) == 0u;
        }

        if (get_local_timer_ticks() - start >= timeout_ms)
            return nvme_mark_failed(ctx);

        __asm__ volatile("pause" : : : "memory");
    }
}

static
bool nvme_admin_simple(nvme_driver_ctx_t* ctx, u32 opcode, u64 prp1, u32 cdw10, u32 cdw11) {
    nvme_command_t command = {0};
    nvme_completion_t completion;
    command.cdw0 = opcode;
    command.prp1 = prp1;
    command.cdw10 = cdw10;
    command.cdw11 = cdw11;
    return nvme_submit_sync(ctx, &ctx->admin_q, &command, &completion, NVME_ADMIN_COMMAND_TIMEOUT_MS);
}

static
u16 nvme_le16(const u8* bytes) {
    return (u16)((u16)bytes[0] | ((u16)bytes[1] << 8));
}

static
u64 nvme_le64(const u8* bytes) {
    u64 value = 0;
    for (u32 i = 0; i < 8u; i++)
        value |= (u64)bytes[i] << (8u * i);

    return value;
}

static
void nvme_id_string(char* out, const u8* in, u32 width) {
    memcpy(out, in, width);
    out[width] = '\0';
    while (width && (out[width - 1u] == ' ' || out[width - 1u] == '\0'))
        out[--width] = '\0';
}

static
bool nvme_identify_into_buffer(nvme_driver_ctx_t* ctx, u8 cns, u32 nsid) {
    if (!ctx->io_buffer._id || ctx->io_buffer.size < NVME_IDENTIFY_BYTES)
        return false;
        
    memzero(ctx->io_buffer.cpu_address, NVME_IDENTIFY_BYTES);
    nvme_command_t command = {0};
    nvme_completion_t completion;
    command.cdw0 = NVME_ADMIN_IDENTIFY;
    command.nsid = nsid;
    command.prp1 = ctx->io_buffer.dma_address;
    command.cdw10 = cns;
    return nvme_submit_sync(ctx, &ctx->admin_q, &command, &completion, NVME_ADMIN_COMMAND_TIMEOUT_MS);
}

static
bool nvme_identify_controller(nvme_driver_ctx_t* ctx) {
    if (!nvme_identify_into_buffer(ctx, NVME_CNS_IDENTIFY_CTRL, 0u))
        return false;

    const u8* id = (const u8*)ctx->io_buffer.cpu_address;
    const u8 sqes = id[NVME_ID_CTRL_SQES];
    const u8 cqes = id[NVME_ID_CTRL_CQES];
    if ((sqes & 0xfu) > 6u || (sqes >> 4) < 6u || (cqes & 0xfu) > 4u || (cqes >> 4) < 4u)
        return false;

    nvme_id_string(ctx->meta.serial, id + NVME_ID_CTRL_SERIAL, 20u);
    nvme_id_string(ctx->meta.model, id + NVME_ID_CTRL_MODEL, 40u);
    nvme_id_string(ctx->meta.firmware, id + NVME_ID_CTRL_FIRMWARE, 8u);

    const u8 mdts = id[NVME_ID_CTRL_MDTS];
    ctx->max_transfer_bytes = ctx->io_buffer.size;
    if (mdts && mdts < 52u) {
        const u64 controller_limit = (u64)NVME_PAGE_BYTES << mdts;
        if (controller_limit < ctx->max_transfer_bytes)
            ctx->max_transfer_bytes = controller_limit;
    }

    const u64 prp_limit = (u64)NVME_PAGE_BYTES * (1ull + NVME_PAGE_BYTES / sizeof(u64));
    if (ctx->max_transfer_bytes > prp_limit)
        ctx->max_transfer_bytes = prp_limit;

    return true;
}

static
bool nvme_io_create_queue(nvme_driver_ctx_t* ctx) {
    nvme_queue_t* queue = &ctx->io_q;

    u32 depth = NVME_IO_QUEUE_DEPTH;
    const u32 maximum = NVME_CAP_MAX_ENTRIES(ctx->regs->cap);
    if (depth > maximum)
        depth = maximum;

    if (depth < 2u || depth > NVME_MAX_QUEUE_DEPTH)
        return false;

    const u64 cq_offset = NVME_CQ_DOORBELL_OFFSET(NVME_IO_QID, ctx->doorbell_stride);
    if (cq_offset > ctx->mmio_size || sizeof(u32) > ctx->mmio_size - cq_offset)
        return false;

    if (!kdma_alloc_ex(NVME_PAGE_BYTES, NVME_PAGE_BYTES, DMA_PAGE_4K, DMA_LIMIT_ANY, &ctx->prp_list) || !nvme_queue_alloc(queue, depth))
        return false;

    nvme_queue_setup(ctx, queue, NVME_IO_QID, depth);

    if (!nvme_admin_simple(ctx, NVME_ADMIN_SET_FEATURES, 0u, NVME_FEAT_NUM_QUEUES, 0u))
        return false;

    if (!nvme_admin_simple(ctx, NVME_ADMIN_CREATE_CQ, queue->cq_dma.dma_address, NVME_IO_QID | ((depth - 1u) << 16), NVME_CREATE_CQ_PC))
        return false;

    return nvme_admin_simple(ctx, NVME_ADMIN_CREATE_SQ, queue->sq_dma.dma_address, NVME_IO_QID | ((depth - 1u) << 16), NVME_CREATE_SQ_PC | (NVME_IO_QID << 16));
}

bool nvme_io_init(nvme_driver_ctx_t* ctx) {
    if (!nvme_irqs_enabled() || !nvme_controller_ready(ctx) || ctx->controller_page_size != NVME_PAGE_BYTES)
        return false;

    if (ctx->io_q.depth)
        return true;

    if (ctx->io_buffer._id || ctx->prp_list._id || ctx->io_q.sq_dma._id || ctx->io_q.cq_dma._id)
        return nvme_mark_failed(ctx);

    if (!kdma_alloc_ex(NVME_IO_BUFFER_BYTES, NVME_PAGE_BYTES, DMA_PAGE_4K, DMA_LIMIT_ANY, &ctx->io_buffer) ||
        !nvme_identify_controller(ctx) ||
        !nvme_io_create_queue(ctx))
        return nvme_mark_failed(ctx);

    return true;
}

static
const block_vtable_t nvme_block_vtable = {
    .read_blocks = nvme_read_blocks,
};

static
bool nvme_ns_parse(nvme_driver_ctx_t* ctx, u32 nsid, u32* block_size, u64* blocks) {
    if (!nvme_identify_into_buffer(ctx, NVME_CNS_IDENTIFY_NS, nsid))
        return false;

    const u8* id = (const u8*)ctx->io_buffer.cpu_address;
    *blocks = nvme_le64(id + NVME_ID_NS_NSZE);
    const u64 capacity = nvme_le64(id + NVME_ID_NS_NCAP);
    const u8 nlbaf = id[NVME_ID_NS_NLBAF];
    const u8 flbas = id[NVME_ID_NS_FLBAS];
    const u32 format = (flbas & 0x0fu) | ((flbas & 0x60u) >> 1);
    if (!*blocks || !capacity || capacity > *blocks || nlbaf > 63u || format > nlbaf || format >= 64u)
        return false;

    const u8* lbaf = id + NVME_ID_NS_LBAF + 4u * format;
    const u8 exponent = lbaf[2];
    if (nvme_le16(lbaf) != 0u || (id[NVME_ID_NS_DPS] & 7u) != 0u || exponent < 9u || exponent >= 32u)
        return false;

    *block_size = 1u << exponent;
    return *block_size <= ctx->max_transfer_bytes && *blocks <= DMA_LIMIT_ANY / *block_size;
}

bool nvme_namespace_init(nvme_driver_ctx_t* ctx, u32 nsid, nvme_device_t* device) {
    if (!device || device->block.vtable || nsid == 0xffffffffu ||
        !nvme_irqs_enabled() || !nvme_controller_ready(ctx) ||
        !ctx->io_q.depth || !ctx->max_transfer_bytes)
        return false;

    if (!nsid) {
        if (!nvme_identify_into_buffer(ctx, NVME_CNS_ACTIVE_NS_LIST, 0u))
            return false;

        const u8* list = (const u8*)ctx->io_buffer.cpu_address;
        nsid = (u32)list[0] | ((u32)list[1] << 8) | ((u32)list[2] << 16) | ((u32)list[3] << 24);
        if (!nsid || nsid == 0xffffffffu)
            return false;
    }

    u32 block_size;
    u64 blocks;
    if (!nvme_ns_parse(ctx, nsid, &block_size, &blocks))
        return false;

    memzero(device, sizeof(*device));
    device->nvme_driver_ctx = ctx;
    device->nsid = nsid;
    return block_device_init(&device->block, block_size, blocks, &nvme_block_vtable, device);
}

static
bool nvme_read_prps(nvme_driver_ctx_t* ctx, u64 bytes, nvme_command_t* command) {
    const u64 page = ctx->controller_page_size;
    if (!bytes || page != NVME_PAGE_BYTES || bytes > ctx->io_buffer.size ||
        bytes > ctx->max_transfer_bytes || (ctx->io_buffer.dma_address & (page - 1u)))
        return false;

    command->prp1 = ctx->io_buffer.dma_address;
    command->prp2 = 0;
    if (bytes <= page)
        return true;

    if (bytes <= 2u * page) {
        command->prp2 = command->prp1 + page;
        return true;
    }

    const u64 pages = (bytes + page - 1u) / page;
    if (!ctx->prp_list._id || ctx->prp_list.size < page ||
        (ctx->prp_list.dma_address & (page - 1u)) || pages - 1u > page / sizeof(u64))
        return false;

    u64* list = (u64*)ctx->prp_list.cpu_address;
    for (u64 i = 1; i < pages; i++)
        list[i - 1u] = command->prp1 + i * page;

    command->prp2 = ctx->prp_list.dma_address;
    return true;
}

bool nvme_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer) {
    if (!block || !block->private_data || !block->logical_block_size)
        return false;

    nvme_device_t* device = (nvme_device_t*)block->private_data;
    nvme_driver_ctx_t* ctx = device->nvme_driver_ctx;
    if (block != &device->block || !device->nsid ||
        !nvme_irqs_enabled() || !nvme_controller_ready(ctx) ||
        !ctx->io_q.depth || !ctx->io_buffer._id)
        return false;

    if (lba > block->block_count || (u64)count > block->block_count - lba)
        return false;

    if (!count)
        return true;

    const u64 total_bytes = (u64)count * block->logical_block_size;
    if (!buffer || total_bytes - 1u > DMA_LIMIT_ANY - (u64)buffer)
        return false;

    u64 maximum = ctx->max_transfer_bytes;
    if (maximum > ctx->io_buffer.size)
        maximum = ctx->io_buffer.size;

    u64 chunk_blocks = maximum / block->logical_block_size;
    if (chunk_blocks > 65536u)
        chunk_blocks = 65536u;

    if (!chunk_blocks)
        return false;

    u8* destination = (u8*)buffer;
    while (count) {
        const u32 chunk = (u64)count < chunk_blocks ? count : (u32)chunk_blocks;
        const u64 bytes = (u64)chunk * block->logical_block_size;
        nvme_command_t command = {0};
        nvme_completion_t completion;
        command.cdw0 = NVME_NVM_READ;
        command.nsid = device->nsid;
        command.cdw10 = (u32)lba;
        command.cdw11 = (u32)(lba >> 32);
        command.cdw12 = chunk - 1u;
        if (!nvme_read_prps(ctx, bytes, &command) || !nvme_submit_sync(ctx, &ctx->io_q, &command, &completion, NVME_IO_COMMAND_TIMEOUT_MS))
            return false;

        memcpy(destination, ctx->io_buffer.cpu_address, bytes);
        destination += bytes;
        lba += chunk;
        count -= chunk;
    }

    return true;
}

static
bool nvme_mmio_map(nvme_driver_ctx_t* ctx, u64 address, u64 size) {
    ctx->mmio_base = kmmio_map((void*)address, size);
    if (!ctx->mmio_base)
        return false;

    ctx->mmio_size = size;
    ctx->regs = (volatile nvme_regs_t*)ctx->mmio_base;
    return true;
}

static
void nvme_mmio_unmap(nvme_driver_ctx_t* ctx) {
    if (!ctx->mmio_base)
        return;

    kmmio_unmap(ctx->mmio_base);
    ctx->mmio_base = 0;
    ctx->mmio_size = 0;
    ctx->regs = 0;
}

static
bool nvme_disable_controller(nvme_driver_ctx_t* ctx) {
    const u32 cc = ctx->regs->cc;
    if (cc == NVME_REG_INVALID)
        return false;

    if (cc & NVME_CC_EN) {
        ctx->regs->cc = cc & ~NVME_CC_EN;
        (void)ctx->regs->cc;
    }

    if (!nvme_wait_ready(ctx, false))
        return false;

    ctx->regs->cc = 0u;
    return ctx->regs->cc == 0u;
}

static
bool nvme_init_abort(nvme_driver_ctx_t* ctx, bool queues_visible) {
    ctx->ready = false;
    ctx->failed = true;

    pci_disable_bus_mastering(&ctx->pci);

    if (queues_visible && (!ctx->regs || !nvme_disable_controller(ctx)))
        return false;

    if (queues_visible) {
        ctx->regs->aqa = 0u;
        ctx->regs->asq = 0ull;
        ctx->regs->acq = 0ull;
        (void)ctx->regs->cc;
    }

    bool released = true;
    if (ctx->admin_q.cq_dma._id && !kdma_free(&ctx->admin_q.cq_dma))
        released = false;

    if (ctx->admin_q.sq_dma._id && !kdma_free(&ctx->admin_q.sq_dma))
        released = false;

    ctx->admin_q.sq = 0;
    ctx->admin_q.cq = 0;
    ctx->admin_q.sq_doorbell = 0;
    ctx->admin_q.cq_doorbell = 0;

    if (released)
        nvme_mmio_unmap(ctx);

    return false;
}

bool nvme_device_init(const pci_device_t* pci, nvme_driver_ctx_t* ctx) {
    if (!pci || !ctx || !nvme_irqs_enabled())
        return false;

    if (ctx->ready || ctx->failed || ctx->mmio_base || ctx->regs ||
        ctx->admin_q.sq_dma._id || ctx->admin_q.cq_dma._id ||
        ctx->io_q.sq_dma._id || ctx->io_q.cq_dma._id ||
        ctx->io_buffer._id || ctx->prp_list._id)
        return false;

    u32 identity, class_info;
    if (!pci_read_identity(pci, &identity, &class_info) ||
        (class_info >> 8) != NVME_PCI_CLASS_CODE)
        return false;

    const pci_device_t saved_pci = *pci;
    memzero(ctx, sizeof(*ctx));
    ctx->pci = saved_pci;
    ctx->pci.vendor_device_id.raw = identity;
    ctx->pci.class_info.raw = class_info;

    u64 bar_address = 0, bar_size = 0;
    if (!nvme_pci_prepare(&ctx->pci, &bar_address, &bar_size))
        return nvme_init_abort(ctx, false);

    if (!nvme_mmio_map(ctx, bar_address, NVME_PAGE_BYTES))
        return nvme_init_abort(ctx, false);

    const u64 cap = ctx->regs->cap;
    if (!cap || cap == DMA_LIMIT_ANY || ctx->regs->vs == NVME_REG_INVALID ||
        !(NVME_CAP_CSS(cap) & NVME_CAP_CSS_NVM) ||
        NVME_CAP_MPSMIN(cap) != 0u)
        return nvme_init_abort(ctx, false);

    if ((cap & NVME_CAP_CRIMS) && !(cap & NVME_CAP_CRWMS))
        return nvme_init_abort(ctx, false);

    ctx->controller_page_size = NVME_PAGE_BYTES;
    ctx->doorbell_stride = NVME_DOORBELL_STRIDE(cap);
    ctx->ready_timeout_ms = ((u32)NVME_CAP_TO(cap) + 1u) * 500u;
    if (cap & NVME_CAP_CRWMS) {
        const u32 crto = *(volatile u32*)((volatile u8*)ctx->mmio_base + NVME_REG_CRTO_OFFSET);
        if (crto == NVME_REG_INVALID)
            return nvme_init_abort(ctx, false);

        const u32 media_timeout = ((crto & 0xffffu) + 1u) * 500u;
        if (media_timeout > ctx->ready_timeout_ms)
            ctx->ready_timeout_ms = media_timeout;
    }

    if (!nvme_disable_controller(ctx))
        return nvme_init_abort(ctx, false);

    const u64 needed = align_up(NVME_CQ_DOORBELL_OFFSET(1u, ctx->doorbell_stride) + sizeof(u32), NVME_PAGE_BYTES);
    if (needed > bar_size)
        return nvme_init_abort(ctx, false);

    nvme_mmio_unmap(ctx);
    if (!nvme_mmio_map(ctx, bar_address, needed))
        return nvme_init_abort(ctx, false);

    u32 depth = NVME_ADMIN_QUEUE_DEPTH;
    if (depth > NVME_CAP_MAX_ENTRIES(cap))
        depth = NVME_CAP_MAX_ENTRIES(cap);

    if (depth > NVME_ADMIN_MAX_DEPTH)
        depth = NVME_ADMIN_MAX_DEPTH;

    if (depth < 2u || !nvme_queue_alloc(&ctx->admin_q, depth))
        return nvme_init_abort(ctx, false);

    nvme_queue_setup(ctx, &ctx->admin_q, 0u, depth);

    ctx->regs->intms = 0xffffffffu;
    ctx->regs->aqa = ((depth - 1u) << 16) | (depth - 1u);
    ctx->regs->asq = ctx->admin_q.sq_dma.dma_address;
    ctx->regs->acq = ctx->admin_q.cq_dma.dma_address;
    nvme_barrier();
    (void)ctx->regs->cc;

    if (!pci_modify_command(&ctx->pci, 0u, PCI_CMD_BUS_MASTERING))
        return nvme_init_abort(ctx, false);

    ctx->regs->cc = NVME_CC_CSS_NVM | NVME_CC_MPS(0u) | NVME_CC_AMS_ROUND_ROBIN | NVME_CC_IOSQES_64B | NVME_CC_IOCQES_16B | NVME_CC_EN;
    (void)ctx->regs->cc;
    if (!nvme_wait_ready(ctx, true))
        return nvme_init_abort(ctx, true);

    ctx->ready = true;
    return true;
}