#!/bin/bash
# make-recovery.sh STOCK_RECOVERY.img OUT.img: the recovery partition's image that starts iOS with no PC. It only makes
# the file; README.md says how to flash it, and how to go back.
#
# STOCK_RECOVERY.img is the recovery that is on your phone now (LineageOS's, or Xiaomi's), whole: its verified-boot footer
# is copied from. KEEP IT: flashing it again is the way back.
#
#   WORK=DIR   where boot.img, loader.efi, kernel and small.apfs are (default ./build/miatoll)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
WORK=${WORK:-$TOP/build/miatoll} PYTHON=${PYTHON:-python3}
die() { echo "make-recovery.sh: $*" >&2; exit 1; }
[ $# = 2 ] || die "usage: make-recovery.sh STOCK_RECOVERY.img OUT.img"
stock=$1 out=$2
for f in "$stock" "$WORK/boot.img" "$WORK/loader.efi" "$WORK/kernel" "$WORK/small.apfs"; do [ -f "$f" ] || die "no $f"; done
[ ! "$stock" -ef "$out" ] || die "OUT would overwrite the stock recovery"
SIZE=134217728                  # the recovery partition of this phone, 128 MB
SEED=${IDENTITY_SEED:-$("$PYTHON" "$TOP/tools/identity.py" miatoll | tr -d '\r' | sed -n 's/^identity=//p')}
[[ $SEED =~ ^[0-9a-fA-F]{16}$ ]] || die "no seed from tools/identity.py"
tmp=$(mktemp -d "$WORK/recovery.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

"$PYTHON" - "$stock" "$tmp/vbmeta" <<'PY'
import struct
import sys
data = open(sys.argv[1], 'rb').read()
magic, _, _, _, offset, size = struct.unpack('>4sIIQQQ', data[-64:-28])
if magic != b'AVBf' or data[offset:offset + 4] != b'AVB0':
    raise SystemExit('make-recovery.sh: no AVB footer at the end of the stock recovery: is it the whole partition?')
open(sys.argv[2], 'wb').write(data[offset:offset + size])
PY
echo "$(cat "$HERE/cmdline.txt") identity=$SEED" > "$tmp/cmdline"
"$PYTHON" "$HERE/mkrec_miatoll.py" rec "$WORK/boot.img" "$WORK/loader.efi" "$WORK/kernel" "$WORK/small.apfs" "$tmp/cmdline" "$tmp/plain.img"
"$PYTHON" "$HERE/avb_rec.py" "$tmp/plain.img" "$tmp/vbmeta" $SIZE "$out"

# read back: the kernel and the image are in it as they are, and it is as long as the partition
"$PYTHON" - "$out" "$WORK/kernel" "$WORK/small.apfs" $SIZE <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
assert len(data) == int(sys.argv[4]), 'wrong length'
for path in sys.argv[2:4]:
    assert open(path, 'rb').read() in data, path + ' is not in it as it is'
print('checked: kernel and small image inside, the partition\'s length')
PY
echo "$out holds your phone's seed and firmware: do not publish it."
