#!/usr/bin/env python3
"""
End-to-end dual-QEMU Linux guest `lspci` verification for PCIe Remote Bridge.

Uses a lightweight diskless boot (-kernel + in-memory initramfs.cpio.gz, no
disk image required) on Host QEMU to boot a real Linux kernel, run real
`lspci -tv`, `lspci -nn`, and `lspci -vv` across the cross-QEMU bridge, and
assert that Linux enumerates the entire remote Switch hierarchy:
  Host rp0 (00:04.0)
   -> Switch pcie-switch-usp (01:00.0, 1b36:5357, 64 KiB BAR0, Upstream Port, AER)
      -> dsp0 (02:00.0, 104c:8233) -> ep0 edu (03:00.0, 1234:11e8, 1 MiB BAR0)
      -> dsp1 (02:01.0, 104c:8233) -> ep1 pci-testdev (04:00.0, 1b36:0005)
"""

import argparse
import gzip
import os
import re
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time


INIT_SCRIPT = """#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev 2>/dev/null || true

echo "=== LSPCI_TV_BEGIN ==="
/usr/bin/lspci -tv
echo "=== LSPCI_TV_END ==="

echo "=== LSPCI_NN_BEGIN ==="
/usr/bin/lspci -nn
echo "=== LSPCI_NN_END ==="

echo "=== LSPCI_USP_VV_BEGIN ==="
/usr/bin/lspci -vv -s 01:00.0
echo "=== LSPCI_USP_VV_END ==="

echo "=== LSPCI_EP0_VV_BEGIN ==="
/usr/bin/lspci -vv -s 03:00.0
echo "=== LSPCI_EP0_VV_END ==="

echo "=== LSPCI_TEST_DONE ==="
/bin/busybox poweroff -f
"""


def find_busybox() -> str:
    for p in ("/bin/busybox", "/usr/bin/busybox"):
        if os.path.exists(p):
            return p
    raise FileNotFoundError(
        "busybox not found. Install with: sudo apt-get install -y busybox-static"
    )


def find_lspci() -> str:
    p = shutil.which("lspci")
    if not p:
        raise FileNotFoundError(
            "lspci not found. Install with: sudo apt-get install -y pciutils"
        )
    return p


def collect_shared_libs(binary: str) -> list[str]:
    out = subprocess.check_output(["ldd", binary], text=True)
    libs = []
    for line in out.splitlines():
        m = re.search(r"=>\s+(/\S+)", line)
        if m:
            libs.append(m.group(1))
            continue
        m = re.match(r"^\s+(/\S+)", line)
        if m:
            libs.append(m.group(1))
    return libs


def build_initramfs(out_path: str) -> None:
    busybox = find_busybox()
    lspci = find_lspci()
    os.makedirs(os.path.dirname(out_path), exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="pcie-initramfs-") as root:
        for d in ("bin", "sbin", "usr/bin", "proc", "sys", "dev", "etc"):
            os.makedirs(os.path.join(root, d), exist_ok=True)

        shutil.copy2(busybox, os.path.join(root, "bin/busybox"))
        os.chmod(os.path.join(root, "bin/busybox"), 0o755)
        os.symlink("busybox", os.path.join(root, "bin/sh"))

        shutil.copy2(lspci, os.path.join(root, "usr/bin/lspci"))
        os.chmod(os.path.join(root, "usr/bin/lspci"), 0o755)

        for lib in collect_shared_libs(lspci):
            rel = lib.lstrip("/")
            dst = os.path.join(root, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(lib, dst)

        for ids_path in ("/usr/share/misc/pci.ids", "/usr/share/hwdata/pci.ids"):
            if os.path.exists(ids_path):
                dst = os.path.join(root, ids_path.lstrip("/"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(ids_path, dst)
                break

        init_path = os.path.join(root, "init")
        with open(init_path, "w") as f:
            f.write(INIT_SCRIPT)
        os.chmod(init_path, 0o755)

        file_list = []
        for dirpath, dirnames, filenames in os.walk(root):
            rel_dir = os.path.relpath(dirpath, root)
            if rel_dir != ".":
                file_list.append(rel_dir)
            for name in filenames:
                file_list.append(
                    os.path.join(rel_dir, name) if rel_dir != "." else name
                )
            for name in dirnames:
                p = os.path.join(dirpath, name)
                if os.path.islink(p):
                    file_list.append(
                        os.path.join(rel_dir, name) if rel_dir != "." else name
                    )

        cpio_proc = subprocess.Popen(
            ["cpio", "-o", "-H", "newc", "--quiet"],
            cwd=root,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
        )
        cpio_data, _ = cpio_proc.communicate(
            ("\n".join(file_list) + "\n").encode("utf-8")
        )
        if cpio_proc.returncode != 0:
            raise RuntimeError("cpio failed while packing initramfs")

        with gzip.open(out_path, "wb", compresslevel=6) as gz:
            gz.write(cpio_data)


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


def extract_section(text: str, name: str) -> str:
    start_tag = f"=== {name}_BEGIN ==="
    end_tag = f"=== {name}_END ==="
    i = text.find(start_tag)
    j = text.find(end_tag)
    if i == -1 or j == -1 or j <= i:
        return ""
    return text[i + len(start_tag):j].strip()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--qemu",
        default="./build/qemu-system-x86_64",
        help="Path to qemu-system-x86_64 binary",
    )
    parser.add_argument(
        "--kernel",
        default="./build/linux-test/vmlinuz",
        help="Path to x86_64 Linux kernel bzImage/vmlinuz",
    )
    parser.add_argument(
        "--initrd",
        default="./build/linux-test/initramfs.cpio.gz",
        help="Path to generated/cached initramfs.cpio.gz",
    )
    parser.add_argument(
        "--rebuild-initrd",
        action="store_true",
        help="Force rebuilding initramfs.cpio.gz",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=90,
        help="Timeout in seconds waiting for Linux guest boot + lspci",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Print full Linux serial console log",
    )
    args = parser.parse_args()

    if not os.path.exists(args.qemu):
        print(f"ERROR: QEMU binary not found: {args.qemu}", file=sys.stderr)
        return 1

    if not os.path.exists(args.kernel):
        print(
            f"ERROR: Linux kernel not found at {args.kernel}.\n"
            "Obtain a minimal Ubuntu kernel with:\n"
            "  mkdir -p build/linux-test && "
            "(cd build/linux-test && apt-get download "
            "$(apt-cache depends linux-image-virtual | "
            "awk '/Depends: linux-image-/{print $2; exit}') && "
            "dpkg-deb -x linux-image-*.deb extract && "
            "cp extract/boot/vmlinuz-* vmlinuz && chmod 644 vmlinuz && "
            "rm -rf extract linux-image-*.deb)",
            file=sys.stderr,
        )
        return 1

    # Ensure kernel is readable by current user
    st = os.stat(args.kernel)
    if not (st.st_mode & stat.S_IRUSR):
        os.chmod(args.kernel, 0o644)

    if args.rebuild_initrd or not os.path.exists(args.initrd):
        print(f"Building diskless initramfs at {args.initrd} ...")
        build_initramfs(args.initrd)
        sz_mb = os.path.getsize(args.initrd) / (1024 * 1024)
        print(f"Built {args.initrd} ({sz_mb:.2f} MiB)")

    with tempfile.TemporaryDirectory(prefix="pcie-linux-lspci-") as tmp:
        br_sock = os.path.join(tmp, "bridge.sock")
        sw_mon = os.path.join(tmp, "sw-mon.sock")

        sw_cmd = [
            args.qemu, "-M", "q35", "-S", "-nographic",
            "-monitor", f"unix:{sw_mon},server=on,wait=off",
            "-device",
            "pcie-switch-usp,id=my_usp,bus=pcie.0,addr=0x4,"
            "vendor-id=0x1b36,device-id=0x5357,bar0-size=65536",
            "-device",
            "xio3130-downstream,id=dsp0,bus=my_usp,chassis=1,slot=0,addr=0x0",
            "-device",
            "xio3130-downstream,id=dsp1,bus=my_usp,chassis=1,slot=1,addr=0x1",
            "-device", "edu,id=ep0,bus=dsp0,addr=0x0",
            "-device", "pci-testdev,id=ep1,bus=dsp1,addr=0x0",
            "-object",
            f"pcie-remote-switch,id=swbr0,usp=my_usp,"
            f"transport=unix,path={br_sock},server=on",
        ]
        sw = subprocess.Popen(
            sw_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True
        )

        host = None
        serial_out = ""
        hmp_pci = ""
        try:
            for _ in range(50):
                if os.path.exists(br_sock) and os.path.exists(sw_mon):
                    break
                time.sleep(0.1)
            if not os.path.exists(br_sock):
                print("ERROR: Switch bridge socket not ready", file=sys.stderr)
                print(sw.stderr.read(), file=sys.stderr)
                return 1

            host_cmd = [
                args.qemu, "-M", "q35", "-m", "256M", "-nographic",
                "-no-reboot",
                "-kernel", args.kernel,
                "-initrd", args.initrd,
                "-append", "console=ttyS0 rdinit=/init quiet panic=1",
                "-device",
                "pcie-root-port,id=rp0,bus=pcie.0,addr=0x4,chassis=1,slot=1",
                "-device",
                f"pcie-remote-bridge,id=br0,bus=rp0,addr=0x0,"
                f"transport=unix,path={br_sock},server=off",
            ]
            t0 = time.monotonic()
            host = subprocess.Popen(
                host_cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            try:
                serial_out, _ = host.communicate(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                host.kill()
                serial_out, _ = host.communicate()
                print(
                    f"ERROR: Host Linux timed out after {args.timeout}s",
                    file=sys.stderr,
                )
            elapsed = time.monotonic() - t0
            print(f"Linux guest boot + lspci finished in {elapsed:.1f}s")
            hmp_pci = query_hmp(sw_mon, "info pci")
        finally:
            if host is not None and host.poll() is None:
                host.terminate()
                host.wait(timeout=5)
            sw.terminate()
            sw.wait(timeout=5)

        if args.verbose:
            print("=== Full Linux Console Log ===")
            print(serial_out)

        lspci_tv = extract_section(serial_out, "LSPCI_TV")
        lspci_nn = extract_section(serial_out, "LSPCI_NN")
        usp_vv = extract_section(serial_out, "LSPCI_USP_VV")
        ep0_vv = extract_section(serial_out, "LSPCI_EP0_VV")

        print("\n=== Linux Guest: lspci -tv ===")
        print(lspci_tv or "<missing>")
        print("\n=== Linux Guest: lspci -nn ===")
        print(lspci_nn or "<missing>")
        print("\n=== Linux Guest: lspci -vv -s 01:00.0 (Custom Switch USP) ===")
        print(usp_vv or "<missing>")
        print("")

        checks = [
            ("Linux guest completed init cleanly",
             "=== LSPCI_TEST_DONE ===" in serial_out),
            ("lspci -nn shows custom Switch USP 01:00.0 [1b36:5357]",
             "01:00.0" in lspci_nn and "1b36:5357" in lspci_nn),
            ("lspci -nn shows Switch DSP0 02:00.0 [104c:8233]",
             "02:00.0" in lspci_nn and "104c:8233" in lspci_nn),
            ("lspci -nn shows Switch DSP1 02:01.0 [104c:8233]",
             "02:01.0" in lspci_nn and "104c:8233" in lspci_nn),
            ("lspci -nn shows EP0 edu 03:00.0 [1234:11e8]",
             "03:00.0" in lspci_nn and "1234:11e8" in lspci_nn),
            ("lspci -nn shows EP1 pci-testdev 04:00.0 [1b36:0005]",
             "04:00.0" in lspci_nn and "1b36:0005" in lspci_nn),
            ("lspci -vv decodes USP PCIe Upstream Port capability",
             "Upstream Port" in usp_vv),
            ("lspci -vv decodes USP 64K BAR0",
             "size=64K" in usp_vv),
            ("lspci -vv decodes USP Extended Cap AER at [100]",
             "[100" in usp_vv and "Advanced Error Reporting" in usp_vv),
            ("lspci -vv decodes EP0 edu 1M BAR0",
             "size=1M" in ep0_vv),
            ("Switch QEMU info pci confirms USP buses 1 / 2..4",
             "PCI device 1b36:5357" in hmp_pci and
             "BUS 1." in hmp_pci and
             "secondary bus 2." in hmp_pci and
             "subordinate bus 4." in hmp_pci),
        ]

        failed = False
        for desc, ok in checks:
            print(f"[{'PASS' if ok else 'FAIL'}] {desc}")
            if not ok:
                failed = True

        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
