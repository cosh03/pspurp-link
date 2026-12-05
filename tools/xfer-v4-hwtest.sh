#!/bin/bash
# xfer-v4-hwtest.sh: hardware test of xfer v4 (streamed / journaled batches) on the real PSP, v3 path vs v4 side by side.
# Before: close the PSPURP app (the tunnel takes ONE client), PSP on the cable in dev mode (pspcmd shell), launcher home.
# Loads out/pspurp_link.prx for this power cycle only (xfer-tryload.sh), then puts the app's bundled link back on the card.
# Writes and deletes only ms0:/xfertest/v4 (+ the journal ms0:/PSP/PSPURP/xfer-journal.bin, gone at the end).
set -e
R=$(cd "$(dirname "$0")/.." && pwd); [ -f "$R/local.env" ] && . "$R/local.env"
H=${PSP_HOST_TOOLS:?set PSP_HOST_TOOLS in local.env}
APP=${PSPURP_APP:-$HOME/pspurp}
if ss -tn state established '( dport = :10008 )' | grep -q 10008; then
  echo "a program is connected to the transfer tunnel (PSPURP app?): close it first"; exit 1
fi
"$H/psp-lock" acquire xfer-v4-hwtest 60
trap '"$H/psp-lock" release xfer-v4-hwtest >/dev/null' EXIT
cp "$APP/pspurp/runtimes/pspurp-link/pspurp_link.prx" "$H/run/link-app-bundled.prx"
GOOD=link-app-bundled.prx "$R/tools/xfer-tryload.sh"
mkdir -p "$H/logs"
LOG="$H/logs/xfer-v4-hwtest-$(date +%m%d-%H%M).txt"
PSPURP_APP="$APP" "$APP/.venv/bin/python" "$R/tools/xfer-hwtest.py" stream --dir ms0:/xfertest/v4 2>&1 | tee "$LOG"
echo "log: $LOG  (power-cycle or replug the PSP afterwards to go back to the card's link)"
