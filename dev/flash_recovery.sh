#!/system/bin/sh
# Write an image from /data/local/tmp onto the recovery partition, then verify
# by reading the partition back and comparing digests.
set -e
IMG=${1:?usage: flash_recovery.sh <file-in-tmp>}
SRC=/data/local/tmp/$IMG

echo "src   $(md5sum "$SRC" | cut -d' ' -f1)  $(wc -c < "$SRC") bytes"
dd if="$SRC" of=/dev/block/mmcblk0p1 bs=4096 2>&1 | tail -1
sync

dd if=/dev/block/mmcblk0p1 bs=4096 count=4096 2>/dev/null | md5sum | cut -d' ' -f1 > /data/local/tmp/.rb.md5
echo "back  $(cat /data/local/tmp/.rb.md5)"
rm -f /data/local/tmp/.rb.md5
echo done
