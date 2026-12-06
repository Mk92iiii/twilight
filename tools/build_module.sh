#!/bin/sh
# build_module.sh <module> [opt]  - compile every chunk of work/recomp/<module> into work/build/<module>/*.o
cd "$(dirname "$0")/.." && . tools/env.sh
M=$1; OPT=${2:--O1}
mkdir -p work/build/$M
for o in work/build/$M/*.o; do [ -f "work/recomp/$M/$(basename "$o" .o).c" ] || rm -f "$o" "$o.err"; done
T=$(date +%s)
ls work/recomp/$M/*.c | xargs -P 12 -I{} sh -c 'f="{}"; o="work/build/'$M'/$(basename "$f" .c).o"; [ "$o" -nt "$f" ] && exit 0; case "$(basename "$f")" in anyjump_*) O=-O0;; *) O='$OPT';; esac; clang $O -w -mcx16 -fno-strict-aliasing -Iruntime -Iwork/recomp/'$M' -c "$f" -o "$o" 2>"$o.err" || { echo "FAIL $f"; head -5 "$o.err"; }'
echo "$M: $(ls work/build/$M/*.o | wc -l) objects, $(( $(date +%s) - T ))s"
