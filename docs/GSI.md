# Flashing a GSI on the U1

Everything below was read out of the device's own partitions, not from a spec
sheet: `F:\U1\system.bin` and `F:\U1\vendor.bin` are the stock images and
`tools/ext4prop.py` reads `build.prop` straight out of them.

## What the machine actually is

| Fact | Value | Where it comes from |
|---|---|---|
| `ro.product.cpu.abi` | `arm64-v8a` | stock `/system/build.prop` |
| `ro.product.cpu.abilist` | `arm64-v8a,armeabi-v7a,armeabi` | same |
| `ro.product.cpu.abilist64` | `arm64-v8a` | same |
| zygote | `app_process64` primary, `app_process32` secondary | `/init.zygote64_32.rc` |
| `ro.build.version.sdk` | 28 (Android 9) | stock `/system/build.prop` |
| `ro.treble.enabled` | `true` | same |
| vendor first API level | 26 | stock `/vendor/build.prop` |
| `/system` partition | 1,920,991,232 B = 1832.0 MiB | `F:\U1\system.bin` |
| A/B slots | none (A-only) | `ro.boot.slot_suffix` empty |
| dynamic partitions | none | `ro.boot.dynamic_partitions` empty |

The primary zygote being `app_process64` is the decisive line: a 64-bit zygote
cannot start on a kernel whose binder is built 32-bit. So arm64 GSIs are usable
here, and there is no reason to fall back to arm32.

## Which image

`phhusson/treble_experimentations` v222 (AOSP 10) is the newest A-only build
with an arm64 vanilla image; v416 (AOSP 12.1) only ships `-ab`.

```
system-quack-arm64-aonly-vanilla.img.xz   517,220,100 B compressed
                                         1,657.8 MiB as a file
                                         1,724.3 MiB raw  (1808105472 B)
```

Measured headroom against the 1832.0 MiB partition: **+107.7 MiB**.

Selections that were checked and rejected:

| Candidate | Raw size | Verdict |
|---|---|---|
| `arm64-aonly-gapps` | 2227.3 MiB | does not fit (395 MiB over) |
| `arm-aonly-gapps` | 1572.9 MiB | fits, but 32-bit only |
| `arm32_binder64-aonly-gapps` | 1532.3 MiB | fits, needs 64-bit binder |
| `arm64-aonly-vanilla` | 1724.3 MiB | **chosen** |

LineageOS 17.1 from Andy Yan has no GApps variant at all, only `avS`/`bvS`
vanilla, so "LOS + GApps" would have meant AOSP instead.

## The sparse trap

The phh images are **Android sparse images**, not raw ext4. The first four bytes
are `3a ff 26 ed`. Writing one to a partition with `dd` puts sparse chunk
headers where the filesystem should be, and the phone then fails to boot with
nothing pointing at the cause.

`src/sparse.c` handles this: `copy_image()` detects the magic, parses the
28-byte file header, then walks the 21 chunks (12 raw, 9 don't-care on this
image) and writes the expanded stream. Memory use is fixed at a 128 KiB window,
which matters because this runs from a ramdisk.

The capacity check had to move inside `copy_image` too: a sparse file is
1,657.8 MiB on disk but 1,724.3 MiB expanded, so comparing the file size against
the partition would let an image through that does not fit.

## Procedure

1. **Back up first**: Backup partitions → `boot`, `recovery`, `vendor`.
   Not `system` — 1.7 GB of `/data` is better spent on the image itself, and
   a GSI replaces `system` wholesale anyway.
2. Put the image where the picker can see it:
   ```
   adb push system-quack-arm64-aonly-vanilla.img.xz /data/local/tmp/system.img
   ```
   The name matters: the picker derives the partition from it, so it has to be
   `system.img` or you choose `system` explicitly in the partition list.
3. In the recovery UI: Files → select `system.img` → **Flash** → choose
   `system` → confirm.
4. Wipe data is expected: going from the stock Android 9 to a GSI almost always
   needs it, otherwise it either loops or stops at the decryption screen.
   **Everything in `/data` is lost at that point.** Copy anything that matters
   to the SD card first (the file manager can do that now).
5. Reboot.

## What can still go wrong

- **Video decoding.** The GSI's MediaCodec looks for vendor codec components
  through VNDK 28. A music player with no screen is the expected use here, but
  hardware H.264 may fall back to software or fail. Test playback before
  deciding it is usable.
- **Audio output.** Less likely than video, same mechanism.
- **Display and touch.** Usually fine; if the panel is wrong, phh's
  "Disable HW overlays" in Treble settings is the first thing to try.
- **Rollback.** `build/recovery-current.img` is the TWRP that was on the device
  before, and `/data/backup` holds whatever Backup partitions wrote. Both were
  verified by reading back the md5 after writing.

## Rebuilding the toolchain pieces

```
python tools/ext4prop.py F:\U1\system.bin        # read build.prop from a raw image
python tools/mkramdisk.py --binary build/u1recovery \
       --adb-key %USERPROFILE%\.android\adbkey.pub \
       --out build/u1-recovery.img
python tools/verify_image.py build/u1-recovery.img
sh tests/run_tests.sh                            # 94 host checks
```

`tools/expandcheck.c` walks a real `.img` without writing it and prints whether
the first block is an ext4 superblock — the quickest way to tell a good download
from a corrupt one:

```
gcc -O2 -std=gnu11 -o /tmp/expandcheck src/sparse.c tools/expandcheck.c
/tmp/expandcheck /path/to/system.img
```
