# source tools/env.sh  — puts the recomp toolchain on PATH
W="$(cygpath -u "$LOCALAPPDATA")/Microsoft/WinGet/Packages"
# the llvm-mingw folder name carries its release date: take whichever version winget installed
LM=$(ls -d "$W"/MartinStorsjo.LLVM-MinGW.UCRT_*/llvm-mingw-*-ucrt-x86_64 2>/dev/null | sort | tail -1)
export PATH="$LM/bin:$W/Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe:/c/Program Files/CMake/bin:$PATH"
export CC=x86_64-w64-mingw32-clang CXX=x86_64-w64-mingw32-clang++
