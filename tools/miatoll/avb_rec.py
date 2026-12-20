import hashlib, os, struct, sys
HDR = '>4sIIQQIQQQQQQQQQQQII48s80s'
img = open(sys.argv[1], 'rb').read(); stock = open(sys.argv[2], 'rb').read(); P = int(sys.argv[3]); out_path = sys.argv[4]
n = img.find(b'IOSHBOOT')
assert n == 0x800000
# the boot part: header + kernel(+dtb) + ramdisk, page 2048, as the bootloader reads it
page = struct.unpack_from('<I', img, 36)[0]; ks, rs = struct.unpack_from('<I', img, 8)[0], struct.unpack_from('<I', img, 16)[0]
up = lambda x: (x + page - 1) // page * page
bootlen = page + up(ks) + up(rs)
f = struct.unpack(HDR, stock[:256]); auth, do, ds, rb = f[3], f[14], f[15], f[16]
p = 256 + auth + do; props = b''
while p < 256 + auth + do + ds:
    tag, m = struct.unpack_from('>QQ', stock, p)
    if tag == 0: props += stock[p:p + 16 + m]
    p += 16 + m
salt = os.urandom(32); data = img[:bootlen]
digest = hashlib.sha256(salt + data).digest()
body = struct.pack('>Q32sIIII60s', len(data), b'sha256', 8, 32, 32, 0, b'') + b'recovery' + salt + digest
body += b'\0' * (-len(body) % 8)
aux = struct.pack('>QQ', 2, len(body)) + body + props
dsz = len(aux); aux += b'\0' * (-len(aux) % 64)
vb = struct.pack(HDR, b'AVB0', 1, 0, 0, len(aux), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, dsz, rb, 0, 0, b'avbtool 1.3.0 (miatoll)', b'') + aux
off = (bootlen + 4095) // 4096 * 4096
assert off + len(vb) <= 0x800000 and img[off:off + len(vb)].count(0) == len(vb)
assert len(img) <= P - 4096
out = bytearray(img) + bytearray(P - len(img)); out[off:off + len(vb)] = vb
out[-64:] = struct.pack('>4sIIQQQ28s', b'AVBf', 1, 0, bootlen, off, len(vb), b'')
open(out_path, 'wb').write(out)
print(out_path, len(out), 'boot part', bootlen, 'vbmeta', len(vb), '@', hex(off), 'rollback', rb)
