//==========================================
/// @file       network.h
/// @brief      
//==========================================

#pragma once

#ifndef NETWORK_H
#define NETWORK_H

// TODO @since 19/12/2026 -- 03:37
// replace with device mtu
#define ETHERNET_DEFAULT_MTU 1500

#define TO_IP(a0, a1, a2, a3)   ((((u32)(a0) & 0xff) << 24) | (((u32)(a1) & 0xff) << 16) | (((u32)(a2) & 0xff) << 8) | (((u32)(a3) & 0xff) << 0))

#include "libtype.h"
#include "libarray.h"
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
    u32 subnet_mask;
    u32 gateway;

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