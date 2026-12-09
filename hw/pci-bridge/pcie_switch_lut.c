/*
 * PCIe Switch Lookup Table (LUT) Hardware Module
 *
 * Attached to the internal pcie-switch-bus so the Switch CPU can read/write
 * per-port routing configuration (enable, domain, USP/DSP type, dev_num) and
 * inspect/update bus number & base/limit registers populated during Host PCIe
 * enumeration.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/range.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_regs.h"
#include "hw/qdev-properties.h"
#include "hw/pci-bridge/pcie_switch.h"

void pcie_switch_lut_set_initial_entry(PcieSwitchLutState *lut,
                                       uint32_t station, uint32_t port,
                                       const PcieSwitchLutEntry *entry)
{
    uint32_t idx;

    if (!lut || station >= lut->num_stations ||
        port >= PCIE_SWITCH_PORTS_PER_STATION) {
        return;
    }

    idx = pcie_switch_port_index(station, port);
    lut->entries[idx] = *entry;
    lut->reset_entries[idx] = *entry;
}

const PcieSwitchLutEntry *pcie_switch_lut_get_entry(
    const PcieSwitchLutState *lut, uint32_t station, uint32_t port)
{
    uint32_t idx;

    if (!lut || station >= lut->num_stations ||
        port >= PCIE_SWITCH_PORTS_PER_STATION) {
        return NULL;
    }

    idx = pcie_switch_port_index(station, port);
    return &lut->entries[idx];
}

bool pcie_switch_lut_domain_crs_enabled(const PcieSwitchLutState *lut,
                                        uint8_t domain)
{
    if (!lut) {
        return false;
    }

    return !!(lut->domain_ctrl[domain] & PCIE_SWITCH_LUT_DOMAIN_CRS_EN);
}

void pcie_switch_lut_sync_from_port(PcieSwitchLutState *lut,
                                    uint32_t station, uint32_t port,
                                    PCIDevice *dev)
{
    PcieSwitchLutEntry *e;
    uint32_t idx;

    if (!lut || !dev || station >= lut->num_stations ||
        port >= PCIE_SWITCH_PORTS_PER_STATION) {
        return;
    }

    idx = pcie_switch_port_index(station, port);
    e = &lut->entries[idx];

    e->primary_bus = dev->config[PCI_PRIMARY_BUS];
    e->secondary_bus = dev->config[PCI_SECONDARY_BUS];
    e->subordinate_bus = dev->config[PCI_SUBORDINATE_BUS];

    e->io_base = dev->config[PCI_IO_BASE];
    e->io_limit = dev->config[PCI_IO_LIMIT];
    e->io_base_upper16 = pci_get_word(dev->config + PCI_IO_BASE_UPPER16);
    e->io_limit_upper16 = pci_get_word(dev->config + PCI_IO_LIMIT_UPPER16);

    e->mem_base = pci_get_word(dev->config + PCI_MEMORY_BASE);
    e->mem_limit = pci_get_word(dev->config + PCI_MEMORY_LIMIT);

    e->pref_base = pci_get_word(dev->config + PCI_PREF_MEMORY_BASE);
    e->pref_limit = pci_get_word(dev->config + PCI_PREF_MEMORY_LIMIT);
    e->pref_base_upper32 = pci_get_long(dev->config + PCI_PREF_BASE_UPPER32);
    e->pref_limit_upper32 = pci_get_long(dev->config + PCI_PREF_LIMIT_UPPER32);
}

void pcie_switch_lut_sync_from_port_range(PcieSwitchLutState *lut,
                                          uint32_t station, uint32_t port,
                                          PCIDevice *dev,
                                          uint32_t address, int len)
{
    PcieSwitchLutEntry *e;
    uint32_t idx;

    if (!lut || !dev || len <= 0 || station >= lut->num_stations ||
        port >= PCIE_SWITCH_PORTS_PER_STATION) {
        return;
    }

    idx = pcie_switch_port_index(station, port);
    e = &lut->entries[idx];

    if (ranges_overlap(address, len, PCI_PRIMARY_BUS, 3)) {
        e->primary_bus = dev->config[PCI_PRIMARY_BUS];
        e->secondary_bus = dev->config[PCI_SECONDARY_BUS];
        e->subordinate_bus = dev->config[PCI_SUBORDINATE_BUS];
    }
    if (ranges_overlap(address, len, PCI_IO_BASE, 2)) {
        e->io_base = dev->config[PCI_IO_BASE];
        e->io_limit = dev->config[PCI_IO_LIMIT];
    }
    if (ranges_overlap(address, len, PCI_MEMORY_BASE, 4)) {
        e->mem_base = pci_get_word(dev->config + PCI_MEMORY_BASE);
        e->mem_limit = pci_get_word(dev->config + PCI_MEMORY_LIMIT);
    }
    if (ranges_overlap(address, len, PCI_PREF_MEMORY_BASE, 4)) {
        e->pref_base = pci_get_word(dev->config + PCI_PREF_MEMORY_BASE);
        e->pref_limit = pci_get_word(dev->config + PCI_PREF_MEMORY_LIMIT);
    }
    if (ranges_overlap(address, len, PCI_PREF_BASE_UPPER32, 8)) {
        e->pref_base_upper32 = pci_get_long(dev->config +
                                            PCI_PREF_BASE_UPPER32);
        e->pref_limit_upper32 = pci_get_long(dev->config +
                                             PCI_PREF_LIMIT_UPPER32);
    }
    if (ranges_overlap(address, len, PCI_IO_BASE_UPPER16, 4)) {
        e->io_base_upper16 = pci_get_word(dev->config + PCI_IO_BASE_UPPER16);
        e->io_limit_upper16 = pci_get_word(dev->config + PCI_IO_LIMIT_UPPER16);
    }
}

static void pcie_switch_lut_clear_entry(PcieSwitchLutState *s,
                                        uint32_t idx, bool clear_ctrl)
{
    PcieSwitchDevice *swdev = PCIE_SWITCH_DEVICE(s);
    PcieSwitchLutEntry *e;

    if (idx >= s->total_ports) {
        return;
    }

    e = &s->entries[idx];
    e->primary_bus = 0;
    e->secondary_bus = 0;
    e->subordinate_bus = 0;
    e->io_base = 0;
    e->io_limit = 0;
    e->io_base_upper16 = 0;
    e->io_limit_upper16 = 0;
    e->mem_base = 0;
    e->mem_limit = 0;
    e->pref_base = 0;
    e->pref_limit = 0;
    e->pref_base_upper32 = 0;
    e->pref_limit_upper32 = 0;

    if (clear_ctrl) {
        PcieSwitchPortState *port_dev;

        e->enable = false;
        e->type = PCIE_SWITCH_PORT_DSP;
        e->domain = 0;
        e->dev_num = 0;

        port_dev = swdev->sw ? pcie_switch_get_port(
            swdev->sw,
            idx / PCIE_SWITCH_PORTS_PER_STATION,
            idx % PCIE_SWITCH_PORTS_PER_STATION) : NULL;
        if (port_dev) {
            pcie_switch_port_set_type(port_dev, e->type);
        }
    }
}

static uint64_t pcie_switch_lut_read(void *opaque, hwaddr addr, unsigned size)
{
    PcieSwitchLutState *s = opaque;
    uint32_t idx;
    uint32_t off;
    const PcieSwitchLutEntry *e;

    if (addr < PCIE_SWITCH_LUT_ENTRY_BASE) {
        if (addr >= PCIE_SWITCH_LUT_DOMAIN_BASE &&
            addr < PCIE_SWITCH_LUT_DOMAIN_BASE +
                   PCIE_SWITCH_MAX_DOMAINS * PCIE_SWITCH_LUT_DOMAIN_STRIDE) {
            uint32_t dom = (uint32_t)((addr - PCIE_SWITCH_LUT_DOMAIN_BASE) /
                                      PCIE_SWITCH_LUT_DOMAIN_STRIDE);
            return s->domain_ctrl[dom];
        }

        switch (addr) {
        case PCIE_SWITCH_LUT_REG_MAGIC:
            return PCIE_SWITCH_LUT_MAGIC;
        case PCIE_SWITCH_LUT_REG_VERSION:
            return PCIE_SWITCH_LUT_VERSION;
        case PCIE_SWITCH_LUT_REG_NUM_ST:
            return s->num_stations;
        case PCIE_SWITCH_LUT_REG_PORTS_ST:
            return PCIE_SWITCH_PORTS_PER_STATION;
        case PCIE_SWITCH_LUT_REG_TOTAL_PORTS:
            return s->total_ports;
        default:
            return 0;
        }
    }

    idx = (uint32_t)((addr - PCIE_SWITCH_LUT_ENTRY_BASE) /
                     PCIE_SWITCH_LUT_ENTRY_STRIDE);
    off = (uint32_t)((addr - PCIE_SWITCH_LUT_ENTRY_BASE) %
                     PCIE_SWITCH_LUT_ENTRY_STRIDE);

    if (idx >= s->total_ports) {
        return 0;
    }

    e = &s->entries[idx];

    switch (off) {
    case PCIE_SWITCH_LUT_OFF_CTRL:
        return (e->enable ? PCIE_SWITCH_LUT_CTRL_ENABLE : 0U) |
               ((e->type == PCIE_SWITCH_PORT_USP) ?
                PCIE_SWITCH_LUT_CTRL_TYPE_USP : 0U) |
               ((uint32_t)e->domain << PCIE_SWITCH_LUT_CTRL_DOMAIN_SHIFT) |
               ((uint32_t)(e->dev_num & PCIE_SWITCH_LUT_CTRL_DEV_MASK) <<
                PCIE_SWITCH_LUT_CTRL_DEV_SHIFT);
    case PCIE_SWITCH_LUT_OFF_BUS_NUM:
        return (uint32_t)e->primary_bus |
               ((uint32_t)e->secondary_bus << 8) |
               ((uint32_t)e->subordinate_bus << 16);
    case PCIE_SWITCH_LUT_OFF_IO_WIN:
        return (uint32_t)e->io_base | ((uint32_t)e->io_limit << 8);
    case PCIE_SWITCH_LUT_OFF_IO_UPPER:
        return (uint32_t)e->io_base_upper16 |
               ((uint32_t)e->io_limit_upper16 << 16);
    case PCIE_SWITCH_LUT_OFF_MEM_WIN:
        return (uint32_t)e->mem_base | ((uint32_t)e->mem_limit << 16);
    case PCIE_SWITCH_LUT_OFF_PREF_WIN:
        return (uint32_t)e->pref_base | ((uint32_t)e->pref_limit << 16);
    case PCIE_SWITCH_LUT_OFF_PREF_BASE_U:
        return e->pref_base_upper32;
    case PCIE_SWITCH_LUT_OFF_PREF_LIM_U:
        return e->pref_limit_upper32;
    default:
        return 0;
    }
}

static void pcie_switch_lut_write(void *opaque, hwaddr addr,
                                  uint64_t val, unsigned size)
{
    PcieSwitchLutState *s = opaque;
    PcieSwitchDevice *swdev = PCIE_SWITCH_DEVICE(s);
    PcieSwitchPortState *port_dev;
    PcieSwitchLutEntry *e;
    uint32_t v = (uint32_t)val;
    uint32_t idx;
    uint32_t off;
    uint32_t station;
    uint32_t port;

    if (addr < PCIE_SWITCH_LUT_ENTRY_BASE) {
        bool clr_ctrl = !!(v & PCIE_SWITCH_LUT_CLR_CTRL);
        uint32_t i;

        if (addr >= PCIE_SWITCH_LUT_DOMAIN_BASE &&
            addr < PCIE_SWITCH_LUT_DOMAIN_BASE +
                   PCIE_SWITCH_MAX_DOMAINS * PCIE_SWITCH_LUT_DOMAIN_STRIDE) {
            uint32_t dom = (uint32_t)((addr - PCIE_SWITCH_LUT_DOMAIN_BASE) /
                                      PCIE_SWITCH_LUT_DOMAIN_STRIDE);
            s->domain_ctrl[dom] = v & PCIE_SWITCH_LUT_DOMAIN_CRS_EN;
            return;
        }

        switch (addr) {
        case PCIE_SWITCH_LUT_REG_CLR_PORT:
            pcie_switch_lut_clear_entry(s, v & PCIE_SWITCH_LUT_CLR_ID_MASK,
                                        clr_ctrl);
            break;
        case PCIE_SWITCH_LUT_REG_CLR_DOMAIN: {
            uint8_t dom = v & PCIE_SWITCH_LUT_CLR_ID_MASK;
            bool dsp_only = !!(v & PCIE_SWITCH_LUT_CLR_DSP_ONLY);

            for (i = 0; i < s->total_ports; i++) {
                if (s->entries[i].domain != dom) {
                    continue;
                }
                if (dsp_only && s->entries[i].type != PCIE_SWITCH_PORT_DSP) {
                    continue;
                }
                pcie_switch_lut_clear_entry(s, i, clr_ctrl);
            }
            break;
        }
        case PCIE_SWITCH_LUT_REG_CLR_ALL:
            if (v & PCIE_SWITCH_LUT_CLR_ALL_TRIG) {
                for (i = 0; i < s->total_ports; i++) {
                    pcie_switch_lut_clear_entry(s, i, clr_ctrl);
                }
            }
            break;
        default:
            break;
        }
        return;
    }

    idx = (uint32_t)((addr - PCIE_SWITCH_LUT_ENTRY_BASE) /
                     PCIE_SWITCH_LUT_ENTRY_STRIDE);
    off = (uint32_t)((addr - PCIE_SWITCH_LUT_ENTRY_BASE) %
                     PCIE_SWITCH_LUT_ENTRY_STRIDE);

    if (idx >= s->total_ports) {
        return;
    }

    station = idx / PCIE_SWITCH_PORTS_PER_STATION;
    port = idx % PCIE_SWITCH_PORTS_PER_STATION;
    e = &s->entries[idx];
    port_dev = swdev->sw ? pcie_switch_get_port(swdev->sw, station, port)
                         : NULL;

    switch (off) {
    case PCIE_SWITCH_LUT_OFF_CTRL:
        e->enable = !!(v & PCIE_SWITCH_LUT_CTRL_ENABLE);
        e->type = (v & PCIE_SWITCH_LUT_CTRL_TYPE_USP) ?
                  PCIE_SWITCH_PORT_USP : PCIE_SWITCH_PORT_DSP;
        e->domain = (v >> PCIE_SWITCH_LUT_CTRL_DOMAIN_SHIFT) &
                    PCIE_SWITCH_LUT_CTRL_DOMAIN_MASK;
        e->dev_num = (v >> PCIE_SWITCH_LUT_CTRL_DEV_SHIFT) &
                     PCIE_SWITCH_LUT_CTRL_DEV_MASK;
        if (port_dev) {
            pcie_switch_port_set_type(port_dev, e->type);
        }
        return;
    case PCIE_SWITCH_LUT_OFF_BUS_NUM:
        e->primary_bus = v & 0xffU;
        e->secondary_bus = (v >> 8) & 0xffU;
        e->subordinate_bus = (v >> 16) & 0xffU;
        break;
    case PCIE_SWITCH_LUT_OFF_IO_WIN:
        e->io_base = v & 0xffU;
        e->io_limit = (v >> 8) & 0xffU;
        break;
    case PCIE_SWITCH_LUT_OFF_IO_UPPER:
        e->io_base_upper16 = v & 0xffffU;
        e->io_limit_upper16 = (v >> 16) & 0xffffU;
        break;
    case PCIE_SWITCH_LUT_OFF_MEM_WIN:
        e->mem_base = v & 0xffffU;
        e->mem_limit = (v >> 16) & 0xffffU;
        break;
    case PCIE_SWITCH_LUT_OFF_PREF_WIN:
        e->pref_base = v & 0xffffU;
        e->pref_limit = (v >> 16) & 0xffffU;
        break;
    case PCIE_SWITCH_LUT_OFF_PREF_BASE_U:
        e->pref_base_upper32 = v;
        break;
    case PCIE_SWITCH_LUT_OFF_PREF_LIM_U:
        e->pref_limit_upper32 = v;
        break;
    default:
        return;
    }

    if (port_dev) {
        pcie_switch_port_sync_from_lut(port_dev, e);
    }
}

static const MemoryRegionOps pcie_switch_lut_mmio_ops = {
    .read = pcie_switch_lut_read,
    .write = pcie_switch_lut_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void pcie_switch_lut_reset(DeviceState *dev)
{
    PcieSwitchLutState *s = PCIE_SWITCH_LUT(dev);
    PcieSwitchDevice *swdev = PCIE_SWITCH_DEVICE(dev);
    uint32_t i;

    memset(s->domain_ctrl, 0, sizeof(s->domain_ctrl));

    for (i = 0; i < s->total_ports; i++) {
        uint32_t st = i / PCIE_SWITCH_PORTS_PER_STATION;
        uint32_t p = i % PCIE_SWITCH_PORTS_PER_STATION;
        PcieSwitchPortState *port_dev;

        s->entries[i] = s->reset_entries[i];
        port_dev = swdev->sw ? pcie_switch_get_port(swdev->sw, st, p) : NULL;
        if (port_dev) {
            pcie_switch_port_set_type(port_dev, s->entries[i].type);
        }
    }
}

static void pcie_switch_lut_realize(DeviceState *dev, Error **errp)
{
    PcieSwitchLutState *s = PCIE_SWITCH_LUT(dev);
    PcieSwitchDevice *swdev = PCIE_SWITCH_DEVICE(dev);
    PcieSwitchBus *sbus = PCIE_SWITCH_BUS(qdev_get_parent_bus(dev));

    if (!sbus || !sbus->sw) {
        error_setg(errp,
                   "pcie-switch-lut must be attached to a pcie-switch-bus");
        return;
    }

    swdev->sw = sbus->sw;
    s->num_stations = swdev->sw->num_stations;
    s->total_ports = s->num_stations * PCIE_SWITCH_PORTS_PER_STATION;

    memory_region_init_io(&s->mmio, OBJECT(s), &pcie_switch_lut_mmio_ops, s,
                          "pcie-switch-lut", PCIE_SWITCH_LUT_SIZE);
    memory_region_add_subregion(&swdev->sw->csr_mr, PCIE_SWITCH_LUT_OFFSET,
                                &s->mmio);
}

static void pcie_switch_lut_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pcie_switch_lut_realize;
    dc->reset = pcie_switch_lut_reset;
    dc->user_creatable = false;
    dc->desc = "PCIe Switch Lookup Table";
}

static const TypeInfo pcie_switch_lut_info = {
    .name = TYPE_PCIE_SWITCH_LUT,
    .parent = TYPE_PCIE_SWITCH_DEVICE,
    .instance_size = sizeof(PcieSwitchLutState),
    .class_init = pcie_switch_lut_class_init,
};

static void pcie_switch_lut_register_types(void)
{
    type_register_static(&pcie_switch_lut_info);
}

type_init(pcie_switch_lut_register_types)
