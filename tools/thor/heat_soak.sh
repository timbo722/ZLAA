#!/bin/bash
# heat_soak.sh <tag> <minutes> [KEY=VALUE...]: the village walk (walk.txt's moves, repeated) for <minutes> after the
# save loads (test save); every 5 s: how busy the GPU is and its clock, the clocks of the three kinds of CPU core
# (small, middle, fastest), the hottest CPU and GPU temperatures, the board's temperature, the battery current. Then
# the frame timings. Output: $S/soak_<tag>.txt (samples) + soak_<tag>.log.
# Report: soak_report.py soak_<tag>.txt soak_<tag>.log. Start it with the Thor cool (it prints the temps first).
. "$(dirname "$0")/env.sh"
T=$(cd "$(dirname "$0")" && pwd); S=${LAA_OUT:-$HOME/laar-build/thor-out}; mkdir -p $S; tag=$1; mins=$2; shift 2
end=$((1800 + mins * 3600))
moves=$(tr ',' '\n' < $T/walk.txt | awk -F: '$1 >= 2200 && $1 < 5200 {print $1 - 2200 ":" $2}')
script="300:A,400:A,700:L+R,900:L+R,1100:L+R,1300:A,1500:A,1700:A"
while IFS=: read -r f m; do script="$script,$((2200 + f)):$m"; done <<< "$moves"   # (one round; LAA_INPUT_LOOP repeats it)
cat > $S/soak_probe.sh <<'EOF'
K=/sys/class/kgsl/kgsl-3d0; Z=/sys/class/thermal
xo=$(for z in $Z/thermal_zone*; do [ "$(cat $z/type)" = xo-therm ] && echo $z; done)
t0=$(date +%s)
while true; do
  cpu=0; gpu=0
  for z in $Z/thermal_zone*; do t=$(cat $z/type); v=$(cat $z/temp 2>/dev/null)
    case $t in cpu-*) [ "$v" -gt $cpu ] && cpu=$v;; gpuss-*) [ "$v" -gt $gpu ] && gpu=$v;; esac; done
  echo "$(( $(date +%s) - t0 )) $(tr -d ' %' < $K/gpu_busy_percentage) $(cat $K/gpuclk) $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq) $(cat /sys/devices/system/cpu/cpu3/cpufreq/scaling_cur_freq) $(cat /sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq) $cpu $gpu $(cat $xo/temp) $(cat /sys/class/power_supply/battery/current_now)"
  pidof io.github.zlaa > /dev/null || break
  sleep 5
done
EOF
cp $S/soak_probe.sh $X/transfer/soak_probe.sh
$W push "$(xa transfer/soak_probe.sh)" /data/local/tmp/soak_probe.sh > /dev/null
echo "heat_soak $tag: $mins min, until frame $end; Thor before: $($W shell 'for z in /sys/class/thermal/thermal_zone*; do t=$(cat $z/type); case $t in cpu-1-0-0|gpuss-0|xo-therm) echo -n "$t $(cat $z/temp) ";; esac; done')"
( sleep 8; for i in $(seq 300); do
    [ "$($W shell "grep -c 'frame 1800 presented' $A/log.txt 2>/dev/null" | tr -d "\r")" = "1" ] && break; sleep 1
  done
  $W shell sh /data/local/tmp/soak_probe.sh > $S/soak_$tag.txt 2>&1
) &
UNTIL=$end MAXSEC=$((mins * 60 + 240)) SCRIPT="$script" SHOT_EVERY=3600 timeout $((mins * 60 + 600)) $T/thor_run.sh $S/soak_$tag.log \
  LAA_GPU_TIMING_AT=0 LAA_TRACE_DRS=1 LAA_TRACE_RES=1 LAA_INPUT_LOOP=2200,3000 "$@" > /dev/null 2>&1
wait
python3 $T/soak_report.py $S/soak_$tag.txt $S/soak_$tag.log $tag
