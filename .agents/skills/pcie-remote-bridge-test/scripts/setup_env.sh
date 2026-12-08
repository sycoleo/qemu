#!/usr/bin/env bash
# One-command environment bootstrap for PCIe Remote Bridge development & testing
# on a fresh Ubuntu/Debian VM or new session.
#
# Steps performed (all idempotent):
#   1. Install minimal QEMU build + diskless Linux test apt packages
#   2. Configure QEMU out-of-tree build (build/) for x86_64-softmmu
#   3. Fetch minimal Ubuntu Linux vmlinuz into build/linux-test/vmlinuz
#   4. Optionally build QEMU + QTest binaries (--build)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"

TARGET_LIST="x86_64-softmmu"
PYTHON_BIN="/usr/bin/python3"
SKIP_APT=0
SKIP_CONFIGURE=0
SKIP_KERNEL=0
RECONFIGURE=0
DO_BUILD=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --target-list <list>  QEMU --target-list value (default: x86_64-softmmu)
  --python <path>       Python binary for QEMU configure (default: /usr/bin/python3)
  --reconfigure         Re-run ./configure even if build/build.ninja exists
  --skip-apt            Skip installing apt dependencies
  --skip-configure      Skip QEMU ./configure
  --skip-kernel         Skip fetching build/linux-test/vmlinuz
  --build               Also compile qemu-system-x86_64 and QTest binaries
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target-list)
            TARGET_LIST="$2"
            shift 2
            ;;
        --python)
            PYTHON_BIN="$2"
            shift 2
            ;;
        --reconfigure)
            RECONFIGURE=1
            shift
            ;;
        --skip-apt)
            SKIP_APT=1
            shift
            ;;
        --skip-configure)
            SKIP_CONFIGURE=1
            shift
            ;;
        --skip-kernel)
            SKIP_KERNEL=1
            shift
            ;;
        --build)
            DO_BUILD=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

APT_PKGS=(
    libglib2.0-dev
    libpixman-1-dev
    meson
    ninja-build
    pkg-config
    python3-venv
    flex
    bison
    busybox-static
    pciutils
    cpio
)

if [[ ${SKIP_APT} -eq 0 ]]; then
    MISSING_PKGS=()
    for pkg in "${APT_PKGS[@]}"; do
        if ! dpkg-query -W -f='${Status}' "${pkg}" 2>/dev/null | grep -q "install ok installed"; then
            MISSING_PKGS+=("${pkg}")
        fi
    done

    if [[ ${#MISSING_PKGS[@]} -gt 0 ]]; then
        echo "[1/3] Installing missing apt packages: ${MISSING_PKGS[*]}"
        sudo apt-get update -qq
        sudo apt-get install -y -qq "${MISSING_PKGS[@]}"
    else
        echo "[1/3] All required apt packages are already installed."
    fi
else
    echo "[1/3] Skipping apt installation (--skip-apt)."
fi

if [[ ! -x "${PYTHON_BIN}" ]]; then
    PYTHON_BIN="$(command -v python3)"
fi

if [[ ${SKIP_CONFIGURE} -eq 0 ]]; then
    if [[ ! -f "${REPO_ROOT}/build/build.ninja" || ${RECONFIGURE} -eq 1 ]]; then
        echo "[2/3] Configuring QEMU (${TARGET_LIST})..."
        (
            cd "${REPO_ROOT}"
            ./configure \
                --target-list="${TARGET_LIST}" \
                --python="${PYTHON_BIN}" \
                --disable-docs \
                --disable-user \
                --disable-gtk \
                --disable-sdl \
                --disable-vnc
        )
    else
        echo "[2/3] QEMU build/ is already configured (use --reconfigure to re-run)."
    fi
else
    echo "[2/3] Skipping QEMU configure (--skip-configure)."
fi

VMLINUZ_PATH="${REPO_ROOT}/build/linux-test/vmlinuz"
if [[ ${SKIP_KERNEL} -eq 0 ]]; then
    if [[ ! -f "${VMLINUZ_PATH}" ]]; then
        echo "[3/3] Fetching minimal Linux kernel image -> ${VMLINUZ_PATH}..."
        mkdir -p "${REPO_ROOT}/build/linux-test"
        TMP_DIR="$(mktemp -d "${REPO_ROOT}/build/linux-test/fetch-XXXXXX")"
        trap 'rm -rf "${TMP_DIR}"' EXIT

        KERNEL_PKG="$(apt-cache depends linux-image-virtual | awk '/Depends: linux-image-/{print $2; exit}')"
        if [[ -z "${KERNEL_PKG}" ]]; then
            echo "ERROR: Could not resolve linux-image-virtual kernel package via apt-cache." >&2
            exit 1
        fi
        echo "      Downloading ${KERNEL_PKG}..."
        (
            cd "${TMP_DIR}"
            apt-get download -qq "${KERNEL_PKG}"
            dpkg-deb -x "${KERNEL_PKG}"_*.deb extract
            cp extract/boot/vmlinuz-* "${VMLINUZ_PATH}"
            chmod 644 "${VMLINUZ_PATH}"
        )
        rm -rf "${TMP_DIR}"
        trap - EXIT
        echo "      Extracted $(du -h "${VMLINUZ_PATH}" | awk '{print $1}') -> ${VMLINUZ_PATH}"
    else
        echo "[3/3] Linux kernel already present at ${VMLINUZ_PATH}."
    fi
else
    echo "[3/3] Skipping kernel fetch (--skip-kernel)."
fi

if [[ ${DO_BUILD} -eq 1 ]]; then
    echo "[build] Compiling qemu-system-x86_64 and PCIe remote bridge QTests..."
    ninja -C "${REPO_ROOT}/build" \
        qemu-system-x86_64 \
        tests/qtest/pcie-remote-bridge-test \
        tests/qtest/q35-test \
        tests/qtest/ioh3420-test \
        tests/qtest/device-introspect-test
fi

cat <<EOF

Environment ready. Next commands:
  ninja -C build qemu-system-x86_64 tests/qtest/pcie-remote-bridge-test
  meson test -C build qtest-x86_64/pcie-remote-bridge-test qtest-x86_64/device-introspect-test
  python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_seabios_enum.py
  python3 .agents/skills/pcie-remote-bridge-test/scripts/verify_linux_lspci.py
EOF
