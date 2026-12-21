#!/bin/sh
# Builds ba2_tool on Linux (needs g++ 13+ and zlib headers).
set -e
here=$(cd "$(dirname "$0")" && pwd)
root="$here/../.."
g++ -std=c++23 -O2 -Wall -Wextra -I"$root/src/core" -o "${1:-$here/ba2_tool}" \
	"$here/ba2_tool.cpp" "$here/PosixShims.cpp" "$root/src/core/vfs/Ba2.cpp" -lz
