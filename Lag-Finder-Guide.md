# Lag Finder

A D2RLoader plugin that tells you what a lag spike was spent on.

It watches every frame. When one takes too long it looks at what the game was running at
that moment and writes it down: a named plugin, the game's own code, D2RLoader, graphics,
reading files, or another thread holding things up.

It changes nothing in the game. No hooks, no patches, no item or save data touched.

**State (2026-11-15): version 0.2.1 is built and passes every offline check; not installed yet
(the game was running). 0.2.0 is what is installed. 0.1.0 and 0.1.1 each ran one real session
(see "First session" and "Second session" at the end) without disturbing the game.**

## What is in this folder

    Lag Finder Mod/
      Lag-Finder-Guide.md        this file
      lag-finder-plugin/         source, build script, tests
        build/d2rl-lag-finder.dll   the built plugin
        install.sh                  puts it into the game (only while the game is closed)
        explain.py                  adds up a spikes.log
        README.md                   how the code works

## Install

Already done on 2026-11-14. To install a rebuilt version, close the game, then:

    "Lag Finder Mod/lag-finder-plugin/install.sh"

That copies `d2rl-lag-finder.dll` to
`Diablo II Resurrected/mods/D2RMM/d2rloader/plugins/`. To take it out again:
`install.sh remove` (or delete that one file).

## Use

Play as usual. Nothing shows on screen.

When it has lagged, tell me roughly when and where. I read the files; you do not need to
open or paste anything.

In the game's console:

| Type | What it does |
|---|---|
| `lag` | Totals so far: typical frame, worst frame, number of stalls, main causes. |
| `lag mark some words` | Puts a note at this moment in the log ("felt it here"). |
| `lag profile 30` | For constant low fps rather than spikes: samples steadily for 30 s while you keep playing, then writes where the time went. |
| `lag hooks` | Writes the hook list again. |

## What it writes

All in `Diablo II Resurrected/mods/D2RMM/d2rloader/lag-finder/`:

| File | Content |
|---|---|
| `spikes.log` | One entry per stall. Kept across sessions (moved to `spikes.old.log` at 4 MB). |
| `summary.txt` | Totals for the current session. Its second line says who flushes plugin log lines to the disk: "on the thread that logs" (each line waits for the disk, as in the second session) or "in the background, by Background Log Flush" (that plugin is doing its job). |
| `timeline.csv` | One line a second: frames, average and worst frame time, level. Shows patterns such as a hitch every 60 s. The previous session's is kept as `timeline.previous.csv`. |
| `hooks.txt` | Every place where a plugin or the loader has hooked the game's code, and where it leads. Written about 25 s after the game starts drawing. |
| `profile-<time>.txt` | Result of `lag profile`. |

One line per stall also goes to the usual `logs/lag-finder.log`.

## Reading an entry

This one is from the test, where a stand-in plugin (`slow_plugin.dll`) was made to waste
150 ms on purpose:

    [2026-11-14 11:04:16.248] FRAME STALL 158 ms   (typical frame 8.1 ms)   #1
      main cause: slow_plugin.dll (plugin), 93% of the samples
      where: act 1, level 3, entered 4.7 s before; in this game for 4.7 s
      watched the last 132 ms of it: 59 samples of thread 0164 (the frame thread); the thread
          used the processor for 120 ms of that (looking held it up for 9.6 ms)
      doing: running 93%, waiting 7%
      code running (innermost module that is not a system library):
          93%  slow_plugin.dll  [plugin]
           7%  D2R
      inside a plugin's call: slow_plugin.dll 93%
      hottest functions:
          93%  slow_plugin.dll!SlowInner
           7%  D2R+0x24d8
      most common call chain (55 of 59 samples):
         slow_plugin.dll!SlowInner
           called from slow_plugin.dll!SlowBurn
           called from D2R+0x164b
           ...

- **main cause** is the line to read. The rest is the evidence.
- **where** gives act and level, and in the real game also monsters, missiles and items on
  the ground, and how many monsters died just before.
- **inside a plugin's call** counts the plugin's own code *and* any game code it called.
  That is the fairest measure of "this plugin did it".
- `D2R+0x...` is a function of the game, by address. Finding out what that function does is
  my part (disassembly and the address notes).
- "mostly waiting" means the frame thread was idle and something else held it up. The entry
  then lists the other busy threads and what they were running.
- "writing a log line: the loader stores every log line on the disk before it goes on" means
  a plugin wrote to its log and the game sat waiting for the disk. The plugin named is the one
  that wrote the line. "writing a file" is the same wait for a file that is not a log.
- Percentages are shares of the time, not of the looks: a look that had to wait 500 ms counts
  for those 500 ms. "N looks had to wait ... for the thread to come back from a system call"
  says how much of the stall was spent like that.
- A stall in the first 3 s after joining a game or changing act is counted as loading.
- Game updates (monsters, missiles, drops; 25 a second) are timed apart. A late one is a
  `GAME UPDATE STALL`: the picture keeps moving but monsters freeze or rubber-band.

## Settings

`Diablo II Resurrected/mods/D2RMM/d2rloader/config/lag-finder.toml` (made on first start).

| Setting | Default | Meaning |
|---|---|---|
| `enabled` | true | false = the plugin does nothing. |
| `spike_ms` | 50 | A frame this long or longer is a stall. 50 = one frame slower than 20 fps. Lower it to catch smaller hitches. |
| `tick_spike_ms` | 120 | A game update this late or later is a stall. |
| `trace_stalls` | true | false = only time the frames; stalls are listed without a cause. |
| `sample_ms` | 2 | Time between looks at the stalled thread. |
| `timeline` | true | Write `timeline.csv`. |
| `hook_map` | true | Write `hooks.txt`. |
| `ignore_background` | true | Skip slow frames while the game is not the window in front. |
| `unit_counts` | true | Add monster, missile and item counts to each entry. |

## What it costs

While nothing is wrong: two clock reads per frame and a thread that sleeps.

During a stall it pauses the stalled thread for a fraction of a millisecond about every 2 ms.
In the tests that added about 7% to the stall being measured. In the real game one look
costs about 0.3 ms, which added 2% (a long stall) to 14% (a 65 ms one). Each entry states its
own figure ("looking held it up for ..."). Tracing only starts once a frame is already
overdue, so it lengthens a stall that is happening; it does not cause one. `sample_ms = 4`
halves the cost and the detail.

A thread can not be paused while it is inside a system call (under Wine it is paused when it
comes back), so a look at a thread that is waiting for the disk waits too. Since 0.2.0 that
wait is counted as the system call's time, not the looking's.

Lag Finder writes its own files and log lines from a thread of its own, so a slow disk can not
keep it from watching.

## If the game misbehaves with it

Tracing pauses a game thread briefly. That worked in every test under Wine, but the real game
is the real test. If the game hangs or crashes with the plugin in:

1. set `trace_stalls = false` (timing only, nothing is ever paused), or
2. `install.sh remove`.

Then tell me what happened; `logs/lag-finder.log` shows how far it got.

## What it can not tell

- Time inside the graphics driver or other native Linux code shows only as the Windows-side
  call that led there (for example a `d3d12.dll` or `winevulkan.dll` function). If that turns
  out to be the answer, MangoHud's GPU numbers are the next step
  (`start.fish.bak-with-mangohud` is still in the game folder).
- Slowness that is not a spike in frame time or game updates (network lag in a TCP/IP game,
  for instance) is outside what it measures.

## What was checked, and what was not

Checked, without the game (`lag-finder-plugin/test/run_tests.sh`, all passing):
- against the real game image: all 150,572 functions can be walked back to their caller;
- the built DLL in a stand-in loader under Wine, with stalls of known cause. Each was blamed
  correctly: a busy plugin, the game waiting, the game busy, file reads, a second thread doing
  the work, a late game update, 60 stalls in a row, unloading during a stall, a 5 s profile,
  and a hooked function in the hook list with its owner;
- `trace_stalls = false` and `enabled = false`.

In the real game: one session with 0.1.0, below.

## First session (2026-11-14, 11:08 to 11:15, version 0.1.0)

- 7 stalls, every one while starting up, in menus, joining the game or leaving it. The worst
  was 1160 ms on joining. In all of them the main thread was in the game's own archive reader,
  mostly unpacking files (zlib, `D2R+0x1249a90`). Plugins were 0 to 3% of those, except the
  65 ms frame at the moment of joining, where four plugins doing their start-of-game work
  made up about 30%.
- While playing (about 5.5 minutes, levels 1 to 7, 17, 26, 27): no frame reached 50 ms. About
  200 frames a second most of the time. In the densest fights (60 to 100 monsters dying a
  second) it fell to about 95 to 140, with single frames of 25 to 43 ms.
- Game updates were never more than 48 ms late.
- Fixed in 0.1.1: `summary.txt` stopped being rewritten after the first minute; the log named
  the game update thread as `0000` because it was written before a game was joined; the
  summary now gives the figures for play apart from menus and loading.

## Found along the way

The game loads plugins from two folders, 18 in all at the time of writing:
- `Diablo II Resurrected/d2rloader/plugins/` (7: chain-hook, pyre-perf, three ND-* movement
  plugins, holy-freeze-boss-damage, left-click-auras);
- `Diablo II Resurrected/mods/D2RMM/d2rloader/plugins/` (11, including Horrors in the Night
  and Exalted Items).

Lag Finder treats DLLs from both as plugins.

## Second session (2026-11-14, 23:01 to 23:16, version 0.1.1)

- Smooth play: 99.9% of frames under 16.5 ms. 15 stalls; 9 while loading.
- A burst of half-second to one-second freezes 10 to 20 s after joining (23:04:36 to 23:04:48).
  Each ended within a millisecond of a plugin writing a line to its log (Ascendancies, Exalted
  Items, Horrors in the Night, Perfect Frame, and Lag Finder itself), and the frame thread was
  inside the loader's logger, waiting for the disk to store the line (`ZwFlushBuffersFile`).
  The game drive (WD Blue SA510) took 0.25 to 1 s per flush then.
- What 0.1.1 got wrong there, fixed in 0.2.0:
  - it blamed "waiting, in <plugin>" instead of the log line being stored on the disk;
  - it counted the wait for the disk as its own cost ("looking held it up for 493 ms");
  - it wrote its own log line from the watcher, so it was waiting for the disk itself and
    missed the next stall ("not traced", 282 ms).
  The stand-in loader now has both situations as tests, and 0.1.1 fails them.

## 0.2.1 (2026-11-15)

- The summary (and `lag` in the console) says who flushes plugin log lines to the disk, read
  from where D2RCore's import of `FlushFileBuffers` points: kernel32 = every line waits for the
  disk on the thread that logs; `d2rl-background-log-flush.dll` = the Background Log Flush
  plugin (`Claude Help/Background Log Flush Mod/`) does it on a background thread; any other
  module is named. Lag Finder only reads it.
- Lag Finder's own log lines need no change for that plugin: they go through the loader's log
  call like every plugin's, so they are flushed in the background too.

## 0.3.0 (2026-11-21): `lag repair`

For "Repair All does nothing until I take an item off and put it back on".

The game's server takes a Repair All only when the price your game sends is exactly the price
the server works out itself; a different number (even 1 gold) and the request is dropped with no
message. Each side adds the price up from its own copy of your equipped items, so the two copies
of one item have drifted apart. Taking the item off and on makes the server send it again.

When it happens, at the vendor or anywhere, type `lag repair` in the console (before touching
your gear). Lag Finder reads both copies of every equipped item - durability, quantity, charges,
flags and every stat - and says which items differ. The full list goes to
`d2rloader\lag-finder\repair-check.txt`. It changes nothing; it only reads.

Lag Finder now asks the loader for "native hooks", only because the call that reads an item's
server copy needs it. It still hooks and patches nothing.

## 0.4.0 (2026-11-21): repair trace

`lag repair` showed why Repair All fails: one equipped item's durability is 1 lower on the
game's server than in your game, so the two repair prices differ. Which item it is changes; it
is a durability update the server sent that never arrived (D2RLoader's core does the sending).

The repair trace watches for that moment. About 12 times a second it compares durability,
quantity and charges of your equipped items on both sides. When they disagree for more than 2 s
it writes to `d2rloader\lag-finder\repair-trace.log`: the item, where you were, and the last
changes on each side with the time and what your character was doing (attacking, getting hit,
casting). Then it writes a line again when they agree (for example after you re-equip).
Turn it off with `repair_trace = false` in lag-finder.toml. It reads only.

## 0.4.1 and 0.5.0 (2026-11-21): the wide net

The first trace (11:44) showed the server lowering the scepter twice after a repair while the
client heard neither. To see where those changes go:

- 0.4.1 watches the game's weapon wear routine (0x441b10): each durability point it takes, and
  whether the character had a client to send it to.
- 0.5.0 watches D2RLoader's own stat functions, which replaced the game's: set and add a stat
  (unit and list), the item-stat sends, the client's item-stat packet receive, and the server
  and client "stat changed" callbacks. Each is a pointer in the game image that now leads
  through a small stub of Lag Finder's to the same D2RLoader function, with every register
  unchanged. Every durability (stat 72) or quantity (stat 70) change of an equipped item, on
  either side, is written to `d2rloader\lag-finder\repair-events.log` with the time, the side
  (server = game thread, client = frame thread), the value before, and the code address that
  called. Every item stat packet the client receives is written too (raw bytes).
- A mismatch entry in repair-trace.log now ends with the wear routine's calls and the last 40
  stat calls for that item.

`repair_trace = false` turns all of it off, the watching included.

## 0.6.0 (2026-11-28): trimmed for D2RLoader 1.4.0

D2RLoader 1.4.0 previews stop the game when a plugin changes D2RCore.dll. Lag Finder never
changed it, but two parts are no longer needed and were taken out:

- The summary's second line ("plugin log lines are flushed to disk ..."). It read where D2RCore's
  `FlushFileBuffers` import points, to show whether Background Log Flush was doing its job.
  Background Log Flush 1.2.0 leaves D2RCore alone, so there is nothing left to report.
- The repair trace (0.4.0-0.5.3: `repair_trace`, `repair-trace.log`, `repair-events.log`, the
  watch on the wear routine and the wide net over D2RLoader's stat functions). It found the
  cause on 2026-11-21. A `repair_trace` line left in lag-finder.toml is ignored.

Kept: `lag repair` (compare both copies of your equipped items) and `repair_layer_fix`. On the
1.4.0 preview.9 the wear half of the fix says "NOT applied": the loader changes that code itself
there, possibly fixing the bug. Wear a weapon down and try Repair All or `lag repair` to see.
The charges half still applies.

## 0.7.0 (2026-11-29): sturdier stall reports

Made after a Cow Level session where the frame thread waited in the game's render-graph loop
and no worker thread showed up in any report.

- **Busy threads are looked at from the start of a stall.** Lag Finder now notes every
  thread's processor time every 100 ms. When a stall begins, up to two threads that were busy
  for most of the last 100-300 ms are sampled at once (before, a thread was only picked 30 ms
  into the watch, so most 50-80 ms stalls showed none). The 30 ms pick still adds up to 3 more
  (4 at most). The report says `looked at from the start: N threads busy just before the stall
  began`.
- **When the frame thread is only waiting**, the main cause also names what the busiest
  sampled thread was running: `...mostly waiting, in D2R (the game); meanwhile thread 0230
  "Fog:JobSystemThread" was running ...`.
- **Processor load line:** `processor load meanwhile (N ms): X other threads of the game used
  Y ms (Z processors' worth); the whole computer was P% busy (Q of 16 logical processors)`.
  If the frame thread got a processor for under 60% of a 60 ms+ watch while the computer was
  over 85% busy, the report says it was held up by other work. Times come in 10 ms steps under
  Wine, so short stalls are rough.
- **Monster / missile / item counts work on any game build.** The unit table's address is
  read from the game's own "for every unit of type N" functions (found by their code shape),
  not from a fixed address for one image stamp. The log says once, 5 s after start, where it
  was found, or that counts are off.
- `lag repair` still only runs on the 6ab3782c image (it calls game functions by address);
  it now also takes the unit table from the finder.
