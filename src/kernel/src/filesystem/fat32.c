#include "filesystem/fat32.h"
#include "libmem.h"
#include "memory/generic.h"

static const vfs_inode_vtable_t fat32_vtable = {
    .find = fat32_find,
    .read = fat32_read,
    .write = nullptr,
    .readdir = fat32_readdir,
    .mkdir = nullptr
};

static
u16 read_le16(const u8* p) {
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

static
u32 read_le32(const u8* p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static
u8 lowercase(u8 c) {
    return c >= 'A' && c <= 'Z' ? (u8)(c + ('a' - 'A')) : c;
}

static
bool same_name(const char* a, const char* b) {
    while (*a && *b) {
        if (lowercase((u8)*a++) != lowercase((u8)*b++))
            return false;
    }

    return *a == *b;
}

static
fat32_fsdata_t* get_state(vfs_inode_t* inode) {
    if (!inode || !inode->sb || !inode->private_data || !inode->sb->private_data || inode->vtable != &fat32_vtable)
        return nullptr;

    fat32_node_t* node = (fat32_node_t*)inode->private_data;
    return &node->inode == inode ? (fat32_fsdata_t*)inode->sb->private_data : nullptr;
}

static
bool valid_cluster(const fat32_fsdata_t* fs, u32 cluster) {
    return cluster >= 2u && cluster - 2u < fs->layout.cluster_count;
}

static
u64 cluster_offset(const fat32_fsdata_t* fs, u32 cluster) {
    return (u64)fs->layout.first_data_sector * fs->layout.bytes_per_sector + (u64)(cluster - 2u) * fs->layout.bytes_per_cluster;
}

static
bool next_cluster(fat32_fsdata_t* fs, u32 cluster, u32* next) {
    if (!valid_cluster(fs, cluster))
        return false;

    const u64 offset = (u64)fs->layout.first_fat_sector * fs->layout.bytes_per_sector + (u64)cluster * 4u;
    u8 bytes[4];
    if (!block_read_bytes(fs->block_device, offset, bytes, sizeof(bytes)))
        return false;

    const u32 value = read_le32(bytes) & FAT32_CLUSTER_MASK;
    if (value >= FAT32_CLUSTER_EOC_MIN) {
        *next = 0;
        return true;
    }

    if (!valid_cluster(fs, value))
        return false;

    *next = value;
    return true;
}

static
bool short_name(const u8* record, char* out) {
    u32 base = 8, extension = 3, length = 0;
    while (base && record[base - 1u] == ' ')
        base--;

    while (extension && record[8u + extension - 1u] == ' ')
        extension--;

    if (!base)
        return false;

    for (u32 i = 0; i < base; i++) {
        u8 c = record[i];
        if (!i && c == 0x05u)
            c = FAT32_ENTRY_DELETED;
        if (c < 0x20u || c == 0x7fu || c == '/' || c == '\\')
            return false;
        out[length++] = (char)((record[12] & 0x08u) ? lowercase(c) : c);
    }

    if (extension) {
        out[length++] = '.';
        for (u32 i = 0; i < extension; i++) {
            const u8 c = record[8u + i];
            if (c < 0x20u || c == 0x7fu || c == '/' || c == '\\')
                return false;
            out[length++] = (char)((record[12] & 0x10u) ? lowercase(c) : c);
        }
    }

    out[length] = '\0';
    return true;
}

static
void add_lfn(fat32_lfn_t* lfn, const u8* record) {
    const u32 order = record[0] & 0x1fu;
    if ((record[0] & 0xa0u) || !order || order > FAT32_LFN_MAX_ENTRIES ||
        record[12] || read_le16(record + 26)) {
        lfn->active = false;
        return;
    }

    if (record[0] & FAT32_LFN_LAST) {
        memzero(lfn, sizeof(*lfn));
        lfn->active = true;
        lfn->count = (u8)order;
        lfn->expected = (u8)order;
        lfn->checksum = record[13];
    }

    if (!lfn->active || order != lfn->expected || record[13] != lfn->checksum) {
        lfn->active = false;
        return;
    }

    static const u8 offsets[FAT32_LFN_UNITS_PER_ENTRY] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };

    const u32 start = (order - 1u) * FAT32_LFN_UNITS_PER_ENTRY;
    for (u32 i = 0; i < FAT32_LFN_UNITS_PER_ENTRY; i++)
        lfn->units[start + i] = read_le16(record + offsets[i]);

    lfn->expected--;
}

static
bool long_name(const fat32_lfn_t* lfn, const u8* record, char* out) {
    if (!lfn->active || lfn->expected)
        return false;

    u8 checksum = 0;
    for (u32 i = 0; i < 11u; i++)
        checksum = (u8)(((checksum & 1u) << 7) + (checksum >> 1) + record[i]);

    if (checksum != lfn->checksum)
        return false;

    const u32 total = (u32)lfn->count * FAT32_LFN_UNITS_PER_ENTRY;
    u32 units = 0;
    while (units < total && lfn->units[units]) {
        if (lfn->units[units] == 0xffffu)
            return false;
        units++;
    }

    if (!units || units > FAT32_LFN_MAX_UNITS)
        return false;

    if (units < total) {
        for (u32 i = units + 1u; i < total; i++) {
            if (lfn->units[i] != 0xffffu)
                return false;
        }
    }

    u32 length = 0;
    for (u32 i = 0; i < units; i++) {
        u32 c = lfn->units[i];
        if (c >= 0xd800u && c <= 0xdbffu) {
            if (i + 1u >= units)
                return false;

            const u32 low = lfn->units[++i];
            if (low < 0xdc00u || low > 0xdfffu)
                return false;

            c = 0x10000u + ((c - 0xd800u) << 10) + low - 0xdc00u;
        } else if (c >= 0xdc00u && c <= 0xdfffu) {
            return false;
        }

        if (c < 0x20u || c == 0x7fu || c == '/' || c == '\\' || c == 0xfffeu)
            return false;

        const u32 bytes = c < 0x80u ? 1u : c < 0x800u ? 2u : c < 0x10000u ? 3u : 4u;
        if ((u64)length + bytes >= VFS_MAX_NAME)
            return false;
        if (bytes == 1u) {
            out[length++] = (char)c;
        } else {
            out[length++] = (char)((bytes == 2u ? 0xc0u : bytes == 3u ? 0xe0u : 0xf0u) | (c >> (6u * (bytes - 1u))));
            for (u32 remaining = bytes - 1u; remaining; remaining--)
                out[length++] = (char)(0x80u | ((c >> (6u * (remaining - 1u))) & 0x3fu));
        }
    }

    out[length] = '\0';
    return true;
}

static
vfs_inode_t* cache_inode(vfs_superblock_t* sb, const fat32_entry_t* entry) {
    fat32_fsdata_t* fs = (fat32_fsdata_t*)sb->private_data;
    for (fat32_node_t* n = fs->allocated; n; n = n->next_allocated) {
        if (n->dir_record_offset == entry->record_offset)
            return &n->inode;
    }

    if (!fs->next_ino)
        return nullptr;

    fat32_node_t* node = (fat32_node_t*)kalloc(sizeof(*node));
    if (!node)
        return nullptr;

    memzero(node, sizeof(*node));
    node->inode.ino = fs->next_ino++;
    node->inode.type = entry->is_directory ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    node->inode.size = entry->size; /* Directories have no on-disk byte size. */
    node->inode.sb = sb;
    node->inode.vtable = &fat32_vtable;
    node->inode.private_data = node;
    node->first_cluster = entry->first_cluster;
    node->dir_record_offset = entry->record_offset;
    node->next_allocated = fs->allocated;
    fs->allocated = node;
    return &node->inode;
}

static
bool scan_directory(vfs_inode_t* dir, const char* name, u64 index, fat32_entry_t* entry) {
    fat32_fsdata_t* fs = get_state(dir);
    if (!fs || dir->type != VFS_TYPE_DIR)
        return false;

    fat32_node_t* node = (fat32_node_t*)dir->private_data;
    u32 cluster = node->first_cluster;
    if (!valid_cluster(fs, cluster))
        return false;

    u8* sector = (u8*)kalloc(fs->layout.bytes_per_sector);
    if (!sector)
        return false;

    bool found = false, finished = false;
    fat32_lfn_t lfn = {0};
    for (u32 visited = 0; visited < fs->layout.cluster_count && !finished; visited++) {
        const u64 base = cluster_offset(fs, cluster);
        for (u32 s = 0; s < fs->layout.sectors_per_cluster && !finished; s++) {
            const u64 offset = base + (u64)s * fs->layout.bytes_per_sector;
            if (!block_read_bytes(fs->block_device, offset, sector, fs->layout.bytes_per_sector)) {
                finished = true;
                break;
            }

            for (u32 position = 0; position < fs->layout.bytes_per_sector; position += FAT32_DIR_ENTRY_BYTES) {
                const u8* record = sector + position;
                if (!record[0]) {
                    finished = true;
                    break;
                }

                if (record[0] == FAT32_ENTRY_DELETED) {
                    lfn.active = false;
                    continue;
                }

                if (record[11] == FAT32_ATTR_LFN) {
                    add_lfn(&lfn, record);
                    continue;
                }

                if (record[11] & FAT32_ATTR_VOLUME_ID) {
                    lfn.active = false;
                    continue;
                }

                if (!short_name(record, entry->short_name)) {
                    finished = true;
                    break;
                }

                if (!long_name(&lfn, record, entry->name)) {
                    u32 length = 0;
                    while (entry->short_name[length])
                        length++;

                    if (length >= VFS_MAX_NAME) {
                        finished = true;
                        break;
                    }

                    memcpy(entry->name, entry->short_name, length + 1u);
                }

                lfn.active = false;
                if (same_name(entry->short_name, ".") || same_name(entry->short_name, "..") ||
                    same_name(entry->name, ".") || same_name(entry->name, ".."))
                    continue;

                entry->first_cluster = (((u32)read_le16(record + 20) << 16) | read_le16(record + 26)) & FAT32_CLUSTER_MASK;
                entry->size = read_le32(record + 28);
                entry->record_offset = offset + position;
                entry->is_directory = (record[11] & FAT32_ATTR_DIRECTORY) != 0;
                if (entry->is_directory) {
                    if (entry->size || !valid_cluster(fs, entry->first_cluster)) {
                        finished = true;
                        break;
                    }
                } else if ((entry->size && !valid_cluster(fs, entry->first_cluster)) ||
                           (!entry->size && entry->first_cluster && !valid_cluster(fs, entry->first_cluster)) ||
                           entry->size > (u64)fs->layout.cluster_count * fs->layout.bytes_per_cluster) {
                    finished = true;
                    break;
                }

                if (name) {
                    if (!same_name(name, entry->name) && !same_name(name, entry->short_name))
                        continue;
                } else if (index) {
                    index--;
                    continue;
                }
                found = true;
                finished = true;
                break;
            }
        }

        if (finished)
            break;

        u32 next;
        if (!next_cluster(fs, cluster, &next) || !next)
            break;

        cluster = next;
    }

    kfree(sector);
    return found;
}

vfs_inode_t* fat32_find(vfs_inode_t* dir, const char* name) {
    if (!name)
        return nullptr;

    u32 length = 0;
    while (length < VFS_MAX_NAME && name[length])
        length++;

    if (!length || length == VFS_MAX_NAME)
        return nullptr;

    fat32_entry_t entry;
    return scan_directory(dir, name, 0, &entry) ? cache_inode(dir->sb, &entry) : nullptr;
}

u64 fat32_read(vfs_inode_t* inode, u64 offset, void* buffer, u64 size) {
    fat32_fsdata_t* fs = get_state(inode);
    if (!fs || inode->type != VFS_TYPE_FILE || !buffer || !size || offset >= inode->size)
        return 0;

    fat32_node_t* node = (fat32_node_t*)inode->private_data;
    u32 cluster = node->first_cluster;
    if (!valid_cluster(fs, cluster))
        return 0;

    const u32 cluster_bytes = fs->layout.bytes_per_cluster;
    const u64 skip = offset / cluster_bytes;
    u32 visited = 1;
    for (u64 i = 0; i < skip; i++) {
        u32 next;
        if (visited >= fs->layout.cluster_count || !next_cluster(fs, cluster, &next) || !next)
            return 0;
        cluster = next;
        visited++;
    }

    u64 count = inode->size - offset;
    if (count > size)
        count = size;

    u64 remaining = count;
    u32 inside = (u32)(offset % cluster_bytes);
    u8* destination = (u8*)buffer;
    while (remaining) {
        u64 bytes = cluster_bytes - inside;
        if (bytes > remaining)
            bytes = remaining;

        if (!block_read_bytes(fs->block_device, cluster_offset(fs, cluster) + inside, destination, bytes))
            return 0;

        destination += bytes;
        remaining -= bytes;
        inside = 0;
        if (!remaining)
            break;

        u32 next;
        if (visited >= fs->layout.cluster_count || !next_cluster(fs, cluster, &next) || !next)
            return 0;

        cluster = next;
        visited++;
    }

    return count;
}

bool fat32_readdir(vfs_inode_t* dir, u64 index, vfs_dirent_t* out) {
    if (!out)
        return false;

    fat32_entry_t entry;
    if (!scan_directory(dir, nullptr, index, &entry))
        return false;

    vfs_inode_t* inode = cache_inode(dir->sb, &entry);
    if (!inode)
        return false;

    memzero(out, sizeof(*out));
    u32 length = 0;
    while (entry.name[length])
        length++;

    memcpy(out->name, entry.name, length + 1u);
    out->type = inode->type;
    out->ino = inode->ino;
    return true;
}

void fat32_destroy_unmounted(vfs_superblock_t* sb) {
    if (!sb || sb->mountpoint)
        return;

    fat32_fsdata_t* fs = (fat32_fsdata_t*)sb->private_data;
    if (fs) {
        for (fat32_node_t* node = fs->allocated; node;) {
            fat32_node_t* next = node->next_allocated;
            kfree(node);
            node = next;
        }
        kfree(fs);
    }

    if (sb->root)
        kfree(sb->root);

    kfree(sb);
}

static
bool fail_creation(vfs_superblock_t* sb) {
    fat32_destroy_unmounted(sb);
    return false;
}

bool fat32_create(block_device_t* source, vfs_superblock_t** out) {
    if (!out)
        return false;
    *out = nullptr;

    u64 capacity;
    u8 boot[FAT32_BOOT_BYTES];
    if (!block_get_size_bytes(source, &capacity) || capacity < sizeof(boot) ||
        !block_read_bytes(source, 0, boot, sizeof(boot)))
        return false;

    const u32 sector_bytes = read_le16(boot + 11);
    const u32 cluster_sectors = boot[13];
    const u32 reserved = read_le16(boot + 14);
    const u32 fats = boot[16];
    const u32 total_sectors = read_le32(boot + 32);
    const u32 fat_sectors = read_le32(boot + 36);
    const u32 flags = read_le16(boot + 40);
    const u32 root_cluster = read_le32(boot + 44);

    if (boot[510] != 0x55u || boot[511] != 0xaau ||
        (sector_bytes != 512u && sector_bytes != 1024u && sector_bytes != 2048u && sector_bytes != 4096u) ||
        !cluster_sectors || cluster_sectors > 128u || (cluster_sectors & (cluster_sectors - 1u)) ||
        !reserved || !fats || !total_sectors || !fat_sectors ||
        read_le16(boot + 17) || read_le16(boot + 19) ||
        read_le16(boot + 22) || read_le16(boot + 42))
        return false;

    const u64 first_data = (u64)reserved + (u64)fats * fat_sectors;
    const u64 volume_bytes = (u64)total_sectors * sector_bytes;
    if (first_data >= total_sectors || volume_bytes > capacity)
        return false;

    const u32 clusters = (u32)(((u64)total_sectors - first_data) / cluster_sectors);
    if (clusters < FAT32_MIN_CLUSTERS || clusters > FAT32_MAX_CLUSTERS ||
        ((u64)clusters + 2u) * 4u > (u64)fat_sectors * sector_bytes ||
        root_cluster < 2u || root_cluster - 2u >= clusters)
        return false;

    const u32 active_fat = (flags & 0x80u) ? flags & 0x0fu : 0u;
    if (active_fat >= fats)
        return false;

    vfs_superblock_t* sb = (vfs_superblock_t*)kalloc(sizeof(*sb));
    if (!sb)
        return false;

    memzero(sb, sizeof(*sb));

    fat32_fsdata_t* fs = (fat32_fsdata_t*)kalloc(sizeof(*fs));
    if (!fs)
        return fail_creation(sb);

    memzero(fs, sizeof(*fs));
    sb->private_data = fs;
    fs->block_device = source;
    fs->volume_size_bytes = volume_bytes;
    fs->next_ino = 1;
    fs->layout.bytes_per_sector = sector_bytes;
    fs->layout.sectors_per_cluster = cluster_sectors;
    fs->layout.bytes_per_cluster = sector_bytes * cluster_sectors;
    fs->layout.first_fat_sector = reserved + active_fat * fat_sectors;
    fs->layout.sectors_per_fat = fat_sectors;
    fs->layout.first_data_sector = (u32)first_data;
    fs->layout.root_cluster = root_cluster;
    fs->layout.cluster_count = clusters;

    fat32_entry_t entry = {0};
    entry.first_cluster = root_cluster;
    entry.is_directory = true;
    entry.record_offset = 0;
    vfs_inode_t* root = cache_inode(sb, &entry);
    if (!root)
        return fail_creation(sb);

    fs->root_node = (fat32_node_t*)root->private_data;
    sb->root = vfs_dentry_create(nullptr, "/", root);
    if (!sb->root)
        return fail_creation(sb);

    *out = sb;
    return true;
}