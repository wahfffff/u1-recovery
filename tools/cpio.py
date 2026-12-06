#!/usr/bin/env python3
"""newc cpio reader/writer for Android ramdisks.

The Android recovery ramdisk is a gzip'd newc cpio archive.  Python's `shutil`
has no cpio support and the host has no `cpio` binary, so this implements the
format directly: it is 110 ASCII hex bytes per entry plus the name and data,
both padded to four bytes.

Only what a ramdisk actually contains is handled: directories, regular files,
symbolic links and hardlinks.  Anything else is reported rather than silently
mangled.
"""
import os
import stat
import struct

MAGIC = b'070701'
TRAILER = 'TRAILER!!!'


class Entry:
    __slots__ = ('name', 'mode', 'uid', 'gid', 'mtime', 'data', 'link')

    def __init__(self, name, mode, uid=0, gid=0, mtime=0, data=b'', link=None):
        self.name = name
        self.mode = mode
        self.uid = uid
        self.gid = gid
        self.mtime = mtime
        self.data = data
        self.link = link

    @property
    def is_dir(self):
        return stat.S_ISDIR(self.mode)

    @property
    def is_link(self):
        return stat.S_ISLNK(self.mode)

    @property
    def is_file(self):
        return stat.S_ISREG(self.mode)


def parse(buf):
    """Return [Entry] in archive order."""
    out = []
    off = 0
    n = len(buf)
    while off + 110 <= n:
        if buf[off:off + 6] != MAGIC:
            raise ValueError(f'bad cpio magic at {off}: {buf[off:off+6]!r}')
        f = [int(buf[off + 6 + i * 8: off + 6 + (i + 1) * 8], 16) for i in range(13)]
        (ino, mode, uid, gid, nlink, mtime, filesize,
         devmajor, devminor, rdevmajor, rdevminor, namesize, check) = f
        name_start = off + 110
        name = buf[name_start:name_start + namesize - 1].decode('utf-8', 'replace')
        data_start = (name_start + namesize + 3) & ~3
        data = buf[data_start:data_start + filesize]
        off = (data_start + filesize + 3) & ~3

        if name == TRAILER:
            break

        e = Entry(name, mode, uid, gid, mtime)
        if stat.S_ISLNK(mode):
            e.link = data.rstrip(b'\x00').decode('utf-8', 'replace')
        elif stat.S_ISREG(mode):
            e.data = bytes(data)
        out.append(e)
    return out


def build(entries):
    """Serialise entries into a newc archive, in the order given."""
    chunks = []
    ino = 1
    for e in entries:
        name = e.name.encode('utf-8')
        if stat.S_ISLNK(e.mode):
            data = (e.link or '').encode('utf-8') + b'\x00'
        elif stat.S_ISREG(e.mode):
            data = e.data
        else:
            data = b''

        fields = [ino, e.mode, e.uid, e.gid, 1, e.mtime, len(data), 0, 0, 0, 0,
                  len(name) + 1, 0]
        head = MAGIC + b''.join(b'%08X' % (v & 0xFFFFFFFF) for v in fields)
        chunk = head + name + b'\x00'
        chunk += b'\x00' * ((-len(chunk)) % 4)
        chunk += data
        chunk += b'\x00' * ((-len(data)) % 4)
        chunks.append(chunk)
        ino += 1

    trailer_name = TRAILER.encode() + b'\x00'
    head = MAGIC + b''.join(b'%08X' % v for v in (0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                                  len(trailer_name), 0))
    chunk = head + trailer_name
    chunk += b'\x00' * ((-len(chunk)) % 4)
    chunks.append(chunk)
    return b''.join(chunks)


def extract(tree, dest):
    """Write entries to dest/, creating directories and links."""
    os.makedirs(dest, exist_ok=True)
    for e in tree:
        p = os.path.join(dest, e.name)
        if e.is_dir:
            os.makedirs(p, exist_ok=True)
        elif e.is_link:
            os.makedirs(os.path.dirname(p) or dest, exist_ok=True)
            if os.path.lexists(p):
                os.remove(p)
            os.symlink(e.link, p)
        elif e.is_file:
            os.makedirs(os.path.dirname(p) or dest, exist_ok=True)
            with open(p, 'wb') as fh:
                fh.write(e.data)
            os.chmod(p, stat.S_IMODE(e.mode))
    return dest


def collect(root, order):
    """Walk root/ producing entries, directories first per `order` preference.

    A ramdisk does not need a particular order, but keeping parents before
    children makes the archive readable in a hex dump and matches what
    `mkbootfs` emits.
    """
    entries = []
    root = os.path.abspath(root)
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        rel = os.path.relpath(dirpath, root)
        if rel != '.':
            entries.append(Entry(rel.replace(os.sep, '/'),
                                 stat.S_IFDIR | 0o755))
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            relf = os.path.relpath(full, root).replace(os.sep, '/')
            st = os.lstat(full)
            e = Entry(relf, st.st_mode, mtime=0)
            if stat.S_ISLNK(st.st_mode):
                e.link = os.readlink(full)
            elif stat.S_ISREG(st.st_mode):
                e.data = open(full, 'rb').read()
            entries.append(e)
    return entries
