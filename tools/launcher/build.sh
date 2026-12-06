#!/bin/bash
# build.sh - build the launcher (Dear ImGui + D3D11) into <project>/Launcher.exe
cd "$(dirname "$0")" && source ../env.sh
IM=third_party/imgui-1.91.9b
mkdir -p obj
for f in $IM/imgui.cpp $IM/imgui_draw.cpp $IM/imgui_tables.cpp $IM/imgui_widgets.cpp \
         $IM/backends/imgui_impl_win32.cpp $IM/backends/imgui_impl_dx11.cpp; do
  o=obj/$(basename "$f" .cpp).o
  [ "$o" -nt "$f" ] || clang++ -std=c++17 -O2 -I$IM -c "$f" -o "$o" || exit 1
done
clang++ -std=c++17 -O2 -Wall -Wno-unused-function -I$IM -I$IM/backends -c launcher.cpp -o obj/launcher.o || exit 1
clang++ -static -mwindows -municode obj/*.o -o ../../Launcher.exe \
  -ld3d11 -ldxgi -ld3dcompiler -ldwmapi -lwinhttp -lws2_32 -lole32 -lshell32 -luuid -limm32 -lgdi32 -luser32 || exit 1
echo "built Launcher.exe"
