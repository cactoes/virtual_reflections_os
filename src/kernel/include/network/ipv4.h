//==========================================
/// @file       ipv4.h
/// @brief      
//==========================================

#pragma once

#ifndef IPV4_H
#define IPV4_H

#define IPV4_PROTOCOL_ICMP      1
#define IPV4_PROTOCOL_TCP       6
#define IPV4_PROTOCOL_UDP       17

#define IPV4_VERSION            4

#define IPV4_MIN_HEADER_SIZE    20

#define BROADCAST_IPV4          TO_IP(255, 255, 255, 255)

#define IPV4_ARP_TIMEOUT_TICKS          5000u
#define IPV4_ARP_RETRY_INTERVAL_TICKS   1000u

#include "libtype.h"
#include "network/network.h"

typedef struct __ipv4_header {
    u8 version_ihl;
    u8 tos;
    u16 total_length;
    u16 identification;
    u16 flags_fragment;
    u8 ttl;
    u8 protocol;
    u16 header_checksum;
    u32 src_addr;
    u32 dst_addr;
} __packed ipv4_header_t;

bool ipv4_send(network_device_t* device, const u8* data, u64 size, u32 dst_addr, u8 protocol);
bool ipv4_receive(network_device_t* device, const u8* data, u64 size);

#endif // IPV4_H