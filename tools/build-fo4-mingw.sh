#!/bin/sh
# Cross-builds EasyLODF4.exe (Fallout 4 terrain LOD, no MO2) on Linux with MinGW-w64, as a
# static executable that needs only DLLs every Windows has. The Visual Studio build (build.cmd,
# target lodlite_fo4) is the main one; this is for building without Windows.
#
# Needs: x86_64-w64-mingw32-g++-posix 13+ (Ubuntu: apt install g++-mingw-w64-x86-64-posix), git.
# Usage: tools/build-fo4-mingw.sh [work dir]   ->  <work dir>/EasyLODF4.exe
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-"$root/build/mingw"}
mkdir -p "$work/obj" "$work/shim"
cd "$work"

# Dependencies, pinned.
[ -d zlib ] || git clone -q --depth 1 -b v1.3.1 https://github.com/madler/zlib
[ -d lz4 ] || git clone -q --depth 1 -b v1.10.0 https://github.com/lz4/lz4
if [ ! -d nifly ]; then
	git clone -q https://github.com/ousnius/nifly
	git -C nifly checkout -q 108d7d6168aae5dbbc4bd7169b70fbdc8fa5f515
fi
echo '#include <windows.h>' > shim/Windows.h  # the sources' spelling, on a case-sensitive file system

CC=x86_64-w64-mingw32-gcc-posix
CXX=x86_64-w64-mingw32-g++-posix
for f in zlib/adler32.c zlib/compress.c zlib/crc32.c zlib/deflate.c zlib/infback.c zlib/inffast.c zlib/inflate.c \
	zlib/inftrees.c zlib/trees.c zlib/uncompr.c zlib/zutil.c lz4/lib/lz4.c lz4/lib/lz4frame.c lz4/lib/lz4hc.c lz4/lib/xxhash.c; do
	$CC -O2 -c "$f" -o "obj/c_$(basename "$f" .c).o"
done
for f in nifly/src/*.cpp; do
	$CXX -std=c++20 -O2 -Inifly/include -Inifly/external -c "$f" -o "obj/nifly_$(basename "$f" .cpp).o"
done

# lodlite: the core, the NIF writer, the terrain tile builder and the program. -fpermissive: this
# nifly declares textureClampMode as an enum, which the shared writer assigns an int.
flags="-std=c++23 -O2 -fpermissive -w -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DUNICODE -D_UNICODE -Ishim \
	-I$root/src/core -I$root/src/lod -I$root/src/nif -I$root/src/fo4 -Inifly/include -Inifly/external \
	-I$root/third_party/meshoptimizer -Izlib -Ilz4/lib"
for f in "$root"/src/core/*/*.cpp "$root"/src/fo4/main.cpp "$root"/src/fo4/ObjectLod.cpp "$root"/src/fo4/SaveGame.cpp "$root"/src/fo4/GrassAtlas.cpp "$root"/src/fo4/Gui.cpp "$root"/src/fo4/TexAtlas.cpp "$root"/src/fo4/BuildCache.cpp "$root"/src/fo4/Settings.cpp "$root"/src/lod/AutoLod.cpp "$root"/src/lod/TerrainTile.cpp "$root"/src/lod/MeshSimplify.cpp \
	"$root"/src/lod/LodSettings.cpp "$root"/src/nif/NifTerrain.cpp "$root"/src/nif/NifRead.cpp "$root"/third_party/meshoptimizer/*.cpp; do
	o="obj/l_$(echo "${f#"$root"/}" | tr '/' '_' | sed 's/\.cpp$/.o/')"
	$CXX $flags -c "$f" -o "$o"
done

# the manifest: common controls 6 (the window's look) and DPI awareness
${CXX%g++*}windres --include-dir "$root/src/fo4" "$root/src/fo4/EasyLODF4.rc" -O coff -o obj/res.o
$CXX -static -O2 -s -mwindows -o EasyLODF4.exe obj/*.o -lcomctl32 -lshell32 -lole32 -ladvapi32 -luuid -lgdi32
mkdir -p "F4SE plugin"
$CXX -std=c++20 -O2 -s -static -shared -DUNICODE -D_UNICODE -o "F4SE plugin/EasyLODF4.dll" "$root/src/f4se/Plugin.cpp" -lshell32 -lole32 -luuid
echo "built $work/EasyLODF4.exe"
