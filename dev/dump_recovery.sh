#!/system/bin/sh
# Dump the current recovery partition so there is always a way back.
set -e
dd if=/dev/block/mmcblk0p1 of=/data/local/tmp/recovery-now.img bs=4096 2>&1 | tail -1
sync
md5sum /data/local/tmp/recovery-now.img
ls -l /data/local/tmp/recovery-now.img
