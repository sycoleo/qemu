/*
 * PCIe Remote Bridge Packet Logger
 *
 * Shared packet & event logger used by both Host-side (pcie-remote-bridge)
 * and Switch-side (pcie-remote-switch) endpoints. Emits QEMU trace events
 * unconditionally and optionally writes structured text or JSON Lines logs
 * to a file, stderr, or stdout.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_PCI_BRIDGE_PCIE_REMOTE_LOG_H
#define HW_PCI_BRIDGE_PCIE_REMOTE_LOG_H

#include "hw/pci-bridge/pcie_remote_proto.h"

typedef struct PcieRemoteLogger PcieRemoteLogger;

typedef enum PcieRemoteLogDir {
    PCIE_REMOTE_LOG_TX = 0,
    PCIE_REMOTE_LOG_RX = 1,
} PcieRemoteLogDir;

typedef enum PcieRemoteLogFormat {
    PCIE_REMOTE_LOG_FMT_TEXT = 0,
    PCIE_REMOTE_LOG_FMT_JSON = 1,
} PcieRemoteLogFormat;

/*
 * Create a packet logger for an endpoint.
 *
 * @label:      Instance identifier printed in each log entry (e.g. "br0")
 * @path:       Optional log file path, "stderr", "stdout", or NULL/"" to
 *              disable file output (QEMU trace events remain active)
 * @format_str: Optional format name: "text" (default) or "json" / "jsonl"
 */
PcieRemoteLogger *pcie_remote_log_create(const char *label,
                                         const char *path,
                                         const char *format_str,
                                         Error **errp);

void pcie_remote_log_destroy(PcieRemoteLogger *log);

/* Log any wire-protocol frame (HELLO, CFG_RD/WR, CPL, or future/raw frames) */
void pcie_remote_log_frame(PcieRemoteLogger *log,
                           PcieRemoteLogDir dir,
                           const PcieRemoteMsgHdr *hdr,
                           const void *payload,
                           int64_t rtt_us,
                           const char *detail);

/* Log a locally dropped/rejected CFG request (e.g. SBR, Type0 non-zero dev) */
void pcie_remote_log_drop(PcieRemoteLogger *log,
                          const char *op,
                          uint8_t cfg_type,
                          uint8_t bus,
                          uint8_t devfn,
                          uint16_t offset,
                          uint8_t size,
                          const char *reason,
                          int64_t rtt_us);

/* Log transport link state transitions (LINK_UP / LINK_DOWN) */
void pcie_remote_log_link(PcieRemoteLogger *log,
                          bool link_up,
                          const char *transport_path);

#endif /* HW_PCI_BRIDGE_PCIE_REMOTE_LOG_H */
