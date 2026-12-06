#!/usr/bin/env python3
"""Android boot image v0/v1 reader/writer for the U1 (MT6750).

Round-trip is the contract: `unpack` then `pack` on an untouched image must
reproduce it byte for byte, otherwise some field is not being carried and any
image built from parts is subtly not what the bootloader expects.

Header layout used here (AOSP bootimg.h):
    0   magic "ANDROID!"
    8   kernel_size            12  kernel_addr
    16  ramdisk_size           20  ramdisk_addr
    24  second_size            28  second_addr
    32  tags_addr              36  page_size
    40  header_version         44  os_version
    48  name[16]               64  cmdline[512]
    576 id[8] (SHA-1)          584 extra_cmdline[1024]
    v1: 1632 recovery_dtbo_size, 1636 recovery_dtbo_offset(u64), 1644 header_size
        1648 dtb_size, 1652 dtb_addr(u64)
"""
import hashlib
import struct
import sys

PAGE_DEFAULT = 2048
HDR_V1_SIZE = 1648


def align(n, a):
    return (n + a - 1) // a * a


class BootImage:
    def __init__(self, raw):
        if raw[:8] != b'ANDROID!':
            raise ValueError('not a boot image')
        self.raw = raw
        u = lambda o: struct.unpack_from('<I', raw, o)[0]
        self.kernel_size = u(8)
        self.kernel_addr = u(12)
        self.ramdisk_size = u(16)
        self.ramdisk_addr = u(20)
        self.second_size = u(24)
        self.second_addr = u(28)
        self.tags_addr = u(32)
        self.page_size = u(36) or PAGE_DEFAULT
        self.header_version = u(40)
        self.os_version = u(44)
        self.name = raw[48:64].split(b'\x00')[0]
        self.cmdline = raw[64:576].split(b'\x00')[0]
        self.id = raw[576:596]

        p = self.page_size
        off = p
        self.kernel = raw[off:off + self.kernel_size]
        off = align(off + self.kernel_size, p)
        self.ramdisk = raw[off:off + self.ramdisk_size]
        off = align(off + self.ramdisk_size, p)
        self.second = raw[off:off + self.second_size]
        off = align(off + self.second_size, p)

        self.dtbo = b''
        self.dtb = b''
        end = off
        if self.header_version >= 1:
            dsize = u(1632)
            doff = struct.unpack_from('<Q', raw, 1636)[0]
            if dsize and doff:
                self.dtbo = raw[doff:doff + dsize]
                end = align(doff + dsize, p)
            bsize = u(1648)
            baddr = struct.unpack_from('<Q', raw, 1652)[0]
            self.dtb_addr = baddr
            if bsize:
                # dtb is appended after dtbo (or after second stage when no dtbo)
                pos = align(align(end, p), p)
                self.dtb = raw[pos:pos + bsize]
                end = align(pos + bsize, p)
        else:
            self.dtb_addr = 0

        # This vendor appends an X.509 blob after the dtbo (5,009 bytes here).
        # It is not described by any header field, so the only way to keep a
        # rebuild faithful is to carry whatever follows the described content.
        self.tail = raw[end:]

    def build(self, kernel=None, ramdisk=None, dtbo=None, cmdline=None,
              keep_id=True, keep_tail=True):
        kernel = self.kernel if kernel is None else kernel
        ramdisk = self.ramdisk if ramdisk is None else ramdisk
        dtbo = self.dtbo if dtbo is None else dtbo
        cmdline = self.cmdline if cmdline is None else cmdline
        p = self.page_size

        hdr = bytearray(p)
        hdr[0:8] = b'ANDROID!'
        struct.pack_into('<I', hdr, 8, len(kernel))
        struct.pack_into('<I', hdr, 12, self.kernel_addr)
        struct.pack_into('<I', hdr, 16, len(ramdisk))
        struct.pack_into('<I', hdr, 20, self.ramdisk_addr)
        struct.pack_into('<I', hdr, 24, 0)
        struct.pack_into('<I', hdr, 28, self.second_addr)
        struct.pack_into('<I', hdr, 32, self.tags_addr)
        struct.pack_into('<I', hdr, 36, p)
        struct.pack_into('<I', hdr, 40, max(self.header_version, 1 if dtbo else 0))
        struct.pack_into('<I', hdr, 44, self.os_version)
        hdr[48:48 + len(self.name)] = self.name
        hdr[64:64 + len(cmdline)] = cmdline

        body = bytearray(kernel)
        body += b'\x00' * (align(len(body), p) - len(body))
        body += ramdisk
        body += b'\x00' * (align(len(body), p) - len(body))

        dtbo_off = p + len(body)
        if dtbo:
            body += dtbo
            body += b'\x00' * (align(len(body), p) - len(body))

        struct.pack_into('<I', hdr, 1632, len(dtbo))
        struct.pack_into('<Q', hdr, 1636, dtbo_off if dtbo else 0)
        struct.pack_into('<I', hdr, 1644, HDR_V1_SIZE)
        struct.pack_into('<I', hdr, 1648, 0)
        struct.pack_into('<Q', hdr, 1652, 0)

        if keep_tail and self.tail:
            body += self.tail.rstrip(b'\x00')
            body += b'\x00' * (align(len(body), p) - len(body))

        hdr[576:596] = self.id if keep_id else hashlib.sha1(kernel + ramdisk).digest()
        return bytes(hdr) + bytes(body)


def main():
    if len(sys.argv) < 2:
        print('usage: bootimg.py <info|roundtrip> <image>')
        return 1
    cmd, path = sys.argv[1], sys.argv[2]
    raw = open(path, 'rb').read()
    img = BootImage(raw.strip() if len(raw) > 0 else raw)
    if cmd == 'info':
        print(f'header_version {img.header_version}  page {img.page_size}')
        print(f'kernel  {img.kernel_size} @ 0x{img.kernel_addr:x}')
        print(f'ramdisk {img.ramdisk_size} @ 0x{img.ramdisk_addr:x}')
        print(f'dtbo    {len(img.dtbo)} bytes')
        print(f'cmdline {img.cmdline.decode("ascii", "replace")}')
        return 0
    if cmd == 'roundtrip':
        out = img.build()
        # Partition dumps are padded out to the partition size; the padding is
        # not part of the image, so compare the significant bytes.
        ref = raw.rstrip(b'\x00')
        ok = out.rstrip(b'\x00') == ref and out == ref + b'\x00' * (len(out) - len(ref))
        print('round-trip:', 'IDENTICAL' if ok else 'DIFFERS',
              f'({len(ref)} significant bytes, dump {len(raw)})')
        if not ok:
            d = [i for i in range(min(len(out), len(ref))) if out[i] != ref[i]][:8]
            print('first diffs:', [hex(i) for i in d], 'sizes', len(out), len(ref))
            return 1
        return 0
    print('unknown command')
    return 1


if __name__ == '__main__':
    sys.exit(main())
