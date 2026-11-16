#!/usr/bin/env python3
"""Adds up what Lag Finder wrote in spikes.log.

  explain.py [spikes.log] [--since "2026-11-14 10:20"] [--dump image_dump.exe] [--hooks hooks.txt]

Prints: stalls by main cause, by level, how regularly they come, and the functions that the
stalled thread was in, weighted by stall time. For functions of the game it adds the function's
size (from the image dump's unwind table) and whether a hook sits in it (from hooks.txt).
Defaults are this machine's paths.
"""
import bisect, os, re, struct, sys
from collections import defaultdict

GAME = os.path.expanduser("~/FI/SteamLibrary/steamapps/common/Diablo II Resurrected")
HERE = os.path.dirname(os.path.abspath(__file__))
args = sys.argv[1:]
def option(name, default):
    if name in args:
        i = args.index(name); value = args[i + 1]; del args[i:i + 2]; return value
    return default
since = option("--since", "")
dump = option("--dump", os.path.normpath(os.path.join(HERE, "..", "..", "bin", "D2RLoader_6ab3782c_dump.exe")))
folder = os.path.join(GAME, "mods", "D2RMM", "d2rloader", "lag-finder")
hooks_path = option("--hooks", os.path.join(folder, "hooks.txt"))
log = args[0] if args else os.path.join(folder, "spikes.log")

HEAD = re.compile(r"^\[(\S+ \S+)\] (FRAME|GAME UPDATE) (STALL|PAUSE) (\d+) ms")
stalls, current, block = [], None, ""
for line in open(log, errors="replace"):
    line = line.rstrip("\n")
    m = HEAD.match(line)
    if m:
        current = {"time": m.group(1), "what": m.group(2), "kind": m.group(3), "ms": int(m.group(4)), "cause": "", "where": "", "functions": [], "marks": []}
        block = ""
        if m.group(1) >= since:
            stalls.append(current)
        continue
    if line.startswith("["):
        current = None
        continue
    if current is None:
        continue
    if line.startswith("  main cause: "):
        current["cause"] = line[14:]
    elif line.startswith("  where: "):
        current["where"] = line[9:]
    elif line.startswith("  hottest functions:"):
        block = "functions"
    elif block == "functions" and re.match(r"^     *\d+%  ", line) and not line.startswith("      "*2):
        pct, label = line.split("%", 1)
        current["functions"].append((int(pct), label.strip()))
    elif not line.startswith("     "):
        block = "" if not line.startswith("  hottest") else block
    if line.startswith("  thread ") or line.startswith("  other threads"):
        block = "done"  # only the stalled thread's own functions are added up

stalls = [s for s in stalls if s["kind"] == "STALL"]
if not stalls:
    print("no stalls in", log); sys.exit(0)
print(f"{len(stalls)} stalls, {sum(s['ms'] for s in stalls)} ms in all, from {stalls[0]['time']} to {stalls[-1]['time']}\n")

def table(title, key):
    groups = defaultdict(lambda: [0, 0, 0])
    for s in stalls:
        g = groups[key(s)]; g[0] += 1; g[1] += s["ms"]; g[2] = max(g[2], s["ms"])
    print(title)
    for name, (count, total, worst) in sorted(groups.items(), key=lambda kv: -kv[1][1]):
        print(f"  {count:4d}x  total {total:6d} ms  worst {worst:5d} ms  {name}")
    print()

def cause_key(cause):
    # "X (plugin), 91% of the samples" / "... of the time" -> "X (plugin)";
    # "X writing a log line: the loader stores ... (96% ...)" -> "X writing a log line"
    cause = re.sub(r", \d+% of the (samples|time)$", "", cause)
    return re.sub(r": (the loader stores|the game waited) .*$", "", cause)


table("by main cause:", lambda s: s["what"].lower() + ": " + cause_key(s["cause"]))
table("by place:", lambda s: (re.match(r"(act \d+, level \d+|not in a game)", s["where"]) or [s["where"][:30]])[0])

# how regularly
def seconds(t):
    h, m, sec = t.split(" ")[1].split(":"); return int(h) * 3600 + int(m) * 60 + float(sec)
gaps = sorted(b - a for a, b in zip(map(seconds, (s["time"] for s in stalls)), map(seconds, (s["time"] for s in stalls[1:]))) if b > a)
if len(gaps) >= 4:
    print(f"time between stalls: shortest {gaps[0]:.1f} s, middle {gaps[len(gaps)//2]:.1f} s, longest {gaps[-1]:.1f} s")
    near = sum(1 for g in gaps if abs(g - gaps[len(gaps)//2]) < 0.15 * gaps[len(gaps)//2])
    if near * 2 > len(gaps):
        print(f"  {near} of {len(gaps)} gaps are within 15% of the middle one: they come on a clock")
    print()

# functions, weighted by stall time
funcs = None
if os.path.exists(dump):
    data = open(dump, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    rva, size = struct.unpack_from("<II", data, pe + 24 + 112 + 3 * 8)
    funcs = [struct.unpack_from("<III", data, rva + i * 12) for i in range(size // 12)]
    funcs = [f for f in funcs if f[0]]
    starts = [f[0] for f in funcs]
hooks = []
if os.path.exists(hooks_path):
    for line in open(hooks_path, errors="replace"):
        m = re.match(r"D2R\+0x([0-9a-f]+) .*?-> (\S+)\s+owner: (.*)", line)
        if m:
            hooks.append((int(m.group(1), 16), m.group(2), m.group(3).strip()))

weight = defaultdict(float); seen = defaultdict(int)
for s in stalls:
    for pct, label in s["functions"]:
        weight[label] += s["ms"] * pct / 100; seen[label] += 1
print("functions the stalled thread was in (stall time x share of samples):")
for label, ms in sorted(weight.items(), key=lambda kv: -kv[1])[:30]:
    note = ""
    m = re.match(r"D2R\+0x([0-9a-f]+)$", label)
    if m and funcs:
        at = int(m.group(1), 16); i = bisect.bisect_right(starts, at) - 1
        if i >= 0 and funcs[i][0] <= at < funcs[i][1]:
            note = f"  [{funcs[i][1] - funcs[i][0]} bytes]"
            inside = [h for h in hooks if funcs[i][0] <= h[0] < funcs[i][1]]
            for h in inside:
                note += f"  HOOKED at +0x{h[0] - funcs[i][0]:x} -> {h[1]} ({h[2]})"
    print(f"  {ms:8.0f} ms  in {seen[label]:3d} stalls  {label}{note}")
