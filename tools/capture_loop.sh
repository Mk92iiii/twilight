#!/bin/bash
# capture_loop.sh [max_runs] [seconds] - static-recompile everything the game has revealed, run it, repeat.
# Each run: build captured-but-unbuilt NRO modules, translate captured shaders, rebuild the exe, run the game for
# [seconds]; loop while the run revealed new NRO modules or new shaders.
cd "$(dirname "$0")/.."
source tools/env.sh
MAX=${1:-12}
SECS=${2:-120}
for i in $(seq 1 $MAX); do
  sh tools/rebuild_nro.sh | grep -E "functions:|untranslated|built|error"
  bash tools/build_shaders.sh | tail -1
  bash tools/build_game.sh 2>&1 | grep -E "error|built"
  nro_before=$(ls work/nro/*.nro 2>/dev/null | wc -l)
  sh_before=$(ls work/shaders/*.bin 2>/dev/null | wc -l)
  SSBU_NOBOX=1 SSBU_WATCHDOG=$SECS timeout $((SECS + 60)) ./work/build/ssbu.exe > /dev/null 2>&1; code=$?
  nro_after=$(ls work/nro/*.nro 2>/dev/null | wc -l)
  sh_after=$(ls work/shaders/*.bin 2>/dev/null | wc -l)
  echo "run $i: exit $code, NRO modules $nro_before -> $nro_after, shaders $sh_before -> $sh_after; $(grep -a -m1 PANIC work/build/ssbu.log)"
  grep -a "\] vk: [0-9]* draws" work/build/ssbu.log | tail -1
  if [ "$nro_after" -le "$nro_before" ] && [ "$sh_after" -le "$sh_before" ]; then break; fi
done
