#!/system/bin/sh
echo "=== input devices ==="
grep -E '^(I|N|P|S|B|H):' /proc/bus/input/devices
echo "=== fb nodes ==="
ls -l /dev/graphics /dev/fb0 2>/dev/null
echo "=== misc ==="
ls /dev/input/
getprop ro.hardware
getprop ro.board.platform
