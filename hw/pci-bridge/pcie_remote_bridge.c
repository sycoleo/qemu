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
#include "hw/pci-bridge/pcie_remote_log.h"
#include "hw/pci-bridge/pcie_remote_proto.h"
#include "hw/pci-bridge/pcie_remote_transport.h"

#define TYPE_PCIE_REMOTE_BRIDGE "pcie-remote-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(PcieRemoteBridgeState, PCIE_REMOTE_BRIDGE)

#define PCIE_REMOTE_DEFAULT_CRS_RETRY_MS    10U
#define PCIE_REMOTE_DEFAULT_CRS_MAX_RETRIES 100U
#define PCIE_REMOTE_CRS_VID_16              0x0001U
#define PCIE_REMOTE_CRS_VID_32              0xFFFF0001U

struct PcieRemoteBridgeState {
    PCIDevice parent_obj;

    char *transport_type;
    char *path;
    bool server;
    uint32_t timeout_ms;
    uint32_t crs_retry_interval_ms;
    uint32_t crs_max_retries;
    char *log_file;
    char *log_format;

    PcieRemoteTransport *transport;
    PcieRemoteLogger *logger;
    uint32_t next_seq;
};

static void pcie_remote_bridge_link_cb(PcieRemoteTransport *t,
                                       bool link_up,
                                       void *opaque)
{
    PcieRemoteBridgeState *s = opaque;

    pcie_remote_log_link(s->logger, link_up, s->path);
}

static bool pcie_remote_bridge_rp_crssve_enabled(PCIDevice *rp)
{
    if (!rp || !rp->exp.exp_cap ||
        pcie_cap_get_type(rp) != PCI_EXP_TYPE_ROOT_PORT) {
        return false;
    }

    return !!(pci_get_word(rp->config + rp->exp.exp_cap + PCI_EXP_RTCTL) &
              PCI_EXP_RTCTL_CRSSVE);
}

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
    int64_t t0;
    int64_t rtt_us;
    uint32_t attempt;

    assert(len <= 4);

    rp_sec = rp ? rp->config[PCI_SECONDARY_BUS] : 0;
    cfg_type = (rp && bus_num == rp_sec) ? PCIE_REMOTE_CFG_TYPE0
                                         : PCIE_REMOTE_CFG_TYPE1;

    if (!rp || !pci_bridge_bus_in_range(rp, bus_num)) {
        const char *reason = (rp &&
                              (pci_get_word(rp->config + PCI_BRIDGE_CONTROL) &
                               PCI_BRIDGE_CTL_BUS_RESET))
                             ? "secondary-bus-reset" : "bus-out-of-range";
        pcie_remote_log_drop(s->logger, "CFG_RD", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len, reason, -1);
        return ~0U;
    }
    if (addr >= limit) {
        pcie_remote_log_drop(s->logger, "CFG_RD", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len,
                             "addr-out-of-range", -1);
        return ~0U;
    }

    /*
     * Per PCIe Base Spec, on a point-to-point link without ARI forwarding,
     * Type 0 config requests targeting non-zero device numbers return UR.
     */
    if (cfg_type == PCIE_REMOTE_CFG_TYPE0 &&
        PCI_SLOT(devfn) != 0 &&
        !pcie_cap_is_arifwd_enabled(rp)) {
        pcie_remote_log_drop(s->logger, "CFG_RD", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len,
                             "non-zero-dev-type0", -1);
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

    for (attempt = 0; ; attempt++) {
        pcie_remote_hdr_init(&req_hdr, PCIE_REMOTE_MSG_CFG_READ,
                             ++s->next_seq, sizeof(req));
        pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_TX, &req_hdr, &req,
                              -1, attempt ? "crs-retry" : NULL);

        t0 = g_get_monotonic_time();
        if (pcie_remote_transport_request_sync(s->transport, &req_hdr, &req,
                                               &rsp_hdr, &cpl, sizeof(cpl),
                                               &local_err) < 0) {
            rtt_us = g_get_monotonic_time() - t0;
            pcie_remote_log_drop(s->logger, "CFG_RD", cfg_type, bus_num, devfn,
                                 (uint16_t)addr, (uint8_t)eff_len,
                                 error_get_pretty(local_err), rtt_us);
            error_free(local_err);
            return ~0U;
        }
        rtt_us = g_get_monotonic_time() - t0;

        if (le16_to_cpu(rsp_hdr.type) != PCIE_REMOTE_MSG_CPL ||
            le32_to_cpu(rsp_hdr.payload_len) != sizeof(cpl)) {
            pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, NULL,
                                  rtt_us, "invalid-cpl");
            return ~0U;
        }

        if (cpl.status == PCIE_REMOTE_CPL_SC) {
            pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, &cpl,
                                  rtt_us, NULL);
            return le32_to_cpu(cpl.data);
        }

        if (cpl.status == PCIE_REMOTE_CPL_CRS) {
            /*
             * Per PCIe Base Spec (2.3.1 / 2.3.2): if the Root Port has CRS
             * Software Visibility enabled (RTCTL.CRSSVE=1) and this Config
             * Read includes both bytes of the Vendor ID (offset 0, 2B or 4B),
             * synthesize 0x0001 / 0xFFFF0001 instead of retrying in hardware.
             */
            if (pcie_remote_bridge_rp_crssve_enabled(rp) &&
                addr == PCI_VENDOR_ID && (eff_len == 2 || eff_len == 4)) {
                pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr,
                                      &cpl, rtt_us, "crs-sv");
                return (eff_len == 2) ? PCIE_REMOTE_CRS_VID_16
                                      : PCIE_REMOTE_CRS_VID_32;
            }

            pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, &cpl,
                                  rtt_us, "crs-retry");
            if (attempt >= s->crs_max_retries) {
                pcie_remote_log_drop(s->logger, "CFG_RD", cfg_type, bus_num,
                                     devfn, (uint16_t)addr, (uint8_t)eff_len,
                                     "crs-retry-exhausted", rtt_us);
                return ~0U;
            }
            if (s->crs_retry_interval_ms > 0) {
                g_usleep((gulong)s->crs_retry_interval_ms * 1000UL);
            }
            continue;
        }

        pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, &cpl,
                              rtt_us, NULL);
        return ~0U;
    }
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
    int64_t t0;
    int64_t rtt_us;
    uint32_t attempt;

    assert(len <= 4);

    rp_sec = rp ? rp->config[PCI_SECONDARY_BUS] : 0;
    cfg_type = (rp && bus_num == rp_sec) ? PCIE_REMOTE_CFG_TYPE0
                                         : PCIE_REMOTE_CFG_TYPE1;

    if (!rp || !pci_bridge_bus_in_range(rp, bus_num)) {
        const char *reason = (rp &&
                              (pci_get_word(rp->config + PCI_BRIDGE_CONTROL) &
                               PCI_BRIDGE_CTL_BUS_RESET))
                             ? "secondary-bus-reset" : "bus-out-of-range";
        pcie_remote_log_drop(s->logger, "CFG_WR", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len, reason, -1);
        return;
    }
    if (addr >= limit) {
        pcie_remote_log_drop(s->logger, "CFG_WR", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len,
                             "addr-out-of-range", -1);
        return;
    }

    if (cfg_type == PCIE_REMOTE_CFG_TYPE0 &&
        PCI_SLOT(devfn) != 0 &&
        !pcie_cap_is_arifwd_enabled(rp)) {
        pcie_remote_log_drop(s->logger, "CFG_WR", cfg_type, bus_num, devfn,
                             (uint16_t)addr, (uint8_t)len,
                             "non-zero-dev-type0", -1);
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

    for (attempt = 0; ; attempt++) {
        pcie_remote_hdr_init(&req_hdr, PCIE_REMOTE_MSG_CFG_WRITE,
                             ++s->next_seq, sizeof(req));
        pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_TX, &req_hdr, &req,
                              -1, attempt ? "crs-retry" : NULL);

        t0 = g_get_monotonic_time();
        if (pcie_remote_transport_request_sync(s->transport, &req_hdr, &req,
                                               &rsp_hdr, &cpl, sizeof(cpl),
                                               &local_err) < 0) {
            rtt_us = g_get_monotonic_time() - t0;
            pcie_remote_log_drop(s->logger, "CFG_WR", cfg_type, bus_num, devfn,
                                 (uint16_t)addr, (uint8_t)eff_len,
                                 error_get_pretty(local_err), rtt_us);
            error_free(local_err);
            return;
        }
        rtt_us = g_get_monotonic_time() - t0;

        if (le16_to_cpu(rsp_hdr.type) != PCIE_REMOTE_MSG_CPL ||
            le32_to_cpu(rsp_hdr.payload_len) != sizeof(cpl)) {
            pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, NULL,
                                  rtt_us, "invalid-cpl");
            return;
        }

        if (cpl.status == PCIE_REMOTE_CPL_CRS) {
            /* CRS Software Visibility never applies to Configuration Writes */
            pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, &cpl,
                                  rtt_us, "crs-retry");
            if (attempt >= s->crs_max_retries) {
                pcie_remote_log_drop(s->logger, "CFG_WR", cfg_type, bus_num,
                                     devfn, (uint16_t)addr, (uint8_t)eff_len,
                                     "crs-retry-exhausted", rtt_us);
                return;
            }
            if (s->crs_retry_interval_ms > 0) {
                g_usleep((gulong)s->crs_retry_interval_ms * 1000UL);
            }
            continue;
        }

        pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, &rsp_hdr, &cpl,
                              rtt_us, NULL);
        return;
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
    const char *label = DEVICE(d)->id ? DEVICE(d)->id : TYPE_PCIE_REMOTE_BRIDGE;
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

    s->logger = pcie_remote_log_create(label, s->log_file, s->log_format, errp);
    if (!s->logger) {
        return;
    }

    rc = pcie_endpoint_cap_init(d, 0x40);
    if (rc < 0) {
        error_setg(errp, "pcie-remote-bridge: failed to init PCIe cap (%d)",
                   rc);
        goto err_log;
    }

    tcfg = (PcieRemoteTransportConfig) {
        .type = s->transport_type,
        .path = s->path,
        .server = s->server,
        .timeout_ms = s->timeout_ms,
    };

    s->transport = pcie_remote_transport_create(&tcfg, errp);
    if (!s->transport) {
        goto err_cap;
    }

    pcie_remote_transport_set_callbacks(s->transport, NULL,
                                        pcie_remote_bridge_link_cb, s);

    if (pcie_remote_transport_open(s->transport, errp) < 0) {
        pcie_remote_transport_destroy(s->transport);
        s->transport = NULL;
        goto err_cap;
    }

    /*
     * Advertise CRS Software Visibility on the parent Root Port so the Guest
     * OS / firmware can opt into CRS SV via RTCTL.CRSSVE.
     */
    {
        PCIDevice *rp = pci_bridge_get_device(bus);

        if (rp && rp->exp.exp_cap &&
            pcie_cap_get_type(rp) == PCI_EXP_TYPE_ROOT_PORT) {
            pci_word_test_and_set_mask(rp->config + rp->exp.exp_cap +
                                       PCI_EXP_RTCAP,
                                       PCI_EXP_RTCAP_CRSVIS);
            pci_word_test_and_set_mask(rp->wmask + rp->exp.exp_cap +
                                       PCI_EXP_RTCTL,
                                       PCI_EXP_RTCTL_CRSSVE);
        }
    }

    pci_bus_set_remote_cfg_ops(bus, &pcie_remote_bridge_cfg_ops, s);
    return;

err_cap:
    pcie_cap_exit(d);
err_log:
    pcie_remote_log_destroy(s->logger);
    s->logger = NULL;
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
    pcie_remote_log_destroy(s->logger);
    s->logger = NULL;
    pcie_cap_exit(d);
}

static void pcie_remote_bridge_reset(DeviceState *qdev)
{
    PcieRemoteBridgeState *s = PCIE_REMOTE_BRIDGE(qdev);
    PCIDevice *d = PCI_DEVICE(qdev);
    PCIBus *bus = pci_get_bus(d);
    PCIDevice *rp = bus ? pci_bridge_get_device(bus) : NULL;
    PcieRemoteMsgHdr hdr;
    PcieRemoteResetReq req;
    Error *local_err = NULL;

    if (!s->transport || !rp) {
        return;
    }

    /*
     * Only forward PCIe in-band Hot Reset when triggered by Root Port
     * Secondary Bus Reset (0 -> 1). Board-level Host cold reboot (PERST#,
     * where SBR is 0) is not an in-band PCIe link reset.
     */
    if (!(pci_get_word(rp->config + PCI_BRIDGE_CONTROL) &
          PCI_BRIDGE_CTL_BUS_RESET)) {
        return;
    }

    memset(&req, 0, sizeof(req));
    req.reset_type = PCIE_REMOTE_RESET_HOT;
    pcie_remote_hdr_init(&hdr, PCIE_REMOTE_MSG_RESET,
                         ++s->next_seq, sizeof(req));
    pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_TX, &hdr, &req,
                          -1, "rp-sbr");

    /* Hot Reset is a posted in-band signal (no CPL) */
    if (pcie_remote_transport_send_msg(s->transport, &hdr, &req,
                                       &local_err) < 0) {
        pcie_remote_log_drop(s->logger, "RESET", PCIE_REMOTE_CFG_TYPE0,
                             rp->config[PCI_SECONDARY_BUS], 0, 0, 0,
                             error_get_pretty(local_err), -1);
        error_free(local_err);
    }
}

static Property pcie_remote_bridge_props[] = {
    DEFINE_PROP_STRING("transport", PcieRemoteBridgeState, transport_type),
    DEFINE_PROP_STRING("path", PcieRemoteBridgeState, path),
    DEFINE_PROP_BOOL("server", PcieRemoteBridgeState, server, false),
    DEFINE_PROP_UINT32("timeout-ms", PcieRemoteBridgeState, timeout_ms,
                       PCIE_REMOTE_DEFAULT_TIMEOUT_MS),
    DEFINE_PROP_UINT32("crs-retry-interval-ms", PcieRemoteBridgeState,
                       crs_retry_interval_ms,
                       PCIE_REMOTE_DEFAULT_CRS_RETRY_MS),
    DEFINE_PROP_UINT32("crs-max-retries", PcieRemoteBridgeState,
                       crs_max_retries,
                       PCIE_REMOTE_DEFAULT_CRS_MAX_RETRIES),
    DEFINE_PROP_STRING("log-file", PcieRemoteBridgeState, log_file),
    DEFINE_PROP_STRING("log-format", PcieRemoteBridgeState, log_format),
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
    dc->reset = pcie_remote_bridge_reset;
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
