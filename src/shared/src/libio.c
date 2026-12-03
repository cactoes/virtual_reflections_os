#include "libio.h"
#include "libstring.h"

// forward declare
u64 __fprintf_impl(u64 fd, const char* string, u64 size);

void fprintf(u64 fd, const char* fmt, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    u64 length = vsprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    if (length >= sizeof(buffer))
        length = sizeof(buffer) - 1;

    __fprintf_impl(fd, buffer, length);
}