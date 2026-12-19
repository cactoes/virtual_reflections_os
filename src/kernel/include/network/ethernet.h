//==========================================
/// @file       ethernet.h
/// @brief      
//==========================================

#pragma once

#ifndef ETHERNET_H
#define ETHERNET_H

#define ETHERNET_TYPE_IPV4      0x0800
#define ETHERNET_TYPE_ARP       0x0806

#define ETHERNET_HEADER_SIZE    14
#define ETHERNET_MAX_PAYLOAD    1500
#define ETHERNET_MAX_FRAME      (ETHERNET_HEADER_SIZE + ETHERNET_MAX_PAYLOAD)

#include "libtype.h"
#include "libdef.h"
#include "network/network.h"

typedef struct __ethernet_header {
    u8 dst[6];
    u8 src[6];
    u16 type;
} __packed ethernet_header_t;

bool ethernet_send(network_device_t* device, u8 mac[6], u16 type, const u8* data, u64 size);
bool ethernet_receive(network_device_t* device, const u8* data, u64 size);

#endif // ETHERNET_H