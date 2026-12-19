#include "network/arp.h"
#include "libmap.h"
#include "libmem.h"
#include "timer.h"
#include "network/ethernet.h"

static hashmap_t arp_lookup_table;
static const u8 broadcast_mac[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

bool insert_arp_entry(arp_entry_t entry) {
    if (arp_lookup_table.capacity == 0)
        if (!hashmap_init(&arp_lookup_table, ARP_MAX_ENTRIES, sizeof(arp_entry_t)))
            return false;

    if (arp_lookup_table.size >= ARP_MAX_ENTRIES)
        return false;

    return hashmap_insert(&arp_lookup_table, entry.ip, &entry);
}

bool arp_send(network_device_t* device, u32 ip) {
    if (!device)
        return false;

    arp_header_t packet = { 0 };
    packet.hardware_type = bswap16(ARP_HTYPE_ETHERNET);
    packet.protocol_type = bswap16(ARP_PTYPE_IPV4);
    packet.hardware_size = 6;
    packet.protocol_size = 4;
    packet.opcode = bswap16(ARP_OP_REQUEST);
    memcpy(packet.sender_mac, device->mac, 6);
    packet.sender_ip = bswap32(device->ip);
    packet.target_ip = bswap32(ip);

    return ethernet_send(device, (u8*)broadcast_mac, ETHERNET_TYPE_ARP, (const u8*)&packet, sizeof(arp_header_t));
}

bool arp_receive(network_device_t* device, const u8* data, u64 size) {
    if (!device || !data || size < sizeof(arp_header_t))
        return false;

    const arp_header_t* header = (const arp_header_t*)data;

    if (bswap16(header->hardware_type) != ARP_HTYPE_ETHERNET ||
        bswap16(header->protocol_type) != ARP_PTYPE_IPV4 ||
        header->hardware_size != 6 || header->protocol_size != 4)
        return false;

    if (bswap16(header->opcode) == ARP_OP_REQUEST && bswap32(header->target_ip) == device->ip && device->ip != 0) {
        arp_header_t packet = { 0 };
        packet.hardware_type = bswap16(ARP_HTYPE_ETHERNET);
        packet.protocol_type = bswap16(ARP_PTYPE_IPV4);
        packet.hardware_size = 6;
        packet.protocol_size = 4;
        packet.opcode = bswap16(ARP_OP_REPLY);
        memcpy(packet.sender_mac, device->mac, 6);
        packet.sender_ip = bswap32(device->ip);
        memcpy(packet.target_mac, header->sender_mac, 6);
        packet.target_ip = header->sender_ip;

        return ethernet_send(device, (u8*)header->sender_mac, ETHERNET_TYPE_ARP, (const u8*)&packet, sizeof(arp_header_t));
    }

    if (bswap16(header->opcode) == ARP_OP_REPLY) {
        arp_entry_t entry = { 0 };
        entry.ip = bswap32(header->sender_ip);
        memcpy(entry.mac, header->sender_mac, 6);
        entry.last_updated = get_local_timer_ticks();

        return insert_arp_entry(entry);
    }

    return false;
}

bool get_arp_entry(u32 ip, arp_entry_t* entry) {
    if (arp_lookup_table.capacity == 0)
        return nullptr;

    return hashmap_get(&arp_lookup_table, ip, entry);
}