//==========================================
/// @file       nvme.h
/// @brief      amd64 based nvme driver ^^
//==========================================

#pragma once

#ifndef NVME_H
#define NVME_H

#define NVME_PAGE_BYTES             4096u
#define NVME_IDENTIFY_BYTES         4096u
#define NVME_IO_BUFFER_BYTES        (128u * 1024u)

#define NVME_ADMIN_QUEUE_DEPTH      64u
#define NVME_ADMIN_MAX_DEPTH        4096u
#define NVME_IO_QUEUE_DEPTH         64u
#define NVME_MAX_QUEUE_DEPTH        65536u
#define NVME_IO_QID                 1u

#define NVME_ADMIN_COMMAND_TIMEOUT_MS 10000u
#define NVME_IO_COMMAND_TIMEOUT_MS    5000u

#define NVME_PCI_CLASS              0x01u
#define NVME_PCI_SUBCLASS           0x08u
#define NVME_PCI_PROGIF             0x02u
#define NVME_PCI_CLASS_CODE         ((NVME_PCI_CLASS << 16) | (NVME_PCI_SUBCLASS << 8) | NVME_PCI_PROGIF)

#define NVME_REG_INVALID            0xffffffffu
#define NVME_REG64_INVALID          0xffffffffffffffffull
#define NVME_REG_CRTO_OFFSET        0x68u

#define NVME_CAP_MQES(cap)          ((u16)((u64)(cap) & 0xffffull))
#define NVME_CAP_MAX_ENTRIES(cap)   ((u32)NVME_CAP_MQES(cap) + 1u)
#define NVME_CAP_TO(cap)            ((u8)(((u64)(cap) >> 24) & 0xffull))
#define NVME_CAP_DSTRD(cap)         ((u8)(((u64)(cap) >> 32) & 0xfull))
#define NVME_CAP_CSS(cap)           ((u8)(((u64)(cap) >> 37) & 0xffull))
#define NVME_CAP_MPSMIN(cap)        ((u8)(((u64)(cap) >> 48) & 0xfull))
#define NVME_CAP_CSS_NVM            (1u << 0)
#define NVME_CAP_CRWMS              (1ull << 59)
#define NVME_CAP_CRIMS              (1ull << 60)

#define NVME_CC_EN                  (1u << 0)
#define NVME_CC_CSS_NVM             (0u << 4)
#define NVME_CC_MPS(n)              (((u32)(n) & 0xfu) << 7)
#define NVME_CC_AMS_ROUND_ROBIN     (0u << 11)
#define NVME_CC_IOSQES(n)           (((u32)(n) & 0xfu) << 16)
#define NVME_CC_IOCQES(n)           (((u32)(n) & 0xfu) << 20)
#define NVME_CC_IOSQES_64B          NVME_CC_IOSQES(6)
#define NVME_CC_IOCQES_16B          NVME_CC_IOCQES(4)

#define NVME_CSTS_RDY               (1u << 0)
#define NVME_CSTS_CFS               (1u << 1)

#define NVME_DOORBELL_BASE                      0x1000u
#define NVME_DOORBELL_STRIDE(cap)               (4u << NVME_CAP_DSTRD(cap))
#define NVME_SQ_DOORBELL_OFFSET(qid, stride)    (NVME_DOORBELL_BASE + (2ull * (u16)(qid)) * (u32)(stride))
#define NVME_CQ_DOORBELL_OFFSET(qid, stride)    (NVME_DOORBELL_BASE + (2ull * (u16)(qid) + 1ull) * (u32)(stride))

#define NVME_ADMIN_DELETE_SQ        0x00u
#define NVME_ADMIN_CREATE_SQ        0x01u
#define NVME_ADMIN_DELETE_CQ        0x04u
#define NVME_ADMIN_CREATE_CQ        0x05u
#define NVME_ADMIN_IDENTIFY         0x06u
#define NVME_ADMIN_SET_FEATURES     0x09u

#define NVME_NVM_FLUSH              0x00u
#define NVME_NVM_WRITE              0x01u
#define NVME_NVM_READ               0x02u

#define NVME_CNS_IDENTIFY_NS        0x00u
#define NVME_CNS_IDENTIFY_CTRL      0x01u
#define NVME_CNS_ACTIVE_NS_LIST     0x02u
#define NVME_FEAT_NUM_QUEUES        0x07u

#define NVME_CREATE_SQ_PC           (1u << 0)
#define NVME_CREATE_CQ_PC           (1u << 0)
#define NVME_CREATE_CQ_IEN          (1u << 1)

#define NVME_CQE_PHASE(status)      ((u8)((u16)(status) & 1u))
#define NVME_CQE_CODE(status)       ((u16)(((u16)(status) >> 1) & 0x7ffu)) /* SCT:SC */

#define NVME_ID_CTRL_SERIAL         4u
#define NVME_ID_CTRL_MODEL          24u
#define NVME_ID_CTRL_FIRMWARE       64u
#define NVME_ID_CTRL_MDTS           77u
#define NVME_ID_CTRL_SQES           512u
#define NVME_ID_CTRL_CQES           513u

#define NVME_ID_NS_NSZE             0u
#define NVME_ID_NS_NCAP             8u
#define NVME_ID_NS_NLBAF            25u
#define NVME_ID_NS_FLBAS            26u
#define NVME_ID_NS_DPS              29u
#define NVME_ID_NS_LBAF             128u

#include "libtype.h"
#include "pcie.h"
#include "memory/generic.h"
#include "filesystem/block_device.h"

typedef struct nvme_regs {
    u64 cap;
    u32 vs;
    u32 intms;
    u32 intmc;
    u32 cc;
    u32 reserved0;
    u32 csts;
    u32 nssr;
    u32 aqa;
    u64 asq;
    u64 acq;
} nvme_regs_t;

typedef struct __nvme_command {
    u32 cdw0;
    u32 nsid;
    u64 reserved2;
    u64 mptr;
    u64 prp1;
    u64 prp2;
    u32 cdw10;
    u32 cdw11;
    u32 cdw12;
    u32 cdw13;
    u32 cdw14;
    u32 cdw15;
} nvme_command_t;

typedef struct __nvme_completion {
    u32 dw0;
    u32 dw1;
    u16 sq_head;
    u16 sq_id;
    u16 cid;
    u16 status;
} nvme_completion_t;

typedef struct __nvme_queue {
    dma_buffer_t sq_dma;
    dma_buffer_t cq_dma;

    nvme_command_t* sq;
    volatile nvme_completion_t* cq;

    volatile u32* sq_doorbell;
    volatile u32* cq_doorbell;

    u16 qid;
    u32 depth;
    u16 sq_tail;
    u16 cq_head;
    u8 cq_phase;
    u16 next_cid;
} nvme_queue_t;

typedef struct __nvme_driver_ctx {
    pci_device_t pci;

    void* mmio_base;
    u64 mmio_size;
    volatile nvme_regs_t* regs;

    u32 doorbell_stride;
    u32 controller_page_size;
    u32 ready_timeout_ms;

    nvme_queue_t admin_q;
    nvme_queue_t io_q;

    dma_buffer_t io_buffer;
    dma_buffer_t prp_list;
    u64 max_transfer_bytes;

    bool ready;
    bool failed;

    struct {
        char model[41];
        char serial[21];
        char firmware[9];
    } meta;
} nvme_driver_ctx_t;

typedef struct __nvme_device {
    nvme_driver_ctx_t* nvme_driver_ctx;
    u32 nsid;
    block_device_t block;
} nvme_device_t;

bool is_nvme_device(const pci_device_t* device);
bool nvme_device_init(const pci_device_t* pci, nvme_driver_ctx_t* ctx);
bool nvme_wait_ready_lapic(nvme_driver_ctx_t* ctx, bool ready);
bool nvme_submit_sync(nvme_driver_ctx_t* ctx, nvme_queue_t* queue, const nvme_command_t* command, nvme_completion_t* completion, u32 timeout_ms);
bool nvme_io_init(nvme_driver_ctx_t* ctx);
bool nvme_namespace_init(nvme_driver_ctx_t* ctx, u32 nsid, nvme_device_t* device);
bool nvme_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer);

#endif // NVME_H