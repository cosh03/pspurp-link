#!/bin/bash
# rsync to the build host (BUILD_HOST in local.env), build there, fetch out/
set -e
R=$(cd "$(dirname "$0")" && pwd); [ -f "$R/local.env" ] && . "$R/local.env"
[ -n "$BUILD_HOST" ] || { echo "sync.sh: BUILD_HOST is not set (copy local.env.example to local.env)" >&2; exit 1; }
H=$BUILD_HOST; D=${BUILD_DIR:-pspurp/pspurp-link}
rsync -az --delete --exclude .git --exclude out --exclude '*.o' --exclude '*.elf' --exclude '*.prx' "$R/" $H:$D/
ssh $H "bash -c 'cd ~/$D && ./build.sh $*'" 2>&1
mkdir -p "$R/out" && rsync -az $H:$D/out/ "$R/out/"
