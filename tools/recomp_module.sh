#!/bin/bash
# recomp_module.sh <module> [jobs] - analyse + translate + compile one module, skipping every step whose inputs
# did not change since the last run (stamps in work/stamps/<module>.*).
#   analysis   (nxfuncs)  inputs: module image, nxfuncs.py
#   tables     (find_eh, find_setjmp) inputs: module image, the two tools
#   translation(nxrecomp) inputs: analysis output, setjmp list, landing pads, nxrecomp.py, arm2c.py, simd2c.py, layout.py
# The C compile step is incremental by itself (only chunks whose text changed are rebuilt).
cd "$(dirname "$0")/.."
M=$1; J=${2:-4}
export PYTHONIOENCODING=utf-8
mkdir -p work/stamps
stamp() { cat "$@" 2>/dev/null | sha1sum | cut -c1-40; }
S=work/stamps/$M

a=$(stamp work/exefs/$M.bin tools/nxfuncs.py)
if [ "$(cat $S.funcs 2>/dev/null)" != "$a" ] || [ ! -f work/exefs/$M.cfg/functions.tsv ]; then
  py -3 -I tools/nxfuncs.py work/exefs $M > /dev/null 2>&1 || { echo "$M: analysis FAILED"; exit 1; }
  [ -f work/exefs/$M.bin ] && py -3 -I tools/find_setjmp.py work/exefs $M > /dev/null 2>&1
  echo "$a" > $S.funcs
fi

e=$(stamp work/exefs/$M.bin tools/find_eh.py tools/find_setjmp.py)
if [ "$(cat $S.eh 2>/dev/null)" != "$e" ] || [ ! -f work/exefs/$M.eh ]; then
  py -3 -I tools/find_eh.py work/exefs $M > /dev/null 2>&1
  py -3 -I tools/find_setjmp.py work/exefs $M > /dev/null 2>&1
  echo "$e" > $S.eh
fi

t=$(stamp work/exefs/$M.cfg/functions.tsv work/exefs/$M.cfg/jumptables.tsv work/exefs/$M.cfg/br_unresolved.txt \
          work/exefs/$M.setjmp work/exefs/$M.eh work/exefs/$M.fde tools/nxrecomp.py tools/arm2c.py tools/simd2c.py tools/layout.py tools/patches/$M.txt work/patches/$M.txt)
if [ "$(cat $S.recomp 2>/dev/null)" != "$t" ] || [ ! -d work/recomp/$M ]; then
  py -3 -I tools/nxrecomp.py . $M $J > /dev/null 2>&1 || { echo "$M: translation FAILED"; exit 1; }
  echo "$t" > $S.recomp
  u=$(grep "untranslated" work/recomp/$M/report.txt | grep -v "{}")
  echo "$M: translated${u:+ ($u)}"
fi

sh tools/build_module.sh $M 2>&1 | grep -E "FAIL|error" | head -3
