#!/usr/bin/env python3
"""mkrec_miatoll.py (2026-12-20): mkrecovery.py for the Note 9S: a v1 boot image (2 KB pages), the shim's UEFI 2 MB,
and RD_RESIDENT's layout (the small image resident, the payload the kernel alone + the boot arguments).
  usb:       mkrec_miatoll.py usb BASE LOADER.efi OUT            (the loader, USB only: as boot27-miatoll.img)
  recovery:  mkrec_miatoll.py rec BASE LOADER.efi KERNEL RESIDENT CMDLINE_FILE OUT [MAX]"""
import gzip, struct, sys, zlib
SHIM, FD, AUTOBOOT_OFFSET, ALIGN, PAYLOAD_MAX = 176, 0x200000, 0x800000, 4096, 0x04000000

def fnv(data, h=0xcbf29ce484222325):
    p, m = 0x100000001b3, 0xffffffffffffffff
    for b in data:
        h = ((h ^ b) * p) & m
    return h

def pad(b, n=ALIGN):
    return b + b'\0' * (-len(b) % n)

def xnup(items, extra=()):
    body = b''
    for name, data in list(items) + list(extra):
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body

def boot_with_payload(base, payload):
    d = open(base, 'rb').read()
    assert d[:8] == b'ANDROID!' and struct.unpack_from('<I', d, 40)[0] == 1
    page = struct.unpack_from('<I', d, 36)[0]
    ks, rs = struct.unpack_from('<II', d, 8)[0], struct.unpack_from('<I', d, 16)[0]
    padp = lambda n: n + (-n % page)
    o = zlib.decompressobj(31)
    raw = o.decompress(d[page:page + ks]); dtb = o.unused_data
    assert raw[SHIM + FD:SHIM + FD + 4] == b'XNUP', 'no XNUP after the UEFI image'
    rd = d[page + padp(ks):page + padp(ks) + rs]
    rest = d[page + padp(ks) + padp(rs):]
    kernel = gzip.compress(raw[:SHIM + FD] + payload, compresslevel=9, mtime=0) + dtb
    hdr = bytearray(d[:page]); struct.pack_into('<I', hdr, 8, len(kernel))
    return bytes(hdr) + kernel + b'\0' * (-len(kernel) % page) + rd + b'\0' * (-rs % page) + rest

mode = sys.argv[1]
if mode == 'usb':
    base, loader, out = sys.argv[2:5]
    img = boot_with_payload(base, xnup([('loader.efi', open(loader, 'rb').read()), ('usb', b'1\0')]))
    open(out, 'wb').write(img); print(out, len(img))
else:
    base, loader, kernel, resident, cmdf, out = sys.argv[2:8]
    mx = int(sys.argv[8]) if len(sys.argv) > 8 else 134217728
    boot = boot_with_payload(base, xnup([('loader.efi', open(loader, 'rb').read()), ('autoboot', b'recovery\0'), ('usb', b'1\0')]))
    assert len(boot) <= AUTOBOOT_OFFSET, len(boot)
    res = open(resident, 'rb').read()
    cmd = open(cmdf).read().strip().encode() + b'\0'
    run = xnup([('kernel', open(kernel, 'rb').read())], [('cmdline', cmd)])
    assert len(run) <= PAYLOAD_MAX
    rf, pf = fnv(res), fnv(run)
    head = struct.pack('<8sIIQQQQQQ64s', b'IOSHBOOT', 1, 136, ALIGN, len(res), rf, ALIGN + len(pad(res)), len(run), pf, b'iOS 27 Note 9S')
    head += struct.pack('<Q', fnv(head))
    img = pad(boot, AUTOBOOT_OFFSET) + pad(head) + pad(res) + pad(run)
    assert len(img) <= mx, (len(img), mx)
    open(out, 'wb').write(img); print(out, len(img), 'of', mx, '(boot', len(boot), 'resident', len(res), 'payload', len(run), ')')
