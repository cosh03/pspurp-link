<p align="center"><a href="https://github.com/cosh03/pspurp"><img src="https://raw.githubusercontent.com/cosh03/pspurp/main/assets/brand/pspurp-logo-horizontal-2x.png" width="568" alt="PSPURP – PSP Ultimate Revival Project"></a></p>

# PSPURP link

**The PSP side of PSPURP's "always connected" mode: a small USB link for custom firmware PSPs that lets the PSPURP
desktop app read and write the memory stick while the PSP keeps running its launcher (no USB drive mode needed).**

Website: https://pspurp.quire-studio.com · App: [cosh03/pspurp](https://github.com/cosh03/pspurp) ·
Launcher: [cosh03/pspurp-launcher](https://github.com/cosh03/pspurp-launcher)

## What it is

pspurp-link is a stripped-down descendant of [PSPLink](https://github.com/pspdev/psplinkusb) (its `usbhostfs`
driver, so the PC side is still `usbhostfs_pc` and `host0:` on the PSP), plus:

- **xfer**, a batch transfer engine: many files in one stream, writes overlapped with USB receives, a CRC per file,
  atomic `.part` → rename, free-space check before a push, cut-off files deleted (or resumed on request), manifests
  with CRCs, pulls. Protocol and design: [XFER.md](XFER.md).
- **clock**: read/set the PSP's RTC (UTC), time zone and summer time, for the app's "Keep the PSP's clock correct".
- **Says why a connection ended**: `usbhostfs_pc` writes one dated `LINK up` / `LINK down` line per connection with the
  port, the cause and the last battery level (`grep LINK`; `host/usbhostfs_pc/droplog.h`).
- **Power-safe**: its own power callback takes USB down before a suspend and back up after the resume, so the PSP
  sleeps and wakes normally with the link loaded (stock PSPLink's extras break sleep for the rest of the power cycle).
- **Two modes**: `user` (the everyday link the PSPURP launcher and HOME menu load when the cable is in: USB +
  transfers + power callback only) and `dev` (adds the PSPLink-style shell, tty and crash capture for development).
  Flags live in `link.ini` (ms0:/PSP/GAME/PSPURPLINK/link.ini).

The PSPURP app installs it to `ms0:/PSP/GAME/PSPURPLINK/` at sync; the launcher loads `pspurp_link.prx` when the
cable is plugged in.

PC side: `host/usbhostfs_pc` is PSPLink's `usbhostfs_pc` with a TCP tunnel (port 10008) to the transfer engine.
It uses libusb-1.0 and needs permission to open the PSP's USB device (054c:01c9), e.g. a udev rule:

```
SUBSYSTEM=="usb", ATTR{idVendor}=="054c", ATTR{idProduct}=="01c9", MODE="0666", TAG+="uaccess"
```

PSPURP 0.5 uses the link on Linux only; Windows keeps syncing through USB drive mode until a Windows relay ships.

## Remote input and sleep (developer mode shell)

For automated tests: `press <buttons> [hold_ms] [count] [period_ms]`, `analog <x> <y> [ms]`, `hold <buttons|none>`,
`release`, `wait <ms>`, `play <tokens>`, `input [stop]`, `suspend [secs]` (link/remote.c). Input goes through the
controller driver's own emulation slot (sceCtrlSetButtonEmulation / sceCtrlSetAnalogEmulation, found by their
6.60 NIDs), so every game, the latches, kernel readers and the HOME button path see it; no code patches, no memory
in the game's partition, no Memory Stick I/O. `suspend` = scePowerRequestSuspend (the POWER switch); the PC can't
wake the PSP (USB is off while it sleeps); `suspend <secs>` additionally sets the SYSCON alarm (experimental
auto-wake). PC side: `psplink-host/pspress.sh "cross*20@1s, start, circle"`.

## Build

Needs the [pspdev](https://github.com/pspdev/pspdev) toolchain (`PSPDEV`, default `/usr/local/pspdev`) and, for
the PC relay, libusb-1.0 development files.

```sh
./build.sh                         # out/pspurp_link.prx, out/EBOOT.PBP (bootstrap), out/crashtest.prx, out/link.ini
make -C host/usbhostfs_pc          # the PC relay
```

`sync.sh` builds on another machine (copy `local.env.example` to `local.env`). `tools/` has the hardware test and
benchmark of the transfer engine (`xfer-hwtest.py`, needs the PSPURP app checkout) and install helpers.

## Tested

PSP Street (E1000) with PRO 6.60 CFW. Other models and ARK-4 / ARK-5 are untested.

## Licence

BSD 3-Clause, the same licence as PSPLink ([LICENSE](LICENSE)): PSPLink (c) its authors and pspdev; the PSPURP
additions (c) PSPURP contributors under the same terms.
