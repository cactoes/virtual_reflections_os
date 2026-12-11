//==========================================
/// @file       network.h
/// @brief      
//==========================================

#pragma once

#ifndef NETWORK_H
#define NETWORK_H

#include "libtype.h"
#include "libarray.h"
#include "pcie.h"

typedef struct __network_device_vtable {
    bool (*packet_ready)(void* ctx);
    bool (*consume_single_packet)(void* ctx, u8** buffer, u64* size);
    bool (*send_single_packet)(void* ctx, u8* data, u64 size);
} network_device_vtable_t;

typedef struct __network_device {
    bool link_up;

    u8 mac[6];

    const network_device_vtable_t* vtable;
    void* ctx;
} network_device_t;

typedef struct __network_devices network_device_storage_t;

struct __network_devices {
    network_device_t* device;
    struct __network_devices* next;
};

bool bind_network_devices(dynamic_array_t* pci_devices);

#endif // NETWORK_H