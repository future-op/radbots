#!/bin/bash
# Build the RadBots gamex86.dll (32-bit Windows DLL) with MinGW-w64 i686.
# Run from the patched SiN 1.10 game source directory, or pass it as the first argument:
#   ./build.sh /path/to/SiN_110_Source
set -e
SRC="${1:-.}"
cd "$SRC"
CXX=i686-w64-mingw32-g++
CC=i686-w64-mingw32-gcc
FLAGS="-O2 -DSIN -DC_ONLY -DWIN32 -DNDEBUG -D_WINDOWS -fpermissive -fno-strict-aliasing -w"
fail=0
for f in *.cpp; do
  $CXX $FLAGS -c "$f" -o "${f%.cpp}.o" 2> "${f%.cpp}.err" || { fail=1; echo "FAIL $f"; cat "${f%.cpp}.err"; }
done
for f in *.c; do
  $CC -O2 -DSIN -DC_ONLY -DWIN32 -DNDEBUG -w -c "$f" -o "${f%.c}.o" 2> "${f%.c}.err" || { fail=1; echo "FAIL $f"; cat "${f%.c}.err"; }
done
[ $fail = 0 ] || exit 1
$CXX -shared -o gamex86.dll *.o game.def -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup -lwinmm -Wl,--out-implib,libgamex86.a
echo "Built $(pwd)/gamex86.dll"
