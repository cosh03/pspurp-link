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
  Replies are batched (8 KB) and flushed when the writer has nothing to do for 20 ms.
- Runs in every link mode (dev and `user`), independent of the shell flag; `xfer=0` in link.ini turns it off.
  Shell command `xfer` prints the last session's stats (time in open/write/close/rename/chstat, waits).

## Stream format (little endian)

Every message: `u32 magic 0x31465850 ("PXF1"), u16 type, u16 flags, u32 seq, u32 plen` + plen payload (<= 4096).

| PC -> PSP | payload | reply |
|---|---|---|
| 1 HELLO | u32 version | R_HELLO `{u32 version(3), chunk, nbufs, flags(1=in launcher), u64 card free, u64 card total, u32 cluster}` + busy path (v1: no space fields) |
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
| 13 CLOCK | empty = read; or `u64 unix(0 keep), i32 tz_min(-100000 keep), i32 dst(-1 keep)`, flags 1 = manual | R_CLOCK `{i32 status, u64 unix, i32 tz_min, i32 dst}` |

R_RESULT `{i32 status, u32 crc, u64 bytes, u32 ms}` + path. R_ENTRY `{i32 status, u32 mode(1=dir), u64 size,
u32 mtime, u32 crc}` + name. R_DONE `{i32 status, u32 count}`. Status: 0, a PSP kernel error 0x8001xxxx (newlib
errno: 02 not found, 1C card full, ...) or 0x8F58000n: 1 bad path, 2 busy (running game's folder), 3 CRC
mismatch, 4 short, 5 resume offset mismatch, 6 protocol, 8 delete too close to the root, 9 value out of range, 10 clock sync off, 11 no space, 12 rename across folders.

PUT flags: 1 verify CRC32 (zlib), 2 set mtime, 4 no `.part` (write the final name; for a staging folder the
caller renames itself), 8 read back from the card and CRC again, 16 sceIoSync after the file, 32 `<path>` is known not to exist
(skip removing it before the rename), 64 keep the partial file if the session ends mid-file (resume).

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
