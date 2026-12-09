/*
 * QTest testcase for Cross-QEMU PCIe Remote Bridge (Phase 1: CFG & Enumeration)
 *
 * Spawns a Switch QEMU instance hosting a TI XIO3130 PCIe switch topology
 * (x3130-upstream -> 2x xio3130-downstream -> edu + pci-testdev) bridged via
 * pcie-remote-switch, and a Host QEMU instance (q35 + pcie-root-port +
 * pcie-remote-bridge), then verifies Host PCIe bus enumeration, BAR probing,
 * ECAM + CF8/CFC config space access, Secondary Bus Reset, and disconnect/
 * reconnect UR handling.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qapi/error.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qjson.h"
#include "hw/pci/pci_regs.h"
#include "hw/pci-host/q35.h"

#define ECAM_BASE               MCH_HOST_BRIDGE_PCIEXBAR_DEFAULT
#define RP_SLOT                 4
#define RP_DEVFN                (RP_SLOT << 3)

#define PCI_VENDOR_ID_TI        0x104c
#define PCI_DEVICE_ID_X3130_USP 0x8232
#define PCI_DEVICE_ID_X3130_DSP 0x8233
#define PCI_VENDOR_ID_QEMU_EDU  0x1234
#define PCI_DEVICE_ID_QEMU_EDU  0x11e8
#define PCI_VENDOR_ID_REDHAT_TD 0x1b36
#define PCI_DEVICE_ID_REDHAT_TD 0x0005

static uint64_t ecam_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off)
{
    return ECAM_BASE | ((uint64_t)bus << 20) | ((uint64_t)dev << 15) |
           ((uint64_t)fn << 12) | (off & 0xfff);
}

static uint32_t cf8_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    return 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
           ((uint32_t)fn << 8) | (off & 0xfc);
}

static uint32_t cf8_readl(QTestState *qts, uint8_t bus, uint8_t dev,
                          uint8_t fn, uint8_t off)
{
    qtest_outl(qts, 0xcf8, cf8_addr(bus, dev, fn, off));
    return qtest_inl(qts, 0xcfc);
}

static void cf8_writel(QTestState *qts, uint8_t bus, uint8_t dev,
                       uint8_t fn, uint8_t off, uint32_t val)
{
    qtest_outl(qts, 0xcf8, cf8_addr(bus, dev, fn, off));
    qtest_outl(qts, 0xcfc, val);
}

static uint8_t cf8_readb(QTestState *qts, uint8_t bus, uint8_t dev,
                         uint8_t fn, uint8_t off)
{
    qtest_outl(qts, 0xcf8, cf8_addr(bus, dev, fn, off));
    return qtest_inb(qts, 0xcfc + (off & 3));
}

static void cf8_writeb(QTestState *qts, uint8_t bus, uint8_t dev,
                       uint8_t fn, uint8_t off, uint8_t val)
{
    qtest_outl(qts, 0xcf8, cf8_addr(bus, dev, fn, off));
    qtest_outb(qts, 0xcfc + (off & 3), val);
}

static void q35_enable_ecam(QTestState *host)
{
    uint64_t pciexbar = ECAM_BASE | MCH_HOST_BRIDGE_PCIEXBAR_LENGTH_256M |
                        MCH_HOST_BRIDGE_PCIEXBAREN;

    cf8_writel(host, 0, 0, 0, MCH_HOST_BRIDGE_PCIEXBAR + 4,
               (uint32_t)(pciexbar >> 32));
    cf8_writel(host, 0, 0, 0, MCH_HOST_BRIDGE_PCIEXBAR,
               (uint32_t)pciexbar);
}

static void cfg_set_buses(QTestState *host, uint8_t bus, uint8_t dev,
                          uint8_t fn, uint8_t pri, uint8_t sec, uint8_t sub)
{
    uint32_t val = (uint32_t)pri | ((uint32_t)sec << 8) |
                   ((uint32_t)sub << 16);

    qtest_writel(host, ecam_addr(bus, dev, fn, PCI_PRIMARY_BUS), val);
}

static QTestState *start_switch_qemu(const char *sock_path)
{
    return qtest_initf(
        "-M q35 "
        "-device x3130-upstream,id=usp0,bus=pcie.0,addr=0x4 "
        "-device xio3130-downstream,id=dsp0,bus=usp0,chassis=1,slot=0,addr=0x0 "
        "-device xio3130-downstream,id=dsp1,bus=usp0,chassis=1,slot=1,addr=0x1 "
        "-device edu,id=ep0,bus=dsp0,addr=0x0 "
        "-device pci-testdev,id=ep1,bus=dsp1,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,usp=usp0,"
        "transport=unix,path=%s,server=on",
        sock_path);
}

static QTestState *start_host_qemu(const char *sock_path, bool native_hp)
{
    return qtest_initf(
        "-M q35 %s"
        "-device pcie-root-port,id=rp0,bus=pcie.0,addr=0x%x,chassis=1,slot=1 "
        "-device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
        "transport=unix,path=%s,server=off",
        native_hp ? "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                  : "",
        RP_SLOT, sock_path);
}

static uint8_t find_pcie_cap(QTestState *host, uint8_t bus, uint8_t dev,
                             uint8_t fn)
{
    uint8_t ptr = qtest_readb(host,
                              ecam_addr(bus, dev, fn, PCI_CAPABILITY_LIST));
    int guard = 48;

    while (ptr && guard-- > 0) {
        uint8_t cap_id = qtest_readb(host, ecam_addr(bus, dev, fn, ptr));
        if (cap_id == PCI_CAP_ID_EXP) {
            return ptr;
        }
        ptr = qtest_readb(host, ecam_addr(bus, dev, fn, ptr + 1));
    }
    return 0;
}

static void test_enumeration_and_bar_probe(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-remote-XXXXXX", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "bridge.sock", NULL);
    QTestState *sw;
    QTestState *host;
    uint32_t id;
    uint32_t ext_cap;
    uint32_t bar_mask;
    uint8_t rp_exp;
    uint16_t lnksta;
    uint16_t sltsta;
    uint8_t hdr_type;

    g_assert_nonnull(tmpdir);

    sw = start_switch_qemu(sock_path);
    host = start_host_qemu(sock_path, true);
    q35_enable_ecam(host);

    /* Root Port must show Presence Detect and Link Active from the bridge */
    rp_exp = find_pcie_cap(host, 0, RP_SLOT, 0);
    g_assert_cmpuint(rp_exp, !=, 0);
    lnksta = qtest_readw(host,
                         ecam_addr(0, RP_SLOT, 0, rp_exp + PCI_EXP_LNKSTA));
    sltsta = qtest_readw(host,
                         ecam_addr(0, RP_SLOT, 0, rp_exp + PCI_EXP_SLTSTA));
    g_assert_true(sltsta & PCI_EXP_SLTSTA_PDS);
    g_assert_true(lnksta & PCI_EXP_LNKSTA_DLLLA);

    /* Before configuring rp0 bus window, bus 1 must return UR (0xFFFFFFFF) */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Step 1: Assign rp0 bus window [1..255] and probe Switch USP (Type 0) */
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 255);

    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_USP);

    /* Same USP must also be readable via legacy 0xCF8/0xCFC */
    g_assert_cmphex(cf8_readl(host, 1, 0, 0, PCI_VENDOR_ID), ==, id);

    /* Verify Header Type is PCI-to-PCI Bridge (0x01) */
    hdr_type = qtest_readb(host, ecam_addr(1, 0, 0, PCI_HEADER_TYPE));
    g_assert_cmphex(hdr_type & 0x7f, ==, PCI_HEADER_TYPE_BRIDGE);

    /* Verify 4KB PCIe Extended Config Space (AER cap at 0x100) on Switch USP */
    ext_cap = qtest_readl(host, ecam_addr(1, 0, 0, 0x100));
    g_assert_cmphex(ext_cap & 0xffff, ==, PCI_EXT_CAP_ID_ERR);

    /* Non-zero device or non-zero function on Type 0 link must return UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 1, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Before configuring USP bus window, bus 2 must return UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Step 2: Assign USP bus window [2..255] and probe DSPs (Type 1) */
    cfg_set_buses(host, 1, 0, 0, 1, 2, 255);

    id = qtest_readl(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_DSP);
    ext_cap = qtest_readl(host, ecam_addr(2, 0, 0, 0x100));
    g_assert_cmphex(ext_cap & 0xffff, ==, PCI_EXT_CAP_ID_ERR);

    id = qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_DSP);

    /* Empty slot on switch internal bus returns UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Step 3: Configure DSP0 -> bus 3, DSP1 -> bus 4, and narrow windows */
    cfg_set_buses(host, 2, 0, 0, 2, 3, 3);
    cfg_set_buses(host, 2, 1, 0, 2, 4, 4);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 4);
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 4);

    /* Probe EP0 (edu) on bus 3 */
    id = qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_QEMU_EDU);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_QEMU_EDU);
    g_assert_cmphex(cf8_readl(host, 3, 0, 0, PCI_VENDOR_ID), ==, id);

    /* Probe EP1 (pci-testdev) on bus 4 */
    id = qtest_readl(host, ecam_addr(4, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_REDHAT_TD);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_REDHAT_TD);

    /* Non-existent slots/funcs and out-of-range bus 5 return UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 1, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(5, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Conventional PCI device (edu) returns 0xFFFFFFFF at ext offset 0x100 */
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, 0x100)),
                    ==, 0xffffffffU);

    /* Step 4: BAR size probing on EP0 (edu: 1 MiB 32-bit MEM BAR0) */
    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xffffffffU);
    bar_mask = qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0));
    g_assert_cmphex(bar_mask, ==, 0xfff00000U);

    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xfe000000U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0xfe000000U);

    /* BAR size probing on EP1 (pci-testdev: BAR0 MEM, BAR1 IO) */
    qtest_writel(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0), 0xffffffffU);
    bar_mask = qtest_readl(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0));
    g_assert_cmphex(bar_mask & PCI_BASE_ADDRESS_SPACE, ==,
                    PCI_BASE_ADDRESS_SPACE_MEMORY);
    g_assert_cmphex(bar_mask & PCI_BASE_ADDRESS_MEM_MASK, !=, 0);

    qtest_writel(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_1), 0xffffffffU);
    bar_mask = qtest_readl(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_1));
    g_assert_cmphex(bar_mask & PCI_BASE_ADDRESS_SPACE, ==,
                    PCI_BASE_ADDRESS_SPACE_IO);

    /* Step 5: Verify 1-byte and 2-byte config writes/reads */
    qtest_writeb(host, ecam_addr(3, 0, 0, PCI_CACHE_LINE_SIZE), 0x10);
    g_assert_cmphex(qtest_readb(host, ecam_addr(3, 0, 0, PCI_CACHE_LINE_SIZE)),
                    ==, 0x10);
    cf8_writeb(host, 3, 0, 0, PCI_CACHE_LINE_SIZE, 0x20);
    g_assert_cmphex(cf8_readb(host, 3, 0, 0, PCI_CACHE_LINE_SIZE), ==, 0x20);

    qtest_writew(host, ecam_addr(3, 0, 0, PCI_COMMAND),
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    g_assert_cmphex(qtest_readw(host, ecam_addr(3, 0, 0, PCI_COMMAND)) &
                    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER),
                    ==, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    qtest_quit(host);
    qtest_quit(sw);
    rmdir(tmpdir);
}

static void test_secondary_bus_reset(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-remote-sbr-XXXXXX", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "bridge.sock", NULL);
    QTestState *sw;
    QTestState *host;
    uint16_t bctl;

    sw = start_switch_qemu(sock_path);
    host = start_host_qemu(sock_path, false);
    q35_enable_ecam(host);

    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 4);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 4);

    /* Accessible before SBR */
    g_assert_cmphex(qtest_readw(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(qtest_readw(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID)),
                    ==, PCI_VENDOR_ID_TI);

    /* Assert Secondary Bus Reset on Root Port: must return UR, never leak */
    bctl = qtest_readw(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);

    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(cf8_readl(host, 1, 0, 0, PCI_VENDOR_ID), ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Release SBR: Switch USP must be reachable again */
    qtest_writew(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL), bctl);
    g_assert_cmphex(qtest_readw(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, PCI_VENDOR_ID_TI);

    qtest_quit(host);
    qtest_quit(sw);
    rmdir(tmpdir);
}

static void test_disconnect_and_reconnect(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-remote-link-XXXXXX", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "bridge.sock", NULL);
    QTestState *host;
    QTestState *sw;
    uint32_t id;

    /* Start Host BEFORE Switch is running: must cleanly return UR */
    host = start_host_qemu(sock_path, false);
    q35_enable_ecam(host);
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 4);

    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Start Switch: Host lazily connects and discovers Switch USP */
    sw = start_switch_qemu(sock_path);
    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_USP);

    /* Stop Switch: Host detects link down and returns UR without crashing */
    qtest_quit(sw);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Restart Switch: Host reconnects automatically */
    sw = start_switch_qemu(sock_path);
    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_USP);

    qtest_quit(host);
    qtest_quit(sw);
    rmdir(tmpdir);
}

static void test_custom_switch_usp(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-remote-usp-XXXXXX", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "bridge.sock", NULL);
    QTestState *sw;
    QTestState *host;
    uint32_t id;
    uint32_t ext_cap;
    uint32_t bar0_mask;
    uint8_t exp_cap;
    uint16_t exp_flags;
    uint8_t hdr_type;

    g_assert_nonnull(tmpdir);

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch-usp,id=usp0,bus=pcie.0,addr=0x4,"
        "vendor-id=0x1b36,device-id=0x5357,bar0-size=65536 "
        "-device xio3130-downstream,id=dsp0,bus=usp0,chassis=1,slot=0,addr=0x0 "
        "-device edu,id=ep0,bus=dsp0,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,usp=usp0,"
        "transport=unix,path=%s,server=on",
        sock_path);
    host = start_host_qemu(sock_path, true);
    q35_enable_ecam(host);

    /* Configure Host Root Port window [1..255] and enumerate custom USP */
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 255);

    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, 0x1b36);
    g_assert_cmphex(id >> 16, ==, 0x5357);

    /* Verify Type 1 bridge header and PCIe Upstream Port capability */
    hdr_type = qtest_readb(host, ecam_addr(1, 0, 0, PCI_HEADER_TYPE));
    g_assert_cmphex(hdr_type & 0x7f, ==, PCI_HEADER_TYPE_BRIDGE);

    exp_cap = find_pcie_cap(host, 1, 0, 0);
    g_assert_cmpuint(exp_cap, !=, 0);
    exp_flags = qtest_readw(host, ecam_addr(1, 0, 0, exp_cap + PCI_EXP_FLAGS));
    g_assert_cmphex((exp_flags & PCI_EXP_FLAGS_TYPE) >> 4, ==,
                    PCI_EXP_TYPE_UPSTREAM);

    /* Verify AER Extended Cap at 0x100 */
    ext_cap = qtest_readl(host, ecam_addr(1, 0, 0, 0x100));
    g_assert_cmphex(ext_cap & 0xffff, ==, PCI_EXT_CAP_ID_ERR);

    /* Verify 64 KiB CSR BAR0 probing on the custom USP */
    qtest_writel(host, ecam_addr(1, 0, 0, PCI_BASE_ADDRESS_0), 0xffffffffU);
    bar0_mask = qtest_readl(host, ecam_addr(1, 0, 0, PCI_BASE_ADDRESS_0));
    g_assert_cmphex(bar0_mask, ==, 0xffff0000U);

    /* Enumerate downstream DSP and EP behind the custom USP */
    cfg_set_buses(host, 1, 0, 0, 1, 2, 255);
    id = qtest_readl(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_TI);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_X3130_DSP);

    cfg_set_buses(host, 2, 0, 0, 2, 3, 3);
    id = qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_QEMU_EDU);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_QEMU_EDU);

    qtest_quit(host);
    qtest_quit(sw);
    rmdir(tmpdir);
}

/* Switch MMIO layout constants (matching pcie_switch.h) */
#define SW_MMIO_BASE            UINT64_C(0xf0000000)
#define SW_LUT_MAGIC            0x5053574CU
#define SW_LUT_VERSION          0x00010000U
#define SW_LUT_REG_MAGIC        0x0000U
#define SW_LUT_REG_VERSION      0x0004U
#define SW_LUT_REG_NUM_ST       0x0008U
#define SW_LUT_REG_PORTS_ST     0x000CU
#define SW_LUT_REG_TOTAL_PORTS  0x0010U
#define SW_LUT_REG_CLR_PORT     0x0020U
#define SW_LUT_REG_CLR_DOMAIN   0x0024U
#define SW_LUT_REG_CLR_ALL      0x0028U
#define SW_LUT_CLR_ALL_TRIG     (1U << 0)
#define SW_LUT_CLR_CTRL         (1U << 8)
#define SW_LUT_CLR_DSP_ONLY     (1U << 9)
#define SW_LUT_DOMAIN_BASE      0x0400U
#define SW_LUT_DOMAIN_STRIDE    0x0004U
#define SW_LUT_DOMAIN_CRS_EN    (1U << 0)
#define SW_LUT_ENTRY_BASE       0x1000U
#define SW_LUT_ENTRY_STRIDE     0x0040U
#define SW_LUT_OFF_CTRL         0x00U
#define SW_LUT_OFF_BUS_NUM      0x04U
#define SW_LUT_OFF_IO_WIN       0x08U
#define SW_LUT_OFF_IO_UPPER     0x0CU
#define SW_LUT_OFF_MEM_WIN      0x10U
#define SW_LUT_OFF_PREF_WIN     0x14U
#define SW_LUT_OFF_PREF_BASE_U  0x18U
#define SW_LUT_OFF_PREF_LIM_U   0x1CU
#define SW_LUT_CTRL_ENABLE      (1U << 0)
#define SW_LUT_CTRL_TYPE_USP    (1U << 1)
#define SW_LUT_CTRL_DOMAIN(d)   (((uint32_t)(d) & 0xffU) << 8)
#define SW_LUT_CTRL_DEV(dev)    (((uint32_t)(dev) & 0x1fU) << 16)
#define SW_STATIONS_OFFSET      0x10000ULL
#define SW_STATION_STRIDE       0x4000ULL
#define SW_PORT_CFG_STRIDE      0x1000ULL
#define SW_PORT_REG_CRS_CTRL    0x0200U
#define SW_PORT_CRS_EN          (1U << 0)
#define EDU_VENDOR_DEVICE_ID \
    ((PCI_DEVICE_ID_QEMU_EDU << 16) | PCI_VENDOR_ID_QEMU_EDU)

static uint64_t sw_lut_domain_ctrl_addr(uint8_t domain)
{
    return SW_MMIO_BASE + SW_LUT_DOMAIN_BASE +
           (uint64_t)domain * SW_LUT_DOMAIN_STRIDE;
}

static uint64_t sw_lut_entry_addr(uint32_t st, uint32_t pt, uint32_t off)
{
    uint32_t idx = st * 4U + pt;

    return SW_MMIO_BASE + SW_LUT_ENTRY_BASE +
           (uint64_t)idx * SW_LUT_ENTRY_STRIDE + off;
}

static uint64_t sw_station_cfg_addr(uint32_t st, uint32_t pt, uint32_t off)
{
    return SW_MMIO_BASE + SW_STATIONS_OFFSET +
           (uint64_t)st * SW_STATION_STRIDE +
           (uint64_t)pt * SW_PORT_CFG_STRIDE + off;
}

static void write_text_file(const char *path, const char *content)
{
    gboolean ok = g_file_set_contents(path, content, -1, NULL);

    g_assert_true(ok);
}

static void test_switch_bus_and_lut_mmio(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-sw-mmio-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw.json", NULL);
    g_autofree char *cfg_max = g_build_filename(tmpdir, "sw_max.json", NULL);
    QTestState *sw;
    uint32_t val;
    uint16_t exp_flags;

    g_assert_nonnull(tmpdir);

    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 3,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 3},\n"
        "    {\"station\": 1, \"port\": 2, \"enable\": true, \"domain\": 2,"
        "     \"type\": \"usp\", \"dev_num\": 0}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64,
        cfg_path, SW_MMIO_BASE);

    /* Verify Lookup Table global registers via Switch CPU MMIO */
    g_assert_cmphex(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_MAGIC),
                    ==, SW_LUT_MAGIC);
    g_assert_cmphex(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_VERSION),
                    ==, SW_LUT_VERSION);
    g_assert_cmpuint(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_NUM_ST), ==, 3);
    g_assert_cmpuint(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_PORTS_ST),
                     ==, 4);
    g_assert_cmpuint(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_TOTAL_PORTS),
                     ==, 12);

    /* Verify initial per-port LUT CTRL values */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0, SW_LUT_OFF_CTRL)),
                    ==, SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_TYPE_USP |
                        SW_LUT_CTRL_DOMAIN(0) | SW_LUT_CTRL_DEV(0));
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1, SW_LUT_OFF_CTRL)),
                    ==, SW_LUT_CTRL_ENABLE |
                        SW_LUT_CTRL_DOMAIN(0) | SW_LUT_CTRL_DEV(3));
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 2, SW_LUT_OFF_CTRL)),
                    ==, SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_TYPE_USP |
                        SW_LUT_CTRL_DOMAIN(2) | SW_LUT_CTRL_DEV(0));
    /* Unspecified ports default to disabled */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(2, 3, SW_LUT_OFF_CTRL)),
                    ==, 0);

    /* Verify Switch CPU access to Station Port PCIe Config Space */
    val = qtest_readl(sw, sw_station_cfg_addr(0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(val & 0xffff, ==, 0x1b36);
    g_assert_cmphex(val >> 16, ==, 0x5357); /* USP DID */
    exp_flags = qtest_readw(sw,
                            sw_station_cfg_addr(0, 0, 0x70 + PCI_EXP_FLAGS));
    g_assert_cmphex((exp_flags & PCI_EXP_FLAGS_TYPE) >> 4, ==,
                    PCI_EXP_TYPE_UPSTREAM);
    g_assert_cmphex(qtest_readl(sw, sw_station_cfg_addr(0, 0, 0x100)) & 0xffff,
                    ==, PCI_EXT_CAP_ID_ERR);

    val = qtest_readl(sw, sw_station_cfg_addr(0, 1, PCI_VENDOR_ID));
    g_assert_cmphex(val & 0xffff, ==, 0x1b36);
    g_assert_cmphex(val >> 16, ==, 0x5358); /* DSP DID */
    exp_flags = qtest_readw(sw,
                            sw_station_cfg_addr(0, 1, 0x70 + PCI_EXP_FLAGS));
    g_assert_cmphex((exp_flags & PCI_EXP_FLAGS_TYPE) >> 4, ==,
                    PCI_EXP_TYPE_DOWNSTREAM);

    /* Dynamic Switch CPU write to LUT CTRL updates Port PCIe Cap & DID */
    qtest_writel(sw, sw_lut_entry_addr(2, 3, SW_LUT_OFF_CTRL),
                 SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_TYPE_USP |
                 SW_LUT_CTRL_DOMAIN(5) | SW_LUT_CTRL_DEV(0));
    val = qtest_readl(sw, sw_station_cfg_addr(2, 3, PCI_VENDOR_ID));
    g_assert_cmphex(val >> 16, ==, 0x5357);
    exp_flags = qtest_readw(sw,
                            sw_station_cfg_addr(2, 3, 0x70 + PCI_EXP_FLAGS));
    g_assert_cmphex((exp_flags & PCI_EXP_FLAGS_TYPE) >> 4, ==,
                    PCI_EXP_TYPE_UPSTREAM);

    /* Writing Station config space mirrors bus & window registers into LUT */
    qtest_writel(sw, sw_station_cfg_addr(0, 1, PCI_PRIMARY_BUS),
                 0x00090402U); /* pri=2, sec=4, sub=9 */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00090402U);
    qtest_writel(sw, sw_station_cfg_addr(0, 1, PCI_MEMORY_BASE), 0xdfe0d000U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_MEM_WIN)),
                    ==, 0xdfe0d000U);

    qtest_quit(sw);

    /* Verify maximum capacity: 20 stations x 4 ports = 80 ports */
    write_text_file(
        cfg_max,
        "{\"num_stations\": 20, \"ports_per_station\": 4, \"ports\": []}\n");
    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=swmax,config=%s,mmio-base=0x%" PRIx64,
        cfg_max, SW_MMIO_BASE);
    g_assert_cmpuint(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_NUM_ST), ==, 20);
    g_assert_cmpuint(qtest_readl(sw, SW_MMIO_BASE + SW_LUT_REG_TOTAL_PORTS),
                     ==, 80);
    val = qtest_readl(sw, sw_station_cfg_addr(19, 3, PCI_VENDOR_ID));
    g_assert_cmphex(val & 0xffff, ==, 0x1b36);
    g_assert_cmphex(val >> 16, ==, 0x5358);

    qtest_quit(sw);
    unlink(cfg_path);
    unlink(cfg_max);
    rmdir(tmpdir);
}

static void test_switch_lut_routing_and_enum(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-sw-lut-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw.json", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "usp0.sock", NULL);
    QTestState *sw;
    QTestState *host;
    uint32_t id;
    uint32_t bar_mask;
    uint32_t pref_win;

    g_assert_nonnull(tmpdir);

    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 2,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true,  \"domain\": 0,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true,  \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 2},\n"
        "    {\"station\": 0, \"port\": 2, \"enable\": true,  \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 5},\n"
        "    {\"station\": 0, \"port\": 3, \"enable\": false, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 3}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64 " "
        "-device edu,id=ep0,bus=sw0.s0.p1,addr=0x0 "
        "-device pci-testdev,id=ep1,bus=sw0.s0.p2,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,"
        "transport=unix,path=%s,server=on",
        cfg_path, SW_MMIO_BASE, sock_path);
    host = start_host_qemu(sock_path, true);
    q35_enable_ecam(host);

    /* Configure Host Root Port window [1..255] and probe Switch USP */
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 255);
    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, 0x1b36);
    g_assert_cmphex(id >> 16, ==, 0x5357);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Program USP bus numbers and base/limit windows via Host CfgWr */
    cfg_set_buses(host, 1, 0, 0, 1, 2, 255);
    qtest_writeb(host, ecam_addr(1, 0, 0, PCI_IO_BASE), 0x20);
    qtest_writeb(host, ecam_addr(1, 0, 0, PCI_IO_LIMIT), 0x40);
    qtest_writel(host, ecam_addr(1, 0, 0, PCI_MEMORY_BASE), 0xefe0e000U);
    qtest_writel(host, ecam_addr(1, 0, 0, PCI_PREF_MEMORY_BASE), 0xffe0f000U);
    qtest_writel(host, ecam_addr(1, 0, 0, PCI_PREF_BASE_UPPER32), 0x00000001U);
    qtest_writel(host, ecam_addr(1, 0, 0, PCI_PREF_LIMIT_UPPER32), 0x00000002U);

    /* Switch CPU inspects LUT via MMIO: USP bus & base/limit must be synced */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00ff0201U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0, SW_LUT_OFF_IO_WIN))
                    & 0xf0f0U, ==, 0x4020U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_MEM_WIN)),
                    ==, 0xefe0e000U);
    pref_win = qtest_readl(sw, sw_lut_entry_addr(0, 0, SW_LUT_OFF_PREF_WIN));
    g_assert_cmphex(pref_win & 0xfff0fff0U, ==, 0xffe0f000U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_PREF_BASE_U)),
                    ==, 0x00000001U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_PREF_LIM_U)),
                    ==, 0x00000002U);

    /* Bus 2 (USP secondary): only enabled same-domain DSP dev_nums hit */
    id = qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, 0x1b36);
    g_assert_cmphex(id >> 16, ==, 0x5358);

    id = qtest_readl(host, ecam_addr(2, 5, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, 0x1b36);
    g_assert_cmphex(id >> 16, ==, 0x5358);

    /* Non-matching dev_num and disabled DSP (dev_num=3) must return UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 3, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 4, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Program DSPs -> buses 3 and 4, narrow USP window -> [2..4] */
    cfg_set_buses(host, 2, 2, 0, 2, 3, 3);
    qtest_writel(host, ecam_addr(2, 2, 0, PCI_MEMORY_BASE), 0xe1f0e000U);
    cfg_set_buses(host, 2, 5, 0, 2, 4, 4);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 4);
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 4);

    /* Verify LUT synced DSP bus numbers and mem window */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00030302U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_MEM_WIN)),
                    ==, 0xe1f0e000U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 2,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00040402U);

    /* Probe downstream endpoints behind DSPs */
    id = qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_QEMU_EDU);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_QEMU_EDU);
    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xffffffffU);
    bar_mask = qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0));
    g_assert_cmphex(bar_mask, ==, 0xfff00000U);

    id = qtest_readl(host, ecam_addr(4, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id & 0xffff, ==, PCI_VENDOR_ID_REDHAT_TD);
    g_assert_cmphex(id >> 16, ==, PCI_DEVICE_ID_REDHAT_TD);
    g_assert_cmphex(qtest_readl(host, ecam_addr(5, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Dynamic Switch CPU LUT updates immediately change CFG routing */
    /* 1) Disable s0.p1 -> both DSP (02:02.0) and its EP (03:00.0) return UR */
    qtest_writel(sw, sw_lut_entry_addr(0, 1, SW_LUT_OFF_CTRL),
                 SW_LUT_CTRL_DOMAIN(0) | SW_LUT_CTRL_DEV(2));
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* 2) Re-enable s0.p1 with new dev_num=7 -> old dev=2 UR, new dev=7 hits */
    qtest_writel(sw, sw_lut_entry_addr(0, 1, SW_LUT_OFF_CTRL),
                 SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_DOMAIN(0) |
                 SW_LUT_CTRL_DEV(7));
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 7, 0, PCI_VENDOR_ID)),
                    ==, (0x5358U << 16) | 0x1b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);

    /* 3) Change ingress port s0.p0 from USP to DSP -> CFG rejected with UR */
    qtest_writel(sw, sw_lut_entry_addr(0, 0, SW_LUT_OFF_CTRL),
                 SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_DOMAIN(0) |
                 SW_LUT_CTRL_DEV(0));
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 5, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    qtest_quit(host);
    qtest_quit(sw);
    unlink(cfg_path);
    rmdir(tmpdir);
}

static void test_switch_multi_usp_domains(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-sw-multi-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw_multi.json", NULL);
    g_autofree char *sock0 = g_build_filename(tmpdir, "usp0.sock", NULL);
    g_autofree char *sock1 = g_build_filename(tmpdir, "usp1.sock", NULL);
    QTestState *sw;
    QTestState *host;
    QTestState *host_b;
    uint32_t id;

    g_assert_nonnull(tmpdir);

    /*
     * Single Switch with 2 stations and 2 independent domains:
     *   Domain 0: USP s0.p0 -> DSP s0.p1 (dev=1) -> edu
     *   Domain 1: USP s1.p0 -> DSP s1.p1 (dev=1) -> pci-testdev
     *                       -> DSP s1.p2 (dev=4) -> edu
     * Notice both domains use DSP dev_num=1 independently.
     */
    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 2,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 1},\n"
        "    {\"station\": 1, \"port\": 0, \"enable\": true, \"domain\": 1,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 1, \"port\": 1, \"enable\": true, \"domain\": 1,"
        "     \"type\": \"dsp\", \"dev_num\": 1},\n"
        "    {\"station\": 1, \"port\": 2, \"enable\": true, \"domain\": 1,"
        "     \"type\": \"dsp\", \"dev_num\": 4}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64 " "
        "-device edu,id=ep_d0,bus=sw0.s0.p1,addr=0x0 "
        "-device pci-testdev,id=ep_d1a,bus=sw0.s1.p1,addr=0x0 "
        "-device edu,id=ep_d1b,bus=sw0.s1.p2,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,"
        "transport=unix,path=%s,server=on "
        "-object pcie-remote-switch,id=swbr1,switch=sw0,station=1,port=0,"
        "transport=unix,path=%s,server=on",
        cfg_path, SW_MMIO_BASE, sock0, sock1);

    /* Part A: Single Host QEMU connected to BOTH USPs via 2 Root Ports */
    host = qtest_initf(
        "-M q35 "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-device pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1 "
        "-device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
        "transport=unix,path=%s,server=off "
        "-device pcie-root-port,id=rp1,bus=pcie.0,addr=0x5,chassis=1,slot=2 "
        "-device pcie-remote-bridge,id=br1,bus=rp1,addr=0x0,"
        "transport=unix,path=%s,server=off",
        sock0, sock1);
    q35_enable_ecam(host);

    /* Enumerate Domain 0 on buses [1..3] via rp0 (slot 4) */
    cfg_set_buses(host, 0, 4, 0, 0, 1, 3);
    id = qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id, ==, (0x5357U << 16) | 0x1b36U);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 3);

    /* Domain 0 sees dev=1 (s0.p1), must NOT see Domain 1's dev=4 (s1.p2) */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, (0x5358U << 16) | 0x1b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 4, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    cfg_set_buses(host, 2, 1, 0, 2, 3, 3);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);

    /* Enumerate Domain 1 on buses [10..13] via rp1 (slot 5) */
    cfg_set_buses(host, 0, 5, 0, 0, 10, 13);
    id = qtest_readl(host, ecam_addr(10, 0, 0, PCI_VENDOR_ID));
    g_assert_cmphex(id, ==, (0x5357U << 16) | 0x1b36U);
    cfg_set_buses(host, 10, 0, 0, 10, 11, 13);

    g_assert_cmphex(qtest_readl(host, ecam_addr(11, 1, 0, PCI_VENDOR_ID)),
                    ==, (0x5358U << 16) | 0x1b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(11, 4, 0, PCI_VENDOR_ID)),
                    ==, (0x5358U << 16) | 0x1b36U);
    cfg_set_buses(host, 11, 1, 0, 11, 12, 12);
    cfg_set_buses(host, 11, 4, 0, 11, 13, 13);

    g_assert_cmphex(qtest_readl(host, ecam_addr(12, 0, 0, PCI_VENDOR_ID)),
                    ==, (PCI_DEVICE_ID_REDHAT_TD << 16) |
                        PCI_VENDOR_ID_REDHAT_TD);
    g_assert_cmphex(qtest_readl(host, ecam_addr(13, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);

    /* Verify Switch CPU LUT reflects BOTH domains simultaneously */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00030201U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x000d0b0aU);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x000c0c0bU);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 2,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x000d0d0bU);

    qtest_quit(host);

    /*
     * Part B: Two independent Host QEMUs connecting to Domain 0 and Domain 1
     * using IDENTICAL overlapping bus numbers [1..3] without conflict!
     */
    host = start_host_qemu(sock0, true);
    host_b = start_host_qemu(sock1, true);
    q35_enable_ecam(host);
    q35_enable_ecam(host_b);

    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 3);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 3);
    cfg_set_buses(host, 2, 1, 0, 2, 3, 3);

    cfg_set_buses(host_b, 0, RP_SLOT, 0, 0, 1, 4);
    cfg_set_buses(host_b, 1, 0, 0, 1, 2, 4);
    cfg_set_buses(host_b, 2, 1, 0, 2, 3, 3);
    cfg_set_buses(host_b, 2, 4, 0, 2, 4, 4);

    /* Host A bus 3 -> edu (Domain 0); Host B bus 3 -> pci-testdev (Domain 1) */
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);
    g_assert_cmphex(qtest_readl(host_b, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, (PCI_DEVICE_ID_REDHAT_TD << 16) |
                        PCI_VENDOR_ID_REDHAT_TD);
    g_assert_cmphex(qtest_readl(host_b, ecam_addr(4, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);

    qtest_quit(host);
    qtest_quit(host_b);
    qtest_quit(sw);
    unlink(cfg_path);
    rmdir(tmpdir);
}

static void test_bridge_packet_logging(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-sw-log-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw.json", NULL);
    g_autofree char *sock_path = g_build_filename(tmpdir, "usp0.sock", NULL);
    g_autofree char *host_log = g_build_filename(tmpdir, "host.log", NULL);
    g_autofree char *sw_log = g_build_filename(tmpdir, "sw.jsonl", NULL);
    g_autofree char *host_txt = NULL;
    g_autofree char *sw_txt = NULL;
    g_auto(GStrv) lines = NULL;
    QTestState *sw;
    QTestState *host;
    uint16_t bctl;
    int i;
    bool saw_sw_link_up = false;
    bool saw_sw_cfg_rd = false;
    bool saw_sw_cfg_wr = false;
    bool saw_sw_cpl_sc = false;
    bool saw_sw_cpl_ur = false;

    g_assert_nonnull(tmpdir);

    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 1,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 1}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 -trace pcie_remote_* "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64 " "
        "-device edu,id=ep0,bus=sw0.s0.p1,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,"
        "transport=unix,path=%s,server=on,"
        "log-file=%s,log-format=json",
        cfg_path, SW_MMIO_BASE, sock_path, sw_log);

    host = qtest_initf(
        "-M q35 -trace pcie_remote_* "
        "-device pcie-root-port,id=rp0,bus=pcie.0,addr=0x%x,chassis=1,slot=1 "
        "-device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
        "transport=unix,path=%s,server=off,"
        "log-file=%s,log-format=text",
        RP_SLOT, sock_path, host_log);
    q35_enable_ecam(host);

    /* Configure RP window and issue Type 0 CfgRd + CfgWr + local DROP */
    cfg_set_buses(host, 0, RP_SLOT, 0, 0, 1, 3);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, (0x5357U << 16) | 0x1b36U);
    /* Non-zero dev on Type 0 -> Host local DROP */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Program USP buses -> Type 1 CfgRd hit + LUT miss UR */
    cfg_set_buses(host, 1, 0, 0, 1, 2, 3);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, (0x5358U << 16) | 0x1b36U);
    /* Unmapped DSP dev=4 -> Switch returns CPL status=UR (lut-route-miss) */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 4, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Trigger Secondary Bus Reset -> Host local DROP (secondary-bus-reset) */
    bctl = qtest_readw(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    qtest_writew(host, ecam_addr(0, RP_SLOT, 0, PCI_BRIDGE_CONTROL), bctl);

    /* Quit Switch first, then probe Host to trigger LINK_DOWN & DROP */
    qtest_quit(sw);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    qtest_quit(host);

    /* Verify Host text log contents */
    g_assert_true(g_file_get_contents(host_log, &host_txt, NULL, NULL));
    g_assert_nonnull(strstr(host_txt, "[br0] LINK_UP path="));
    g_assert_nonnull(strstr(host_txt, "[br0] TX seq=1 CFG_RD type=T0 "
                                      "bdf=01:00.0 off=0x000 size=4 lim=4096"));
    g_assert_nonnull(strstr(host_txt, "[br0] RX seq=1 CPL status=SC "
                                      "data=0x53571b36 rtt="));
    g_assert_nonnull(strstr(host_txt, "[br0] DROP CFG_RD type=T0 bdf=01:01.0 "
                                      "off=0x000 size=4 "
                                      "reason=non-zero-dev-type0"));
    g_assert_nonnull(strstr(host_txt, "CFG_WR type=T0 bdf=01:00.0 off=0x018 "
                                      "size=4 lim=4096 data=0x00030201"));
    g_assert_nonnull(strstr(host_txt, "CPL status=UR data=0xffffffff"));
    g_assert_nonnull(strstr(host_txt, "reason=secondary-bus-reset"));
    g_assert_nonnull(strstr(host_txt, "[br0] LINK_DOWN path="));

    /* Verify Switch JSONL log: every non-empty line must be valid JSON */
    g_assert_true(g_file_get_contents(sw_log, &sw_txt, NULL, NULL));
    lines = g_strsplit(sw_txt, "\n", -1);
    for (i = 0; lines[i]; i++) {
        QObject *obj;
        QDict *d;
        const char *label;
        const char *event;
        const char *type;
        const char *status;
        const char *detail;

        if (!lines[i][0]) {
            continue;
        }
        obj = qobject_from_json(lines[i], &error_abort);
        d = qobject_to(QDict, obj);
        g_assert_nonnull(d);
        g_assert_true(qdict_haskey(d, "ts_us"));
        label = qdict_get_try_str(d, "label");
        g_assert_cmpstr(label, ==, "swbr0");

        event = qdict_get_try_str(d, "event");
        type = qdict_get_try_str(d, "type");
        status = qdict_get_try_str(d, "status");
        detail = qdict_get_try_str(d, "detail");

        if (g_strcmp0(event, "LINK_UP") == 0) {
            saw_sw_link_up = true;
        } else if (g_strcmp0(type, "CFG_RD") == 0) {
            saw_sw_cfg_rd = true;
        } else if (g_strcmp0(type, "CFG_WR") == 0) {
            saw_sw_cfg_wr = true;
        } else if (g_strcmp0(type, "CPL") == 0) {
            g_assert_true(qdict_haskey(d, "rtt_us"));
            if (g_strcmp0(status, "SC") == 0) {
                saw_sw_cpl_sc = true;
            } else if (g_strcmp0(status, "UR") == 0 &&
                       g_strcmp0(detail, "lut-route-miss") == 0) {
                saw_sw_cpl_ur = true;
            }
        }
        qobject_unref(obj);
    }

    g_assert_true(saw_sw_link_up);
    g_assert_true(saw_sw_cfg_rd);
    g_assert_true(saw_sw_cfg_wr);
    g_assert_true(saw_sw_cpl_sc);
    g_assert_true(saw_sw_cpl_ur);

    unlink(host_log);
    unlink(sw_log);
    unlink(cfg_path);
    rmdir(tmpdir);
}

static void program_port_sticky_and_nonsticky(QTestState *host,
                                              uint8_t bus, uint8_t dev)
{
    /* Non-sticky registers */
    qtest_writew(host, ecam_addr(bus, dev, 0, PCI_COMMAND),
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    qtest_writel(host, ecam_addr(bus, dev, 0, PCI_MEMORY_BASE), 0xefe0e000U);
    qtest_writew(host, ecam_addr(bus, dev, 0, 0x70 + PCI_EXP_DEVCTL),
                 PCI_EXP_DEVCTL_CERE | PCI_EXP_DEVCTL_URRE);
    qtest_writew(host, ecam_addr(bus, dev, 0, 0x70 + PCI_EXP_LNKCTL),
                 PCI_EXP_LNKCTL_CCC);
    qtest_writew(host, ecam_addr(bus, dev, 0, 0x70 + PCI_EXP_DEVCTL2),
                 PCI_EXP_DEVCTL2_ARI);

    /* Sticky registers (AER RWS + PCIe LNKCTL2 TLS) */
    qtest_writel(host, ecam_addr(bus, dev, 0, 0x100 + PCI_ERR_UNCOR_MASK),
                 0x00000010U);
    qtest_writel(host, ecam_addr(bus, dev, 0, 0x100 + PCI_ERR_UNCOR_SEVER),
                 0x00000020U);
    qtest_writel(host, ecam_addr(bus, dev, 0, 0x100 + PCI_ERR_COR_MASK),
                 0x00000040U);
    qtest_writel(host, ecam_addr(bus, dev, 0, 0x100 + PCI_ERR_CAP),
                 PCI_ERR_CAP_ECRC_GENE | PCI_ERR_CAP_ECRC_CHKE);
    qtest_writew(host, ecam_addr(bus, dev, 0, 0x70 + PCI_EXP_LNKCTL2), 0x0003U);
}

static void assert_port_nonsticky_reset_and_sticky_kept(QTestState *sw,
                                                        uint32_t st,
                                                        uint32_t pt)
{
    uint32_t bus_reg = qtest_readl(
        sw, sw_station_cfg_addr(st, pt, PCI_PRIMARY_BUS));
    uint32_t mem_win = qtest_readl(
        sw, sw_station_cfg_addr(st, pt, PCI_MEMORY_BASE));
    uint16_t cmd = qtest_readw(sw, sw_station_cfg_addr(st, pt, PCI_COMMAND));
    uint16_t devctl = qtest_readw(
        sw, sw_station_cfg_addr(st, pt, 0x70 + PCI_EXP_DEVCTL));
    uint16_t lnkctl = qtest_readw(
        sw, sw_station_cfg_addr(st, pt, 0x70 + PCI_EXP_LNKCTL));
    uint16_t devctl2 = qtest_readw(
        sw, sw_station_cfg_addr(st, pt, 0x70 + PCI_EXP_DEVCTL2));
    uint16_t lnkctl2 = qtest_readw(
        sw, sw_station_cfg_addr(st, pt, 0x70 + PCI_EXP_LNKCTL2));
    uint32_t errcap = qtest_readl(
        sw, sw_station_cfg_addr(st, pt, 0x100 + PCI_ERR_CAP));

    /* Non-sticky registers must be cleared */
    g_assert_cmphex(bus_reg & 0x00ffffffU, ==, 0);
    g_assert_cmphex(mem_win, ==, 0);
    g_assert_cmphex(cmd, ==, 0);
    g_assert_cmphex(devctl & (PCI_EXP_DEVCTL_CERE | PCI_EXP_DEVCTL_URRE),
                    ==, 0);
    g_assert_cmphex(lnkctl & PCI_EXP_LNKCTL_CCC, ==, 0);
    g_assert_cmphex(devctl2 & PCI_EXP_DEVCTL2_ARI, ==, 0);

    /* True PCIe Sticky registers must be preserved */
    g_assert_cmphex(
        qtest_readl(sw, sw_station_cfg_addr(st, pt,
                                            0x100 + PCI_ERR_UNCOR_MASK)),
        ==, 0x00000010U);
    g_assert_cmphex(
        qtest_readl(sw, sw_station_cfg_addr(st, pt,
                                            0x100 + PCI_ERR_UNCOR_SEVER)),
        ==, 0x00000020U);
    g_assert_cmphex(
        qtest_readl(sw, sw_station_cfg_addr(st, pt, 0x100 + PCI_ERR_COR_MASK)),
        ==, 0x00000040U);
    g_assert_cmphex(errcap & (PCI_ERR_CAP_ECRC_GENE | PCI_ERR_CAP_ECRC_CHKE),
                    ==, PCI_ERR_CAP_ECRC_GENE | PCI_ERR_CAP_ECRC_CHKE);
    g_assert_cmphex(lnkctl2 & PCI_EXP_LNKCTL2_TLS, ==, 0x0003U);
}

static void test_switch_hot_reset_and_lut_clear(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-sw-hotrst-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw.json", NULL);
    g_autofree char *sock0 = g_build_filename(tmpdir, "usp0.sock", NULL);
    g_autofree char *sock1 = g_build_filename(tmpdir, "usp1.sock", NULL);
    g_autofree char *host_log = g_build_filename(tmpdir, "host.log", NULL);
    g_autofree char *host_txt = NULL;
    QTestState *sw;
    QTestState *host;
    uint16_t bctl;

    g_assert_nonnull(tmpdir);

    /*
     * Domain 0: USP s0.p0 -> DSP0 s0.p1 (dev=1, edu), DSP1 s0.p2 (dev=2, td)
     * Domain 1: USP s1.p0 -> DSP  s1.p1 (dev=1, edu)
     */
    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 2,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 1},\n"
        "    {\"station\": 0, \"port\": 2, \"enable\": true, \"domain\": 0,"
        "     \"type\": \"dsp\", \"dev_num\": 2},\n"
        "    {\"station\": 1, \"port\": 0, \"enable\": true, \"domain\": 1,"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 1, \"port\": 1, \"enable\": true, \"domain\": 1,"
        "     \"type\": \"dsp\", \"dev_num\": 1}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64 " "
        "-device edu,id=ep0,bus=sw0.s0.p1,addr=0x0 "
        "-device pci-testdev,id=ep1,bus=sw0.s0.p2,addr=0x0 "
        "-device edu,id=ep_d1,bus=sw0.s1.p1,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,"
        "transport=unix,path=%s,server=on "
        "-object pcie-remote-switch,id=swbr1,switch=sw0,station=1,port=0,"
        "transport=unix,path=%s,server=on",
        cfg_path, SW_MMIO_BASE, sock0, sock1);

    host = qtest_initf(
        "-M q35 "
        "-device pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1 "
        "-device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
        "transport=unix,path=%s,server=off,log-file=%s,log-format=text "
        "-device pcie-root-port,id=rp1,bus=pcie.0,addr=0x5,chassis=1,slot=2 "
        "-device pcie-remote-bridge,id=br1,bus=rp1,addr=0x0,"
        "transport=unix,path=%s,server=off",
        sock0, host_log, sock1);
    q35_enable_ecam(host);

    /* Enumerate Domain 0 [1..4] and Domain 1 [10..12] */
    cfg_set_buses(host, 0, 4, 0, 0, 1, 4);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 4);
    cfg_set_buses(host, 2, 1, 0, 2, 3, 3);
    cfg_set_buses(host, 2, 2, 0, 2, 4, 4);

    cfg_set_buses(host, 0, 5, 0, 0, 10, 12);
    cfg_set_buses(host, 10, 0, 0, 10, 11, 12);
    cfg_set_buses(host, 11, 1, 0, 11, 12, 12);

    /* Program sticky & non-sticky regs on Domain 0 ports + EPs + Domain 1 */
    program_port_sticky_and_nonsticky(host, 1, 0);
    program_port_sticky_and_nonsticky(host, 2, 1);
    program_port_sticky_and_nonsticky(host, 2, 2);
    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xfe000000U);
    qtest_writew(host, ecam_addr(3, 0, 0, PCI_COMMAND),
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    qtest_writel(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0), 0xfd000000U);
    qtest_writew(host, ecam_addr(4, 0, 0, PCI_COMMAND), PCI_COMMAND_MEMORY);
    qtest_writel(host, ecam_addr(12, 0, 0, PCI_BASE_ADDRESS_0), 0xfc000000U);
    qtest_writew(host, ecam_addr(12, 0, 0, PCI_COMMAND), PCI_COMMAND_MEMORY);

    /*
     * Case 3: DSP0 SBR (02:01.0) -> resets only ep0; DSP0, DSP1, ep1 intact
     */
    bctl = qtest_readw(host, ecam_addr(2, 1, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(2, 1, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    qtest_writew(host, ecam_addr(2, 1, 0, PCI_BRIDGE_CONTROL), bctl);

    /* ep0 non-sticky regs reset */
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0);
    g_assert_cmphex(qtest_readw(host, ecam_addr(3, 0, 0, PCI_COMMAND)), ==, 0);
    /* DSP0 itself & sibling ep1 untouched */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_PRIMARY_BUS))
                    & 0x00ffffffU, ==, 0x00030302U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0xfd000000U);

    /* Re-program ep0 before USP SBR */
    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xfe000000U);
    qtest_writew(host, ecam_addr(3, 0, 0, PCI_COMMAND), PCI_COMMAND_MEMORY);

    /*
     * Case 2: USP0 SBR (01:00.0) -> resets same-domain DSP0/DSP1 + ep0/ep1;
     *         USP0 itself, Domain 1, and LUT remain intact!
     */
    bctl = qtest_readw(host, ecam_addr(1, 0, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(1, 0, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    qtest_writew(host, ecam_addr(1, 0, 0, PCI_BRIDGE_CONTROL), bctl);

    /* USP0 itself NOT reset */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_PRIMARY_BUS))
                    & 0x00ffffffU, ==, 0x00040201U);
    g_assert_cmphex(qtest_readw(host, ecam_addr(1, 0, 0, PCI_COMMAND)),
                    ==, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    /* Both same-domain DSPs: non-sticky reset, sticky preserved */
    assert_port_nonsticky_reset_and_sticky_kept(sw, 0, 1);
    assert_port_nonsticky_reset_and_sticky_kept(sw, 0, 2);
    /* LUT NOT reset -> bus 3/4 still routable to verify ep0/ep1 were reset */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00030302U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0);
    /* Domain 1 untouched */
    g_assert_cmphex(qtest_readl(host, ecam_addr(12, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0xfc000000U);

    /* Re-program DSP0/DSP1/ep0/ep1 before Root Port SBR */
    cfg_set_buses(host, 2, 1, 0, 2, 3, 3);
    cfg_set_buses(host, 2, 2, 0, 2, 4, 4);
    program_port_sticky_and_nonsticky(host, 2, 1);
    program_port_sticky_and_nonsticky(host, 2, 2);
    qtest_writel(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0), 0xfe000000U);
    qtest_writel(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0), 0xfd000000U);

    /*
     * Case 1: Root Port rp0 SBR (00:04.0) -> forwarded via RESET (HOT, no CPL)
     *         resets USP0 + same-domain DSP0/DSP1 + ep0/ep1 (non-sticky);
     *         Domain 1 and LUT remain intact!
     */
    bctl = qtest_readw(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);
    qtest_writew(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL), bctl);

    /* Ordered read on Host ensures Switch has processed posted RESET frame */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_PRIMARY_BUS))
                    & 0x00ffffffU, ==, 0);

    assert_port_nonsticky_reset_and_sticky_kept(sw, 0, 0);
    assert_port_nonsticky_reset_and_sticky_kept(sw, 0, 1);
    assert_port_nonsticky_reset_and_sticky_kept(sw, 0, 2);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0);
    /* Domain 1 completely unaffected */
    g_assert_cmphex(qtest_readl(host, ecam_addr(10, 0, 0, PCI_PRIMARY_BUS))
                    & 0x00ffffffU, ==, 0x000c0b0aU);
    g_assert_cmphex(qtest_readl(host, ecam_addr(12, 0, 0, PCI_BASE_ADDRESS_0)),
                    ==, 0xfc000000U);

    /*
     * Case 4: Verify LUT was NOT reset by Hot Reset, and test LUT Clear CSRs
     */
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00040201U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00030302U);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 2,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00040402U);

    /* Clear single port s0.p2 (port_idx=2), preserving PORT_CTRL */
    qtest_writel(sw, SW_MMIO_BASE + SW_LUT_REG_CLR_PORT, 2);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 2,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 2, SW_LUT_OFF_CTRL)),
                    ==, SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_DOMAIN(0) |
                        SW_LUT_CTRL_DEV(2));
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x00030302U);

    /* Clear entire Domain 0 (routing only), Domain 1 untouched */
    qtest_writel(sw, SW_MMIO_BASE + SW_LUT_REG_CLR_DOMAIN, 0);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(0, 0, SW_LUT_OFF_CTRL)),
                    ==, SW_LUT_CTRL_ENABLE | SW_LUT_CTRL_TYPE_USP |
                        SW_LUT_CTRL_DOMAIN(0) | SW_LUT_CTRL_DEV(0));
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x000c0b0aU);
    /* After clearing Domain 0 LUT, bus 2 is no longer routed until re-enum */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /* Clear Domain 1 DSPs only (USP1 LUT preserved) */
    qtest_writel(sw, SW_MMIO_BASE + SW_LUT_REG_CLR_DOMAIN,
                 1 | SW_LUT_CLR_DSP_ONLY);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 1,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 0,
                                                      SW_LUT_OFF_BUS_NUM)),
                    ==, 0x000c0b0aU);

    /* Clear port s1.p1 (port_idx=5) including PORT_CTRL */
    qtest_writel(sw, SW_MMIO_BASE + SW_LUT_REG_CLR_PORT,
                 5 | SW_LUT_CLR_CTRL);
    g_assert_cmphex(qtest_readl(sw, sw_lut_entry_addr(1, 1, SW_LUT_OFF_CTRL)),
                    ==, 0);

    qtest_quit(host);
    qtest_quit(sw);

    /* Verify Host logged the posted RESET type=HOT frame */
    g_assert_true(g_file_get_contents(host_log, &host_txt, NULL, NULL));
    g_assert_nonnull(strstr(host_txt, "RESET type=HOT detail=rp-sbr"));

    unlink(host_log);
    unlink(cfg_path);
    rmdir(tmpdir);
}

typedef struct DelayedSwWrite {
    QTestState *sw;
    uint64_t addr;
    uint32_t val;
    unsigned delay_ms;
} DelayedSwWrite;

static gpointer delayed_sw_writel_thread(gpointer data)
{
    DelayedSwWrite *d = data;

    g_usleep((gulong)d->delay_ms * 1000UL);
    qtest_writel(d->sw, d->addr, d->val);
    return NULL;
}

static void test_crs_handling(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("pcie-crs-XXXXXX", NULL);
    g_autofree char *cfg_path = g_build_filename(tmpdir, "sw.json", NULL);
    g_autofree char *sock0 = g_build_filename(tmpdir, "usp0.sock", NULL);
    g_autofree char *sock1 = g_build_filename(tmpdir, "usp1.sock", NULL);
    g_autofree char *host_log = g_build_filename(tmpdir, "host.log", NULL);
    g_autofree char *host_txt = NULL;
    QTestState *sw;
    QTestState *host;
    uint8_t rp0_exp;
    uint16_t rtcap;
    uint16_t rtctl;
    uint16_t bctl;
    uint32_t v;
    DelayedSwWrite dsw;
    GThread *th;

    g_assert_nonnull(tmpdir);

    write_text_file(
        cfg_path,
        "{\n"
        "  \"num_stations\": 2,\n"
        "  \"ports_per_station\": 4,\n"
        "  \"ports\": [\n"
        "    {\"station\": 0, \"port\": 0, \"enable\": true, \"domain\": 0,\n"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 0, \"port\": 1, \"enable\": true, \"domain\": 0,\n"
        "     \"type\": \"dsp\", \"dev_num\": 1},\n"
        "    {\"station\": 0, \"port\": 2, \"enable\": true, \"domain\": 0,\n"
        "     \"type\": \"dsp\", \"dev_num\": 2},\n"
        "    {\"station\": 1, \"port\": 0, \"enable\": true, \"domain\": 1,\n"
        "     \"type\": \"usp\", \"dev_num\": 0},\n"
        "    {\"station\": 1, \"port\": 1, \"enable\": true, \"domain\": 1,\n"
        "     \"type\": \"dsp\", \"dev_num\": 1}\n"
        "  ]\n"
        "}\n");

    sw = qtest_initf(
        "-M q35 "
        "-device pcie-switch,id=sw0,config=%s,mmio-base=0x%" PRIx64 " "
        "-device edu,id=ep0,bus=sw0.s0.p1,addr=0x0 "
        "-device pci-testdev,id=ep1,bus=sw0.s0.p2,addr=0x0 "
        "-device edu,id=ep_d1,bus=sw0.s1.p1,addr=0x0 "
        "-object pcie-remote-switch,id=swbr0,switch=sw0,station=0,port=0,"
        "transport=unix,path=%s,server=on "
        "-object pcie-remote-switch,id=swbr1,switch=sw0,station=1,port=0,"
        "transport=unix,path=%s,server=on",
        cfg_path, SW_MMIO_BASE, sock0, sock1);

    host = qtest_initf(
        "-M q35 "
        "-device pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1 "
        "-device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
        "transport=unix,path=%s,server=off,"
        "crs-retry-interval-ms=5,crs-max-retries=20,"
        "log-file=%s,log-format=text "
        "-device pcie-root-port,id=rp1,bus=pcie.0,addr=0x5,chassis=1,slot=2 "
        "-device pcie-remote-bridge,id=br1,bus=rp1,addr=0x0,"
        "transport=unix,path=%s,server=off,"
        "crs-retry-interval-ms=5,crs-max-retries=20",
        sock0, host_log, sock1);
    q35_enable_ecam(host);

    /* Enumerate Domain 0 [1..4] and Domain 1 [10..12] */
    cfg_set_buses(host, 0, 4, 0, 0, 1, 4);
    cfg_set_buses(host, 1, 0, 0, 1, 2, 4);
    cfg_set_buses(host, 2, 1, 0, 2, 3, 3);
    cfg_set_buses(host, 2, 2, 0, 2, 4, 4);

    cfg_set_buses(host, 0, 5, 0, 0, 10, 12);
    cfg_set_buses(host, 10, 0, 0, 10, 11, 12);
    cfg_set_buses(host, 11, 1, 0, 11, 12, 12);

    /* 1. Verify parent RP advertises CRSVIS and allows writing CRSSVE */
    rp0_exp = find_pcie_cap(host, 0, 4, 0);
    rtcap = qtest_readw(host, ecam_addr(0, 4, 0, rp0_exp + PCI_EXP_RTCAP));
    g_assert_true(rtcap & PCI_EXP_RTCAP_CRSVIS);
    rtctl = qtest_readw(host, ecam_addr(0, 4, 0, rp0_exp + PCI_EXP_RTCTL));
    g_assert_false(rtctl & PCI_EXP_RTCTL_CRSSVE);

    /* Enable CRS Software Visibility on rp0 */
    qtest_writew(host, ecam_addr(0, 4, 0, rp0_exp + PCI_EXP_RTCTL),
                 rtctl | PCI_EXP_RTCTL_CRSSVE);
    g_assert_true(qtest_readw(host, ecam_addr(0, 4, 0,
                                              rp0_exp + PCI_EXP_RTCTL)) &
                  PCI_EXP_RTCTL_CRSSVE);

    /* 2. Switch Port CRS_EN on USP0 (s0.p0): blocks all CFG arriving on USP0 */
    qtest_writel(sw, sw_station_cfg_addr(0, 0, SW_PORT_REG_CRS_CTRL),
                 SW_PORT_CRS_EN);
    g_assert_cmphex(qtest_readl(sw, sw_station_cfg_addr(0, 0,
                                                        SW_PORT_REG_CRS_CTRL)),
                    ==, SW_PORT_CRS_EN);
    /* 16-bit and 32-bit VID reads return CRS SV values immediately */
    g_assert_cmphex(qtest_readw(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0x0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    /* Type 1 through USP0 also returns CRS */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    /* Domain 1 unaffected */
    g_assert_cmphex(qtest_readl(host, ecam_addr(10, 0, 0, PCI_VENDOR_ID)),
                    ==, 0x53571b36U);

    /* Clear USP0 CRS_EN; verify Host CFG cannot see or write 0x200 */
    qtest_writel(sw, sw_station_cfg_addr(0, 0, SW_PORT_REG_CRS_CTRL), 0);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0x53571b36U);
    qtest_writel(host, ecam_addr(1, 0, 0, SW_PORT_REG_CRS_CTRL), 1);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, SW_PORT_REG_CRS_CTRL)),
                    ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_station_cfg_addr(0, 0,
                                                        SW_PORT_REG_CRS_CTRL)),
                    ==, 0);

    /* 3. Switch Port CRS_EN on DSP0 (s0.p1): blocks DSP0 and ep0 only */
    qtest_writel(sw, sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL),
                 SW_PORT_CRS_EN);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0x53571b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    /* Sibling DSP1 & ep1 unaffected */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID)),
                    ==, 0x53581b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 0, PCI_VENDOR_ID)),
                    ==, (PCI_DEVICE_ID_REDHAT_TD << 16) |
                        PCI_VENDOR_ID_REDHAT_TD);
    qtest_writel(sw, sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL), 0);

    /*
     * 4. LUT per-domain DOMAIN_CTRL[0].DSP_CRS_EN (Granularity I):
     *    - USP0 -> SC
     *    - Enabled DSP0/DSP1 + ep0/ep1 -> CRS
     *    - Empty slot on usp.sec (02:05.0) -> UR (0xffffffff, NOT CRS)
     *    - Domain 1 DSP/EP -> SC
     */
    qtest_writel(sw, sw_lut_domain_ctrl_addr(0), 0xffffffffU);
    g_assert_cmphex(qtest_readl(sw, sw_lut_domain_ctrl_addr(0)),
                    ==, SW_LUT_DOMAIN_CRS_EN);
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_VENDOR_ID)),
                    ==, 0x53571b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 2, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(3, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(4, 0, 0, PCI_VENDOR_ID)),
                    ==, 0xffff0001U);
    /* Empty slot on USP0 secondary bus must still return UR */
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 5, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);
    /* Domain 1 completely unaffected */
    g_assert_cmphex(qtest_readl(host, ecam_addr(11, 1, 0, PCI_VENDOR_ID)),
                    ==, 0x53581b36U);
    g_assert_cmphex(qtest_readl(host, ecam_addr(12, 0, 0, PCI_VENDOR_ID)),
                    ==, EDU_VENDOR_DEVICE_ID);

    /*
     * 5a. Bridge retry when RP CRSSVE=0: retries until exhausted -> 0xffffffff
     */
    qtest_writew(host, ecam_addr(0, 4, 0, rp0_exp + PCI_EXP_RTCTL), rtctl);
    g_assert_cmphex(qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID)),
                    ==, 0xffffffffU);

    /*
     * 5b. Bridge retry when RP CRSSVE=0 succeeds once Switch clears CRS
     */
    dsw = (DelayedSwWrite) {
        .sw = sw,
        .addr = sw_lut_domain_ctrl_addr(0),
        .val = 0,
        .delay_ms = 25,
    };
    th = g_thread_new("clear-domain-crs", delayed_sw_writel_thread, &dsw);
    v = qtest_readl(host, ecam_addr(2, 1, 0, PCI_VENDOR_ID));
    g_thread_join(th);
    g_assert_cmphex(v, ==, 0x53581b36U);

    /*
     * 5c. Even with RP CRSSVE=1, Config Write and non-VID Config Read must
     *     retry in Bridge (never synthesize 0x0001) and succeed once cleared.
     */
    qtest_writew(host, ecam_addr(0, 4, 0, rp0_exp + PCI_EXP_RTCTL),
                 rtctl | PCI_EXP_RTCTL_CRSSVE);
    qtest_writel(sw, sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL),
                 SW_PORT_CRS_EN);
    dsw = (DelayedSwWrite) {
        .sw = sw,
        .addr = sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL),
        .val = 0,
        .delay_ms = 25,
    };
    th = g_thread_new("clear-port-crs-wr", delayed_sw_writel_thread, &dsw);
    qtest_writew(host, ecam_addr(2, 1, 0, PCI_COMMAND),
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    g_thread_join(th);
    g_assert_cmphex(qtest_readw(host, ecam_addr(2, 1, 0, PCI_COMMAND)),
                    ==, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    /* Non-VID read (PCI_COMMAND) with CRSSVE=1 also retries and succeeds */
    qtest_writel(sw, sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL),
                 SW_PORT_CRS_EN);
    dsw.delay_ms = 25;
    th = g_thread_new("clear-port-crs-rd", delayed_sw_writel_thread, &dsw);
    v = qtest_readw(host, ecam_addr(2, 1, 0, PCI_COMMAND));
    g_thread_join(th);
    g_assert_cmphex(v, ==, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    /*
     * 6. Hot Reset does NOT clear Port CRS_EN or LUT DOMAIN_CTRL (FW-managed)
     */
    qtest_writel(sw, sw_station_cfg_addr(0, 1, SW_PORT_REG_CRS_CTRL),
                 SW_PORT_CRS_EN);
    qtest_writel(sw, sw_lut_domain_ctrl_addr(0), SW_LUT_DOMAIN_CRS_EN);
    bctl = qtest_readw(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL));
    qtest_writew(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL),
                 bctl | PCI_BRIDGE_CTL_BUS_RESET);
    qtest_writew(host, ecam_addr(0, 4, 0, PCI_BRIDGE_CONTROL), bctl);
    /* Ordered Host read ensures Switch has processed posted RESET */
    g_assert_cmphex(qtest_readl(host, ecam_addr(1, 0, 0, PCI_PRIMARY_BUS))
                    & 0x00ffffffU, ==, 0);
    g_assert_cmphex(qtest_readl(sw, sw_station_cfg_addr(0, 1,
                                                        SW_PORT_REG_CRS_CTRL)),
                    ==, SW_PORT_CRS_EN);
    g_assert_cmphex(qtest_readl(sw, sw_lut_domain_ctrl_addr(0)),
                    ==, SW_LUT_DOMAIN_CRS_EN);

    qtest_quit(host);
    qtest_quit(sw);

    g_assert_true(g_file_get_contents(host_log, &host_txt, NULL, NULL));
    g_assert_nonnull(strstr(host_txt, "status=CRS"));
    g_assert_nonnull(strstr(host_txt, "detail=crs-sv"));
    g_assert_nonnull(strstr(host_txt, "detail=crs-retry"));
    g_assert_nonnull(strstr(host_txt, "reason=crs-retry-exhausted"));

    unlink(host_log);
    unlink(cfg_path);
    rmdir(tmpdir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/pcie-remote-bridge/enumeration-and-bar-probe",
                   test_enumeration_and_bar_probe);
    qtest_add_func("/pcie-remote-bridge/secondary-bus-reset",
                   test_secondary_bus_reset);
    qtest_add_func("/pcie-remote-bridge/disconnect-and-reconnect",
                   test_disconnect_and_reconnect);
    qtest_add_func("/pcie-remote-bridge/custom-switch-usp",
                   test_custom_switch_usp);
    qtest_add_func("/pcie-remote-bridge/switch-bus-and-lut-mmio",
                   test_switch_bus_and_lut_mmio);
    qtest_add_func("/pcie-remote-bridge/switch-lut-routing-and-enum",
                   test_switch_lut_routing_and_enum);
    qtest_add_func("/pcie-remote-bridge/switch-multi-usp-domains",
                   test_switch_multi_usp_domains);
    qtest_add_func("/pcie-remote-bridge/packet-logging",
                   test_bridge_packet_logging);
    qtest_add_func("/pcie-remote-bridge/hot-reset-and-lut-clear",
                   test_switch_hot_reset_and_lut_clear);
    qtest_add_func("/pcie-remote-bridge/crs-handling",
                   test_crs_handling);

    return g_test_run();
}
