#include "filesystem/iso9660.h"
#include "libmem.h"
#include "memory/generic.h"
#include "filesystem/block_device.h"

vfs_inode_t* iso9660_find(vfs_inode_t* dir, const char* name);
u64 iso9660_read(vfs_inode_t* inode, u64 offset, void* buffer, u64 size);
bool iso9660_readdir(vfs_inode_t* dir, u64 index, vfs_dirent_t* out);

static const vfs_inode_vtable_t iso9660_vtable = {
    .find = iso9660_find,
    .read = iso9660_read,
    .write = nullptr,
    .readdir = iso9660_readdir,
    .mkdir = nullptr
};

static
bool read_number(const u8* p, u32 bytes, u32* out) {
    u32 le = 0, be = 0;
    for (u32 i = 0; i < bytes; i++) {
        le |= (u32)p[i] << (i * 8);
        be = (be << 8) | p[bytes + i];
    }
    if (le != be)
        return false;
    *out = le;
    return true;
}

static
u8 lowercase(u8 c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

/* Preserve the driver's existing ASCII case-insensitive lookup behavior. */
static
bool same_name(const char* a, const char* b) {
    while (*a && *b) {
        if (lowercase((u8)*a++) != lowercase((u8)*b++))
            return false;
    }
    return *a == *b;
}

static
iso9660_fsdata_t* get_state(vfs_inode_t* inode) {
    iso9660_node_t* node = (iso9660_node_t*)inode->private_data;
    return &node->inode == inode ? inode->sb->private_data : nullptr;
}

static
bool read_rock_ridge(iso9660_fsdata_t* fs, const u8* data, u32 length, bool read_names, rr_result_t* result) {
    u8* owned = nullptr;
    u32 areas = 0, total_bytes = 0;
    bool ok = true;
    for (;;) {
        bool has_ce = false;
        u64 ce_offset = 0;
        u32 ce_bytes = 0;
        for (u32 position = 0; ok && position < length;) {
            if (!data[position]) {
                for (u32 i = position; i < length; i++) {
                    if (data[i]) {
                        ok = false;
                        break;
                    }
                }
                break;
            }

            if (length - position < 4u) {
                ok = false;
                break;
            }

            const u8* field = data + position;
            const u32 bytes = field[2];
            if (bytes < 4u || bytes > length - position) {
                ok = false;
                break;
            }

            position += bytes;
            const bool sp = field[0] == 'S' && field[1] == 'P';
            const bool er = field[0] == 'E' && field[1] == 'R';
            const bool nm = field[0] == 'N' && field[1] == 'M';
            const bool ce = field[0] == 'C' && field[1] == 'E';
            const bool st = field[0] == 'S' && field[1] == 'T';
            if ((sp || er || nm || ce || st) && field[3] != 1u) {
                ok = false;
                break;
            }

            if (st) {
                ok = bytes == 4u;
                break;
            }

            if (sp) {
                ok = bytes == 7u && field[4] == 0xbeu && field[5] == 0xefu && field[6] == fs->susp_skip;
            } else if (er) {
                if (bytes < 8u || 8u + field[4] + field[5] + field[6] > bytes) {
                    ok = false;
                    break;
                }

                const u32 id_length = field[4];
                if (field[7] == 1u &&
                    ((id_length == sizeof("RRIP_1991A") - 1u && memeq(field + 8, "RRIP_1991A", id_length)) ||
                     (id_length == sizeof("IEEE_P1282") - 1u && memeq(field + 8, "IEEE_P1282", id_length)) ||
                     (id_length == sizeof("IEEE_1282") - 1u && memeq(field + 8, "IEEE_1282", id_length))))
                    result->identified = true;
            } else if (ce) {
                u32 extent, offset;
                if (bytes != 28u || has_ce ||
                    !read_number(field + 4, 4, &extent) ||
                    !read_number(field + 12, 4, &offset) ||
                    !read_number(field + 20, 4, &ce_bytes) ||
                    offset >= fs->logical_block_size || !ce_bytes) {
                    ok = false;
                    break;
                }

                ce_offset = (u64)extent * fs->logical_block_size + offset;
                if (ce_offset > fs->volume_size_bytes || ce_bytes > fs->volume_size_bytes - ce_offset) {
                    ok = false;
                    break;
                }

                has_ce = true;
            } else if (nm && read_names) {
                if (bytes < 5u) {
                    ok = false;
                    break;
                }

                const u8 flags = field[4];
                if (flags == 2u || flags == 4u) {
                    ok = bytes == 5u && !result->present;
                    continue;
                }
                const u32 fragment_bytes = bytes - 5u;

                if ((flags & ~1u) || !fragment_bytes || (result->present && !result->continued) || fragment_bytes > VFS_MAX_NAME - 1u - result->length) {
                    ok = false;
                    break;
                }

                for (u32 i = 0; i < fragment_bytes; i++) {
                    if (!field[5u + i] || field[5u + i] == '/') {
                        ok = false;
                        break;
                    }
                }

                if (!ok)
                    break;

                memcpy(result->name + result->length, field + 5, fragment_bytes);
                result->length += fragment_bytes;
                result->name[result->length] = '\0';
                result->present = true;
                result->continued = (flags & 1u) != 0;
            }
        }

        if (!ok || !has_ce)
            break;

        if (areas >= ISO9660_RR_MAX_CE || ce_bytes > ISO9660_RR_MAX_CE_BYTES - total_bytes) {
            ok = false;
            break;
        }

        areas++;
        total_bytes += ce_bytes;
        if (owned)
            kfree(owned);

        owned = kalloc(ce_bytes);
        if (!owned || !block_read_bytes(fs->block_device, ce_offset, owned, ce_bytes)) {
            ok = false;
            break;
        }

        data = owned;
        length = ce_bytes;
    }

    if (owned)
        kfree(owned);

    return ok && !result->continued;
}

static
bool parse_record(iso9660_fsdata_t* fs, const u8* record, u32 length, u64 record_offset, iso9660_entry_t* entry) {
    if (length < 34 || record[0] != length)
        return false;

    const u32 namesize = record[32];
    const u32 padding = (namesize & 1u) ? 0u : 1u;
    if (!namesize || 33u + namesize + padding > length || (padding && record[33 + namesize] != 0))
        return false;

    if ((record[25] & ISO9660_FLAG_MULTI_EXTENT) || record[26] || record[27])
        return false;

    u32 extent, size, sequence;
    if (!read_number(record + 2, 4, &extent) || !read_number(record + 10, 4, &size) || !read_number(record + 28, 2, &sequence) || sequence != 1)
        return false;

    entry->data_offset = ((u64)extent + record[1]) * fs->logical_block_size;
    if (entry->data_offset > fs->volume_size_bytes || size > fs->volume_size_bytes - entry->data_offset)
        return false;

    entry->size = size;
    entry->record_offset = record_offset;
    entry->flags = record[25];
    entry->type = (entry->flags & ISO9660_FLAG_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    if (entry->type == VFS_TYPE_DIR && (!size || size % fs->logical_block_size))
        return false;

    entry->name[0] = entry->raw_name[0] = '\0';
    if (namesize == 1 && record[33] <= 1)
        return entry->type == VFS_TYPE_DIR;

    if (namesize >= VFS_MAX_NAME)
        return false;

    const u8* name = record + 33;
    for (u32 i = 0; i < namesize; i++) {
        if (name[i] < 0x20 || name[i] == '/' || name[i] == 0x7f)
            return false;
        entry->raw_name[i] = (char)name[i];
    }

    entry->raw_name[namesize] = '\0';
    u32 visible = namesize;
    if (entry->type == VFS_TYPE_FILE) {
        for (u32 i = 0; i + 1 < namesize; i++) {
            if (name[i] != ';')
                continue;
            u32 j = i + 1;
            while (j < namesize && name[j] >= '0' && name[j] <= '9')
                j++;
            if (j == namesize) {
                visible = i;
                break;
            }
        }
        if (visible && name[visible - 1] == '.')
            visible--;
    }

    if (!visible)
        return false;

    memcpy(entry->name, name, visible);
    entry->name[visible] = '\0';

    const u32 system_use = 33u + namesize + padding;
    if (fs->rock_ridge && fs->susp_skip <= length - system_use) {
        rr_result_t result = {0};
        const u32 start = system_use + fs->susp_skip;
        if (!read_rock_ridge(fs, record + start, length - start, true, &result))
            return false;
        if (result.present)
            memcpy(entry->name, result.name, result.length + 1u);
    }
    return true;
}

static
bool detect_rock_ridge(iso9660_fsdata_t* fs, const iso9660_entry_t* root) {
    u8* block = kalloc(fs->logical_block_size);
    if (!block)
        return false;
    if (!block_read_bytes(fs->block_device, root->data_offset, block, fs->logical_block_size)) {
        kfree(block);
        return false;
    }
    iso9660_entry_t dot;
    const u32 length = block[0];
    if (length < 34u || length > fs->logical_block_size || block[32] != 1u || block[33] != 0 ||
        !parse_record(fs, block, length, root->data_offset, &dot) ||
        dot.type != VFS_TYPE_DIR || dot.data_offset != root->data_offset || dot.size != root->size) {
        kfree(block);
        return false;
    }
    const u8* area = block + 34u;
    const u32 bytes = length - 34u;
    u32 start = 0;
    if (bytes < 7u || !memeq(area, "SP", 2)) {
        /* Some XA discs prepend a 14-byte System Use header. */
        if (bytes < 21u || !memeq(area + 14u, "SP", 2)) {
            kfree(block);
            return true; /* Plain ISO9660, with no SUSP/Rock Ridge. */
        }
        start = 14u;
    }
    const u8* sp = area + start;
    if (sp[2] != 7u || sp[3] != 1u || sp[4] != 0xbeu || sp[5] != 0xefu) {
        kfree(block);
        return false;
    }
    fs->susp_skip = sp[6];
    rr_result_t result = {0};
    const bool ok = read_rock_ridge(fs, sp, bytes - start, false, &result);
    if (ok)
        fs->rock_ridge = result.identified;
    kfree(block);
    return ok;
}

static
vfs_inode_t* cache_inode(vfs_superblock_t* sb, const iso9660_entry_t* entry) {
    iso9660_fsdata_t* fs = sb->private_data;
    for (iso9660_node_t* n = fs->allocated; n; n = n->next_allocated) {
        if (n->dir_record_offset == entry->record_offset)
            return &n->inode;
    }

    if (!fs->next_ino)
        return nullptr;

    iso9660_node_t* node = kalloc(sizeof(iso9660_node_t));
    if (!node)
        return nullptr;

    memzero(node, sizeof(iso9660_node_t));
    node->inode.ino = fs->next_ino++;
    node->inode.type = entry->type;
    node->inode.size = entry->size;
    node->inode.sb = sb;
    node->inode.vtable = &iso9660_vtable;
    node->inode.private_data = node;
    node->data_offset = entry->data_offset;
    node->dir_record_offset = entry->record_offset;
    node->next_allocated = fs->allocated;
    fs->allocated = node;
    return &node->inode;
}

static
bool scan_directory(vfs_inode_t* dir, const char* name, u64 index, iso9660_entry_t* entry) {
    iso9660_fsdata_t* fs = get_state(dir);
    if (dir->type != VFS_TYPE_DIR || fs->logical_block_size != 2048 || !dir->size || dir->size % 2048)
        return false;

    iso9660_node_t* node = dir->private_data;
    if (node->data_offset > fs->volume_size_bytes || dir->size > fs->volume_size_bytes - node->data_offset)
        return false;

    u8* block = kalloc(2048);
    if (!block)
        return false;

    for (u64 offset = 0; offset < dir->size; offset += 2048) {
        if (!block_read_bytes(fs->block_device, node->data_offset + offset, block, 2048)) {
            kfree(block);
            return false;
        }

        for (u32 position = 0; position < 2048;) {
            const u32 length = block[position];
            if (!length)
                break;

            if (length > 2048u - position || !parse_record(fs, block + position, length, node->data_offset + offset + position, entry)) {
                kfree(block);
                return false;
            }

            position += length;
            if (!entry->name[0] || (entry->flags & 0x04) || same_name(entry->name, ".") || same_name(entry->name, ".."))
                continue;

            if (name) {
                if (!same_name(name, entry->name) && !same_name(name, entry->raw_name))
                    continue;
            } else if (index) {
                index--;
                continue;
            }

            kfree(block);
            return true;
        }
    }

    kfree(block);
    return false;
}

vfs_inode_t* iso9660_find(vfs_inode_t* dir, const char* name) {
    u32 length = 0;
    while (length < VFS_MAX_NAME && name[length])
        length++;

    if (length == VFS_MAX_NAME)
        return nullptr;

    iso9660_entry_t entry;
    return scan_directory(dir, name, 0, &entry) ? cache_inode(dir->sb, &entry) : nullptr;
}

u64 iso9660_read(vfs_inode_t* inode, u64 offset, void* buffer, u64 size) {
    iso9660_fsdata_t* fs = get_state(inode);
    if (inode->type != VFS_TYPE_FILE || !size || offset >= inode->size)
        return 0;

    iso9660_node_t* node = inode->private_data;
    if (node->data_offset > fs->volume_size_bytes || inode->size > fs->volume_size_bytes - node->data_offset)
        return 0;

    u64 count = inode->size - offset;
    if (count > size)
        count = size;

    return block_read_bytes(fs->block_device, node->data_offset + offset, buffer, count) ? count : 0;
}

bool iso9660_readdir(vfs_inode_t* dir, u64 index, vfs_dirent_t* out) {
    iso9660_entry_t entry;
    if (!scan_directory(dir, nullptr, index, &entry))
        return false;

    vfs_inode_t* inode = cache_inode(dir->sb, &entry);
    if (!inode)
        return false;

    memzero(out, sizeof(vfs_dirent_t));
    u32 length = 0;
    while (entry.name[length])
        length++;

    memcpy(out->name, entry.name, length + 1);
    out->type = inode->type;
    out->ino = inode->ino;
    return true;
}

void iso9660_destroy_unmounted(vfs_superblock_t* sb) {
    if (!sb || sb->mountpoint)
        return;

    iso9660_fsdata_t* fs = sb->private_data;
    if (fs) {
        for (iso9660_node_t* node = fs->allocated; node;) {
            iso9660_node_t* next = node->next_allocated;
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
    iso9660_destroy_unmounted(sb);
    return false;
}

bool iso9660_create(block_device_t* source, vfs_superblock_t** out) {
    if (!out)
        return false;

    *out = nullptr;
    u64 capacity;
    if (!block_get_size_bytes(source, &capacity) || capacity < ISO9660_DESCRIPTOR_START_BYTE + 2048)
        return false;

    vfs_superblock_t* sb = kalloc(sizeof(*sb));
    if (!sb)
        return false;

    memzero(sb, sizeof(vfs_superblock_t));

    iso9660_fsdata_t* fs = kalloc(sizeof(iso9660_fsdata_t));
    if (!fs)
        return fail_creation(sb);

    memzero(fs, sizeof(*fs));
    sb->private_data = fs;
    fs->block_device = source;
    fs->next_ino = 1;

    bool primary = false, terminator = false;
    u64 root_offset = 0, descriptor_end = 0;
    for (u32 i = 0; i < 256; i++) {
        const u64 offset = ISO9660_DESCRIPTOR_START_BYTE + (u64)i * 2048;
        iso9660_volume_header_t header;
        if (offset > capacity || 2048 > capacity - offset)
            break;

        if (!block_read_bytes(source, offset, &header, sizeof(header)) || !memeq(header.identifier_raw, ISO9660_STANDARD_IDENTIFIER, 5) || header.version != ISO9660_DESCRIPTOR_VERSION)
            return fail_creation(sb);

        if (header.type == ISO9660_PRIMARY_VOLUME_DESCRIPTOR && !primary) {
            if (!block_read_bytes(source, offset, &fs->pvd, sizeof(fs->pvd)) || !memeq(&fs->pvd.header, &header, sizeof(header)))
                return fail_creation(sb);

            primary = true;
            root_offset = offset + 156;
        }

        if (header.type == ISO9660_VOLUME_DESCRIPTOR_SET_TERMINATOR) {
            terminator = true;
            descriptor_end = offset + 2048;
            break;
        }
    }

    if (!primary || !terminator)
        return fail_creation(sb);

    const u8* pvd = (const u8*)&fs->pvd;
    u32 blocks, block_size, set_size, sequence;
    if (!read_number(pvd + 80, 4, &blocks) || !blocks ||
        !read_number(pvd + 128, 2, &block_size) || block_size != 2048 ||
        !read_number(pvd + 120, 2, &set_size) || set_size != 1 ||
        !read_number(pvd + 124, 2, &sequence) || sequence != 1 || pvd[881] != 1)
        return fail_creation(sb);

    fs->logical_block_size = block_size;
    fs->volume_size_bytes = (u64)blocks * block_size;
    if (fs->volume_size_bytes > capacity || descriptor_end > fs->volume_size_bytes)
        return fail_creation(sb);

    const u8* root_record = fs->pvd.directory_entry_root;
    iso9660_entry_t entry;
    if (root_record[0] != 34 || root_record[33] != 0 ||
        !parse_record(fs, root_record, 34, root_offset, &entry) ||
        entry.type != VFS_TYPE_DIR || (entry.flags & 0x04))
        return fail_creation(sb);

    if (!detect_rock_ridge(fs, &entry))
        return fail_creation(sb);

    vfs_inode_t* root = cache_inode(sb, &entry);
    if (!root)
        return fail_creation(sb);

    fs->root_node = root->private_data;
    sb->root = vfs_dentry_create(nullptr, "/", root);
    if (!sb->root)
        return fail_creation(sb);

    *out = sb;
    return true;
}