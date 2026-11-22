#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Correct invalid USB device-release numbers in an extracted DW99 vendor."""

import argparse
from pathlib import Path
import re


USB_INIT_FILES = ("init.sl8541e_1h10.usb.rc", "init.sp9832e_1h10.usb.rc")
INVALID_RELEASE = re.compile(
    rb"^([ \t]*write[ \t]+/config/usb_gadget/g1/bcdDevice[ \t]+)"
    rb"0xffff(?=[ \t\r]*$)",
    re.MULTILINE | re.IGNORECASE,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vendor", type=Path, help="root of an extracted vendor image")
    vendor = parser.parse_args().vendor
    scripts = [vendor / "etc/init/hw" / name for name in USB_INIT_FILES]
    scripts = [script for script in scripts if script.is_file()]
    if not scripts:
        parser.error("no DW99 USB init scripts in the specified vendor tree")

    for script in scripts:
        old = script.read_bytes()
        fixed, count = INVALID_RELEASE.subn(rb"\g<1>0x0100", old)
        if count:
            script.write_bytes(fixed)
        print(f"{script.name}: corrected {count} bcdDevice values")


if __name__ == "__main__":
    main()
