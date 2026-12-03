#include "filesystem/vfs.h"

u64 __fprintf_impl(u64 fd, const char* string, u64 size) {
    return vfs_write(fd, string, size);
}