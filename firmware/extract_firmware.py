#!/usr/bin/env python3
"""
PX-S3U Firmware Extractor
Extracts the raw 16KB firmware binary (FirmBin) from loader.ko.
"""

import sys
import os
import subprocess
import hashlib

def extract_firmware(loader_ko_path, output_bin_path):
    if not os.path.exists(loader_ko_path):
        print(f"Error: {loader_ko_path} not found.")
        return False

    # 1. Get .data section file offset
    out_sections = subprocess.check_output(["readelf", "-S", loader_ko_path], text=True)
    data_offset = None
    for line in out_sections.splitlines():
        if " .data " in line:
            parts = line.split()
            for i, p in enumerate(parts):
                if p == ".data":
                    data_offset = int(parts[i+3], 16)
                    break
            if data_offset is not None:
                break

    if data_offset is None:
        print("Error: Could not find .data section offset.")
        return False

    # 2. Get FirmBin symbol offset and size
    out_symbols = subprocess.check_output(["objdump", "-t", loader_ko_path], text=True)
    firmbin_offset = None
    firmbin_size = None
    for line in out_symbols.splitlines():
        if "FirmBin" in line:
            parts = line.split()
            firmbin_offset = int(parts[0], 16)
            firmbin_size = int(parts[4], 16)
            break

    if firmbin_offset is None or firmbin_size is None:
        print("Error: Could not find FirmBin symbol.")
        return False

    print(f"[+] .data section file offset: {hex(data_offset)}")
    print(f"[+] FirmBin offset in .data  : {hex(firmbin_offset)}, size: {firmbin_size} bytes ({hex(firmbin_size)})")

    # 3. Read and write binary
    with open(loader_ko_path, "rb") as f:
        f.seek(data_offset + firmbin_offset)
        fw_data = f.read(firmbin_size)

    with open(output_bin_path, "wb") as f:
        f.write(fw_data)

    print(f"[+] Successfully extracted {len(fw_data)} bytes -> {output_bin_path}")
    print(f"[+] SHA256: {hashlib.sha256(fw_data).hexdigest()}")
    return True

if __name__ == "__main__":
    base_dir = os.path.dirname(os.path.abspath(__file__))
    loader_path = os.path.join(base_dir, "loader.ko")
    out_path = os.path.join(base_dir, "as11loader.bin")

    if len(sys.argv) >= 2:
        loader_path = sys.argv[1]
    if len(sys.argv) >= 3:
        out_path = sys.argv[2]

    extract_firmware(loader_path, out_path)
