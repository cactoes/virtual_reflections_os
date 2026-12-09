#include "driver/e1000.h"
#include "memory/generic.h"
#include "processor/amd64_cpu.h"
#include "processor/amd64_apic.h"
#include "libmem.h"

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

    if (ctx->mmio_region)
        kmmio_unmap(ctx->mmio_region);
}

static
bool e1000_read_mac(e1000_device_ctx_t* ctx) {
    const u32 ral = e1000_read_reg(ctx, E1000_RAL0);
    const u32 rah = e1000_read_reg(ctx, E1000_RAH0);

    if (!(rah & E1000_RAH_AV) || ral == ((u32)-1))
        return false;

    ctx->mac[0] = (u8)(ral >> 0);
    ctx->mac[1] = (u8)(ral >> 8);
    ctx->mac[2] = (u8)(ral >> 16);
    ctx->mac[3] = (u8)(ral >> 24);
    ctx->mac[4] = (u8)(rah >> 0);
    ctx->mac[5] = (u8)(rah >> 8);

    return true;
}

static
void e1000_mask_interrupts(e1000_device_ctx_t* ctx) {
    e1000_write_reg(ctx, E1000_IMC, 0xffffffffu);
    (void)e1000_read_reg(ctx, E1000_ICR);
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

    amd64_membarier();

    u32 rctl = E1000_RCTL_EN | E1000_RCTL_BAM | E1000_RCTL_SECRC | E1000_RCTL_SZ_2048;
    e1000_write_reg(ctx, E1000_RCTL, rctl);

    return true;
}

void e1000_interrupt_handler() {
    // TODO @since 09/12/2026 -- 21:19
    // actual packet handling
    // pass context specified in the bind
}

bool e1000_init(const pci_device_t* device, e1000_device_ctx_t* ctx) {
    memzero(ctx, sizeof(e1000_device_ctx_t));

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

    // ignore eeprom for now

    if (!e1000_read_mac(ctx)) {
        e1000_cleanup(ctx);
        return false;
    }

    e1000_setup_link(ctx);
    e1000_clear_mta(ctx);

    // TODO @since 09/12/2026 -- 21:19
    // better handling here
    // transmit buffers

    const u32 irq = pci_config_read(device, PCI_CONFIG_IRQ_LINE) & 0xffu;
    irq_route_t route = amd64_isa_irq_route(irq);
    cpu_bind_interrupt(route.gsi, route.flags, e1000_interrupt_handler);

    if (!e1000_receive_init(ctx)) {
        e1000_cleanup(ctx);
        return false;
    }

    e1000_read_reg(ctx, E1000_ICR);
    u32 interrupt_mask = E1000_IMS_RXT0 | E1000_IMS_RXDMT0 | E1000_IMS_RXSEQ | E1000_IMS_LSC;
    e1000_write_reg(ctx, E1000_IMS, interrupt_mask);

    return true;
}

bool is_e1000_device(const pci_device_t* device) {
    return device->vendor_device_id.vendor_id == E1000_VENDOR_ID &&
           device->vendor_device_id.device_id == E1000_DEVICE_ID &&
           device->class_info.class_code == E1000_CLASS_CODE &&
           device->class_info.sub_class == E1000_SUB_CLASS;
}