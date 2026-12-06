#!/usr/bin/env python3
"""u1ctl - drive the U1 recovery over adb, without needing a shell on it.

The ramdisk has no /system/bin/sh, so `adb shell` cannot run anything, and
`adb push` is refused by adbd (it tries to fchown the new file to root while
adbd runs as `shell`).  What does work is `adb forward`, so the recovery listens
on 127.0.0.1:7300 and this connects to it through adbd:

    python tools/u1ctl.py info
    python tools/u1ctl.py ls /data/local/tmp
    python tools/u1ctl.py flash /data/local/tmp/boot.img --yes
    python tools/u1ctl.py snapshot -o frame.png

One JSON object per line, one request per connection, and every request carries
a fresh id so a stale reply can never be read as the answer to this one.
"""

import argparse
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

ADB = os.environ.get("ADB", "adb")
PORT = int(os.environ.get("U1CTL_PORT", "7300"))
SHOT = "/u1rec-frame.raw"

HERE = os.path.dirname(os.path.abspath(__file__))


def adb(*args, capture=False):
    cmd = [ADB] + list(args)
    if capture:
        return subprocess.run(cmd, capture_output=True, text=True)
    subprocess.run(cmd, capture_output=True, text=True)
    return None


def device_state():
    r = adb("get-state", capture=True)
    return (r.stdout or "").strip() if r else "?"


def ensure_forward():
    adb("forward", "tcp:%d" % PORT, "tcp:%d" % PORT)


def call(cmd, timeout=120.0, **params):
    ensure_forward()
    rid = "%d-%d" % (int(time.time() * 1000), os.getpid())
    req = {"v": 1, "id": rid, "cmd": cmd}
    req.update({k: v for k, v in params.items() if v is not None})
    line = (json.dumps(req) + "\n").encode()

    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", PORT), timeout=3) as s:
                s.sendall(line)
                buf = b""
                while not buf.endswith(b"\n"):
                    chunk = s.recv(65536)
                    if not chunk:
                        break
                    buf += chunk
            if buf.endswith(b"\n"):
                reply = json.loads(buf.decode("utf-8", "replace"))
                if reply.get("id") == rid:
                    return reply
                last = "reply carried id %r" % reply.get("id")
            else:
                last = "connection closed without a full line"
        except OSError as e:
            last = str(e)
        time.sleep(0.2)

    raise SystemExit("u1ctl: no reply to %r within %.0fs (%s; device %s)"
                     % (cmd, timeout, last, device_state()))


def main():
    ap = argparse.ArgumentParser(description="control the U1 recovery over adb")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("info")
    sub.add_parser("log")
    p = sub.add_parser("ls")
    p.add_argument("path", nargs="?", default="/")
    p = sub.add_parser("stat")
    p.add_argument("path")
    p = sub.add_parser("snapshot")
    p.add_argument("-o", "--out", default="frame.png")
    p = sub.add_parser("backup")
    p.add_argument("--yes", action="store_true")
    p = sub.add_parser("tap")
    p.add_argument("x", type=int)
    p.add_argument("y", type=int)
    p = sub.add_parser("flash")
    p.add_argument("path")
    p.add_argument("--yes", action="store_true")
    p = sub.add_parser("reboot")
    p.add_argument("--yes", action="store_true")

    args = ap.parse_args()

    if args.cmd == "info":
        print(json.dumps(call("info"), indent=2))
    elif args.cmd == "log":
        for line in call("log").get("data", {}).get("lines", []):
            print(line)
    elif args.cmd == "ls":
        d = call("ls", path=args.path)["data"]
        for e in d["entries"]:
            kind = "d" if e["dir"] else "f"
            flash = ("  -> %s" % e["flash"]) if e["flash"] else ""
            print("%s %10d  %s%s" % (kind, e["size"], e["name"], flash))
        print("%d entries" % d["count"])
    elif args.cmd == "stat":
        print(json.dumps(call("stat", path=args.path), indent=2))
    elif args.cmd == "snapshot":
        call("snapshot")
        raw = tempfile.mktemp(suffix=".raw")
        adb("pull", SHOT, raw)
        if not (os.path.exists(raw) and os.path.getsize(raw)):
            raise SystemExit("u1ctl: could not pull %s" % SHOT)
        rc = subprocess.run([sys.executable, os.path.join(HERE, "raw2png.py"),
                             raw, args.out])
        os.unlink(raw)
        raise SystemExit(rc.returncode)
    elif args.cmd == "backup":
        if not args.yes:
            raise SystemExit("u1ctl: backup writes /data/backup; pass --yes")
        print(json.dumps(call("backup", confirm=True, timeout=300), indent=2))
    elif args.cmd == "tap":
        print(json.dumps(call("tap", x=args.x, y=args.y, confirm=True), indent=2))
    elif args.cmd == "flash":
        if not args.yes:
            raise SystemExit("u1ctl: flash writes a partition; pass --yes")
        print(json.dumps(call("flash", path=args.path, confirm=True, timeout=300),
                         indent=2))
    elif args.cmd == "reboot":
        if not args.yes:
            raise SystemExit("u1ctl: reboot; pass --yes")
        print(json.dumps(call("reboot", confirm=True), indent=2))


if __name__ == "__main__":
    main()
