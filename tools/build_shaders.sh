#!/bin/bash
# build_shaders.sh : translate every captured Maxwell shader (work/shaders) to GLSL and compile to SPIR-V
# (work/shader_out/<hash>.{vert,frag}.spv + <hash>.json). Prints translation/compile failures.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
G="$ROOT/tools/vulkan/glslang/bin/glslang.exe"
OUT="$ROOT/work/shader_out"; mkdir -p "$OUT"
(cd "$ROOT/work/shaders" && ls *.bin | xargs -n 100 py -3 -I "$ROOT/tools/maxwell2glsl.py" -o "$OUT") | grep -iE "unsupported|error|Traceback" 
ok=0; bad=0
for f in "$OUT"/*.vert "$OUT"/*.frag; do
  [ -f "$f" ] || continue
  if [ "$f.spv" -nt "$f" ]; then ok=$((ok+1)); continue; fi
  if "$G" -V --target-env vulkan1.1 -o "$f.spv" "$f" > "$f.log" 2>&1; then ok=$((ok+1)); rm -f "$f.log"
  else bad=$((bad+1)); echo "FAIL $(basename "$f"):"; grep -i "error" "$f.log" | head -3; fi
done
echo "shaders: $ok compiled, $bad failed"
