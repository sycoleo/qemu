/*
 * PCIe Switch Station, Port, and Isolated Container PCI Host Modules
 *
 * Each pcie-switch-station attaches to the internal pcie-switch-bus and owns:
 *   - 1 isolated container PCIHostState (pcie-switch-pci-host) whose PCIBus
 *     is NOT mapped into the Switch CPU's ECAM space (preventing dual
 *     enumeration and scaling cleanly up to 20 stations x 4 ports = 80 ports)
 *   - 4 pcie-switch-port devices (Type 1 PCIe bridge ports, each exposing a
 *     downstream PCIBus named "<switch_id>.s<station>.p<port>")
 *   - 1 MMIO window (16 KiB = 4 x 4 KiB) on pcie-switch-bus so the Switch CPU
 *     can directly read and write each port's PCIe configuration space
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/range.h"
#include "qemu/units.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pci_ids.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/qdev-properties.h"
#include "hw/pci-bridge/pcie_switch.h"

#define PCIE_SWITCH_PORT_MSI_OFFSET     0x50
#define PCIE_SWITCH_PORT_SSVID_OFFSET   0x60
#define PCIE_SWITCH_PORT_EXP_OFFSET     0x70
#define PCIE_SWITCH_PORT_AER_OFFSET     0x100

/*
 * Isolated Container PCI Host Bridge (one per Station)
 */

static int pcie_switch_pci_host_map_irq(PCIDevice *pci_dev, int irq_num)
{
    return irq_num & 3;
}

static void pcie_switch_pci_host_set_irq(void *opaque, int irq_num, int level)
{
    /* Phase 1: Switch internal INTx is not forwarded upstream yet */
}

static void pcie_switch_pci_host_realize(DeviceState *dev, Error **errp)
{
    PcieSwitchPciHostState *s = PCIE_SWITCH_PCI_HOST(dev);
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    const char *bus_name = s->bus_name_buf ? s->bus_name_buf : "sw-st-pci";

    memory_region_init(&s->pci_mem, OBJECT(s), "pcie-switch-st-mem",
                       UINT64_MAX);
    memory_region_init(&s->pci_io, OBJECT(s), "pcie-switch-st-io", 64 * KiB);

    phb->bus = pci_root_bus_new(dev, bus_name, &s->pci_mem, &s->pci_io,
                                0, TYPE_PCIE_BUS);
    pci_bus_irqs(phb->bus, pcie_switch_pci_host_set_irq, phb, PCI_NUM_PINS);
    pci_bus_map_irqs(phb->bus, pcie_switch_pci_host_map_irq);
}

static void pcie_switch_pci_host_finalize(Object *obj)
{
    PcieSwitchPciHostState *s = PCIE_SWITCH_PCI_HOST(obj);

    g_free(s->bus_name_buf);
}

static void pcie_switch_pci_host_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pcie_switch_pci_host_realize;
    dc->user_creatable = false;
    dc->desc = "PCIe Switch Station Isolated PCI Container Host";
}

static const TypeInfo pcie_switch_pci_host_info = {
    .name = TYPE_PCIE_SWITCH_PCI_HOST,
    .parent = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(PcieSwitchPciHostState),
    .instance_finalize = pcie_switch_pci_host_finalize,
    .class_init = pcie_switch_pci_host_class_init,
};

/*
 * PCIe Switch Port Device (4 per Station)
 */

void pcie_switch_port_set_type(PcieSwitchPortState *port,
                               PcieSwitchPortType type)
{
    PCIDevice *d;
    uint8_t *exp_cap;
    uint16_t flags;
    uint8_t pcie_type;
    uint16_t did;

    if (!port) {
        return;
    }

    d = PCI_DEVICE(port);
    if (!d->exp.exp_cap) {
        return;
    }

    pcie_type = (type == PCIE_SWITCH_PORT_USP) ? PCI_EXP_TYPE_UPSTREAM
                                               : PCI_EXP_TYPE_DOWNSTREAM;
    did = (type == PCIE_SWITCH_PORT_USP) ? port->usp_device_id
                                         : port->dsp_device_id;

    exp_cap = d->config + d->exp.exp_cap;
    flags = pci_get_word(exp_cap + PCI_EXP_FLAGS);
    flags = (flags & ~PCI_EXP_FLAGS_TYPE) |
            ((uint16_t)pcie_type << ctz32(PCI_EXP_FLAGS_TYPE));
    pci_set_word(exp_cap + PCI_EXP_FLAGS, flags);

    pci_config_set_device_id(d->config, did);
}

void pcie_switch_port_sync_from_lut(PcieSwitchPortState *port,
                                    const PcieSwitchLutEntry *entry)
{
    PCIDevice *d;
    uint8_t *conf;
    uint8_t io_mask = PCI_IO_RANGE_MASK & 0xffU;
    uint16_t mem_mask = PCI_MEMORY_RANGE_MASK & 0xffffU;
    uint16_t pref_mask = PCI_PREF_RANGE_MASK & 0xffffU;

    if (!port || !entry) {
        return;
    }

    d = PCI_DEVICE(port);
    conf = d->config;

    conf[PCI_PRIMARY_BUS] = entry->primary_bus;
    conf[PCI_SECONDARY_BUS] = entry->secondary_bus;
    conf[PCI_SUBORDINATE_BUS] = entry->subordinate_bus;

    conf[PCI_IO_BASE] = (conf[PCI_IO_BASE] & ~io_mask) |
                        (entry->io_base & io_mask);
    conf[PCI_IO_LIMIT] = (conf[PCI_IO_LIMIT] & ~io_mask) |
                         (entry->io_limit & io_mask);
    pci_set_word(conf + PCI_IO_BASE_UPPER16, entry->io_base_upper16);
    pci_set_word(conf + PCI_IO_LIMIT_UPPER16, entry->io_limit_upper16);

    pci_set_word(conf + PCI_MEMORY_BASE,
                 (pci_get_word(conf + PCI_MEMORY_BASE) & ~mem_mask) |
                 (entry->mem_base & mem_mask));
    pci_set_word(conf + PCI_MEMORY_LIMIT,
                 (pci_get_word(conf + PCI_MEMORY_LIMIT) & ~mem_mask) |
                 (entry->mem_limit & mem_mask));

    pci_set_word(conf + PCI_PREF_MEMORY_BASE,
                 (pci_get_word(conf + PCI_PREF_MEMORY_BASE) & ~pref_mask) |
                 (entry->pref_base & pref_mask));
    pci_set_word(conf + PCI_PREF_MEMORY_LIMIT,
                 (pci_get_word(conf + PCI_PREF_MEMORY_LIMIT) & ~pref_mask) |
                 (entry->pref_limit & pref_mask));
    pci_set_long(conf + PCI_PREF_BASE_UPPER32, entry->pref_base_upper32);
    pci_set_long(conf + PCI_PREF_LIMIT_UPPER32, entry->pref_limit_upper32);

    pci_bridge_update_mappings(PCI_BRIDGE(d));
}

static void pcie_switch_port_write_config(PCIDevice *d, uint32_t address,
                                          uint32_t val, int len)
{
    PcieSwitchPortState *s = PCIE_SWITCH_PORT(d);
    PCIBridge *br = PCI_BRIDGE(d);
    uint16_t oldctl = pci_get_word(d->config + PCI_BRIDGE_CONTROL);
    uint16_t newctl;

    /*
     * Perform standard PCI-to-PCI bridge config write without letting
     * pci_bridge_write_config() trigger a generic bus_cold_reset(), so we
     * can run our LUT-aware non-sticky Hot Reset cleanly once on 0->1 SBR.
     */
    pci_default_write_config(d, address, val, len);

    if (ranges_overlap(address, len, PCI_COMMAND, 2) ||
        ranges_overlap(address, len, PCI_IO_BASE, 2) ||
        ranges_overlap(address, len, PCI_MEMORY_BASE, 20) ||
        ranges_overlap(address, len, PCI_BRIDGE_CONTROL, 2)) {
        pci_bridge_update_mappings(br);
    }

    pcie_cap_flr_write_config(d, address, val, len);
    pcie_aer_write_config(d, address, val, len);

    if (s->sw && s->sw->lut) {
        pcie_switch_lut_sync_from_port_range(s->sw->lut, s->station_id,
                                             s->port_id, d, address, len);
    }

    newctl = pci_get_word(d->config + PCI_BRIDGE_CONTROL);
    if (~oldctl & newctl & PCI_BRIDGE_CTL_BUS_RESET) {
        const PcieSwitchLutEntry *entry = NULL;

        if (s->sw && s->sw->lut) {
            entry = pcie_switch_lut_get_entry(s->sw->lut, s->station_id,
                                              s->port_id);
        }

        if (entry && entry->enable && entry->type == PCIE_SWITCH_PORT_USP) {
            /* USP SBR: non-sticky reset same-domain DSPs and their EPs */
            pcie_switch_hot_reset_domain(s->sw, entry->domain, false);
        } else {
            /* DSP SBR: non-sticky reset downstream EPs/bridges behind DSP */
            pcie_switch_hot_reset_bus(pci_bridge_get_sec_bus(br));
        }
    }
}

static void pcie_switch_port_reset(DeviceState *qdev)
{
    PCIDevice *d = PCI_DEVICE(qdev);
    PcieSwitchPortState *s = PCIE_SWITCH_PORT(qdev);

    pci_bridge_reset(qdev);
    pci_set_word(d->config + PCI_IO_BASE_UPPER16, 0);
    pci_set_word(d->config + PCI_IO_LIMIT_UPPER16, 0);
    pcie_cap_deverr_reset(d);
    pcie_cap_lnkctl_reset(d);
    pcie_cap_arifwd_reset(d);

    /*
     * Hot Reset preserves LUT state and Switch-firmware-controlled port CRS
     * enable; cold reset clears both.
     */
    if (!s->in_hot_reset) {
        s->crs_enable = false;
        if (s->sw && s->sw->lut) {
            pcie_switch_lut_sync_from_port(s->sw->lut, s->station_id,
                                           s->port_id, d);
        }
    }
}

static void pcie_switch_port_realize(PCIDevice *d, Error **errp)
{
    PcieSwitchPortState *s = PCIE_SWITCH_PORT(d);
    PCIEPort *p = PCIE_PORT(d);
    const PcieSwitchLutEntry *lut_entry = NULL;
    PcieSwitchPortType port_type = PCIE_SWITCH_PORT_DSP;
    uint8_t pcie_type;
    uint16_t did;
    int rc;

    if (s->sw && s->sw->lut) {
        lut_entry = pcie_switch_lut_get_entry(s->sw->lut, s->station_id,
                                              s->port_id);
        if (lut_entry) {
            port_type = lut_entry->type;
        }
    }

    pcie_type = (port_type == PCIE_SWITCH_PORT_USP) ? PCI_EXP_TYPE_UPSTREAM
                                                    : PCI_EXP_TYPE_DOWNSTREAM;
    did = (port_type == PCIE_SWITCH_PORT_USP) ? s->usp_device_id
                                              : s->dsp_device_id;

    p->port = (uint8_t)pcie_switch_port_index(s->station_id, s->port_id);

    pci_bridge_map_irq(PCI_BRIDGE(d), s->bus_name_buf,
                       pci_swizzle_map_irq_fn);
    pci_bridge_initfn(d, TYPE_PCIE_BUS);
    pcie_port_init_reg(d);

    pci_config_set_vendor_id(d->config, s->vendor_id);
    pci_config_set_device_id(d->config, did);
    pci_config_set_revision(d->config, s->revision);

    rc = msi_init(d, PCIE_SWITCH_PORT_MSI_OFFSET, 1, true, false, errp);
    if (rc < 0) {
        assert(rc == -ENOTSUP);
        goto err_bridge;
    }

    rc = pci_bridge_ssvid_init(d, PCIE_SWITCH_PORT_SSVID_OFFSET,
                               s->vendor_id, did, errp);
    if (rc < 0) {
        goto err_msi;
    }

    rc = pcie_cap_init(d, PCIE_SWITCH_PORT_EXP_OFFSET,
                       pcie_type, p->port, errp);
    if (rc < 0) {
        goto err_msi;
    }
    pcie_cap_flr_init(d);
    pcie_cap_deverr_init(d);
    pcie_cap_lnkctl_init(d);
    pcie_cap_arifwd_init(d);

    /* Expose PCIe LNKCTL2 Target Link Speed (RWS sticky) for Hot Reset tests */
    pci_word_test_and_set_mask(d->wmask + d->exp.exp_cap + PCI_EXP_LNKCTL2,
                               PCI_EXP_LNKCTL2_TLS);

    /*
     * Keep PORT_CRS_CTRL (0x200..0x203) read-only zero in Host PCIe CFG space;
     * Switch CPU accesses it exclusively through Station MMIO.
     */
    pci_set_long(d->wmask + PCIE_SWITCH_PORT_REG_CRS_CTRL, 0);

    rc = pcie_aer_init(d, PCI_ERR_VER, PCIE_SWITCH_PORT_AER_OFFSET,
                       PCI_ERR_SIZEOF, errp);
    if (rc < 0) {
        goto err_cap;
    }

    if (s->sw && s->sw->lut) {
        pcie_switch_lut_sync_from_port(s->sw->lut, s->station_id,
                                       s->port_id, d);
    }

    return;

err_cap:
    pcie_cap_exit(d);
err_msi:
    msi_uninit(d);
err_bridge:
    pci_bridge_exitfn(d);
}

static void pcie_switch_port_exit(PCIDevice *d)
{
    pcie_aer_exit(d);
    pcie_cap_exit(d);
    msi_uninit(d);
    pci_bridge_exitfn(d);
}

static void pcie_switch_port_finalize(Object *obj)
{
    PcieSwitchPortState *s = PCIE_SWITCH_PORT(obj);

    g_free(s->bus_name_buf);
}

static void pcie_switch_port_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->config_write = pcie_switch_port_write_config;
    k->realize = pcie_switch_port_realize;
    k->exit = pcie_switch_port_exit;
    k->vendor_id = PCIE_SWITCH_DEFAULT_VENDOR_ID;
    k->device_id = PCIE_SWITCH_DEFAULT_DSP_DID;
    k->revision = PCIE_SWITCH_DEFAULT_REVISION;

    dc->desc = "PCIe Switch Station Port (Configurable USP/DSP)";
    dc->reset = pcie_switch_port_reset;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static const TypeInfo pcie_switch_port_info = {
    .name = TYPE_PCIE_SWITCH_PORT,
    .parent = TYPE_PCIE_PORT,
    .instance_size = sizeof(PcieSwitchPortState),
    .instance_finalize = pcie_switch_port_finalize,
    .class_init = pcie_switch_port_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

/*
 * PCIe Switch Station Device (n per Switch, 4 Ports per Station)
 */

static uint64_t pcie_switch_station_read(void *opaque, hwaddr addr,
                                         unsigned size)
{
    PcieSwitchStationState *s = opaque;
    uint32_t port_idx = (uint32_t)(addr / PCIE_SWITCH_PORT_CFG_SIZE);
    uint32_t cfg_off = (uint32_t)(addr % PCIE_SWITCH_PORT_CFG_SIZE);
    PcieSwitchPortState *port;
    uint64_t val;

    if (port_idx >= PCIE_SWITCH_PORTS_PER_STATION) {
        return ~0ULL;
    }

    port = s->ports[port_idx];
    if (!port) {
        return ~0ULL;
    }

    val = pci_host_config_read_common(PCI_DEVICE(port), cfg_off,
                                      PCIE_CONFIG_SPACE_SIZE, size);

    /* Overlay Switch-CPU-private PORT_CRS_CTRL at 0x200 (bit 0 = CRS_EN) */
    if (cfg_off <= PCIE_SWITCH_PORT_REG_CRS_CTRL &&
        cfg_off + size > PCIE_SWITCH_PORT_REG_CRS_CTRL) {
        unsigned shift = (PCIE_SWITCH_PORT_REG_CRS_CTRL - cfg_off) * 8;
        val &= ~(0xffULL << shift);
        if (port->crs_enable) {
            val |= (uint64_t)PCIE_SWITCH_PORT_CRS_EN << shift;
        }
    }

    return val;
}

static void pcie_switch_station_write(void *opaque, hwaddr addr,
                                      uint64_t val, unsigned size)
{
    PcieSwitchStationState *s = opaque;
    uint32_t port_idx = (uint32_t)(addr / PCIE_SWITCH_PORT_CFG_SIZE);
    uint32_t cfg_off = (uint32_t)(addr % PCIE_SWITCH_PORT_CFG_SIZE);
    PcieSwitchPortState *port;

    if (port_idx >= PCIE_SWITCH_PORTS_PER_STATION) {
        return;
    }

    port = s->ports[port_idx];
    if (!port) {
        return;
    }

    /* Switch-CPU-private PORT_CRS_CTRL at 0x200..0x203 (not in Host CFG) */
    if (ranges_overlap(cfg_off, size, PCIE_SWITCH_PORT_REG_CRS_CTRL, 4)) {
        if (cfg_off <= PCIE_SWITCH_PORT_REG_CRS_CTRL &&
            cfg_off + size > PCIE_SWITCH_PORT_REG_CRS_CTRL) {
            unsigned shift = (PCIE_SWITCH_PORT_REG_CRS_CTRL - cfg_off) * 8;
            uint8_t byte0 = (uint8_t)((val >> shift) & 0xffU);
            port->crs_enable = !!(byte0 & PCIE_SWITCH_PORT_CRS_EN);
        }
        return;
    }

    pci_host_config_write_common(PCI_DEVICE(port), cfg_off,
                                 PCIE_CONFIG_SPACE_SIZE,
                                 (uint32_t)val, size);
}

static const MemoryRegionOps pcie_switch_station_mmio_ops = {
    .read = pcie_switch_station_read,
    .write = pcie_switch_station_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void pcie_switch_station_realize(DeviceState *dev, Error **errp)
{
    PcieSwitchStationState *s = PCIE_SWITCH_STATION(dev);
    PcieSwitchDevice *swdev = PCIE_SWITCH_DEVICE(dev);
    PcieSwitchBus *sbus = PCIE_SWITCH_BUS(qdev_get_parent_bus(dev));
    PcieSwitchState *sw;
    const char *sw_id;
    DeviceState *host_dev;
    PCIHostState *phb;
    uint32_t p;
    g_autofree char *mr_name = NULL;

    if (!sbus || !sbus->sw) {
        error_setg(errp,
                   "pcie-switch-station must be attached to a pcie-switch-bus");
        return;
    }

    sw = sbus->sw;
    swdev->sw = sw;
    sw_id = DEVICE(sw)->id ? DEVICE(sw)->id : "sw";

    /* Create isolated container PCIHostState for this station's 4 ports */
    host_dev = qdev_new(TYPE_PCIE_SWITCH_PCI_HOST);
    s->pci_host = PCIE_SWITCH_PCI_HOST(host_dev);
    s->pci_host->bus_name_buf = g_strdup_printf("%s.st%u.pci",
                                                sw_id, s->station_id);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(host_dev), errp)) {
        s->pci_host = NULL;
        return;
    }

    phb = PCI_HOST_BRIDGE(s->pci_host);

    for (p = 0; p < PCIE_SWITCH_PORTS_PER_STATION; p++) {
        PCIDevice *pci_dev = pci_new(PCI_DEVFN(p, 0), TYPE_PCIE_SWITCH_PORT);
        PcieSwitchPortState *port = PCIE_SWITCH_PORT(pci_dev);

        port->sw = sw;
        port->station_id = s->station_id;
        port->port_id = p;
        port->vendor_id = sw->vendor_id;
        port->usp_device_id = sw->usp_device_id;
        port->dsp_device_id = sw->dsp_device_id;
        port->revision = PCIE_SWITCH_DEFAULT_REVISION;
        port->bus_name_buf = g_strdup_printf("%s.s%u.p%u",
                                             sw_id, s->station_id, p);

        if (!qdev_realize_and_unref(DEVICE(pci_dev), BUS(phb->bus), errp)) {
            return;
        }
        s->ports[p] = port;
    }

    mr_name = g_strdup_printf("pcie-switch-station-%u", s->station_id);
    memory_region_init_io(&s->mmio, OBJECT(s), &pcie_switch_station_mmio_ops, s,
                          mr_name, PCIE_SWITCH_STATION_MMIO_SIZE);
    memory_region_add_subregion(&sw->csr_mr,
                                PCIE_SWITCH_STATIONS_OFFSET +
                                (hwaddr)s->station_id *
                                PCIE_SWITCH_STATION_MMIO_SIZE,
                                &s->mmio);
}

static Property pcie_switch_station_props[] = {
    DEFINE_PROP_UINT32("station-id", PcieSwitchStationState, station_id, 0),
    DEFINE_PROP_END_OF_LIST(),
};

static void pcie_switch_station_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pcie_switch_station_realize;
    dc->user_creatable = false;
    dc->desc = "PCIe Switch Station (4 Ports)";
    device_class_set_props(dc, pcie_switch_station_props);
}

static const TypeInfo pcie_switch_station_info = {
    .name = TYPE_PCIE_SWITCH_STATION,
    .parent = TYPE_PCIE_SWITCH_DEVICE,
    .instance_size = sizeof(PcieSwitchStationState),
    .class_init = pcie_switch_station_class_init,
};

static void pcie_switch_station_register_types(void)
{
    type_register_static(&pcie_switch_pci_host_info);
    type_register_static(&pcie_switch_port_info);
    type_register_static(&pcie_switch_station_info);
}

type_init(pcie_switch_station_register_types)
