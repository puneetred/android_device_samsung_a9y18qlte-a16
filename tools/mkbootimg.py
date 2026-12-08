#!/usr/bin/env python3
"""
Python mkbootimg tool for Samsung Qualcomm Android boot images (Header v0/v1)
"""

import sys
import os
import struct
import hashlib
import argparse

def pad_file(f, page_size):
    pad = (page_size - (f.tell() % page_size)) % page_size
    f.write(b'\x00' * pad)

def create_bootimg(kernel_path, ramdisk_path, dtb_path, cmdline, out_path, base=0x00000000, page_size=4096):
    kernel_data = open(kernel_path, 'rb').read() if kernel_path and os.path.exists(kernel_path) else b''
    ramdisk_data = open(ramdisk_path, 'rb').read() if ramdisk_path and os.path.exists(ramdisk_path) else b''
    dtb_data = open(dtb_path, 'rb').read() if dtb_path and os.path.exists(dtb_path) else b''
    
    # If dtb is provided, in v0/v1 appended dtb, kernel can be kernel + dtb or appended dtb
    # For SDM660, the decompressed kernel Image.gz-dtb already has DTB appended to kernel
    if dtb_data and not kernel_path.endswith('-dtb'):
        full_kernel = kernel_data + dtb_data
    else:
        full_kernel = kernel_data

    kernel_size = len(full_kernel)
    ramdisk_size = len(ramdisk_data)
    second_size = 0
    
    kernel_addr = base + 0x00008000
    ramdisk_addr = base + 0x01000000
    second_addr = base + 0x00f00000
    tags_addr = base + 0x01e00000
    header_version = 0
    os_version = 0

    # Calculate SHA1
    sha = hashlib.sha1()
    sha.update(full_kernel)
    sha.update(struct.pack('<I', kernel_size))
    sha.update(ramdisk_data)
    sha.update(struct.pack('<I', ramdisk_size))
    id_hash = sha.digest() + b'\x00' * (32 - len(sha.digest()))

    raw_cmd = cmdline.encode('latin1')
    if len(raw_cmd) >= 512:
        raise ValueError(f"cmdline too long ({len(raw_cmd)} >= 512 bytes) for Samsung ABL v0 header!")
    cmdline_bytes = raw_cmd.ljust(512, b'\x00')
    name_bytes = b'a9y18qlte'.ljust(16, b'\x00')

    with open(out_path, 'wb') as f:
        # Magic: 8 bytes
        f.write(b'ANDROID!')
        # 10 uint32 fields:
        f.write(struct.pack('<10I',
            kernel_size, kernel_addr,
            ramdisk_size, ramdisk_addr,
            second_size, second_addr,
            tags_addr, page_size,
            header_version, os_version
        ))
        # Name: 16 bytes
        f.write(name_bytes)
        # Cmdline: 512 bytes
        f.write(cmdline_bytes)
        # ID: 32 bytes
        f.write(id_hash)
        # Extra cmdline: 1024 bytes (for header v1/v2, 0 for v0)
        f.write(b'\x00' * 1024)
        
        # Pad header to page_size
        pad_file(f, page_size)
        
        # Write kernel
        f.write(full_kernel)
        pad_file(f, page_size)
        
        # Write ramdisk
        if ramdisk_data:
            f.write(ramdisk_data)
            pad_file(f, page_size)
            
    print(f"[+] Boot image created at: {out_path} ({os.path.getsize(out_path)} bytes)")

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description="Build Android boot.img")
    parser.add_argument("--kernel", required=True, help="Path to kernel")
    parser.add_argument("--ramdisk", help="Path to ramdisk cpio.gz")
    parser.add_argument("--dtb", help="Path to dtb")
    parser.add_argument("--cmdline", default="", help="Kernel command line")
    parser.add_argument("--base", type=lambda x: int(x, 0), default=0x00000000, help="Base address")
    parser.add_argument("--pagesize", type=int, default=4096, help="Page size")
    parser.add_argument("--output", required=True, help="Output boot.img path")
    args = parser.parse_args()

    create_bootimg(args.kernel, args.ramdisk, args.dtb, args.cmdline, args.output, args.base, args.pagesize)
