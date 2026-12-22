#!/bin/sh
# Runs ON the unit (a kernel with CONFIG_SND_SOC_WEMBLEY_AMP without _LIVE): drives the dry-run
# executor and prints its state after each step. Ends with "remove", so reboot to rerun.
#   ssh root@169.254.1.1 sh -s < tools/audio/amp-dryrun-test.sh
D=/sys/devices/platform/wembley-amp-dryrun
c() { echo "$*" > $D/cmd; }
st() { echo "== $1"; head -8 $D/state; }
lg() { echo "-- log"; tail -n +9 $D/state; }

# Short waits: this tests the sequencing, not the configured intervals.
c settle 500 100
c clearlog; c play; sleep 1; st "play, 1 s later: RUNNING, unmuted"; lg
c clearlog; c idle 2000; c stop; st "stop: IDLE_WAIT, muted, powered"; sleep 2.5; st "2.5 s after stop: OFF"; lg
c idle 120000
c clearlog; c play; sleep 0.2; c fault; st "fault 0.2 s into play: FAULT, muted, shutdown pending"; sleep 0.2; st "0.2 s later: power and rail off"; lg
c set fault 1; c clearlog; c play; st "play with fault input asserted: refused, one pulse"
c set psreset_clears 1; c play; sleep 1; st "play, pulse clears it: RUNNING"; c set psreset_clears 0
c clearlog; c set uv 1; sleep 0.3; st "uv low, rail on >500 ms: FAULT from poll"; c set uv 0; sleep 0.1; lg
c clearlog; c play; sleep 0.3; c set uv 1; sleep 0.15; st "uv low 0.3 s after rail-on: ignored, not armed"; sleep 0.4; st "after arming at 0.5 s: FAULT"; c set uv 0; sleep 0.1; lg
c set uv 1; c clearlog; c play; sleep 0.8; st "uv low from the start: FAULT, stage never powered"; c set uv 0; sleep 0.1; lg
c clearlog; c play; sleep 1; c mute 1; c stop; c play; sleep 1; st "user mute held across restart: RUNNING, muted"; c mute 0; st "unmute"; lg
c clearlog; c play; sleep 1; c set temp 2; sleep 0.3; st "hot: FAULT, thermal 1"; c set temp 1; sleep 0.5; st "warm: still FAULT"; c set temp 0; sleep 1.2; st "cool: RUNNING again by itself"; lg
c clearlog; c remove; st "remove while running: OFF, dead"; c play; st "play after remove: last_ret -19"; lg
dmesg | grep -i -E "wembley-amp|rule broken" | tail -5
