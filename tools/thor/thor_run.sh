#!/bin/bash
# thor_run.sh <out.txt> [extra KEY=VALUE...]: load File 2 (Mabe Village) by script, stats on, until frame 3600 (UNTIL=n)
. "$(dirname "$0")/env.sh"
out=$1; shift
{ printf 'LAA_PLAYER_NAME=Link\nLAA_FONT_DIR=%s/fonts\nLAA_SHOW_FPS=1\nLAA_FRAME_STATS=1\nLAA_GPU_TIMING_AT=3000\n' $A
  printf "LAA_SCREENSHOT=%s/shots\nLAA_SCREENSHOT_EVERY=${SHOT_EVERY:-3000}\nLAA_INPUT_SCRIPT=%s\n" $A "${SCRIPT:-300:A,400:A,700:L+R,900:L+R,1100:L+R,1300:A,1500:A,1700:A}"
  printf "LAA_SAVE_DIR=%s/testsave\n" $A   # (tests never touch the player's own saves)
  for kv in "$@"; do printf '%s\n' "$kv"; done; } > $X/env/laa_env.txt
$W shell input keyevent KEYCODE_WAKEUP
$W shell am force-stop io.github.zlaa
# the test saves put back as they were (a run that saves would move the next run's start): from the local folder's
# testsaves/ (testsave, testsave2), when it has them
for t in testsave testsave2; do
  [ -d "$X/testsaves/$t" ] || continue
  $W shell "rm -rf $A/$t/*/*_type1 2>/dev/null; mkdir -p $A/$t; chmod 2777 $A/$t" # (the app's own .committed copy stays)
  for d in $(cd "$X/testsaves/$t" && find . -mindepth 1 -type d); do $W shell "mkdir -p $A/$t/${d#./}; chmod 2777 $A/$t/${d#./}"; done
  $W push "$(xa testsaves/$t)/." $A/$t/ > /dev/null      # (adb can't make folders there itself)
  $W shell "find $A/$t -type f -name \"*.bin\" -exec chmod 666 {} + 2>/dev/null"
done
$W shell "rm -f $A/shots/*"
$W push "$(xa env/laa_env.txt)" $A/env.txt > /dev/null
$W shell "rm -f $A/log.txt"   # (a log left by the last run could end the wait below at once)
$W logcat -c
TIS=/sys/devices/system/cpu/cpu7/cpufreq/stats/time_in_state   # (the fastest core's time at each clock: Android
tis_a=$($W shell cat $TIS | tr -d "\r")                #  changes it between sessions, and ms per frame with it)
$W shell am start -n io.github.zlaa/.ZLAAActivity > /dev/null
until=$(( (${UNTIL:-3600} + 299) / 300 * 300 ))
# until frame UNTIL (rounded up to a multiple of 300: "frame N presented" is logged every 300), the app dies, or
# MAXSEC (default 6 minutes) pass; the app's log.txt has everything (logcat drops lines)
for i in $(seq $(( ${MAXSEC:-360} / 5 ))); do
  sleep 5
  $W shell input keyevent KEYCODE_WAKEUP   # (with the screen asleep the app pauses and nothing runs)
  [ "$($W shell "grep -c 'frame $until presented' $A/log.txt" | tr -d "\r")" = "1" ] && break
  [ "$($W shell "grep -c 'host backtrace' $A/log.txt" | tr -d "\r")" != "0" ] && { echo CRASHED; break; }
  [ -z "$($W shell pidof io.github.zlaa | tr -d "\r")" ] && { echo "APP EXITED"; break; }
done
# Home first (the app saves its compiled shaders when it goes to the background, as when a player leaves it; a force-stop
# alone lost the shaders compiled in the last minute: they are written out at most once a minute while playing)
[ -n "$($W shell pidof io.github.zlaa | tr -d "\r")" ] && { $W shell input keyevent KEYCODE_HOME; sleep 4; }
tis_b=$($W shell cat $TIS | tr -d "\r")
$W pull $A/log.txt "$(xa transfer/laa_log.txt)" > /dev/null
cp $X/transfer/laa_log.txt $out
paste <(echo "$tis_a") <(echo "$tis_b") | awk '{d=$4-$2; t+=d; f+=d*$1; if (d>top) {top=d}} END {if (t) printf "thor_run: prime core (cpu7) average %.2f GHz over the run\n", f/t/1e6}' | tee -a $out
$W pull $A/shots/frame_003000.png "$(xa transfer/f3000.png)" > /dev/null
# leave the player's own settings behind (FPS counter, no test script), and stop the test run
$W shell am force-stop io.github.zlaa
$W push "$(xa env/laa_env_play.txt)" $A/env.txt > /dev/null
