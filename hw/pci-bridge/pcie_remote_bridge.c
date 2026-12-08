/*
 * PCIe Remote Bridge Device (Host QEMU side)
 *
 * Attached beneath a standard pcie-root-port to bridge configuration space
 * transactions across processes to a remote Switch QEMU instance.
 *
 * Example:
 *   -device pcie-root-port,id=rp0,slot=1,chassis=1 \
 *   -device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,\
 *           transport=unix,path=/tmp/pcie-bridge.sock,server=off
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "hw/qdev-properties.h"
#include "hw/pci-bridge/pcie_remote_proto.h"
#include "hw/pci-bridge/pcie_remote_transport.h"

#define TYPE_PCIE_REMOTE_BRIDGE "pcie-remote-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(PcieRemoteBridgeState, PCIE_REMOTE_BRIDGE)

struct PcieRemoteBridgeState {
    PCIDevice parent_obj;

    char *transport_type;
    char *path;
    bool server;
    uint32_t timeout_ms;

    PcieRemoteTransport *transport;
    uint32_t next_seq;
};

static uint32_t pcie_remote_bridge_cfg_read(void *opaque, uint8_t bus_num,
                                            uint8_t devfn, uint32_t addr,
                                            uint32_t limit, unsigned len)
{
    PcieRemoteBridgeState *s = opaque;
    PCIDevice *d = PCI_DEVICE(s);
    PCIBus *bus = pci_get_bus(d);
    PCIDevice *rp = pci_bridge_get_device(bus);
    PcieRemoteMsgHdr req_hdr;
    PcieRemoteMsgHdr rsp_hdr;
    PcieRemoteCfgReq req;
    PcieRemoteCpl cpl;
    Error *local_err = NULL;
    uint8_t rp_sec;
    uint8_t cfg_type;
    unsigned eff_len;

    assert(len <= 4);

    if (!rp || !pci_bridge_bus_in_range(rp, bus_num)) {
        return ~0U;
    }
    if (addr >= limit) {
        return ~0U;
    }

    rp_sec = rp->config[PCI_SECONDARY_BUS];
    cfg_type = (bus_num == rp_sec) ? PCIE_REMOTE_CFG_TYPE0
                                   : PCIE_REMOTE_CFG_TYPE1;

    /*
     * Per PCIe Base Spec, on a point-to-point link without ARI forwarding,
     * Type 0 config requests targeting non-zero device numbers return UR.
     */
    if (cfg_type == PCIE_REMOTE_CFG_TYPE0 &&
        PCI_SLOT(devfn) != 0 &&
        !pcie_cap_is_arifwd_enabled(rp)) {
        return ~0U;
    }

    eff_len = MIN(len, limit - addr);

    memset(&req, 0, sizeof(req));
    req.bus = bus_num;
    req.devfn = devfn;
    req.cfg_type = cfg_type;
    req.size = (uint8_t)eff_len;
    req.offset = cpu_to_le16((uint16_t)addr);
    req.limit = cpu_to_le16((uint16_t)limit);
    req.data = 0;

    pcie_remote_hdr_init(&req_hdr, PCIE_REMOTE_MSG_CFG_READ,
                         ++s->next_seq, sizeof(req));

    if (pcie_remote_transport_request_sync(s->transport, &req_hdr, &req,
                                           &rsp_hdr, &cpl, sizeof(cpl),
                                           &local_err) < 0) {
        error_free(local_err);
        return ~0U;
    }

    if (le16_to_cpu(rsp_hdr.type) != PCIE_REMOTE_MSG_CPL ||
        le32_to_cpu(rsp_hdr.payload_len) != sizeof(cpl) ||
        cpl.status != PCIE_REMOTE_CPL_SC) {
        return ~0U;
    }

    return le32_to_cpu(cpl.data);
}

static void pcie_remote_bridge_cfg_write(void *opaque, uint8_t bus_num,
                                         uint8_t devfn, uint32_t addr,
                                         uint32_t limit, uint32_t val,
                                         unsigned len)
{
    PcieRemoteBridgeState *s = opaque;
    PCIDevice *d = PCI_DEVICE(s);
    PCIBus *bus = pci_get_bus(d);
    PCIDevice *rp = pci_bridge_get_device(bus);
    PcieRemoteMsgHdr req_hdr;
    PcieRemoteMsgHdr rsp_hdr;
    PcieRemoteCfgReq req;
    PcieRemoteCpl cpl;
    Error *local_err = NULL;
    uint8_t rp_sec;
    uint8_t cfg_type;
    unsigned eff_len;

    assert(len <= 4);

    if (!rp || !pci_bridge_bus_in_range(rp, bus_num)) {
        return;
    }
    if (addr >= limit) {
        return;
    }

    rp_sec = rp->config[PCI_SECONDARY_BUS];
    cfg_type = (bus_num == rp_sec) ? PCIE_REMOTE_CFG_TYPE0
                                   : PCIE_REMOTE_CFG_TYPE1;

    if (cfg_type == PCIE_REMOTE_CFG_TYPE0 &&
        PCI_SLOT(devfn) != 0 &&
        !pcie_cap_is_arifwd_enabled(rp)) {
        return;
    }

    eff_len = MIN(len, limit - addr);

    memset(&req, 0, sizeof(req));
    req.bus = bus_num;
    req.devfn = devfn;
    req.cfg_type = cfg_type;
    req.size = (uint8_t)eff_len;
    req.offset = cpu_to_le16((uint16_t)addr);
    req.limit = cpu_to_le16((uint16_t)limit);
    req.data = cpu_to_le32(val);

    pcie_remote_hdr_init(&req_hdr, PCIE_REMOTE_MSG_CFG_WRITE,
                         ++s->next_seq, sizeof(req));

    if (pcie_remote_transport_request_sync(s->transport, &req_hdr, &req,
                                           &rsp_hdr, &cpl, sizeof(cpl),
                                           &local_err) < 0) {
        error_free(local_err);
    }
}

static const PCIBusRemoteCfgOps pcie_remote_bridge_cfg_ops = {
    .cfg_read = pcie_remote_bridge_cfg_read,
    .cfg_write = pcie_remote_bridge_cfg_write,
};

static void pcie_remote_bridge_realize(PCIDevice *d, Error **errp)
{
    PcieRemoteBridgeState *s = PCIE_REMOTE_BRIDGE(d);
    PCIBus *bus = pci_get_bus(d);
    PcieRemoteTransportConfig tcfg;
    int rc;

    if (!s->path || !s->path[0]) {
        error_setg(errp, "pcie-remote-bridge: 'path' property is required");
        return;
    }

    if (!bus->parent_dev || !IS_PCI_BRIDGE(bus->parent_dev)) {
        error_setg(errp,
                   "pcie-remote-bridge must be attached behind a PCIe Root Port"
                   " or PCI-to-PCI bridge");
        return;
    }

    if (bus->remote_cfg_ops) {
        error_setg(errp,
                   "pcie-remote-bridge: parent bus already has a remote bridge");
        return;
    }

    rc = pcie_endpoint_cap_init(d, 0x40);
    if (rc < 0) {
        error_setg(errp, "pcie-remote-bridge: failed to init PCIe cap (%d)",
                   rc);
        return;
    }

    tcfg = (PcieRemoteTransportConfig) {
        .type = s->transport_type,
        .path = s->path,
        .server = s->server,
        .timeout_ms = s->timeout_ms,
    };

    s->transport = pcie_remote_transport_create(&tcfg, errp);
    if (!s->transport) {
        pcie_cap_exit(d);
        return;
    }

    if (pcie_remote_transport_open(s->transport, errp) < 0) {
        pcie_remote_transport_destroy(s->transport);
        s->transport = NULL;
        pcie_cap_exit(d);
        return;
    }

    pci_bus_set_remote_cfg_ops(bus, &pcie_remote_bridge_cfg_ops, s);
}

static void pcie_remote_bridge_exit(PCIDevice *d)
{
    PcieRemoteBridgeState *s = PCIE_REMOTE_BRIDGE(d);
    PCIBus *bus = pci_get_bus(d);

    if (bus && bus->remote_cfg_opaque == s) {
        pci_bus_set_remote_cfg_ops(bus, NULL, NULL);
    }

    pcie_remote_transport_destroy(s->transport);
    s->transport = NULL;
    pcie_cap_exit(d);
}

static Property pcie_remote_bridge_props[] = {
    DEFINE_PROP_STRING("transport", PcieRemoteBridgeState, transport_type),
    DEFINE_PROP_STRING("path", PcieRemoteBridgeState, path),
    DEFINE_PROP_BOOL("server", PcieRemoteBridgeState, server, false),
    DEFINE_PROP_UINT32("timeout-ms", PcieRemoteBridgeState, timeout_ms,
                       PCIE_REMOTE_DEFAULT_TIMEOUT_MS),
    DEFINE_PROP_END_OF_LIST(),
};

static void pcie_remote_bridge_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = pcie_remote_bridge_realize;
    k->exit = pcie_remote_bridge_exit;
    k->vendor_id = PCI_VENDOR_ID_REDHAT;
    k->device_id = PCI_DEVICE_ID_REDHAT_PCIE_BRIDGE;
    k->class_id = PCI_CLASS_BRIDGE_OTHER;

    dc->desc = "PCIe Remote Cross-QEMU Bridge (Host side)";
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, pcie_remote_bridge_props);
}

static const TypeInfo pcie_remote_bridge_info = {
    .name = TYPE_PCIE_REMOTE_BRIDGE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(PcieRemoteBridgeState),
    .class_init = pcie_remote_bridge_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void pcie_remote_bridge_register_types(void)
{
    type_register_static(&pcie_remote_bridge_info);
}

type_init(pcie_remote_bridge_register_types)
