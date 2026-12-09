# PCIe Remote Bridge Development Guide (AGENTS.md)

This branch (`feat/pcie-bridge`, based on QEMU `stable-8.2` / `v8.2.10`) develops a
cross-QEMU **PCIe Remote Bridge** component for PCIe Switch SoC testing, connecting
a **Host QEMU** instance (`pcie-root-port`) to a **Switch QEMU** instance (Switch USP
and downstream hierarchy) over an extensible IPC transport.

## Working With Humans

- Discuss design alternatives and trade-offs **before** implementing non-trivial
  changes; do not silently choose architecture or wire-protocol changes on your own.
- Keep edits scoped and preserve unrelated existing comments and docstrings.
- Run `./scripts/checkpatch.pl` on all C changes before committing.

## Architecture Overview

```text
Host QEMU (x86_64 q35 / aarch64 virt)            Switch QEMU (x86_64 / RISC-V SoC)
  Guest / Firmware (SeaBIOS / Linux)
    -> ECAM (pcie_host.c) / CF8-CFC (pci_host.c)
    -> pci_find_remote_cfg_bus() (pci.c)
    -> pcie-remote-bridge (under pcie-root-port)
    -> PcieRemoteTransport ("unix", future "shm")
                    <==== Wire Protocol (PCIB v1) ====>
                                                   PcieRemoteTransport
                                                   -> pcie-remote-switch (-object)
                                                   -> Switch USP (pcie-switch-usp / x3130 / custom)
                                                   -> DSPs -> Endpoints
```

## Key Files Map

| Layer | Files | Purpose |
| :--- | :--- | :--- |
| PCI core hook | `include/hw/pci/pci_bus.h`, `hw/pci/pci.c`, `hw/pci/pcie_host.c`, `hw/pci/pci_host.c` | `PCIBusRemoteCfgOps` registration & `pci_find_remote_cfg_bus()` interception for ECAM (4KB) and legacy CF8/CFC (256B) |
| Wire protocol | `include/hw/pci-bridge/pcie_remote_proto.h` | Little-endian fixed-size frames (`HELLO`, `CFG_READ`, `CFG_WRITE`, `CPL`, `RESET`; reserved: `MEM_READ`, `MEM_WRITE`, `MSI`) |
| Transport abstraction | `include/hw/pci-bridge/pcie_remote_transport.h`, `hw/pci-bridge/pcie_remote_transport.c`, `hw/pci-bridge/pcie_remote_transport_unix.c` | Backend registry (`PcieRemoteTransportOps`) and Phase 1 Unix Domain Socket backend (`unix`) |
| Packet logging | `include/hw/pci-bridge/pcie_remote_log.h`, `hw/pci-bridge/pcie_remote_log.c`, `hw/pci-bridge/trace-events` | Dual-side (`log-file`, `log-format=text\|json`) packet/link/drop logger + QEMU `-trace pcie_remote_*` events |
| Host bridge device | `hw/pci-bridge/pcie_remote_bridge.c` | `pcie-remote-bridge` (`PCIDevice`) attached behind `pcie-root-port` |
| Switch endpoint | `hw/pci-bridge/pcie_remote_switch.c`, `qapi/qom.json` | User-creatable QOM `-object pcie-remote-switch,usp=<id>|switch=<id>,station=<S>,port=<P>,...` |
| Switch hardware fabric | `include/hw/pci-bridge/pcie_switch.h`, `hw/pci-bridge/pcie_switch.c`, `hw/pci-bridge/pcie_switch_lut.c`, `hw/pci-bridge/pcie_switch_station.c`, `docs/specs/pcie-switch.md` | Multi-domain `pcie-switch` (`n<=20` stations × 4 ports), Lookup Table (`pcie-switch-lut`), internal `pcie-switch-bus` MMIO, LUT-driven CFG router |
| Reference Switch USP | `hw/pci-bridge/pcie_switch_usp.c` | Configurable `pcie-switch-usp` device model (`1b36:5357`, 64 KiB CSR BAR0, AER) |
| Build config | `hw/pci-bridge/Kconfig`, `hw/pci-bridge/meson.build` | `CONFIG_PCIE_REMOTE_BRIDGE` (depends on `PCI_EXPRESS`, no KVM dependency) |
| Automated tests | `tests/qtest/pcie-remote-bridge-test.c`, `tests/qtest/meson.build` | Dual-process QTests for enumeration, BAR probing, SBR, disconnect/reconnect, custom USP |

## Critical Invariants (Do Not Break)

1. **Architecture Independence (RISC-V Switch Porting)**:
   - Core bridge, transport, protocol, and `pcie-remote-switch` code MUST remain
     architecture-independent (no x86 or KVM dependencies) so Host (`x86_64`) can
     connect to a RISC-V Switch SoC QEMU instance without changing bridge code.
2. **Switch USP Bus Isolation**:
   - In x86 tests with `-S` (paused CPU), attaching USP to `q35` `pcie.0` is fine.
   - On a live Switch SoC running firmware/OS (e.g. RISC-V management CPU), the
     Switch USP MUST be placed on a dedicated container `PCIBus` that is **not**
     mapped into the Switch CPU's ECAM space (preventing dual enumeration); local
     Switch CPU access to Switch CSRs should be exposed via SoC MMIO/SysBus.
3. **No Local Placeholder Leak**:
   - `pcie-remote-bridge` is a `PCIDevice` plugged under `pcie-root-port` so QEMU
     sets `SLTSTA.PDS` and `LNKSTA.DLLLA` under native PCIe hotplug.
   - Guest config accesses to `[rp.sec, rp.sub]` (including while
     `PCI_BRIDGE_CTL_BUS_RESET` is asserted or when `sub < sec`) MUST always be
     intercepted by `pci_find_remote_cfg_bus()` and return UR (`0xFFFFFFFF`) when
     blocked—never fall through to the local placeholder device's config space.
4. **Type 0 vs Type 1 Config Routing**:
   - Host sets `PCIE_REMOTE_CFG_TYPE0` when `bus == rp.sec` (returning UR locally
     for `PCI_SLOT(devfn) != 0` unless ARI forwarding is enabled on `rp`) and
     `PCIE_REMOTE_CFG_TYPE1` when `rp.sec < bus <= rp.sub`.
   - Switch maps `TYPE0 (slot=0, fn=F)` to `(PCI_SLOT(usp->devfn), F)` to decouple
     Host/Switch bus & slot numbering, and routes `TYPE1` through
     `pci_bridge_bus_in_range(usp, bus)` + `pci_find_device(usp->sec_bus, ...)`.
5. **Link-Down & Timeout Contract**:
   - Disconnected links, peer crashes, or timeouts MUST return UR (`0xFFFFFFFF`)
     cleanly without hanging or crashing Host QEMU.
   - Future Shared Memory (`shm`) transport backends must preserve the same
     `is_link_up()` + `timeout_ms` contract (e.g., via Control Socket EOF/HUP +
     `memfd`/`eventfd`, or SHM control-header state/heartbeat + timeout).
6. **QAPI Schema**:
   - Any new `-object` QOM type or property MUST be registered in `qapi/qom.json`.

## Roadmap

- **Phase 1 (Done)**: Type 0/Type 1 CfgRd & CfgWr, ECAM 4KB + CF8/CFC 256B,
  abstract Transport + Unix Socket backend, Host enumeration, custom `pcie-switch-usp`,
  dual-side packet logging, multi-domain `pcie-switch` (Stations/LUT/CSR bus),
  Secondary Bus Reset / Hot Reset propagation (`PCIE_REMOTE_MSG_RESET`).
- **Phase 2+ (Planned)**: Shared Memory transport backend, MemRd/MemWr (BAR MMIO),
  DMA / upstream memory access, MSI/MSI-X forwarding.

## Testing & Verification

For full build commands, QTest execution, real dual-QEMU SeaBIOS verification,
debugging tips, and RISC-V Switch porting verification, use the project skill:

- [`.agents/skills/pcie-remote-bridge-test/SKILL.md`](.agents/skills/pcie-remote-bridge-test/SKILL.md)

Fresh session / new VM one-command bootstrap:

```bash
.agents/skills/pcie-remote-bridge-test/scripts/setup_env.sh --build
```

Quick sanity check after changes:

```bash
ninja -C build qemu-system-x86_64 tests/qtest/pcie-remote-bridge-test
meson test -C build qtest-x86_64/pcie-remote-bridge-test qtest-x86_64/device-introspect-test
python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_seabios_enum.py
python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_linux_lspci.py
```
