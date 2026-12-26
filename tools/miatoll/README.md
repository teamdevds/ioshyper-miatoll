# tools/miatoll: starting iOS on the Redmi Note 9S (SM7125)

| File | What it does |
| --- | --- |
| `build-image.sh` | Makes the system image and the small image, on Linux |
| `start.sh` | Starts iOS from a PC over USB, with nothing flashed; ends it cleanly and fetches the log |
| `gate.sh` | Says from a log whether a run came through whole |
| `screenshot.sh` | The phone's screen as a PNG, during a run |
| `make-recovery.sh` | Makes the recovery image that starts iOS without a PC |
| `cmdline.txt` | The boot arguments both ways of starting use |
| `mkrec_miatoll.py`, `avb_rec.py` | The parts of the recovery image, called by `make-recovery.sh` |
| `measure.sh` | On the phone, over SSH: locks it and takes 12 samples of the battery's current |
| `hook_arm_init.py` | `deep_idle=2`, parked: the phone hangs after 15 to 25 minutes |

> **Not here: making the partition `darwin` and writing iOS to it.** That was done once, by hand, on one phone, and erased
> Android's data. A wrong number there can leave a phone that does not start, so no script is offered for it. Everything
> below supposes the partition is there, and that `storage { }` in
> [board.dts](../../arch/arm64/boot/dts/miatoll/README.md) describes yours. The `loader` step alone does not need it.

## What you need

Everything goes in one directory, `WORK` (by default `build/miatoll`, which git ignores):

| File | From |
| --- | --- |
| `kernel` | `kernel/build.sh` |
| `loader.efi` | `LOADER_CFLAGS="-DPAYLOAD_BASE=0xB0000000ULL -DUSB_KEEP_BELOW=0xC0000000ULL" arch/arm64/boot/build.sh` |
| `boot.img` | The phone's UEFI with the loader in it (below) |
| `small.apfs` | `build-image.sh` |

`boot.img`: build Mu-Silicium 3.6 for the phone (`build_uefi.py -d miatoll -m 1`), put `SILICIUM_UEFI.fd`,
`BootShim.bin` and `device-tree.dtb` in `UEFI`, and:

```sh
arch/arm64/boot/mkpayload.py -o build/miatoll/loader.xnup --usb loader.efi=build/miatoll/loader.efi
arch/arm64/boot/mkboot.py --board miatoll --uefi UEFI -p build/miatoll/loader.xnup -o build/miatoll/boot.img
```

The firmware, `FW`, is copied off **your own phone**, and is not for publishing:

| File | On the phone |
| --- | --- |
| `adsp.mdt`, `adsp.bNN` | the modem partition, `image/` |
| `crbtfw32.tlv`, `crnv32.bin` | the bluetooth partition, `image/` |
| `aw8624_haptic.bin`, `a615_zap.*`, `a618_gmu.bin`, `a630_sqe.fw` | `/vendor/firmware` |
| `ft8756.bin` | Xiaomi's firmware of the FT8756 touch controller |
| `sensors/` | `/vendor/etc/sensors` and `/sys/devices/soc0` |

`build-image.sh small` was checked against the image in use. The `root` and `system` steps are the commands that image was
made with, but have not been run again in this tidied form.

Wi-Fi also needs the modem's firmware in a container on `darwin`, for which there is no script here yet.

## Starting from a PC

```sh
tools/miatoll/start.sh loader       # first: does the loader come up?
tools/miatoll/start.sh ios 600      # iOS for ten minutes
```

End a run with `touch build/miatoll/stop-now`, not by restarting the phone: the clean end saves the data volume.

## Starting without a PC

1. Copy the whole recovery partition off the phone, and keep the copy. It is the way back.
2. `tools/miatoll/make-recovery.sh stock-recovery.img ios-recovery.img`
3. Try the same kernel and image with `start.sh ios` first.
4. In fastboot: `fastboot flash recovery ios-recovery.img`

Power + Volume Up, or `adb reboot recovery`, starts iOS; the next start is Android's. **Do not use
`fastboot reboot recovery`:** with an older loader every start after it was iOS's.

To go back: `fastboot flash recovery stock-recovery.img`. A recovery image without the footer that `avb_rec.py` adds
makes Xiaomi's boot loader say "The system has been destroyed"; flashing the stock one again puts that right.

## Private

`tools/identity.py` makes a random seed for your phone the first time and keeps it in your home directory: iOS's serial
numbers and addresses come from it. The logs, the recovery image and the small image hold the seed or your phone's
firmware, and the logs your Wi-Fi network's name and addresses: do not publish them.
