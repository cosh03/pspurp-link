#!/bin/bash
# shot-tear-test.sh <tag> [n=6] : n back-to-back scrshots (hold the PSP lock) -> psplink-host/shots/tear/<tag>-<i>.png;
# prints each link reply, the pixel hash per shot and how many distinct images (static screen: expect 1).
H=$(cd "$(dirname "$0")/../../psplink-host" && pwd); T=${1:?tag}; N=${2:-6}; D=$H/shots/tear; mkdir -p "$D"
for i in $(seq "$N"); do
  F=.tear-$$-$i.bmp
  OUT=$(timeout 25 "$H/pspcmd.sh" "scrshot host0:/$F force" 2>&1); ROOT=$(echo "$OUT" | sed -n 's/^HOST0=//p' | head -1)
  for k in $(seq 40); do [ -s "$ROOT/$F" ] && break; sleep 0.25; done; sleep 0.3
  echo "$OUT" | grep -v '^HOST0=' | grep scrshot
  [ -s "$ROOT/$F" ] && magick "$ROOT/$F" "$D/$T-$i.png" && rm -f "$ROOT/$F"
done
for f in "$D/$T"-*.png; do echo "$(magick identify -format '%#' "$f" | cut -c1-12) $f"; done | tee /tmp/tear-$T.txt
echo "distinct: $(cut -d' ' -f1 /tmp/tear-$T.txt | sort -u | wc -l) / $N"
