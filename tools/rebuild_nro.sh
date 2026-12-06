#!/bin/sh
# rebuild_nro.sh - import NROs captured at runtime, recompile the new ones, relink the game
cd "$(dirname "$0")/.."
export PYTHONIOENCODING=utf-8
py -3 -I tools/nro_import.py . || exit 1
for b in work/exefs/nro_*.bin; do
  m=$(basename "$b" .bin)
  # recomp_module.sh redoes each step whose inputs changed (analysis, EH landing pads + setjmp sites, translation)
  bash tools/recomp_module.sh $m
done
sh tools/build_game.sh | grep -E "error|built"
