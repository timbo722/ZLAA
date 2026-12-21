#!/bin/bash
# watch_play_env.sh <tag>: the player plays (their own saves) with frame timings on; the screen is recorded in 3-minute
# pieces from when they open the app until they close it; then the videos and log.txt are copied to the PC
. "$(dirname "$0")/env.sh"
T=$(cd "$(dirname "$0")" && pwd); S=${LAA_OUT:-$HOME/laar-build/thor-out}; mkdir -p $S; tag=$1
{ cat $X/env/laa_env_play.txt; printf 'LAA_FRAME_STATS=1\nLAA_STALL_PROFILE=100\n'; for kv in "${@:2}"; do printf '%s\n' "$kv"; done; } > $X/env/laa_env.txt
$W push "$(xa env/laa_env.txt)" $A/env.txt > /dev/null
$W shell "rm -f /data/local/tmp/play_*.mp4"
echo "waiting for the app to start $(date +%T)"
while [ -z "$($W shell pidof io.github.zlaa | tr -d '\r')" ]; do sleep 0.3; done
echo "app started $(date +%T)"
$W logcat -c
$W logcat -b all -v time > $S/play_${tag}_logcat.txt 2>&1 &
lc=$!
n=0
while [ -n "$($W shell pidof io.github.zlaa | tr -d '\r')" ]; do
  $W shell screenrecord --time-limit 180 --bit-rate 8000000 /data/local/tmp/play_$n.mp4
  n=$((n+1))
done
echo "app closed $(date +%T), $n pieces"
kill $lc 2>/dev/null
$W pull $A/log.txt "$(xa transfer/laa_log.txt)" > /dev/null; cp $X/transfer/laa_log.txt $S/play_$tag.txt
for i in $(seq 0 $((n-1))); do
  $W pull /data/local/tmp/play_$i.mp4 "$(xa transfer/play_$i.mp4)" > /dev/null; mv $X/transfer/play_$i.mp4 $S/play_${tag}_$i.mp4
done
$W push "$(xa env/laa_env_play.txt)" $A/env.txt > /dev/null
echo done
