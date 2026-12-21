#!/bin/bash
# tour.sh <points file> <out dir> [first [last]]: the area tour. For each point (tour_points.py --tour: level, start
# name, cell, x y z, rotation, zone), the beach test save (testsaves/testsave2) is copied whole (File 1 and 3
# stay "New Game") and the slots in TOUR_SLOTS (default "1 3": File 2, where the file select's cursor starts, and the
# Autosave; both have thumbnails) are sent there (tools/las_save.py:
# level, start "$NONE", the point's position, its zone = the name the file select shows); loaded by thor_run
# (LAA_SAVE_DIR=files/tour), Link walks a little, then saves through the game's own menu (+, R, Save, the file, Save):
# frame 3600 is the "Game saved." dialog with the game's own thumbnail and place name. Screenshots at frames 2400,
# 2700 and 3600. Per point: out/NNN_<level>.log and .png; TOUR_UNTIL=frame (a multiple of 300): run longer;
# TOUR_ENV="KEY=VALUE ...": more settings for the runs (LAA_HITCH_LOG=1...);
# out/results.txt: crash, app exit, GPU hangs (dmesg), frames over 20 ms after the
# load. Report: tour_report.py out. The player's own saves are never used or touched.
. "$(dirname "$0")/env.sh"
T=$(cd "$(dirname "$0")" && pwd); points=$1; out=$2; first=${3:-1}; last=${4:-9999}
mkdir -p "$out"
U=01006bb00c6f0000/4c41415245434f4d0000000000000001_type1
base=$X/testsaves/testsave2/$U
[ -f "$base/savedata3.bin" ] || { echo "no test save in $base"; exit 1; }
SCRIPT="300:A,400:A,700:L+R,900:L+R,1100:L+R,1300:A,1500:A,1700:A,2450:SUP*30,2550:SDOWN*20"
SCRIPT="$SCRIPT,2750:PLUS,2900:R,3050:A,3200:A,3300:RIGHT,3450:A"   # the game saves; "Game saved." at 3600
until=${TOUR_UNTIL:-3600}
n=0
while read -r -u 3 level start cell x y z ry zone; do
  n=$((n + 1))
  [ $n -lt $first ] || [ $n -gt $last ] && continue
  [ -n "$($W shell pidof io.github.zlaa | tr -d '\r')" ] && { echo "ZLAA is open: stopping"; exit 1; }
  tag=$(printf "%03d_%s" $n "$level")
  rm -rf $X/transfer/tour; mkdir -p $X/transfer/tour
  cp $base/*.bin $X/transfer/tour/
  for s in ${TOUR_SLOTS:-1 3}; do
    cp $base/savedata3.bin $X/transfer/tour/savedata$s.bin
    python3 $T/../las_save.py $X/transfer/tour/savedata$s.bin --level "$level" --start '$NONE' --pos "$x,$y,$z" --name Tour \
      ${zone:+--zone $zone} > /dev/null
  done
  $W shell "rm -rf /sdcard/ZLAAtour; mkdir -p /sdcard/ZLAAtour $A/tour/$U; chmod 2777 $A/tour $A/tour/01006bb00c6f0000 $A/tour/$U 2>/dev/null"
  $W push "$(xa transfer/tour)/." /sdcard/ZLAAtour/ > /dev/null
  $W shell "rm -f $A/tour/$U/* $A/tour/$U.dirty 2>/dev/null; cp /sdcard/ZLAAtour/* $A/tour/$U/ && chmod 666 $A/tour/$U/*; rm -rf /sdcard/ZLAAtour"
  hangs0=$($W shell "dmesg | grep -c 'GPU hang'" | tr -d '\r')
  UNTIL=$until SHOT_EVERY=300 SCRIPT="$SCRIPT" $T/thor_run.sh "$out/$tag.log" LAA_SAVE_DIR=$A/tour LAA_GPU_TIMING_AT=0 $TOUR_ENV > "$out/$tag.run.txt" 2>&1
  hangs1=$($W shell "dmesg | grep -c 'GPU hang'" | tr -d '\r')
  for f in 002400 002700 $(printf %06d $until); do
    $W pull $A/shots/frame_$f.png "$(xa transfer/tour_$f.png)" > /dev/null 2>&1 && cp $X/transfer/tour_$f.png "$out/$tag.$f.png"
  done
  crash=$(grep -c "host backtrace" "$out/$tag.log"); exited=$(grep -c "APP EXITED" "$out/$tag.run.txt")
  slow=$(grep "nvn: frames:" "$out/$tag.log" | sed -n '8,9p' | grep -o '[0-9]* over 20 ms' | awk '{s+=$1} END {print s+0}')
  echo "$tag $level $start crash=$crash exited=$exited hangs=$((hangs1 - hangs0)) slow=$slow" | tee -a "$out/results.txt"
done 3< "$points"
$W shell "rm -f $A/tour/$U/* 2>/dev/null"
