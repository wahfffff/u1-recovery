#!/system/bin/sh
set -e
SRC=/data/local/tmp/u1-recovery.img
DST=/dev/block/by-name/recovery
echo "src  $(md5sum $SRC | cut -d' ' -f1)"
dd if=$SRC of=$DST bs=4096 2>/dev/null
sync
echo "back $(dd if=$DST bs=4096 count=4096 2>/dev/null | md5sum | cut -d' ' -f1)"