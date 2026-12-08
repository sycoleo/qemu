---
name: pcie-remote-bridge-test
description: Build, test, debug, and verify the cross-QEMU PCIe Remote Bridge component (QTest suite, real dual-QEMU SeaBIOS enumeration, checkpatch, and RISC-V Switch porting verification). Use whenever building, modifying, debugging, or validating pcie-remote-bridge, pcie-remote-switch, pcie-switch-usp, transport backends, or PCI core remote-cfg routing.
---

# PCIe Remote Bridge Testing & Verification Guide

Use this skill to build and verify changes to the cross-QEMU PCIe bridge on branch
`feat/pcie-bridge` (`stable-8.2` base).

## 1. Environment & Build Setup (x86_64)

On a fresh VM or new session, run the idempotent one-command bootstrap script
(installs minimal `apt` dependencies, configures `build/` for `x86_64-softmmu`,
and extracts a minimal Ubuntu `vmlinuz` into `build/linux-test/vmlinuz`; pass
`--build` to compile immediately):

```bash
.agents/skills/pcie-remote-bridge-test/scripts/setup_env.sh --build
```

Or configure manually if needed:

```bash
./configure --target-list=x86_64-softmmu --python=/usr/bin/python3 \
  --disable-docs --disable-user --disable-gtk --disable-sdl --disable-vnc
```

Incremental build of QEMU + test binaries:

```bash
ninja -C build qemu-system-x86_64 tests/qtest/pcie-remote-bridge-test \
  tests/qtest/q35-test tests/qtest/ioh3420-test tests/qtest/device-introspect-test
```

## 2. Automated QTest Verification

Run the bridge test suite and core PCI/QOM regression tests:

```bash
meson test -C build \
  qtest-x86_64/pcie-remote-bridge-test \
  qtest-x86_64/q35-test \
  qtest-x86_64/ioh3420-test \
  qtest-x86_64/device-introspect-test
```

Direct verbose TAP output (fastest during active debugging):

```bash
QTEST_QEMU_BINARY=./build/qemu-system-x86_64 \
  ./build/tests/qtest/pcie-remote-bridge-test --tap -k
```

### What `pcie-remote-bridge-test` Covers

1. `/pcie-remote-bridge/enumeration-and-bar-probe`:
   - Switch topology: `x3130-upstream` -> 2x `xio3130-downstream` -> `edu` + `pci-testdev`.
   - Verifies Root Port `SLTSTA.PDS` & `LNKSTA.DLLLA` (with Q35 native hotplug).
   - Verifies both ECAM (4KB, including AER Extended Cap at `0x100`) and legacy `0xCF8/0xCFC` (256B).
   - Verifies Type 0 & Type 1 routing, 1/2/4-byte R/W, BAR size probing, and UR (`0xFFFFFFFF`) for empty slots/funcs, unconfigured buses, out-of-range buses, and conventional PCI `>= 0x100`.
2. `/pcie-remote-bridge/secondary-bus-reset`:
   - Asserts `PCI_BRIDGE_CTL_BUS_RESET` on Host Root Port and verifies UR (`0xFFFFFFFF`) with zero fallback to the local `pcie-remote-bridge` placeholder device; verifies recovery on reset release.
3. `/pcie-remote-bridge/disconnect-and-reconnect`:
   - Host starts before Switch (returns UR), lazily connects when Switch starts, returns UR cleanly when Switch exits, and reconnects automatically when Switch restarts.
4. `/pcie-remote-bridge/custom-switch-usp`:
   - Enumerates the custom `pcie-switch-usp` (`1b36:5357`), verifies Type 1 bridge header, `PCI_EXP_TYPE_UPSTREAM`, AER at `0x100`, 64 KiB CSR BAR0 probing, and downstream `dsp0` + `edu`.

## 3. End-to-End Real Dual-QEMU + SeaBIOS Enumeration Test

Run the bundled automated script (spawns real Switch QEMU + real Host QEMU running
TCG + SeaBIOS, asserts SeaBIOS discovers `1b36:5357`, `104c:8233`, `1234:11e8`,
maps BAR0 `0x00010000`, and confirms Switch QEMU `info pci` reflects the programmed
bus numbers and BARs):

```bash
python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_seabios_enum.py
```

### Manual Two-Terminal Interactive Run (for Debugging)

Terminal 1 — **Switch QEMU**:

```bash
./build/qemu-system-x86_64 -M q35 -S -nographic \
  -monitor stdio \
  -device pcie-switch-usp,id=my_usp,bus=pcie.0,addr=0x4,vendor-id=0x1b36,device-id=0x5357,bar0-size=65536 \
  -device xio3130-downstream,id=dsp0,bus=my_usp,chassis=1,slot=0,addr=0x0 \
  -device edu,id=ep0,bus=dsp0,addr=0x0 \
  -object pcie-remote-switch,id=swbr0,usp=my_usp,transport=unix,path=/tmp/pcie-br.sock,server=on
```

Terminal 2 — **Host QEMU** (runs real SeaBIOS and logs PCI enumeration to stdout):

```bash
./build/qemu-system-x86_64 -M q35 -nographic \
  -chardev stdio,id=seabios -device isa-debugcon,iobase=0x402,chardev=seabios \
  -device pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1 \
  -device pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,transport=unix,path=/tmp/pcie-br.sock,server=off
```

After SeaBIOS prints `PCI: init bdf=01:00.0 id=1b36:5357`, run `info pci` in
Terminal 1 to verify `my_usp` has `BUS 1`, `secondary bus 2`, `subordinate bus 3`,
and `BAR0` assigned.

## 4. End-to-End Real Dual-QEMU Linux Guest `lspci` Test (Diskless)

This test boots a real x86_64 Linux kernel in Host QEMU using `-kernel` + a tiny
in-memory `initramfs.cpio.gz` (~5 MiB, **no disk image required**) and runs real
`lspci -tv`, `lspci -nn`, and `lspci -vv` across the cross-QEMU bridge (~13s under
TCG).

### One-Time Host Prerequisites (Cached under gitignored `build/linux-test/`)

1. Install minimal userspace tools for building the diskless `initramfs`:

```bash
sudo apt-get install -y busybox-static pciutils cpio
```

2. Fetch a minimal Ubuntu Linux kernel image (~15 MiB) without installing it
   system-wide (extracts only `vmlinuz` into `build/linux-test/`):

```bash
mkdir -p build/linux-test
(
  cd build/linux-test
  pkg=$(apt-cache depends linux-image-virtual | awk '/Depends: linux-image-/{print $2; exit}')
  apt-get download "$pkg"
  dpkg-deb -x "${pkg}"_*.deb extract
  cp extract/boot/vmlinuz-* vmlinuz
  chmod 644 vmlinuz
  rm -rf extract "${pkg}"_*.deb
)
```

### Run the Automated Linux `lspci` Verification

The bundled script automatically builds/caches `build/linux-test/initramfs.cpio.gz`
(packing static `busybox` + `pciutils` `lspci` + its `ldd` shared libraries +
`pci.ids` + `/init`), spawns Switch QEMU (`pcie-switch-usp` -> 2x DSP -> `edu` +
`pci-testdev`) and Host QEMU (Linux 6.8), and validates 11 assertions (including
`Upstream Port`, 64 KiB BAR0, AER `[100 v2]`, 1 MiB `edu` BAR0, `pcieport` driver
binding, and Switch QEMU `info pci`):

```bash
python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_linux_lspci.py
```

Useful flags:
- `--rebuild-initrd`: force regenerating `build/linux-test/initramfs.cpio.gz`
- `--kernel /path/to/bzImage`: test with a custom kernel image
- `--verbose`: print full Linux kernel serial console boot log

## 5. Coding Style Check

Always verify patches before committing:

```bash
./scripts/checkpatch.pl --no-tree --file \
  include/hw/pci-bridge/pcie_remote_proto.h \
  include/hw/pci-bridge/pcie_remote_transport.h \
  hw/pci-bridge/pcie_remote_transport.c \
  hw/pci-bridge/pcie_remote_transport_unix.c \
  hw/pci-bridge/pcie_remote_bridge.c \
  hw/pci-bridge/pcie_remote_switch.c \
  hw/pci-bridge/pcie_switch_usp.c \
  tests/qtest/pcie-remote-bridge-test.c
```

## 6. Known Gotchas & Debugging Tips

- **Q35 ACPI vs Native PCIe Hotplug**: Default `-M q35` enables
  `ICH9-LPC.acpi-pci-hotplug-with-bridge-support=on`, which overrides `rp0`'s
  hotplug handler so `pcie_cap_slot_plug_cb()` does not run for cold-plugged
  devices. Pass `-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off` if
  you specifically need `SLTSTA.PDS` / `LNKSTA.DLLLA` populated on `q35` `rp0`.
- **QAPI `-object` errors**: If adding properties to `pcie-remote-switch`, update
  `PcieRemoteSwitchProperties` in `qapi/qom.json` as well as `pcie_remote_switch.c`.
- **Stale Unix sockets**: `pcie-remote-switch` (`server=on`) automatically
  `unlink()`s the socket path before bind and on clean shutdown.
- **Linux Guest MMIO in Phase 1**: Endpoints without a built-in Linux driver
  (`edu`, `pci-testdev`) are ideal for Phase 1 enumeration tests because Linux
  enumerates their config space & BARs without issuing MMIO reads/writes;
  `pcieport` binds cleanly to `rp0`, `pcie-switch-usp`, and `xio3130-downstream`
  using ECAM config space only.

## 7. RISC-V Switch SoC Porting Checklist

When connecting an x86_64 Host QEMU to a RISC-V Switch QEMU:

1. Ensure `CONFIG_PCIE_REMOTE_BRIDGE=y` is enabled in `riscv64-softmmu` (enabled by
   default whenever `PCI_DEVICES` and `PCI_EXPRESS` are selected).
2. Place the Switch USP on a **dedicated container `PCIBus`** not mapped into the
   RISC-V CPU's ECAM window, so RISC-V firmware/OS does not enumerate the USP and
   conflict with Host QEMU.
3. Attach `-object pcie-remote-switch,id=swbr0,usp=<usp_id>,transport=unix,path=<sock>,server=on`
   to the Switch QEMU command line.
4. Verify with Host QEMU (`pcie-remote-bridge`) that Host SeaBIOS/Linux enumerates
   the RISC-V Switch USP (`lspci -tv` / SeaBIOS debugcon) and inspect Switch-side
   state with HMP `info pci`.
