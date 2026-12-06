#!/bin/bash
# update.sh [launcher pid] - update to the latest version of the project from GitHub, then reopen the launcher.
# Started by the launcher's "Mettre à jour" button (the launcher closes itself right after). Steps: wait for the
# launcher to exit, git pull, mark the recompiled modules stale when the recompiler changed, rebuild Launcher.exe,
# reopen it with --after-update (it then runs tools/install.sh, which only redoes what changed).
# Everything is logged to work/update.log. Only the source code comes from GitHub: the game, the keys and every
# recompiled file stay on this PC.
cd "$(dirname "$0")/.."
mkdir -p work
exec > work/update.log 2>&1
echo "mise à jour du $(date '+%Y-%m-%d %H:%M')"
if [ -n "$1" ]; then
  for i in $(seq 60); do tasklist //FI "PID eq $1" 2>/dev/null | grep -q "$1" || break; sleep 1; done
fi
old=$(git rev-parse HEAD)
status=ok
if ! git pull --ff-only; then
  echo "échec de git pull (des fichiers du projet ont été modifiés à la main ?)"
  status=failed
fi
new=$(git rev-parse HEAD)
if [ "$old" != "$new" ]; then
  git log --format="  - %s" "$old..$new"
  # the recompiler or the headers the recompiled modules include changed: the modules are translated again
  if git diff --name-only "$old" "$new" | grep -qE '^tools/(nxfuncs|nxrecomp|nxanalyze|arm2c|simd2c|layout|anchors|find_eh|find_setjmp)\.py$|^tools/build_module\.sh$|^tools/patches/|^runtime/.*\.h$'; then
    echo "le recompilateur a changé : les modules seront recompilés"
    touch work/.recomp_stale
  fi
  py -3 -m pip install -q -r requirements.txt || echo "note : pip install a échoué"
fi
bash tools/launcher/build.sh || { echo "échec de la compilation du launcher"; status=failed; }
if [ "$status" = ok ]; then start "" "$(cygpath -w "$PWD/Launcher.exe")" --after-update
else start "" "$(cygpath -w "$PWD/Launcher.exe")" --update-failed
fi
