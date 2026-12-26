#!/bin/sh
# test/alarm.sh: alarms and ringtones must ring on the phone's own sink even
# when a USB DAC or Bluetooth headphones are the default (PR #1, the config
# part). The report: media at 0 % silenced the alarm too, because every role
# loopback played into the default sink. Here the alarm, ringtone and emergency
# loopbacks must target droid-sink, and the PulseAudio event ids Sailfish tags
# its streams with must become the Alarm and Ringtone roles.
# Same private session as test/replug.sh: two null sinks stand in for the phone
# (droid-sink) and the DAC; nothing of the PC's own sound is touched. The
# volume step itself (module-sailfish) needs the phone, it is not tested here.
# Needs pipewire, pipewire-pulse, wireplumber, pw-cli, pw-link, pactl, pacat,
# dbus-run-session.
set -u
cd "$(dirname "$0")/.." || exit 2
for t in pipewire pipewire-pulse wireplumber pw-cli pw-link pactl pacat dbus-run-session; do
	command -v $t >/dev/null 2>&1 || { echo "alarm: not run ($t missing)"; exit 2; }
done
[ -n "${ALARM_BUS:-}" ] || ALARM_BUS=1 exec dbus-run-session -- sh "$0" "$@"

PHONE=droid-sink
DAC=alsa_output.usb-Generic_USB-C_Dongle-00.analog-stereo
fail=0

# A private sound session in $T: pipewire, pipewire-pulse, wireplumber.
start() {
	T=$(mktemp -d "${TMPDIR:-/tmp}/tenrai-alarm.XXXXXX")
	# run/pulse at once: pactl and pipewire-pulse both make it, and the second to come fails.
	mkdir -p "$T/run/pulse" "$T/state" "$T/cfg/wireplumber/wireplumber.conf.d" \
		"$T/cfg/pipewire/pipewire-pulse.conf.d"
	cp dist/wireplumber/wireplumber.conf.d/40-tenrai.conf "$T/cfg/wireplumber/wireplumber.conf.d/"
	cp dist/pipewire/pipewire-pulse.conf.d/40-tenrai.conf "$T/cfg/pipewire/pipewire-pulse.conf.d/"
	cat > "$T/cfg/wireplumber/wireplumber.conf.d/50-alarm.conf" <<-EOF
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
	"$T"/*) ;; *) echo "alarm: pactl does not talk to the private server"; exit 2 ;;
	esac
	MUSIC=
}

stop() {
	kill $MUSIC $A $C $R $E $WP $PP $PW 2>/dev/null
	wait $MUSIC $A $C $R $E $WP $PP $PW 2>/dev/null
	if [ "$fail" = 0 ] && [ -z "${KEEP:-}" ] && [ -n "${T:-}" ]; then rm -rf "$T"; fi
	MUSIC=; A=; C=; R=; E=; WP=; PP=; PW=; T=
}
MUSIC=; A=; C=; R=; E=; WP=; PP=; PW=; T=
trap 'stop' EXIT
trap 'exit 2' INT TERM

plug() {
	pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1
		media.class=Audio/Sink object.linger=true audio.position=[ FL FR ]
		priority.session=$2 priority.driver=$2 }" >/dev/null
}
# play NAME [PROPERTY...]: zeros, as a pulse client named NAME
play() {
	name=$1; shift
	pacat -p --raw --client-name="$name" --stream-name="$name" "$@" \
		< /dev/zero > /dev/null 2>&1 &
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

CASE="alarms ring on the phone while the DAC is the default"
start && plug $PHONE 1000 && plug $DAC 1109 || { echo "alarm: no session"; exit 2; }
play music --property=media.role=music; MUSIC=$LAST
expect "the music on the DAC" music $DAC &&
{ play alarm --property=media.role=alarm; A=$LAST
  expect "the alarm on the phone" alarm $PHONE; } &&
{ play clock --property=event.id=alarm-clock-elapsed; C=$LAST
  expect "alarm-clock-elapsed on the phone" clock $PHONE; } &&
{ play ring --property=event.id=phone-incoming-call; R=$LAST
  expect "phone-incoming-call on the phone" ring $PHONE; } &&
{ play sos --property=media.role=Emergency; E=$LAST
  expect "the emergency on the phone" sos $PHONE; } && pass
stop

CASE="control: an untagged stream is multimedia, on the DAC"
start && plug $PHONE 1000 && plug $DAC 1109
play plain; MUSIC=$LAST
expect "untagged on the DAC" plain $DAC && sleep 1 && expect "still untagged" plain $DAC && pass
stop

exit $fail
