#include "network/network.h"
#include "memory/generic.h"
#include "libmem.h"
#include "io/kterminal.h"
#include "driver/e1000.h"
#include "processor/cpu_direct.h"
#include "network/ethernet.h"

static spinlock_t network_device_lock;
static network_device_storage_t* all_network_devices;

bool bind_e1000_device(const pci_device_t* device) {
    if (!device || !is_e1000_device(device))
        return false;

    network_device_storage_t* network_devices_storage = kalloc(sizeof(network_device_storage_t));
    if (!network_devices_storage)
        return false;
    memzero(network_devices_storage, sizeof(network_device_storage_t));

    network_device_t* network_device = (network_device_t*)kalloc(sizeof(network_device_t));
    if (!network_device) {
        kfree(network_devices_storage);
        return false;
    }
    memzero(network_device, sizeof(network_device_t));

    if (!e1000_init(device, network_device)) {
        kfree(network_devices_storage);
        kfree(network_device);
        return false;
    }

    network_devices_storage->device = network_device;
    network_devices_storage->next = all_network_devices;
    all_network_devices = network_devices_storage;

    kterm_printf("[network]: bound e1000 device: %02x:%02x:%02x:%02x:%02x:%02x\n", network_device->mac[0], network_device->mac[1], network_device->mac[2], network_device->mac[3], network_device->mac[4], network_device->mac[5]);

    return true;
}

bool bind_network_devices(dynamic_array_t* pci_devices) {
    bool bounded_any = false;
    for (u64 i = 0; i < pci_devices->size; i++) {
        const pci_device_t* device = dynamic_array_get(pci_devices, i);
        if (!device)
            continue;

        if (is_e1000_device(device))
            if (bind_e1000_device(device))
                bounded_any = true;
    }

    return bounded_any;
}

void nic_destroy_packet(u8* data, u64 size) {
    if (data)
        kfree(data);
}

void nic_receive(network_device_t* source, u8* data, u64 size) {
    ethernet_receive(source, data, size);
    nic_destroy_packet(data, size);
}

bool nic_send(network_device_t* source, u8* data, u64 size) {
    if (!source || !data || !source->link_up)
        return false;

    return source->vtable->send_single_packet(source->ctx, data, size);
}

__noreturn
static
i64 nic_worker_entry(void* ctx) {
    network_interface_controller_t* nic = (network_interface_controller_t*)ctx;

    while (true) {
        for (network_device_storage_t* current = all_network_devices; current; current = current->next) {
            network_device_t* device = current->device;
            if (device->vtable->packet_ready(device->ctx)) {
                u8* data;
                u64 size;
                while (device->vtable->consume_single_packet(device->ctx, &data, &size))
                    nic_receive(device, data, size);
            }
        }

        cpu_idle();
    }
}

bool nic_init(network_interface_controller_t* nic) {
    memzero(nic, sizeof(network_interface_controller_t));

    if (!vthread_create_kernel(nullptr, nic_worker_entry, &nic->thread, nic))
        return false;

    vthread_enqueue(&nic->thread);
}