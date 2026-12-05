//==========================================
/// @file       vfs.h
/// @brief      
//==========================================

#pragma once

#ifndef VFS_HP
#define VFS_HP

#define VFS_MAX_NAME    256
#define VFS_MAX_PATH    256

#define VFS_OP_READ      (1u << 0)
#define VFS_OP_WRITE     (1u << 1)

#define VFS_FD_STDIN    (vfs_fd_t)0u
#define VFS_FD_STDOUT   (vfs_fd_t)1u
#define VFS_FD_STDERR   (vfs_fd_t)2u
#define VFS_FD_INVALID  (vfs_fd_t)((u64)-1)

#include "libtype.h"
#include "libmap.h"
#include "process.h"

typedef u64 vfs_fd_t;

typedef struct __vfs_superblock vfs_superblock_t;
typedef struct __vfs_inode vfs_inode_t;
typedef struct __vfs_dentry vfs_dentry_t;
typedef struct __vfs_file vfs_file_t;

typedef enum __vfs_type {
    VFS_TYPE_FILE = 1,
    VFS_TYPE_DIR,
    VFS_TYPE_DEVICE
} vfs_type_t;

typedef struct __vfs_dirent {
    char name[VFS_MAX_NAME];
    vfs_type_t type;
    u64 ino;
} vfs_dirent_t;

typedef struct __vfs_inode_vtable {
    vfs_inode_t*(*find)(vfs_inode_t* dir, const char* name);

    u64(*read)(vfs_inode_t* inode, u64 offset, void* buffer, u64 size);
    u64(*write)(vfs_inode_t* inode, u64 offset, const void* buffer, u64 size);

    bool(*readdir)(vfs_inode_t* dir, u64 index, vfs_dirent_t* out);
    bool (*mkdir)(vfs_inode_t* dir, const char* name);
} vfs_inode_vtable_t;

struct __vfs_superblock {
    vfs_dentry_t* root;
    vfs_dentry_t* mountpoint;
    void* private_data;
};

struct __vfs_inode {
    u64 ino;
    vfs_type_t type;
    u64 size;
    vfs_superblock_t* sb;
    const vfs_inode_vtable_t* vtable;
    void* private_data;
};

struct __vfs_dentry {
    char name[VFS_MAX_NAME];
    vfs_dentry_t* parent;
    vfs_dentry_t* children;
    vfs_dentry_t* next_sibling;
    vfs_inode_t* inode;
    vfs_superblock_t* mounted;
};

struct __vfs_file {
    vfs_dentry_t* dentry;
    u64 offset;
    u32 flags;
    u64 refs;
};

typedef struct __root_mount_move {
    vfs_dentry_t* source;
    vfs_dentry_t* target;
    struct __root_mount_move* next;
} root_mount_move_t;

bool vfs_mount_root(vfs_superblock_t* sb);
vfs_dentry_t* vfs_resolve(const char* path);
vfs_dentry_t* vfs_dentry_create(vfs_dentry_t* parent, const char* name, vfs_inode_t* inode);
bool vfs_mount(const char* path, vfs_superblock_t* sb);

void vfs_init();

bool vfs_open(const char* path, u32 flags, vfs_fd_t* out);
bool vfs_open_ex(const char* path, u32 flags, vfs_fd_t fd);
u64 vfs_read(vfs_fd_t file, void* buffer, u64 size);
u64 vfs_write(vfs_fd_t file, const void* buffer, u64 size);
u64 vfs_get_size(vfs_fd_t file);
bool vfs_mkdir(const char* path);
bool vfs_readdir(const char* path, u64 index, vfs_dirent_t* out);
void vfs_close_ex(hashmap_t* map, vfs_fd_t file);
void vfs_close(vfs_fd_t file);

bool vfs_is_mounted(const vfs_superblock_t* sb);
bool vfs_move_mount(const char* source_path, const char* target_path);
bool vfs_switch_root(const char* new_root_path, vfs_superblock_t* mounts_fs);

bool vfs_copy_file_handles(process_t* source, process_t* target);

#endif // VFS_HP