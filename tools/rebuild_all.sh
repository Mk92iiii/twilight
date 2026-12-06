#!/bin/sh
# rebuild_all.sh - discovery -> C -> objects -> exe -> one test run (log in work/build/ssbu.log)
cd "$(dirname "$0")/.."
export PYTHONIOENCODING=utf-8
for m in ${MODS:-rtld subsdk0 sdk main}; do
  py -3 -I tools/nxfuncs.py work/exefs $m | grep -E "^functions:|coverage_of" | sed "s/^/$m /"
done
for m in rtld subsdk0 sdk main; do
  py -3 -I tools/nxrecomp.py . $m | grep -E "^module|chunks_rewritten|untranslated"
  sh tools/build_module.sh $m
done
sh tools/build_game.sh | grep -E "error|built"
SSBU_NOBOX=1 timeout 120 ./work/build/ssbu.exe; echo "test run exit=$?"
