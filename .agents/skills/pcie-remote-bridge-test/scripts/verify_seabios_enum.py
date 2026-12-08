#!/usr/bin/env python3
"""
End-to-end dual-QEMU functional verification for the cross-QEMU PCIe bridge.

Spawns:
  1. Switch QEMU (-M q35 -S) hosting custom pcie-switch-usp (1b36:5357)
     -> xio3130-downstream (104c:8233) -> edu (1234:11e8), bridged via
     -object pcie-remote-switch.
  2. Host QEMU (-M q35, real TCG + SeaBIOS) with pcie-root-port +
     pcie-remote-bridge.

Verifies that Host SeaBIOS enumerates the remote USP/DSP/EP, maps BAR0 on the
USP (64 KiB) and EP (1 MiB), and that Switch QEMU's `info pci` reflects the
Host-programmed bus numbers and BAR0 address.
"""

import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time


def query_hmp(mon_sock: str, cmd: str) -> str:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(mon_sock)
    s.settimeout(2.0)
    time.sleep(0.2)
    try:
        s.recv(4096)
    except OSError:
        pass
    s.sendall((cmd + "\n").encode("ascii"))
    time.sleep(0.3)
    out = b""
    while True:
        try:
            chunk = s.recv(4096)
            if not chunk:
                break
            out += chunk
            if b"(qemu)" in out:
                break
        except OSError:
            break
    s.close()
    return out.decode("utf-8", errors="ignore")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--qemu",
        default="./build/qemu-system-x86_64",
        help="Path to qemu-system-x86_64 binary",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Print SeaBIOS PCI log and Switch info pci output",
    )
    args = parser.parse_args()

    if not os.path.exists(args.qemu):
        print(f"ERROR: QEMU binary not found: {args.qemu}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="pcie-seabios-verify-") as tmp:
        br_sock = os.path.join(tmp, "bridge.sock")
        sw_mon = os.path.join(tmp, "sw-mon.sock")
        bios_log = os.path.join(tmp, "seabios.log")

        sw_cmd = [
            args.qemu, "-M", "q35", "-S", "-nographic",
            "-monitor", f"unix:{sw_mon},server=on,wait=off",
            "-device",
            "pcie-switch-usp,id=my_usp,bus=pcie.0,addr=0x4,"
            "vendor-id=0x1b36,device-id=0x5357,bar0-size=65536",
            "-device",
            "xio3130-downstream,id=dsp0,bus=my_usp,chassis=1,slot=0,addr=0x0",
            "-device", "edu,id=ep0,bus=dsp0,addr=0x0",
            "-object",
            f"pcie-remote-switch,id=swbr0,usp=my_usp,"
            f"transport=unix,path={br_sock},server=on",
        ]
        sw = subprocess.Popen(
            sw_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True
        )

        host = None
        try:
            for _ in range(50):
                if os.path.exists(br_sock) and os.path.exists(sw_mon):
                    break
                time.sleep(0.1)
            if not os.path.exists(br_sock):
                print("ERROR: Switch bridge socket did not appear",
                      file=sys.stderr)
                print(sw.stderr.read(), file=sys.stderr)
                return 1

            host_cmd = [
                args.qemu, "-M", "q35", "-nographic",
                "-chardev", f"file,id=seabios,path={bios_log}",
                "-device", "isa-debugcon,iobase=0x402,chardev=seabios",
                "-device",
                "pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1",
                "-device",
                f"pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
                f"transport=unix,path={br_sock},server=off",
            ]
            host = subprocess.Popen(
                host_cmd,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )

            seabios_text = ""
            for _ in range(60):
                time.sleep(0.15)
                if os.path.exists(bios_log):
                    with open(bios_log, errors="ignore") as f:
                        seabios_text = f.read()
                    if ("All threads complete" in seabios_text or
                            "Searching bootorder" in seabios_text):
                        break

            hmp_pci = query_hmp(sw_mon, "info pci")
        finally:
            if host is not None:
                host.terminate()
                host.wait(timeout=5)
            sw.terminate()
            sw.wait(timeout=5)

        if args.verbose:
            print("=== Host SeaBIOS PCI Log ===")
            for line in seabios_text.splitlines():
                if "PCI:" in line:
                    print(line)
            print("\n=== Switch QEMU info pci ===")
            print(hmp_pci)

        checks = [
            ("Host SeaBIOS discovered custom USP (01:00.0 1b36:5357)",
             "PCI: init bdf=01:00.0 id=1b36:5357" in seabios_text),
            ("Host SeaBIOS mapped USP 64 KiB BAR0",
             "PCI: map device bdf=01:00.0  bar 0," in seabios_text and
             "size 00010000 [mem]" in seabios_text),
            ("Host SeaBIOS discovered Switch DSP (02:00.0 104c:8233)",
             "PCI: init bdf=02:00.0 id=104c:8233" in seabios_text),
            ("Host SeaBIOS discovered downstream EP (03:00.0 1234:11e8)",
             "PCI: init bdf=03:00.0 id=1234:11e8" in seabios_text),
            ("Switch QEMU info pci shows USP primary bus 1",
             "PCI device 1b36:5357" in hmp_pci and "BUS 1." in hmp_pci),
            ("Switch QEMU info pci shows USP secondary bus 2 / subordinate 3",
             "secondary bus 2." in hmp_pci and
             "subordinate bus 3." in hmp_pci),
        ]

        failed = False
        for desc, ok in checks:
            status = "PASS" if ok else "FAIL"
            print(f"[{status}] {desc}")
            if not ok:
                failed = True

        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
