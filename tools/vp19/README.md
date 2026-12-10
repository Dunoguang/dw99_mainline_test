# VP19 Arch development recovery

The VP19 configuration fragment enables the inherited SharkLE USB endpoints
and the cradle watchdog. Its USB PHY setting leaves the bootloader connection
in place so the Arch init can open `/dev/u2s`.

From the kernel source tree, configure the development kernel with

```sh
make O=out-vp19 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- lineageos_dw99_72_defconfig
make O=out-vp19 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- vp19-u2s.config
```

Build the static ARM64 init with

```sh
aarch64-linux-gnu-gcc -O2 -static -DARCH_ROOTFS_PROBE -DARCH_BOOT_SYSTEMD \
    tools/vp19/u2s-init.c tools/vp19/arch-rootfs.c -o out-vp19/init
```

Install that executable as `/init` in the VP19 recovery ramdisk. Provision
`/etc/u2s-control.key` in the ramdisk as a root-owned file with mode `0600`.
TESTER uses the same key. Package the kernel, ramdisk, and a VP19 DTB with
`tools/mkbootimg.py`. Use a U2S-enabled VP19 bootloader and a device tree with
`keep_bootcon` in its boot arguments.

After Arch starts, init sends `U2SSHELLREADY` and handles the authenticated
U2S Shell session. TESTER's cradle heartbeat starts and renews the 30-second
watchdog through `/dev/cradle`. Exiting the shell requests a reboot from init.

Init advertises `FILE_V2` for authenticated transfers in `/run/u2s-test`.
TESTER's Shell page accepts `:put LOCAL [REMOTE]` and `:get REMOTE [LOCAL]`.
Transfers use a separate operation slot and verify each block and the entire
file with CRC32. Uploads are published with mode `0600` after verification.
Repeat an interrupted transfer to resume from the saved partial file. Device
partials are kept in `/run` for the current boot. Legacy `PUT` and `GET`
remain available for older host tools.

When init advertises `FILE_CHUNK_65535`, the host can append `65535` to
`PUT2` or `GET2` to use one verified payload of up to 65,535 bytes per
window. Requests that omit the size use 768-byte blocks and a 12 KiB window.

## HyperOS recovery with native userdata

Build `sprd/dw99-hyperos-native.dtb` with `vp19-hyperos-native.config`.
Pass the resulting DTB to `tools/mkbootimg.py --dtb` and the matching VP19
HyperOS ramdisk to `--ramdisk`. The native DTB uses
`rdinit=/vp19-data-init` to load the bundled Mali module before Android
init starts SurfaceFlinger. The ramdisk provides `/vp19-data-init`,
`/vp19-mali.ko`, and `/vp19-init-config.ext4`.
