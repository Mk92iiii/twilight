#!/bin/sh
# build_game.sh - compile the runtime and link it with every recompiled module into work/build/ssbu.exe
cd "$(dirname "$0")/.." && . tools/env.sh
mkdir -p work/build/rt
# game build -> GAMEVER (runtime/gamever.h): 0 = 1.0.0, 13 = 13.0.5
case "$(py -3 -I -c "import json; print(json.load(open('work/exefs/modules.json'))['main']['build_id'][:16])")" in
  fd471eb458c915e7) GV=0 ;; 21450c647b8c5940) GV=13 ;; *) echo "unknown main build id"; exit 1 ;; esac
echo "game build: GAMEVER=$GV"
for f in runtime/kernel.c runtime/ipc.c runtime/services.c runtime/fs.c runtime/romfs.c runtime/nvn.c runtime/nvdrv.c runtime/fiber.c runtime/vi.c runtime/audio.c runtime/hid.c runtime/ro.c runtime/gpu.c runtime/vk.c runtime/pl.c runtime/host1x.c runtime/vp9.c runtime/services2.c runtime/net.c; do
  # GPU hot path (command processing, macro interpreter, Vulkan recording): -O2; no strict aliasing (guest memory is
  # read and written through pointer casts). Everything else stays at -O1.
  case "$f" in runtime/gpu.c|runtime/vk.c) OPT="-O2 -fno-strict-aliasing" ;; *) OPT="-O1" ;; esac
  clang $OPT -DGAMEVER=$GV -g -mcx16 -Wall -Wno-unused-function -Iruntime -Itools/vulkan/Vulkan-Headers-1.4.309/include -Itools/third_party/ffmpeg/include -c "$f" -o "work/build/rt/$(basename "$f" .c).o" || exit 1
done
[ -f work/recomp/extra_tables.c ] || printf '#include "rt_table.h"
const RtFunc *const rt_extra_tables[] = {0};
const unsigned *const rt_extra_counts[] = {0};
' > work/recomp/extra_tables.c
clang -O1 -c -Iruntime work/recomp/extra_tables.c -o work/build/rt/extra_tables.o || exit 1
# object list in a response file: with 13.0.5 (bigger main + ~100 NROs) it no longer fits on a command line
ls work/build/rt/*.o work/build/nro_*/*.o work/build/rtld/*.o work/build/main/*.o work/build/subsdk0/*.o work/build/sdk/*.o 2>/dev/null \
  | sed 's/.*/"&"/' > work/build/objs.rsp
clang -O1 -g -mcx16 -Iruntime @work/build/objs.rsp \
  -lbcrypt -lws2_32 -lgdi32 -luser32 -lwinmm -o work/build/ssbu.exe -Wl,--stack,268435456 || exit 1
cp -u tools/third_party/sdl2/SDL2.dll work/build/ 2>/dev/null
# symbol font without letters, made from the local Windows font (needs fontTools: py -3 -m pip install fonttools)
[ -f work/fonts/symbols.ttf ] || py -3 tools/make_symbol_font.py > /dev/null 2>&1 || echo "note: work/fonts/symbols.ttf not built (pip install fonttools)"
echo "built work/build/ssbu.exe"
