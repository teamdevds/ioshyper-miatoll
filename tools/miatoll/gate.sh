#!/bin/bash
# gate.sh LOG: did this run of iOS (start.sh) come through whole? PASS, or FAIL and why (exit 1).
# Try a new kernel with KERNEL=, and make it the usual one only after it passes.
L=${1:?usage: gate.sh LOG}; bad=""
[ -r "$L" ] || { echo "gate.sh: no $L" >&2; exit 2; }
c() { grep -a -c "$1" "$L"; }
[ "$(c 'SpringBoard\[')" -gt 0 ] || bad="$bad; no home screen"
# (an address reported by the network test, which comes some minutes in, or a connection made over Wi-Fi before that)
grep -aE 'inet [0-9]+\.[0-9]+\.' "$L" | grep -qvE 'inet (127|0|169\.254)\.' ||
	grep -qaE 'tcp connected: .*interface: en0' "$L" || bad="$bad; no Wi-Fi"
[ "$(c 'lsd.*signal 6\|userabort: lsd')" -eq 0 ] || bad="$bad; lsd aborts"
[ "$(c 'apfs.*EIO')" -eq 0 ] || bad="$bad; data volume errors (EIO)"
[ "$(c "a commit's writes failed")" -eq 0 ] || bad="$bad; a commit failed (writes stopped)"
[ "$(c 'REFUSED: a tree node\|damaged node\|read check: ')" -eq 0 ] || bad="$bad; damaged or refused tree node"
[ "$(c 'panic(')" -eq 0 ] || bad="$bad; panic"
[ "$(c 'var: the run is ending')" -gt 0 ] || bad="$bad; no clean end"
[ "$(c 'no more writing this run')" -eq 0 ] || bad="$bad; the backlight driver stopped writing"
if [ "$(c 'backlight: the display off')" -gt 0 ] && [ "$(c 'wled: dark')" -eq 0 ]; then bad="$bad; display off but still lit"; fi
if [ -z "$bad" ]; then echo "GATE: PASS"; exit 0; fi
echo "GATE: FAIL${bad}"; exit 1
