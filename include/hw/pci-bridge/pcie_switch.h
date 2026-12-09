/*
 * PCIe Switch Hardware Module Definitions
 *
 * Models a configurable multi-domain PCIe Switch composed of:
 *   - n Stations (1 <= n <= 20), each with 4 Ports (pcie-switch-port)
 *   - 1 Lookup Table (pcie-switch-lut) storing per-port enable, domain,
 *     port type (USP/DSP), device number, bus numbers, and base/limit windows
 *   - 1 internal Switch Management Bus (pcie-switch-bus + MMIO aperture)
 *     so the Switch CPU can access both the Lookup Table and each Station's
 *     port PCIe configuration spaces
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_PCI_BRIDGE_PCIE_SWITCH_H
#define HW_PCI_BRIDGE_PCIE_SWITCH_H

#include "hw/sysbus.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pcie_port.h"
#include "qom/object.h"

#define PCIE_SWITCH_MAX_STATIONS        20U
#define PCIE_SWITCH_PORTS_PER_STATION   4U
#define PCIE_SWITCH_MAX_PORTS \
    (PCIE_SWITCH_MAX_STATIONS * PCIE_SWITCH_PORTS_PER_STATION)
#define PCIE_SWITCH_MAX_DOMAINS         256U

/* Switch internal MMIO bus layout (1 MiB total aperture) */
#define PCIE_SWITCH_MMIO_SIZE           0x100000ULL
#define PCIE_SWITCH_LUT_OFFSET          0x00000ULL
#define PCIE_SWITCH_LUT_SIZE            0x10000ULL
#define PCIE_SWITCH_STATIONS_OFFSET     0x10000ULL
#define PCIE_SWITCH_PORT_CFG_SIZE       0x1000ULL
#define PCIE_SWITCH_STATION_MMIO_SIZE \
    (PCIE_SWITCH_PORTS_PER_STATION * PCIE_SWITCH_PORT_CFG_SIZE)

/* Switch Port private CSR (Station MMIO only; not writable via Host CFG) */
#define PCIE_SWITCH_PORT_REG_CRS_CTRL   0x0200U
#define PCIE_SWITCH_PORT_CRS_EN         (1U << 0)

/* Lookup Table (LUT) MMIO Register Map (relative to PCIE_SWITCH_LUT_OFFSET) */
#define PCIE_SWITCH_LUT_MAGIC           0x5053574CU /* "PSWL" */
#define PCIE_SWITCH_LUT_VERSION         0x00010000U /* v1.0 */

#define PCIE_SWITCH_LUT_REG_MAGIC       0x0000U
#define PCIE_SWITCH_LUT_REG_VERSION     0x0004U
#define PCIE_SWITCH_LUT_REG_NUM_ST      0x0008U
#define PCIE_SWITCH_LUT_REG_PORTS_ST    0x000CU
#define PCIE_SWITCH_LUT_REG_TOTAL_PORTS 0x0010U
#define PCIE_SWITCH_LUT_REG_CLR_PORT    0x0020U
#define PCIE_SWITCH_LUT_REG_CLR_DOMAIN  0x0024U
#define PCIE_SWITCH_LUT_REG_CLR_ALL     0x0028U

/* LUT clear control bitfields (for CLR_PORT / CLR_DOMAIN / CLR_ALL) */
#define PCIE_SWITCH_LUT_CLR_ID_MASK     0xFFU
#define PCIE_SWITCH_LUT_CLR_ALL_TRIG    (1U << 0)
#define PCIE_SWITCH_LUT_CLR_CTRL        (1U << 8)
#define PCIE_SWITCH_LUT_CLR_DSP_ONLY    (1U << 9)

/* Per-domain LUT control registers: 0x0400 + domain * 4 (0x0400..0x07FF) */
#define PCIE_SWITCH_LUT_DOMAIN_BASE     0x0400U
#define PCIE_SWITCH_LUT_DOMAIN_STRIDE   0x0004U
#define PCIE_SWITCH_LUT_DOMAIN_CRS_EN   (1U << 0)

#define PCIE_SWITCH_LUT_ENTRY_BASE      0x1000U
#define PCIE_SWITCH_LUT_ENTRY_STRIDE    0x0040U

/* Per-port LUT entry register offsets */
#define PCIE_SWITCH_LUT_OFF_CTRL        0x00U
#define PCIE_SWITCH_LUT_OFF_BUS_NUM     0x04U
#define PCIE_SWITCH_LUT_OFF_IO_WIN      0x08U
#define PCIE_SWITCH_LUT_OFF_IO_UPPER    0x0CU
#define PCIE_SWITCH_LUT_OFF_MEM_WIN     0x10U
#define PCIE_SWITCH_LUT_OFF_PREF_WIN    0x14U
#define PCIE_SWITCH_LUT_OFF_PREF_BASE_U 0x18U
#define PCIE_SWITCH_LUT_OFF_PREF_LIM_U  0x1CU

/* PCIE_SWITCH_LUT_OFF_CTRL bitfields */
#define PCIE_SWITCH_LUT_CTRL_ENABLE     (1U << 0)
#define PCIE_SWITCH_LUT_CTRL_TYPE_USP   (1U << 1)
#define PCIE_SWITCH_LUT_CTRL_DOMAIN_SHIFT 8U
#define PCIE_SWITCH_LUT_CTRL_DOMAIN_MASK  0xFFU
#define PCIE_SWITCH_LUT_CTRL_DEV_SHIFT    16U
#define PCIE_SWITCH_LUT_CTRL_DEV_MASK     0x1FU

/* Default PCI IDs for Switch Ports */
#define PCIE_SWITCH_DEFAULT_VENDOR_ID   0x1b36U
#define PCIE_SWITCH_DEFAULT_USP_DID     0x5357U /* "SW" */
#define PCIE_SWITCH_DEFAULT_DSP_DID     0x5358U
#define PCIE_SWITCH_DEFAULT_REVISION    0x01U

/* QOM Type Names */
#define TYPE_PCIE_SWITCH                "pcie-switch"
#define TYPE_PCIE_SWITCH_BUS            "pcie-switch-bus"
#define TYPE_PCIE_SWITCH_DEVICE         "pcie-switch-device"
#define TYPE_PCIE_SWITCH_LUT            "pcie-switch-lut"
#define TYPE_PCIE_SWITCH_STATION        "pcie-switch-station"
#define TYPE_PCIE_SWITCH_PORT           "pcie-switch-port"
#define TYPE_PCIE_SWITCH_PCI_HOST       "pcie-switch-pci-host"

OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchState, PCIE_SWITCH)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchBus, PCIE_SWITCH_BUS)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchDevice, PCIE_SWITCH_DEVICE)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchLutState, PCIE_SWITCH_LUT)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchStationState, PCIE_SWITCH_STATION)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchPortState, PCIE_SWITCH_PORT)
OBJECT_DECLARE_SIMPLE_TYPE(PcieSwitchPciHostState, PCIE_SWITCH_PCI_HOST)

typedef enum PcieSwitchPortType {
    PCIE_SWITCH_PORT_DSP = 0,
    PCIE_SWITCH_PORT_USP = 1,
} PcieSwitchPortType;

typedef struct PcieSwitchLutEntry {
    /* Static / Switch-CPU configurable port identity */
    bool enable;
    PcieSwitchPortType type;
    uint8_t domain;
    uint8_t dev_num; /* 0..31 */

    /* Enumeration-driven routing & window state (synced on CfgWr) */
    uint8_t primary_bus;
    uint8_t secondary_bus;
    uint8_t subordinate_bus;
    uint8_t io_base;
    uint8_t io_limit;
    uint16_t io_base_upper16;
    uint16_t io_limit_upper16;
    uint16_t mem_base;
    uint16_t mem_limit;
    uint16_t pref_base;
    uint16_t pref_limit;
    uint32_t pref_base_upper32;
    uint32_t pref_limit_upper32;
} PcieSwitchLutEntry;

struct PcieSwitchBus {
    BusState parent_obj;
    PcieSwitchState *sw;
};

struct PcieSwitchDevice {
    DeviceState parent_obj;
    PcieSwitchState *sw;
};

struct PcieSwitchLutState {
    PcieSwitchDevice parent_obj;

    uint32_t num_stations;
    uint32_t total_ports;

    MemoryRegion mmio;
    uint32_t domain_ctrl[PCIE_SWITCH_MAX_DOMAINS];
    PcieSwitchLutEntry entries[PCIE_SWITCH_MAX_PORTS];
    PcieSwitchLutEntry reset_entries[PCIE_SWITCH_MAX_PORTS];
};

struct PcieSwitchPortState {
    PCIEPort parent_obj;

    PcieSwitchState *sw;
    uint32_t station_id;
    uint32_t port_id;
    uint16_t vendor_id;
    uint16_t usp_device_id;
    uint16_t dsp_device_id;
    uint8_t revision;
    char *bus_name_buf;
    bool in_hot_reset;
    bool crs_enable;
};

struct PcieSwitchPciHostState {
    PCIHostState parent_obj;

    MemoryRegion pci_mem;
    MemoryRegion pci_io;
    char *bus_name_buf;
};

struct PcieSwitchStationState {
    PcieSwitchDevice parent_obj;

    uint32_t station_id;
    MemoryRegion mmio;
    PcieSwitchPciHostState *pci_host;
    PcieSwitchPortState *ports[PCIE_SWITCH_PORTS_PER_STATION];
};

struct PcieSwitchState {
    SysBusDevice parent_obj;

    /* Properties */
    char *config_path;
    uint32_t num_stations;
    uint64_t mmio_base;
    uint16_t vendor_id;
    uint16_t usp_device_id;
    uint16_t dsp_device_id;

    /* Switch internal management bus & unified MMIO container */
    PcieSwitchBus switch_bus;
    MemoryRegion csr_mr;

    /* Child hardware modules attached to switch_bus */
    PcieSwitchLutState *lut;
    PcieSwitchStationState *stations[PCIE_SWITCH_MAX_STATIONS];
};

static inline uint32_t pcie_switch_port_index(uint32_t station, uint32_t port)
{
    return station * PCIE_SWITCH_PORTS_PER_STATION + port;
}

/* Lookup Table APIs */
void pcie_switch_lut_set_initial_entry(PcieSwitchLutState *lut,
                                       uint32_t station, uint32_t port,
                                       const PcieSwitchLutEntry *entry);
const PcieSwitchLutEntry *pcie_switch_lut_get_entry(
    const PcieSwitchLutState *lut, uint32_t station, uint32_t port);
bool pcie_switch_lut_domain_crs_enabled(const PcieSwitchLutState *lut,
                                        uint8_t domain);
void pcie_switch_lut_sync_from_port(PcieSwitchLutState *lut,
                                    uint32_t station, uint32_t port,
                                    PCIDevice *dev);
void pcie_switch_lut_sync_from_port_range(PcieSwitchLutState *lut,
                                          uint32_t station, uint32_t port,
                                          PCIDevice *dev,
                                          uint32_t address, int len);

/* Station & Port APIs */
PcieSwitchPortState *pcie_switch_get_port(PcieSwitchState *sw,
                                          uint32_t station, uint32_t port);
void pcie_switch_port_set_type(PcieSwitchPortState *port,
                               PcieSwitchPortType type);
void pcie_switch_port_sync_from_lut(PcieSwitchPortState *port,
                                    const PcieSwitchLutEntry *entry);

/* Non-sticky Hot Reset APIs */
void pcie_switch_hot_reset_device(PCIDevice *dev);
void pcie_switch_hot_reset_bus(PCIBus *bus);
void pcie_switch_hot_reset_domain(PcieSwitchState *sw, uint8_t domain,
                                  bool include_usp);
void pcie_switch_hot_reset_ingress(PcieSwitchState *sw,
                                   uint32_t in_station, uint32_t in_port);

/* LUT-driven CFG routing entry points (used by pcie-remote-switch) */
bool pcie_switch_validate_port(const PcieSwitchState *sw,
                               uint32_t station, uint32_t port,
                               Error **errp);
uint8_t pcie_switch_cfg_read(PcieSwitchState *sw,
                             uint32_t in_station, uint32_t in_port,
                             uint8_t cfg_type, uint8_t bus, uint8_t devfn,
                             uint16_t offset, uint16_t req_limit,
                             uint8_t size, uint32_t *val_out);
uint8_t pcie_switch_cfg_write(PcieSwitchState *sw,
                              uint32_t in_station, uint32_t in_port,
                              uint8_t cfg_type, uint8_t bus, uint8_t devfn,
                              uint16_t offset, uint16_t req_limit,
                              uint32_t val, uint8_t size);

#endif /* HW_PCI_BRIDGE_PCIE_SWITCH_H */
