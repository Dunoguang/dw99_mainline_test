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
