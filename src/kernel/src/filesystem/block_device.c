#include "filesystem/block_device.h"
#include "memory/generic.h"
#include "libmem.h"

bool block_get_size_bytes(const block_device_t* device, u64* out) {
    *out = 0;
    if (device->block_count > BLOCK_U64_MAX / device->logical_block_size)
        return false;

    *out = device->block_count * (u64)device->logical_block_size;
    return true;
}

bool block_device_init(block_device_t* device, u32 block_size, u64 block_count, const block_vtable_t* vtable, void* private_data) {
    if (block_count > BLOCK_U64_MAX / block_size)
        return false;

    device->logical_block_size = block_size;
    device->block_count = block_count;
    device->vtable = vtable;
    device->private_data = private_data;
    return true;
}

bool block_read(block_device_t* device, u64 lba, u32 count, void* buffer) {
    u64 capacity;
    if (!block_get_size_bytes(device, &capacity))
        return false;

    if (lba > device->block_count || count > device->block_count - lba)
        return false;

    return device->vtable->read_blocks(device, lba, count, buffer);
}

bool block_read_bytes(block_device_t* device, u64 offset, void* buffer, u64 size) {
    u64 capacity;
    if (!block_get_size_bytes(device, &capacity))
        return false;

    if (offset > capacity || size > capacity - offset)
        return false;

    const u32 block_size = device->logical_block_size;
    u8* scratch = kalloc(block_size);
    if (!scratch)
        return false;

    u8* destination = buffer;
    bool status = true;
    while (size) {
        const u64 lba = offset / block_size;
        const u32 within = (u32)(offset % block_size);
        u64 count = (u64)block_size - within;
        if (count > size)
            count = size;

        status = block_read(device, lba, 1, scratch);
        if (!status)
            break;

        memcpy(destination, scratch + within, count);
        destination += count;
        offset += count;
        size -= count;
    }

    kfree(scratch);
    return status;
}