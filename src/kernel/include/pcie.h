//==========================================
/// @file       pcie.h
/// @brief      
//==========================================

#pragma once

#ifndef PCIE_H
#define PCIE_H

#define PCI_CONFIG_STATUS       0x06
#define PCI_CONFIG_ADDRESS      0xcf8
#define PCI_CONFIG_DATA         0xcfc
#define PCI_CONFIG_CAP_BASE     0x34
#define PCI_CONFIG_IRQ_LINE     0x3c

#define PCI_CREATE_CONFIG_ADDRESS(bus, dev, func, off) ((1 << 31) | ((bus) << 16) | ((dev) << 11) | ((func) << 8) | ((off) & 0xfc))

#define PCI_GET_BAR_OFFSET(index)           (0x10 + ((index) * 4))
#define PCI_VENDOR_DEVICE_ID_INVALID        ((u32)-1)
#define PCI_BAR_ADDRESS_MASKED(address)     ((address) & 0xfffffff0)

#define PCI_UNKNOWN -1

#define PCI_COMMAND             0x4
#define PCI_CMD_MMIO            (1 << 1)
#define PCI_CMD_BUS_MASTERING   (1 << 2)
#define PCI_CMD_IO_ENABLE        (1u << 0)
#define PCI_CMD_INTX_DISABLE     (1u << 10)

#define PCI_BAR_IO_REGION    (1 << 0)

#define PCI_CFG_VENDOR_DEVICE_ID    0
#define PCI_CFG_CLASS_INFO          8

#define PCI_STATUS_CAP_LIST      (1u << 20)

#define PCI_CAP_PTR                 0x34u
#define PCI_CAP_ID_MSI              0x05u
#define PCI_CAP_ID_MSIX             0x11u

#define PCI_MSI_ENABLE           (1u << 16)
#define PCI_MSIX_ENABLE          (1u << 31)
#define PCI_MSIX_FUNCTION_MASK   (1u << 30)

#define PCI_CONFIG_INVALID       ((u32)-1)

#include "libtype.h"
#include "libarray.h"

typedef union __pci_vendor_device_id {
    u32 raw;
    struct {
        u16 vendor_id;
        u16 device_id;
    };
} pci_vendor_device_id_t;

typedef union __pci_class_info {
    u32 raw;
    struct {
        u8 revision_id;
        u8 prog_if;
        u8 sub_class;
        u8 class_code;
    };
} pci_class_info_t;

typedef struct __pci_device {
    pci_vendor_device_id_t vendor_device_id;
    pci_class_info_t class_info;

    u32 bus;
    u32 device;
    u32 function;
} pci_device_t;

const char* pci_get_class_description(const pci_device_t* device);

u32 pci_config_read(const pci_device_t* device, u32 offset);
void pci_config_write(const pci_device_t* device, u32 offset, u32 value);

u32 pci_read_bar(const pci_device_t* device, u32 bar);
bool pci_write_bar(const pci_device_t* device, u32 bar, u32 value);

dynamic_array_t pci_enumerate_devices();

// bool pci_enumerate_devices(pcie_device_manager_t* device_manager);
// pci_device_t* pci_find_device(pcie_device_manager_t* device_manager, const pci_vendor_device_id_t* p_vendor_device_id_target);
// pci_device_t* pci_find_device(pcie_device_manager_t* device_manager, const pci_class_info_t* p_class_info_target);

// void pci_loop_devices(pcie_device_manager_t* device_manager, void(*callback)(const pci_device_t*));

// bool pci_cmd_enable(const pci_device_t* pcie_device, u32 flags);

#endif // PCIE_H