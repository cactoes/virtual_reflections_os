#include "network/ethernet.h"
#include "network/arp.h"
#include "libmem.h"
#include "network/ipv4.h"

static
bool is_broadcast(const u8* mac) {
    for (u64 i = 0; i < 6; i++)
        if (mac[i] != 0xff)
            return false;

    return true;
}

bool ethernet_send(network_device_t* device, u8 mac[6], u16 type, const u8* data, u64 size) {
    if (!device || size > ETHERNET_MAX_FRAME || !data)
        return false;

    const u64 frame_size = sizeof(ethernet_header_t) + size;
    void* frame = kalloc(frame_size);
    if (!frame)
        return false;

    ethernet_header_t* header = (ethernet_header_t*)frame;
    memcpy(header->dst, mac, 6);
    memcpy(header->src, device->mac, 6);
    header->type = bswap16(type);

    if (size != 0)
        memcpy(frame + sizeof(ethernet_header_t), data, size);

    bool result = nic_send(device, frame, frame_size);
    kfree(frame);

    return result;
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
            return ipv4_receive(device, payload, payload_size);
        case ETHERNET_TYPE_ARP:
            return arp_receive(device, payload, payload_size);
    }

    return false;
}