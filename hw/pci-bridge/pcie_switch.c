/*
 * PCIe Switch Hardware Module (Top-Level Switch, Internal Bus, Config Parser,
 * and LUT-Driven Configuration Space Router)
 *
 * Instantiates a multi-domain PCIe Switch composed of:
 *   - 1 internal Switch Management Bus (pcie-switch-bus + 1 MiB MMIO aperture)
 *   - 1 Lookup Table (pcie-switch-lut) attached to pcie-switch-bus
 *   - n Stations (1 <= n <= 20, 4 Ports per Station) on pcie-switch-bus
 *
 * Example (Switch QEMU):
 *   -device pcie-switch,id=sw0,config=/path/to/switch.json,mmio-base=0xfe000000
 *   -device edu,id=ep0,bus=sw0.s0.p1,addr=0x0
 *   -object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,\
 *           transport=unix,path=/tmp/usp0.sock,server=on
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qmp/qbool.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qjson.h"
#include "qapi/qmp/qlist.h"
#include "qapi/qmp/qnum.h"
#include "qapi/qmp/qstring.h"
#include "qemu/module.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pcie.h"
#include "hw/qdev-properties.h"
#include "hw/pci-bridge/pcie_remote_proto.h"
#include "hw/pci-bridge/pcie_switch.h"

/*
 * Switch Internal Management Bus & Abstract Bus Device
 */

static const TypeInfo pcie_switch_bus_info = {
    .name = TYPE_PCIE_SWITCH_BUS,
    .parent = TYPE_BUS,
    .instance_size = sizeof(PcieSwitchBus),
};

static void pcie_switch_device_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->bus_type = TYPE_PCIE_SWITCH_BUS;
    dc->user_creatable = false;
}

static const TypeInfo pcie_switch_device_info = {
    .name = TYPE_PCIE_SWITCH_DEVICE,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(PcieSwitchDevice),
    .abstract = true,
    .class_init = pcie_switch_device_class_init,
};

/*
 * JSON Configuration File Parsing & Validation
 */

static bool json_get_int_field(const QDict *dict, const char *key,
                               bool required, int64_t def_val,
                               int64_t *out, Error **errp)
{
    QObject *obj = qdict_get(dict, key);
    QNum *num;

    if (!obj) {
        if (required) {
            error_setg(errp, "pcie-switch config: missing integer field '%s'",
                       key);
            return false;
        }
        *out = def_val;
        return true;
    }

    num = qobject_to(QNum, obj);
    if (!num || !qnum_get_try_int(num, out)) {
        error_setg(errp, "pcie-switch config: field '%s' must be an integer",
                   key);
        return false;
    }
    return true;
}

static bool json_get_bool_field(const QDict *dict, const char *key,
                                bool def_val, bool *out, Error **errp)
{
    QObject *obj = qdict_get(dict, key);
    QBool *qb;

    if (!obj) {
        *out = def_val;
        return true;
    }

    qb = qobject_to(QBool, obj);
    if (!qb) {
        error_setg(errp, "pcie-switch config: field '%s' must be a boolean",
                   key);
        return false;
    }
    *out = qbool_get_bool(qb);
    return true;
}

static bool pcie_switch_parse_config(PcieSwitchState *s,
                                     PcieSwitchLutEntry *init_entries,
                                     Error **errp)
{
    g_autofree char *contents = NULL;
    GError *gerr = NULL;
    QObject *root = NULL;
    QDict *root_dict;
    QObject *ports_obj;
    int64_t num_st = 0;
    int64_t ports_per_st = PCIE_SWITCH_PORTS_PER_STATION;
    bool seen_port[PCIE_SWITCH_MAX_PORTS] = { false };
    bool usp_domain_used[256] = { false };
    uint32_t dsp_dev_mask[256] = { 0 };
    bool ok = false;

    if (!g_file_get_contents(s->config_path, &contents, NULL, &gerr)) {
        error_setg(errp, "pcie-switch: failed to read config '%s': %s",
                   s->config_path, gerr->message);
        g_error_free(gerr);
        return false;
    }

    root = qobject_from_json(contents, errp);
    if (!root) {
        goto out;
    }

    root_dict = qobject_to(QDict, root);
    if (!root_dict) {
        error_setg(errp,
                   "pcie-switch config: top-level JSON must be an object");
        goto out;
    }

    if (!json_get_int_field(root_dict, "num_stations", true, 0,
                            &num_st, errp)) {
        goto out;
    }
    if (num_st < 1 || num_st > PCIE_SWITCH_MAX_STATIONS) {
        error_setg(errp,
                   "pcie-switch config: num_stations (%" PRId64 ") out of "
                   "range [1..%u]", num_st, PCIE_SWITCH_MAX_STATIONS);
        goto out;
    }

    if (!json_get_int_field(root_dict, "ports_per_station", false,
                            PCIE_SWITCH_PORTS_PER_STATION,
                            &ports_per_st, errp)) {
        goto out;
    }
    if (ports_per_st != PCIE_SWITCH_PORTS_PER_STATION) {
        error_setg(errp,
                   "pcie-switch config: ports_per_station must be %u "
                   "(got %" PRId64 ")",
                   PCIE_SWITCH_PORTS_PER_STATION, ports_per_st);
        goto out;
    }

    s->num_stations = (uint32_t)num_st;

    ports_obj = qdict_get(root_dict, "ports");
    if (ports_obj) {
        QList *ports_list = qobject_to(QList, ports_obj);
        const QListEntry *le;

        if (!ports_list) {
            error_setg(errp,
                       "pcie-switch config: 'ports' must be a JSON array");
            goto out;
        }

        QLIST_FOREACH_ENTRY(ports_list, le) {
            QDict *pdict = qobject_to(QDict, qlist_entry_obj(le));
            int64_t st = 0;
            int64_t pt = 0;
            int64_t dom = 0;
            int64_t dev = 0;
            bool enable = true;
            const char *type_str;
            PcieSwitchPortType ptype;
            uint32_t idx;
            QObject *type_obj;
            QString *type_qstr;

            if (!pdict) {
                error_setg(errp,
                           "pcie-switch config: each port entry must be an "
                           "object");
                goto out;
            }

            if (!json_get_int_field(pdict, "station", true, 0, &st, errp) ||
                !json_get_int_field(pdict, "port", true, 0, &pt, errp) ||
                !json_get_bool_field(pdict, "enable", true, &enable, errp) ||
                !json_get_int_field(pdict, "domain", false, 0, &dom, errp) ||
                !json_get_int_field(pdict, "dev_num", false, 0, &dev, errp)) {
                goto out;
            }

            if (st < 0 || st >= num_st) {
                error_setg(errp,
                           "pcie-switch config: port station %" PRId64
                           " out of range [0..%" PRId64 "]", st, num_st - 1);
                goto out;
            }
            if (pt < 0 || pt >= PCIE_SWITCH_PORTS_PER_STATION) {
                error_setg(errp,
                           "pcie-switch config: port index %" PRId64
                           " out of range [0..%u]",
                           pt, PCIE_SWITCH_PORTS_PER_STATION - 1);
                goto out;
            }
            if (dom < 0 || dom > 255) {
                error_setg(errp,
                           "pcie-switch config: domain %" PRId64
                           " out of range [0..255]", dom);
                goto out;
            }
            if (dev < 0 || dev > 31) {
                error_setg(errp,
                           "pcie-switch config: dev_num %" PRId64
                           " out of range [0..31]", dev);
                goto out;
            }

            type_obj = qdict_get(pdict, "type");
            if (!type_obj) {
                ptype = PCIE_SWITCH_PORT_DSP;
            } else {
                type_qstr = qobject_to(QString, type_obj);
                if (!type_qstr) {
                    error_setg(errp,
                               "pcie-switch config: 'type' must be a string "
                               "('usp' or 'dsp')");
                    goto out;
                }
                type_str = qstring_get_str(type_qstr);
                if (g_ascii_strcasecmp(type_str, "usp") == 0) {
                    ptype = PCIE_SWITCH_PORT_USP;
                } else if (g_ascii_strcasecmp(type_str, "dsp") == 0) {
                    ptype = PCIE_SWITCH_PORT_DSP;
                } else {
                    error_setg(errp,
                               "pcie-switch config: unknown port type '%s' "
                               "(expected 'usp' or 'dsp')", type_str);
                    goto out;
                }
            }

            idx = pcie_switch_port_index((uint32_t)st, (uint32_t)pt);
            if (seen_port[idx]) {
                error_setg(errp,
                           "pcie-switch config: duplicate entry for "
                           "station %" PRId64 " port %" PRId64, st, pt);
                goto out;
            }
            seen_port[idx] = true;

            if (enable) {
                if (ptype == PCIE_SWITCH_PORT_USP) {
                    if (usp_domain_used[dom]) {
                        error_setg(errp,
                                   "pcie-switch config: multiple enabled USPs "
                                   "in domain %" PRId64, dom);
                        goto out;
                    }
                    usp_domain_used[dom] = true;
                } else {
                    if (dsp_dev_mask[dom] & (1U << dev)) {
                        error_setg(errp,
                                   "pcie-switch config: duplicate enabled DSP "
                                   "dev_num %" PRId64 " in domain %" PRId64,
                                   dev, dom);
                        goto out;
                    }
                    dsp_dev_mask[dom] |= (1U << dev);
                }
            }

            init_entries[idx].enable = enable;
            init_entries[idx].type = ptype;
            init_entries[idx].domain = (uint8_t)dom;
            init_entries[idx].dev_num = (uint8_t)dev;
        }
    }

    ok = true;
out:
    qobject_unref(root);
    return ok;
}

/*
 * Port Accessors & Validation
 */

PcieSwitchPortState *pcie_switch_get_port(PcieSwitchState *sw,
                                          uint32_t station, uint32_t port)
{
    if (!sw || station >= sw->num_stations ||
        port >= PCIE_SWITCH_PORTS_PER_STATION || !sw->stations[station]) {
        return NULL;
    }
    return sw->stations[station]->ports[port];
}

bool pcie_switch_validate_port(const PcieSwitchState *sw,
                               uint32_t station, uint32_t port,
                               Error **errp)
{
    if (!sw) {
        error_setg(errp, "pcie-switch: NULL switch instance");
        return false;
    }
    if (station >= sw->num_stations) {
        error_setg(errp,
                   "pcie-switch: station %u out of range (num_stations=%u)",
                   station, sw->num_stations);
        return false;
    }
    if (port >= PCIE_SWITCH_PORTS_PER_STATION) {
        error_setg(errp,
                   "pcie-switch: port %u out of range (ports_per_station=%u)",
                   port, PCIE_SWITCH_PORTS_PER_STATION);
        return false;
    }
    return true;
}

/*
 * LUT-Driven CFG Routing
 *
 * Routing semantics:
 *  1. Ingress port must be enabled and configured as USP in the Lookup Table;
 *     CFG traffic only flows downstream from a USP into its own domain.
 *  2. Type 0 targets the ingress USP itself: hits if PCI_SLOT(devfn) matches
 *     lut[usp].dev_num (and fn == 0).
 *  3. Type 1 checks USP's LUT [secondary_bus, subordinate_bus]:
 *     - If bus == lut[usp].secondary_bus: scans LUT for an enabled DSP in the
 *       same domain with dev_num == PCI_SLOT(devfn). Miss returns UR.
 *     - If bus > lut[usp].secondary_bus: scans LUT for an enabled DSP in the
 *       same domain whose LUT [secondary_bus, subordinate_bus] contains bus,
 *       then routes downstream behind that DSP. Miss returns UR.
 */

typedef struct PcieSwitchCfgTarget {
    PCIDevice *dev;
    PCIBus *remote_bus;
} PcieSwitchCfgTarget;

static uint8_t pcie_switch_route_cfg(PcieSwitchState *sw,
                                     uint32_t in_station, uint32_t in_port,
                                     uint8_t cfg_type, uint8_t bus,
                                     uint8_t devfn,
                                     PcieSwitchCfgTarget *out)
{
    const PcieSwitchLutEntry *usp_entry;
    PcieSwitchPortState *usp_port;
    PCIDevice *usp_dev;
    uint8_t domain;
    bool domain_dsp_crs;
    uint32_t total_ports;
    uint32_t i;

    memset(out, 0, sizeof(*out));

    if (!sw || !sw->lut || in_station >= sw->num_stations ||
        in_port >= PCIE_SWITCH_PORTS_PER_STATION) {
        return PCIE_REMOTE_CPL_UR;
    }

    usp_entry = pcie_switch_lut_get_entry(sw->lut, in_station, in_port);
    if (!usp_entry || !usp_entry->enable ||
        usp_entry->type != PCIE_SWITCH_PORT_USP) {
        return PCIE_REMOTE_CPL_UR;
    }

    usp_port = pcie_switch_get_port(sw, in_station, in_port);
    if (!usp_port) {
        return PCIE_REMOTE_CPL_UR;
    }

    /* Port-level CRS gate on ingress USP blocks all CFG arriving on it */
    if (usp_port->crs_enable) {
        return PCIE_REMOTE_CPL_CRS;
    }

    usp_dev = PCI_DEVICE(usp_port);
    domain = usp_entry->domain;

    if (cfg_type == PCIE_REMOTE_CFG_TYPE0) {
        if (PCI_SLOT(devfn) != usp_entry->dev_num || PCI_FUNC(devfn) != 0) {
            return PCIE_REMOTE_CPL_UR;
        }
        out->dev = usp_dev;
        return PCIE_REMOTE_CPL_SC;
    }

    if (cfg_type != PCIE_REMOTE_CFG_TYPE1) {
        return PCIE_REMOTE_CPL_UR;
    }

    /* Block downstream CFG while USP Secondary Bus Reset is active */
    if (pci_get_word(usp_dev->config + PCI_BRIDGE_CONTROL) &
        PCI_BRIDGE_CTL_BUS_RESET) {
        return PCIE_REMOTE_CPL_UR;
    }

    if (usp_entry->secondary_bus == 0 ||
        usp_entry->secondary_bus > usp_entry->subordinate_bus ||
        bus < usp_entry->secondary_bus ||
        bus > usp_entry->subordinate_bus) {
        return PCIE_REMOTE_CPL_UR;
    }

    domain_dsp_crs = pcie_switch_lut_domain_crs_enabled(sw->lut, domain);
    total_ports = sw->lut->total_ports;

    /* Switch internal virtual bus: match enabled same-domain DSP by dev_num */
    if (bus == usp_entry->secondary_bus) {
        if (PCI_FUNC(devfn) != 0) {
            return PCIE_REMOTE_CPL_UR;
        }
        for (i = 0; i < total_ports; i++) {
            const PcieSwitchLutEntry *e = &sw->lut->entries[i];

            if (e->enable &&
                e->domain == domain &&
                e->type == PCIE_SWITCH_PORT_DSP &&
                e->dev_num == PCI_SLOT(devfn)) {
                PcieSwitchPortState *dsp = pcie_switch_get_port(
                    sw,
                    i / PCIE_SWITCH_PORTS_PER_STATION,
                    i % PCIE_SWITCH_PORTS_PER_STATION);
                if (!dsp) {
                    return PCIE_REMOTE_CPL_UR;
                }
                if (domain_dsp_crs || dsp->crs_enable) {
                    return PCIE_REMOTE_CPL_CRS;
                }
                out->dev = PCI_DEVICE(dsp);
                return PCIE_REMOTE_CPL_SC;
            }
        }
        return PCIE_REMOTE_CPL_UR;
    }

    /* Bus > USP secondary_bus: find matching same-domain DSP window */
    for (i = 0; i < total_ports; i++) {
        const PcieSwitchLutEntry *e = &sw->lut->entries[i];

        if (!e->enable || e->domain != domain ||
            e->type != PCIE_SWITCH_PORT_DSP) {
            continue;
        }
        if (e->secondary_bus == 0 || e->secondary_bus > e->subordinate_bus ||
            bus < e->secondary_bus || bus > e->subordinate_bus) {
            continue;
        }

        PcieSwitchPortState *dsp = pcie_switch_get_port(
            sw,
            i / PCIE_SWITCH_PORTS_PER_STATION,
            i % PCIE_SWITCH_PORTS_PER_STATION);
        PCIDevice *dsp_dev;
        PCIBus *dsp_sec_bus;
        PCIBus *remote_bus;

        if (!dsp) {
            return PCIE_REMOTE_CPL_UR;
        }
        dsp_dev = PCI_DEVICE(dsp);

        if (pci_get_word(dsp_dev->config + PCI_BRIDGE_CONTROL) &
            PCI_BRIDGE_CTL_BUS_RESET) {
            return PCIE_REMOTE_CPL_UR;
        }

        if (domain_dsp_crs || dsp->crs_enable) {
            return PCIE_REMOTE_CPL_CRS;
        }

        dsp_sec_bus = pci_bridge_get_sec_bus(PCI_BRIDGE(dsp_dev));
        remote_bus = pci_find_remote_cfg_bus(dsp_sec_bus, bus);
        if (remote_bus) {
            out->remote_bus = remote_bus;
            return PCIE_REMOTE_CPL_SC;
        }

        if (bus == e->secondary_bus) {
            if (PCI_SLOT(devfn) != 0 && !pcie_cap_is_arifwd_enabled(dsp_dev)) {
                return PCIE_REMOTE_CPL_UR;
            }
            out->dev = dsp_sec_bus->devices[devfn];
            return out->dev ? PCIE_REMOTE_CPL_SC : PCIE_REMOTE_CPL_UR;
        }

        out->dev = pci_find_device(dsp_sec_bus, bus, devfn);
        return out->dev ? PCIE_REMOTE_CPL_SC : PCIE_REMOTE_CPL_UR;
    }

    return PCIE_REMOTE_CPL_UR;
}

uint8_t pcie_switch_cfg_read(PcieSwitchState *sw,
                             uint32_t in_station, uint32_t in_port,
                             uint8_t cfg_type, uint8_t bus, uint8_t devfn,
                             uint16_t offset, uint16_t req_limit,
                             uint8_t size, uint32_t *val_out)
{
    PcieSwitchCfgTarget target;
    uint32_t eff_limit;
    uint8_t status;

    *val_out = ~0U;

    status = pcie_switch_route_cfg(sw, in_station, in_port, cfg_type, bus,
                                   devfn, &target);
    if (status != PCIE_REMOTE_CPL_SC) {
        return status;
    }

    if (target.remote_bus) {
        *val_out = target.remote_bus->remote_cfg_ops->cfg_read(
            target.remote_bus->remote_cfg_opaque, bus, devfn,
            offset, req_limit, size);
        return PCIE_REMOTE_CPL_SC;
    }

    eff_limit = MIN((uint32_t)req_limit, pci_config_size(target.dev));
    if (offset >= eff_limit) {
        *val_out = ~0U;
        return PCIE_REMOTE_CPL_SC;
    }

    *val_out = pci_host_config_read_common(target.dev, offset, eff_limit, size);
    return PCIE_REMOTE_CPL_SC;
}

uint8_t pcie_switch_cfg_write(PcieSwitchState *sw,
                              uint32_t in_station, uint32_t in_port,
                              uint8_t cfg_type, uint8_t bus, uint8_t devfn,
                              uint16_t offset, uint16_t req_limit,
                              uint32_t val, uint8_t size)
{
    PcieSwitchCfgTarget target;
    uint32_t eff_limit;
    uint8_t status;

    status = pcie_switch_route_cfg(sw, in_station, in_port, cfg_type, bus,
                                   devfn, &target);
    if (status != PCIE_REMOTE_CPL_SC) {
        return status;
    }

    if (target.remote_bus) {
        target.remote_bus->remote_cfg_ops->cfg_write(
            target.remote_bus->remote_cfg_opaque, bus, devfn,
            offset, req_limit, val, size);
        return PCIE_REMOTE_CPL_SC;
    }

    eff_limit = MIN((uint32_t)req_limit, pci_config_size(target.dev));
    if (offset >= eff_limit) {
        return PCIE_REMOTE_CPL_SC;
    }

    pci_host_config_write_common(target.dev, offset, eff_limit, val, size);
    return PCIE_REMOTE_CPL_SC;
}

/*
 * True Non-Sticky Hot Reset (PCIe In-Band / Secondary Bus Reset)
 *
 * Resets all non-sticky PCI/PCIe configuration registers and device functional
 * state while preserving true PCIe Sticky registers (AER RWS/RW1CS/ROS and
 * PCIe LNKCTL2/LNKSTA2). Switch Lookup Table entries are intentionally NOT
 * reset during Hot Reset (managed via LUT CLR_PORT / CLR_DOMAIN / CLR_ALL).
 */

typedef struct PcieStickyState {
    bool has_exp;
    uint16_t exp_cap;
    uint16_t lnkctl2;
    uint16_t lnksta2;

    bool has_aer;
    uint16_t aer_cap;
    uint32_t uncor_status;
    uint32_t uncor_mask;
    uint32_t uncor_sever;
    uint32_t cor_status;
    uint32_t cor_mask;
    uint32_t err_cap;
    uint32_t header_log[4];
} PcieStickyState;

static void pcie_sticky_save(PCIDevice *dev, PcieStickyState *st)
{
    memset(st, 0, sizeof(*st));

    if (!pci_is_express(dev)) {
        return;
    }

    if (dev->exp.exp_cap) {
        uint8_t *exp = dev->config + dev->exp.exp_cap;

        st->has_exp = true;
        st->exp_cap = dev->exp.exp_cap;
        st->lnkctl2 = pci_get_word(exp + PCI_EXP_LNKCTL2);
        st->lnksta2 = pci_get_word(exp + PCI_EXP_LNKSTA2);
    }

    if (dev->exp.aer_cap) {
        uint8_t *aer = dev->config + dev->exp.aer_cap;
        int i;

        st->has_aer = true;
        st->aer_cap = dev->exp.aer_cap;
        st->uncor_status = pci_get_long(aer + PCI_ERR_UNCOR_STATUS);
        st->uncor_mask = pci_get_long(aer + PCI_ERR_UNCOR_MASK);
        st->uncor_sever = pci_get_long(aer + PCI_ERR_UNCOR_SEVER);
        st->cor_status = pci_get_long(aer + PCI_ERR_COR_STATUS);
        st->cor_mask = pci_get_long(aer + PCI_ERR_COR_MASK);
        st->err_cap = pci_get_long(aer + PCI_ERR_CAP);
        for (i = 0; i < 4; i++) {
            st->header_log[i] = pci_get_long(aer + PCI_ERR_HEADER_LOG + i * 4);
        }
    }
}

static void pcie_sticky_restore(PCIDevice *dev, const PcieStickyState *st)
{
    if (st->has_exp) {
        uint8_t *exp = dev->config + st->exp_cap;

        pci_set_word(exp + PCI_EXP_LNKCTL2, st->lnkctl2);
        pci_set_word(exp + PCI_EXP_LNKSTA2, st->lnksta2);
    }

    if (st->has_aer) {
        uint8_t *aer = dev->config + st->aer_cap;
        int i;

        pci_set_long(aer + PCI_ERR_UNCOR_STATUS, st->uncor_status);
        pci_set_long(aer + PCI_ERR_UNCOR_MASK, st->uncor_mask);
        pci_set_long(aer + PCI_ERR_UNCOR_SEVER, st->uncor_sever);
        pci_set_long(aer + PCI_ERR_COR_STATUS, st->cor_status);
        pci_set_long(aer + PCI_ERR_COR_MASK, st->cor_mask);
        pci_set_long(aer + PCI_ERR_CAP, st->err_cap);
        for (i = 0; i < 4; i++) {
            pci_set_long(aer + PCI_ERR_HEADER_LOG + i * 4, st->header_log[i]);
        }
    }
}

static void pcie_non_sticky_clear_caps(PCIDevice *dev)
{
    if (IS_PCI_BRIDGE(dev)) {
        pci_set_word(dev->config + PCI_IO_BASE_UPPER16, 0);
        pci_set_word(dev->config + PCI_IO_LIMIT_UPPER16, 0);
        pci_word_test_and_clear_mask(
            dev->config + PCI_SEC_STATUS,
            pci_get_word(dev->w1cmask + PCI_SEC_STATUS));
    }

    if (pci_is_express(dev) && dev->exp.exp_cap) {
        uint16_t pos = dev->exp.exp_cap;

        pci_word_test_and_clear_mask(
            dev->config + pos + PCI_EXP_DEVCTL,
            pci_get_word(dev->wmask + pos + PCI_EXP_DEVCTL));
        pci_word_test_and_clear_mask(
            dev->config + pos + PCI_EXP_DEVSTA,
            PCI_EXP_DEVSTA_CED | PCI_EXP_DEVSTA_NFED |
            PCI_EXP_DEVSTA_FED | PCI_EXP_DEVSTA_URD);
        pci_word_test_and_clear_mask(
            dev->config + pos + PCI_EXP_LNKCTL,
            pci_get_word(dev->wmask + pos + PCI_EXP_LNKCTL));
        pci_word_test_and_clear_mask(
            dev->config + pos + PCI_EXP_LNKSTA,
            PCI_EXP_LNKSTA_LBMS | PCI_EXP_LNKSTA_LABS);
        pci_word_test_and_clear_mask(
            dev->config + pos + PCI_EXP_DEVCTL2,
            pci_get_word(dev->wmask + pos + PCI_EXP_DEVCTL2));
    }
}

void pcie_switch_hot_reset_device(PCIDevice *dev)
{
    PcieStickyState sticky;
    PcieSwitchPortState *port;

    if (!dev) {
        return;
    }

    pcie_sticky_save(dev, &sticky);

    port = (PcieSwitchPortState *)object_dynamic_cast(OBJECT(dev),
                                                      TYPE_PCIE_SWITCH_PORT);
    if (port) {
        port->in_hot_reset = true;
    }

    pci_device_reset(dev);

    if (port) {
        port->in_hot_reset = false;
    }

    pcie_non_sticky_clear_caps(dev);
    pcie_sticky_restore(dev, &sticky);

    if (IS_PCI_BRIDGE(dev)) {
        pcie_switch_hot_reset_bus(pci_bridge_get_sec_bus(PCI_BRIDGE(dev)));
    }
}

void pcie_switch_hot_reset_bus(PCIBus *bus)
{
    int i;

    if (!bus) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(bus->devices); i++) {
        if (bus->devices[i]) {
            pcie_switch_hot_reset_device(bus->devices[i]);
        }
    }
}

void pcie_switch_hot_reset_domain(PcieSwitchState *sw, uint8_t domain,
                                  bool include_usp)
{
    uint32_t i;

    if (!sw || !sw->lut) {
        return;
    }

    for (i = 0; i < sw->lut->total_ports; i++) {
        const PcieSwitchLutEntry *e = &sw->lut->entries[i];
        PcieSwitchPortState *port;

        if (!e->enable || e->domain != domain) {
            continue;
        }
        if (e->type == PCIE_SWITCH_PORT_USP && !include_usp) {
            continue;
        }

        port = pcie_switch_get_port(sw,
                                    i / PCIE_SWITCH_PORTS_PER_STATION,
                                    i % PCIE_SWITCH_PORTS_PER_STATION);
        if (port) {
            pcie_switch_hot_reset_device(PCI_DEVICE(port));
        }
    }
}

void pcie_switch_hot_reset_ingress(PcieSwitchState *sw,
                                   uint32_t in_station, uint32_t in_port)
{
    const PcieSwitchLutEntry *entry;

    if (!sw || !sw->lut) {
        return;
    }

    entry = pcie_switch_lut_get_entry(sw->lut, in_station, in_port);
    if (!entry || !entry->enable || entry->type != PCIE_SWITCH_PORT_USP) {
        return;
    }

    /* Root Port SBR resets ingress USP + same-domain DSPs + downstream EPs */
    pcie_switch_hot_reset_domain(sw, entry->domain, true);
}

/*
 * Top-Level pcie-switch SysBus Device
 */

static void pcie_switch_realize(DeviceState *dev, Error **errp)
{
    PcieSwitchState *s = PCIE_SWITCH(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    PcieSwitchLutEntry init_entries[PCIE_SWITCH_MAX_PORTS];
    const char *sw_id = dev->id ? dev->id : "sw";
    g_autofree char *bus_name = NULL;
    DeviceState *lut_dev;
    uint32_t st;
    uint32_t pt;

    memset(init_entries, 0, sizeof(init_entries));

    if (s->config_path && s->config_path[0]) {
        if (!pcie_switch_parse_config(s, init_entries, errp)) {
            return;
        }
    } else if (s->num_stations < 1 ||
               s->num_stations > PCIE_SWITCH_MAX_STATIONS) {
        error_setg(errp,
                   "pcie-switch: num-stations (%u) out of range [1..%u]",
                   s->num_stations, PCIE_SWITCH_MAX_STATIONS);
        return;
    }

    memory_region_init(&s->csr_mr, OBJECT(s), "pcie-switch-csr",
                       PCIE_SWITCH_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->csr_mr);

    /* Create internal Switch Management Bus for LUT and Stations */
    bus_name = g_strdup_printf("%s.bus", sw_id);
    qbus_init(&s->switch_bus, sizeof(s->switch_bus), TYPE_PCIE_SWITCH_BUS,
              dev, bus_name);
    s->switch_bus.sw = s;

    /* Realize Lookup Table first so Stations' Ports see initial USP/DSP type */
    lut_dev = qdev_new(TYPE_PCIE_SWITCH_LUT);
    s->lut = PCIE_SWITCH_LUT(lut_dev);
    if (!qdev_realize_and_unref(lut_dev, BUS(&s->switch_bus), errp)) {
        s->lut = NULL;
        return;
    }

    for (st = 0; st < s->num_stations; st++) {
        for (pt = 0; pt < PCIE_SWITCH_PORTS_PER_STATION; pt++) {
            uint32_t idx = pcie_switch_port_index(st, pt);

            pcie_switch_lut_set_initial_entry(s->lut, st, pt,
                                              &init_entries[idx]);
        }
    }

    /* Realize n Stations (each with 4 Ports) on pcie-switch-bus */
    for (st = 0; st < s->num_stations; st++) {
        DeviceState *st_dev = qdev_new(TYPE_PCIE_SWITCH_STATION);

        qdev_prop_set_uint32(st_dev, "station-id", st);
        if (!qdev_realize_and_unref(st_dev, BUS(&s->switch_bus), errp)) {
            return;
        }
        s->stations[st] = PCIE_SWITCH_STATION(st_dev);
    }

    if (s->mmio_base != 0) {
        sysbus_mmio_map(sbd, 0, s->mmio_base);
    }
}

static Property pcie_switch_props[] = {
    DEFINE_PROP_STRING("config", PcieSwitchState, config_path),
    DEFINE_PROP_UINT32("num-stations", PcieSwitchState, num_stations, 1),
    DEFINE_PROP_UINT64("mmio-base", PcieSwitchState, mmio_base, 0),
    DEFINE_PROP_UINT16("vendor-id", PcieSwitchState, vendor_id,
                       PCIE_SWITCH_DEFAULT_VENDOR_ID),
    DEFINE_PROP_UINT16("usp-device-id", PcieSwitchState, usp_device_id,
                       PCIE_SWITCH_DEFAULT_USP_DID),
    DEFINE_PROP_UINT16("dsp-device-id", PcieSwitchState, dsp_device_id,
                       PCIE_SWITCH_DEFAULT_DSP_DID),
    DEFINE_PROP_END_OF_LIST(),
};

static void pcie_switch_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pcie_switch_realize;
    dc->user_creatable = true;
    dc->desc = "Configurable Multi-Domain PCIe Switch (Stations + LUT + Bus)";
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, pcie_switch_props);
}

static const TypeInfo pcie_switch_info = {
    .name = TYPE_PCIE_SWITCH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PcieSwitchState),
    .class_init = pcie_switch_class_init,
};

static void pcie_switch_register_types(void)
{
    type_register_static(&pcie_switch_bus_info);
    type_register_static(&pcie_switch_device_info);
    type_register_static(&pcie_switch_info);
}

type_init(pcie_switch_register_types)
