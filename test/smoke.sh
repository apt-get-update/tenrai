#!/bin/sh
# Smoke test of the installed Tenrai (the real units, nothing private), silent.
# Exit 0 = all well. CRASH=1 also kills wireplumber and pipewire (sound stops
# for a few seconds). Run on the phone: ssh jolla sh < test/smoke.sh
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
F=0
ok() { echo "ok    $*"; }
bad() { echo "FAIL  $*"; F=1; }
check() { if "$@" >/dev/null 2>&1; then ok "$*"; else bad "$*"; fi; }
# pidof cannot tell pipewire from pipewire-pulse (one binary): match the command line
pid() { pgrep -f "^/usr/bin/$1\$" | head -1; }
# up: the three units run and PipeWire has the speaker sink
up() { for u in tenrai-pipewire tenrai-wireplumber pulseaudio; do
		[ "$(systemctl --user is-active $u)" = active ] || return 1; done
	pactl list short sinks | grep -q droid-sink; }
wait_up() { for _ in $(seq 1 30); do up && return 0; sleep 1; done; return 1; }

# Not on PipeWire (plain PulseAudio, or the Xperia, which keeps it): nothing to test.
if ! pactl info 2>/dev/null | grep -q "on PipeWire"; then
	echo "skip: not on PipeWire"
	exit 0
fi
check up
pw-cat -p --raw --format s16 --rate 48000 --channels 2 - < /dev/zero & CAT=$!
sleep 2
check sh -c 'pactl list short sink-inputs | grep -q .'
kill $CAT; wait $CAT 2>/dev/null
for p in pipewire wireplumber pipewire-pulse; do
	echo "rss   $p $(for i in $(pid $p); do sed -n 's/^VmRSS:[^0-9]*\([0-9]*\).*/\1/p' /proc/$i/status; done | awk '{s+=$1} END{print s+0}') kB"
done
if [ -n "$CRASH" ]; then
	for p in wireplumber pipewire; do
		old=$(pid $p); kill -9 $old
		for i in $(seq 1 20); do sleep 1; new=$(pid $p); [ -n "$new" ] && [ "$new" != "$old" ] && break; done
		sleep 6   # a unit that is to stay down shows it by now
		if [ "$new" != "$old" ] && wait_up; then ok "back after kill -9 $p ($old -> $new)"
		else bad "not back after kill -9 $p: $(systemctl --user is-active tenrai-pipewire tenrai-wireplumber pulseaudio | paste -sd' ')"; fi
	done
fi
[ $F = 0 ] && echo "smoke: all well" || echo "smoke: FAILED"
exit $F
