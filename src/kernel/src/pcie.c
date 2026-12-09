#include "pcie.h"
#include "processor/cpu_direct.h"

#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
#include "processor/amd64_port.h"
#endif

const char* pci_get_class_description(const pci_device_t* device) {
    switch (device->class_info.class_code) {
        case 0x01: // Mass Storage Controller
            switch (device->class_info.sub_class) {
                case 0x00: return "SCSI Bus Controller";
                case 0x01: return "IDE Controller";
                case 0x02: return "Floppy Disk Controller";
                case 0x03: return "IPI Bus Controller";
                case 0x04: return "RAID Controller";
                case 0x05: return "ATA Controller";
                case 0x06: return "Serial ATA Controller";
                case 0x08: {
                    switch (device->class_info.prog_if) {
                        case 0x02: return "NVM Express controller";
                        default: return "Unknown NVMe controller";
                    }
                }
                default:   return "Unknown Mass Storage Controller";
            }
        case 0x02: return "Network Controller";
        case 0x03: return "Display Controller";
        case 0x04: return "Multimedia Controller";
        case 0x05: return "Memory Controller";
        case 0x06: // Bridge
            switch (device->class_info.sub_class) {
                case 0x00: return "Host Bridge";
                case 0x01: return "ISA Bridge";
                case 0x02: return "EISA Bridge";
                case 0x03: return "MCA Bridge";
                case 0x04: return "PCI-to-PCI Bridge";
                case 0x05: return "PCMCIA Bridge";
                case 0x06: return "NuBus Bridge";
                case 0x07: return "CardBus Bridge";
                case 0x08: return "RACEway Bridge";
                case 0x09: return "PCI-to-PCI Bridge";
                default:   return "Unknown Bridge";
            }
        case 0x0C: // Serial Bus Controller
            switch (device->class_info.sub_class) {
                case 0x03: return "USB Controller";
                default: return "Unknown Serial Bus Controller";
            }
        case 0x0D: // Wireless Controller
            switch (device->class_info.sub_class) {
                case 0x00: return "iRDA Compatible Controller";
                case 0x01: return "Consumer IR Controller";
                case 0x10: return "RF Controller";
                case 0x11: return "Bluetooth Controller";
                case 0x12: return "Broadband Controller";
                case 0x20: return "Ethernet Controller (802.1a)";
                case 0x21: return "Ethernet Controller (802.1b)";
                default:   return "Unknown Wireless Controller";
            }
        default: return "Unknown Device Type";
    }
}

u32 pci_config_read(const pci_device_t* device, u32 offset) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u32 address = PCI_CREATE_CONFIG_ADDRESS(device->bus, device->device, device->function, offset & ~(u32)0x3);
    amd64_out_port32(PCI_CONFIG_ADDRESS, address);
    return amd64_in_port32(PCI_CONFIG_DATA);
#endif
    return 0;
}

void pci_config_write(const pci_device_t* device, u32 offset, u32 value) {
#if CPU_ARCHITECTURE == CPU_ARCH_AMD64
    const u32 address = PCI_CREATE_CONFIG_ADDRESS(device->bus, device->device, device->function, offset & ~0x3);
    amd64_out_port32(PCI_CONFIG_ADDRESS, address);
    amd64_out_port32(PCI_CONFIG_DATA, value);
#endif
}

u64 pci_read_bar(const pci_device_t* device, u32 bar, bool is64) {
    if (bar > (is64 ? 4u : 5u))
        return 0;

    u64 value = pci_config_read(device, PCI_GET_BAR_OFFSET(bar));
    if (is64)
        value |= (u64)pci_config_read(device, PCI_GET_BAR_OFFSET(bar + 1u)) << 32;
    return value;
}

bool pci_write_bar(const pci_device_t* device, u32 bar, u64 value, bool is64) {
    if (bar > (is64 ? 4u : 5u))
        return false;

    pci_config_write(device, PCI_GET_BAR_OFFSET(bar), (u32)value);
    if (is64)
        pci_config_write(device, PCI_GET_BAR_OFFSET(bar + 1u), (u32)(value >> 32));
    return true;
}

dynamic_array_t pci_enumerate_devices() {
    dynamic_array_t devices;
    (void)dynamic_array_init(&devices, 10, sizeof(pci_device_t));

    for (u32 bus = 0; bus < 256; bus++) {
        for (u32 device = 0; device < 32; device++) {
            for (u32 function = 0; function < 8; function++) {
                pci_device_t pci_device;
                pci_device.bus = bus;
                pci_device.device = device;
                pci_device.function = function;

                pci_device.vendor_device_id.raw = pci_config_read(&pci_device, PCI_CFG_VENDOR_DEVICE_ID);
                pci_device.class_info.raw = pci_config_read(&pci_device, PCI_CFG_CLASS_INFO);

                if (pci_device.vendor_device_id.raw == PCI_VENDOR_DEVICE_ID_INVALID)
                    continue;

                dynamic_array_insert_back(&devices, &pci_device);
            }
        }
    }

    return devices;
}

bool pci_modify_command(const pci_device_t* pci, u16 clear, u16 set) {
    const u32 current = pci_config_read(pci, PCI_COMMAND);
    if (current == 0xffffffffu)
        return false;

    const u16 command = (u16)((((u16)current) & (u16)~clear) | set);
    pci_config_write(pci, PCI_COMMAND, (u32)command);
    const u32 actual = pci_config_read(pci, PCI_COMMAND);
    return actual != 0xffffffffu && (u16)actual == command;
}

bool pci_probe_mem_bar(const pci_device_t* pci, u8 bar, u64* address, u64* size) {
    if (bar > 5u)
        return false;

    const u32 low = pci_read_bar(pci, bar, false);
    if (low == 0xffffffffu || (low & 1u))
        return false;

    const u32 type = (low >> 1) & 3u;
    if (type != 0u && type != 2u)
        return false;

    const bool is64 = type == 2u;
    if (is64 && bar > 4u)
        return false;

    const u64 original = pci_read_bar(pci, bar, is64);
    const u64 base = original & ~0xfull;
    if (!base)
        return false;

    const u16 saved_cmd = pci_config_read(pci, PCI_COMMAND);
    if (!pci_modify_command(pci, (PCI_CMD_IO_ENABLE | PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING), 0u))
        return false;

    pci_write_bar(pci, bar, ~0ull, is64);
    u64 mask = pci_read_bar(pci, bar, is64) & ~0xfull;
    pci_write_bar(pci, bar, original, is64);
    const bool restored = pci_read_bar(pci, bar, is64) == original;

    pci_modify_command(pci, 0u, saved_cmd & (PCI_CMD_IO_ENABLE | PCI_CMD_MMIO | PCI_CMD_BUS_MASTERING));

    if (!restored || !mask)
        return false;

    if (!is64)
        mask |= 0xffffffff00000000ull;

    const u64 bar_size = ~mask + 1ull;

    if (bar_size < 0x2000ull ||
        (bar_size & (bar_size - 1ull)) ||
        (base & (bar_size - 1ull)))
        return false;

    *address = base;
    *size = bar_size;
    return true;
}

u8 pci_find_capability(const pci_device_t* d, u8 cap_id) {
    if (!(((u32)pci_config_read(d, 0x04) >> 16) & 0x10u))
        return 0;

    u8 ptr = (u8)pci_config_read(d, 0x34) & 0xfcu;
    for (int i = 0; ptr && i < 48; i++) {
        const u32 hdr = pci_config_read(d, ptr);
        if ((u8)hdr == cap_id)
            return ptr;
        ptr = (u8)(hdr >> 8) & 0xfcu;
    }
    return 0;
}