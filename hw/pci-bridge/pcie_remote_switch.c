/*
 * PCIe Remote Switch Bridge Endpoint (Switch QEMU side)
 *
 * User-creatable QOM object that connects a Switch QEMU's Upstream Port (USP)
 * to a Host QEMU's pcie-remote-bridge over a PcieRemoteTransport backend.
 *
 * Example:
 *   -device x3130-upstream,id=usp0,bus=pcie.0,addr=0x4 \
 *   -device xio3130-downstream,id=dsp0,bus=usp0,chassis=1,slot=0,addr=0x0 \
 *   -device edu,id=ep0,bus=dsp0,addr=0x0 \
 *   -object pcie-remote-switch,id=swbr0,usp=usp0,\
 *           transport=unix,path=/tmp/pcie-bridge.sock,server=on
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qom/object_interfaces.h"
#include "qemu/module.h"
#include "qemu/notify.h"
#include "qemu/error-report.h"
#include "sysemu/sysemu.h"
#include "hw/qdev-core.h"
#include "hw/sysbus.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_host.h"
#include "hw/pci-bridge/pcie_remote_log.h"
#include "hw/pci-bridge/pcie_remote_proto.h"
#include "hw/pci-bridge/pcie_remote_transport.h"
#include "hw/pci-bridge/pcie_switch.h"

#define TYPE_PCIE_REMOTE_SWITCH "pcie-remote-switch"
OBJECT_DECLARE_SIMPLE_TYPE(PcieRemoteSwitch, PCIE_REMOTE_SWITCH)

struct PcieRemoteSwitch {
    Object parent;

    char *usp_id;
    char *switch_id;
    uint32_t station;
    uint32_t port;
    char *transport_type;
    char *path;
    bool server;
    uint32_t timeout_ms;
    char *log_file;
    char *log_format;

    Notifier machine_done;
    bool machine_done_registered;

    PCIDevice *usp;
    PcieSwitchState *sw;
    DeviceListener dev_listener;
    bool dev_listener_registered;

    PcieRemoteTransport *transport;
    PcieRemoteLogger *logger;
};

static void pcie_remote_switch_link_cb(PcieRemoteTransport *t,
                                       bool link_up,
                                       void *opaque)
{
    PcieRemoteSwitch *s = opaque;

    pcie_remote_log_link(s->logger, link_up, s->path);
}

static void pcie_remote_switch_send_cpl(PcieRemoteSwitch *s,
                                        PcieRemoteTransport *t,
                                        uint32_t seq_id,
                                        uint8_t status,
                                        uint32_t data,
                                        int64_t proc_us,
                                        const char *detail)
{
    PcieRemoteMsgHdr hdr;
    PcieRemoteCpl cpl;
    Error *local_err = NULL;

    memset(&cpl, 0, sizeof(cpl));
    cpl.status = status;
    cpl.data = cpu_to_le32(data);

    pcie_remote_hdr_init(&hdr, PCIE_REMOTE_MSG_CPL, seq_id, sizeof(cpl));
    pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_TX, &hdr, &cpl,
                          proc_us, detail);
    if (pcie_remote_transport_send_msg(t, &hdr, &cpl, &local_err) < 0) {
        error_free(local_err);
    }
}

static PCIDevice *pcie_remote_switch_route_cfg(PcieRemoteSwitch *s,
                                               uint8_t cfg_type,
                                               uint8_t bus,
                                               uint8_t devfn)
{
    if (!s->usp) {
        return NULL;
    }

    if (cfg_type == PCIE_REMOTE_CFG_TYPE0) {
        PCIBus *usp_bus = pci_get_bus(s->usp);
        uint8_t mapped_devfn;

        /*
         * Map Host Type 0 (slot=0, fn=F) onto the USP's slot on its parent bus
         * so the Switch USP can reside at any slot regardless of Switch machine
         * layout (e.g. q35, virt, x-remote, or custom RISC-V Switch SoC).
         */
        if (PCI_SLOT(devfn) != 0) {
            return NULL;
        }
        mapped_devfn = PCI_DEVFN(PCI_SLOT(s->usp->devfn), PCI_FUNC(devfn));
        return usp_bus->devices[mapped_devfn];
    }

    if (cfg_type == PCIE_REMOTE_CFG_TYPE1) {
        PCIBus *sec_bus;

        if (!IS_PCI_BRIDGE(s->usp) || !pci_bridge_bus_in_range(s->usp, bus)) {
            return NULL;
        }
        sec_bus = pci_bridge_get_sec_bus(PCI_BRIDGE(s->usp));
        return pci_find_device(sec_bus, bus, devfn);
    }

    return NULL;
}

static void pcie_remote_switch_handle_cfg(PcieRemoteSwitch *s,
                                          PcieRemoteTransport *t,
                                          uint16_t msg_type,
                                          uint32_t seq_id,
                                          const void *payload,
                                          uint32_t payload_len,
                                          int64_t rx_ts_us)
{
    PcieRemoteCfgReq req;
    PCIDevice *target;
    uint16_t offset;
    uint16_t req_limit;
    uint32_t eff_limit;
    uint32_t val;

    if (payload_len != sizeof(req) || !payload) {
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_UR, ~0U,
                                    g_get_monotonic_time() - rx_ts_us,
                                    "bad-payload");
        return;
    }

    memcpy(&req, payload, sizeof(req));
    if (req.size != 1 && req.size != 2 && req.size != 4) {
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_UR, ~0U,
                                    g_get_monotonic_time() - rx_ts_us,
                                    "bad-size");
        return;
    }

    offset = le16_to_cpu(req.offset);
    req_limit = le16_to_cpu(req.limit);

    if (s->sw) {
        uint8_t status;
        const char *detail = NULL;

        if (msg_type == PCIE_REMOTE_MSG_CFG_READ) {
            status = pcie_switch_cfg_read(s->sw, s->station, s->port,
                                          req.cfg_type, req.bus, req.devfn,
                                          offset, req_limit, req.size, &val);
            if (status == PCIE_REMOTE_CPL_CRS) {
                detail = "crs";
            } else if (status != PCIE_REMOTE_CPL_SC) {
                detail = "lut-route-miss";
            }
            pcie_remote_switch_send_cpl(s, t, seq_id, status, val,
                                        g_get_monotonic_time() - rx_ts_us,
                                        detail);
        } else {
            val = le32_to_cpu(req.data);
            status = pcie_switch_cfg_write(s->sw, s->station, s->port,
                                           req.cfg_type, req.bus, req.devfn,
                                           offset, req_limit, val, req.size);
            if (status == PCIE_REMOTE_CPL_CRS) {
                detail = "crs";
            } else if (status != PCIE_REMOTE_CPL_SC) {
                detail = "lut-route-miss";
            }
            pcie_remote_switch_send_cpl(s, t, seq_id, status, 0,
                                        g_get_monotonic_time() - rx_ts_us,
                                        detail);
        }
        return;
    }

    target = pcie_remote_switch_route_cfg(s, req.cfg_type, req.bus, req.devfn);
    if (!target) {
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_UR, ~0U,
                                    g_get_monotonic_time() - rx_ts_us,
                                    "route-miss");
        return;
    }

    eff_limit = MIN((uint32_t)req_limit, pci_config_size(target));
    if (offset >= eff_limit) {
        if (msg_type == PCIE_REMOTE_MSG_CFG_READ) {
            pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_SC, ~0U,
                                        g_get_monotonic_time() - rx_ts_us,
                                        "offset-oob");
        } else {
            pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_SC, 0,
                                        g_get_monotonic_time() - rx_ts_us,
                                        "offset-oob");
        }
        return;
    }

    if (msg_type == PCIE_REMOTE_MSG_CFG_READ) {
        val = pci_host_config_read_common(target, offset, eff_limit, req.size);
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_SC, val,
                                    g_get_monotonic_time() - rx_ts_us, NULL);
    } else {
        val = le32_to_cpu(req.data);
        pci_host_config_write_common(target, offset, eff_limit, val, req.size);
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_SC, 0,
                                    g_get_monotonic_time() - rx_ts_us, NULL);
    }
}

static void pcie_remote_switch_rx_cb(PcieRemoteTransport *t,
                                     const PcieRemoteMsgHdr *hdr,
                                     const void *payload,
                                     void *opaque)
{
    PcieRemoteSwitch *s = opaque;
    uint16_t type = le16_to_cpu(hdr->type);
    uint32_t seq_id = le32_to_cpu(hdr->seq_id);
    uint32_t payload_len = le32_to_cpu(hdr->payload_len);
    int64_t rx_ts_us = g_get_monotonic_time();

    pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_RX, hdr, payload,
                          -1, NULL);

    switch (type) {
    case PCIE_REMOTE_MSG_HELLO: {
        PcieRemoteMsgHdr rsp_hdr;
        PcieRemoteHello rsp;
        Error *local_err = NULL;

        memset(&rsp, 0, sizeof(rsp));
        rsp.features = cpu_to_le32(PCIE_REMOTE_FEAT_CFG |
                                   PCIE_REMOTE_FEAT_RESET);
        rsp.max_payload = cpu_to_le32(PCIE_REMOTE_MAX_PAYLOAD_SIZE);
        pcie_remote_hdr_init(&rsp_hdr, PCIE_REMOTE_MSG_HELLO,
                             seq_id, sizeof(rsp));
        pcie_remote_log_frame(s->logger, PCIE_REMOTE_LOG_TX, &rsp_hdr, &rsp,
                              g_get_monotonic_time() - rx_ts_us, NULL);
        if (pcie_remote_transport_send_msg(t, &rsp_hdr, &rsp, &local_err) < 0) {
            error_free(local_err);
        }
        break;
    }
    case PCIE_REMOTE_MSG_CFG_READ:
    case PCIE_REMOTE_MSG_CFG_WRITE:
        pcie_remote_switch_handle_cfg(s, t, type, seq_id, payload, payload_len,
                                      rx_ts_us);
        break;
    case PCIE_REMOTE_MSG_RESET: {
        PcieRemoteResetReq req;

        /* Posted in-band Hot Reset: execute non-sticky reset, no CPL */
        if (payload && payload_len == sizeof(req)) {
            memcpy(&req, payload, sizeof(req));
            if (req.reset_type == PCIE_REMOTE_RESET_HOT) {
                if (s->sw) {
                    pcie_switch_hot_reset_ingress(s->sw, s->station, s->port);
                } else if (s->usp) {
                    pcie_switch_hot_reset_device(s->usp);
                }
            }
        }
        break;
    }
    default:
        pcie_remote_switch_send_cpl(s, t, seq_id, PCIE_REMOTE_CPL_UR, ~0U,
                                    g_get_monotonic_time() - rx_ts_us,
                                    "unsupported-msg");
        break;
    }
}

static void pcie_remote_switch_dev_unrealize(DeviceListener *listener,
                                             DeviceState *dev)
{
    PcieRemoteSwitch *s = container_of(listener, PcieRemoteSwitch,
                                       dev_listener);

    if (s->usp && DEVICE(s->usp) == dev) {
        s->usp = NULL;
    }
    if (s->sw && DEVICE(s->sw) == dev) {
        s->sw = NULL;
    }
}

static bool pcie_remote_switch_start(PcieRemoteSwitch *s, Error **errp)
{
    DeviceState *dev;
    PcieRemoteTransportConfig tcfg;
    const char *obj_id = object_get_canonical_path_component(OBJECT(s));
    const char *label = (obj_id && obj_id[0]) ? obj_id
                                              : TYPE_PCIE_REMOTE_SWITCH;

    if (s->switch_id && s->switch_id[0]) {
        dev = qdev_find_recursive(sysbus_get_default(), s->switch_id);
        if (!dev || !object_dynamic_cast(OBJECT(dev), TYPE_PCIE_SWITCH)) {
            error_setg(errp,
                       "pcie-remote-switch: pcie-switch device '%s' not found",
                       s->switch_id);
            return false;
        }
        s->sw = PCIE_SWITCH(dev);
        if (!pcie_switch_validate_port(s->sw, s->station, s->port, errp)) {
            s->sw = NULL;
            return false;
        }
    } else {
        dev = qdev_find_recursive(sysbus_get_default(), s->usp_id);
        if (!dev || !object_dynamic_cast(OBJECT(dev), TYPE_PCI_DEVICE)) {
            error_setg(errp,
                       "pcie-remote-switch: PCI device '%s' not found",
                       s->usp_id);
            return false;
        }
        s->usp = PCI_DEVICE(dev);
    }

    s->logger = pcie_remote_log_create(label, s->log_file, s->log_format, errp);
    if (!s->logger) {
        return false;
    }

    s->dev_listener.unrealize = pcie_remote_switch_dev_unrealize;
    device_listener_register(&s->dev_listener);
    s->dev_listener_registered = true;

    tcfg = (PcieRemoteTransportConfig) {
        .type = s->transport_type,
        .path = s->path,
        .server = s->server,
        .timeout_ms = s->timeout_ms,
    };

    s->transport = pcie_remote_transport_create(&tcfg, errp);
    if (!s->transport) {
        pcie_remote_log_destroy(s->logger);
        s->logger = NULL;
        return false;
    }

    pcie_remote_transport_set_callbacks(s->transport,
                                        pcie_remote_switch_rx_cb,
                                        pcie_remote_switch_link_cb, s);

    if (pcie_remote_transport_open(s->transport, errp) < 0) {
        pcie_remote_transport_destroy(s->transport);
        s->transport = NULL;
        pcie_remote_log_destroy(s->logger);
        s->logger = NULL;
        return false;
    }

    return true;
}

static void pcie_remote_switch_machine_done(Notifier *notifier, void *data)
{
    PcieRemoteSwitch *s = container_of(notifier, PcieRemoteSwitch,
                                       machine_done);
    Error *local_err = NULL;

    if (!pcie_remote_switch_start(s, &local_err)) {
        error_report_err(local_err);
        exit(EXIT_FAILURE);
    }
}

static void pcie_remote_switch_complete(UserCreatable *uc, Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(uc);
    bool has_usp = s->usp_id && s->usp_id[0];
    bool has_switch = s->switch_id && s->switch_id[0];

    if (has_usp == has_switch) {
        error_setg(errp,
                   "pcie-remote-switch: specify exactly one of 'usp' or "
                   "'switch'");
        return;
    }
    if (!s->path || !s->path[0]) {
        error_setg(errp, "pcie-remote-switch: 'path' property is required");
        return;
    }

    if (phase_check(PHASE_MACHINE_READY)) {
        pcie_remote_switch_start(s, errp);
    } else {
        s->machine_done.notify = pcie_remote_switch_machine_done;
        qemu_add_machine_init_done_notifier(&s->machine_done);
        s->machine_done_registered = true;
    }
}

static char *pcie_remote_switch_get_usp(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->usp_id);
}

static void pcie_remote_switch_set_usp(Object *obj, const char *val,
                                       Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->usp_id);
    s->usp_id = g_strdup(val);
}

static char *pcie_remote_switch_get_switch(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->switch_id);
}

static void pcie_remote_switch_set_switch(Object *obj, const char *val,
                                          Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->switch_id);
    s->switch_id = g_strdup(val);
}

static void pcie_remote_switch_get_station(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    uint32_t val = PCIE_REMOTE_SWITCH(obj)->station;

    visit_type_uint32(v, name, &val, errp);
}

static void pcie_remote_switch_set_station(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);
    uint32_t val;

    if (visit_type_uint32(v, name, &val, errp)) {
        s->station = val;
    }
}

static void pcie_remote_switch_get_port(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    uint32_t val = PCIE_REMOTE_SWITCH(obj)->port;

    visit_type_uint32(v, name, &val, errp);
}

static void pcie_remote_switch_set_port(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);
    uint32_t val;

    if (visit_type_uint32(v, name, &val, errp)) {
        s->port = val;
    }
}

static char *pcie_remote_switch_get_transport(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->transport_type);
}

static void pcie_remote_switch_set_transport(Object *obj, const char *val,
                                             Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->transport_type);
    s->transport_type = g_strdup(val);
}

static char *pcie_remote_switch_get_path(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->path);
}

static void pcie_remote_switch_set_path(Object *obj, const char *val,
                                        Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->path);
    s->path = g_strdup(val);
}

static bool pcie_remote_switch_get_server(Object *obj, Error **errp)
{
    return PCIE_REMOTE_SWITCH(obj)->server;
}

static void pcie_remote_switch_set_server(Object *obj, bool val, Error **errp)
{
    PCIE_REMOTE_SWITCH(obj)->server = val;
}

static void pcie_remote_switch_get_timeout(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    uint32_t val = PCIE_REMOTE_SWITCH(obj)->timeout_ms;

    visit_type_uint32(v, name, &val, errp);
}

static void pcie_remote_switch_set_timeout(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);
    uint32_t val;

    if (visit_type_uint32(v, name, &val, errp)) {
        s->timeout_ms = val;
    }
}

static char *pcie_remote_switch_get_log_file(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->log_file);
}

static void pcie_remote_switch_set_log_file(Object *obj, const char *val,
                                            Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->log_file);
    s->log_file = g_strdup(val);
}

static char *pcie_remote_switch_get_log_format(Object *obj, Error **errp)
{
    return g_strdup(PCIE_REMOTE_SWITCH(obj)->log_format);
}

static void pcie_remote_switch_set_log_format(Object *obj, const char *val,
                                              Error **errp)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    g_free(s->log_format);
    s->log_format = g_strdup(val);
}

static void pcie_remote_switch_init(Object *obj)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    s->transport_type = g_strdup("unix");
    s->server = true;
    s->timeout_ms = PCIE_REMOTE_DEFAULT_TIMEOUT_MS;
}

static void pcie_remote_switch_finalize(Object *obj)
{
    PcieRemoteSwitch *s = PCIE_REMOTE_SWITCH(obj);

    if (s->machine_done_registered) {
        notifier_remove(&s->machine_done);
        s->machine_done_registered = false;
    }
    if (s->dev_listener_registered) {
        device_listener_unregister(&s->dev_listener);
        s->dev_listener_registered = false;
    }
    pcie_remote_transport_destroy(s->transport);
    s->transport = NULL;
    pcie_remote_log_destroy(s->logger);
    s->logger = NULL;
    g_free(s->usp_id);
    g_free(s->switch_id);
    g_free(s->transport_type);
    g_free(s->path);
    g_free(s->log_file);
    g_free(s->log_format);
}

static void pcie_remote_switch_class_init(ObjectClass *klass, void *data)
{
    UserCreatableClass *ucc = USER_CREATABLE_CLASS(klass);

    ucc->complete = pcie_remote_switch_complete;

    object_class_property_add_str(klass, "usp",
                                  pcie_remote_switch_get_usp,
                                  pcie_remote_switch_set_usp);
    object_class_property_add_str(klass, "switch",
                                  pcie_remote_switch_get_switch,
                                  pcie_remote_switch_set_switch);
    object_class_property_add(klass, "station", "uint32",
                              pcie_remote_switch_get_station,
                              pcie_remote_switch_set_station,
                              NULL, NULL);
    object_class_property_add(klass, "port", "uint32",
                              pcie_remote_switch_get_port,
                              pcie_remote_switch_set_port,
                              NULL, NULL);
    object_class_property_add_str(klass, "transport",
                                  pcie_remote_switch_get_transport,
                                  pcie_remote_switch_set_transport);
    object_class_property_add_str(klass, "path",
                                  pcie_remote_switch_get_path,
                                  pcie_remote_switch_set_path);
    object_class_property_add_bool(klass, "server",
                                   pcie_remote_switch_get_server,
                                   pcie_remote_switch_set_server);
    object_class_property_add(klass, "timeout-ms", "uint32",
                              pcie_remote_switch_get_timeout,
                              pcie_remote_switch_set_timeout,
                              NULL, NULL);
    object_class_property_add_str(klass, "log-file",
                                  pcie_remote_switch_get_log_file,
                                  pcie_remote_switch_set_log_file);
    object_class_property_add_str(klass, "log-format",
                                  pcie_remote_switch_get_log_format,
                                  pcie_remote_switch_set_log_format);
}

static const TypeInfo pcie_remote_switch_info = {
    .name = TYPE_PCIE_REMOTE_SWITCH,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(PcieRemoteSwitch),
    .instance_init = pcie_remote_switch_init,
    .instance_finalize = pcie_remote_switch_finalize,
    .class_init = pcie_remote_switch_class_init,
    .interfaces = (InterfaceInfo[]) {
        { TYPE_USER_CREATABLE },
        { }
    },
};

static void pcie_remote_switch_register_types(void)
{
    type_register_static(&pcie_remote_switch_info);
}

type_init(pcie_remote_switch_register_types)
