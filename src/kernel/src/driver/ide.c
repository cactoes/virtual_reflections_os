#include "driver/ide.h"
#include "libmem.h"
#include "processor/amd64_port.h"
#include "processor/amd64_cpu.h"
#include "processor/amd64_pit.h"
#include "processor/cpu_direct.h"
#include "timer.h"

static
bool timeout_start(ide_timeout_t* timeout) {
    cpu_t* cpu = get_current_cpu();
    if (!cpu || !(amd64_read_rflags() & AMD64_RFLAGS_IF))
        return false;

    timeout->cpu_id = cpu->id;
    timeout->start = get_local_timer_ticks();
    return true;
}

static
bool timeout_expired(const ide_timeout_t* timeout) {
    cpu_t* cpu = get_current_cpu();
    return !cpu || cpu->id != timeout->cpu_id || !(amd64_read_rflags() & AMD64_RFLAGS_IF) || get_local_timer_ticks() - timeout->start >= IDE_COMMAND_TIMEOUT_MS;
}

static
bool channel_failed(ide_channel_t* channel) {
    channel->failed = true;
    return false;
}

static
void settle(ide_channel_t* channel) {
    for (u32 i = 0; i < 4u; i++)
        (void)amd64_in_port8(channel->control_port);
}

static
bool wait_status(ide_channel_t* channel, const ide_timeout_t* timeout, u8 required, u8 clear, bool reject_errors, u8* result) {
    for (;;) {
        if (timeout_expired(timeout))
            return channel_failed(channel);

        const u8 status = amd64_in_port8(channel->control_port);
        if (!status || status == 0xffu)
            return false;

        if (!(status & IDE_STATUS_BSY)) {
            if (reject_errors && (status & (IDE_STATUS_ERR | IDE_STATUS_DF)))
                return false;

            if ((status & required) == required && !(status & clear)) {
                *result = status;
                return true;
            }
        }
        amd64_pause();
    }
}

static
bool select_device(ide_device_t* disk, u8 head, const ide_timeout_t* timeout) {
    ide_channel_t* channel = disk->channel;
    u8 status = amd64_in_port8(channel->control_port);
    if (status && status != 0xffu) {
        if (!wait_status(channel, timeout, 0, 0, false, &status))
            return false;

        if (status & IDE_STATUS_DRQ)
            return channel_failed(channel);
    }

    amd64_out_port8(channel->io_base + IDE_REG_DEVICE, (u8)(IDE_DEVICE_BASE | (disk->drive << 4) | head));
    settle(channel);
    return true;
}

static
void identify_string(char* out, const u16* words, u32 count) {
    for (u32 i = 0; i < count; i++) {
        out[i * 2u] = (char)(words[i] >> 8);
        out[i * 2u + 1u] = (char)words[i];
    }

    u32 length = count * 2u;
    out[length] = '\0';
    while (length && (out[length - 1u] == ' ' || !out[length - 1u]))
        out[--length] = '\0';
}

static
bool identify(ide_device_t* disk, u16* words) {
    ide_timeout_t timeout;
    if (!timeout_start(&timeout) || !select_device(disk, 0, &timeout))
        return false;

    ide_channel_t* channel = disk->channel;
    const u16 io = channel->io_base;
    amd64_out_port8(io + IDE_REG_SECTOR_COUNT, 0);
    amd64_out_port8(io + IDE_REG_LBA_LOW, 0);
    amd64_out_port8(io + IDE_REG_LBA_MID, 0);
    amd64_out_port8(io + IDE_REG_LBA_HIGH, 0);
    amd64_out_port8(io + IDE_REG_STATUS_COMMAND, IDE_CMD_IDENTIFY);
    settle(channel);

    u8 status;
    if (!wait_status(channel, &timeout, 0, 0, false, &status))
        return false;

    const u8 mid = amd64_in_port8(io + IDE_REG_LBA_MID);
    const u8 high = amd64_in_port8(io + IDE_REG_LBA_HIGH);
    disk->is_atapi = (mid == 0x14u && high == 0xebu) || (mid == 0x69u && high == 0x96u);
    if (disk->is_atapi) {
        amd64_out_port8(io + IDE_REG_STATUS_COMMAND, IDE_CMD_IDENTIFY_PACKET);
        settle(channel);
    }

    if (!wait_status(channel, &timeout, IDE_STATUS_DRQ, 0, true, &status))
        return false;

    for (u32 i = 0; i < 256u; i++)
        words[i] = amd64_in_port16(io + IDE_REG_DATA);

    settle(channel);
    if (!wait_status(channel, &timeout, 0, IDE_STATUS_DRQ, true, &status))
        return false;

    (void)amd64_in_port8(io + IDE_REG_STATUS_COMMAND);
    return true;
}

static
bool ata_capacity(ide_device_t* disk, const u16* words, u32* block_bytes, u64* blocks) {
    if ((words[0] & 0x8000u) || !(words[49] & (1u << 9)))
        return false;

    disk->lba48 = (words[83] & 0xc000u) == 0x4000u && (words[83] & (1u << 10));
    if (disk->lba48) {
        *blocks = (u64)words[100] | ((u64)words[101] << 16) | ((u64)words[102] << 32) | ((u64)words[103] << 48);
        if (!*blocks || *blocks > (1ull << 48))
            return false;
    } else {
        *blocks = (u32)words[60] | ((u32)words[61] << 16);
        if (!*blocks || *blocks > (1ull << 28))
            return false;
    }

    *block_bytes = 512;
    if ((words[106] & 0xc000u) == 0x4000u && (words[106] & (1u << 12))) {
        const u32 logical_words = (u32)words[117] | ((u32)words[118] << 16);
        if (logical_words <= 256u || logical_words > IDE_ATA_MAX_BLOCK_BYTES / 2u)
            return false;

        *block_bytes = logical_words * 2u;
    }
    return true;
}

static
u32 read_be32(const u8* p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static
ide_packet_result_t atapi_packet(ide_device_t* disk, const u8* packet, u8* buffer, u32 size) {
    ide_timeout_t timeout;
    if (size > IDE_ATAPI_MAX_BLOCK_BYTES || (!buffer && size) || !timeout_start(&timeout) || !select_device(disk, 0, &timeout))
        return IDE_PACKET_FAILED;

    ide_channel_t* channel = disk->channel;
    const u16 io = channel->io_base;
    const u32 limit = size ? size : 2048u;
    amd64_out_port8(io + IDE_REG_FEATURES, 0);
    amd64_out_port8(io + IDE_REG_SECTOR_COUNT, 0);
    amd64_out_port8(io + IDE_REG_LBA_LOW, 0);
    amd64_out_port8(io + IDE_REG_LBA_MID, (u8)limit);
    amd64_out_port8(io + IDE_REG_LBA_HIGH, (u8)(limit >> 8));
    amd64_out_port8(io + IDE_REG_STATUS_COMMAND, IDE_CMD_PACKET);
    settle(channel);

    u8 status;
    if (!wait_status(channel, &timeout, IDE_STATUS_DRQ, 0, true, &status))
        return IDE_PACKET_FAILED;

    if ((amd64_in_port8(io + IDE_REG_SECTOR_COUNT) & 3u) != IDE_PACKET_REASON_COMMAND) {
        (void)channel_failed(channel);
        return IDE_PACKET_FAILED;
    }

    for (u32 i = 0; i < disk->packet_bytes; i += 2u)
        amd64_out_port16(io + IDE_REG_DATA, (u16)((u16)packet[i] | ((u16)packet[i + 1u] << 8)));

    settle(channel);

    u32 transferred = 0;
    for (;;) {
        if (!wait_status(channel, &timeout, 0, 0, false, &status))
            return IDE_PACKET_FAILED;

        if (status & IDE_STATUS_DF) {
            (void)channel_failed(channel);
            return IDE_PACKET_FAILED;
        }

        if (status & IDE_STATUS_ERR) {
            (void)amd64_in_port8(io + IDE_REG_STATUS_COMMAND);
            if (status & IDE_STATUS_DRQ) {
                (void)channel_failed(channel);
                return IDE_PACKET_FAILED;
            }

            return IDE_PACKET_CHECK_CONDITION;
        }

        const u8 reason = amd64_in_port8(io + IDE_REG_SECTOR_COUNT) & 3u;
        if (!(status & IDE_STATUS_DRQ)) {
            if (reason != IDE_PACKET_REASON_COMPLETE) {
                amd64_pause();
                continue;
            }

            (void)amd64_in_port8(io + IDE_REG_STATUS_COMMAND);
            return transferred == size ? IDE_PACKET_OK : IDE_PACKET_FAILED;
        }

        if (reason != IDE_PACKET_REASON_DATA_IN) {
            (void)channel_failed(channel);
            return IDE_PACKET_FAILED;
        }

        const u32 bytes = (u32)amd64_in_port8(io + IDE_REG_LBA_MID) | ((u32)amd64_in_port8(io + IDE_REG_LBA_HIGH) << 8);
        if (!bytes || bytes > size - transferred) {
            (void)channel_failed(channel);
            return IDE_PACKET_FAILED;
        }

        for (u32 i = 0; i < bytes; i += 2u) {
            const u16 word = amd64_in_port16(io + IDE_REG_DATA);
            buffer[transferred + i] = (u8)word;
            if (i + 1u < bytes)
                buffer[transferred + i + 1u] = (u8)(word >> 8);
        }

        transferred += bytes;
        settle(channel);
    }
}

static
bool atapi_capacity(ide_device_t* disk, u32* block_bytes, u64* blocks) {
    for (u32 attempt = 0; attempt < IDE_ATAPI_CAPACITY_ATTEMPTS; attempt++) {
        u8 packet[16] = {0};
        u8 data[8];
        packet[0] = IDE_ATAPI_READ_CAPACITY;
        const ide_packet_result_t result = atapi_packet(disk, packet, data, sizeof(data));
        if (result == IDE_PACKET_OK) {
            const u32 last_lba = read_be32(data);
            *block_bytes = read_be32(data + 4);
            if (last_lba == 0xffffffffu || *block_bytes < 512u || *block_bytes > IDE_ATAPI_MAX_BLOCK_BYTES || (*block_bytes & 1u))
                return false;

            *blocks = (u64)last_lba + 1u;
            return true;
        }
 
        if (result != IDE_PACKET_CHECK_CONDITION)
            return false;

        u8 sense[18];
        memzero(packet, sizeof(packet));
        packet[0] = IDE_ATAPI_REQUEST_SENSE;
        packet[4] = sizeof(sense);
        if (atapi_packet(disk, packet, sense, sizeof(sense)) != IDE_PACKET_OK || ((sense[0] & 0x7fu) != 0x70u && (sense[0] & 0x7fu) != 0x71u) || (sense[2] & 0x0fu) != 6u)
            return false;
    }

    return false;
}

static
bool ata_read_sector(ide_device_t* disk, u64 lba, u8* buffer) {
    ide_timeout_t timeout;
    const u8 head = (u8)(IDE_DEVICE_LBA | (disk->lba48 ? 0u : (u8)((lba >> 24) & 0x0fu)));
    if (!timeout_start(&timeout) || !select_device(disk, head, &timeout))
        return false;

    ide_channel_t* channel = disk->channel;
    const u16 io = channel->io_base;
    if (disk->lba48) {
        amd64_out_port8(io + IDE_REG_FEATURES, 0);
        amd64_out_port8(io + IDE_REG_SECTOR_COUNT, 0);
        amd64_out_port8(io + IDE_REG_LBA_LOW, (u8)(lba >> 24));
        amd64_out_port8(io + IDE_REG_LBA_MID, (u8)(lba >> 32));
        amd64_out_port8(io + IDE_REG_LBA_HIGH, (u8)(lba >> 40));
    }
    amd64_out_port8(io + IDE_REG_FEATURES, 0);
    amd64_out_port8(io + IDE_REG_SECTOR_COUNT, 1);
    amd64_out_port8(io + IDE_REG_LBA_LOW, (u8)lba);
    amd64_out_port8(io + IDE_REG_LBA_MID, (u8)(lba >> 8));
    amd64_out_port8(io + IDE_REG_LBA_HIGH, (u8)(lba >> 16));
    amd64_out_port8(io + IDE_REG_STATUS_COMMAND, disk->lba48 ? IDE_CMD_READ_SECTORS_EXT : IDE_CMD_READ_SECTORS);
    settle(channel);

    u8 status;
    if (!wait_status(channel, &timeout, IDE_STATUS_DRQ, 0, true, &status))
        return false;

    for (u32 i = 0; i < disk->block.logical_block_size; i += 2u) {
        const u16 word = amd64_in_port16(io + IDE_REG_DATA);
        buffer[i] = (u8)word;
        buffer[i + 1u] = (u8)(word >> 8);
    }

    settle(channel);
    if (!wait_status(channel, &timeout, 0, IDE_STATUS_DRQ, true, &status))
        return false;

    (void)amd64_in_port8(io + IDE_REG_STATUS_COMMAND);
    return true;
}

bool ide_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer) {
    if (!block || !block->private_data)
        return false;

    ide_device_t* disk = block->private_data;
    if (block != &disk->block || !disk->ready || !disk->ide_driver_ctx ||
        !disk->ide_driver_ctx->ready || !disk->channel || disk->channel->failed ||
        !disk->channel->available || lba > block->block_count ||
        (u64)count > block->block_count - lba)
        return false;

    if (!count)
        return true;

    const u64 bytes = (u64)count * block->logical_block_size;
    if (!buffer || bytes - 1u > BLOCK_U64_MAX - (u64)buffer || !(amd64_read_rflags() & AMD64_RFLAGS_IF))
        return false;

    bool ok = true;
    u8* destination = buffer;
    for (u32 i = 0; i < count && ok; i++) {
        spinlock_lock(&disk->channel->lock);
        if (disk->channel->failed) {
            ok = false;
        } else if (disk->is_atapi) {
            u8 packet[16] = {0};
            packet[0] = IDE_ATAPI_READ10;
            packet[2] = (u8)(lba >> 24);
            packet[3] = (u8)(lba >> 16);
            packet[4] = (u8)(lba >> 8);
            packet[5] = (u8)lba;
            packet[8] = 1;
            ok = atapi_packet(disk, packet, destination, block->logical_block_size) == IDE_PACKET_OK;
        } else {
            ok = ata_read_sector(disk, lba, destination);
        }

        spinlock_unlock(&disk->channel->lock);
        destination += block->logical_block_size;
        lba++;
    }

    return ok;
}

static const block_vtable_t ide_block_vtable = {
    .read_blocks = ide_read_blocks,
};

static
bool configure_channel(const pci_device_t* pci, u32 index, ide_channel_t* channel) {
    const bool native = (pci->class_info.prog_if & (1u << (index * 2u))) != 0;
    if (!native) {
        channel->io_base = index ? IDE_SECONDARY_IO : IDE_PRIMARY_IO;
        channel->control_port = index ? IDE_SECONDARY_CONTROL : IDE_PRIMARY_CONTROL;
    } else {
        const u32 io = pci_read_bar(pci, index * 2u, false);
        const u32 control = pci_read_bar(pci, index * 2u + 1u, false);
        const u32 io_base = io & ~3u;
        const u32 control_base = control & ~3u;
        if (io == 0xffffffffu || control == 0xffffffffu || !(io & 1u) ||
            !(control & 1u) || !io_base || !control_base ||
            io_base > 0xfff8u || control_base > 0xfffdu)
            return false;

        channel->io_base = (u16)io_base;
        channel->control_port = (u16)(control_base + 2u);
    }

    channel->available = true;
    amd64_out_port8(channel->control_port, IDE_CONTROL_NIEN | IDE_CONTROL_SRST);
    if (!pit_delay_us(5u))
        return channel_failed(channel);

    amd64_out_port8(channel->control_port, IDE_CONTROL_NIEN);
    if (!pit_delay_us(2000u))
        return channel_failed(channel);

    ide_timeout_t timeout;
    if (!timeout_start(&timeout))
        return channel_failed(channel);

    for (;;) {
        if (timeout_expired(&timeout))
            return channel_failed(channel);

        const u8 status = amd64_in_port8(channel->control_port);
        if (!status || status == 0xffu || !(status & IDE_STATUS_BSY))
            return true;

        amd64_pause();
    }
}

bool is_ide_device(const pci_device_t* device) {
    return device->class_info.class_code == IDE_PCI_CLASS &&
           device->class_info.sub_class == IDE_PCI_SUBCLASS;
}

bool ide_controller_init(const pci_device_t* pci, ide_driver_ctx_t* ctx) {
    if (!is_ide_device(pci) || !ctx || ctx->ready ||
        ctx->channels[0].available || ctx->channels[1].available ||
        !(amd64_read_rflags() & AMD64_RFLAGS_IF))
        return false;

    const pci_device_t saved = *pci;
    memzero(ctx, sizeof(*ctx));
    ctx->pci = saved;

    const u32 current = pci_config_read(&ctx->pci, PCI_COMMAND);
    if (current == 0xffffffffu)
        return false;

    const u16 command = (u16)(((u16)current | PCI_CMD_IO_ENABLE) & (u16)~PCI_CMD_BUS_MASTERING);
    pci_config_write(&ctx->pci, PCI_COMMAND, command);
    const u32 actual = pci_config_read(&ctx->pci, PCI_COMMAND);
    if (actual == 0xffffffffu || !(actual & PCI_CMD_IO_ENABLE) || (actual & PCI_CMD_BUS_MASTERING))
        return false;

    bool available = false;
    for (u32 i = 0; i < IDE_CHANNEL_COUNT; i++) {
        if (configure_channel(&ctx->pci, i, &ctx->channels[i]))
            available = true;
    }

    ctx->ready = available;
    return available;
}

bool ide_disk_init(ide_driver_ctx_t* ctx, u8 channel_index, u8 drive, ide_device_t* disk) {
    if (!ctx || !ctx->ready || !disk || disk->block.vtable ||
        channel_index >= IDE_CHANNEL_COUNT || drive >= IDE_DRIVES_PER_CHANNEL ||
        !(amd64_read_rflags() & AMD64_RFLAGS_IF))
        return false;

    ide_channel_t* channel = &ctx->channels[channel_index];
    if (!channel->available || channel->failed)
        return false;

    memzero(disk, sizeof(*disk));
    disk->ide_driver_ctx = ctx;
    disk->channel = channel;
    disk->drive = drive;

    spinlock_lock(&channel->lock);
    u16 words[256];
    bool ok = !channel->failed && identify(disk, words);
    u32 block_bytes = 0;
    u64 blocks = 0;

    if (ok) {
        identify_string(disk->meta.model, words + 27, 20u);
        identify_string(disk->meta.serial, words + 10, 10u);
        identify_string(disk->meta.firmware, words + 23, 4u);
        if (disk->is_atapi) {
            const u32 packet_format = words[0] & 3u;
            ok = (words[0] & 0x8000u) && ((words[0] >> 8) & 0x1fu) == 5u && packet_format <= 1u;
            if (ok) {
                disk->packet_bytes = packet_format ? 16u : 12u;
                ok = atapi_capacity(disk, &block_bytes, &blocks);
            }
        } else {
            ok = ata_capacity(disk, words, &block_bytes, &blocks);
        }
    }

    spinlock_unlock(&channel->lock);
    if (!ok || !block_device_init(&disk->block, block_bytes, blocks, &ide_block_vtable, disk))
        return false;

    disk->ready = true;
    return true;
}