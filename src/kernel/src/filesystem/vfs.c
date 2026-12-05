#include "filesystem/vfs.h"
#include "memory/generic.h"
#include "libstring.h"
#include "libmem.h"
#include "thread.h"
#include "processor/cpu_direct.h"

static vfs_dentry_t* global_root;
static bool root_switched;
static hashmap_t kernel_file_handles;

static
vfs_dentry_t* follow_mounts(vfs_dentry_t* dentry) {
    while (dentry->mounted)
        dentry = dentry->mounted->root;

    return dentry;
}

bool vfs_is_mounted(const vfs_superblock_t* sb) {
    return sb && (sb->mountpoint || sb->root == global_root);
}

static
bool available_superblock(vfs_superblock_t* sb) {
    return sb && sb->root && sb->root->inode && sb->root->inode->type == VFS_TYPE_DIR && sb->root->inode->sb == sb && !vfs_is_mounted(sb) && !sb->root->mounted && !sb->root->parent;
}

static
bool available_mountpoint(vfs_dentry_t* point) {
    if (!point || !point->inode || point->inode->type != VFS_TYPE_DIR || point == global_root || point->mounted)
        return false;

    vfs_superblock_t* sb = point->inode->sb;
    return !sb || point != sb->root || !sb->mountpoint;
}

static
bool inside_mount(vfs_dentry_t* point, const vfs_superblock_t* sb) {
    while (point) {
        if (point == sb->root)
            return true;

        vfs_superblock_t* owner = point->inode ? point->inode->sb : nullptr;
        if (owner && point == owner->root && owner->mountpoint)
            point = owner->mountpoint;
        else
            point = point->parent;
    }

    return false;
}

static
void move_mount_binding(vfs_dentry_t* source, vfs_dentry_t* target) {
    vfs_superblock_t* sb = source->mounted;
    target->mounted = sb;
    sb->mountpoint = target;
    source->mounted = nullptr;
}

bool vfs_move_mount(const char* source_path, const char* target_path) {
    vfs_dentry_t* root = vfs_resolve(source_path);
    if (!root || !root->inode || !root->inode->sb || root == global_root)
        return false;

    vfs_superblock_t* sb = root->inode->sb;
    vfs_dentry_t* source = sb->mountpoint;
    if (root != sb->root || !source || source->mounted != sb || root->mounted)
        return false;

    vfs_dentry_t* target = vfs_resolve(target_path);
    if (!available_mountpoint(target) || inside_mount(target, sb))
        return false;

    move_mount_binding(source, target);
    return true;
}

static
void free_root_moves(root_mount_move_t* moves) {
    while (moves) {
        root_mount_move_t* next = moves->next;
        kfree(moves);
        moves = next;
    }
}

static
vfs_dentry_t* dentry_lookup(vfs_dentry_t* dir, const char* name) {
    if (!dir || !dir->inode || dir->inode->type != VFS_TYPE_DIR)
        return nullptr;

    for (vfs_dentry_t* child = dir->children; child; child = child->next_sibling) {
        if (streq(child->name, name))
            return child;
    }

    const vfs_inode_vtable_t* vtable = dir->inode->vtable;
    if (!vtable || !vtable->find)
        return nullptr;

    vfs_inode_t* inode = vtable->find(dir->inode, name);
    if (!inode)
        return nullptr;

    if (inode->type == VFS_TYPE_DIR) {
        for (vfs_dentry_t* child = dir->children; child; child = child->next_sibling) {
            if (child->inode == inode)
                return child;
        }
    }

    return vfs_dentry_create(dir, name, inode);
}

vfs_dentry_t* vfs_resolve(const char* path) {
    if (!global_root || !path || path[0] != '/')
        return nullptr;

    vfs_dentry_t* current = follow_mounts(global_root);
    const char* p = path;
    char name[VFS_MAX_NAME];

    while (*p) {
        while (*p == '/')
            p++;

        if (!*p)
            break;

        u64 length = 0;
        while (p[length] && p[length] != '/')
            length++;

        if (length >= VFS_MAX_NAME)
            return nullptr;

        memcpy(name, p, length);
        name[length] = '\0';
        p += length;

        if (streq(name, "."))
            continue;

        if (streq(name, "..")) {
            while (current == current->inode->sb->root && current->inode->sb->mountpoint)
                current = current->inode->sb->mountpoint;

            if (current->parent)
                current = current->parent;

            continue;
        }

        if (current->inode->type != VFS_TYPE_DIR)
            return nullptr;

        current = dentry_lookup(current, name);
        if (!current)
            return nullptr;

        current = follow_mounts(current);
    }

    return current;
}

bool vfs_mount_root(vfs_superblock_t* sb) {
    if (global_root || !available_superblock(sb))
        return false;

    global_root = sb->root;
    return true;
}

vfs_dentry_t* vfs_dentry_create(vfs_dentry_t* parent, const char* name, vfs_inode_t* inode) {
    if (!name || !inode)
        return nullptr;

    const u64 length = strlen(name);
    if (length >= VFS_MAX_NAME)
        return nullptr;

    vfs_dentry_t* dentry = kalloc(sizeof(vfs_dentry_t));
    if (!dentry)
        return nullptr;

    memzero(dentry, sizeof(vfs_dentry_t));
    memcpy(dentry->name, name, length + 1);
    dentry->parent = parent;
    dentry->inode = inode;

    if (parent) {
        dentry->next_sibling = parent->children;
        parent->children = dentry;
    }

    return dentry;
}

bool vfs_mount(const char* path, vfs_superblock_t* sb) {
    if (!available_superblock(sb))
        return false;

    vfs_dentry_t* point = vfs_resolve(path);
    if (!available_mountpoint(point) || inside_mount(point, sb))
        return false;

    point->mounted = sb;
    sb->mountpoint = point;
    return true;
}

void vfs_init() {
    hashmap_init(&kernel_file_handles, 4, sizeof(vfs_file_t*));
}

static
vfs_fd_t get_next_fd(hashmap_t* map) {
    // optimize later ik its slow

    vfs_fd_t fd;
    vfs_file_t* out_file;
    for (u64 i = VFS_FD_STDERR + 1; i < VFS_FD_INVALID; i++)
        if (!hashmap_get(map, i, &out_file))
            return i;

    return VFS_FD_INVALID;
}

static
hashmap_t* get_map_for_current_process() {
    cpu_t* cpu = get_current_cpu();
    vthread_t* thread = cpu->current_thread;
    if (!thread)
        return nullptr;

    if (thread->context_type == VTHREAD_CONTEXT_KERNEL)
        return &kernel_file_handles;

    if (!thread->process)
        return nullptr;

    return &thread->process->file_handles;
}

static
vfs_file_t* get_file_from_fd(hashmap_t* map, vfs_fd_t fd) {
    vfs_file_t* pfile;
    if (!hashmap_get(map, fd, &pfile))
        return nullptr;

    return pfile;
}

bool vfs_open(const char* path, u32 flags, vfs_fd_t* out) {
    if (!out)
        return false;

    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return false;

    vfs_fd_t next_fd = get_next_fd(map);
    if (next_fd == VFS_FD_INVALID)
        return false;

    vfs_dentry_t* dentry = vfs_resolve(path);
    if (!dentry)
        return false;

    vfs_file_t* file = kalloc(sizeof(vfs_file_t));
    if (!file)
        return false;

    memzero(file, sizeof(vfs_file_t));
    file->dentry = dentry;
    file->flags = flags;
    file->offset = 0;
    file->refs = 1;

    if (!hashmap_insert(map, next_fd, &file))
        return false;

    *out = next_fd;
    return true;
}

bool vfs_open_ex(const char* path, u32 flags, vfs_fd_t fd) {
    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return false;

    vfs_file_t* _pfile;
    if (hashmap_get(map, fd, &_pfile))
        return false;

    vfs_dentry_t* dentry = vfs_resolve(path);
    if (!dentry)
        return false;

    vfs_file_t* file = kalloc(sizeof(vfs_file_t));
    if (!file)
        return false;

    memzero(file, sizeof(vfs_file_t));
    file->dentry = dentry;
    file->flags = flags;
    file->offset = 0;
    file->refs = 1;

    if (!hashmap_insert(map, fd, &file)) {
        kfree(file);
        return false;
    }

    return true;
}

u64 vfs_read(vfs_fd_t file, void* buffer, u64 size) {
    if ((!buffer && size != 0))
        return 0;

    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return 0;

    vfs_file_t* pfile = get_file_from_fd(map, file);
    if (!pfile)
        return 0;

    if (!(pfile->flags & VFS_OP_READ))
        return 0;

    vfs_inode_t* inode = pfile->dentry->inode;
    if (inode->type == VFS_TYPE_DIR)
        return 0;

    if (!inode->vtable || !inode->vtable->read)
        return 0;

    const u64 count = inode->vtable->read(inode, pfile->offset, buffer, size);
    if (count > 0)
        pfile->offset += (u64)count;

    return count;
}

u64 vfs_write(vfs_fd_t file, const void* buffer, u64 size) {
    if ((!buffer && size != 0))
        return 0;

    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return 0;

    vfs_file_t* pfile = get_file_from_fd(map, file);
    if (!pfile)
        return 0;

    if (!(pfile->flags & VFS_OP_WRITE))
        return 0;

    vfs_inode_t* inode = pfile->dentry->inode;
    if (inode->type == VFS_TYPE_DIR)
        return 0;

    if (!inode->vtable || !inode->vtable->write)
        return 0;

    const u64 count = inode->vtable->write(inode, pfile->offset, buffer, size);
    if (count > 0)
        pfile->offset += (u64)count;

    return count;
}

u64 vfs_get_size(vfs_fd_t file) {
    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return 0;

    vfs_file_t* pfile = get_file_from_fd(map, file);
    if (!pfile)
        return 0;

    const vfs_inode_t* inode = pfile->dentry->inode;
    if (inode->type == VFS_TYPE_DIR)
        return 0;

    if (inode->type != VFS_TYPE_FILE)
        return 0;

    return inode->size;
}

bool vfs_mkdir(const char* path) {
    if (path[0] != '/')
        return false;

    u64 length = 0;
    while (length < VFS_MAX_PATH && path[length])
        length++;

    if (length == VFS_MAX_PATH)
        return false;

    while (length > 1 && path[length - 1] == '/')
        length--;

    if (length <= 1)
        return false;

    u64 name_start = length;
    while (name_start && path[name_start - 1] != '/')
        name_start--;

    const u64 name_length = length - name_start;
    if (!name_length || name_length >= VFS_MAX_NAME)
        return false;

    char name[VFS_MAX_NAME];
    memcpy(name, path + name_start, name_length);
    name[name_length] = '\0';
    if (streq(name, ".") || streq(name, ".."))
        return false;

    char* parent_path = kalloc(name_start + 1);
    if (!parent_path)
        return false;

    memcpy(parent_path, path, name_start);
    parent_path[name_start] = '\0';
    vfs_dentry_t* parent = vfs_resolve(parent_path);
    kfree(parent_path);

    if (!parent || !parent->inode || parent->inode->type != VFS_TYPE_DIR)
        return false;

    const vfs_inode_vtable_t* vtable = parent->inode->vtable;
    if (!vtable->mkdir)
        return false;

    for (vfs_dentry_t* child = parent->children; child; child = child->next_sibling) {
        if (streq(child->name, name))
            return false;
    }

    if (vtable->find && vtable->find(parent->inode, name))
        return false;

    return vtable->mkdir(parent->inode, name);
}

bool vfs_readdir(const char* path, u64 index, vfs_dirent_t* out) {
    if (!path || !out)
        return false;

    vfs_dentry_t* dir = vfs_resolve(path);
    if (!dir || !dir->inode)
        return false;

    vfs_inode_t* inode = dir->inode;
    if (inode->type != VFS_TYPE_DIR || !inode->vtable || !inode->vtable->readdir)
        return false;

    return inode->vtable->readdir(inode, index, out);
}

void vfs_close_ex(hashmap_t* map, vfs_fd_t file) {
    vfs_file_t* pfile = get_file_from_fd(map, file);
    if (!pfile)
        return;

    pfile->refs -= 1;

    (void)hashmap_remove(map, file);

    if (pfile->refs == 0)
        kfree(pfile);
}

void vfs_close(vfs_fd_t file) {
    hashmap_t* map = get_map_for_current_process();
    if (!map)
        return;

    vfs_close_ex(map, file);
}

bool vfs_switch_root(const char* new_root_path, vfs_superblock_t* mounts_fs) {
    if (!global_root || root_switched || !new_root_path || !available_superblock(mounts_fs))
        return false;

    vfs_dentry_t* old_mnt = vfs_resolve("/mnt");
    vfs_dentry_t* new_root = vfs_resolve(new_root_path);
    if (!old_mnt || !old_mnt->inode || old_mnt->inode->type != VFS_TYPE_DIR ||
        !new_root || !new_root->inode || !new_root->inode->sb || new_root == global_root)
        return false;

    vfs_superblock_t* sb = new_root->inode->sb;
    vfs_dentry_t* boot_point = sb->mountpoint;
    if (new_root != sb->root || !boot_point || boot_point->parent != old_mnt ||
        boot_point->mounted != sb || new_root->mounted)
        return false;

    vfs_dentry_t* new_mnt = dentry_lookup(new_root, "mnt");
    if (!available_mountpoint(new_mnt))
        return false;

    const vfs_inode_vtable_t* table = mounts_fs->root->inode->vtable;
    vfs_dirent_t entry;
    if (!table || !table->mkdir || !table->find || !table->readdir || mounts_fs->root->children || table->readdir(mounts_fs->root->inode, 0, &entry))
        return false;

    bool boot_found = false;
    root_mount_move_t* moves = nullptr;
    for (vfs_dentry_t* child = old_mnt->children; child; child = child->next_sibling) {
        if (child == boot_point) {
            boot_found = true;
            continue;
        }

        if (!child->mounted)
            continue;

        vfs_superblock_t* mounted = child->mounted;
        if (!mounted->root || !mounted->root->inode || mounted->root->inode->sb != mounted ||
            mounted->mountpoint != child || mounted->root->mounted ||
            mounted->root->inode->type != VFS_TYPE_DIR || mounted->root == global_root) {
            free_root_moves(moves);
            return false;
        }

        if (!table->mkdir(mounts_fs->root->inode, child->name)) {
            free_root_moves(moves);
            return false;
        }

        vfs_dentry_t* target = dentry_lookup(mounts_fs->root, child->name);
        if (!available_mountpoint(target)) {
            free_root_moves(moves);
            return false;
        }

        root_mount_move_t* move = kalloc(sizeof(root_mount_move_t));
        if (!move) {
            free_root_moves(moves);
            return false;
        }

        move->source = child;
        move->target = target;
        move->next = moves;
        moves = move;
    }

    if (!boot_found) {
        free_root_moves(moves);
        return false;
    }

    new_mnt->mounted = mounts_fs;
    mounts_fs->mountpoint = new_mnt;
    for (root_mount_move_t* move = moves; move; move = move->next)
        move_mount_binding(move->source, move->target);

    boot_point->mounted = nullptr;
    sb->mountpoint = nullptr;
    new_root->parent = nullptr;
    new_root->name[0] = '/';
    new_root->name[1] = '\0';
    global_root = new_root;
    root_switched = true;
    free_root_moves(moves);
    return true;
}

bool vfs_copy_file_handles(process_t* source, process_t* target) {
    if (!target || target->file_handles.size != 0)
        return false;

    hashmap_t* source_map = source ? &source->file_handles : &kernel_file_handles;
    hashmap_t copied_map;
    if (!hashmap_init(&copied_map, source_map->capacity, sizeof(vfs_file_t*)))
        return false;

    bool copied = true;

    for (u64 i = 0; i < source_map->capacity; i++) {
        hashmap_entry_t* entry = &source_map->entries[i];
        if (entry->state != HASHMAP_SLOT_OCCUPIED)
            continue;

        vfs_file_t* file;
        memcpy(&file, entry->value, sizeof(file));

        if (!hashmap_insert(&copied_map, entry->key, &file)) {
            copied = false;
            break;
        }

        file->refs += 1;
    }

    if (!copied) {
        for (u64 i = 0; i < copied_map.capacity; i++) {
            hashmap_entry_t* entry = &copied_map.entries[i];
            if (entry->state != HASHMAP_SLOT_OCCUPIED)
                continue;

            vfs_close_ex(&copied_map, entry->key);
        }

        hashmap_free(&copied_map);
        return false;
    }

    hashmap_free(&target->file_handles);
    target->file_handles = copied_map;

    return true;
}