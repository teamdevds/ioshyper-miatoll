#!/bin/bash
# screenshot.sh [OUT.png]: what iOS shows now, during a run of start.sh (default $WORK/screen.png). Look at it before you
# share it: it is your phone's screen. A black one can mean the screen is asleep.
set -uo pipefail
TOP=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
WORK=${WORK:-$TOP/build/miatoll}
FB=${FASTBOOT:-fastboot} PYTHON=${PYTHON:-python3}
mkdir -p "$WORK"
out=${1:-$WORK/screen.png} raw=$WORK/screen.$$.raw
trap 'rm -f "$raw"' EXIT
die() { echo "screenshot.sh: $*" >&2; exit 1; }
# the picture first, then its size: the loader answers "screen" with the size of the picture it just took
timeout 30 "$FB" -s xnuloader oem screenshot 2>&1 | grep -q OKAY || die "no picture (is iOS running, with USB connected?)"
read -r width height stride <<< "$(timeout 20 "$FB" -s xnuloader getvar screen 2>&1 | sed -n 's/^screen: //p' | tr -d '\r')"
[ -n "${stride:-}" ] || die "the loader did not say the picture's size"
timeout 60 "$FB" -s xnuloader get_staged "$raw" >/dev/null 2>&1 || die "the picture was not fetched"
"$PYTHON" - "$raw" "$out" "$width" "$height" "$stride" <<'PY'
import struct
import sys
import zlib

raw, out = sys.argv[1:3]
width, height, stride = map(int, sys.argv[3:6])
data = open(raw, 'rb').read()
height = min(height, len(data) // stride)
rows = bytearray()
for y in range(height):
    line = data[y * stride:y * stride + width * 4]
    rgb = bytearray(width * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = line[2::4], line[1::4], line[0::4]     # BGRX
    rows += b'\0' + rgb


def chunk(kind, body):
    return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))


with open(out, 'wb') as f:
    f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b''))
print(out, width, 'x', height)
PY
