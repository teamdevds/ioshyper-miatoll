# tools/miatoll (Redmi Note 9S / 9 Pro, SM7125): iOS without a PC, and battery measuring

- `mkrec_miatoll.py rec BOOT.img LOADER.efi KERNEL RESIDENT.apfs CMDLINE_FILE OUT.img` -- the recovery
  partition's image: the loader (built with autoboot; v1 boot image, 2 KB pages, 2 MB UEFI image) and,
  8 MB in, the IOSHBOOT bundle (the resident system image, the kernel, the boot arguments). The loader
  starts it from the `recovery` partition and clears a leftover "boot-recovery" in misc (autoboot.c
  misc_clear_recovery), so iOS starts once and the next start is Android's.
  `mkrec_miatoll.py usb BOOT.img LOADER.efi OUT.img`: the loader alone, for `fastboot boot`.
- `avb_rec.py IMAGE STOCK_VBMETA 134217728 OUT.img` -- the AVB footer Xiaomi's boot loader insists on for
  recovery (without it: "The system has been destroyed"). STOCK_VBMETA is the vbmeta of the stock/Lineage
  recovery image's own footer (its last 64 bytes say where): its rollback index and properties are copied,
  the hash descriptor is ours, unsigned (algorithm NONE), as Lineage's.
  Flash: `fastboot flash recovery OUT.img`; start with Power + Volume Up or `adb reboot recovery`.
  Never `fastboot reboot recovery` with a loader without misc_clear_recovery.
- `measure.sh` (run on the phone over SSH): locks it, suspends USB input 200 s, 12 samples of battery mA.
- `hook_arm_init.py [XNU_SRC]` -- deep_idle=2 (core power-off idle, psci_smp.c) needs arm_init_idle_cpu()
  to call psci_smp_idle_resume(); apply after kernel/assemble.sh. PARKED 2026-12-20: hangs after 15-25 min.
