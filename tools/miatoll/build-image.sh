#!/bin/bash
# build-image.sh [system|root|small|all]: the Note 9S's images of iOS 27, on Linux. Writes nothing to a phone.
#
#   root     the small image's tree: what runs before iOS, our programs and libraries (darwin/userland/root26-darwin.sh)
#   small    that tree with this phone's firmware: $WORK/small.apfs, which start.sh and make-recovery.sh take
#   system   iOS's own files, pruned: $WORK/system27.apfs, for the partition "darwin" from its first block
#   all      root, system, root, small: system takes the jobs of a root run, and root the job cache of system's
#
# Needs: the kernel built (kernel/build.sh makes the cross compiler too), the IPSW unpacked (darwin/tools/unpack.sh) and
# the libraries built (darwin/userland/inj26.sh; Metal's plug-in with HAKIOS_METAL_CHIP=618).
#
#   IOS=DIR   the unpacked IPSW          FW=DIR    this phone's firmware (README.md lists the files)
#   WORK=DIR  where the images go (default ./build/miatoll)
#   MKAPFS=   apfsprogs' mkapfs          RC_JOBS=  other start-up jobs (darwin/userland/rc.jobs.ssh: with SSH)
set -euo pipefail
export HAKIOS; HAKIOS=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
export IOS=${IOS:?IOS=DIR: the unpacked IPSW}
export OBJ=${OBJ:-$IOS/obj} BOARD=   # (BOARD: none, the firmware is put in below)
WORK=${WORK:-$HAKIOS/build/miatoll}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
step=${1:-all}
die() { echo "build-image.sh: $*" >&2; exit 1; }

# the partition, from board.dts: iOS from block 0, the data volume from write-first on
read -r FIRST VAR_BLOCKS <<< "$(python3 - "$HAKIOS/arch/arm64/boot/dts/miatoll/board.dts" <<'PY'
import re
import sys
node = re.search(r'\bstorage\s*\{(.*?)\};', open(sys.argv[1]).read(), re.S).group(1)
first, last, var = (int(re.search(name + r'\s*=\s*<(\w+)>', node).group(1), 0) for name in ('first-lba', 'last-lba', 'write-first'))
print(var, last - first + 1 - var - 5)          # (five blocks short of the partition's end)
PY
)"
[ "${VAR_BLOCKS:-0}" -gt 0 ] || die "no storage { } in board.dts"

root() {
	echo "== the small image's tree (data volume: $VAR_BLOCKS blocks from block $FIRST)"
	(cd "$HAKIOS" && . darwin/userland/env.sh && VAR_APFS_BLOCKS=$VAR_BLOCKS bash darwin/userland/root26-darwin.sh) \
		> "$WORK/root.log" 2>&1 || { tail -25 "$WORK/root.log"; die "root failed ($WORK/root.log)"; }
}

small() {
	echo "== the small image"
	: "${FW:?FW=DIR: the firmware of your own phone (README.md)}"
	local f tree=$WORK/small-tree
	for f in ft8756.bin a615_zap.mdt a618_gmu.bin a630_sqe.fw aw8624_haptic.bin crbtfw32.tlv crnv32.bin adsp.mdt; do
		[ -f "$FW/$f" ] || die "no $FW/$f (README.md: the firmware)"
	done
	[ -d "$FW/sensors" ] || die "no $FW/sensors"
	[ -d "$IOS/root26-darwin-tree" ] || die "no $IOS/root26-darwin-tree: build-image.sh root first"
	(
		cd "$HAKIOS" && . darwin/userland/env.sh
		xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra \
			-I"$HAKIOS/lib/libmini" -Wl,-e,_start -Wl,-pagezero_size,0x100000000 \
			-o "$WORK/stage0dsu" "$HAKIOS/init/stage0dsu.c" "$OBJ/mini.o" "$OBJ/start.o"
		rm -rf "$tree"
		cp -a "$IOS/root26-darwin-tree" "$tree"
		cp "$WORK/stage0dsu" "$tree/sbin/launchd"
		"$LDID" -Cadhoc -S "$tree/sbin/launchd"
		mkdir -p "$tree/flash" "$tree/dev" "$tree/fw/sensors" "$tree/sensors-fw"
		cp "$FW"/ft8756.bin "$FW"/a615_zap.* "$FW"/a618_gmu.bin "$FW"/a630_sqe.fw "$FW"/aw8624_haptic.bin \
			"$FW"/crbtfw32.tlv "$FW"/crnv32.bin "$FW"/adsp.mdt "$FW"/adsp.b[0-9][0-9] "$tree/fw/"
		[ ! -f "$FW/a630_gmu.bin" ] || cp "$FW/a630_gmu.bin" "$tree/fw/"
		cp -a "$FW/sensors/." "$tree/fw/sensors/"
		(cd "$tree/fw/sensors" && find . -type f ! -name manifest | sed 's|^\./||' | LC_ALL=C sort > manifest)
		# compressed, but for fw/, which the drivers read in place
		python3 "$HAKIOS/tools/apfs/mkapfs.py" -z --plain fw -o "$WORK/small.apfs" hakios="$tree" | tail -1
	)
}

system() {
	echo "== iOS's system image"
	(cd "$HAKIOS" && . darwin/userland/env.sh && LAUNCHDAEMONS=$IOS/jobs26 METAL=1 FACEID_V165=none SYSTEM_EXTRA=$OBJ/system-extra \
		python3 darwin/tools/mkimage26.py --prune --metal "$WORK/system27.apfs") \
		> "$WORK/system.log" 2>&1 || { tail -25 "$WORK/system.log"; die "system failed ($WORK/system.log)"; }
	local bytes; bytes=$(stat -c %s "$WORK/system27.apfs")
	[ $((bytes % 4096)) = 0 ] && [ $((bytes / 4096)) -lt "$FIRST" ] || die "the system image does not fit below block $FIRST"
	echo "$((bytes / 4096)) blocks; the data volume begins at $FIRST"
}

case $step in
root | small | system) $step ;;
all) root; system; root; small ;;
*) die "usage: build-image.sh [system|root|small|all]" ;;
esac
ls -la "$WORK"/*.apfs 2>/dev/null || true
