/*
 * PCIe Remote Bridge Transport Registry and Dispatch
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/pci-bridge/pcie_remote_transport.h"

#define PCIE_REMOTE_MAX_BACKENDS 8

static const PcieRemoteTransportOps *backends[PCIE_REMOTE_MAX_BACKENDS];
static size_t num_backends;

void pcie_remote_transport_register(const PcieRemoteTransportOps *ops)
{
    assert(ops && ops->name);
    assert(num_backends < PCIE_REMOTE_MAX_BACKENDS);
    backends[num_backends++] = ops;
}

static const PcieRemoteTransportOps *find_backend(const char *name)
{
    size_t i;

    for (i = 0; i < num_backends; i++) {
        if (strcmp(backends[i]->name, name) == 0) {
            return backends[i];
        }
    }
    return NULL;
}

PcieRemoteTransport *pcie_remote_transport_create(
    const PcieRemoteTransportConfig *cfg, Error **errp)
{
    const char *type = (cfg->type && cfg->type[0]) ? cfg->type : "unix";
    const PcieRemoteTransportOps *ops;
    PcieRemoteTransport *t;

    ops = find_backend(type);
    if (!ops) {
        error_setg(errp, "Unknown PCIe remote bridge transport '%s'", type);
        return NULL;
    }

    t = ops->create(cfg, errp);
    if (!t) {
        return NULL;
    }

    t->ops = ops;
    t->timeout_ms = cfg->timeout_ms ? cfg->timeout_ms
                                    : PCIE_REMOTE_DEFAULT_TIMEOUT_MS;
    return t;
}

void pcie_remote_transport_destroy(PcieRemoteTransport *t)
{
    if (!t) {
        return;
    }
    t->ops->destroy(t);
}

int pcie_remote_transport_open(PcieRemoteTransport *t, Error **errp)
{
    return t->ops->open(t, errp);
}

void pcie_remote_transport_close(PcieRemoteTransport *t)
{
    if (t) {
        t->ops->close(t);
    }
}

bool pcie_remote_transport_is_link_up(PcieRemoteTransport *t)
{
    if (!t) {
        return false;
    }
    return t->ops->is_link_up(t);
}

int pcie_remote_transport_send_msg(PcieRemoteTransport *t,
                                   const PcieRemoteMsgHdr *hdr,
                                   const void *payload,
                                   Error **errp)
{
    return t->ops->send_msg(t, hdr, payload, errp);
}

int pcie_remote_transport_request_sync(PcieRemoteTransport *t,
                                       const PcieRemoteMsgHdr *req_hdr,
                                       const void *req_payload,
                                       PcieRemoteMsgHdr *rsp_hdr,
                                       void *rsp_payload,
                                       size_t max_rsp_len,
                                       Error **errp)
{
    return t->ops->request_sync(t, req_hdr, req_payload,
                                rsp_hdr, rsp_payload, max_rsp_len, errp);
}

void pcie_remote_transport_set_callbacks(PcieRemoteTransport *t,
                                         PcieRemoteRxCb rx_cb,
                                         PcieRemoteLinkCb link_cb,
                                         void *opaque)
{
    t->rx_cb = rx_cb;
    t->link_cb = link_cb;
    t->cb_opaque = opaque;
    if (t->ops->set_callbacks) {
        t->ops->set_callbacks(t, rx_cb, link_cb, opaque);
    }
}
