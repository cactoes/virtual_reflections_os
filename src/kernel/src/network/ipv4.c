#include "network/ipv4.h"
#include "network/arp.h"
#include "libmem.h"
#include "timer.h"
#include "network/ethernet.h"
#include "processor/cpu_direct.h"

static
u16 ipv4_checksum(const void* data, u64 len) {
    const u8* bytes = (const u8*)data;
    u32 sum = 0;

    while (len >= 2) {
        sum += ((u16)bytes[0] << 8) | bytes[1];
        bytes += 2;
        len -= 2;
    }

    if (len == 1)
        sum += (u16)bytes[0] << 8;

    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);

    return (u16)~sum;
}

static
bool is_local_network(u32 dst_addr, u32 src_addr, u32 subnet_mask) {
    return (dst_addr & subnet_mask) == (src_addr & subnet_mask);
}

static
u32 get_next_hop_ip(network_device_t* device, u32 dst_addr) {
    if (dst_addr == 0)
        return 0;

    return is_local_network(dst_addr, device->ip, device->subnet_mask) ? dst_addr : device->gateway;
}

bool ipv4_send(network_device_t* device, const u8* data, u64 size, u32 dst_addr, u8 protocol) {
    if (!device || !data || size > ETHERNET_DEFAULT_MTU - sizeof(ipv4_header_t))
        return false;

    const u16 total_length = sizeof(ipv4_header_t) + size;

    ipv4_header_t header = { 0 };
    header.version_ihl = (IPV4_VERSION << 4) | (sizeof(ipv4_header_t) / 4);
    header.total_length = bswap16(total_length);
    header.ttl = 64;
    header.protocol = protocol;
    header.src_addr = bswap32(device->ip);
    header.dst_addr = bswap32(dst_addr);
    header.header_checksum = bswap16(ipv4_checksum(&header, sizeof(ipv4_header_t)));

    u8 dst_mac[6];

    if (dst_addr == BROADCAST_IPV4) {
        memset(dst_mac, 0xff, sizeof(dst_mac));
    } else {
        u32 next_hop_addr = get_next_hop_ip(device, dst_addr);
        arp_entry_t entry = { 0 };

        if (!get_arp_entry(next_hop_addr, &entry)) {
            u32 start = get_local_timer_ticks();
            u32 last_request = start;

            (void)arp_send(device, next_hop_addr);

            while (!get_arp_entry(next_hop_addr, &entry)) {
                u32 now = get_local_timer_ticks();

                if ((u32)(now - start) >= IPV4_ARP_TIMEOUT_TICKS)
                    return false;

                if ((u32)(now - last_request) >= IPV4_ARP_RETRY_INTERVAL_TICKS) {
                    (void)arp_send(device, next_hop_addr);
                    last_request = now;
                }

                cpu_idle();
            }
        }

        memcpy(dst_mac, entry.mac, sizeof(dst_mac));
    }

    u8* packet = kalloc(total_length);
    if (!packet)
        return false;

    memcpy(packet, &header, sizeof(ipv4_header_t));
    memcpy(packet + sizeof(ipv4_header_t), data, size);

    bool result = ethernet_send(device, dst_mac, ETHERNET_TYPE_IPV4, packet, total_length);

    kfree(packet);

    return result;
}

bool ipv4_receive(network_device_t* device, const u8* data, u64 size) {
    if (!device || !data || size < IPV4_MIN_HEADER_SIZE || size > ETHERNET_DEFAULT_MTU)
        return false;

    const ipv4_header_t* header = (const ipv4_header_t*)data;

    if ((header->version_ihl >> 4) != IPV4_VERSION)
        return false;

    const u64 header_length = (header->version_ihl & 0x0f) * 4;
    if (header_length < IPV4_MIN_HEADER_SIZE || header_length > size)
        return false;

    const u16 total_length = bswap16(header->total_length);
    if (total_length < header_length || total_length > size || total_length > ETHERNET_DEFAULT_MTU)
        return false;

    const u16 fragment_info = bswap16(header->flags_fragment);
    if ((fragment_info & 0x3fff) != 0)
        return false;

    if (ipv4_checksum(header, header_length) != 0)
        return false;

    const u32 dst_ip = bswap32(header->dst_addr);
    if (dst_ip != device->ip && dst_ip != BROADCAST_IPV4)
        return false;

    const u32 src_ip = bswap32(header->src_addr);
    const u8* payload = data + header_length;
    const u64 payload_length = total_length - header_length;

    if (ipv4_checksum(header, header_length) != 0)
        return false;

    switch (header->protocol) {
        case IPV4_PROTOCOL_ICMP:
            break;
        case IPV4_PROTOCOL_TCP:
            break;
        case IPV4_PROTOCOL_UDP:
            break;
    }

    return false;

    // switch (ip->protocol) {
    //     case IP_PROTOCOL_ICMP:
    //         icmp_receive(interface, payload, payload_len);
    //         break;
    //     case IP_PROTOCOL_TCP:
    //         // tcp_receive(interface, payload, payload_len, bswap32(ip->src_addr));
    //         tcp_receive(interface, bswap32(ip->src_addr), payload, payload_len);
    //         break;
    //     case IP_PROTOCOL_UDP:
    //         udp_receive(interface, bswap32(ip->src_addr), payload, payload_len);
    //         break;
    // }
}