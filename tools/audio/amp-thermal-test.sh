#!/bin/sh
# Runs ON the unit, on a bench kernel (CONFIG_SND_SOC_WEMBLEY_PCM_TEST, RAM boot) with music
# playing: trips the over-temperature cutoff just below the present temperature, then
# checks that the amplifier stays off while warm and restarts by itself once cool.
# Drives the real amplifier: stay with the unit while it runs. Let it play 10 minutes first, so the
# sensors have something to cool from.
#   ssh root@<unit> sh -s < tools/audio/amp-thermal-test.sh
D=/sys/devices/platform/wembley-amp-live
RED=/sys/class/leds/wembley:red:status/brightness
GREEN=/sys/class/leds/wembley:green:mute/brightness
st() {
	echo "$(cut -d. -f1 /proc/uptime)s $1: $(grep ^phase $D/state | cut -d' ' -f2) fault=$(cat $D/fault)" \
		"$(grep ^model $D/state) red=$(cat $RED) green=$(cat $GREEN) $(grep ^temps $D/state)"
}
phase() { grep "^phase" $D/state | cut -d' ' -f2; }
hottest() { grep "^temps" $D/state | awk '{m=0; for (i=3; i<=7; i+=2) if ($i+0>m) m=$i+0; print int(m)}'; }

echo arm live > $D/cmd || exit 1
echo play > $D/cmd
sleep 4
[ "$(phase)" = RUNNING ] || { st "not playing, giving up"; exit 1; }
st "before"
T=$(hottest)
[ "$T" -ge 35 ] || { echo "only $T C: play longer first"; exit 1; }
echo "temps $(((T - 1) * 1000)) $(((T - 3) * 1000))" > $D/cmd
echo "trip above $((T - 1)), restart below $((T - 3))"
sleep 1; st "1 s after"
n=0
while [ "$(phase)" = FAULT ] && [ $n -lt 120 ]; do
	sleep 10; n=$((n + 1))
	[ $((n % 3)) = 0 ] && st "cooling"
done
st "left FAULT"
# The real limits again, so it doesn't trip a second time.
echo "temps 80000 65000" > $D/cmd
sleep 5; st "5 s later"
grep -E "^violations|^latched" $D/state
tail -n 16 $D/state
