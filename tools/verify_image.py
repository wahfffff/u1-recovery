#!/usr/bin/env python3
"""Read the built image back and assert the things we claim about it.

A build that reports "verify ramdisk same = True" only proves the packer is
self-consistent.  This decompresses what actually ended up in the file and
checks the two properties the device depends on: the host key is present at
/adb_keys, and the adb properties were flipped.
"""
import gzip
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import bootimg
import cpio

IMG = os.path.join(HERE, '..', 'build', 'u1-recovery.img')
KEY = os.path.join(os.environ['USERPROFILE'], '.android', 'adbkey.pub')


def main():
    raw = open(IMG, 'rb').read()
    img = bootimg.BootImage(raw)
    tree = cpio.parse(gzip.decompress(img.ramdisk))
    by = {e.name: e for e in tree}

    ok = True

    host = open(KEY, 'rb').read()
    akey = by.get('adb_keys')
    if akey is None:
        print('FAIL adb_keys missing')
        ok = False
    else:
        # Trailing whitespace is not part of the key: adb_keys is one key per
        # line and adbd's parser ignores the line ending.
        same = akey.data.strip() == host.strip()
        print(f'{"ok  " if same else "FAIL"} adb_keys {len(akey.data)} bytes, '
              f'mode {akey.mode:o}, matches host = {same}')
        ok = ok and same

    prop = by.get('prop.default')
    txt = prop.data.decode('utf-8', 'replace') if prop else ''
    for k in ('ro.secure=0', 'ro.adb.secure=0', 'ro.debuggable=1'):
        got = k in txt
        print(f'{"ok  " if got else "FAIL"} {k}')
        ok = ok and got

    rec = by.get('sbin/recovery')
    exe = os.path.join(HERE, '..', 'build', 'u1recovery')
    want = open(exe, 'rb').read() if os.path.exists(exe) else None
    same = want is not None and rec is not None and rec.data == want
    print(f'{"ok  " if same else "FAIL"} sbin/recovery is the build in build/')
    ok = ok and same

    print(f'\nkernel {len(img.kernel)}  ramdisk {len(img.ramdisk)}  '
          f'dtbo {len(img.dtbo)}  entries {len(tree)}')
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
