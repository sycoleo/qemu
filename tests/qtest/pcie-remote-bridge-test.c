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

    return g_test_run();
}
