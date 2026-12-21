#!/bin/bash
# cpu_ab.sh <tag> [KEY=VALUE...]: CPU work of the village walk (1.0.0 dump, test save), for before/after comparisons of
# app changes. From frame 2700 (walking) Android's profiler (simpleperf) counts CPU cycles and instructions per thread
# for 30 s, then samples 20 s (the renderer's part of the main thread). Prints the
# game's main thread (the busiest) and all threads, per frame (30 s = 1800 frames at 60 fps). Instructions don't depend
# on the clock; cycles a little (memory waits). Output: $S/ab_<tag>.stat.txt, ab_<tag>.log.
. "$(dirname "$0")/env.sh"
T=$(cd "$(dirname "$0")" && pwd); S=${LAA_OUT:-$HOME/laar-build/thor-out}; mkdir -p $S; tag=$1; shift
D=/storage/emulated/0/LADump/1.0.0
( sleep 15; for i in $(seq 900); do
    [ "$($W shell "grep -c 'frame 2700 presented' $A/log.txt 2>/dev/null" | tr -d "\r")" = "1" ] && break; sleep 0.2
  done
  $W shell "simpleperf stat --app io.github.zlaa -e cpu-cycles,instructions --per-thread --duration 30" > $S/ab_$tag.stat.txt 2>&1
  # then 20 s of samples: the part of the main thread under nvnQueueSubmitCommands (our renderer + the driver), which
  # the game's own run-to-run differences (characters moving differently) don't change much
  $W shell "simpleperf record --app io.github.zlaa --call-graph fp -f 4000 --duration 20 -o /data/local/tmp/ab.data" > /dev/null 2>&1
  $W shell "simpleperf report -i /data/local/tmp/ab.data --sort tid -n" > $S/ab_$tag.tids.txt 2>&1
  main=$(tr -d '\r' < $S/ab_$tag.tids.txt | awk '$1 ~ /%$/ && $3 ~ /^[0-9]+$/ {print $3; exit}')
  $W shell "simpleperf report -i /data/local/tmp/ab.data --tids $main --children --sort symbol --percent-limit 1" > $S/ab_$tag.children.txt 2>&1
) &
sleep 3
UNTIL=6100 SCRIPT="$(cat $T/walk.txt)" $T/thor_run.sh $S/ab_$tag.log LAA_GPU_TIMING_AT=0 LAA_EXEFS=$D/exefs LAA_ROMFS=$D/romfs "$@" > /dev/null
wait
python3 - $S/ab_$tag.stat.txt $S/ab_$tag.log $tag <<'EOF'
import re, sys
rows = {}
for l in open(sys.argv[1], errors="replace"):
    m = re.match(r"\s*(\S+)\s+(\d+)\s+(\d+)\s+([\d,]+)\s+(cpu-cycles|instructions)", l)
    if m:
        rows.setdefault((m.group(1), m.group(3)), {})[m.group(5)] = int(m.group(4).replace(",", ""))
if not rows:
    print(open(sys.argv[1], errors="replace").read()); sys.exit(1)
frames = 1800
main = max(rows.items(), key=lambda kv: kv[1].get("cpu-cycles", 0))
tc = sum(r.get("cpu-cycles", 0) for r in rows.values()); ti = sum(r.get("instructions", 0) for r in rows.values())
c, i = main[1]["cpu-cycles"], main[1]["instructions"]
log = open(sys.argv[2], errors="replace").read()
over = sum(int(x) for x in re.findall(r"(\d+) over 20 ms", log)[9:15])
clk = re.search(r"average ([\d.]+) GHz", log)
import os
ch = sys.argv[1].replace(".stat.txt", ".children.txt")
if os.path.exists(ch):
    txt = open(ch, errors="replace").read()
    ev = re.search(r"Event count: (\d+)", txt)
    sub = re.search(r"^\s*([\d.]+)%\s+[\d.]+%\s+nvnQueueSubmitCommands", txt, re.M)
    if ev and sub:
        render = int(ev.group(1)) * float(sub.group(1)) / 100 / 1200
        print(f"{sys.argv[3]}: renderer (under nvnQueueSubmitCommands) {render / 1e6:.2f} Mcycles per frame = {sub.group(1)}% of the main thread")
print(f"{sys.argv[3]}: main thread ({main[0][0]}) {c / frames / 1e6:.2f} Mcycles {i / frames / 1e6:.2f} Minstr per frame; "
      f"all threads {tc / frames / 1e6:.2f} Mcycles {ti / frames / 1e6:.2f} Minstr; prime {clk.group(1) if clk else '?'} GHz; "
      f"{over} frames over 20 ms while counted")
EOF
