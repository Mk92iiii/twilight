#!/bin/bash
# recomp_all.sh [parallel modules] - bring every module up to date (see recomp_module.sh), then link the game.
# Unchanged modules are skipped in a second or so; changed ones run P at a time.
cd "$(dirname "$0")/.."
source tools/env.sh
P=${1:-4}
T=$(date +%s)
mods="main sdk subsdk0 rtld $(ls work/exefs/nro_*.bin 2>/dev/null | xargs -n1 basename | sed 's/\.bin$//')"
printf '%s\n' $mods | xargs -P "$P" -I{} bash tools/recomp_module.sh {} 3
bash tools/build_game.sh 2>&1 | grep -E "error|built"
echo "recomp_all: $(( $(date +%s) - T ))s"
