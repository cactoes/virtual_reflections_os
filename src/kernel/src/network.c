#include "network.h"
#include "memory/generic.h"
#include "libmem.h"
#include "io/kterminal.h"
#include "driver/e1000.h"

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