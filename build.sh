#!/bin/sh
# Build the recovery binary for the device.  Static, so it needs nothing from
# the ramdisk except a kernel that can run it.
set -e
cd "$(dirname "$0")"

CC=${CC:-aarch64-linux-gnu-gcc}
OUT=build
mkdir -p "$OUT"

CFLAGS="-O2 -static -s -std=gnu11 -Wall -Wextra -Wno-unused-parameter"
SRCS="src/main.c src/fb.c src/input.c src/api.c src/kbd.c src/sysroot.c src/sparse.c"

echo "  CC    $CC"
$CC $CFLAGS -o "$OUT/u1recovery" $SRCS
echo "  size  $(stat -c %s "$OUT/u1recovery") bytes"
