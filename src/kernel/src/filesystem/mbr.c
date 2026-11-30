#include "filesystem/mbr.h"
#include "libmem.h"

static
bool partition_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer) {
    if (!block || !block->private_data)
        return false;

    mbr_partition_t* partition = block->private_data;
    if (block != &partition->block || !partition->parent || lba > block->block_count || (u64)count > block->block_count - lba)
        return false;

    if (!count)
        return true;
    if (!buffer)
        return false;

    return block_read(partition->parent, partition->first_lba + lba, count, buffer);
}

static const block_vtable_t partition_vtable = {
    .read_blocks = partition_read_blocks,
};

static
u32 read_le32(const u8* p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

bool mbr_read(block_device_t* source, mbr_table_t* out) {
    if (!out)
        return false;

    memzero(out, sizeof(*out));

    u64 capacity;
    u8 sector[MBR_BYTES];
    if (!source || source->logical_block_size < MBR_BYTES ||
        !source->vtable || !source->vtable->read_blocks ||
        !block_get_size_bytes(source, &capacity) || capacity < sizeof(sector) ||
        !block_read_bytes(source, 0, sector, sizeof(sector)) ||
        sector[510] != 0x55u || sector[511] != 0xaau)
        return false;

    for (u32 i = 0; i < MBR_PARTITION_COUNT; i++) {
        const u8* record = sector + MBR_PARTITION_TABLE_OFFSET + i * MBR_PARTITION_ENTRY_BYTES;
        const u8 type = record[4];
        if (!type)
            continue;

        if (type == MBR_TYPE_GPT_PROTECTIVE)
            return false;

        const u64 first = read_le32(record + 8);
        const u64 count = read_le32(record + 12);
        if ((record[0] != 0u && record[0] != 0x80u) || !first || !count || first > source->block_count || count > source->block_count - first)
            return false;

        for (u32 j = 0; j < i; j++) {
            const u8* previous = sector + MBR_PARTITION_TABLE_OFFSET + j * MBR_PARTITION_ENTRY_BYTES;
            if (!previous[4])
                continue;

            const u64 other_first = read_le32(previous + 8);
            const u64 other_count = read_le32(previous + 12);
            if (first < other_first + other_count && other_first < first + count)
                return false;
        }
    }

    for (u32 i = 0; i < MBR_PARTITION_COUNT; i++) {
        const u8* record = sector + MBR_PARTITION_TABLE_OFFSET + i * MBR_PARTITION_ENTRY_BYTES;
        const u8 type = record[4];
        if (!type || type == MBR_TYPE_EXTENDED || type == MBR_TYPE_EXTENDED_LBA || type == MBR_TYPE_EXTENDED_LINUX)
            continue;

        mbr_partition_t* partition = &out->partitions[i];
        partition->parent = source;
        partition->first_lba = read_le32(record + 8);
        partition->type = type;
        if (!block_device_init(&partition->block, source->logical_block_size, read_le32(record + 12), &partition_vtable, partition)) {
            memzero(out, sizeof(*out));
            return false;
        }
    }
    return true;
}