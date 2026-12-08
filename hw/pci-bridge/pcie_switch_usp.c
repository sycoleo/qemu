/*
 * Generic PCIe Switch Upstream Port (USP) Device Model
 *
 * A clean, configurable PCIe Switch Upstream Port model intended for
 * functional verification with pcie-remote-bridge / pcie-remote-switch
 * and as a reference USP template for Switch SoC emulation.
 *
 * Example (Switch QEMU):
 *   -device pcie-switch-usp,id=usp0,bus=pcie.0,addr=0x4,\
 *           vendor-id=0x1b36,device-id=0x5357 \
 *   -object pcie-remote-switch,id=swbr0,usp=usp0,\
 *           transport=unix,path=/tmp/pcie-bridge.sock,server=on
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_ids.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/qdev-properties.h"

#define TYPE_PCIE_SWITCH_USP "pcie-switch-usp"
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchUspState, PCIE_SWITCH_USP)

#define PCIE_SWITCH_USP_DEFAULT_VID     0x1b36
#define PCIE_SWITCH_USP_DEFAULT_DID     0x5357 /* "SW" */
#define PCIE_SWITCH_USP_DEFAULT_REV     0x01
#define PCIE_SWITCH_USP_DEFAULT_BAR0_SZ (64 * KiB)

#define PCIE_SWITCH_USP_MSI_OFFSET      0x50
#define PCIE_SWITCH_USP_SSVID_OFFSET    0x60
#define PCIE_SWITCH_USP_EXP_OFFSET      0x70
#define PCIE_SWITCH_USP_AER_OFFSET      0x100

struct PcieSwitchUspState {
    PCIEPort parent_obj;

    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t revision;
    uint64_t bar0_size;

    MemoryRegion csr_mmio;
    uint32_t scratch;
};

static uint64_t pcie_switch_usp_csr_read(void *opaque, hwaddr addr,
                                         unsigned size)
{
    PcieSwitchUspState *s = opaque;

    switch (addr) {
    case 0x00:
        return ((uint32_t)s->device_id << 16) | s->vendor_id;
    case 0x04:
        return s->scratch;
    default:
        return 0;
    }
}

static void pcie_switch_usp_csr_write(void *opaque, hwaddr addr,
                                      uint64_t val, unsigned size)
{
    PcieSwitchUspState *s = opaque;

    if (addr == 0x04) {
        s->scratch = (uint32_t)val;
    }
}

static const MemoryRegionOps pcie_switch_usp_csr_ops = {
    .read = pcie_switch_usp_csr_read,
    .write = pcie_switch_usp_csr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void pcie_switch_usp_write_config(PCIDevice *d, uint32_t address,
                                         uint32_t val, int len)
{
    pci_bridge_write_config(d, address, val, len);
    pcie_cap_flr_write_config(d, address, val, len);
    pcie_aer_write_config(d, address, val, len);
}

static void pcie_switch_usp_reset(DeviceState *qdev)
{
    PCIDevice *d = PCI_DEVICE(qdev);
    PcieSwitchUspState *s = PCIE_SWITCH_USP(qdev);

    pci_bridge_reset(qdev);
    pcie_cap_deverr_reset(d);
    s->scratch = 0;
}

static void pcie_switch_usp_realize(PCIDevice *d, Error **errp)
{
    PcieSwitchUspState *s = PCIE_SWITCH_USP(d);
    PCIEPort *p = PCIE_PORT(d);
    int rc;

    if (s->bar0_size && (!is_power_of_2(s->bar0_size) || s->bar0_size < 4096)) {
        error_setg(errp,
                   "pcie-switch-usp: bar0-size must be 0 or a power of 2 >= 4096");
        return;
    }

    pci_bridge_initfn(d, TYPE_PCIE_BUS);
    pcie_port_init_reg(d);

    pci_config_set_vendor_id(d->config, s->vendor_id);
    pci_config_set_device_id(d->config, s->device_id);
    pci_config_set_revision(d->config, s->revision);

    rc = msi_init(d, PCIE_SWITCH_USP_MSI_OFFSET, 1, true, false, errp);
    if (rc < 0) {
        assert(rc == -ENOTSUP);
        goto err_bridge;
    }

    rc = pci_bridge_ssvid_init(d, PCIE_SWITCH_USP_SSVID_OFFSET,
                               s->vendor_id, s->device_id, errp);
    if (rc < 0) {
        goto err_msi;
    }

    rc = pcie_cap_init(d, PCIE_SWITCH_USP_EXP_OFFSET,
                       PCI_EXP_TYPE_UPSTREAM, p->port, errp);
    if (rc < 0) {
        goto err_msi;
    }
    pcie_cap_flr_init(d);
    pcie_cap_deverr_init(d);

    rc = pcie_aer_init(d, PCI_ERR_VER, PCIE_SWITCH_USP_AER_OFFSET,
                       PCI_ERR_SIZEOF, errp);
    if (rc < 0) {
        goto err_cap;
    }

    if (s->bar0_size > 0) {
        memory_region_init_io(&s->csr_mmio, OBJECT(s),
                              &pcie_switch_usp_csr_ops, s,
                              "pcie-switch-usp-csr", s->bar0_size);
        pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->csr_mmio);
    }

    return;

err_cap:
    pcie_cap_exit(d);
err_msi:
    msi_uninit(d);
err_bridge:
    pci_bridge_exitfn(d);
}

static void pcie_switch_usp_exit(PCIDevice *d)
{
    pcie_aer_exit(d);
    pcie_cap_exit(d);
    msi_uninit(d);
    pci_bridge_exitfn(d);
}

static Property pcie_switch_usp_props[] = {
    DEFINE_PROP_UINT16("vendor-id", PcieSwitchUspState, vendor_id,
                       PCIE_SWITCH_USP_DEFAULT_VID),
    DEFINE_PROP_UINT16("device-id", PcieSwitchUspState, device_id,
                       PCIE_SWITCH_USP_DEFAULT_DID),
    DEFINE_PROP_UINT8("revision", PcieSwitchUspState, revision,
                      PCIE_SWITCH_USP_DEFAULT_REV),
    DEFINE_PROP_SIZE("bar0-size", PcieSwitchUspState, bar0_size,
                     PCIE_SWITCH_USP_DEFAULT_BAR0_SZ),
    DEFINE_PROP_END_OF_LIST(),
};

static void pcie_switch_usp_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->config_write = pcie_switch_usp_write_config;
    k->realize = pcie_switch_usp_realize;
    k->exit = pcie_switch_usp_exit;
    k->vendor_id = PCIE_SWITCH_USP_DEFAULT_VID;
    k->device_id = PCIE_SWITCH_USP_DEFAULT_DID;
    k->revision = PCIE_SWITCH_USP_DEFAULT_REV;

    dc->desc = "Generic PCIe Switch Upstream Port (USP)";
    dc->reset = pcie_switch_usp_reset;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, pcie_switch_usp_props);
}

static const TypeInfo pcie_switch_usp_info = {
    .name = TYPE_PCIE_SWITCH_USP,
    .parent = TYPE_PCIE_PORT,
    .instance_size = sizeof(PcieSwitchUspState),
    .class_init = pcie_switch_usp_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void pcie_switch_usp_register_types(void)
{
    type_register_static(&pcie_switch_usp_info);
}

type_init(pcie_switch_usp_register_types)
