//==========================================
/// @file       syscall.h
/// @brief      
//==========================================

#pragma once

#ifndef SYSCALL_H
#define SYSCALL_H

#define SYSCALL_OK 0

#define SYSCALL_TERMINATE_THREAD    1
#define SYSCALL_WRITE               2

#include "libtype.h"

u64 syscall_dispatch(u64 n, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);

#endif // SYSCALL_H