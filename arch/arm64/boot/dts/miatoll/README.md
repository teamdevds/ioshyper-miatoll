# Redmi Note 9S / Note 9 Pro India (curtana), `miatoll`

| | |
| --- | --- |
| Device | Redmi Note 9S / Note 9 Pro India (curtana); 1080 x 2400, 60 Hz, 4 GB of RAM |
| SoC | Snapdragon 720G (SM7125, atoll); `soc.dtsi` |
| State | iOS 27.0 (24A437) to the home screen and in use, from the recovery partition; last seen 26 December 2026 |

What works and what does not is in the [README](../../../../../README.md) at the top. The other phones of the miatoll family
(joyeuse, excalibur, gram) have not been tried.

## Change this before you use it

`storage { }` in `board.dts` describes the `darwin` partition **of one phone**: its GUID and its first and last blocks.
Yours will differ. The kernel writes to the phone's flash from `write-first` on in that partition, so put in the values
of your own partition, read from your own phone, and never guess them.

The partition was made from the end of Android's `userdata` (15 GiB). That erases Android's data.

## Where the values come from

The Mu-Silicium `miatoll` tree, the Darwin 16.5 port of the same phone (qdizax-w), Linux's sc7180 drivers, and what was
measured on the phone. The comment beside each value in `board.dts` and `soc.dtsi` says which.

## What a boot needs besides these files

Mu-Silicium's UEFI for the phone, and firmware taken from your own phone: touch, audio, vibration, Wi-Fi and
Bluetooth. None of it is in this repository. The recovery image is made with
[tools/miatoll](../../../../../tools/miatoll/README.md). The scripts around these steps are not published, so this
package and the repository alone do not yet reproduce the whole boot.
