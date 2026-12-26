#!/bin/sh
# test/replug.sh: music must come back to a USB DAC that is plugged in again.
# The report: music on the DAC, unplug (it moves to the phone), a call, replug:
# the music stayed on the phone until the next song.
#
# A private PipeWire, pipewire-pulse and WirePlumber with this tree's config
# (dist/), on a private D-Bus: nothing of the PC's own sound is touched, and
# WirePlumber's MPRIS pause cannot reach a real player. Two null sinks stand in
# for the cards: droid-sink (priority 1000, as spa-droid gives it) and the DAC
# (an ALSA USB name, priority 1109: alsa.lua gives 1000, +9 analog, +100 USB).
# The player is pacat with media.role=music, as Ryūgin's pulsesink; a call is
# a stream with media.role=phone. Zeros into null sinks: no sound anywhere.
# The droid card, Tenrai's policy and module-sailfish are not loaded: they
# never link a stream nor set a target (policy.lua picks profiles and routes).
#
# Each case runs in a fresh session; the music's path (through the role
# loopback) must end on the DAC after the replug. The last case is the
# control: a stream an app pinned to the phone stays there, and the check
# must see it.
# Needs pipewire, pipewire-pulse, wireplumber, pw-cli, pw-link, pactl, pacat,
# wpctl, dbus-run-session.
set -u
cd "$(dirname "$0")/.." || exit 2
for t in pipewire pipewire-pulse wireplumber pw-cli pw-link pactl pacat wpctl dbus-run-session; do
	command -v $t >/dev/null 2>&1 || { echo "replug: not run ($t missing)"; exit 2; }
done
[ -n "${REPLUG_BUS:-}" ] || REPLUG_BUS=1 exec dbus-run-session -- sh "$0" "$@"

PHONE=droid-sink
DAC=alsa_output.usb-Generic_USB-C_Dongle-00.analog-stereo
fail=0

# A private sound session in $T: pipewire, pipewire-pulse, wireplumber.
start() {
	T=$(mktemp -d "${TMPDIR:-/tmp}/tenrai-replug.XXXXXX")
	# run/pulse at once: pactl and pipewire-pulse both make it, and the second to come fails.
	mkdir -p "$T/run/pulse" "$T/state" "$T/data" "$T/cfg/wireplumber/wireplumber.conf.d" \
		"$T/cfg/pipewire/pipewire-pulse.conf.d"
	cp dist/wireplumber/wireplumber.conf.d/40-tenrai.conf "$T/cfg/wireplumber/wireplumber.conf.d/"
	cp dist/pipewire/pipewire-pulse.conf.d/40-tenrai.conf "$T/cfg/pipewire/pipewire-pulse.conf.d/"
	cat > "$T/cfg/wireplumber/wireplumber.conf.d/50-replug.conf" <<-EOF
	# The PC has no droid card, no Sailfish and no USB DAC.
	wireplumber.profiles = { main = {
	  monitor.droid = disabled  tenrai.sailfish = disabled  tenrai.policy = disabled
	  monitor.bluez = disabled  monitor.alsa = disabled } }
	EOF
	export XDG_RUNTIME_DIR="$T/run" XDG_STATE_HOME="$T/state" XDG_CONFIG_HOME="$T/cfg" \
		XDG_DATA_HOME="$T/data" GIO_USE_VFS=local DBUS_SYSTEM_BUS_ADDRESS="unix:path=$T/no-bus"
	unset PIPEWIRE_REMOTE PIPEWIRE_RUNTIME_DIR PULSE_SERVER
	pipewire > "$T/pipewire.log" 2>&1 & PW=$!
	n=0; until [ -S "$T/run/pipewire-0" ]; do sleep 0.1; n=$((n+1)); [ $n -gt 50 ] && return 1; done
	pipewire-pulse > "$T/pulse.log" 2>&1 & PP=$!
	WIREPLUMBER_DEBUG=2,s-linking:4,s-default-nodes:4 wireplumber > "$T/wp.log" 2>&1 & WP=$!
	n=0; until pactl list short sinks 2>/dev/null | grep -q 'input.loopback.sink.role.multimedia'; do
		sleep 0.1; n=$((n+1)); [ $n -gt 100 ] && return 1
	done
	# Only ever this session's server.
	case $(LC_ALL=C pactl info | sed -n 's/^Server String: //p') in
	"$T"/*) ;; *) echo "replug: pactl does not talk to the private server"; exit 2 ;;
	esac
	MUSIC=; CALL=
}

stop() {
	kill $MUSIC $CALL $WP $PP $PW 2>/dev/null
	wait $MUSIC $CALL $WP $PP $PW 2>/dev/null
	if [ "$fail" = 0 ] && [ -z "${KEEP:-}" ] && [ -n "${T:-}" ]; then rm -rf "$T"; fi
	MUSIC=; CALL=; WP=; PP=; PW=; T=
}
MUSIC=; CALL=; WP=; PP=; PW=; T=
trap 'stop' EXIT
trap 'exit 2' INT TERM

plug() {
	pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1
		media.class=Audio/Sink object.linger=true audio.position=[ FL FR ]
		priority.session=$2 priority.driver=$2 }" >/dev/null
}
unplug() {
	id=$(pw-cli ls Node | awk -v n="node.name = \"$1\"" '$1 == "id" { id = $2 } index($0, n) { sub(",", "", id); print id }')
	pw-cli destroy "$id" >/dev/null
}
# play NAME [SINK] [ROLE]: zeros, as a pulse client named NAME
play() {
	pacat -p --raw --client-name="$1" --stream-name="$1" --property=media.role="${3:-music}" \
		${2:+-d "$2"} < /dev/zero > /dev/null 2>&1 &
	LAST=$!
}

# Where a stream's sound ends: its sink, or the one its role loopback plays to.
end_of() {
	pw-link -l | awk '/^[^ |]/ { src = $1 } /\|->/ { print src, $2 }' | sed 's/:[^ ]*//g' |
	awk -v s="$1" '
		{ to[$1] = $2 }
		END {
			t = to[s]
			if (t ~ /^input\.loopback\.sink\.role\./) { sub(/^input/, "output", t); t = to[t] }
			print t
		}'
}
# expect WHAT STREAM SINK: within 5 s
expect() {
	n=0
	while [ "$(end_of "$2")" != "$3" ]; do
		sleep 0.1; n=$((n+1))
		if [ $n -gt 50 ]; then
			echo "FAIL  $CASE: $1: $2 ends on '$(end_of "$2")', not $3 (logs: $T)"
			fail=1; return 1
		fi
	done
}
pass() { echo "ok    $CASE"; }

# --- the cases ---

CASE="the music follows the DAC out and back"
start && plug $PHONE 1000 && plug $DAC 1109 || { echo "replug: no session"; exit 2; }
play ryugin; MUSIC=$LAST
expect playing ryugin $DAC && { unplug $DAC; expect unplugged ryugin $PHONE; } &&
{ plug $DAC 1109; expect replugged ryugin $DAC; } && pass
# The option the call policy reads: declared, off, kept when saved.
if wpctl settings tenrai.call.usb-headset-mic 2>/dev/null | grep -q 'Value: false' &&
	wpctl settings --save tenrai.call.usb-headset-mic true >/dev/null 2>&1 &&
	wpctl settings tenrai.call.usb-headset-mic 2>/dev/null | grep -q 'Value: true'; then
	echo "ok    the setting tenrai.call.usb-headset-mic: off, then saved on"
else
	echo "FAIL  the setting tenrai.call.usb-headset-mic: $(wpctl settings tenrai.call.usb-headset-mic 2>&1 | tr '\n' ' ')"
	fail=1
fi
stop

CASE="a stream the app pinned to the DAC (pulsesink device=) comes back"
start && plug $PHONE 1000 && plug $DAC 1109
play ryugin $DAC; MUSIC=$LAST
expect playing ryugin $DAC && { unplug $DAC; expect unplugged ryugin $PHONE; } &&
{ plug $DAC 1109; expect replugged ryugin $DAC; } && pass
stop

CASE="the next song, pinned to the phone after the unplug, comes back"
start && plug $PHONE 1000 && plug $DAC 1109
play ryugin; MUSIC=$LAST
expect playing ryugin $DAC && { unplug $DAC; expect unplugged ryugin $PHONE; } &&
{ kill $MUSIC; play ryugin $PHONE; MUSIC=$LAST; expect "next song" ryugin $PHONE; } &&
{ plug $DAC 1109; expect replugged ryugin $DAC; } && pass
stop

CASE="unplug, a call, replug after it"
start && plug $PHONE 1000 && plug $DAC 1109
play ryugin; MUSIC=$LAST
expect playing ryugin $DAC && { unplug $DAC; expect unplugged ryugin $PHONE; } &&
{ play call "" phone; CALL=$LAST; expect "the call" call $PHONE; } &&
{ kill $CALL; CALL=; expect "after the call" ryugin $PHONE; } &&
{ plug $DAC 1109; expect replugged ryugin $DAC; } && pass
stop

CASE="unplug, a call, replug during it"
start && plug $PHONE 1000 && plug $DAC 1109
play ryugin; MUSIC=$LAST
expect playing ryugin $DAC && { unplug $DAC; expect unplugged ryugin $PHONE; } &&
{ play call "" phone; CALL=$LAST; expect "the call" call $PHONE; } &&
{ plug $DAC 1109; expect "replugged in the call" call $DAC; } &&
{ kill $CALL; CALL=; expect "after the call" ryugin $DAC; } && pass
stop

CASE="control: a stream pinned to the phone while the DAC is in stays on the phone"
start && plug $PHONE 1000 && plug $DAC 1109
play ryugin $PHONE; MUSIC=$LAST
expect "pinned" ryugin $PHONE && sleep 1 && expect "still pinned" ryugin $PHONE && pass
stop

exit $fail
