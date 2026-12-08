#!/usr/bin/env python3
"""Pack a9y18qlte boot.img padded to the 64 MiB boot partition size."""
import argparse
import os
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, SCRIPT_DIR)
from mkbootimg import create_bootimg

DEFAULT_CMDLINE = (
    "printk.devkmsg=on androidboot.hardware=qcom "
    "ehci-hcd.park=3 lpm_levels.sleep_disabled=1 "
    "sched_enable_hmp=1 service_locator.enable=1 "
    "swiotlb=1 firmware_class.path=/vendor/firmware_mnt/image,/vendor/firmware-modem/image,/vendor/firmware "
    "androidboot.selinux=permissive buildvariant=eng enforcing=0 "
    "androidboot.bootdevice=1da4000.ufshc androidboot.verifiedbootstate=orange "
    "androidboot.warranty_bit=1 regulator_ignore_unused clk_ignore_unused "
    "pd_ignore_unused audit=0 panic=3 rcupdate.rcu_expedited=1"
)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--kernel", required=True, help="Path to Image.gz")
    p.add_argument("--dtb", required=True, help="Path to sdm660-samsung-a9y18qlte-multi.dtb")
    p.add_argument("--ramdisk", required=True, help="Path to ramdisk.cpio.gz")
    p.add_argument("--out", default="boot.img", help="Output boot image path")
    p.add_argument("--cmdline", default=DEFAULT_CMDLINE)
    args = p.parse_args()

    raw_len = len(args.cmdline.encode("latin1"))
    assert raw_len <= 511, f"cmdline too long: {raw_len}"
    create_bootimg(args.kernel, args.ramdisk, args.dtb, args.cmdline, args.out, base=0x00000000, page_size=4096)

    cur_size = os.path.getsize(args.out)
    target = 64 * 1024 * 1024
    if cur_size < target:
        with open(args.out, "ab") as f:
            f.write(b"\x00" * (target - cur_size))
    print(f"Created {args.out} ({os.path.getsize(args.out)} bytes)")


if __name__ == "__main__":
    main()
