#!/bin/bash
# install.sh <game.nsp> <prod.keys> [DLC folder] - whole pipeline from the user's own game dump to work/build/ssbu.exe.
# Prints "@step <n> <title>", "@progress <0-100>" and "@done" / "@fail <reason>" lines for the launcher; every
# other line is log output. Steps already done are skipped, so it is also the "update" command.
cd "$(dirname "$0")/.."
source tools/env.sh
export PYTHONIOENCODING=utf-8
NSP="$1"; KEYS="$2"
fail() { echo "@fail $1"; exit 1; }
[ -f "$NSP" ] || fail "jeu introuvable : $NSP"
[ -f "$KEYS" ] || fail "fichier de clés introuvable : $KEYS"

echo "@step 1 Extraction du programme"
if [ ! -f work/exefs/main ]; then
  py -3 -I tools/nxextract.py "$NSP" "$KEYS" work/exefs || fail "extraction du programme"
fi
echo "@progress 100"

echo "@step 2 Extraction des modules"
if [ "$(ls work/nro_aot/*.nro 2>/dev/null | wc -l)" -lt 83 ]; then
  py -3 -I tools/arc_nro_scan.py "$NSP" "$KEYS" work/nro_aot | while read -r l; do
    case "$l" in "["*"%]"*) p=${l#[}; p=${p%%.*}; echo "@progress ${p// /}";; *) echo "$l";; esac
  done
fi
py -3 -I tools/nro_seed.py . || fail "attribution des slots"
py -3 -I tools/nro_import.py . || fail "import des modules"
echo "@progress 100"

echo "@step 3 Recompilation"
# after an update that changed the recompiler (tools/update.sh): translate every module again
if [ -f work/.recomp_stale ]; then
  echo "le recompilateur a changé : recompilation de tous les modules"
  rm -rf work/build/rtld work/build/subsdk0 work/build/sdk work/build/main work/build/nro_*
  rm -f work/.recomp_stale
fi
total=$(ls work/exefs/nro_*.bin | wc -l); n=0
for m in rtld subsdk0 sdk main; do
  if [ ! -d "work/build/$m" ]; then
    py -3 -I tools/nxfuncs.py work/exefs $m | grep -E "^functions:"
    py -3 -I tools/nxrecomp.py . $m | grep -E "^module|untranslated"
    sh tools/build_module.sh $m || fail "compilation de $m"
  fi
done
for b in work/exefs/nro_*.bin; do
  m=$(basename "$b" .bin); n=$((n + 1))
  if [ ! -d "work/build/$m" ] || [ "$b" -nt "work/build/$m" ]; then
    py -3 -I tools/nxfuncs.py work/exefs $m | grep -E "^functions:" | sed "s/^/$m /"
    py -3 -I tools/nxrecomp.py . $m | grep -E "^module|untranslated"
    sh tools/build_module.sh $m || fail "compilation de $m"
  fi
  echo "@progress $((n * 100 / total))"
done

echo "@step 4 Construction du jeu"
bash tools/build_game.sh 2>&1 | grep -E "error|built" || true
[ -f work/build/ssbu.exe ] || fail "édition de liens"
# 13.0.5 (v13/, same runtime and tools): its game is linked again too, or a runtime change would only reach 1.0.0
if [ -f v13/work/exefs/modules.json ] && [ -d v13/work/build/main ]; then
  echo "13.0.5 : construction du jeu"
  (cd v13 && sh tools/build_game.sh 2>&1 | grep -E "error|built") || true
fi
echo "@progress 100"
# DLC (optional, 3rd argument, default "99 DLCs"): decrypted add-on RomFS in work/aoc, a few hundred bytes each
DLC="${3:-99 DLCs}"
if [ -d "$DLC" ]; then
  echo "DLC : $DLC"
  py -3 -I tools/aoc_cfg.py "$DLC" "$KEYS" work/aoc || echo "DLC : préparation impossible (le jeu se lance sans)"
fi
echo "@done"
