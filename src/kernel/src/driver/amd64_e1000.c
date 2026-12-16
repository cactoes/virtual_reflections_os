#include "driver/e1000.h"
#include "memory/generic.h"
#include "processor/amd64_cpu.h"
#include "processor/amd64_apic.h"
#include "libmem.h"
#include "libatomic.h"

static
const network_device_vtable_t vtable = {
    .packet_ready = e1000_packet_ready,
    .consume_single_packet = e1000_consume_single_packet,
    .send_single_packet = e1000_send_single_packet
};

static
void e1000_write_reg(e1000_device_ctx_t* ctx, u32 offset, u32 value) {
    *((volatile u32*)((u8*)ctx->mmio_region + offset)) = value;
}

static
u32 e1000_read_reg(e1000_device_ctx_t* ctx, u32 offset) {
    return *((volatile u32*)((u8*)ctx->mmio_region + offset));
}

static
void e1000_cleanup(e1000_device_ctx_t* ctx) {
    if (!ctx)
        return;

    if (ctx->device)
        pci_modify_command(ctx->device, PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING, 0);

    kdma_free(&ctx->dma_buffer_rdesc_array);
    kdma_free(&ctx->dma_buffer_rdesc_buffer_array);
    kdma_free(&ctx->dma_buffer_tdesc_array);
    kdma_free(&ctx->dma_buffer_tdesc_buffer_array);

    if (ctx->mmio_region)
        kmmio_unmap(ctx->mmio_region);
}

static
bool e1000_read_mac(e1000_device_ctx_t* ctx, u8 mac[6]) {
    const u32 ral = e1000_read_reg(ctx, E1000_RAL0);
    const u32 rah = e1000_read_reg(ctx, E1000_RAH0);

    if (!(rah & E1000_RAH_AV) || ral == ((u32)-1))
        return false;

    mac[0] = (u8)(ral >> 0);
    mac[1] = (u8)(ral >> 8);
    mac[2] = (u8)(ral >> 16);
    mac[3] = (u8)(ral >> 24);
    mac[4] = (u8)(rah >> 0);
    mac[5] = (u8)(rah >> 8);

    return true;
}

static
void e1000_mask_interrupts(e1000_device_ctx_t* ctx) {
    e1000_write_reg(ctx, E1000_IMC, 0xffffffffu);
    (void)e1000_read_reg(ctx, E1000_ICR);
}

static
void e1000_unmask_interrupts(e1000_device_ctx_t* ctx) {
    (void)e1000_read_reg(ctx, E1000_ICR);
    e1000_write_reg(ctx, E1000_IMS, E1000_IMS_RXT0 | E1000_IMS_RXDMT0 | E1000_IMS_LSC);
}

static
void e1000_setup_link(e1000_device_ctx_t* ctx) {
    u32 ctrl = e1000_read_reg(ctx, E1000_CTRL);
    ctrl |= E1000_CTRL_SLU | E1000_CTRL_ASDE;
    ctrl &= ~(E1000_CTRL_LRST | E1000_CTRL_PHY_RST | E1000_CTRL_ILOS);
    e1000_write_reg(ctx, E1000_CTRL, ctrl);
}

static
void e1000_clear_mta(e1000_device_ctx_t* ctx) {
    for (u32 i = 0; i < 128; i++)
        e1000_write_reg(ctx, E1000_MTA + i * 4u, 0);
}

static
bool e1000_receive_init(e1000_device_ctx_t* ctx) {
    if (!kdma_alloc(E1000_RECEIVE_DESC_COUNT * sizeof(e1000_rdesc_t), 16, &ctx->dma_buffer_rdesc_array))
        return false;

    if (!kdma_alloc(E1000_RECEIVE_DESC_COUNT * E1000_BUFFER_SIZE, 16, &ctx->dma_buffer_rdesc_buffer_array)) {
        kdma_free(&ctx->dma_buffer_rdesc_array);
        return false;
    }

    e1000_rdesc_t* ring = (e1000_rdesc_t*)ctx->dma_buffer_rdesc_array.cpu_address;
    const u64 buffers_dma = (u64)ctx->dma_buffer_rdesc_buffer_array.dma_address;

    for (u64 i = 0; i < E1000_RECEIVE_DESC_COUNT; i++) {
        memzero(&ring[i], sizeof(e1000_rdesc_t));
        ring[i].buffer_addr = buffers_dma + i * E1000_BUFFER_SIZE;
    }

    const u64 ring_dma = ctx->dma_buffer_rdesc_array.dma_address;

    e1000_write_reg(ctx, E1000_RDBAL, (u32)ring_dma);
    e1000_write_reg(ctx, E1000_RDBAH, (u32)(ring_dma >> 32));
    e1000_write_reg(ctx, E1000_RDLEN, E1000_RECEIVE_DESC_COUNT * sizeof(e1000_rdesc_t));
    e1000_write_reg(ctx, E1000_RDH, 0);
    e1000_write_reg(ctx, E1000_RDT, E1000_RECEIVE_DESC_COUNT - 1);

    ctx->rx_tail = 0;
    ctx->rx_ready = false;

    amd64_membarier();

    u32 rctl = E1000_RCTL_EN | E1000_RCTL_BAM | E1000_RCTL_SECRC | E1000_RCTL_SZ_2048;
    e1000_write_reg(ctx, E1000_RCTL, rctl);

    return true;
}

static
bool e1000_transmit_init(e1000_device_ctx_t* ctx) {
    if (!kdma_alloc(E1000_TRANSMIT_DESC_COUNT * sizeof(e1000_tdesc_t), 16, &ctx->dma_buffer_tdesc_array))
        return false;

    if (!kdma_alloc(E1000_TRANSMIT_DESC_COUNT * E1000_BUFFER_SIZE, 16, &ctx->dma_buffer_tdesc_buffer_array)) {
        kdma_free(&ctx->dma_buffer_tdesc_array);
        return false;
    }

    e1000_tdesc_t* ring = (e1000_tdesc_t*)ctx->dma_buffer_tdesc_array.cpu_address;
    const u64 buffers_dma = (u64)ctx->dma_buffer_tdesc_buffer_array.dma_address;

    for (u64 i = 0; i < E1000_TRANSMIT_DESC_COUNT; i++) {
        memzero(&ring[i], sizeof(e1000_tdesc_t));
        ring[i].buffer_addr = buffers_dma + i * E1000_BUFFER_SIZE;
    }

    const u64 ring_dma = ctx->dma_buffer_tdesc_array.dma_address;

    e1000_write_reg(ctx, E1000_TDBAL, (u32)ring_dma);
    e1000_write_reg(ctx, E1000_TDBAH, (u32)(ring_dma >> 32));
    e1000_write_reg(ctx, E1000_TDLEN, E1000_TRANSMIT_DESC_COUNT * sizeof(e1000_tdesc_t));
    e1000_write_reg(ctx, E1000_TDH, 0);
    e1000_write_reg(ctx, E1000_TDT, 0);
    e1000_write_reg(ctx, E1000_TIPG, E1000_TIPG_DEFAULT);

    ctx->tx_tail = 0;

    amd64_membarier();

    u32 tctl = E1000_TCTL_EN | E1000_TCTL_PSP | (0x0f << E1000_TCTL_CT_SHIFT) | (0x40 << E1000_TCTL_COLD_SHIFT);
    e1000_write_reg(ctx, E1000_TCTL, tctl);

    return true;
}

void e1000_interrupt_handler(void* context) {
    network_device_t* device = (network_device_t*)context;
    if (!device)
        return;

    e1000_device_ctx_t* ctx = (e1000_device_ctx_t*)device->ctx;

    const u32 icr = e1000_read_reg(ctx, E1000_ICR);
    if (icr == 0)
        return;

    if (icr & (E1000_IMS_RXT0 | E1000_IMS_RXDMT0))
        atomic_store64((u64*)&ctx->rx_ready, 1);

    if (icr & E1000_IMS_LSC) {
        const u32 status = e1000_read_reg(ctx, E1000_STATUS);
        atomic_store64((u64*)&device->link_up, (status & E1000_STATUS_LU) != 0);
    }
}

static
bool e1000_bind_interrupt(network_device_t* network_device, e1000_device_ctx_t* ctx) {
    const u32 line_pin = pci_config_read(ctx->device, PCI_CONFIG_IRQ_LINE);

    const u32 irq_line = line_pin & 0xffu;
    const u32 irq_pin = (line_pin >> 8) & 0xffu;

    if (irq_pin < 1u || irq_pin > 4u || irq_line == 0xffu || irq_line > 15u)
        return false;

    irq_route_t route = amd64_isa_irq_route(irq_line);

    interrupt_handler_t handler_ctx;
    handler_ctx.handler = e1000_interrupt_handler;
    handler_ctx.context = network_device;

    u64 index = cpu_bind_interrupt(route.gsi, route.flags, handler_ctx);
    if (index == (u64)-1)
        return false;

    ctx->intx_line = route.gsi;
    ctx->intx_index = index;

    return true;
}

bool e1000_init(const pci_device_t* device, network_device_t* network_device) {
    e1000_device_ctx_t* ctx = (e1000_device_ctx_t*)kalloc(sizeof(e1000_device_ctx_t));
    if (!ctx)
        return false;
    memzero(ctx, sizeof(e1000_device_ctx_t));

    network_device->ctx = ctx;
    network_device->vtable = &vtable;

    if (!is_e1000_device(device))
        return false;

    u64 bar_address, bar_size;
    if (!pci_probe_mem_bar(device, 0, &bar_address, &bar_size))
        return false;

    if (!pci_modify_command(device, 0, PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING))
        return false;

    ctx->mmio_region = kmmio_map((void*)bar_address, bar_size);
    if (!ctx->mmio_region)
        return false;

    ctx->device = device;
    network_device->link_up = false;

    e1000_mask_interrupts(ctx);
    e1000_write_reg(ctx, E1000_RCTL, 0);
    e1000_write_reg(ctx, E1000_TCTL, 0);
    (void)e1000_read_reg(ctx, E1000_STATUS);

    e1000_write_reg(ctx, E1000_CTRL, E1000_CTRL_RST);
    u64 timeout = 10000000u;
    while ((e1000_read_reg(ctx, E1000_CTRL) & E1000_CTRL_RST) && --timeout)
        amd64_pause();

    if (!timeout) {
        e1000_cleanup(ctx);
        return false;
    }

    e1000_mask_interrupts(ctx);

    if (e1000_read_reg(ctx, E1000_STATUS) == ((u32)-1)) {
        e1000_cleanup(ctx);
        return false;
    }

    if (!e1000_read_mac(ctx, network_device->mac)) {
        e1000_cleanup(ctx);
        return false;
    }

    e1000_setup_link(ctx);
    e1000_clear_mta(ctx);

    if (!e1000_receive_init(ctx)) {
        e1000_cleanup(ctx);
        return false;
    }

    if (!e1000_transmit_init(ctx)) {
        e1000_cleanup(ctx);
        return false;
    }

    if (!e1000_bind_interrupt(network_device, ctx)) {
        e1000_cleanup(ctx);
        return false;
    }

    e1000_unmask_interrupts(ctx);

    return true;
}

bool is_e1000_device(const pci_device_t* device) {
    return device->vendor_device_id.vendor_id == E1000_VENDOR_ID &&
           device->vendor_device_id.device_id == E1000_DEVICE_ID &&
           device->class_info.class_code == E1000_CLASS_CODE &&
           device->class_info.sub_class == E1000_SUB_CLASS;
}

bool e1000_consume_single_packet(void* ctx, u8** data, u64* size) {
    e1000_device_ctx_t* device_ctx = (e1000_device_ctx_t*)ctx;
    volatile e1000_rdesc_t* ring = (volatile e1000_rdesc_t*)device_ctx->dma_buffer_rdesc_array.cpu_address;

    const u32 index = (u32)device_ctx->rx_tail;
    volatile e1000_rdesc_t* desc = &ring[index];

    if ((desc->status & E1000_RDESC_STATUS_DONE) == 0) {
        atomic_store64((u64*)&device_ctx->rx_ready, 0);
        amd64_membarier();

        if ((desc->status & E1000_RDESC_STATUS_DONE) == 0)
            return false;
    }

    amd64_membarier();

    const u8 status = desc->status;
    const u8 errors = desc->errors;
    const u64 length = desc->length;
    u8* out_buffer = nullptr;

    if ((status & E1000_RDESC_STATUS_EOP) && errors == 0 && length > 0 && length <= E1000_BUFFER_SIZE) {
        u8* packet = (u8*)device_ctx->dma_buffer_rdesc_buffer_array.cpu_address + ((u64)index * E1000_BUFFER_SIZE);

        out_buffer = (u8*)kalloc(length);
        if (out_buffer)
            memcpy(out_buffer, packet, length);
    }

    desc->length = 0;
    desc->errors = 0;
    desc->status = 0;
    amd64_membarier();

    device_ctx->rx_tail = (index + 1u) % E1000_RECEIVE_DESC_COUNT;
    e1000_write_reg(device_ctx, E1000_RDT, index);

    *data = out_buffer;
    *size = out_buffer ? length : 0;
    return true;
}

bool e1000_packet_ready(void* ctx) {
    e1000_device_ctx_t* device_ctx = (e1000_device_ctx_t*)ctx;
    return atomic_fetch64((u64*)&device_ctx->rx_ready);
}

bool e1000_send_single_packet(void* ctx, u8* data, u64 size) {
    if (size == 0 || size > E1000_BUFFER_SIZE)
        return false;

    e1000_device_ctx_t* device_ctx = (e1000_device_ctx_t*)ctx;

    u8* buffers = (u8*)device_ctx->dma_buffer_tdesc_buffer_array.cpu_address;
    volatile e1000_tdesc_t* ring = (volatile e1000_tdesc_t*)device_ctx->dma_buffer_tdesc_array.cpu_address;

    const u32 tail = device_ctx->tx_tail;
    if (tail >= E1000_TRANSMIT_DESC_COUNT)
        return false;

    const u32 next_tail = (tail + 1u) % E1000_TRANSMIT_DESC_COUNT;
    const u32 head = e1000_read_reg(device_ctx, E1000_TDH);

    if (head >= E1000_TRANSMIT_DESC_COUNT || next_tail == head)
        return false;

    u8* buffer_out = buffers + ((u64)tail * E1000_BUFFER_SIZE);
    memcpy(buffer_out, data, size);

    volatile e1000_tdesc_t* desc = &ring[tail];
    desc->length = (u16)size;
    desc->cso = 0;
    desc->cmd = E1000_CMD_EOP | E1000_CMD_IFCS | E1000_CMD_RS;
    desc->status = 0;
    desc->css = 0;
    desc->special = 0;

    device_ctx->tx_tail = next_tail;
    amd64_membarier();
    e1000_write_reg(device_ctx, E1000_TDT, next_tail);

    return true;
}