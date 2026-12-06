#!/usr/bin/env python3
"""Assemble the U1 recovery ramdisk and boot image.

Inputs are the device's own stock recovery (kernel + dtbo + the vendor X.509
tail) and the binary built from src/.  Because `sbin/recovery` is replaced in
place, init.rc and the SELinux labels stay exactly as the stock image had them
-- the only thing that changes is which program that service starts.
"""
import argparse
import gzip
import os
import stat
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import bootimg
import cpio

DEFAULT_STOCK = r'F:\U1\recovery.bin'


def load_stock(path):
    raw = open(path, 'rb').read()
    return raw, bootimg.BootImage(raw)


def add_adb_key(tree, key_path):
    """Put a known public key at /adb_keys.

    `ro.adb.secure=0` alone did not make recovery's adbd accept this host: the
    property file it reads is not the one adbd consults for AUTH on this build.
    adbd does however look for /adb_keys unconditionally (the string is in the
    binary), so shipping the host's own key there is the mechanism that does not
    depend on properties or on /data being mounted yet -- and /data is exactly
    what is not mounted when adbd starts.
    """
    key = open(key_path, 'rb').read()
    if not key.endswith(b'\n'):
        key += b'\n'
    for e in tree:
        if e.name == 'adb_keys':
            e.data = key
            e.mode = stat.S_IFREG | 0o644
            return 'replaced'
    e = cpio.Entry('adb_keys', stat.S_IFREG | 0o644)
    e.data = key
    tree.insert(0, e)
    return 'added'


def build_ramdisk(stock_image, binary, insecure=False, adb_key=None):
    tree = cpio.parse(gzip.decompress(stock_image.ramdisk))
    by_name = {e.name: e for e in tree}

    target = 'sbin/recovery'
    if target not in by_name:
        raise SystemExit(f'{target} not in the stock ramdisk - is this the right image?')

    old = by_name[target]
    had = len(old.data)
    old.data = open(binary, 'rb').read()
    old.mode = 0o100750
    old.uid = old.gid = 0
    old.mtime = 0

    if insecure:
        # recovery adbd asks for an RSA key it can only load from /data, which
        # is not mounted yet at that point.  For a development image the
        # simplest way to keep the log readable is to turn the check off.
        prop = by_name.get('prop.default')
        if prop is not None:
            txt = prop.data.decode('utf-8', 'replace')
            for a, b in (('ro.secure=1', 'ro.secure=0'),
                         ('ro.adb.secure=1', 'ro.adb.secure=0'),
                         ('ro.debuggable=0', 'ro.debuggable=1')):
                txt = txt.replace(a, b)
            prop.data = txt.encode('utf-8')
            print('  prop.default: adb auth disabled for this build')

    if adb_key:
        how = add_adb_key(tree, adb_key)
        print(f'  adb_keys: {how} from {adb_key}')

    blob = cpio.build(tree)
    gz = gzip.compress(blob, 9, mtime=0)
    print(f'  ramdisk: {had} bytes -> {len(old.data)} bytes for sbin/recovery')
    print(f'  cpio {len(blob)} bytes -> gzip {len(gz)} bytes')
    return gz


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--stock', default=DEFAULT_STOCK)
    ap.add_argument('--binary',
                    default=os.path.join(HERE, '..', 'build', 'u1recovery'))
    ap.add_argument('--out',
                    default=os.path.join(HERE, '..', 'build', 'u1-recovery.img'))
    ap.add_argument('--insecure-adb', action='store_true',
                    help='accept any adb key (development images only)')
    ap.add_argument('--drop-tail', action='store_true',
                    help='omit the vendor X.509 blob the stock image carried')
    ap.add_argument('--adb-key', default=None,
                    help='public key to install at /adb_keys so adbd trusts this host')
    args = ap.parse_args()

    raw, img = load_stock(args.stock)
    print(f'stock   kernel {len(img.kernel)}  ramdisk {len(img.ramdisk)}  '
          f'dtbo {len(img.dtbo)}  tail {len(img.tail.rstrip(bytes(1)))}')

    gz = build_ramdisk(img, os.path.abspath(args.binary),
                       insecure=args.insecure_adb, adb_key=args.adb_key)
    out = img.build(ramdisk=gz, keep_tail=not args.drop_tail)

    # Pad to the stock image length so a dd into the partition leaves nothing
    # of the previous image behind the new one.
    if len(out) < len(raw):
        out += b'\x00' * (len(raw) - len(out))
    open(args.out, 'wb').write(out)

    chk = bootimg.BootImage(out)
    print(f'wrote   {args.out} ({len(out)} bytes)')
    print(f'  verify kernel same   = {chk.kernel == img.kernel}')
    print(f'  verify dtbo   same   = {chk.dtbo == img.dtbo}')
    print(f'  verify ramdisk same  = {chk.ramdisk == gz}')
    print(f'  header_version {chk.header_version}  cmdline {chk.cmdline.decode()[:48]}...')
    return 0


if __name__ == '__main__':
    sys.exit(main())
