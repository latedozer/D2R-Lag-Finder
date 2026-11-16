# Lag Finder (D2RLoader plugin)

Says where a lag spike came from: which plugin, which part of the game, D2RLoader, graphics,
disk, or another thread. It changes nothing in the game: no hooks, no patches.

The guide for using it is `../Lag-Finder-Guide.md`. This file is about the source.

## Files

| File | What it is |
|---|---|
| `plugin.cpp` | The DLL: heartbeats, the watcher thread, reports, console command, settings. |
| `lag_core.cpp/.h` | No Windows calls: module table, unwind tables (`.pdata`), stack walking on a copied stack, report text. Builds natively for the tests. |
| `lag-finder.toml` | Default settings, embedded in the DLL. |
| `build.sh` | Builds `build/d2rl-lag-finder.dll` with mingw-w64. |
| `install.sh` | Copies the DLL into the mod's plugin folder; refuses while the game runs. `install.sh remove` takes it out. |
| `explain.py` | Adds up a `spikes.log`: stalls by cause and place, how regularly they come, functions weighted by stall time. |
| `test/` | `run_tests.sh`, the native core test, and a stand-in loader with a slow "other plugin". |

## How it works

1. **Heartbeats.** `OnFrame` (the loader's per-frame overlay callback) stores the time of each
   frame. A job queued with `ThreadService::runOnGameThread` reports how long it waited for the
   next game update. Each is a clock read and one slot in a lock-free ring.
2. **Watcher thread.** Wakes every 2 ms (1 ms during a stall). When the frame is overdue
   (3x the typical frame, at least 10 ms, at most half of `spike_ms`) it starts looking at the
   frame thread every `sample_ms`: `SuspendThread`, `GetThreadContext`, copy up to 256 KB of
   its stack, `ResumeThread`. Nothing else happens while the thread is paused (no allocation,
   no log, no lock). The call chain is then worked out from the copy with the modules' own
   unwind tables (`lag::Unwind`), including functions caught in their prolog or epilog.
3. **The frame arrives.** If the gap reached `spike_ms`, the samples become an entry in
   `spikes.log`; otherwise they are dropped.
4. **Other threads.** 30 ms into a watch, per-thread processor time picks up to three other
   busy threads, which are then sampled too (every third look). Threads started since the
   last listing are only looked for when the stalled thread itself is idle.
5. **Writer thread.** Log lines and every file (spikes.log, timeline, summary, profiles,
   hooks.txt) are queued for a thread of its own. The loader's logger stores each line on the
   disk before it returns; under a busy disk that took up to a second, and the watcher must not
   wait for it. On unload the watcher stops first, then the writer drains the queue.
6. **Waiting looks.** Under Wine a thread is only paused once it is back from a system call, so
   a look at a thread inside a slow one waits. When reading the registers took over 1 ms and
   the thread was in a system library, that wait is recorded on the sample (`stuckMs`) and left
   out of the looking cost.
7. **Hook map.** 25 s after the first frame (and on `lag hooks`) the game's `.text` is read for
   `jmp` instructions that leave the image, and function starts for indirect jumps. Each is
   followed through its relay to a module. The frame thread then asks
   `DiagnosticsService::queryHookStatus` about each place (six per frame) for the owner.

### Blame

Every sample carries the time it stands for (`weight`: the time since the look before it), and
all shares are shares of that time. A look that waited 400 ms for the disk counts for 400 ms,
not as one sample among forty quick ones. Profiles and the other threads' samples carry no time
and count one each, as before.

- *waiting for the disk*: the innermost frame is a flush (`FlushBuffersFile`), or any file call
  while the chain passes through one of the loader's log functions (`logInfo`/`logWarn`/
  `logError` from the plugin API, followed through any jump at their start). When that is 40% or
  more of the time it is the main cause: "<plugin> writing a log line" or "<plugin> writing a
  file", the plugin being the first one outwards from the call.

For each sample, from the innermost frame outwards:
- *code running* = the first module that is not a system library;
- *inside a plugin's call* = the first plugin module anywhere on the chain: the plugin's own
  code plus everything it called. A plugin with 40% or more of the samples is the main cause;
  otherwise it is the top "code running" module.
- When the stalled thread used the processor for under 30% of the watched time, the main cause
  reads "mostly waiting, in ..." and the busy threads are listed below it.

Modules are sorted into kinds by path and name in `KindOf` (plugins: any DLL under a
`plugins` or `d2rloader` folder; both the game-wide and the mod's plugin folders count).

## Build and test

    ./build.sh                 # needs mingw-w64 and the Plugin SDK headers (../../PluginSDK-master/include)
    test/run_tests.sh          # needs wine; uses ../../bin/D2RLoader_6ab3782c_dump.exe when present

The tests: the core against the real image dump (every function's unwind data is walked from
four places inside it), then the real DLL in a stand-in loader that makes stalls of known cause
(busy plugin, waiting game, busy game, file reads, a second thread doing the work, a late game
update, 60 stalls in a row, unload during a stall, a 5 s profile, a hooked function) and checks
what was written. Also `trace_stalls = false` and `enabled = false`.

## Limits

- Time inside native Linux code (graphics driver, Vulkan) shows as the Windows-side function
  that called it, or as `(no module) 0x7f...`.
- Processor time per thread comes in 10 ms steps under Wine.
- `unit_counts` uses the client unit table address of image `6ab3782c`; on another image the
  counts are left out.
- A hook written with an indirect jump into the middle of a function is not in `hooks.txt`.
