#!/usr/bin/env python3
"""Hardware test + benchmark of pspurp-link's transfer engine (needs the PSP on the cable with the new link,
and the tunnel-capable usbhostfs_pc running). Hold the PSP lock (psp-lock acquire) around it.

    tools/xfer-hwtest.py [all|big|small|resume|ops|pull] [--dir ms0:/xfertest/run] [--keep]

big   : one 50 MB file           (before: 3.65 MB/s via cp host0:, 7.1 MB/s USB storage)
small : 500 files, 20 MB total   (before: 353 KB/s via cpr host0:, 241 KB/s USB storage)
resume: cancel a 30 MB push half-way -> only .part left -> push again resumes by offset, verified
ops   : manifest (with hashes) of the small set == local CRCs, stat, rename, delete, clean
pull  : 10 MB back to the PC
Everything lands under --dir and is deleted at the end (unless --keep)."""
from __future__ import annotations

import argparse
import os
import sys
import threading
import time
import zlib
from pathlib import Path

sys.path.insert(0, os.environ.get("PSPURP_APP", str(Path.home() / "pspurp")))   # the PSPURP app checkout
from pspurp.core import psplink_transfer as pt  # noqa: E402
from pspurp.core.errors import Cancelled  # noqa: E402

WORK = Path(os.environ.get("XFER_WORK", Path.home() / ".cache" / "pspurp-xfer-testdata"))   # on disk (/tmp is RAM)


def data(name: str, size: int, seed: int) -> Path:
    p = WORK / name
    if not p.exists() or p.stat().st_size != size:
        p.parent.mkdir(parents=True, exist_ok=True)
        import random
        r = random.Random(seed)
        p.write_bytes(r.randbytes(size))
    return p


def small_set() -> list:
    d = WORK / "small"
    files = []
    for i in range(500):
        files.append(data(f"small/d{i // 50:02}/f{i:03}.dat", 40_000 + (i * 97) % 2000, i))
    return files


def report(label: str, nbytes: int, secs: float, before: str) -> None:
    print(f"{label}: {nbytes / 1e6:.1f} MB in {secs:.2f} s = {nbytes / secs / 1e6:.2f} MB/s ({nbytes / secs / 1024:.0f} KB/s)"
          f"   [before: {before}]", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("what", nargs="?", default="all")
    ap.add_argument("--dir", default="ms0:/xfertest/run")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--readback", action="store_true")
    a = ap.parse_args()
    D = a.dir.rstrip("/")
    what = {"big", "small", "resume", "ops", "pull"} if a.what == "all" else {a.what}
    t = pt.PspTransfer.connect()
    print(f"hello: {t.hello}  ping {t.ping() * 1000:.1f} ms", flush=True)
    fails = 0
    try:
        if "big" in what:
            f = data("big50.bin", 50_000_000, 1)
            t.delete_batch([f"{D}/big50.bin"])
            r = t.push_batch([pt.PushItem(f, f"{D}/big50.bin")], compare="none", readback=a.readback)
            t0 = time.monotonic(); t.sync(); ts = time.monotonic() - t0
            print(f"  result {r.files[0]}  (+ sync {ts:.2f} s)")
            fails += not r.ok
            report("big 50 MB", 50_000_000, r.seconds + ts, "3.65 MB/s link cp, 7.1 MB/s USB storage")
        if "small" in what or "ops" in what:
            files = small_set()
            items = [pt.PushItem(f, f"{D}/small/{f.relative_to(WORK / 'small').as_posix()}") for f in files]
            t.delete_batch([f"{D}/small"], recursive=True)
            r = t.push_batch(items, compare="none", readback=a.readback)
            t0 = time.monotonic(); t.sync(); ts = time.monotonic() - t0
            n = sum(f.stat().st_size for f in files)
            fails += not r.ok
            print(f"  {len(r.errors)} errors {r.errors[:3]}")
            report("small 500 files", n, r.seconds + ts, "353 KB/s link cpr, 241 KB/s USB storage")
            # staging-folder style (what a game install should do): no .part, no mtime, one folder rename
            st_items = [pt.PushItem(f, f"{D}/stage/{f.relative_to(WORK / 'small').as_posix()}") for f in files]
            r3 = t.push_batch(st_items, compare="none", direct=True, set_mtime=False)
            t.rename_batch([(f"{D}/stage", f"{D}/staged")])
            t0 = time.monotonic(); t.sync(); ts = time.monotonic() - t0
            fails += not r3.ok
            report("small 500 files, staging folder (direct, no mtime)", n, r3.seconds + ts, "353 KB/s link cpr, 241 KB/s USB storage")
            r2 = t.push_batch(items)
            print(f"  re-push unchanged: {sum(f.status == 'skipped' for f in r2.files)}/500 skipped in {r2.seconds:.2f} s")
            fails += sum(f.status != "skipped" for f in r2.files) > 0
        if "ops" in what:
            t0 = time.monotonic()
            m = t.manifest(f"{D}/small", hashes=True)
            print(f"  manifest+hashes: {len(m)} entries in {time.monotonic() - t0:.2f} s")
            bad = [f for f in files if m.get(f.relative_to(WORK / 'small').as_posix()) is None
                   or m[f.relative_to(WORK / 'small').as_posix()].crc != zlib.crc32(f.read_bytes())]
            print(f"  manifest CRC mismatches: {len(bad)}")
            fails += len(bad) > 0
            t0 = time.monotonic()
            m = t.manifest(f"{D}/small")
            print(f"  manifest (no hashes): {len(m)} entries in {time.monotonic() - t0:.2f} s")
            rr = t.rename_batch([(f"{D}/small/d00", f"{D}/small/d00-renamed")])
            print(f"  rename dir: {rr[0].status}")
            fails += rr[0].status != "ok"
            t.push_batch([pt.PushItem(b"leftover", f"{D}/small/x.dat", )])
            t.rename_batch([(f"{D}/small/x.dat", f"{D}/small/x.dat.part")])
            print(f"  clean_parts removed {t.clean_parts(D)}")
            st = t.stat([f"{D}/small/d01/f050.dat", f"{D}/nope"])
            print(f"  stat: {st}")
        if "resume" in what:
            f = data("res30.bin", 30_000_000, 2)
            dest = f"{D}/res30.bin"
            t.delete_batch([dest])
            ev = threading.Event()
            def prog(done, total, fd, ft, cur):
                if done > 12_000_000:
                    ev.set()
            try:
                t.push_batch([pt.PushItem(f, dest)], progress=prog, cancel=ev, compare="none")
                print("  resume: NOT cancelled?")
                fails += 1
            except Cancelled:
                pass
            time.sleep(1.5)
            t = pt.PspTransfer.connect()
            st = t.stat([dest, dest + ".part"])
            print(f"  after cancel: final={st[dest]} part={st[dest + '.part'] and st[dest + '.part'].size}")
            fails += st[dest] is not None or st[dest + ".part"] is None
            r = t.push_batch([pt.PushItem(f, dest)])
            print(f"  resumed: {r.files[0]}")
            fails += not r.ok or r.files[0].resumed_from == 0
            h = t.stat([dest], hashes=True)[dest]
            print(f"  CRC on card {h.crc:08X} vs local {zlib.crc32(f.read_bytes()):08X}")
            fails += h.crc != zlib.crc32(f.read_bytes())
        if "pull" in what:
            f = data("pull10.bin", 10_000_000, 3)
            t.push_batch([pt.PushItem(f, f"{D}/pull10.bin")])
            out = WORK / "pulled.bin"
            r = t.pull([(f"{D}/pull10.bin", out)])
            fails += not r.ok or out.read_bytes() != f.read_bytes()
            report("pull 10 MB", 10_000_000, r.seconds, "n/a")
        if not a.keep:
            r = t.delete_batch([D], recursive=True)
            print(f"cleanup: {r[0].status} ({r[0].bytes} files)")
    finally:
        t.close()
    print("FAILURES:", fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
