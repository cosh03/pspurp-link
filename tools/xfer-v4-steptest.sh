#!/bin/bash
# xfer-v4-steptest.sh [control|trace|trace1|plain] [--only N | --from N]: narrow hardware hunt for the drop seen in xfer-v4-hwtest (2026-12-05 16:33).
# Before: close the PSPURP app (the tunnel takes ONE client); PSP on the cable in dev mode (pspcmd shell), launcher home.
#   (no arg)  loads the TRACE build (out/pspurp_link_trace.prx: xfer_trace=2, every xfer step flushed to link.log) for
#             this power cycle, runs the steps (1 file, 5, ... 500; v3 and v4 alternating), stops at the first drop
#   control   loads the app's bundled link (v3) instead and runs only the v3 steps (does it drop without v4 too?)
# The card's link is put back to the app's bundled one either way; link.log is copied to psplink-host/logs when the shell
# still answers (else: take PSP/GAME/PSPURPLINK/link.log off the card in USB storage mode).
R=$(cd "$(dirname "$0")/.." && pwd); [ -f "$R/local.env" ] && . "$R/local.env"
H=${PSP_HOST_TOOLS:?set PSP_HOST_TOOLS in local.env}
APP=${PSPURP_APP:-$HOME/pspurp}
if ss -tn state established '( dport = :10008 )' | grep -q 10008; then
  echo "a program is connected to the transfer tunnel (PSPURP app?): close it first"; exit 1
fi
"$H/psp-lock" acquire xfer-v4-steptest 60 || exit 1
trap '"$H/psp-lock" release xfer-v4-steptest >/dev/null' EXIT
cp "$APP/pspurp/runtimes/pspurp-link/pspurp_link.prx" "$H/run/link-app-bundled.prx"
c() { timeout 25 "$H/pspcmd.sh" "$@" 2>&1 | grep -v '^HOST0='; }
TS=$(date +%m%d-%H%M); LOG="$H/logs/xfer-v4-steptest-$TS.txt"; mkdir -p "$H/logs"
MODE=${1:-trace}; shift
case "$MODE" in
  control) PRX="$H/run/link-app-bundled.prx"; ARGS=--control;;
  trace)   PRX="$R/out/pspurp_link_trace.prx"; ARGS=;;     # xfer_trace=2: every step flushed to the card (slow)
  trace1)  PRX="$R/out/pspurp_link_trace1.prx"; ARGS=;;    # xfer_trace=1: steps in link.log, normal flushes
  plain)   PRX="$R/out/pspurp_link.prx"; ARGS=;;           # no trace
  *) echo "mode: control | trace | trace1 | plain  [steptest args, e.g. --only 9]"; exit 2;;
esac
GOOD=link-app-bundled.prx PRX="$PRX" "$R/tools/xfer-tryload.sh"
PSPURP_APP="$APP" "$APP/.venv/bin/python" "$R/tools/xfer-steptest.py" $ARGS "$@" 2>&1 | tee "$LOG"
sleep 2
c "cp ms0:/PSP/GAME/PSPURPLINK/link.log host0:/link-steptest.log" && mv "$H/run/link-steptest.log" "$H/logs/link-steptest-$TS.log" 2>/dev/null \
  && echo "PSP link.log: $H/logs/link-steptest-$TS.log (last 'xt' lines = the last xfer step begun)" \
  || echo "shell not answering: take PSP/GAME/PSPURPLINK/link.log off the card (USB storage mode) for the 'xt' trace"
c "cp host0:/link-app-bundled.prx ms0:/PSP/GAME/PSPURPLINK/pspurp_link.prx" >/dev/null || echo "NOTE: card link not restored (shell down): copy $APP/pspurp/runtimes/pspurp-link/pspurp_link.prx to PSP/GAME/PSPURPLINK/ by hand"
echo "log: $LOG"
