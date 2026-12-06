# U1 Recovery

A recovery UI for the MT6750 "U1" (`0123456789ABCDEF`, 480x800, A-only, no A/B),
built from scratch: the stock kernel and `recovery_dtbo` stay, only the ramdisk
is replaced.

Nothing here comes from TWRP. The panel is drawn straight into `fb0`, the touch
panel is read from `evdev`, and the whole program is one static aarch64 binary
that needs nothing from the ramdisk except a kernel able to run it.

## What it does

| screen | what it is for |
|---|---|
| menu | backup, restore, flash, files, wipe, reboot |
| list | `/data/backup` (newest first) or `/data/local/tmp`; tap a row, then Restore/Flash or Delete |
| files | a file manager rooted at `/` |
| confirm | every write passes through it, with per-operation warnings |

### File manager

Opens at `/` and shows the five entries that matter before anything else:

```
/
  ../      dev/      data/      sdcard/  ->  /data/media/0      SD/  ->  /mnt/sd
```

`SD` only appears when a card is actually mounted. It is probed on every entry
to the file manager and never falls back to `mmcblk0`, which is the internal
eMMC: mounting that as "the card" would expose the whole device as removable
storage. `mmcblk1..9` and `sda..` are tried in turn against vfat, exfat, ext4 and
f2fs, read-write first and read-only as a second chance, because a card whose
superblock was not closed cleanly still has readable data on it.

`/proc` and `/sys` are not listed. They are virtual, enormous, and nobody has
ever found a file in them from a recovery file manager.

Operations, all acting on the *selected* row rather than the one just tapped --
on a screen with no undo, that difference is the safety margin:

* **Open** -- a directory opens; a file named after a partition (`boot.img`)
  goes to the flash confirm screen.
* **Copy** / **Move** -- puts the row on a one-entry clipboard, then **Paste**
  drops it in whatever directory is open. Move tries `rename()` first and falls
  back to copy-then-unlink across filesystems (a move from `/data` to `SD` is
  exactly that case).
* **Delete** -- recursive, after a confirm screen that says so.
* **Refresh** -- re-reads the directory, for after an `adb push`.

`/data` is mounted read-only at boot and only remounted read-write inside the
child process that is about to write to it, so merely browsing cannot change the
filesystem.

## Flashing a GSI

**Flash handles Android sparse images**, which is what phh's GSIs are: the
magic `3a ff 26 ed`, 21 chunks, expanded to 1,724.3 MiB while it writes. A
plain `dd` of that file puts chunk headers on the partition and the phone then
fails to boot with nothing pointing at the cause. `src/sparse.c` is the
conversion, and `copy_image()` refuses an image whose *expanded* size does not
fit rather than comparing the file size on disk (1,657.8 MiB for the image
above, which would have passed a file-size check by 66 MiB).

The device is a 64-bit userspace: `ro.product.cpu.abilist64=arm64-v8a` and the
primary zygote is `app_process64`, both read out of the stock `system.bin`
rather than assumed. See [docs/GSI.md](docs/GSI.md) for the measurements, the
candidate images and their sizes, and the recovery procedure.

## Building

```sh
sh build.sh                      # -> build/u1recovery (static aarch64)
python tools/mkramdisk.py --stock /path/to/recovery.bin \
       --binary build/u1recovery --adb-key ~/.android/adbkey.pub
python tools/verify_image.py     # PASS/FAIL against the stock dump
```

`mkramdisk.py` round-trips the stock image byte for byte before it substitutes
anything, including the 5,009-byte X.509 blob MTK appends after the ramdisk.

## Driving it from the host

The ramdisk has no `/system/bin/sh`, so `adb shell` cannot run anything and
`adb push` is refused by adbd (it fchowns to root while running as `shell`).
What does work is `adb forward`, so the recovery listens on `127.0.0.1:7300`:

```sh
adb forward tcp:7300 tcp:7300
python tools/u1ctl.py info
python tools/u1ctl.py ls /data/local/tmp
python tools/u1ctl.py tap 240 371        # the Files button
python tools/u1ctl.py snapshot -o shot.png
python tools/u1ctl.py log
```

`tap` is what makes the UI testable without a human: the request queues a point
and the main loop applies it on its next iteration, so every tap leaves a log
line and a frame dump behind. Verbs that change the device (`backup`, `flash`,
`tap`, `reboot`) require `"confirm":true` and answer `BUSY` while an operation
runs.

## Log

`/u1rec.log` in the ramdisk root, plus `/dev/kmsg`. It is deliberately not in
`/tmp`: `adbd` here authenticates as `shell` and `/tmp` is 0700 root, so a log
written there is a log that cannot be pulled -- which reads exactly like "the
recovery never wrote one".

## Tests

The parts that are decisions rather than syscalls are tested on the build
machine, because the device that needs them has no shell to run them in:

```sh
sh tests/run_tests.sh      # 94 checks, 0 failures
```

That covers the `/system` discovery in `src/sysroot.c` — candidate ordering,
deduplication, the dangling `by-name/system` symlink, `major:minor` parsing, and
the mount walk with a fake mounter. See [docs/SHELL.md](docs/SHELL.md) for what
failed on the device, why the node had to be rebuilt from sysfs, and how to read
the log when the terminal still falls back to builtins.

It also covers the sparse conversion in `src/sparse.c`, which is the only part
whose failure is silent: a chunk stream that lands one block early still writes
1.7 GB and still exits zero. The parser is checked against every malformed
header shape, and the expander is checked against an independently built
expectation, so a shared mistake between writer and reader cannot make it pass.

`tools/expandcheck.c` walks a real `.img` without writing it and says whether
the first block is an ext4 superblock — the fastest way to tell a good download
from a corrupt one.

Everything else needs a device: the panel itself, the touch coordinates, and
whether the shell that appears after mounting `/system` is usable.