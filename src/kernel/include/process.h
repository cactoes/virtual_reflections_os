//==========================================
/// @file       process.h
/// @brief      
//==========================================

#pragma once

#ifndef PROCESS_H
#define PROCESS_H

#include "libtype.h"
#include "memory/generic.h"
#include "sync/spinlock.h"
#include "libmap.h"

typedef struct __process {
    u64 id;
    void* page_table;
    virtual_heap_t user_heap;
    spinlock_t lock;
    hashmap_t file_handles;
} process_t;

#endif // PROCESS_H