#!/bin/sh
# test/replug-log.sh: what the sound server does with a player's music when a
# USB DAC is unplugged and plugged in again, for the owner of the DAC to run.
# Read only: it changes no setting, plays nothing, needs no devel-su.
#   ssh <phone> sh < test/replug-log.sh > replug.log     (or on the phone itself)
# Start it, play music on the DAC, unplug, (a call,) plug in again, let the
# song play on for 20 s: it stops by itself after DURATION s (180). A line is
# written only when something changed.
# What it shows: the default sink, each player stream with the sink it plays
# to and the target an app or WirePlumber gave it (target.object in its
# properties, target.node/target.object in the "default" metadata), and the
# links of the music's role loopback.
END=$(( $(date +%s) + ${DURATION:-180} ))
export LC_ALL=C XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
snap() {
	echo "default: $(pactl get-default-sink 2>/dev/null)"
	pactl list sinks short 2>/dev/null | awk '{ print "sink " $1 " " $2 }'
	pactl list sink-inputs 2>/dev/null | awk '
		/^Sink Input #/ { id = $3 }
		/^\tSink: / { sink[id] = $2 }
		/application.name = / { app[id] = $0 }
		/target.object = / { tgt[id] = $0 }
		/media.role = / { role[id] = $0 }
		END { for (i in sink) if (role[i] !~ /Loopback/)
			print "stream " i " -> sink " sink[i] " |" app[i] " |" role[i] " |" tgt[i] }' |
		tr -s '\t ' ' '
	pw-metadata 0 2>/dev/null | grep -E "default\.(configured\.)?audio\.sink" | sed 's/^update: //'
	pw-metadata 2>/dev/null | grep -E "key:'target\.(node|object)'" | sed 's/^update: //'
	pw-link -l 2>/dev/null | awk '/^[^ |]/ { src = $1 } /\|->/ { print src, $2 }' |
		sed 's/:[^ ]*//g' | sort -u | grep -E 'loopback.sink.role.multimedia|ryugin|python|gst' |
		grep -v '^input' | sed 's/^/link /'
}
last=
while [ "$(date +%s)" -lt "$END" ]; do
	now=$(snap)
	if [ "$now" != "$last" ]; then
		echo "=== $(date +%T)"
		echo "$now"
		last=$now
	fi
	sleep 1
done
