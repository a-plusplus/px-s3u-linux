#!/bin/bash
set -e

if [ "$(id -u)" -ne 0 ]; then
    echo "[-] Error: This script must be run as root (use sudo)." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

echo "=== Installing PX-S3U udev rules and firmware loader ==="

# 1. Build and install as11loader
echo "[*] Building and installing as11loader..."
(cd "${REPO_DIR}/firmware" && make && make install)

# 2. Install udev rule
echo "[*] Installing /etc/udev/rules.d/99-px-s3u.rules..."
install -m 644 "${SCRIPT_DIR}/99-px-s3u.rules" /etc/udev/rules.d/99-px-s3u.rules

# 3. Reload udev rules
echo "[*] Reloading udev rules and triggering USB devices..."
udevadm control --reload-rules
udevadm trigger --subsystem-match=usb

echo "[+] Done! When PX-S3U is connected in cold state (1738:5211), it will automatically initialize to 0b06:0001."
