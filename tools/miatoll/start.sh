#!/bin/bash
# start.sh: iOS on the Note 9S from a PC, over USB, with nothing flashed: the loader, the kernel and the small image go
# into the phone's RAM. The kernel reads iOS from the partition "darwin" and writes only to the data volume in it.
#
#   tools/miatoll/start.sh loader        the loader alone: what it sees of the phone (screen, memory), then Android again
#   tools/miatoll/start.sh ios [SECS]    iOS for SECS seconds (default 600), a clean end, the kernel's log, Android again
#
# Begin with the phone in Android (USB debugging on) or in its bootloader. Linux, or Git Bash on Windows.
#
#   WORK=DIR         where boot.img, kernel and small.apfs are (default ./build/miatoll; README.md says how to make them)
#   KERNEL=, IMAGE=, LOADER_IMG=         another file for one run
#   EXTRA_ARGS="a=1 b=2"                 boot arguments; a KEY=VALUE replaces that key of cmdline.txt
#   ADB=, FASTBOOT=, PYTHON=             the programs, when they are not in PATH
#   LOW_BATTERY_OK=1                     begin below 30%
#
# To end a run early: touch $WORK/stop-now. Restarting the phone instead is a power cut to iOS's data volume.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
WORK=${WORK:-$TOP/build/miatoll}
ADB=${ADB:-adb} FB=${FASTBOOT:-fastboot} PYTHON=${PYTHON:-python3}
MODE=${1:-loader} SECS=${2:-600}
LDR=${LOADER_IMG:-$WORK/boot.img} KERNEL=${KERNEL:-$WORK/kernel} IMAGE=${IMAGE:-$WORK/small.apfs}

die() { echo "start.sh: $*" >&2; exit 1; }
case $MODE in loader | ios) ;; *) die "usage: start.sh loader | ios [SECS]" ;; esac
case $SECS in '' | *[!0-9]*) die "SECS is a number of seconds" ;; esac
[ -f "$LDR" ] || die "no $LDR (README.md: the loader's boot image)"
if [ "$MODE" = ios ]; then
	[ -f "$KERNEL" ] || die "no $KERNEL"
	[ -f "$IMAGE" ] || die "no $IMAGE"
fi
for program in "$ADB" "$FB" "$PYTHON" timeout; do command -v "$program" >/dev/null || die "no program $program"; done
mkdir -p "$WORK/logs"
LOG=$WORK/logs/$(date +%Y%m%d-%H%M%S)-$MODE.txt
say() { echo "[$(date +%T)] $*" | tee -a "$LOG"; }
fbl() { timeout 30 "$FB" -s xnuloader "$@" 2>&1; }

state() {
	local seen; seen=$(timeout 10 "$FB" devices 2>/dev/null)
	if grep -q xnuloader <<< "$seen"; then echo loader
	elif grep -q fastboot <<< "$seen"; then echo fastboot
	elif timeout 10 "$ADB" get-state 2>/dev/null | grep -q device; then echo android
	else echo absent; fi
}
wait_for() { # wait_for STATE SECS
	local i; for ((i = 0; i < $2; i += 2)); do [ "$(state)" = "$1" ] && return 0; sleep 2; done; return 1
}
result() { fbl getvar result | tr -d '\r' | sed -n 's/^result: //p'; }

# ---- the arguments, before the phone is touched
if [ "$MODE" = ios ]; then
	ARGS=$(cat "$HERE/cmdline.txt")
	# this phone's own seed: its serial numbers and addresses are made from it (tools/identity.py keeps it in your
	# home directory). It is not for a repository, nor for a log you share.
	SEED=${IDENTITY_SEED:-$("$PYTHON" "$TOP/tools/identity.py" miatoll | tr -d '\r' | sed -n 's/^identity=//p')}
	[[ $SEED =~ ^[0-9a-fA-F]{16}$ ]] || die "no seed from tools/identity.py"
	for kv in ${EXTRA_ARGS:-}; do
		case $kv in *=*) ARGS=$(sed "s/ ${kv%%=*}=[^ ]*/ /g" <<< " $ARGS ") ;; esac
	done
	ARGS="$(echo $ARGS) identity=$SEED ${EXTRA_ARGS:-}"
fi

# ---- to the bootloader
case $(state) in
android)
	battery=$(timeout 10 "$ADB" shell dumpsys battery 2>/dev/null | tr -d '\r')
	level=$(awk '$1 == "level:" {print $2}' <<< "$battery")
	mv=$(awk '$1 == "voltage:" {print $2}' <<< "$battery")
	ua=$(timeout 10 "$ADB" shell cmd battery get current_now 2>/dev/null | tr -d '\r' | grep -E '^-?[0-9]+$')
	# Android can come back from iOS with an old percentage: the voltage at rest must agree (130 mOhm; 3800 mV is about 30%)
	rest=$((${mv:-0} + ${ua:-0} / 1000 * 130 / 1000))
	if [ -z "${LOW_BATTERY_OK:-}" ] && { [ "${level:-0}" -lt 30 ] || [ "$rest" -lt 3800 ]; }; then
		die "battery ${level:-?}%, $rest mV at rest: charge it first (or LOW_BATTERY_OK=1)"
	fi
	say "battery ${level:-?}%, $rest mV at rest; to the bootloader"
	"$ADB" reboot bootloader
	wait_for fastboot 60 || die "the phone did not reach its bootloader" ;;
fastboot) ;;
loader) die "a loader or iOS is running already: end it first (fastboot -s xnuloader oem stop)" ;;
*) die "no phone on USB (Android with USB debugging on, or its bootloader)" ;;
esac
product=$(timeout 10 "$FB" getvar product 2>&1 | awk '/^product:/ {print $2}' | tr -d '\r')
[ "$product" = curtana ] || die "fastboot says product '$product', not curtana: nothing was started"

# ---- the loader
say "starting the loader from RAM"
for _ in 1 2; do
	timeout 40 "$FB" boot "$LDR" 2>&1 | tee -a "$LOG" | grep -q OKAY && wait_for loader 40 && break
	sleep 3
done
[ "$(state)" = loader ] || die "the loader did not appear on USB: hold Power to restart the phone"
{
	echo "--- screen"; fbl getvar screen
	echo "--- memory"; fbl oem memmap
	echo "--- log"; fbl oem log; fbl get_staged "$WORK/log.tmp" >/dev/null
	tr -d '\0' < "$WORK/log.tmp"; rm -f "$WORK/log.tmp"
} >> "$LOG" 2>&1
say "the loader is up"

# ---- iOS
if [ "$MODE" = ios ]; then
	rm -f "$WORK/stop-now"
	if ! "$PYTHON" "$TOP/arch/arm64/boot/mkpayload.py" -o "$WORK/payload.bin" --usb kernel="$KERNEL" \
		"--cmdline=$ARGS epoch=$(($(date +%s) + 12))" >/dev/null; then
		fbl reboot >/dev/null; die "the payload was not made; the phone goes back to Android"
	fi
	say "sending the small image and the kernel"
	sent=1
	{ fbl oem ramdisk && fbl stage "$IMAGE" && fbl stage "$WORK/payload.bin"; } >> "$LOG" || sent=0
	rm -f "$WORK/payload.bin"
	if [ $sent = 0 ]; then fbl reboot >/dev/null; die "sending failed ($LOG); the phone goes back to Android"; fi
	say "starting iOS, for $SECS s (touch $WORK/stop-now to end it sooner)"
	fbl oem run >> "$LOG"
	ended=""
	for ((w = 0; w < SECS; w += 10)); do
		sleep $((SECS - w < 10 ? SECS - w : 10))
		if [ -f "$WORK/stop-now" ]; then rm -f "$WORK/stop-now"; say "stop-now: ending the run"; break; fi
		case $(result) in returned*) ended=1; say "iOS ended by itself after about $((w + 10)) s"; break ;; esac
	done
	if [ -z "$ended" ]; then
		# the clean end: the kernel saves the data volume, stops the GPU, Wi-Fi and the DSPs, and returns to the loader
		say "asking for a clean end"
		fbl oem stop >> "$LOG"
		r=""; for ((i = 0; i < 90; i += 2)); do r=$(result); case $r in returned*) break ;; esac; sleep 2; done
		case $r in returned*) say "ended cleanly after $i s" ;; *) say "no clean end in 90 s: restarting anyway" ;; esac
	fi
	{
		echo "--- the kernel's log"; fbl oem log; fbl get_staged "$WORK/log.tmp" >/dev/null
		tr -d '\0' < "$WORK/log.tmp"; rm -f "$WORK/log.tmp"
	} >> "$LOG" 2>&1
fi

say "restarting to Android"
fbl reboot >> "$LOG" || say "no answer: hold Power about 15 s"
say "log: $LOG (it names your Wi-Fi network and holds the seed: do not publish it as it is)"
[ "$MODE" = loader ] || bash "$HERE/gate.sh" "$LOG"
