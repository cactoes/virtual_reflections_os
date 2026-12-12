#include "filesystem/storage.h"
#include "filesystem/iso9660.h"
#include "filesystem/initramfs.h"
#include "filesystem/fat32.h"
#include "libmem.h"
#include "libstring.h"
#include "memory/generic.h"
#include "io/kterminal.h"
#include "pcie.h"
#include "filesystem/vfs.h"

static nvme_storage_state_t* nvme_storage_states;
static ide_storage_state_t* ide_storage_states;
static xhci_storage_state_t* xhci_storage_states;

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

static
bool mount_nvme_device(const pci_device_t* device) {
    if (!device || !is_nvme_device(device) || !ensure_storage_directory("/mnt"))
        return false;

    static u64 nvme_index = 0;
    const u64 index = nvme_index++;

    nvme_storage_state_t* storage = kalloc(sizeof(nvme_storage_state_t));
    if (!storage)
        return false;
    memzero(storage, sizeof(nvme_storage_state_t));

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

    if (!nvme_device_init(device, &storage->nvme) || !nvme_io_init(&storage->nvme))
        return false;

    // TODO @since 01/12/2026 -- 02:26
    // check if there even is an active namespace
    if (!nvme_namespace_init(&storage->nvme, 0, &namespace_state->disk)) {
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

static
bool mount_ide_device(const pci_device_t* device) {
    if (!device || !is_ide_device(device) || !ensure_storage_directory("/mnt"))
        return false;

    static u64 ide_index = 0;
    const u64 index = ide_index++;

    ide_storage_state_t* storage = kalloc(sizeof(*storage));
    if (!storage)
        return false;
    memzero(storage, sizeof(*storage));
    (void)linked_list_init(&storage->disk_states);

    storage->next = ide_storage_states;
    ide_storage_states = storage;

    if (!ide_controller_init(device, &storage->ide)) {
        kterm_printf("[storage]: ide%llu controller initialization failed\n", index);
        return false;
    }

    bool mounted_any = false;
    for (u8 channel = 0; channel < IDE_CHANNEL_COUNT; channel++) {
        for (u8 drive = 0; drive < IDE_DRIVES_PER_CHANNEL; drive++) {
            ide_disk_state_t* disk_state = kalloc(sizeof(*disk_state));
            if (!disk_state) {
                kterm_printf("[storage]: ide%llu disk-state allocation failed\n", index);
                continue;
            }
            memzero(disk_state, sizeof(*disk_state));

            if (!ide_disk_init(&storage->ide, channel, drive, &disk_state->disk)) {
                kfree(disk_state);
                continue;
            }

            if (!linked_list_insert_back(&storage->disk_states, disk_state)) {
                kfree(disk_state);
                continue;
            }

            const u32 slot = (u32)channel * IDE_DRIVES_PER_CHANNEL + drive;
            char name[32];
            char path[64];
            sprintf(name, sizeof(name), "ide%llud%u", index, slot);
            sprintf(path, sizeof(path), "/mnt/%s", name);

            kterm_printf("[storage]: %s %s detected as %s\n", disk_state->disk.is_atapi ? "ATAPI" : "ATA", disk_state->disk.meta.model, name);

            const storage_mount_result_t initial_result = mount_storage_volume(&disk_state->disk.block, path);
            if (initial_result != STORAGE_NO_FILESYSTEM) {
                if (initial_result == STORAGE_MOUNTED)
                    mounted_any = true;
                continue;
            }

            if (!mbr_read(&disk_state->disk.block, &disk_state->mbr)) {
                kterm_printf("[storage]: %s has no supported filesystem or primary MBR table\n", name);
                continue;
            }

            for (u32 partition_slot = 0; partition_slot < MBR_PARTITION_COUNT; partition_slot++) {
                mbr_partition_t* partition = &disk_state->mbr.partitions[partition_slot];
                if (!partition->block.vtable)
                    continue;

                sprintf(path, sizeof(path), "/mnt/%sp%u", name, partition_slot + 1u);
                const storage_mount_result_t result = mount_storage_volume(&partition->block, path);
                if (result == STORAGE_MOUNTED) {
                    mounted_any = true;
                } else if (result == STORAGE_NO_FILESYSTEM) {
                    kterm_printf("[storage]: no supported filesystem at %s (type 0x%02x)\n", path, (u32)partition->type);
                }
            }
        }
    }

    return mounted_any;
}

static
void link_xhci_disk_state(xhci_storage_state_t* storage, xhci_disk_state_t* disk) {
    disk->next = storage->disk_states;
    storage->disk_states = disk;
}

static
bool mount_xhci_device(const pci_device_t* device) {
    if (!device || !is_xhci_device(device) || !ensure_storage_directory("/mnt"))
        return false;

    static u64 xhci_index = 0;
    const u64 index = xhci_index++;
    xhci_storage_state_t* storage = kalloc(sizeof(*storage));
    if (!storage)
        return false;

    memzero(storage, sizeof(xhci_storage_state_t));
    if (!xhci_controller_init(device, &storage->xhci)) {
        kterm_printf("[storage]: xhci%llu controller initialization failed\n", index);
        kfree(storage);
        return false;
    }

    storage->next = xhci_storage_states;
    xhci_storage_states = storage;

    bool mounted_any = false;
    for (u32 port = 1u; port <= storage->xhci.max_ports; ++port) {
        xhci_disk_state_t* disk_state = kalloc(sizeof(*disk_state));
        if (!disk_state)
            continue;

        memzero(disk_state, sizeof(xhci_disk_state_t));
        if (!xhci_disk_init(&storage->xhci, (u8)port, &disk_state->disk)) {
            if (disk_state->disk.controller)
                link_xhci_disk_state(storage, disk_state);
            else
                kfree(disk_state);

            continue;
        }

        link_xhci_disk_state(storage, disk_state);

        char name[40];
        char path[64];
        sprintf(name, sizeof(name), "xhci%llup%u", index, port);
        sprintf(path, sizeof(path), "/mnt/%s", name);
        kterm_printf("[storage]: USB disk %s %s detected as %s\n", disk_state->disk.vendor, disk_state->disk.product, name);

        const storage_mount_result_t initial_result = mount_storage_volume(&disk_state->disk.block, path);
        if (initial_result != STORAGE_NO_FILESYSTEM) {
            if (initial_result == STORAGE_MOUNTED)
                mounted_any = true;

            continue;
        }

        if (!mbr_read(&disk_state->disk.block, &disk_state->mbr)) {
            kterm_printf("[storage]: %s has no supported filesystem or primary MBR table\n", name);
            continue;
        }

        for (u32 partition_slot = 0; partition_slot < MBR_PARTITION_COUNT; ++partition_slot) {
            mbr_partition_t* partition = &disk_state->mbr.partitions[partition_slot];
            if (!partition->block.vtable)
                continue;

            sprintf(path, sizeof(path), "/mnt/%sp%u", name, partition_slot + 1u);
            const storage_mount_result_t result = mount_storage_volume(&partition->block, path);
            if (result == STORAGE_MOUNTED)
                mounted_any = true;
            else if (result == STORAGE_NO_FILESYSTEM)
                kterm_printf("[storage]: no supported filesystem at %s (type 0x%02x)\n", path, (u32)partition->type);
        }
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

        if (is_ide_device(device)) {
            if (mount_ide_device(device))
                mounted_any = true;
        }

        if (is_xhci_device(device))
            if (mount_xhci_device(device))
                mounted_any = true;
    }

    return mounted_any;
}

static
bool boot_cmdline_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

static
bool get_cmdline_root_id(const char* cmdline, char* out, u64 out_size) {
    if (!out || !out_size)
        return false;

    out[0] = '\0';
    if (!cmdline)
        return false;

    const char* value = nullptr;
    u64 length = 0;
    const char* cursor = cmdline;
    while (*cursor) {
        while (boot_cmdline_space(*cursor))
            cursor++;

        const char* argument = cursor;
        while (*cursor && !boot_cmdline_space(*cursor))
            cursor++;

        const u64 argument_length = (u64)(cursor - argument);
        if (argument_length >= 5u && memeq(argument, "root=", 5u)) {
            value = argument + 5u;
            length = argument_length - 5u;
        }
    }

    if (!value)
        return false;

    if (!length || length >= out_size)
        return false;

    memcpy(out, value, length);
    out[length] = '\0';
    return true;
}

static
bool get_boot_device(kboot_info_t* kboot_info, vfs_dirent_t* entry) {
    char cmdline_bootuuid[128];
    if (!get_cmdline_root_id(kboot_info->cmdline, cmdline_bootuuid, sizeof(cmdline_bootuuid)))
        return false;

    for (u64 index = 0; vfs_readdir("/mnt", index, entry); index++) {
        if (entry->type != VFS_TYPE_DIR)
            continue;

        char file_path_buffer[VFS_MAX_PATH];
        sprintf(file_path_buffer, sizeof(file_path_buffer), "/mnt/%s/BOOT/LIVEMEDIA", entry->name);

        vfs_dentry_t* marker = vfs_resolve(file_path_buffer);
        if (!marker || !marker->inode || marker->inode->type != VFS_TYPE_FILE)
            continue;

        vfs_fd_t pfile;
        if (!vfs_open(file_path_buffer, VFS_OP_READ, &pfile))
            continue;

        char file_uuid_buffer[80];
        const u64 size = vfs_read(pfile, file_uuid_buffer, sizeof(file_uuid_buffer));
        if (size == 0) {
            vfs_close(pfile);
            continue;
        }

        file_uuid_buffer[size] = '\0';

        vfs_close(pfile);

        if (streq(cmdline_bootuuid, file_uuid_buffer))
            return true;
    }

    return false;
}

bool remount_root(kboot_info_t* kboot_info) {
    vfs_dirent_t boot_device_entry;
    if (!get_boot_device(kboot_info, &boot_device_entry))
        return false;

    kterm_printf("[\x1b[90msystem\x1b[0m]: boot device -> %s\n", boot_device_entry.name);

    char root_path[VFS_MAX_PATH];
    if (strlen(boot_device_entry.name) + sizeof("/mnt/") > sizeof(root_path))
        return false;

    sprintf(root_path, sizeof(root_path), "/mnt/%s", boot_device_entry.name);

    vfs_superblock_t* mounts_fs = nullptr;
    if (!initramfs_create_empty(&mounts_fs))
        return false;

    if (!vfs_switch_root(root_path, mounts_fs)) {
        (void)initramfs_destroy_unmounted(mounts_fs);
        return false;
    }

    kterm_printf("[\x1b[90msystem\x1b[0m]: root filesystem -> %s\n", boot_device_entry.name);
    return true;
}