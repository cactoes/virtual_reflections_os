//==========================================
/// @file       arp.h
/// @brief      
//==========================================

#pragma once

#ifndef ARP_H
#define ARP_H

#define ARP_HTYPE_ETHERNET      1
#define ARP_PTYPE_IPV4          0x0800
#define ARP_OP_REQUEST          1
#define ARP_OP_REPLY            2

#define ARP_MAX_ENTRIES         32

#include "libtype.h"
#include "libdef.h"
#include "network/network.h"

typedef struct __arp_header {
    u16 hardware_type;
    u16 protocol_type;
    u8 hardware_size;
    u8 protocol_size;
    u16 opcode;
    u8 sender_mac[6];
    u32 sender_ip;
    u8 target_mac[6];
    u32 target_ip;
} __packed arp_header_t;

typedef struct __arp_entry {
    u32 ip;
    u8 mac[6];
    u64 last_updated;
} arp_entry_t;

bool insert_arp_entry(arp_entry_t entry);
bool arp_send(network_device_t* device, u32 ip);
bool arp_receive(network_device_t* device, const u8* data, u64 size);
bool get_arp_entry(u32 ip, arp_entry_t* entry);

#endif // ARP_H