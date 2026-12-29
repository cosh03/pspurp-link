#!/usr/bin/env python3
"""Push/pull files over pspurp-link (USB relay or WiFi relay: same xfer protocol, give the tunnel port).
  link-push.py [--port 10008] [--backup DIR] push LOCAL=ms0:/DEST ...   (existing DESTs are pulled to DIR first)
  link-push.py [--port 10008] pull ms0:/SRC=LOCAL ...
  link-push.py [--port 10008] speed [MB=2]     push+pull a test file in ms0:/PSP/PSPURP/tmp, prints KB/s
Run with the PSPURP venv: PYTHONPATH=~/pspurp ~/pspurp/.venv/bin/python link-push.py ..."""
import sys, os, time, argparse
from pathlib import Path
from pspurp.core import psplink_transfer as pt

ap = argparse.ArgumentParser(); ap.add_argument("--port", type=int, default=10008); ap.add_argument("--backup")
ap.add_argument("cmd"); ap.add_argument("args", nargs="*"); a = ap.parse_args()
t = pt.PspTransfer.connect(pt.tcp_connector(port=a.port))
h = getattr(t, "hello", None); print("connected:", h)
try:
    if a.cmd == "push":
        pairs = [x.split("=", 1) for x in a.args]
        if a.backup:
            Path(a.backup).mkdir(parents=True, exist_ok=True)
            have = t.stat([d for _, d in pairs])
            pl = [(d, Path(a.backup) / d.split("/")[-1]) for _, d in pairs if have.get(d) is not None]
            if pl:
                r = t.pull(pl); print("backup:", [str(p) for _, p in pl], "ok" if r.ok else r.errors)
                if not r.ok: sys.exit("backup failed: nothing pushed")
        # compare="hash": the default mtime+hash skips a file of the same size + mtime unread, and two builds can
        # share both (HW 2026-12-11: "push ok 910896 B in 0.5 s", the card kept the old EBOOT)
        t0 = time.monotonic(); r = t.push_batch([pt.PushItem(Path(s), d) for s, d in pairs], compare="hash")
        n = sum(os.path.getsize(s) for s, _ in pairs); dt = time.monotonic() - t0
        skipped = [f.dest for f in r.files if f.status == "skipped"]
        print("push", "ok" if r.ok else r.errors, f"{n} B in {dt:.1f} s = {n / 1024 / dt:.0f} KB/s"
              + (f", unchanged (same CRC, not sent): {skipped}" if skipped else ""))
        # a "push ok" is only trusted after the card's CRC + size match the local file
        have = t.stat([d for _, d in pairs], hashes=True); bad = []
        for s, d in pairs:
            e = have.get(d)
            if e is None or e.size != os.path.getsize(s) or e.crc != pt.file_crc(Path(s)):
                bad.append(f"{d}: card {'missing' if e is None else f'{e.size} B crc {e.crc:08X}'}, local {os.path.getsize(s)} B crc {pt.file_crc(Path(s)):08X}")
        print("verify", "ok (size + CRC read back)" if not bad else f"FAILED {bad}")
        if not r.ok or bad: sys.exit(1)
    elif a.cmd == "pull":
        pairs = [tuple(x.split("=", 1)) for x in a.args]
        r = t.pull([(s, Path(d)) for s, d in pairs]); print("pull", "ok" if r.ok else r.errors)
        if not r.ok: sys.exit(1)
    elif a.cmd == "speed":
        mb = float(a.args[0]) if a.args else 2; n = int(mb * 1024 * 1024)
        data = os.urandom(n); dst = "ms0:/PSP/PSPURP/tmp/linkspeed.bin"; t.mkdirs(["ms0:/PSP/PSPURP/tmp"])
        t0 = time.monotonic(); r = t.push_batch([pt.PushItem(data, dst)], compare="none"); d1 = time.monotonic() - t0
        loc = Path("/tmp/linkspeed.bin"); t0 = time.monotonic(); r2 = t.pull([(dst, loc)]); d2 = time.monotonic() - t0
        same = loc.read_bytes() == data; t.delete_batch([dst])
        print(f"speed {mb} MB: push {n/1024/d1:.0f} KB/s ({'ok' if r.ok else r.errors}), pull {n/1024/d2:.0f} KB/s ({'ok' if r2.ok else r2.errors}), roundtrip {'identical' if same else 'DIFFERENT'}")
    else: sys.exit("cmd: push | pull | speed")
finally:
    t.close()
