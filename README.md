# iOS 27 on the Redmi Note 9S

An experimental port of iOS 27.0 (build 24A437) to the **Redmi Note 9S / Note 9 Pro India** (*curtana*, of the
*miatoll* family; Snapdragon 720G, 4 GB of RAM), beside Android. Apple's open-source XNU kernel runs on the phone
itself, with drivers for its hardware: this is not an emulator and not a theme.

It is [ios-hyper](https://github.com/melvincarroz/ios-hyper), the Xiaomi 17 Pro Max port, joined with
[HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) and the earlier work for this phone. Only what is
particular to the Note 9S was changed. [Credits](#credits) are below.

**Nothing of Apple's, Xiaomi's or Qualcomm's is in this repository.** No firmware, no system images. They are made on
your own computer, from Apple's IPSW and from files copied off your own phone.

> **This is not ready to install.** It is one developer's port, tested on one phone. It needs an unlocked boot loader
> and a new partition, and making that partition **erases Android's data**. The scripts that build the images and start iOS
> are here; the step that makes the partition and writes iOS to it is not, because a wrong number there can leave a phone
> that does not start. You can lose your data or your phone's system: anything you do with it is at your own risk.

## What works

As last seen on the phone, December 2026.

| Area | State |
| --- | --- |
| Starting | From the recovery partition, with no computer: Power + Volume Up starts iOS, a normal start is Android. The home screen comes after about 2 minutes |
| Display | 60 Hz, drawn by the phone's own GPU: Liquid Glass, blur, wallpapers and animations |
| Brightness | The slider, and Auto-Brightness from the light sensor |
| Touch and buttons | Multitouch; power and both volume keys; raise to wake |
| Rotation | From the accelerometer |
| Wi-Fi | Joins from Settings and joins again by itself after a restart |
| GPS | A position fix |
| Sound | The loudspeaker and the microphone |
| Flashlight | From Control Center |
| Vibration motor | The driver runs it; iOS's own haptic feedback does not reach it (see below) |
| Video | H.264 decoded by the processor (a test clip, every frame) |
| Storage | Apps, photos and settings are kept between restarts, on about 7 GB |
| Apps | Settings, Safari, Mail, Weather, Photos, Maps and Messages open; Spotlight and the keyboard work |
| Low Power Mode | Lowers the clocks of the processor and the GPU |

## What is only partly there

| Area | State |
| --- | --- |
| Smoothness | Not a steady 60 frames a second. Most openings of an app have a pause of about 0.3 s just before the animation, and the first minutes after a start are slow |
| Bluetooth | Turns on and finds devices. Pairing and audio have not been tested |
| Haptics and system sounds | iOS's haptic feedback and interface sounds did not work when last checked (11 December) |
| Battery | About 240 mA with the screen off, because the processor's deep sleep is off: it made the phone hang after 15 to 25 minutes. Charging is slow, about 0.5 A against Android's 1.6 to 1.9 A |

## What does not work

* Calls, SMS and mobile data: the code is here, not finished for this phone.
* The cameras and the fingerprint reader.
* Signing in to iCloud, and downloading from the App Store.

Not tested: the 3.5 mm jack.

## Known faults

* Once, a picture of Control Center showed two round buttons with slices missing. It did not come back in about 285 more
  pictures. The cause is not known; the boot argument `metal_fence=1` is the first suspect.
* iOS once ended by itself about four minutes after its start (25 December). The log of it was lost.
* The storage is small, and iOS's own logs and downloads can fill it.

If you see one of these, or another, please open an issue: say what was on the screen and how long after the start.

## How the drawing was made faster

The Adreno 618 draws a frame in 56 tiles, and repeated work in each tile costs the most. Each of these is off without
its boot argument, and the pictures were compared with it on and off:

| Boot argument | What it does |
| --- | --- |
| `metal_hidden=1` | Leaves out full-screen fills that a later one covers |
| `metal_crop=1` | Draws only the part of a closing app's layer that is used |
| `metal_keep=1` | Begins a frame with the background kept from the last one, when it is the same (home screen: 11.6 to 7.6 ms) |
| `metal_fence=1` | Waits for the GPU only in the tiles that need it (about 0.5 ms a frame) |

The code is in [components/metal/plugin](components/metal/plugin/README.md), its tests in `components/metal/plugin/tests`.

Not about drawing: `io_throttle_period_tier1=5 io_throttle_period_tier2=15 io_throttle_period_tier3=25` paces background
reads for flash instead of a hard disk (28 ms a read, not 228). Swipes were not measurably smoother with it.

## Where things are

| Directory | What |
| --- | --- |
| `arch/arm64/boot/dts/miatoll/` | This phone's board files: [what they hold and what to change](arch/arm64/boot/dts/miatoll/README.md) |
| `tools/miatoll/` | [Building the images and starting iOS](tools/miatoll/README.md), from a computer or from the recovery partition |
| `arch/arm64/` | The machine: `boot/` (the loader), `boot/dts/` (the boards), `kernel/`, `include/`, `configs/` |
| `drivers/` | The drivers (`board/`) and the IOKit stand-ins (`iokit/`) |
| `fs/` | Our APFS, read and written, and the file system in memory |
| `crypto/`, `security/` | The kernel's cryptography provider; the AMFI stand-in |
| `components/` | What makes a part of iOS work: Metal, Bluetooth, brightness, Mail, Spotlight, wallpaper, video |
| `kernel/` | The patches to Apple's release, and the tools that assemble, check and build the kernel |
| `darwin/`, `userland/` | The builders of the system image, and the programs added to it |
| `Documentation/` | Everything else ([layout.md](Documentation/layout.md) has the map) |

The Note 9S's own drivers in `drivers/board/`: `adreno_a618.c` (GPU), `ft8756.c` (touch), `speaker_tas2562.c`
(loudspeaker), `miatoll_battery.c`, `sm7150_mpss.c` (modem and Wi-Fi), `sm7150_adsp.c` (audio DSP), `sm7150_rpmh.c`
(power). [drivers.md](Documentation/drivers.md) lists the rest.

## Building

You need Linux (Ubuntu 24.04 under WSL was used here), LLVM, Apple's IPSW for the iPhone12,1 and your own phone's
firmware.

1. The kernel: `kernel/build.sh`.
2. The loader: `arch/arm64/boot/build.sh`.
3. The system image: `darwin/userland/inj26.sh`, then `darwin/userland/root26-darwin.sh`.

For this phone, `tools/miatoll/build-image.sh` does the third step with its settings, and
[tools/miatoll](tools/miatoll/README.md) goes on from there to starting it.

[building.md](Documentation/building.md) says what each one needs, [boot-args.md](Documentation/boot-args.md) what the boot
arguments do, and [porting.md](Documentation/porting.md) how to begin with another phone.

[ios-hyper-guide.md](Documentation/ios-hyper-guide.md) and [README.zh.md](README.zh.md) are ios-hyper's own and are about
the Xiaomi 17 Pro Max: **do not follow their phone steps on a Note 9S.**

## Credits

* [ios-hyper](https://github.com/melvincarroz/ios-hyper) by melvincarroz: the iOS 27 port this one follows.
* [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) by oosexgang: the kernel, the loader and the user space under both.
* [hakios_kernel_google_sunfish](https://github.com/lopro104/hakios_kernel_google_sunfish) by lopro104: the Pixel 4a port,
  whose chip is this one's near relative.
* [hakios-sm7125](https://github.com/qdizax-w/hakios-sm7125) by qdizax-w: iOS 16.5 on this same phone, where many of its hardware
  values come from.
* [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium): the phone's UEFI.

[NOTICE.md](NOTICE.md) lists every project used, with its licence.

## Licence

There is no one licence for the whole. What extends Apple's kernel and what came from HakiOS is under the
[Apple Public Source License 2.0](LICENSES/other/APSL-2.0); the tools and documents written for it are
[MIT](LICENSES/preferred/MIT); some files are under others, the GPL among them, and say so at their top.
Read [NOTICE.md](NOTICE.md) before you reuse a part.

An unofficial project, not connected with Apple, Xiaomi or Qualcomm. iOS and iPhone are Apple's trademarks.
