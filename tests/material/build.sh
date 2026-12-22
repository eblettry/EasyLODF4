#!/bin/sh
# Builds material_tool on Linux (needs g++ 13+).
set -e
here=$(cd "$(dirname "$0")" && pwd)
root="$here/../.."
g++ -std=c++23 -O2 -Wall -Wextra -I"$root/src/core" -o "${1:-$here/material_tool}" "$here/material_tool.cpp" "$root/src/core/material/Material.cpp"
