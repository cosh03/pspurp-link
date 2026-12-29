# pspurp-link transfer engine (xfer)

Fast, safe batch file transfer PC <-> PSP over the pspurp-link USB cable. PC library:
the PSPURP app's `pspurp/core/psplink_transfer.py` ([cosh03/pspurp](https://github.com/cosh03/pspurp)) (fake PSP for tests: `psplink_fake.py`). HW test: `tools/xfer-hwtest.py`.

## Path of the bytes

```
PC tool --TCP 127.0.0.1:10008--> usbhostfs_pc (host/usbhostfs_pc, our fork) --USB--> pspurp_link.prx (link/xfer.c)
```

- usbhostfs_pc listens on base port + 8 (10008). One client; a new client replaces the old one (the PSP gets
  end-of-stream for the old session). On connect it sends `'T'` on async channel 4 to wake the PSP.
- Two new usbhostfs commands (stock PSPLink never sends them; the fork stays compatible with it):
  `TUN_RECV` 0x8FFC0020 `{maxlen, timeout_ms}` -> `{res, gen}` + res bytes (res -1 no client, -2 EOF), and
  `TUN_SEND` 0x8FFC0021 `{gen}` + data -> `{res}`.
- PSP: thread `PURPXfer` waits for the wake, then a receiver pulls the stream with TUN_RECV (up to
  `xfer_chunk` KB, default 256, into `xfer_bufs` (3) 64-byte aligned buffers, direct USB receives, no bounce
  copy) while thread `PURPXferWrite` parses and writes ms0: (USB and the memory stick overlap). Buffers come
  from user memory in the launcher, kernel memory first inside a game (smaller), and are freed after the session.
  The writer's 32 KB stack comes from kernel partition 1 when that keeps cardio's floor + the stack + 16 KB, else
  from partition 4 (`stackMpid` 4; the Media Engine's memory, zeroed at every ME boot / resume, so only a fallback;
  a user-memory stack is refused for a kernel thread, 800200D1), and xfer's partition-1 allocations always leave
  cardio's 64 KB kernel floor + a partition-1 writer stack + 16 KB: over WiFi the net
  modules leave the kernel ~94 KB, and a kernel writer stack there made every write of the session fail 80020190
  (Slim 2026-12-11). The session line in link.log ends with `write <K>[ x2], writer stack p<1|4>`.
  Replies are batched (8 KB) and flushed as soon as the writer has no queued data (before 2026-12-10: after 20 ms
  of idle, which every request/answer round trip paid), and at least every 0.5 s while it is busy.
- File data goes through a 128 KB aligned gather buffer (32 KB in a game). With a second one (when memory allows:
  launcher user memory above the floor, else kernel memory) a file bigger than one piece is written with
  `sceIoWriteAsync` (async thread at the writer's priority) while the next piece is copied + CRC'd; the card lock
  and the link IO lock stay held while a write is in flight and are let go before the writer waits for data.
- An idle client is polled at ~12 Hz for 30 s, then ~5 Hz (one 20 ms TUN_RECV per poll). A client that replaces
  the session's client: its first data (≤ 4 KB, its HELLO) is kept and served by the next session at once; after a
  session ended by EOF a client already waiting is served without waiting for the next wake (≤ 5 s before).
- Runs in every link mode (dev and `user`), independent of the shell flag; `xfer=0` in link.ini turns it off.
  Shell command `xfer` prints the last session's stats (time in open/write/close/rename/chstat, waits).

## Stream format (little endian)

Every message: `u32 magic 0x31465850 ("PXF1"), u16 type, u16 flags, u32 seq, u32 plen` + plen payload (<= 4096).

| PC -> PSP | payload | reply |
|---|---|---|
| 1 HELLO | u32 version | R_HELLO `{u32 version(4), chunk, nbufs, flags(1=in launcher, 2=a batch journal waits for recovery), u64 card free, u64 card total, u32 cluster}` + busy path (v1: no space fields) |
| 2 PUT | `u64 size, u64 offset, u32 crc32, u32 mtime` + path; then exactly size-offset raw bytes | R_RESULT |
| 3 DELETE | path (flags 1 = recursive tree; refused for `ms0:/X`, `ms0:/PSP/X` and PSPURP's own folders) | R_RESULT (bytes = files removed) |
| 4 MKDIR | path (mkdir -p) | R_RESULT |
| 5 RENAME | old\0new in the SAME folder (flags 1 = overwrite a file); across folders: 0x8F58000C (the PSP's FAT rename would rename in place and say ok) | R_RESULT |
| 6 MANIFEST | dir (flags 1 recursive, 2 CRC every file) | R_ENTRY per item (relative name), R_DONE |
| 7 STAT | paths\0paths... (flags 2 = CRC) | R_ENTRY per path (absolute), R_DONE |
| 8 GET | `u64 offset, u64 len(0=all)` + path | R_DATA `{i32 status, u64 total, u64 n}` + n raw bytes, then R_RESULT (crc) |
| 9 SYNC | - | R_RESULT |
| 10 CLEAN | dir: delete `*.part` below it | R_RESULT (bytes = count) |
| 11 BYE | - (syncs, ends the session) | R_RESULT |
| 12 PING | - | R_RESULT |
| 14 STATFS | - | R_STATFS `{i32 status, u64 free, u64 total, u32 cluster}` (devctl 0x02425818 on ms0:) |
| 16 SBEGIN (v4) | `{u32 files, u64 bytes, u32 list_len}` + label; then list_len raw bytes = the verify list (journal) | R_RESULT (0 = journal on the card, direct writes allowed) |
| 17 SCOMMIT (v4) | - (the PC checked the verify list) | R_RESULT |
| 18 RECOVER (v4) | - | R_RESULT (bytes = half-written files removed; XE_BUSY = journal kept, entries in the running game's folder) |
| 13 CLOCK | empty = read; or `u64 unix(0 keep), i32 tz_min(-100000 keep), i32 dst(-1 keep)`, flags 1 = manual | R_CLOCK `{i32 status, u64 unix, i32 tz_min, i32 dst}` |

R_RESULT `{i32 status, u32 crc, u64 bytes, u32 ms}` + path. R_ENTRY `{i32 status, u32 mode(1=dir), u64 size,
u32 mtime, u32 crc}` + name. R_DONE `{i32 status, u32 count}`. Status: 0, a PSP kernel error 0x8001xxxx (newlib
errno: 02 not found, 1C card full, ...) or 0x8F58000n: 1 bad path, 2 busy (running game's folder), 3 CRC
mismatch, 4 short, 5 resume offset mismatch, 6 protocol, 8 delete too close to the root, 9 value out of range, 10 clock sync off, 11 no space, 12 rename across folders, 13 skipped (PF_IFOK after a failed file).

PUT flags: 1 verify CRC32 (zlib), 2 set mtime, 4 no `.part` (write the final name; for a staging folder the
caller renames itself), 8 read back from the card and CRC again, 16 sceIoSync after the file, 32 `<path>` is known not to exist
(skip removing it before the rename), 64 keep the partial file if the session ends mid-file (resume), 128 (v4) DIRECT:
with 32 + 2, no 64/4, inside a journaled batch: write the final name straight away (no `.part`, no rename).
256 (v5) IFOK: skip the file (status 0x8F58000D, its data read and dropped) when any PUT since the last SBEGIN /
BATCH failed. The PC sends a game's provisional manifest, the deletes, its files and its final manifest (IFOK) in
ONE stream: the final manifest never lands over files that failed (before: 3 batches + a delete round, each with
its lookups, journal, verify). Links below 5 ignore unknown flags, so the PC sends IFOK only to version 5+.

## Safety rules (PSP side)

- PUT writes `<path>.part` (parents created) strictly sequentially (no preallocation, no seek past the end;
  a resume seeks to the current end only), CRC32 over the whole file, close, remove the old `<path>`, rename.
- Any write failure (CRC, short, card full, I/O error) deletes the `.part`. Anything that ends the session
  mid-file (cable out, sleep, PC cancel, new client, LoadExec via xfer_stop) closes it and DELETES it, unless
  the PUT had flag 64 (PC library `resume=True`): then it is kept and the PC resumes it by offset (`.part` size
  from STAT; a wrong prefix fails the CRC and the file is sent again from 0).
- The PC library (default `resume=False`) deletes stale `*.part` files in every folder a batch touches before
  sending, and checks free space first (sizes rounded up to clusters + 1 MiB): nothing is sent if it does not fit.
- Lost clusters: if the PSP crashes or loses power DURING a write (or a hung LoadExec ends in a power cycle),
  the FAT driver has already taken clusters that no directory entry owns. The PSP never frees them; only a
  card check (fsck / chkdsk of the memory stick in USB storage mode, e.g. `fsck.vfat -a` on the partition)
  gets the space back. Suggested app action: "Check card" (USB storage mode -> fsck -> report freed MB).
  2026-12-03: 525 MB of lost clusters (one 547 MB chain of 0xFF) on the owner's card after the hangs.
- Writes go only to `ms0:/` or `ef0:/`, no `..`, <= 230 chars.
- Busy folder: `pspurpLinkSetBusyPath(path)` (exported by the PSPURPLink library, "" clears) or a link
  argument `busy=<path>` (argv[3+]). Without one, inside a game (no PSPURPLauncher module loaded) the whole
  `<home>/games` tree is refused (home = the folder in `ms0:/PSP/PSPURP/home.txt` when PSPURP sits in a
  `PSP/GAME/CAT_<name>/` category folder, else `ms0:/PSP/GAME/PSPURP`; `link/pspurp_home.h`, read at each check, so
  a move by the PC counts at once). The PC library checks HELLO's busy path too. Recursive deletes keep
  `<home>`, `<home>/games` and the default folders. Shell `exit` LoadExecs `<home>/EBOOT.PBP`.
- mtime: unix seconds written as the FAT time fields as if they were UTC, read back the same way: round trip
  is exact to FAT's 2 s; files written by other tools (USB storage) differ by the time zone (the library then
  falls back to CRC compare).
- Session end: client EOF, a new client, BYE, USB down or suspend (`link_quiet`). An idle client is polled at ~5 Hz
  after 2 s without data (else every 20 ms). Without a wake the PSP probes for a waiting client every 5 s.

## Clock

CLOCK (and the shell's `clock [set <unix|-> [tz_min|-] [dst|-] [force]]`) reads/sets the RTC in UTC
(sceRtc_driver 0x9763C138 sceRtcSetCurrentTick, 6.60/6.61 NID) and the XMB's `/CONFIG/DATE` registry keys
`time_zone_offset` (minutes, -720..840, multiple of 15) and `summer_time` (0/1). Years 2000-2100. Only while
the launcher runs (PSPURPLauncher module), never in a game (0x8F580002). With `clock_sync=0` in
`<home>/state.txt` (launcher setting "Sync clock with PC") only a manual request (flag 1: the PC's
Fix button) is done, else 0x8F58000A. The launcher notices the RTC jump and journals it. The XMB reads the
registry when it starts.

## Measured (PSP Street, card ~87% full, 2026-12-03)

| test | before (cp/cpr over host0:) | USB storage | xfer |
|---|---|---|---|
| one 50 MB file | 3.65 MB/s | 7.1 MB/s | 5.7-6.3 MB/s (USB 1.7 s, card write 5.2 s of 8 s) |
| 500 files / 20 MB, safe (.part + CRC + rename + mtime) | 353 KB/s (cpr: 518 KB/s on the day) | 241 KB/s | 328 KB/s |
| same, staging folder (no .part, no mtime, one folder rename) | | | 596 KB/s |
| 500 unchanged files re-pushed (all skipped) | | | 0.4 s |
| manifest 510 entries / with CRC of 20 MB | | | 0.3 s / 10.8 s |
| pull 10 MB | | | 3.1 MB/s |

Small files are bound by the memory stick's FAT work (open ~22 ms, close ~25 ms, rename ~40 ms, chstat ~18 ms per
file on this card), not USB. Unaligned or split writes cost ~3x (fixed: 128 KB aligned gather buffer).
USB receive requests > 64 KB stalled the link: keep `xfer_req=64`.

## Batch totals (version 3) and the PSP's progress window

`15 BATCH` payload `{u32 files, u64 bytes}` + label (UTF-8, e.g. the game title): sent by the PC before a batch of
PUTs (only to a link whose HELLO version is 3 or more; older links end the session on an unknown message). Answer:
R_RESULT. The link fills a `struct xfer_status` (link/xfer_status.h) the launcher owns: its address comes in the
link's argv as `status=0x<addr>` (user RAM 0x08800000+, or kernel RAM for the menu plugin). Per PUT: file number,
path, file size / bytes written; per write: batch bytes written. State: ACTIVE from BATCH (or the first PUT of a
PC app that sends none), DONE after the last file or at session end, ERROR on a failed PUT or a file cut off
(XE_ABORT). The launcher draws the window from it every frame (seqlock: odd seq = being written).
In the launcher the writer thread runs at priority 0x21, just below the launcher's UI thread (0x20): at 0x18 the copy,
CRC and Memory Stick work took every spare cycle and the screen froze for the whole transfer. In a game: 0x18.

## Streamed (journaled) batches (version 4)

The PUT stream was already one continuous, pipelined stream (no per-file round trip): small files are bound by the
Memory Stick's FAT work per file, not by USB. Version 4 cuts that work for files that are NEW on the card and keeps
every file safe:

1. `SBEGIN` carries the batch totals (for the progress window, like BATCH) and the batch's verify list, which the
   PSP writes to `ms0:/PSP/PSPURP/xfer-journal.bin` (+ sceIoSync) BEFORE the first file. Entry: `u64 size, u32 crc,
   u32 mtime, u16 flags (1 DIRECT, 2 KEEP), u16 path length` + path. An old journal is settled first (below).
2. The files follow back to back as PUTs. A new file (PC: missing in its folder's listing; PSP: `O_CREAT|O_EXCL`, no
   `O_TRUNC`, end must be 0, else it goes the `.part` way as a normal replace) with an mtime is written to its final
   name: open + write + close + chstat instead of open + write + close + rename + chstat (~65 vs ~105 ms per file on
   the owner's card). Replaced files still go `.part` -> remove old -> rename. Any failure / cut-off removes the
   direct file (it was new).
3. The PC reads the touched folders' listings (all asked at once) and checks every written file's size: a missing or
   wrong one is an error (sent again; a wrong direct file is deleted). Then `SCOMMIT` removes the journal.

A direct file only counts as complete when its mtime is set (the last step). Session ends (cable out, cancel,
sleep, new client, xfer_stop) still close + delete the cut-off file, so the journal stays consistent (the engine
remembers that: the next SBEGIN just deletes the old journal). After a crash / power loss (module freshly loaded,
journal on the card) HELLO sets flag 2; `RECOVER` (the PC sends it before planning) or the next `SBEGIN` walks the
journal: a listed direct file whose size or mtime (+-2 s) is wrong is removed, a listed `<path>.part` is removed
(unless KEEP), then the journal goes. Entries in the busy folder stay (journal kept, XE_BUSY; that batch then uses
`.part` for everything). Finished files stay, so the PC's next push skips them (resume after the last complete file).
Older PC apps never send 16-18 and never set 128: nothing changes for them. The PC library falls back to the
version 3 path (BATCH + `.part` for all) for links below 4.

Expected on the owner's PSP (per-operation costs above): new small files 105 -> 65 ms of FAT work each, e.g. 500 x 40 KB
~8 -> ~12 files/s, 1000 x 2 KB ~9 -> ~15 files/s; replaced files unchanged; one journal write + one folder listing
pass per batch (~0.1 s + ~0.6 ms per file). Not measured on hardware yet: `tools/xfer-hwtest.py stream`.
