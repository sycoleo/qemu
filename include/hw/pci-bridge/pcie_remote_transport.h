/*
 * PCIe Remote Bridge Abstract Transport Layer
 *
 * Provides a transport-agnostic interface for Host/Switch bridge endpoints.
 * Phase 1 implements the "unix" (Unix Domain Socket) backend.
 * Future phases can register additional backends (e.g. "shm") with unified
 * link-state and timeout semantics.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_PCI_BRIDGE_PCIE_REMOTE_TRANSPORT_H
#define HW_PCI_BRIDGE_PCIE_REMOTE_TRANSPORT_H

#include "hw/pci-bridge/pcie_remote_proto.h"

#define PCIE_REMOTE_DEFAULT_TIMEOUT_MS 5000U

typedef struct PcieRemoteTransport PcieRemoteTransport;
typedef struct PcieRemoteTransportOps PcieRemoteTransportOps;

typedef void (*PcieRemoteRxCb)(PcieRemoteTransport *t,
                               const PcieRemoteMsgHdr *hdr,
                               const void *payload,
                               void *opaque);

typedef void (*PcieRemoteLinkCb)(PcieRemoteTransport *t,
                                 bool link_up,
                                 void *opaque);

typedef struct PcieRemoteTransportConfig {
    const char *type;    /* Backend name, e.g. "unix" (future: "shm") */
    const char *path;    /* Socket path or shared memory object path */
    bool server;         /* true: listen/host side, false: connect side */
    uint32_t timeout_ms; /* Sync request timeout (0 => default) */
} PcieRemoteTransportConfig;

struct PcieRemoteTransportOps {
    const char *name;
    PcieRemoteTransport *(*create)(const PcieRemoteTransportConfig *cfg,
                                   Error **errp);
    void (*destroy)(PcieRemoteTransport *t);
    int (*open)(PcieRemoteTransport *t, Error **errp);
    void (*close)(PcieRemoteTransport *t);
    bool (*is_link_up)(PcieRemoteTransport *t);
    int (*send_msg)(PcieRemoteTransport *t,
                    const PcieRemoteMsgHdr *hdr,
                    const void *payload,
                    Error **errp);
    int (*request_sync)(PcieRemoteTransport *t,
                        const PcieRemoteMsgHdr *req_hdr,
                        const void *req_payload,
                        PcieRemoteMsgHdr *rsp_hdr,
                        void *rsp_payload,
                        size_t max_rsp_len,
                        Error **errp);
    void (*set_callbacks)(PcieRemoteTransport *t,
                          PcieRemoteRxCb rx_cb,
                          PcieRemoteLinkCb link_cb,
                          void *opaque);
};

struct PcieRemoteTransport {
    const PcieRemoteTransportOps *ops;
    uint32_t timeout_ms;
    PcieRemoteRxCb rx_cb;
    PcieRemoteLinkCb link_cb;
    void *cb_opaque;
};

void pcie_remote_transport_register(const PcieRemoteTransportOps *ops);

PcieRemoteTransport *pcie_remote_transport_create(
    const PcieRemoteTransportConfig *cfg, Error **errp);
void pcie_remote_transport_destroy(PcieRemoteTransport *t);
int pcie_remote_transport_open(PcieRemoteTransport *t, Error **errp);
void pcie_remote_transport_close(PcieRemoteTransport *t);
bool pcie_remote_transport_is_link_up(PcieRemoteTransport *t);
int pcie_remote_transport_send_msg(PcieRemoteTransport *t,
                                   const PcieRemoteMsgHdr *hdr,
                                   const void *payload,
                                   Error **errp);
int pcie_remote_transport_request_sync(PcieRemoteTransport *t,
                                       const PcieRemoteMsgHdr *req_hdr,
                                       const void *req_payload,
                                       PcieRemoteMsgHdr *rsp_hdr,
                                       void *rsp_payload,
                                       size_t max_rsp_len,
                                       Error **errp);
void pcie_remote_transport_set_callbacks(PcieRemoteTransport *t,
                                         PcieRemoteRxCb rx_cb,
                                         PcieRemoteLinkCb link_cb,
                                         void *opaque);

#endif /* HW_PCI_BRIDGE_PCIE_REMOTE_TRANSPORT_H */
