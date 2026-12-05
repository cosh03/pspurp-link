#!/usr/bin/env python3
"""Step-by-step hardware hunt for a link drop / crash in xfer (v3 per-file path vs v4 streamed batches).

    tools/xfer-steptest.py [--dir ms0:/xfertest/step] [--control] [--from N]

Each step pushes a small set, then PINGs; it stops at the first step that loses the link, waits, and says whether the
link came back. --control: only the v3 steps (run it with the card's normal link loaded: does it drop without v4?).
With a trace build (out/pspurp_link_trace.prx, xfer_trace=2) the PSP's link.log ends with the last step it began
("xt put <seq> ..."); copy it off the card afterwards. Everything lands under --dir and is deleted at the end."""
from __future__ import annotations

import argparse
import os
import random
import sys
import time
from pathlib import Path

sys.path.insert(0, os.environ.get("PSPURP_APP", str(Path.home() / "pspurp")))
from pspurp.core import psplink_transfer as pt  # noqa: E402

WORK = Path(os.environ.get("XFER_WORK", Path.home() / ".cache" / "pspurp-xfer-testdata")) / "step"
JNL = "ms0:/PSP/PSPURP/xfer-journal.bin"


def files(n: int, size: int, tag: str) -> list:
    out = []
    for i in range(n):
        p = WORK / tag / f"d{i // 50:02}" / f"f{i:03}.dat"
        if not p.exists() or p.stat().st_size != size + i % 97:
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(random.Random(hash((tag, i))).randbytes(size + i % 97))
        out.append(p)
    return out


STEPS = [   # name, files, size, stream (None = the replace of the step before)
    ("v3  1 x 4 KB", 1, 4000, False),
    ("v3  5 x 4 KB", 5, 4000, False),
    ("v4  1 x 4 KB new", 1, 4000, True),
    ("v4  5 x 4 KB new", 5, 4000, True),
    ("v4  5 x 4 KB replaced", 5, 4000, None),
    ("v3  50 x 40 KB", 50, 40000, False),
    ("v4  50 x 40 KB new", 50, 40000, True),
    ("v4  50 x 40 KB replaced", 50, 40000, None),
    ("v3  500 x 40 KB", 500, 40000, False),
    ("v4  500 x 40 KB new", 500, 40000, True),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="ms0:/xfertest/step")
    ap.add_argument("--control", action="store_true")
    ap.add_argument("--from", dest="start", type=int, default=1)
    ap.add_argument("--only", type=int, default=0, help="run just this step")
    ap.add_argument("--clean", action="store_true", help="only delete --dir (and a leftover journal) and stop")
    a = ap.parse_args()
    D = a.dir.rstrip("/")
    t = pt.PspTransfer.connect()
    print(f"hello: version {t.hello.version}, launcher {t.hello.in_launcher}, journal_pending {t.hello.journal_pending}, "
          f"free {t.hello.card_free and t.hello.card_free // 2**20} MB, ping {t.ping() * 1000:.0f} ms", flush=True)
    t.delete_batch([D], recursive=True)
    if a.clean:
        n = t.recover()
        print(f"cleaned {D} (journal recovery removed {n})")
        t.close()
        return 0
    last = None
    for k, (name, n, size, stream) in enumerate(STEPS, 1):
        if k < a.start or (a.control and (stream is not False)) or (a.only and k != a.only):
            continue
        if stream is not False and (t.hello.version or 0) < pt.STREAM_VERSION:
            print(f"step {k} {name}: skipped (link version {t.hello.version})")
            continue
        if stream is None:
            fs, tag, stream = last
            for f in fs:
                f.write_bytes(os.urandom(f.stat().st_size))
        else:
            tag = f"s{k:02}"
            fs = files(n, size, tag)
        items = [pt.PushItem(f, f"{D}/{tag}/{f.relative_to(WORK / tag).as_posix()}") for f in fs]
        print(f"step {k:2} {name}: ...", end=" ", flush=True)
        t0 = time.monotonic()
        try:
            r = t.push_batch(items, compare="none", stream=stream)
            ms = t.ping() * 1000
        except pt.LinkError as e:
            print(f"LINK LOST after {time.monotonic() - t0:.1f} s: {e}")
            print("waiting 8 s, then trying the link again ...", flush=True)
            time.sleep(8)
            try:
                t2 = pt.PspTransfer.connect()
                print(f"link back: version {t2.hello.version} journal_pending {t2.hello.journal_pending} "
                      f"ping {t2.ping() * 1000:.0f} ms (the link survived: a USB / host-side drop)")
                t2.close()
            except pt.LinkError as e2:
                print(f"link NOT back ({e2}): the PSP side died or left the bus")
            print(f"FAILED AT STEP {k}: {name}")
            return 2
        secs = time.monotonic() - t0
        print(f"{'ok' if r.ok else 'ERRORS'} in {secs:.2f} s ({len(fs) / secs:.1f} files/s), ping {ms:.0f} ms"
              + ("" if r.ok else f" {[(f.dest, f.message) for f in r.errors[:3]]}"), flush=True)
        if not r.ok:
            print(f"FAILED AT STEP {k}: {name}")
            return 1
        last = (fs, tag, stream)
    st = t.stat([JNL])
    print(f"journal: {'gone (ok)' if st[JNL] is None else 'STILL THERE'}")
    r = t.delete_batch([D], recursive=True)
    print(f"cleanup: {r[0].status} ({r[0].bytes} files)")
    t.close()
    print("ALL STEPS OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
