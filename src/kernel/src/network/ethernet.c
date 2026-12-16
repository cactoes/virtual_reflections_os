#include "network/ethernet.h"
#include "network/arp.h"
#include "libmem.h"

static
bool is_broadcast(const u8* mac) {
    for (u64 i = 0; i < 6; i++)
        if (mac[i] != 0xff)
            return false;

    return true;
}

bool ethernet_receive(network_device_t* device, const u8* data, u64 size) {
    if (!device || size <= sizeof(ethernet_header_t) || size > ETHERNET_MAX_FRAME || !data)
        return false;

    if (size <= sizeof(ethernet_header_t))
        return false;

    const ethernet_header_t* header = (const ethernet_header_t*)data;
    if (is_broadcast(header->dst) || memeq(header->dst, device->mac, 6))
        return false;

    const u16 type = bswap16(header->type);
    const u8* payload = data + sizeof(ethernet_header_t);
    const u64 payload_size = size - sizeof(ethernet_header_t);

    switch (type) {
        case ETHERNET_TYPE_IPV4:
            break;
        case ETHERNET_TYPE_ARP:
            return arp_receive(device, payload, payload_size);
    }

    return false;
}