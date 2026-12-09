/*
 * PCIe Remote Bridge Wire Protocol Definitions
 *
 * Cross-QEMU PCIe bridge protocol for forwarding PCIe transactions
 * (Phase 1: Type 0/Type 1 Configuration Space Read/Write + Completion;
 *  extensible for Phase 2+: Memory Read/Write, MSI, Reset, Shared Memory).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_PCI_BRIDGE_PCIE_REMOTE_PROTO_H
#define HW_PCI_BRIDGE_PCIE_REMOTE_PROTO_H

#include "qemu/compiler.h"
#include "qemu/bswap.h"

#define PCIE_REMOTE_PROTO_MAGIC       0x50434942U /* "PCIB" */
#define PCIE_REMOTE_PROTO_VERSION     1U
#define PCIE_REMOTE_MAX_PAYLOAD_SIZE  4096U

/* Feature flags for HELLO handshake */
#define PCIE_REMOTE_FEAT_CFG          (1U << 0)
#define PCIE_REMOTE_FEAT_MEM          (1U << 1)
#define PCIE_REMOTE_FEAT_MSI          (1U << 2)
#define PCIE_REMOTE_FEAT_SHM          (1U << 3)
#define PCIE_REMOTE_FEAT_RESET        (1U << 4)

typedef enum PcieRemoteMsgType {
    PCIE_REMOTE_MSG_HELLO      = 1,
    PCIE_REMOTE_MSG_CFG_READ   = 2,
    PCIE_REMOTE_MSG_CFG_WRITE  = 3,
    PCIE_REMOTE_MSG_CPL        = 4,
    PCIE_REMOTE_MSG_RESET      = 5,
    /* Reserved for future phases */
    PCIE_REMOTE_MSG_MEM_READ   = 10,
    PCIE_REMOTE_MSG_MEM_WRITE  = 11,
    PCIE_REMOTE_MSG_MSI        = 12,
} PcieRemoteMsgType;

typedef enum PcieRemoteResetType {
    PCIE_REMOTE_RESET_HOT         = 0, /* Secondary Bus Reset (non-sticky) */
    PCIE_REMOTE_RESET_FUNDAMENTAL = 1, /* Fundamental / Cold Reset */
} PcieRemoteResetType;

typedef enum PcieRemoteCfgType {
    PCIE_REMOTE_CFG_TYPE0 = 0,
    PCIE_REMOTE_CFG_TYPE1 = 1,
} PcieRemoteCfgType;

typedef enum PcieRemoteCplStatus {
    PCIE_REMOTE_CPL_SC  = 0, /* Successful Completion */
    PCIE_REMOTE_CPL_UR  = 1, /* Unsupported Request */
    PCIE_REMOTE_CPL_CRS = 2, /* Configuration Request Retry Status */
    PCIE_REMOTE_CPL_CA  = 3, /* Completer Abort */
} PcieRemoteCplStatus;

/* All multi-byte fields on the wire are little-endian. */
typedef struct QEMU_PACKED PcieRemoteMsgHdr {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint16_t flags;
    uint16_t reserved;
    uint32_t seq_id;
    uint32_t payload_len;
} PcieRemoteMsgHdr;

typedef struct QEMU_PACKED PcieRemoteHello {
    uint32_t features;
    uint32_t max_payload;
    uint32_t reserved[2];
} PcieRemoteHello;

typedef struct QEMU_PACKED PcieRemoteCfgReq {
    uint8_t bus;
    uint8_t devfn;
    uint8_t cfg_type;
    uint8_t size;
    uint16_t offset;
    uint16_t limit;
    uint32_t data;
    uint32_t reserved;
} PcieRemoteCfgReq;

typedef struct QEMU_PACKED PcieRemoteCpl {
    uint8_t status;
    uint8_t reserved[3];
    uint32_t data;
} PcieRemoteCpl;

typedef struct QEMU_PACKED PcieRemoteResetReq {
    uint8_t reset_type;
    uint8_t reserved[7];
} PcieRemoteResetReq;

QEMU_BUILD_BUG_ON(sizeof(PcieRemoteMsgHdr) != 20);
QEMU_BUILD_BUG_ON(sizeof(PcieRemoteHello) != 16);
QEMU_BUILD_BUG_ON(sizeof(PcieRemoteCfgReq) != 16);
QEMU_BUILD_BUG_ON(sizeof(PcieRemoteCpl) != 8);
QEMU_BUILD_BUG_ON(sizeof(PcieRemoteResetReq) != 8);

#define PCIE_REMOTE_MAX_MSG_SIZE \
    (sizeof(PcieRemoteMsgHdr) + PCIE_REMOTE_MAX_PAYLOAD_SIZE)

static inline void pcie_remote_hdr_init(PcieRemoteMsgHdr *hdr,
                                        uint16_t type,
                                        uint32_t seq_id,
                                        uint32_t payload_len)
{
    hdr->magic = cpu_to_le32(PCIE_REMOTE_PROTO_MAGIC);
    hdr->version = cpu_to_le16(PCIE_REMOTE_PROTO_VERSION);
    hdr->type = cpu_to_le16(type);
    hdr->flags = 0;
    hdr->reserved = 0;
    hdr->seq_id = cpu_to_le32(seq_id);
    hdr->payload_len = cpu_to_le32(payload_len);
}

static inline bool pcie_remote_hdr_valid(const PcieRemoteMsgHdr *hdr)
{
    if (le32_to_cpu(hdr->magic) != PCIE_REMOTE_PROTO_MAGIC) {
        return false;
    }
    if (le16_to_cpu(hdr->version) != PCIE_REMOTE_PROTO_VERSION) {
        return false;
    }
    if (le32_to_cpu(hdr->payload_len) > PCIE_REMOTE_MAX_PAYLOAD_SIZE) {
        return false;
    }
    return true;
}

#endif /* HW_PCI_BRIDGE_PCIE_REMOTE_PROTO_H */
