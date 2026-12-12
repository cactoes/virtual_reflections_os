//==========================================
/// @file       xhci.h
/// @brief      USB 2/3 mass-storage, read only
//==========================================

#pragma once

#ifndef XHCI_H
#define XHCI_H

#define PCI_CLASS_SERIAL_BUS    0x0cu
#define PCI_SUBCLASS_USB        0x03u
#define PCI_PROGIF_XHCI         0x30u

#define XHCI_MAX_TRANSFER_BYTES 65536u
#define XHCI_MAX_PORTS          255u
#define XHCI_RING_TRB_COUNT     256u
#define XHCI_RING_BYTES         4096u

#define CAP_HCSPARAMS1      0x04u
#define CAP_HCSPARAMS2      0x08u
#define CAP_HCCPARAMS1      0x10u
#define CAP_DBOFF           0x14u
#define CAP_RTSOFF          0x18u
#define CAP_HCCPARAMS2      0x1cu

#define OP_USBCMD           0x00u
#define OP_USBSTS           0x04u
#define OP_PAGESIZE         0x08u
#define OP_CRCR             0x18u
#define OP_DCBAAP           0x30u
#define OP_CONFIG           0x38u
#define OP_PORT_BASE        0x400u
#define OP_PORT_STRIDE      0x10u

#define CMD_RUN     (1u << 0)
#define CMD_RESET   (1u << 1)
#define CMD_INTE    (1u << 2)

#define STS_HALTED  (1u << 0)
#define STS_HSE     (1u << 2)
#define STS_EINT    (1u << 3)
#define STS_CNR     (1u << 11)
#define STS_HCE     (1u << 12)

#define RT_IMAN     0x00u
#define RT_ERSTSZ   0x08u
#define RT_ERSTBA   0x10u
#define RT_ERDP     0x18u

#define IMAN_IP     (1u << 0)
#define IMAN_IE     (1u << 1)

#define ERDP_EHB    ((u64)1u << 3)

#define TRB_CYCLE                   (1u << 0)
#define TRB_TOGGLE                  (1u << 1)
#define TRB_CHAIN                   (1u << 4)
#define TRB_IOC                     (1u << 5)
#define TRB_IDT                     (1u << 6)
#define TRB_ISP                     (1u << 2)
#define TRB_LINK                    (6u << 10)
#define TRB_TYPE_SHIFT              10u
#define TRB_TYPE_MASK               0x3fu
#define TRB_SLOT_SHIFT              24u
#define TRB_EP_SHIFT                16u
#define TRB_ENABLE_SLOT             9u
#define TRB_DISABLE_SLOT            10u
#define TRB_ADDRESS_DEVICE          11u
#define TRB_CONFIGURE_ENDPOINT      12u
#define TRB_EVALUATE_CONTEXT        13u
#define TRB_TRANSFER_EVENT          32u
#define TRB_COMMAND_COMPLETION      33u
#define TRB_PORT_CHANGE             34u
#define TRB_NORMAL                  1u
#define TRB_SETUP                   2u
#define TRB_DATA                    3u
#define TRB_STATUS                  4u

#define COMPLETION_SUCCESS  1u
#define COMPLETION_SHORT    13u

#define PORT_CCS            (1u << 0)
#define PORT_PED            (1u << 1)
#define PORT_LINK_MASK      (0x0fu << 5)
#define PORT_POWER          (1u << 9)
#define PORT_SPEED_SHIFT    10u
#define PORT_PIC_MASK       (3u << 14)
#define PORT_CHANGE_MASK    (0x7fu << 17)
#define PORT_WAKE_MASK      (7u << 25)
#define PORT_PR             (1u << 4)
#define PORT_PRC            (1u << 21)

#define PROTOCOL_CAP_ID         2u
#define PROTOCOL_NAME           0x20425355u

#define USB3_MAJOR              3u
#define USB2_MAJOR              2u

#define TIMEOUT_COMMAND_MS      1000u
#define TIMEOUT_CONTROL_MS      5000u
#define TIMEOUT_BULK_MS         5000u
#define PORT_DEBOUNCE_MS        100u
#define PORT_RECOVERY_MS        10u

#define CONTROL_BUFFER_BYTES    4096u

#define DEVICE_CONTEXT_COUNT    32u
#define INPUT_CONTEXT_COUNT     33u

#define DEVICE_ALIGNMENT    64u

#define EP0_MPS             512u
#define EP0_FS_MPS          8u
#define EP0_HS_MPS          64u

#define BULK_MPS            1024u

#define DESC_CONFIGURATION  0x02u
#define DESC_INTERFACE      0x04u
#define DESC_ENDPOINT       0x05u
#define DESC_SS_COMPANION   0x30u

#define CLASS_MASS_STORAGE  0x08u
#define SUBCLASS_SCSI       0x06u

#define PROTOCOL_BOT        0x50u

#define ENDPOINT_BULK       0x02u

#define BOT_CBW_SIGNATURE   0x43425355u
#define BOT_CSW_SIGNATURE   0x53425355u
#define BOT_CBW_BYTES       31u
#define BOT_CSW_BYTES       13u

#define SPEED_FULL          1u
#define SPEED_HIGH          3u

#define BULK_HS_MPS         512u

#include "libtype.h"
#include "pcie.h"
#include "memory/generic.h"
#include "filesystem/block_device.h"
#include "sync/spinlock.h"
#include "thread.h"

typedef struct __xhci_ring_state {
    u32 command_enqueue;
    u32 event_dequeue;
    bool command_cycle;
    bool event_cycle;
    bool configured;
} xhci_ring_state_t;

typedef struct __xhci_disk xhci_disk_t;
typedef struct __xhci_driver_ctx xhci_driver_ctx_t;

typedef struct __xhci_endpoint {
    dma_buffer_t ring;
    dma_buffer_t data;
    u8 address;
    u8 dci;
    u8 max_burst;
    u16 max_packet_size;
    u32 enqueue;
    bool cycle;
    bool configured;
    bool poisoned;
} xhci_endpoint_t;

struct __xhci_disk {
    block_device_t block;
    xhci_driver_ctx_t* controller;
    xhci_disk_t* next;

    dma_buffer_t input_context;
    dma_buffer_t output_context;
    dma_buffer_t ep0_ring;
    dma_buffer_t ep0_data;
    xhci_endpoint_t bulk_in;
    xhci_endpoint_t bulk_out;

    u8 port_id;
    u8 slot_id;
    u8 usb_address;
    u8 context_size;
    u8 protocol_major;
    u8 speed_id;
    u8 configuration_value;
    u8 interface_number;
    u32 ep0_enqueue;
    bool ep0_cycle;

    bool claimed;
    bool slot_enabled;
    bool published;
    bool online;
    bool poisoned;

    u32 next_tag;
    char vendor[9];
    char product[17];
    char revision[5];
};

struct __xhci_driver_ctx {
    pci_device_t pci;
    xhci_driver_ctx_t* next;
    void* mmio_region;
    u64 mmio_size;
    volatile u8* operational;
    volatile u8* runtime;
    volatile u8* doorbells;

    dma_buffer_t dcbaa;
    dma_buffer_t scratchpad_array;
    dma_buffer_t command_ring;
    dma_buffer_t event_ring;
    dma_buffer_t erst;
    dma_buffer_t* scratchpads;
    u16 scratchpad_count;

    xhci_ring_state_t rings;
    spinlock_t operation_lock;
    bool operation_busy;
    xhci_disk_t* disks;
    volatile u32 irq_pending;
    u32 irq_gsi;
    u64 irq_index;

    u16 version;
    u8 max_slots;
    u8 max_ports;
    u8 context_size;
    u32 extended_caps_offset;

    bool supports_64bit_dma;
    bool ready;
    bool failed;
    bool intx_enabled;
    bool msi_active;
};

typedef struct __xhci_trb {
    u64 parameter;
    u32 status;
    u32 control;
} xhci_trb_t;

typedef struct __xhci_erst_entry {
    u64 segment_base;
    u32 segment_size;
    u32 reserved;
} xhci_erst_entry_t;

typedef struct __xhci_protocol {
    u8 major;
    u8 slot_type;
} xhci_protocol_t;

typedef struct __xhci_endpoint_desc {
    u8 address;
    u8 dci;
    u8 max_burst;
    u16 max_packet_size;
    bool companion;
} xhci_endpoint_desc_t;

typedef struct __xhci_bot_config {
    u8 value;
    u8 interface_number;
    xhci_endpoint_desc_t in;
    xhci_endpoint_desc_t out;
} xhci_bot_config_t;

bool is_xhci_device(const pci_device_t* device);
bool xhci_controller_init(const pci_device_t* pci, xhci_driver_ctx_t* controller);
bool xhci_disk_init(xhci_driver_ctx_t* controller, u8 port, xhci_disk_t* disk);

#endif // XHCI_H