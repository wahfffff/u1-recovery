import struct, sys, zlib

W, H = 480, 800
raw = open(sys.argv[1], 'rb').read()
assert len(raw) >= W * H * 4, len(raw)

# fb0 is 32bpp little-endian BGRA in memory.
rows = []
for y in range(H):
    off = y * W * 4
    line = bytearray(b'\x00')
    for x in range(W):
        b, g, r, a = raw[off:off + 4]
        line += bytes((r, g, b))
        off += 4
    rows.append(bytes(line))

def chunk(tag, data):
    return (struct.pack('>I', len(data)) + tag + data +
            struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff))

png = b'\x89PNG\r\n\x1a\n'
png += chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))
png += chunk(b'IDAT', zlib.compress(b''.join(rows), 9))
png += chunk(b'IEND', b'')
open(sys.argv[2], 'wb').write(png)
print('wrote', sys.argv[2], len(png), 'bytes')
