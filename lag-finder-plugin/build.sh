#!/bin/bash
# Builds d2rl-lag-finder.dll with mingw-w64 (Arch: pacman -S mingw-w64-gcc).
# Needs the D2RLoader Plugin SDK headers: https://github.com/D2RLoader/PluginSDK
#   SDK=/path/to/PluginSDK/include ./build.sh
set -e
cd "$(dirname "$0")"
if [ -z "$SDK" ]; then
	for candidate in ../PluginSDK-master/include ../../PluginSDK-master/include; do
		[ -f "$candidate/D2RLPlugin/api.h" ] && SDK="$candidate" && break
	done
fi
[ -f "$SDK/D2RLPlugin/api.h" ] || { echo "Plugin SDK headers not found at $SDK (set SDK=...)"; exit 1; }
mkdir -p build

x86_64-w64-mingw32-windres -I "$SDK" lag-finder.rc -O coff -o build/resources.o
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -Wno-unknown-pragmas -Wno-missing-field-initializers -I "$SDK" \
  -shared -s -static -static-libgcc -static-libstdc++ \
  -o build/d2rl-lag-finder.dll plugin.cpp lag_core.cpp build/resources.o
ls -la build/d2rl-lag-finder.dll
x86_64-w64-mingw32-objdump -p build/d2rl-lag-finder.dll | grep -E 'D2RLoader|DLL Name'
