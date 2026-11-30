#include "filesystem/storage.h"
#include "filesystem/iso9660.h"
#include "filesystem/fat32.h"
#include "libmem.h"
#include "libstring.h"
#include "memory/generic.h"
#include "io/kterminal.h"

static nvme_storage_state_t* nvme_storage_states;

static
bool ensure_storage_directory(const char* path) {
    vfs_dentry_t* entry = vfs_resolve(path);
    if (entry)
        return entry->inode && entry->inode->type == VFS_TYPE_DIR;

    return vfs_mkdir(path);
}

static
storage_mount_result_t mount_storage_volume(block_device_t* block, const char* path) {
    vfs_superblock_t* sb = nullptr;
    void (*destroy)(vfs_superblock_t*) = nullptr;
    const char* filesystem = nullptr;

    if (iso9660_create(block, &sb)) {
        destroy = iso9660_destroy_unmounted;
        filesystem = "ISO9660";
    } else if (fat32_create(block, &sb)) {
        destroy = fat32_destroy_unmounted;
        filesystem = "FAT32";
    } else {
        return STORAGE_NO_FILESYSTEM;
    }

    if (!ensure_storage_directory(path) || !vfs_mount(path, sb)) {
        destroy(sb);
        kterm_printf("[storage]: %s mount failed at %s\n", filesystem, path);
        return STORAGE_MOUNT_FAILED;
    }

    kterm_printf("[storage]: %s mounted at %s\n", filesystem, path);
    return STORAGE_MOUNTED;
}

bool mount_nvme_device(const pci_device_t* device) {
    if (!device || !is_nvme_device(device) || !ensure_storage_directory("/mnt"))
        return false;

    static u64 nvme_index = 0;
    const u64 index = nvme_index++;

    nvme_storage_state_t* storage = kalloc(sizeof(*storage));
    if (!storage)
        return false;
    memzero(storage, sizeof(*storage));

    (void)linked_list_init(&storage->namespace_states);

    nvme_namespace_state_t* namespace_state = kalloc(sizeof(*namespace_state));
    if (!namespace_state) {
        kfree(storage);
        return false;
    }
    memzero(namespace_state, sizeof(*namespace_state));

    if (!linked_list_insert_back(&storage->namespace_states, namespace_state)) {
        kfree(namespace_state);
        kfree(storage);
        return false;
    }

    storage->next = nvme_storage_states;
    nvme_storage_states = storage;

    if (!nvme_device_init(device, &storage->nvme) || !nvme_io_init(&storage->nvme) || !nvme_namespace_init(&storage->nvme, 0, &namespace_state->disk)) {
        kterm_printf("[storage]: nvme%llu initialization failed\n", index);
        return false;
    }

    char path[64];
    sprintf(path, sizeof(path), "/mnt/nvme%llu", index);
    const storage_mount_result_t initial_mount_result = mount_storage_volume(&namespace_state->disk.block, path);
    if (initial_mount_result != STORAGE_NO_FILESYSTEM)
        return initial_mount_result == STORAGE_MOUNTED;

    if (!mbr_read(&namespace_state->disk.block, &namespace_state->mbr)) {
        kterm_printf("[storage]: nvme%llu has no supported filesystem or primary MBR table\n", index);
        return false;
    }

    bool mounted_any = false;
    for (u32 slot = 0; slot < MBR_PARTITION_COUNT; slot++) {
        mbr_partition_t* partition = &namespace_state->mbr.partitions[slot];
        if (!partition->block.vtable)
            continue;

        sprintf(path, sizeof(path), "/mnt/nvme%llup%u", index, slot + 1u);
        const storage_mount_result_t result = mount_storage_volume(&partition->block, path);
        if (result == STORAGE_MOUNTED)
            mounted_any = true;
        else if (result == STORAGE_NO_FILESYSTEM)
            kterm_printf("[storage]: no supported filesystem at %s (type 0x%02x)\n", path, (u32)partition->type);
    }

    return mounted_any;
}

bool mount_storage_devices(const dynamic_array_t* pci_devices) {
    if (!pci_devices || !ensure_storage_directory("/mnt"))
        return false;

    bool mounted_any = false;
    for (u64 i = 0; i < pci_devices->size; i++) {
        const pci_device_t* device = dynamic_array_get(pci_devices, i);
        if (!device)
            continue;

        if (is_nvme_device(device)) {
            if (mount_nvme_device(device))
                mounted_any = true;
        }
    }

    return mounted_any;
}