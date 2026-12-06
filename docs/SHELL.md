# The terminal, and the partition it needs

The terminal runs a real shell — `/system/bin/sh` in a child process on a pty, so
`cd` persists, `a | b` is a pipeline, and globbing and redirection are the
shell's job. The builtins in `main.c` are only what the panel says when there is
no shell to run.

Getting there took one discovery that had nothing to do with the terminal.

## What actually failed

The first version looked only in `/dev/block/by-name`, on the assumption that the
by-name directory is the authority. On this device it is not:

```
/dev/block/by-name/system   -> ../../mmcblk0p27        (symlink exists)
/dev/block/mmcblk0p27                                   (node does not exist)
mount("/dev/block/by-name/system")  -> ENOENT
```

`ueventd` creates block nodes for the partitions the fstab names. The recovery
fstab on this device lists `system` only as `recoveryonly`, so the node was never
made — but the *name* was, and the kernel already knows where the partition is.
The error `No such file or directory` therefore described a missing device node,
not a missing partition, and every attempt to "fix the path" was chasing the
wrong thing.

## What replaced it

`src/sysroot.c`, in two halves that are tested separately:

1. **`sr_candidates`** turns directories into an ordered list. By-name entries
   first (a name is better evidence than a size guess), then whole-disk
   partitions by trailing number — `mmcblk0p7` before `mmcblk0p10`, which
   `strcmp` gets backwards. Duplicates collapse, so a by-name symlink and the
   node it points at are tried once: a second mount of the same target fails with
   `EBUSY` and reads like a real fault.
   A **dangling** symlink is followed by hand, so the candidate becomes
   `/dev/block/mmcblk0p27` rather than the name that cannot be opened.

2. **`sr_mount_first`** walks the list: create the node if it is missing, mount
   read-only, and look for `bin/sh` (or `build.prop`, which is worth a log line
   even when it is not usable). Anything that mounts but is not the system image
   is unmounted immediately — that is what makes trying all thirty partitions
   harmless, and read-only is what makes it safe.

The node is created from `/sys/class/block/<name>/dev`: the kernel publishes
`179:27` whether or not anyone made a device node for it.

## What is verified, and what is not

Run on the build machine, against a fake tree and a fake mounter:

```sh
sh tests/run_tests.sh     # 40 checks, 0 failures
```

Covered: the two name filters, ordering (`p7` before `p10`), dedupe, the
dangling-symlink case, `major:minor` parsing (including the spellings that must
be *rejected* — a node pointing at the wrong partition is worse than no node),
and the walk itself: first candidate fails, second mounts but has no shell and
must be unmounted, third is accepted and named.

Not covered, because there is no device to run it on: whether this device's
`/dev/block` actually contains `mmcblk0p27`, and whether the shell that then
appears is `mksh` from Android 9 or something else. `adb pull /u1rec.log`
answers both — every attempt is logged with its device path and `strerror`.

## If it still falls back to builtins

The log is the whole diagnosis; read it top down:

| line | meaning |
|---|---|
| `shell: N candidate partition(s)` | `0` means neither by-name nor `/dev/block` yielded anything — the scan is looking in the wrong place, not failing to mount |
| `sysroot: made /dev/block/mmcblk0pN (179:27)` | the node was missing and was created; if this line is absent for a partition that should exist, `/sys/class/block` disagreed |
| `sysroot: <dev>: <errno>` | the mount itself refused — `EINVAL` means the filesystem is not ext4 or f2fs |
| `sysroot: <dev> mounted, but has no shell` | right partition, wrong volume — on an A/B device this is how you find you picked the slot with no system |
| `shell: /system from <dev>` | success; `PATH` is set in the child so `ls` resolves |

The terminal's subtitle shows `builtin` instead of the shell path in that case,
which is the on-screen version of the same fact.
