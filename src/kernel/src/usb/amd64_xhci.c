#include "usb/xhci.h"
#include "processor/amd64_cpu.h"
#include "processor/amd64_apic.h"
#include "processor/cpu_direct.h"
#include "timer.h"
#include "libmem.h"
#include "libatomic.h"

static xhci_driver_ctx_t* xhci_controllers;
static vthread_t xhci_worker;
static bool xhci_worker_started;
static const block_vtable_t xhci_block_vtable;

static
u32 xhci_read32(volatile u8* base, u32 offset) {
    return *(volatile u32*)(base + offset);
}

static
void xhci_write32(volatile u8* base, u32 offset, u32 value) {
    *(volatile u32*)(base + offset) = value;
}

static
void xhci_write64(volatile u8* base, u32 offset, u64 value) {
    xhci_write32(base, offset, (u32)value);
    xhci_write32(base, offset + 4u, (u32)(value >> 32));
}

static
bool xhci_wait_bits(xhci_driver_ctx_t* controller, u32 offset, u32 mask, u32 expected, u32 timeout) {
    const u64 start = get_local_timer_ticks();
    for (;;) {
        const u32 value = xhci_read32(controller->operational, offset);
        if (value == 0xffffffffu)
            return false;

        if ((value & mask) == expected)
            return true;

        if (!amd64_irqs_enabled() || get_local_timer_ticks() - start >= timeout)
            return false;

        amd64_pause();
    }
}

static
bool xhci_reset(xhci_driver_ctx_t* controller) {
    if (!xhci_wait_bits(controller, OP_USBSTS, STS_CNR, 0u, TIMEOUT_COMMAND_MS))
        return false;

    u32 command = xhci_read32(controller->operational, OP_USBCMD);
    if (command == 0xffffffffu)
        return false;

    xhci_write32(controller->operational, OP_USBCMD, command & ~CMD_RUN);
    if (!xhci_wait_bits(controller, OP_USBSTS, STS_HALTED, STS_HALTED, TIMEOUT_COMMAND_MS))
        return false;

    command = xhci_read32(controller->operational, OP_USBCMD);
    if (command == 0xffffffffu)
        return false;

    xhci_write32(controller->operational, OP_USBCMD, command | CMD_RESET);
    return xhci_wait_bits(controller, OP_USBCMD, CMD_RESET, 0u, TIMEOUT_COMMAND_MS) && xhci_wait_bits(controller, OP_USBSTS, STS_CNR, 0u, TIMEOUT_COMMAND_MS);
}

static
bool xhci_read_capabilities(xhci_driver_ctx_t* controller) {
    volatile u8* base = (volatile u8*)controller->mmio_region;
    const u32 header = xhci_read32(base, 0u);
    const u32 hcs1 = xhci_read32(base, CAP_HCSPARAMS1);
    const u32 hcs2 = xhci_read32(base, CAP_HCSPARAMS2);
    const u32 hcc1 = xhci_read32(base, CAP_HCCPARAMS1);
    const u32 op_offset = header & 0xffu;
    const u32 db_offset = xhci_read32(base, CAP_DBOFF) & ~3u;
    const u32 rt_offset = xhci_read32(base, CAP_RTSOFF) & ~0x1fu;
    const u8 slots = (u8)hcs1;
    const u8 ports = (u8)(hcs1 >> 24);
    const u64 op_end = (u64)op_offset + 0x400u + (u64)ports * OP_PORT_STRIDE;
    const u64 db_end = (u64)db_offset + ((u64)slots + 1u) * sizeof(u32);
    const u64 rt_end = (u64)rt_offset + 0x40u;

    if (header == 0xffffffffu || !slots || !ports || op_offset < 0x20u || 
        op_end > controller->mmio_size || db_end > controller->mmio_size || rt_end > controller->mmio_size)
        return false;

    controller->operational = base + op_offset;
    controller->doorbells = base + db_offset;
    controller->runtime = base + rt_offset;
    controller->version = (u16)(header >> 16);
    controller->max_slots = slots;
    controller->max_ports = ports;
    controller->context_size = (hcc1 & (1u << 2)) ? 64u : 32u;
    controller->supports_64bit_dma = (hcc1 & 1u) != 0u;
    controller->scratchpad_count = (u16)((((hcs2 >> 21) & 0x1fu) << 5) | ((hcs2 >> 27) & 0x1fu));
    controller->extended_caps_offset = ((hcc1 >> 16) & 0xffffu) * 4u;

    return true;
}

static
bool xhci_dma_alloc(xhci_driver_ctx_t* controller, u64 size, u64 alignment, dma_buffer_t* buffer) {
    const u64 limit = controller->supports_64bit_dma ? DMA_LIMIT_ANY : DMA_LIMIT_32BIT;
    return kdma_alloc_ex(size, alignment, DMA_PAGE_4K, limit, buffer);
}

static
bool xhci_dma_free(dma_buffer_t* buffer) {
    return !buffer->_id || kdma_free(buffer);
}

static
bool xhci_allocate_controller_dma(xhci_driver_ctx_t* controller) {
    if (controller->scratchpad_count > 1023u || !(xhci_read32(controller->operational, OP_PAGESIZE) & 1u))
        return false;

    if (!xhci_dma_alloc(controller, ((u64)controller->max_slots + 1u) * sizeof(u64), DEVICE_ALIGNMENT, &controller->dcbaa))
        return false;

    if (controller->scratchpad_count) {
        const u64 metadata_size = (u64)controller->scratchpad_count * sizeof(dma_buffer_t);
        controller->scratchpads = kalloc(metadata_size);
        if (!controller->scratchpads)
            return false;

        memzero(controller->scratchpads, metadata_size);
        if (!xhci_dma_alloc(controller, (u64)controller->scratchpad_count * sizeof(u64), DEVICE_ALIGNMENT, &controller->scratchpad_array))
            return false;

        u64* pointers = (u64*)controller->scratchpad_array.cpu_address;
        for (u32 i = 0; i < controller->scratchpad_count; ++i) {
            if (!xhci_dma_alloc(controller, DMA_PAGE_4K, DMA_PAGE_4K, &controller->scratchpads[i]))
                return false;

            pointers[i] = controller->scratchpads[i].dma_address;
        }
    }
    return xhci_dma_alloc(controller, XHCI_RING_BYTES, DMA_PAGE_4K, &controller->command_ring) &&
           xhci_dma_alloc(controller, XHCI_RING_BYTES, DMA_PAGE_4K, &controller->event_ring) &&
           xhci_dma_alloc(controller, sizeof(xhci_erst_entry_t), DEVICE_ALIGNMENT, &controller->erst);
}

static
void xhci_free_controller_dma(xhci_driver_ctx_t* controller) {
    if (controller->scratchpads) {
        for (u32 i = 0; i < controller->scratchpad_count; ++i)
            (void)xhci_dma_free(&controller->scratchpads[i]);

        kfree(controller->scratchpads);
        controller->scratchpads = nullptr;
    }

    controller->scratchpad_count = 0u;
    (void)xhci_dma_free(&controller->erst);
    (void)xhci_dma_free(&controller->event_ring);
    (void)xhci_dma_free(&controller->command_ring);
    (void)xhci_dma_free(&controller->scratchpad_array);
    (void)xhci_dma_free(&controller->dcbaa);
}

static
bool xhci_setup_rings(xhci_driver_ctx_t* controller) {
    volatile u8* op = controller->operational;
    volatile u8* intr = controller->runtime + 0x20u;
    const u32 status = xhci_read32(op, OP_USBSTS);
    const u32 command = xhci_read32(op, OP_USBCMD);
    const u32 config = xhci_read32(op, OP_CONFIG);

    if ((status & (STS_HALTED | STS_CNR)) != STS_HALTED || command == 0xffffffffu ||
        config == 0xffffffffu || (command & (CMD_RUN | CMD_RESET)))
        return false;

    xhci_trb_t* commands = (xhci_trb_t*)controller->command_ring.cpu_address;
    commands[XHCI_RING_TRB_COUNT - 1u].parameter = controller->command_ring.dma_address;
    commands[XHCI_RING_TRB_COUNT - 1u].control = TRB_LINK | TRB_TOGGLE | TRB_CYCLE;

    xhci_erst_entry_t* erst = (xhci_erst_entry_t*)controller->erst.cpu_address;
    erst->segment_base = controller->event_ring.dma_address;
    erst->segment_size = XHCI_RING_TRB_COUNT;

    controller->rings.command_cycle = true;
    controller->rings.event_cycle = true;
    controller->rings.configured = false;

    if (controller->scratchpad_count)
        ((u64*)controller->dcbaa.cpu_address)[0] = controller->scratchpad_array.dma_address;

    xhci_write32(op, OP_USBCMD, command & ~CMD_INTE);
    xhci_write32(intr, RT_IMAN, 0u);
    xhci_write32(op, OP_CONFIG, (config & ~0xffu) | controller->max_slots);
    xhci_write64(op, OP_DCBAAP, controller->dcbaa.dma_address);
    xhci_write64(op, OP_CRCR, controller->command_ring.dma_address | 1u);
    xhci_write32(intr, RT_ERSTSZ, 1u);
    xhci_write64(intr, RT_ERSTBA, controller->erst.dma_address);
    xhci_write64(intr, RT_ERDP, controller->event_ring.dma_address | ERDP_EHB);

    amd64_membarier();

    controller->rings.configured = true;

    return true;
}

static
bool xhci_start(xhci_driver_ctx_t* controller) {
    u32 status = xhci_read32(controller->operational, OP_USBSTS);
    u32 command = xhci_read32(controller->operational, OP_USBCMD);
    const u32 errors = STS_CNR | STS_HSE | STS_HCE;

    if ((status & (errors | STS_HALTED)) != STS_HALTED || command == 0xffffffffu || (command & (CMD_RUN | CMD_RESET)))
        return false;

    xhci_write32(controller->operational, OP_USBCMD, (command & ~CMD_INTE) | CMD_RUN);
    if (!xhci_wait_bits(controller, OP_USBSTS, STS_HALTED, 0u, TIMEOUT_COMMAND_MS))
        return false;

    status = xhci_read32(controller->operational, OP_USBSTS);
    return !(status & (errors | STS_HALTED));
}

static
bool xhci_take_event(xhci_driver_ctx_t* controller, xhci_trb_t* out) {
    volatile xhci_trb_t* ring = (volatile xhci_trb_t*)controller->event_ring.cpu_address;
    volatile xhci_trb_t* source = &ring[controller->rings.event_dequeue];

    const u32 control = source->control;
    if ((control & TRB_CYCLE) != (controller->rings.event_cycle ? TRB_CYCLE : 0u))
        return false;

    amd64_membarier();

    out->parameter = source->parameter;
    out->status = source->status;
    out->control = control;

    if (++controller->rings.event_dequeue == XHCI_RING_TRB_COUNT) {
        controller->rings.event_dequeue = 0u;
        controller->rings.event_cycle = !controller->rings.event_cycle;
    }

    volatile u8* intr = controller->runtime + 0x20u;
    const u64 erdp = controller->event_ring.dma_address + (u64)controller->rings.event_dequeue * sizeof(xhci_trb_t);

    xhci_write32(controller->operational, OP_USBSTS, STS_EINT);
    xhci_write32(intr, RT_IMAN, IMAN_IP | (xhci_read32(intr, RT_IMAN) & IMAN_IE));
    xhci_write64(intr, RT_ERDP, erdp | ERDP_EHB);

    return true;
}

static
bool xhci_command(xhci_driver_ctx_t* controller, const xhci_trb_t* input, xhci_trb_t* completion) {
    const u32 bad_status = STS_HALTED | STS_CNR | STS_HSE | STS_HCE;
    if (!controller->ready || !controller->rings.configured || !input || !completion ||
        (xhci_read32(controller->operational, OP_USBSTS) & bad_status) ||
        controller->rings.command_enqueue >= XHCI_RING_TRB_COUNT - 1u)
        return false;

    volatile xhci_trb_t* ring = (volatile xhci_trb_t*)controller->command_ring.cpu_address;
    const u32 index = controller->rings.command_enqueue;
    const u32 cycle = controller->rings.command_cycle ? TRB_CYCLE : 0u;
    const u64 address = controller->command_ring.dma_address + (u64)index * sizeof(xhci_trb_t);

    if (index == XHCI_RING_TRB_COUNT - 2u)
        ring[XHCI_RING_TRB_COUNT - 1u].control = TRB_LINK | TRB_TOGGLE | cycle;

    ring[index].parameter = input->parameter;
    ring[index].status = input->status;

    if (++controller->rings.command_enqueue == XHCI_RING_TRB_COUNT - 1u) {
        controller->rings.command_enqueue = 0u;
        controller->rings.command_cycle = !controller->rings.command_cycle;
    }

    amd64_membarier();

    ring[index].control = (input->control & ~TRB_CYCLE) | cycle;

    amd64_membarier();

    xhci_write32(controller->doorbells, 0u, 0u);

    const u64 start = get_local_timer_ticks();
    for (;;) {
        const u32 status = xhci_read32(controller->operational, OP_USBSTS);
        if (status == 0xffffffffu || (status & bad_status))
            return false;

        xhci_trb_t event;
        if (xhci_take_event(controller, &event)) {
            if (((event.control >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_COMMAND_COMPLETION) {
                if ((event.parameter & ~(u64)0x0fu) != address)
                    return false;

                *completion = event;
                return ((event.status >> 24) & 0xffu) == COMPLETION_SUCCESS;
            }
        }

        if (!amd64_irqs_enabled() || get_local_timer_ticks() - start >= TIMEOUT_COMMAND_MS)
            return false;

        amd64_pause();
    }
}

static
bool xhci_cap_range_valid(const xhci_driver_ctx_t* controller, u32 offset, u64 bytes) {
    return offset >= 0x20u && !(offset & 3u) && (u64)offset <= controller->mmio_size && bytes <= controller->mmio_size - offset;
}

static
bool xhci_find_protocol(xhci_driver_ctx_t* controller, u32 port, xhci_protocol_t* out) {
    if (!port || port > controller->max_ports || !controller->extended_caps_offset)
        return false;

    volatile u8* base = (volatile u8*)controller->mmio_region;
    u32 offset = controller->extended_caps_offset;
    for (u32 count = 0; offset && count < 1024u; ++count) {
        if (!xhci_cap_range_valid(controller, offset, 4u))
            return false;

        const u32 header = xhci_read32(base, offset);
        if (header == 0xffffffffu)
            return false;

        if ((header & 0xffu) == PROTOCOL_CAP_ID) {
            if (!xhci_cap_range_valid(controller, offset, 16u))
                return false;

            const u32 name = xhci_read32(base, offset + 4u);
            const u32 ports = xhci_read32(base, offset + 8u);
            const u32 slot = xhci_read32(base, offset + 12u);
            const u32 first = ports & 0xffu;
            const u32 count_ports = (ports >> 8) & 0xffu;

            if (name == PROTOCOL_NAME && first && count_ports &&
                first + count_ports - 1u <= controller->max_ports &&
                port >= first && port < first + count_ports) {
                out->major = (u8)(header >> 24);
                out->slot_type = (u8)(slot & 0x1fu);
                return true;
            }
        }

        const u32 next = (header >> 8) & 0xffu;
        if (!next)
            break;

        offset += next * 4u;
    }

    return false;
}

static
bool xhci_port_status(xhci_driver_ctx_t* controller, u32 port, u32* status) {
    if (!port || port > controller->max_ports)
        return false;

    *status = xhci_read32(controller->operational, OP_PORT_BASE + (port - 1u) * OP_PORT_STRIDE);
    return *status != 0xffffffffu;
}

static
void xhci_clear_port_changes(xhci_driver_ctx_t* controller, u32 port, u32 status) {
    const u32 changes = status & PORT_CHANGE_MASK;
    if (changes)
        xhci_write32(controller->operational, OP_PORT_BASE + (port - 1u) * OP_PORT_STRIDE, (status & (PORT_POWER | PORT_LINK_MASK | PORT_PIC_MASK | PORT_WAKE_MASK)) | changes);
}

static
bool xhci_reset_usb2_port(xhci_driver_ctx_t* controller, u32 port) {
    u32 status;
    const u64 start = get_local_timer_ticks();
    for (;;) {
        if (!xhci_port_status(controller, port, &status) || !(status & PORT_CCS))
            return false;

        if (get_local_timer_ticks() - start >= PORT_DEBOUNCE_MS)
            break;

        amd64_pause();
    }

    xhci_clear_port_changes(controller, port, status);

    const u32 offset = OP_PORT_BASE + (port - 1u) * OP_PORT_STRIDE;
    xhci_write32(controller->operational, offset, (status & (PORT_POWER | PORT_PIC_MASK | PORT_WAKE_MASK)) | PORT_PR);
    if (!xhci_wait_bits(controller, offset, PORT_CCS | PORT_PED | PORT_PR | PORT_PRC, PORT_CCS | PORT_PED | PORT_PRC, TIMEOUT_COMMAND_MS))
        return false;

    const u64 recovery = get_local_timer_ticks();
    while (get_local_timer_ticks() - recovery < PORT_RECOVERY_MS)
        amd64_pause();

    return true;
}

static
bool xhci_port_ready(xhci_driver_ctx_t* controller, u32 port, u32* portsc, u8* speed) {
    if (!xhci_port_status(controller, port, portsc))
        return false;

    xhci_clear_port_changes(controller, port, *portsc);
    if ((*portsc & (PORT_CCS | PORT_PED | PORT_LINK_MASK)) != (PORT_CCS | PORT_PED))
        return false;

    *speed = (u8)((*portsc >> PORT_SPEED_SHIFT) & 0x0fu);
    return *speed != 0u;
}

static
bool xhci_try_lock(xhci_driver_ctx_t* controller) {
    spinlock_lock(&controller->operation_lock);

    if (controller->operation_busy) {
        spinlock_unlock(&controller->operation_lock);
        return false;
    }

    controller->operation_busy = true;
    spinlock_unlock(&controller->operation_lock);
    return true;
}

static
void xhci_lock(xhci_driver_ctx_t* controller) {
    while (!xhci_try_lock(controller))
        amd64_pause();
}

static
void xhci_unlock(xhci_driver_ctx_t* controller) {
    spinlock_lock(&controller->operation_lock);
    controller->operation_busy = false;
    spinlock_unlock(&controller->operation_lock);
}

static
void xhci_link_disk(xhci_driver_ctx_t* controller, xhci_disk_t* disk) {
    disk->next = controller->disks;
    controller->disks = disk;
}

static
bool xhci_enable_slot(xhci_driver_ctx_t* controller, const xhci_protocol_t* protocol, u8* slot_id) {
    xhci_trb_t command = {0};
    xhci_trb_t completion = {0};
    command.control = (TRB_ENABLE_SLOT << TRB_TYPE_SHIFT) | ((u32)protocol->slot_type << 16);

    if (!xhci_command(controller, &command, &completion))
        return false;

    *slot_id = (u8)(completion.control >> TRB_SLOT_SHIFT);
    return *slot_id && *slot_id <= controller->max_slots;
}

static
void xhci_initialize_ring(dma_buffer_t* buffer) {
    xhci_trb_t* ring = (xhci_trb_t*)buffer->cpu_address;
    ring[XHCI_RING_TRB_COUNT - 1u].parameter = buffer->dma_address;
    ring[XHCI_RING_TRB_COUNT - 1u].control = TRB_LINK | TRB_TOGGLE | TRB_CYCLE;
}

static
bool xhci_allocate_disk_dma(xhci_driver_ctx_t* controller, xhci_disk_t* disk) {
    return xhci_dma_alloc(controller, (u64)DEVICE_CONTEXT_COUNT * controller->context_size, DEVICE_ALIGNMENT, &disk->output_context) &&
           xhci_dma_alloc(controller, (u64)INPUT_CONTEXT_COUNT * controller->context_size, DEVICE_ALIGNMENT, &disk->input_context) &&
           xhci_dma_alloc(controller, XHCI_RING_BYTES, DMA_PAGE_4K, &disk->ep0_ring) &&
           xhci_dma_alloc(controller, CONTROL_BUFFER_BYTES, CONTROL_BUFFER_BYTES, &disk->ep0_data);
}

static
void xhci_free_disk_dma(xhci_disk_t* disk) {
    (void)xhci_dma_free(&disk->bulk_out.data);
    (void)xhci_dma_free(&disk->bulk_out.ring);
    (void)xhci_dma_free(&disk->bulk_in.data);
    (void)xhci_dma_free(&disk->bulk_in.ring);
    (void)xhci_dma_free(&disk->ep0_data);
    (void)xhci_dma_free(&disk->ep0_ring);
    (void)xhci_dma_free(&disk->input_context);
    (void)xhci_dma_free(&disk->output_context);
}

static
bool xhci_force_reset(xhci_driver_ctx_t* controller) {
    volatile u8* intr = controller->runtime + 0x20u;
    xhci_write32(intr, RT_IMAN, 0u);

    u32 command = xhci_read32(controller->operational, OP_USBCMD);
    if (command != 0xffffffffu)
        xhci_write32(controller->operational, OP_USBCMD, command & ~(CMD_RUN | CMD_INTE));

    bool stopped = xhci_wait_bits(controller, OP_USBSTS, STS_HALTED, STS_HALTED, TIMEOUT_COMMAND_MS);
    if (stopped) {
        command = xhci_read32(controller->operational, OP_USBCMD);
        if (command != 0xffffffffu) {
            xhci_write32(controller->operational, OP_USBCMD, command | CMD_RESET);
            stopped = xhci_wait_bits(controller, OP_USBCMD, CMD_RESET, 0u, TIMEOUT_COMMAND_MS) &&
                      xhci_wait_bits(controller, OP_USBSTS, STS_CNR, 0u, TIMEOUT_COMMAND_MS);
        } else {
            stopped = false;
        }
    }

    controller->ready = false;
    controller->failed = true;

    if (controller->intx_enabled) {
        (void)pci_modify_command(&controller->pci, 0u, PCI_CMD_INTX_DISABLE);
        (void)cpu_unbind_interrupt(controller->irq_gsi, controller->irq_index);
        controller->intx_enabled = false;
    }

    for (xhci_disk_t* disk = controller->disks; disk; disk = disk->next) {
        disk->online = false;
        if (stopped) {
            disk->published = false;
            disk->slot_enabled = false;
            xhci_free_disk_dma(disk);
        }
    }

    return stopped;
}

static
void xhci_cleanup_disk(xhci_driver_ctx_t* controller, xhci_disk_t* disk) {
    if (!disk->slot_enabled) {
        xhci_free_disk_dma(disk);
        disk->online = false;
        return;
    }

    xhci_trb_t command = {0};
    xhci_trb_t completion = {0};
    command.control = (TRB_DISABLE_SLOT << TRB_TYPE_SHIFT) | ((u32)disk->slot_id << TRB_SLOT_SHIFT);
    if (!xhci_command(controller, &command, &completion) ||
        ((completion.control >> TRB_SLOT_SHIFT) & 0xffu) != disk->slot_id) {
        (void)xhci_force_reset(controller);
        return;
    }

    if (controller->dcbaa.cpu_address) {
        ((u64*)controller->dcbaa.cpu_address)[disk->slot_id] = 0u;
        amd64_membarier();
    }

    disk->published = false;
    disk->slot_enabled = false;
    disk->online = false;
    xhci_free_disk_dma(disk);
}


static
bool xhci_address_device(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u32 port) {
    u32 portsc;
    u8 speed;
    if (!xhci_port_ready(controller, port, &portsc, &speed))
        return false;

    if (disk->protocol_major == USB2_MAJOR && speed != SPEED_FULL && speed != SPEED_HIGH)
        return false;

    const u32 packet = disk->protocol_major == USB3_MAJOR ? EP0_MPS : speed == SPEED_HIGH ? EP0_HS_MPS : EP0_FS_MPS;
    disk->speed_id = speed;
    disk->context_size = controller->context_size;
    disk->ep0_enqueue = 0u;
    disk->ep0_cycle = true;

    u8* input = (u8*)disk->input_context.cpu_address;
    u32* control = (u32*)input;
    u32* slot = (u32*)(input + controller->context_size);
    u32* ep0 = (u32*)(input + (u32)controller->context_size * 2u);
    control[1] = (1u << 0) | (1u << 1);
    slot[0] = ((u32)speed << 20) | (1u << 27);
    slot[1] = port << 16;
    ep0[1] = (3u << 1) | (4u << 3) | (packet << 16);
    ep0[2] = (u32)disk->ep0_ring.dma_address | 1u;
    ep0[3] = (u32)(disk->ep0_ring.dma_address >> 32);
    ep0[4] = 8u;
    xhci_initialize_ring(&disk->ep0_ring);

    amd64_membarier();

    u64* dcbaa = (u64*)controller->dcbaa.cpu_address;
    if (dcbaa[disk->slot_id])
        return false;

    dcbaa[disk->slot_id] = disk->output_context.dma_address;
    disk->published = true;

    amd64_membarier();

    xhci_trb_t command = {0};
    xhci_trb_t completion = {0};
    command.parameter = disk->input_context.dma_address;
    command.control = (TRB_ADDRESS_DEVICE << TRB_TYPE_SHIFT) | ((u32)disk->slot_id << TRB_SLOT_SHIFT);
    if (!xhci_command(controller, &command, &completion) || ((completion.control >> TRB_SLOT_SHIFT) & 0xffu) != disk->slot_id)
        return false;

    amd64_membarier();

    const u32 slot_dw3 = ((volatile u32*)disk->output_context.cpu_address)[3];
    disk->usb_address = (u8)slot_dw3;

    return disk->usb_address && ((slot_dw3 >> 27) & 0x1fu) == 2u;
}

static
u16 xhci_le16(const u8* bytes) {
    return (u16)((u16)bytes[0] | ((u16)bytes[1] << 8));
}

static
u32 xhci_le32(const u8* bytes) {
    return (u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) | ((u32)bytes[3] << 24);
}

static
void xhci_store_le32(u8* bytes, u32 value) {
    bytes[0] = (u8)value;
    bytes[1] = (u8)(value >> 8);
    bytes[2] = (u8)(value >> 16);
    bytes[3] = (u8)(value >> 24);
}

static
u32 xhci_load_be32(const u8* bytes) {
    return ((u32)bytes[0] << 24) | ((u32)bytes[1] << 16) | ((u32)bytes[2] << 8) | bytes[3];
}

static
u64 xhci_load_be64(const u8* bytes) {
    u64 value = 0;
    for (u32 i = 0; i < 8u; ++i)
        value = (value << 8) | bytes[i];

    return value;
}

static
void xhci_store_be32(u8* bytes, u32 value) {
    bytes[0] = (u8)(value >> 24);
    bytes[1] = (u8)(value >> 16);
    bytes[2] = (u8)(value >> 8);
    bytes[3] = (u8)value;
}

static
void xhci_store_be64(u8* bytes, u64 value) {
    for (u32 i = 0; i < 8u; ++i)
        bytes[7u - i] = (u8)(value >> (i * 8u));
}

static
bool xhci_control_transfer(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u8 request_type, u8 request, u16 value, u16 index, u16 length, u32* actual_length) {
    if ((!disk->online && !disk->claimed) || length > CONTROL_BUFFER_BYTES || (length && !(request_type & 0x80u)))
        return false;

    const bool has_data = length != 0u;
    const u32 count = has_data ? 3u : 2u;
    const u32 status_index = count - 1u;

    xhci_trb_t stages[3] = {0};
    stages[0].parameter = (u64)request_type | ((u64)request << 8) | ((u64)value << 16) | ((u64)index << 32) | ((u64)length << 48);
    stages[0].status = 8u;
    stages[0].control = (TRB_SETUP << TRB_TYPE_SHIFT) | TRB_IDT;

    if (has_data)
        stages[0].control |= 3u << 16;

    if (has_data) {
        memzero(disk->ep0_data.cpu_address, CONTROL_BUFFER_BYTES);
        stages[1].parameter = disk->ep0_data.dma_address;
        stages[1].status = length;
        stages[1].control = (TRB_DATA << TRB_TYPE_SHIFT) | TRB_ISP | TRB_IOC | (1u << 16);
    }

    stages[status_index].control = (TRB_STATUS << TRB_TYPE_SHIFT) | TRB_IOC;
    if (!has_data)
        stages[status_index].control |= 1u << 16;

    u32 indices[3] = {0};
    u32 cycles[3] = {0};
    u64 addresses[3] = {0};
    u32 enqueue = disk->ep0_enqueue;
    bool cycle = disk->ep0_cycle;
    bool update_link = false;
    u32 link_control = 0u;

    for (u32 i = 0; i < count; ++i) {
        indices[i] = enqueue;
        cycles[i] = cycle ? TRB_CYCLE : 0u;
        addresses[i] = disk->ep0_ring.dma_address + (u64)enqueue * sizeof(xhci_trb_t);
        if (++enqueue == XHCI_RING_TRB_COUNT - 1u) {
            update_link = true;
            link_control = TRB_LINK | TRB_TOGGLE | cycles[i];
            enqueue = 0u;
            cycle = !cycle;
        }
    }

    volatile xhci_trb_t* ring = (volatile xhci_trb_t*)disk->ep0_ring.cpu_address;
    for (u32 i = 0; i < count; ++i) {
        ring[indices[i]].parameter = stages[i].parameter;
        ring[indices[i]].status = stages[i].status;
        if (i)
            ring[indices[i]].control = stages[i].control | cycles[i];
    }

    if (update_link)
        ring[XHCI_RING_TRB_COUNT - 1u].control = link_control;

    disk->ep0_enqueue = enqueue;
    disk->ep0_cycle = cycle;

    amd64_membarier();

    ring[indices[0]].control = stages[0].control | cycles[0];

    amd64_membarier();

    xhci_write32(controller->doorbells, (u32)disk->slot_id * 4u, 1u);

    bool data_done = !has_data;
    bool status_done = false;
    u32 received = 0u;
    const u64 start = get_local_timer_ticks();
    for (;;) {
        const u32 status = xhci_read32(controller->operational, OP_USBSTS);
        if (status == 0xffffffffu || (status & (STS_HALTED | STS_CNR | STS_HSE | STS_HCE)))
            return false;

        xhci_trb_t event;
        if (xhci_take_event(controller, &event)) {
            const u32 type = (event.control >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK;
            const u32 slot = event.control >> TRB_SLOT_SHIFT;
            const u32 endpoint = (event.control >> TRB_EP_SHIFT) & 0x1fu;

            if (type == TRB_TRANSFER_EVENT && slot == disk->slot_id && endpoint == 1u) {
                const u64 pointer = event.parameter & ~(u64)0x0fu;
                const u32 code = event.status >> 24;
                const u32 residual = event.status & 0x00ffffffu;

                if (event.control & TRB_ISP)
                    return false;

                if (has_data && pointer == addresses[1]) {
                    if ((code != COMPLETION_SUCCESS && code != COMPLETION_SHORT) || residual > length)
                        return false;

                    received = length - residual;
                    data_done = true;
                } else if (pointer == addresses[status_index]) {
                    if (code != COMPLETION_SUCCESS || residual)
                        return false;

                    status_done = true;
                } else if (pointer != addresses[0] || code != COMPLETION_SUCCESS) {
                    return false;
                }

                if (data_done && status_done) {
                    amd64_membarier();

                    if (actual_length)
                        *actual_length = received;

                    return true;
                }
            }
        }

        if (!amd64_irqs_enabled() || get_local_timer_ticks() - start >= TIMEOUT_CONTROL_MS)
            return false;

        amd64_pause();
    }
}

static
bool xhci_evaluate_ep0_packet(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u16 packet) {
    amd64_membarier();

    volatile u32* output = (volatile u32*)((u8*)disk->output_context.cpu_address + controller->context_size);
    if ((output[1] >> 16) == packet)
        return true;

    memzero(disk->input_context.cpu_address, (u64)INPUT_CONTEXT_COUNT * controller->context_size);

    u8* input = (u8*)disk->input_context.cpu_address;
    u32* control = (u32*)input;
    u32* ep0 = (u32*)(input + (u32)controller->context_size * 2u);
    control[1] = 1u << 1;
    for (u32 i = 0; i < controller->context_size / sizeof(u32); ++i)
        ep0[i] = output[i];

    ep0[0] &= ~7u;
    ep0[1] = (ep0[1] & 0x0000ffffu) | ((u32)packet << 16);

    amd64_membarier();

    xhci_trb_t command = {0};
    xhci_trb_t completion = {0};
    command.parameter = disk->input_context.dma_address;
    command.control = (TRB_EVALUATE_CONTEXT << TRB_TYPE_SHIFT) | ((u32)disk->slot_id << TRB_SLOT_SHIFT);
    return xhci_command(controller, &command, &completion) && ((completion.control >> TRB_SLOT_SHIFT) & 0xffu) == disk->slot_id;
}

static
bool xhci_get_device_descriptor(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u8* config_count) {
    u32 actual = 0u;
    u8 packet = 9u;
    if (disk->protocol_major == USB2_MAJOR) {
        packet = EP0_HS_MPS;
        if (disk->speed_id == SPEED_FULL) {
            if (!xhci_control_transfer(controller, disk, 0x80u, 0x06u, 0x0100u, 0u, 8u, &actual) || actual != 8u)
                return false;

            const u8* bytes = (const u8*)disk->ep0_data.cpu_address;
            packet = bytes[7];
            if (bytes[0] != 18u || bytes[1] != 1u || (packet != 8u && packet != 16u && packet != 32u && packet != 64u))
                return false;

            if (!xhci_evaluate_ep0_packet(controller, disk, packet))
                return false;
        }
    }

    if (!xhci_control_transfer(controller, disk, 0x80u, 0x06u, 0x0100u, 0u, 18u, &actual) || actual != 18u)
        return false;

    const u8* bytes = (const u8*)disk->ep0_data.cpu_address;
    if (bytes[0] != 18u || bytes[1] != 1u || bytes[7] != packet || !bytes[17])
        return false;

    *config_count = bytes[17];
    return true;
}

static
bool xhci_bulk_packet_valid(u16 packet, u8 speed, bool usb3) {
    if (usb3)
        return packet == BULK_MPS;

    if (speed == SPEED_HIGH)
        return packet == BULK_HS_MPS;

    return speed == SPEED_FULL && (packet == 8u || packet == 16u || packet == 32u || packet == 64u);
}

static
bool xhci_config_complete(const xhci_bot_config_t* config, u32 endpoints, bool usb3) {
    return endpoints == 2u && config->in.address && config->out.address && (!usb3 || (config->in.companion && config->out.companion));
}

static
bool xhci_parse_bot_config(const u8* bytes, u32 length, u8 speed, bool usb3, xhci_bot_config_t* out) {
    if (!bytes || !out || length < 9u || length > CONTROL_BUFFER_BYTES ||
        bytes[0] != 9u || bytes[1] != DESC_CONFIGURATION || xhci_le16(bytes + 2u) != length)
        return false;

    bool active = false;
    u32 endpoints = 0u;
    i32 pending = -1;
    xhci_bot_config_t candidate = {0};
    for (u32 offset = 9u; offset < length;) {
        if (length - offset < 2u)
            return false;

        const u8* desc = bytes + offset;
        const u32 desc_length = desc[0];
        const u32 type = desc[1];
        if (desc_length < 2u || desc_length > length - offset || (pending >= 0 && type != DESC_SS_COMPANION))
            return false;

        if (type == DESC_INTERFACE) {
            if (desc_length < 9u)
                return false;

            if (active && xhci_config_complete(&candidate, endpoints, usb3)) {
                *out = candidate;
                return true;
            }

            active = desc[3] == 0u && desc[4] == 2u && desc[5] == CLASS_MASS_STORAGE && desc[6] == SUBCLASS_SCSI && desc[7] == PROTOCOL_BOT;
            endpoints = 0u;
            pending = -1;
            candidate = (xhci_bot_config_t){0};

            if (active) {
                candidate.value = bytes[5];
                candidate.interface_number = desc[2];
            }
        } else if (type == DESC_ENDPOINT && active) {
            if (desc_length < 7u || ++endpoints > 2u)
                return false;

            const u8 address = desc[2];
            const u8 number = address & 0x0fu;
            const u16 packet = xhci_le16(desc + 4u);
            if (!number || (desc[3] & 3u) != ENDPOINT_BULK || !xhci_bulk_packet_valid(packet & 0x07ffu, speed, usb3))
                return false;

            xhci_endpoint_desc_t* endpoint = (address & 0x80u) ? &candidate.in : &candidate.out;
            if (endpoint->address)
                return false;

            endpoint->address = address;
            endpoint->dci = (u8)(number * 2u + ((address & 0x80u) ? 1u : 0u));
            endpoint->max_packet_size = packet & 0x07ffu;
            if (usb3)
                pending = (address & 0x80u) ? 1 : 0;
        } else if (type == DESC_SS_COMPANION && active) {
            if (!usb3 || desc_length < 6u || pending < 0 || desc[2] > 15u)
                return false;

            xhci_endpoint_desc_t* endpoint = pending ? &candidate.in : &candidate.out;
            endpoint->max_burst = desc[2];
            endpoint->companion = true;
            pending = -1;
        } else if (type == DESC_CONFIGURATION) {
            return false;
        }

        offset += desc_length;
    }

    if (pending >= 0)
        return false;

    if (active && xhci_config_complete(&candidate, endpoints, usb3)) {
        *out = candidate;
        return true;
    }

    return false;
}

static
bool xhci_find_bot_config(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u8 count, xhci_bot_config_t* out) {
    for (u32 index = 0; index < count; ++index) {
        u32 actual = 0u;
        if (!xhci_control_transfer(controller, disk, 0x80u, 0x06u, (u16)(0x0200u | index), 0u, 9u, &actual) || actual != 9u)
            return false;

        u8 header[9];
        memcpy(header, disk->ep0_data.cpu_address, sizeof(header));
        const u16 total = xhci_le16(header + 2u);

        if (header[0] != 9u || header[1] != DESC_CONFIGURATION || total < 9u || total > CONTROL_BUFFER_BYTES)
            return false;

        if (!xhci_control_transfer(controller, disk, 0x80u, 0x06u, (u16)(0x0200u | index), 0u, total, &actual) || actual != total || !memeq(disk->ep0_data.cpu_address, header, sizeof(header)))
            return false;

        if (xhci_parse_bot_config(disk->ep0_data.cpu_address, total, disk->speed_id, disk->protocol_major == USB3_MAJOR, out))
            return true;
    }

    return false;
}

static
void xhci_init_endpoint(xhci_endpoint_t* endpoint, const xhci_endpoint_desc_t* desc) {
    xhci_initialize_ring(&endpoint->ring);
    endpoint->address = desc->address;
    endpoint->dci = desc->dci;
    endpoint->max_burst = desc->max_burst;
    endpoint->max_packet_size = desc->max_packet_size;
    endpoint->enqueue = 0u;
    endpoint->cycle = true;
    endpoint->configured = false;
    endpoint->poisoned = false;
}

static
bool xhci_allocate_bulk(xhci_driver_ctx_t* controller, xhci_disk_t* disk, const xhci_bot_config_t* config) {
    if (!xhci_dma_alloc(controller, XHCI_RING_BYTES, DMA_PAGE_4K, &disk->bulk_in.ring) ||
        !xhci_dma_alloc(controller, XHCI_RING_BYTES, DMA_PAGE_4K, &disk->bulk_out.ring) ||
        !xhci_dma_alloc(controller, XHCI_MAX_TRANSFER_BYTES, XHCI_MAX_TRANSFER_BYTES, &disk->bulk_in.data) ||
        !xhci_dma_alloc(controller, XHCI_MAX_TRANSFER_BYTES, XHCI_MAX_TRANSFER_BYTES, &disk->bulk_out.data))
        return false;

    xhci_init_endpoint(&disk->bulk_in, &config->in);
    xhci_init_endpoint(&disk->bulk_out, &config->out);

    disk->configuration_value = config->value;
    disk->interface_number = config->interface_number;

    return true;
}

static
void xhci_build_endpoint_context(u32* context, const xhci_endpoint_t* endpoint, bool in) {
    const u32 type = in ? 6u : 2u;
    context[1] = (3u << 1) | (type << 3) | ((u32)endpoint->max_burst << 8) | ((u32)endpoint->max_packet_size << 16);
    context[2] = (u32)endpoint->ring.dma_address | 1u;
    context[3] = (u32)(endpoint->ring.dma_address >> 32);
    context[4] = endpoint->max_packet_size;
}

static
bool xhci_configure_bulk(xhci_driver_ctx_t* controller, xhci_disk_t* disk, const xhci_bot_config_t* config) {
    volatile u32* output_slot = (volatile u32*)disk->output_context.cpu_address;
    const u32 dw0 = output_slot[0];
    const u32 dw1 = output_slot[1];
    const u32 dw2 = output_slot[2];
    const u32 dw3 = output_slot[3];
    if (((dw3 >> 27) & 0x1fu) != 2u || ((dw0 >> 27) & 0x1fu) != 1u)
        return false;

    memzero(disk->input_context.cpu_address, (u64)INPUT_CONTEXT_COUNT * controller->context_size);
    
    u8* input = (u8*)disk->input_context.cpu_address;
    u32* control = (u32*)input;
    u32* slot = (u32*)(input + controller->context_size);
    const u32 highest = disk->bulk_in.dci > disk->bulk_out.dci ? disk->bulk_in.dci : disk->bulk_out.dci;
    control[1] = (1u << 0) | (1u << disk->bulk_in.dci) | (1u << disk->bulk_out.dci);
    
    if (controller->version >= 0x0110u) {
        const u32 hcc2 = xhci_read32((volatile u8*)controller->mmio_region, CAP_HCCPARAMS2);
        if (hcc2 != 0xffffffffu && (hcc2 & (1u << 5)))
            control[7] = config->value | ((u32)config->interface_number << 8);
    }

    slot[0] = (dw0 & 0x07ffffffu) | (highest << 27);
    slot[1] = dw1;
    slot[2] = dw2;
    slot[3] = dw3 & 0x07ffffffu;

    xhci_build_endpoint_context((u32*)(input + ((u32)disk->bulk_in.dci + 1u) * controller->context_size), &disk->bulk_in, true);
    xhci_build_endpoint_context((u32*)(input + ((u32)disk->bulk_out.dci + 1u) * controller->context_size), &disk->bulk_out, false);

    amd64_membarier();

    xhci_trb_t command = {0};
    xhci_trb_t completion = {0};
    command.parameter = disk->input_context.dma_address;
    command.control = (TRB_CONFIGURE_ENDPOINT << TRB_TYPE_SHIFT) | ((u32)disk->slot_id << TRB_SLOT_SHIFT);

    if (!xhci_command(controller, &command, &completion) || ((completion.control >> TRB_SLOT_SHIFT) & 0xffu) != disk->slot_id)
        return false;

    amd64_membarier();

    volatile u8* output = (volatile u8*)disk->output_context.cpu_address;
    volatile u32* in_ep = (volatile u32*)(output + (u32)disk->bulk_in.dci * controller->context_size);
    volatile u32* out_ep = (volatile u32*)(output + (u32)disk->bulk_out.dci * controller->context_size);

    disk->bulk_in.configured = (in_ep[0] & 7u) == 1u;
    disk->bulk_out.configured = (out_ep[0] & 7u) == 1u;

    return disk->bulk_in.configured && disk->bulk_out.configured && ((output_slot[3] >> 27) & 0x1fu) == 3u;
}

static
bool xhci_set_configuration(xhci_driver_ctx_t* controller, xhci_disk_t* disk) {
    u32 actual = 0u;
    if (!xhci_control_transfer(controller, disk, 0x00u, 0x09u, disk->configuration_value, 0u, 0u, &actual) ||
        !xhci_control_transfer(controller, disk, 0x80u, 0x08u, 0u, 0u, 1u, &actual) || actual != 1u)
        return false;

    return ((u8*)disk->ep0_data.cpu_address)[0] == disk->configuration_value;
}

static
bool xhci_bulk_transfer(xhci_driver_ctx_t* controller, xhci_disk_t* disk, xhci_endpoint_t* endpoint, bool in, void* buffer, u32 length) {
    if (!length || length > XHCI_MAX_TRANSFER_BYTES || !buffer || !endpoint->configured || endpoint->poisoned ||
        endpoint->enqueue >= XHCI_RING_TRB_COUNT - 1u || !endpoint->data.cpu_address ||
        ((endpoint->data.dma_address & 0xffffu) + length > 0x10000u))
        return false;

    if (in)
        memzero(endpoint->data.cpu_address, length);
    else
        memcpy(endpoint->data.cpu_address, buffer, length);

    volatile xhci_trb_t* ring = (volatile xhci_trb_t*)endpoint->ring.cpu_address;
    const u32 index = endpoint->enqueue;
    const u32 cycle = endpoint->cycle ? TRB_CYCLE : 0u;
    const u64 address = endpoint->ring.dma_address + (u64)index * sizeof(xhci_trb_t);

    if (index == XHCI_RING_TRB_COUNT - 2u)
        ring[XHCI_RING_TRB_COUNT - 1u].control = TRB_LINK | TRB_TOGGLE | cycle;

    ring[index].parameter = endpoint->data.dma_address;
    ring[index].status = length;
    ring[index].control = (TRB_NORMAL << TRB_TYPE_SHIFT) | TRB_IOC | (in ? TRB_ISP : 0u) | cycle;

    if (++endpoint->enqueue == XHCI_RING_TRB_COUNT - 1u) {
        endpoint->enqueue = 0u;
        endpoint->cycle = !endpoint->cycle;
    }

    amd64_membarier();

    xhci_write32(controller->doorbells, (u32)disk->slot_id * 4u, endpoint->dci);

    const u64 start = get_local_timer_ticks();
    for (;;) {
        const u32 status = xhci_read32(controller->operational, OP_USBSTS);
        if (status == 0xffffffffu || (status & (STS_HALTED | STS_CNR | STS_HSE | STS_HCE)))
            break;

        xhci_trb_t event;
        if (xhci_take_event(controller, &event)) {
            const u32 type = (event.control >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK;
            const u32 slot_id = event.control >> TRB_SLOT_SHIFT;
            const u32 dci = (event.control >> TRB_EP_SHIFT) & 0x1fu;
            if (type == TRB_TRANSFER_EVENT && slot_id == disk->slot_id && dci == endpoint->dci) {
                const u32 code = event.status >> 24;
                const u32 residual = event.status & 0x00ffffffu;
                if (!(event.control & TRB_ISP) && (event.parameter & ~(u64)0x0fu) == address && residual <= length && (code == COMPLETION_SUCCESS || (in && code == COMPLETION_SHORT))) {
                    const u32 received = length - residual;

                    if (in && received)
                        memcpy(buffer, endpoint->data.cpu_address, received);

                    if (received == length)
                        return true;
                }

                break;
            }
        }

        if (!amd64_irqs_enabled() || get_local_timer_ticks() - start >= TIMEOUT_BULK_MS)
            break;

        amd64_pause();
    }

    endpoint->poisoned = true;
    disk->poisoned = true;
    return false;
}

static
bool xhci_bot_command(xhci_driver_ctx_t* controller, xhci_disk_t* disk, const u8* cdb, u8 cdb_length, void* data, u32 length) {
    if (!cdb || !cdb_length || cdb_length > 16u || length > XHCI_MAX_TRANSFER_BYTES ||
        (length && !data) || disk->poisoned || (!disk->online && !disk->claimed))
        return false;

    if (!disk->next_tag)
        disk->next_tag = 1u;

    const u32 tag = disk->next_tag++;

    u8 cbw[BOT_CBW_BYTES] = {0};
    xhci_store_le32(cbw, BOT_CBW_SIGNATURE);
    xhci_store_le32(cbw + 4u, tag);
    xhci_store_le32(cbw + 8u, length);
    cbw[12] = length ? 0x80u : 0u;
    cbw[14] = cdb_length;
    memcpy(cbw + 15u, cdb, cdb_length);

    if (!xhci_bulk_transfer(controller, disk, &disk->bulk_out, false, cbw, sizeof(cbw)))
        return false;

    if (length && !xhci_bulk_transfer(controller, disk, &disk->bulk_in, true, data, length))
        return false;

    u8 csw[BOT_CSW_BYTES] = {0};
    if (!xhci_bulk_transfer(controller, disk, &disk->bulk_in, true, csw, sizeof(csw)) ||
        xhci_le32(csw) != BOT_CSW_SIGNATURE || xhci_le32(csw + 4u) != tag ||
        xhci_le32(csw + 8u) != 0u || csw[12] != 0u) {
        disk->poisoned = true;
        return false;
    }

    return true;
}

static
bool xhci_scsi_inquiry(xhci_driver_ctx_t* controller, xhci_disk_t* disk) {
    u8 cdb[6] = {0};
    u8 data[36] = {0};
    cdb[0] = 0x12u;
    cdb[4] = sizeof(data);
    if (!xhci_bot_command(controller, disk, cdb, sizeof(cdb), data, sizeof(data)) ||
        data[4] < 31u || (data[0] & 0x1fu) || ((data[0] >> 5) & 7u))
        return false;

    for (u32 i = 0; i < 8u; ++i)
        disk->vendor[i] = data[8u + i] >= 0x20u && data[8u + i] <= 0x7eu ? (char)data[8u + i] : '?';

    disk->vendor[8] = 0;
    for (u32 i = 0; i < 16u; ++i)
        disk->product[i] = data[16u + i] >= 0x20u && data[16u + i] <= 0x7eu ? (char)data[16u + i] : '?';

    disk->product[16] = 0;
    for (u32 i = 0; i < 4u; ++i)
        disk->revision[i] = data[32u + i] >= 0x20u && data[32u + i] <= 0x7eu ? (char)data[32u + i] : '?';

    disk->revision[4] = 0;
    return true;
}

static
bool xhci_scsi_capacity(xhci_driver_ctx_t* controller, xhci_disk_t* disk, u64* last_lba, u32* block_size) {
    u8 cdb10[10] = {0};
    u8 data10[8] = {0};
    cdb10[0] = 0x25u;
    if (!xhci_bot_command(controller, disk, cdb10, sizeof(cdb10), data10, sizeof(data10)))
        return false;

    *last_lba = xhci_load_be32(data10);
    *block_size = xhci_load_be32(data10 + 4u);
    if (*last_lba == 0xffffffffu) {
        u8 cdb16[16] = {0};
        u8 data16[32] = {0};
        cdb16[0] = 0x9eu;
        cdb16[1] = 0x10u;
        xhci_store_be32(cdb16 + 10u, sizeof(data16));
        if (!xhci_bot_command(controller, disk, cdb16, sizeof(cdb16), data16, sizeof(data16)))
            return false;

        *last_lba = xhci_load_be64(data16);
        *block_size = xhci_load_be32(data16 + 8u);
    }

    return *last_lba != (u64)-1 && *block_size && *block_size <= XHCI_MAX_TRANSFER_BYTES;
}

static
bool xhci_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer) {
    if (!block || !block->private_data)
        return false;

    xhci_disk_t* disk = (xhci_disk_t*)block->private_data;
    xhci_driver_ctx_t* controller = disk->controller;
    if (block != &disk->block || !controller || !count || !buffer || !block->logical_block_size ||
        lba >= block->block_count || (u64)count > block->block_count - lba ||
        (u64)count * block->logical_block_size > (u64)-1 - (u64)buffer || !amd64_irqs_enabled())
        return false;

    xhci_lock(controller);

    if (!controller->ready || controller->failed || !disk->online) {
        xhci_unlock(controller);
        return false;
    }

    u32 portsc;
    if (!xhci_port_status(controller, disk->port_id, &portsc) || !(portsc & PORT_CCS)) {
        xhci_cleanup_disk(controller, disk);
        xhci_unlock(controller);
        return false;
    }

    if (disk->poisoned) {
        xhci_unlock(controller);
        return false;
    }

    u32 max_chunk = XHCI_MAX_TRANSFER_BYTES / block->logical_block_size;
    if (!max_chunk) {
        xhci_unlock(controller);
        return false;
    }

    u8* destination = (u8*)buffer;
    u32 remaining = count;
    bool ok = true;
    while (remaining) {
        u32 chunk = remaining < max_chunk ? remaining : max_chunk;
        if (chunk > 65535u)
            chunk = 65535u;

        const u32 bytes = chunk * block->logical_block_size;
        u8 cdb[16] = {0};
        u8 cdb_length;
        const bool read10 = lba <= 0xffffffffu && (u64)chunk - 1u <= 0xffffffffu - lba;
        if (read10) {
            cdb[0] = 0x28u;
            xhci_store_be32(cdb + 2u, (u32)lba);
            cdb[7] = (u8)(chunk >> 8);
            cdb[8] = (u8)chunk;
            cdb_length = 10u;
        } else {
            cdb[0] = 0x88u;
            xhci_store_be64(cdb + 2u, lba);
            xhci_store_be32(cdb + 10u, chunk);
            cdb_length = 16u;
        }

        if (!xhci_bot_command(controller, disk, cdb, cdb_length, destination, bytes)) {
            ok = false;
            break;
        }

        destination += bytes;
        lba += chunk;
        remaining -= chunk;
    }

    xhci_unlock(controller);
    return ok;
}

static const block_vtable_t xhci_block_vtable = {
    .read_blocks = xhci_read_blocks
};

static
bool xhci_disk_init_locked(xhci_driver_ctx_t* controller, u8 port, xhci_disk_t* disk) {
    xhci_protocol_t protocol = {0};
    u32 portsc;
    u8 speed;
    if (!xhci_find_protocol(controller, port, &protocol) || (protocol.major != USB2_MAJOR && protocol.major != USB3_MAJOR))
        return false;

    if (protocol.major == USB2_MAJOR && !xhci_reset_usb2_port(controller, port))
        return false;

    if (!xhci_port_ready(controller, port, &portsc, &speed))
        return false;

    disk->controller = controller;
    disk->port_id = port;
    disk->protocol_major = protocol.major;
    disk->claimed = true;
    xhci_link_disk(controller, disk);

    if (!xhci_enable_slot(controller, &protocol, &disk->slot_id))
        return false;

    disk->slot_enabled = true;

    bool ok = xhci_allocate_disk_dma(controller, disk) &&
              xhci_address_device(controller, disk, port);

    u8 config_count = 0u;
    xhci_bot_config_t config = {0};
    if (ok)
        ok = xhci_get_device_descriptor(controller, disk, &config_count) &&
             xhci_find_bot_config(controller, disk, config_count, &config) &&
             xhci_allocate_bulk(controller, disk, &config) &&
             xhci_configure_bulk(controller, disk, &config) &&
             xhci_set_configuration(controller, disk) &&
             xhci_scsi_inquiry(controller, disk);

    u64 last_lba = 0u;
    u32 block_size = 0u;
    if (ok)
        ok = xhci_scsi_capacity(controller, disk, &last_lba, &block_size) && block_size && last_lba != (u64)-1 && last_lba + 1u <= (u64)-1 / block_size;

    if (ok)
        ok = block_device_init(&disk->block, block_size, last_lba + 1u, &xhci_block_vtable, disk);

    if (!ok) {
        xhci_cleanup_disk(controller, disk);
        return false;
    }

    disk->online = true;
    return true;
}

static
void xhci_service_interrupt(xhci_driver_ctx_t* controller) {
    if (!controller->ready)
        return;

    if (!xhci_try_lock(controller)) {
        atomic_store32(&controller->irq_pending, 1u);
        return;
    }

    xhci_trb_t event;
    while (xhci_take_event(controller, &event)) {
        if (((event.control >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_PORT_CHANGE) {
            const u32 port = (u32)(event.parameter >> 24) & 0xffu;
            u32 status;
            if (port && port <= controller->max_ports && xhci_port_status(controller, port, &status))
                xhci_clear_port_changes(controller, port, status);
        }
    }

    for (xhci_disk_t* disk = controller->disks; disk; disk = disk->next) {
        if (!disk->online)
            continue;

        u32 status;
        if (!xhci_port_status(controller, disk->port_id, &status) || !(status & PORT_CCS))
            xhci_cleanup_disk(controller, disk);

        if (!controller->ready)
            break;
    }

    if (controller->ready && controller->intx_enabled) {
        volatile u8* intr = controller->runtime + 0x20u;
        xhci_write32(controller->operational, OP_USBSTS, STS_EINT);
        xhci_write32(intr, RT_IMAN, IMAN_IE | IMAN_IP);
    }

    xhci_unlock(controller);
}

static
void xhci_interrupt_handler(void* context) {
    xhci_driver_ctx_t* controller = (xhci_driver_ctx_t*)context;
    if (!controller || !controller->operational || !controller->runtime)
        return;

    volatile u8* intr = controller->runtime + 0x20u;
    const u32 iman = xhci_read32(intr, RT_IMAN);
    const u32 status = xhci_read32(controller->operational, OP_USBSTS);

    if ((iman & IMAN_IP) || (status & STS_EINT)) {
        atomic_store32(&controller->irq_pending, 1u);
        xhci_write32(controller->operational, OP_USBSTS, STS_EINT);
        xhci_write32(intr, RT_IMAN, IMAN_IP);
    }
}

static
i64 xhci_interrupt_worker_entry(void*) {
    for (;;) {
        for (xhci_driver_ctx_t* controller = xhci_controllers; controller; controller = controller->next)
            if (atomic_xchg32(&controller->irq_pending, 0u))
                xhci_service_interrupt(controller);

        cpu_idle();
    }

    return -1;
}

static
bool xhci_setup_intx(xhci_driver_ctx_t* controller) {
    const u8 msi = pci_find_capability(&controller->pci, PCI_CAP_ID_MSI);
    const u8 msix = pci_find_capability(&controller->pci, PCI_CAP_ID_MSIX);
    if ((msi && (pci_config_read(&controller->pci, msi) & PCI_MSI_ENABLE)) || (msix && (pci_config_read(&controller->pci, msix) & PCI_MSIX_ENABLE))) {
        controller->msi_active = true;
        (void)pci_modify_command(&controller->pci, 0u, PCI_CMD_INTX_DISABLE);
        return false;
    }

    const u32 line_pin = pci_config_read(&controller->pci, PCI_CONFIG_IRQ_LINE);
    const u32 line = line_pin & 0xffu;
    const u32 pin = (line_pin >> 8) & 0xffu;
    if (!pin || pin > 4u || line == 0xffu)
        return false;

    const irq_route_t route = amd64_isa_irq_route(line);
    interrupt_handler_t handler = { .handler = xhci_interrupt_handler, .context = controller };

    controller->irq_index = cpu_bind_interrupt(route.gsi, route.flags, handler);

    if (controller->irq_index == (u64)-1 || !pci_modify_command(&controller->pci, PCI_CMD_INTX_DISABLE, 0u))
        return false;

    controller->irq_gsi = route.gsi;

    if (!xhci_worker_started) {
        if (!vthread_create_kernel(nullptr, xhci_interrupt_worker_entry, &xhci_worker, nullptr)) {
            (void)cpu_unbind_interrupt(route.gsi, controller->irq_index);
            (void)pci_modify_command(&controller->pci, 0u, PCI_CMD_INTX_DISABLE);
            return false;
        }

        xhci_worker.kernel_stack_base = xhci_worker.stack_base;
        xhci_worker.kernel_stack_top = xhci_worker.stack_top;
        if (!vthread_enqueue(&xhci_worker)) {
            (void)cpu_unbind_interrupt(route.gsi, controller->irq_index);
            (void)pci_modify_command(&controller->pci, 0u, PCI_CMD_INTX_DISABLE);
            return false;
        }

        xhci_worker_started = true;
    }

    volatile u8* intr = controller->runtime + 0x20u;
    xhci_write32(intr, RT_IMAN, IMAN_IE | IMAN_IP);

    const u32 command = xhci_read32(controller->operational, OP_USBCMD);
    xhci_write32(controller->operational, OP_USBCMD, command | CMD_INTE);

    controller->intx_enabled = true;

    return true;
}

bool is_xhci_device(const pci_device_t* device) {
    return device && device->class_info.class_code == PCI_CLASS_SERIAL_BUS && device->class_info.sub_class == PCI_SUBCLASS_USB && device->class_info.prog_if == PCI_PROGIF_XHCI;
}

bool xhci_controller_init(const pci_device_t* pci, xhci_driver_ctx_t* controller) {
    if (!controller || !is_xhci_device(pci) || !amd64_irqs_enabled())
        return false;

    memzero(controller, sizeof(xhci_driver_ctx_t));
    controller->pci = *pci;
    u64 bar_address = 0u;
    u64 bar_size = 0u;

    bool initialized = pci_probe_mem_bar(pci, 0u, &bar_address, &bar_size) && pci_modify_command(pci, PCI_CMD_INTX_DISABLE, PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING);
    if (initialized) {
        controller->mmio_size = bar_size;
        controller->mmio_region = kmmio_map((void*)bar_address, bar_size);
        initialized = controller->mmio_region && xhci_read_capabilities(controller) &&
                      xhci_reset(controller) && xhci_allocate_controller_dma(controller) &&
                      xhci_setup_rings(controller) && xhci_start(controller);
    }

    if (!initialized) {
        if (controller->operational) {
            const u32 command = xhci_read32(controller->operational, OP_USBCMD);
            if (command != 0xffffffffu)
                xhci_write32(controller->operational, OP_USBCMD, command & ~CMD_RUN);

            if (xhci_wait_bits(controller, OP_USBSTS, STS_HALTED, STS_HALTED, TIMEOUT_COMMAND_MS))
                xhci_free_controller_dma(controller);

        } else {
            xhci_free_controller_dma(controller);
        }

        if (controller->mmio_region)
            kmmio_unmap(controller->mmio_region);

        controller->mmio_region = nullptr;
        controller->ready = false;
        (void)pci_modify_command(pci, PCI_CMD_BUS_MASTERING | PCI_CMD_MMIO, 0u);
        return false;
    }

    controller->ready = true;
    controller->next = xhci_controllers;
    xhci_controllers = controller;
    (void)xhci_setup_intx(controller);
    return true;
}

bool xhci_disk_init(xhci_driver_ctx_t* controller, u8 port, xhci_disk_t* disk) {
    if (!controller || !disk || !controller->ready || controller->failed || disk->controller || disk->block.vtable || !amd64_irqs_enabled())
        return false;

    xhci_lock(controller);
    memzero(disk, sizeof(xhci_disk_t));
    const bool ok = xhci_disk_init_locked(controller, port, disk);
    xhci_unlock(controller);
    return ok;
}