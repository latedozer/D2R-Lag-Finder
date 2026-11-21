#!/bin/bash
# Runs every check that does not need the game. Nothing outside build/ is written.
#
#   test/run_tests.sh [game image dump]
#
# 1. lag_core against the image dump (native).
# 2. The real DLL in a stand-in loader under Wine: stalls with a known cause must be
#    blamed on that cause. Needs wine, mingw-w64 and a built DLL (./build.sh).
set -u
cd "$(dirname "$0")/.."
ROOT="$(cd ../.. && pwd)"
DUMP="${1:-$ROOT/bin/D2RLoader_6ab3782c_dump.exe}"
N=build/native
FAILED=0
note() { printf '\n== %s ==\n' "$1"; }
bad() { echo "FAILED: $1"; FAILED=$((FAILED + 1)); }

mkdir -p "$N"
note "module table, unwind tables, report text (native)"
if [ -f "$DUMP" ]; then
	g++ -std=c++20 -O2 -Wall -Wextra -o "$N/core_test" test/core_test.cpp lag_core.cpp || { echo "the core does not build"; exit 1; }
	"$N/core_test" "$DUMP" || bad "core test"
else
	echo "  skipped: no image dump at $DUMP"
fi

note "repair trace logging stub (wine)"
if command -v wine >/dev/null && command -v x86_64-w64-mingw32-g++ >/dev/null; then
	mkdir -p build
	x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -o build/stub_test.exe test/stub_test.cpp || bad "stub test build"
	WINEDEBUG=-all wine build/stub_test.exe || bad "stub test"
else
	echo "  skipped: needs wine and mingw"
fi

note "the DLL in a stand-in loader (wine)"
if command -v wine >/dev/null && command -v x86_64-w64-mingw32-g++ >/dev/null && [ -f build/d2rl-lag-finder.dll ]; then
	SDK=""
	for candidate in ../PluginSDK-master/include ../../PluginSDK-master/include; do [ -f "$candidate/D2RLPlugin/api.h" ] && SDK="$candidate" && break; done
	MINGW=(x86_64-w64-mingw32-g++ -std=c++20 -O1 -fno-optimize-sibling-calls -fno-inline -Wall -Wextra -Wno-missing-field-initializers -static -static-libgcc -static-libstdc++)
	"${MINGW[@]}" -I "$SDK" -o build/fake_host.exe test/fake_host.cpp || bad "stand-in loader build"
	"${MINGW[@]}" -shared -o build/D2RCore.dll test/fake_core.cpp || bad "stand-in D2RCore build"
	export WINEDEBUG=-all
	run() { # run <name> <mode> <config>
		local work="build/fake-$1"
		rm -rf "$work"
		mkdir -p "$work/d2rloader/plugins" "$work/d2rloader/logs"
		"${MINGW[@]}" -shared -o "$work/d2rloader/plugins/slow_plugin.dll" test/slow_plugin.cpp || bad "slow plugin build"
		cp build/d2rl-lag-finder.dll "$work/d2rloader/plugins/"
		"${MINGW[@]}" -shared -o "$work/d2rloader/plugins/d2rl-background-log-flush.dll" test/fake_background_log_flush.cpp || bad "stand-in Background Log Flush build"
		timeout 240 wine build/fake_host.exe "$(winepath -w "$PWD/$work/d2rloader/plugins/d2rl-lag-finder.dll")" "$(winepath -w "$PWD/$work/d2rloader/plugins/slow_plugin.dll")" \
			"$(winepath -w "$PWD/$work")" "$(winepath -w "$PWD/$3")" "$2" > "$N/host-$1.log" 2>&1
		echo "  [$1] exit code $?"
		[ "${4:-}" = "quiet" ] && return
		grep -E "^  (ok  |FAIL)|^FAIL|stand-in loader|many:" "$N/host-$1.log" | sed "s/^/  [$1]/"
		grep -q "stand-in loader: ok" "$N/host-$1.log" || bad "stand-in loader, $1"
	}
	sed -e 's/^ignore_background = .*/ignore_background = false/' lag-finder.toml > build/test-full.toml
	run full full build/test-full.toml
	grep -o "looking held it up for [0-9.]* ms" "$N/host-full.log" | sort -t' ' -k6 -n | tail -1 | sed 's/^/  largest cost of looking in one stall: /'
	sed -e 's/^ignore_background = .*/ignore_background = false/' -e 's/^trace_stalls = .*/trace_stalls = false/' lag-finder.toml > build/test-timing.toml
	run timing timing build/test-timing.toml
	sed -e 's/^enabled = .*/enabled = false/' lag-finder.toml > build/test-off.toml
	run off timing build/test-off.toml quiet >/dev/null
	grep -q "turned off in lag-finder.toml" "$N/host-off.log" && [ ! -e build/fake-off/d2rloader/lag-finder ] && echo "  [off] disabled: nothing registered, nothing written" || bad "disabled state"
else
	echo "  skipped: needs wine, mingw-w64 and a built DLL"
fi

echo
[ "$FAILED" -eq 0 ] && echo "ALL CHECKS PASSED" || echo "$FAILED CHECK(S) FAILED"
exit "$FAILED"
