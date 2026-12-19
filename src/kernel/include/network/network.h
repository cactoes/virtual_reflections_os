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
#include "thread.h"

typedef struct __network_device_vtable {
    bool (*packet_ready)(void* ctx);
    bool (*consume_single_packet)(void* ctx, u8** buffer, u64* size);
    bool (*send_single_packet)(void* ctx, u8* data, u64 size);
} network_device_vtable_t;

typedef struct __network_device {
    bool link_up;

    u8 mac[6];
    u32 ip;

    const network_device_vtable_t* vtable;
    void* ctx;
} network_device_t;

typedef struct __network_devices network_device_storage_t;

struct __network_devices {
    network_device_t* device;
    struct __network_devices* next;
};

typedef struct __network_interface_controller {
    vthread_t thread;
} network_interface_controller_t;

bool bind_network_devices(dynamic_array_t* pci_devices);

bool nic_send(network_device_t* source, u8* data, u64 size);
bool nic_init(network_interface_controller_t* nic);

#endif // NETWORK_H