"""Minimal read-only ext4 reader: pull a few files out of a raw partition image.

Only what is needed here: 4 KiB/1 KiB blocks, extent trees, classic indirect
blocks, and the inline-data case for short files. No journal, no xattrs.
"""
import struct
import sys

EXT4_EXTENTS_FL = 0x80000
EXT4_INLINE_DATA_FL = 0x10000000
EXT4_INODE_MODE_TYPE = 0xF000
S_IFDIR = 0x4000
S_IFREG = 0x8000


class Ext4:
    def __init__(self, path):
        self.f = open(path, "rb")
        sb = self._read(1024, 1024)
        if sb[0x38:0x3A] != b"\x53\xEF":
            raise SystemExit("not ext4: %s" % path)
        self.bsize = 1024 << struct.unpack_from("<I", sb, 0x18)[0]
        self.inodes_count = struct.unpack_from("<I", sb, 0x00)[0]
        self.inode_size = struct.unpack_from("<H", sb, 0x58)[0]
        self.inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        self.feature_incompat = struct.unpack_from("<I", sb, 0x60)[0]
        # 0x80 = 64BIT
        self.desc_size = 64 if self.feature_incompat & 0x80 else 32
        self.first_data_block = struct.unpack_from("<I", sb, 0x14)[0]
        self.img_size = self._size()

    def _size(self):
        import os
        return os.path.getsize(self.f.name)

    def _read(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    # ---------------------------------------------------------------- inodes
    def _inode_table(self, group):
        gdt = (self.first_data_block + 1) * self.bsize
        e = gdt + group * self.desc_size
        d = self._read(e, self.desc_size)
        lo = struct.unpack_from("<I", d, 0x08)[0]
        hi = struct.unpack_from("<I", d, 0x28)[0] if self.desc_size >= 64 else 0
        return (hi << 32) | lo

    def inode(self, ino):
        g, idx = divmod(ino - 1, self.inodes_per_group)
        tab = self._inode_table(g)
        raw = self._read(tab * self.bsize + idx * self.inode_size, self.inode_size)
        mode = struct.unpack_from("<H", raw, 0x00)[0]
        size_lo = struct.unpack_from("<I", raw, 0x04)[0]
        size_hi = struct.unpack_from("<I", raw, 0x6C)[0]
        flags = struct.unpack_from("<I", raw, 0x20)[0]
        blocks = list(struct.unpack_from("<15I", raw, 0x28))
        return {
            "mode": mode,
            "size": (size_hi << 32) | size_lo,
            "flags": flags,
            "block": blocks,
            "raw": raw,
        }

    # ----------------------------------------------------------------- data
    def _extents(self, node):
        """Yield (logical_block, length, physical_block) from an extent node."""
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A:
            return
        for i in range(entries):
            off = 12 + i * 12
            lblk, ln, hi, lo = struct.unpack_from("<IHHI", node, off)
            phys = (hi << 32) | lo
            if depth == 0:
                yield lblk, ln, phys
            else:
                # interior node: recurse into the pointed block
                for v in self._extents(self._read(phys * self.bsize, self.bsize)):
                    yield v

    def read_file(self, ino):
        n = self.inode(ino)
        if n["size"] == 0:
            return b""
        if n["flags"] & EXT4_INLINE_DATA_FL:
            return n["raw"][0x28:0x28 + n["size"]]

        out = bytearray(n["size"])
        if n["flags"] & EXT4_EXTENTS_FL:
            for lblk, ln, phys in self._extents(n["raw"][0x28:0x28 + 60]):
                # ee_len > 32768 means unwritten extent; not expected in build.prop
                for k in range(ln):
                    start = (lblk + k) * self.bsize
                    if start >= n["size"]:
                        break
                    chunk = self._read((phys + k) * self.bsize, self.bsize)
                    take = min(self.bsize, n["size"] - start)
                    out[start:start + take] = chunk[:take]
        else:
            # classic: 12 direct, then single indirect
            per = self.bsize // 4
            logical = 0
            for p in n["block"][:12]:
                if p == 0:
                    continue
                start = logical * self.bsize
                if start >= n["size"]:
                    break
                take = min(self.bsize, n["size"] - start)
                out[start:start + take] = self._read(p * self.bsize, take)
                logical += 1
            ind = n["block"][12]
            if ind and logical * self.bsize < n["size"]:
                ptrs = struct.unpack_from("<%dI" % per, self._read(ind * self.bsize, self.bsize))
                for p in ptrs:
                    if p == 0 or logical * self.bsize >= n["size"]:
                        continue
                    start = logical * self.bsize
                    take = min(self.bsize, n["size"] - start)
                    out[start:start + take] = self._read(p * self.bsize, take)
                    logical += 1
        return bytes(out)

    # ----------------------------------------------------------------- dirs
    def listdir(self, ino=2):
        """Yield (name, inode) for a directory."""
        data = self.read_file(ino)
        off = 0
        while off + 8 <= len(data):
            child, rec_len, name_len, _ft = struct.unpack_from("<IHBB", data, off)
            if rec_len < 8:
                break
            name = data[off + 8:off + 8 + name_len]
            if name not in (b"", b".", b".."):
                yield name.decode("utf-8", "replace"), child
            off += rec_len

    def lookup(self, path):
        cur = 2
        for part in [p for p in path.split("/") if p]:
            for name, child in self.listdir(cur):
                if name == part:
                    cur = child
                    break
            else:
                return None
        return cur


def dump_props(img, wanted):
    fs = Ext4(img)
    ino = fs.lookup("/build.prop")
    if ino is None:
        print("%s: no /build.prop" % img)
        return {}
    text = fs.read_file(ino).decode("utf-8", "replace")
    got = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        if k in wanted:
            got[k] = v
    return got


WANT = [
    "ro.product.cpu.abi",
    "ro.product.cpu.abilist",
    "ro.product.cpu.abilist32",
    "ro.product.cpu.abilist64",
    "ro.zygote",
    "ro.build.version.sdk",
    "ro.build.version.release",
    "ro.product.first_api_level",
    "ro.board.platform",
    "ro.product.model",
    "ro.treble.enabled",
    "ro.vndk.version",
    "ro.opengles.version",
    "ro.hardware.egl",
]

if __name__ == "__main__":
    for img in sys.argv[1:]:
        print("===== %s" % img)
        props = dump_props(img, set(WANT))
        if not props:
            continue
        for k in WANT:
            if k in props:
                print("  %-28s = %s" % (k, props[k]))
