#!/bin/sh
# Tenrai test: PulseAudio off, PipeWire + WirePlumber play (speaker, mic or bt), PulseAudio on.
cd "$HOME/tenrai-dl" || exit 1
MODE=$1
[ "$MODE" = bt ] && { WP_PROFILE=tenrai-bt; WATCHDOG=${WATCHDOG:-120}; }
[ "$MODE" = unplug ] && { WP_PROFILE=tenrai-usb; WATCHDOG=${WATCHDOG:-60}; }
[ "$MODE" = usbkeys ] && { WP_PROFILE=tenrai-usb; WATCHDOG=${WATCHDOG:-45}; }
[ "$MODE" = usb ] && { WP_PROFILE=tenrai-usb; WATCHDOG=${WATCHDOG:-30}; }
[ "$MODE" = keys ] && WATCHDOG=${WATCHDOG:-60}
[ "$MODE" = pause ] && WATCHDOG=${WATCHDOG:-90}
[ "$MODE" = route ] && WATCHDOG=${WATCHDOG:-100}
[ "$MODE" = levels ] && WATCHDOG=${WATCHDOG:-40}
[ "$MODE" = sounds ] && WATCHDOG=${WATCHDOG:-60}
[ "$MODE" = keepalive ] && WATCHDOG=${WATCHDOG:-220}
[ "$MODE" = chip ] && WATCHDOG=${WATCHDOG:-180}
[ "$MODE" = hal ] && { WATCHDOG=${WATCHDOG:-150}; export SIM_LOG=$HOME/tenrai-dl/hal.log; : > "$SIM_LOG"; REC=$HOME/tenrai-dl/halrec.so; }
[ "$MODE" = voip ] && WATCHDOG=${WATCHDOG:-40}
[ "$MODE" = voip ] && [ "$3" = bt ] && { BTTEST=1; WATCHDOG=${WATCHDOG:-70}; }
mkdir -p spa/droid lib && cp libspa-droid.so spa/droid/ && cp libwireplumber-module-sailfish.so lib/
export WIREPLUMBER_MODULE_DIR=$HOME/tenrai-dl/lib:/usr/lib64/wireplumber-0.5
T=$(mktemp -d)
export XDG_RUNTIME_DIR=$T XDG_STATE_HOME=$T/state XDG_CONFIG_HOME=$HOME/tenrai-dl/cfg
# The plugin under test first: the installed one has the same name.
export SPA_PLUGIN_DIR=$HOME/tenrai-dl/spa:/usr/lib64/spa-0.2
export XDG_DATA_HOME=$HOME/tenrai-dl/data
# As Jolla's pulseaudio.service: the vendor namespace lets the HAL find libaudiohal.
export HYBRIS_USE_VENDOR_NAMESPACE=yes LD_BIND_NOW=1
export DBUS_SESSION_BUS_ADDRESS=${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/dbus/user_bus_socket}
D=/org/bluez/hci1/dev_97_6A_D5_01_7B_5B
bt_reconnect() {
	busctl --system call org.bluez $D org.bluez.Device1 Disconnect; sleep 3
	busctl --system call org.bluez $D org.bluez.Device1 Connect; sleep 4
}
bt_volume() {
	TR=$(busctl --system tree org.bluez --list | grep "^$D/.*fd[0-9]*$" | head -1)
	busctl --system get-property org.bluez "$TR" org.bluez.MediaTransport1 Volume | cut -d" " -f2
}
cleanup() {
  pkill -P $$ 2>/dev/null; kill $WD $CAT $WP $PW 2>/dev/null; sleep 1
  XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user unmask --runtime pulseaudio
  XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user start tenrai-pipewire tenrai-wireplumber
  XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user start pulseaudio
  # ngfd hands its levels over only when it starts: give them back to PulseAudio.
  case $MODE in levels|sounds) XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user restart ngfd;; esac
  { [ "$MODE" = bt ] || [ -n "$BTTEST" ] || [ -n "$HEADSET" ]; } && { sleep 3; bt_reconnect; }
  echo "pulseaudio: $(XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user is-active pulseaudio)"
}
HEADSET=
case $MODE in hal|chip) busctl --system get-property org.bluez $D org.bluez.Device1 Connected 2>/dev/null | grep -q true && HEADSET=1 ;; esac
trap cleanup EXIT
trap "exit 1" INT TERM   # or it goes on after the cleanup
# Masked until the end: an alarm starts the user session again, and with it PulseAudio.
XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user mask --runtime pulseaudio
XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user stop pulseaudio tenrai-wireplumber tenrai-pipewire; sleep 1
# The AIDL HAL serves one client: restart it, as pulseaudio.service does.
setprop ctl.stop vendor.audio-hal-aidl; setprop ctl.start vendor.audio-hal-aidl; sleep 1
( sleep ${WATCHDOG:-30} > /dev/null 2>&1; echo "watchdog: stop"; kill $$ ) & WD=$!
PIPEWIRE_DEBUG=3 LD_PRELOAD=$REC pipewire > pw.log 2>&1 & PW=$!
sleep 1.5
WIREPLUMBER_DEBUG=2,m-sailfish:5,s-tenrai:4 LD_PRELOAD=$REC wireplumber ${WP_PROFILE:+-p $WP_PROFILE} > wp.log 2>&1 & WP=$!
sleep 2.5
if [ "$1" = bt ]; then
	# The A2DP link moves to PipeWire; then PipeWire sets the volume and we read it back from bluez.
	bt_reconnect
	for _ in 1 2 3 4 5 6 7 8 9 10; do BT=$(wpctl status | sed -n '/Sinks:/,/Sources:/p' | sed -n 's/^[ │*]*\([0-9]*\)\. .*Q\.1513.*/\1/p' | head -1); [ -n "$BT" ] && break; sleep 1; done
	echo "bluetooth sink: ${BT:-none}"; wpctl status | sed -n '/Sinks:/,/Sources:/p'
	pw-cat -p --volume 0.5 song.flac & CAT=$!
	sleep 4; pw-link -l | grep -A1 bluez
	for v in 0.2 0.4 0.6; do  # never full: absolute volume drives the headphones' own amplifier
		wpctl set-volume "$BT" $v; sleep 5
		echo "set $v -> bluez Volume $(bt_volume) / 127"
	done
	# The cue: the music drops to quiet; then the volume buttons for 24 s.
	wpctl set-volume "$BT" 0.2
	echo "now: the volume buttons on the headphones (24 s)"
	for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 2; echo "PipeWire $(wpctl get-volume "$BT") | bluez $(bt_volume)"; done
	kill $CAT; sleep 1
elif [ "$1" = keys ]; then
	# The volume bar: lipstick finds the module as it found PulseAudio. Step 4 first (quiet).
	A=unix:path=$T/pulse/dbus-socket
	P="/com/meego/mainvolume2 org.freedesktop.DBus.Properties"
	step() { dbus-send --peer=$A --print-reply $P.Get string:com.Meego.MainVolume2 string:CurrentStep | sed -n 's/.*uint32 //p'; }
	dbus-send --peer=$A --print-reply $P.Set string:com.Meego.MainVolume2 string:CurrentStep variant:uint32:4 >/dev/null
	echo "step $(step) of $(dbus-send --peer=$A --print-reply $P.Get string:com.Meego.MainVolume2 string:StepCount | sed -n 's/.*uint32 //p') -> $(wpctl get-volume @DEFAULT_AUDIO_SINK@)"
	pw-cat -p song.flac & CAT=$!
	echo "now: the volume keys on the phone (30 s)"
	for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do sleep 2; echo "step $(step) | $(wpctl get-volume @DEFAULT_AUDIO_SINK@)"; done
	kill $CAT; sleep 1
elif [ "$1" = ohm ]; then
	# Silent (zeros, never a song): the module registers with ohmd and gets the policy state back;
	# muted streams, a plain one, then an alarm and a ringtone, go into their
	# groups; ohmd's limits land on the plain one.
	sleep 6
	pw-cat -p --raw --volume 0.5 --format s16 --rate 48000 --channels 2 - < /dev/zero & CAT=$!
	sleep 1; ID=$(sed -n 's/.*stream \([0-9]*\) .*: othermedia$/\1/p' wp.log | tail -1)
	limit() { echo "othermedia stream $ID, volume factor $(pw-cli e "$ID" Props | grep -A1 "Props:volume " | sed -n 's/.*Float //p')"; }
	for e in alarm-clock-elapsed phone-incoming-call; do
		pw-cat -p --raw --format s16 --rate 48000 --channels 2 -P "{ event.id = \"$e\" }" - < /dev/zero & A=$!
		sleep 3; limit; kill $A; sleep 2
	done
	limit; kill $CAT; sleep 1
	for p in CallState MediaState; do
		echo "$p: $(dbus-send --peer=unix:path=$T/pulse/dbus-socket --print-reply /com/meego/mainvolume2 org.freedesktop.DBus.Properties.Get string:com.Meego.MainVolume2 string:$p | sed -n 's/.*string "\(.*\)"/\1/p')"
	done
	grep -E "m-sailfish.*(ohmd|context|route|cork|call|media|Bluetooth|stream|limit)" wp.log | grep -v uncorked | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //' | head -40
elif [ "$1" = pause ]; then
	# Quiet music in the Jolla Media Player (through pipewire-pulse), then a real alarm:
	# does ohmd's resource policy make the player pause itself?
	pipewire-pulse > pp.log 2>&1 &
	sleep 2; wpctl set-volume @DEFAULT_AUDIO_SINK@ 0.3
	# Sailjail lets the player read Downloads only; the copy goes after the test.
	F=$HOME/Downloads/tenrai-test.$(echo "${SONG:-song.flac}" | sed "s/.*\\.//"); cp "${SONG:-song.flac}" "$F"
	# As the home screen opens a file: D-Bus starts the player in the user's session.
	# A file sent while it starts is lost: wake it first.
	dbus-send --session --print-reply --dest=com.jolla.mediaplayer /com/jolla/mediaplayer/ui org.freedesktop.DBus.Peer.Ping >/dev/null; sleep 3
	dbus-send --session --print-reply --dest=com.jolla.mediaplayer /com/jolla/mediaplayer/ui com.jolla.mediaplayer.ui.openUrl array:string:"file://$F" >/dev/null
	status() { M=$(busctl --user list 2>/dev/null | grep -o "org.mpris.MediaPlayer2.jolla-mediaplayer[^ ]*" | head -1)
		dbus-send --print-reply --dest=$M /org/mpris/MediaPlayer2 org.freedesktop.DBus.Properties.Get string:org.mpris.MediaPlayer2.Player string:PlaybackStatus 2>/dev/null | sed -n 's/.*string "\(.*\)"/\1/p'; }
	sleep 8; echo "player: $(status)"
	[ -z "$NOALARM" ] && { timedclient-qt5 -e'APPLICATION=nemoalarms;TITLE=Tenrai;type=countdown;alarm;reminder;ticker=10'; echo "alarm in 10 s: dismiss it on the screen"; }
	for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28; do sleep 2; echo "$(date +%T) player: $(status) | pulseaudio: $(XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user is-active pulseaudio)"; done
	pkill -f /usr/bin/jolla-mediaplayer; rm -f "$F"
	grep -E "m-sailfish.*(ohmd|cork|media|stream|limit)" wp.log | grep -v uncorked | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //' | head -30
elif [ "$1" = voip ]; then
	# Silent (zeros): an app's call. A stream with the role Communication must
	# take the card to "communication" (the HAL's VoIP mode) on the earpiece, the
	# microphone to the source "voice communication", the music's role node must
	# be corked; after the call, back to "default" on the speaker.
	# "voip appsupport": an Android App Support call keeps the HAL in "default".
	C=$(pw-cli ls Device | awk '/^	id /{id=$2} /device.api = "droid-hal"/{print id+0; exit}')
	card() { echo "$(pw-cli e "$C" Profile | grep -m1 -o 'String "[^"]*"') |$(pw-cli e "$C" Route | grep -o 'String "[a-z]*-[a-z_]*"' | sort -u | tr '\n' ' ')"; }
	mode() { pw-metadata -n tenrai 0 mode 2>/dev/null | sed -n "s/.*value:'\([^']*\)'.*/\1/p"; }
	z() { exec pw-cat --raw --format s16 --rate 48000 --channels "$2" -P "{ media.role = \"$1\" }" "$3" - ; }
	sleep 3; echo "before: $(card) | mode $(mode)"
	# What module-sailfish hands the policy: the call and the jack must be there.
	echo "metadata: $(pw-metadata -n tenrai 0 2>/dev/null | sed -n "s/.*key:'\([^']*\)' value:'\([^']*\)'.*/\1=\2/p" | tr '\n' ' ')"
	if [ "$2" = appsupport ]; then
		# The bridge's record-voice capture + a music downlink, both appsupportaudio.
		# The HAL stays "default" (NORMAL) so Android opens the media downlink the
		# bridge carries to SCO; mode voip. Native VoIP (below) keeps communication.
		# "bt": the headset joins after the call started, to catch the route race.
		[ -n "$BTTEST" ] && { busctl --system call org.bluez $D org.bluez.Device1 Disconnect; sleep 3; }
		pw-cat --raw --format s16 --rate 48000 --channels 2 -p \
			-P '{ application.process.binary = "appsupportaudio", node.name = "AppSupport", media.name = "music", media.role = "Multimedia" }' - < /dev/zero & M=$!
		sleep 2
		pw-cat --raw --format s16 --rate 48000 --channels 1 -r \
			-P '{ application.process.binary = "appsupportaudio", node.name = "AppSupport", media.name = "record-voice", media.role = "Communication" }' - > /dev/null & REC=$!
		sleep 4; echo "in the call: $(card) | mode $(mode)  (default wanted, not communication)"
		# The headset's profile change must re-select the routes to SCO: the HAL
		# stays default, so nothing else re-runs route selection after the first pick.
		[ -n "$BTTEST" ] && { busctl --system call org.bluez $D org.bluez.Device1 Connect; sleep 7; echo "BT up: $(card) | mode $(mode)  (bluetooth_sco out + sco_headset mic wanted, default kept)"; }
		pw-link -l | grep -E "loopback.sink.role.(communication|multimedia)" | head -6
		kill $REC; sleep 4; echo "after: $(card) | mode $(mode)"
		kill $M; sleep 1
		grep -E "tenrai: |policy: " wp.log | sed 's/.*\] //' | tail -12
	else
		z Multimedia 2 -p < /dev/zero & M=$!
		sleep 2
		z Communication 1 -p < /dev/zero & CAT=$!
		z Communication 1 -r > /dev/null & REC=$!
		sleep 4; echo "in the call: $(card) | mode $(mode)"
		pw-link -l | grep -E "loopback.sink.role.(communication|multimedia)" | head -6
		# The app's speaker button (a port set through pulse) wins in its call.
		PIPEWIRE_DEBUG=3 pipewire-pulse > pp.log 2>&1 & sleep 2
		PULSE_SERVER=unix:/run/user/$(id -u)/pulse/native pactl info | grep -E "Server Name|Default Sink"
		PULSE_SERVER=unix:/run/user/$(id -u)/pulse/native pactl set-sink-port droid-sink output-speaker; sleep 3
		echo "app's route: $(card) (output-speaker wanted)"
		kill $CAT $REC; sleep 4; echo "after: $(card) | mode $(mode)"
		kill $M; sleep 1
		grep -E "voice communication|audio source" pw.log | tail -4
		grep -E "tenrai: |policy: |pausing|playing" wp.log | sed 's/.*\] //' | tail -12
	fi
elif [ "$1" = hal ]; then
	# Silent (zeros), for phone-sim/halrec.sh: every mode and route a phone call,
	# an app's call and the jack ask for, set through the policy's own metadata.
	# "pcm": what the kernel has open then, so what the chip was really told to run.
	pcm() {
		echo "$(cut -d' ' -f1 /proc/uptime)0 pcm $(for f in /proc/asound/card0/pcm*/sub0; do
			s=$(sed -n 's/^state: //p' "$f/status" 2>/dev/null); [ -n "$s" ] || continue
			h=$(sed -n 's/^\(rate\|period_size\|buffer_size\): \([0-9]*\).*/\2/p' "$f/hw_params" | paste -sd/)
			echo "$(sed -n 's/^id: \([^ ]*\).*/\1/p; s/^stream: \(.\).*/\1/p' "$f/info" | paste -sd:)=$s,$h"
		done | tr '\n' ' ')" >> "$SIM_LOG"
	}
	step() { pcm; sleep 1; echo "$(cut -d' ' -f1 /proc/uptime)0 step $1" >> "$SIM_LOG"; }
	# Qualcomm: the modem's word, by the way tenrai-ril.service's helper takes.
	modem() {
		grep -q IQcRilAudio /vendor/etc/vintf/manifest.xml || return 0
		step "modem-$1"
		dbus-send --peer="unix:path=$T/pulse/dbus-socket" --print-reply /org/sailfishos/audiosystempassthrough \
			org.SailfishOS.AudioSystemPassthrough.set_parameters string:"vsid=297816064;call_state=$1" > /dev/null
		sleep 3
	}
	mute() { pw-cli s "$(pw-cli ls Node | awk '/^\tid /{id=$2} /"droid-sink"/{print id+0; exit}')" \
		Props "{ params = [ \"droid.uplink-mute\" \"$1\" ] }" > /dev/null; sleep 1; }
	say() { pw-metadata -n tenrai 0 "$1" "$2" > /dev/null; }
	z() { exec pw-cat --raw --format s16 --rate 48000 --channels "$2" -P "{ media.role = \"$1\" }" "$3" - ; }
	mic() { z Multimedia 1 -r > /dev/null & R=$!; sleep 3; kill $R; }
	step music; z Multimedia 2 -p < /dev/zero & CAT=$!
	sleep 4; step microphone; mic
	step headphones; say jack headphone; sleep 3; say jack none; sleep 2
	step app-call; z Communication 1 -p < /dev/zero & A=$!
	z Communication 1 -r > /dev/null & R=$!
	sleep 5; kill $A $R; sleep 3
	# The microphone opened in the call: is it sound, at the right speed, from one or two?
	# Counted as it comes, nothing is kept.
	step app-call-first; z Communication 1 -p < /dev/zero & A=$!
	sleep 3; step app-call-microphone
	pw-cat -r --raw --format s16 --rate 48000 --channels 2 -P '{ media.role = "Communication" }' - 2> /dev/null | python3 -c '
import array, os, time
os.read(0, 4096); a = b""; t = time.monotonic()
while time.monotonic() - t < 3: a += os.read(0, 65536)
s = array.array("h", a[:len(a) // 4 * 4])
print("the microphone in an app call: %d frames a second, %s, %s" % (
    len(s) / 2 / 3, "sound" if any(s) else "SILENT", "one on both channels" if s[::2] == s[1::2] else "two"))'
	pkill -P $A; kill $A; sleep 3
	# A call on the low-latency output (xmatic), beside the music's: both must be on the
	# earpiece, then on the speaker, also when the primary output is closed by then.
	if pw-cli ls Node | grep -q '"droid-fast-sink"'; then
		step app-call-fast
		pw-cat -p --raw --format s16 --rate 48000 --channels 2 --target droid-fast-sink \
			-P '{ media.role = "Communication" }' - < /dev/zero & A=$!
		sleep 9
		step app-call-fast-speaker
		C=$(pw-cli ls Device | awk '/^	id /{id=$2} /device.api = "droid-hal"/{print id+0; exit}')
		I=$(pw-cli e "$C" EnumRoute | awk '/Int /{i=$2} /"output-speaker"/{print i; exit}')
		pw-cli s "$C" Route "{ index = $I, device = 0, save = true }" > /dev/null
		sleep 4; kill $A; sleep 3
	fi
	step phone-call; say call.route earpieceforcall; say call cellular; sleep 4
	modem 2; step mute; mute on; mute off
	step phone-call-speaker; say call.route ihfforcall; sleep 3
	step phone-call-bluetooth; say call.route bthfpforcall; sleep 3
	modem 1; step phone-call-over; say call none; sleep 3
	step microphone-again; mic
	step quiet; kill $CAT; sleep 7
elif [ "$1" = chip ]; then
	# A tone of 19 kHz at -12 dBFS, too high to be heard, for phone-sim/chip.sh: what the
	# chip switches on for each output, and whether the phone's own microphone hears it.
	# The recordings stay on the phone and go at once: only the tone's level is told.
	F=19000 A=unix:path=$T/pulse/dbus-socket
	say() { pw-metadata -n tenrai 0 "$1" "$2" > /dev/null; }
	vol() { dbus-send --peer="$A" --print-reply /com/meego/mainvolume2 org.freedesktop.DBus.Properties.Set \
		string:com.Meego.MainVolume2 string:CurrentStep variant:uint32:"$1" > /dev/null; sleep 1; }
	tone() { python3 chip.py tone $F 200 | pw-cat -p --raw --format s16 --rate 48000 --channels 2 -P "{ media.role = \"$1\" }" - ; }
	mic() { exec pw-cat -r --raw --format s16 --rate 48000 --channels 1 -P "$1" "$2"; }
	changed() { diff -U0 "$T/idle" "$T/now" | sed -n '/^+++/d; s/^+/   /p'; }
	shot() {
		python3 chip.py mixer > "$T/now"
		mic '{ media.role = "Multimedia" }' "$T/rec" & R=$!
		sleep 3; kill $R; wait $R 2>/dev/null
		echo "== $1: $(python3 chip.py level "$T/rec" $F)"; rm -f "$T/rec"
		changed
	}
	python3 chip.py mixer > "$T/idle"
	shot "nothing plays"
	tone Multimedia & CAT=$!
	sleep 3; for s in 11 8 6 3 0 11; do vol $s; shot "speaker, step $s"; done
	say jack headphone; sleep 2; vol 11; shot "headphones, none plugged in"
	say jack none; sleep 2
	mic '{ application.process.binary = "appsupportaudio", media.name = "record-voice", media.role = "Communication" }' /dev/null & M=$!
	sleep 4; vol 9; vol 5; shot "an Android call: earpiece"
	kill $M; sleep 4; shot "speaker again"
	tone Communication & M=$!
	sleep 4; shot "an app's call: earpiece"
	pkill -P $M; kill $M; sleep 5
	say call.route earpieceforcall; say call cellular; sleep 3; shot "a phone call's mode: earpiece"
	say call.route ihfforcall; sleep 2; shot "a phone call's mode: speaker"
	say call none; sleep 4; shot "speaker after the call"
	pkill -P $CAT; kill $CAT; sleep 7
	python3 chip.py mixer > "$T/now"; echo "== the end: $(changed | grep -c .) changed from the start"
elif [ "$1" = route ]; then
	# Silent: ohmd's routes land on the droid card (profile, active routes); with CALL=1
	# a phone call within 60 s should move them to the earpiece and back; with JACK=1
	# headphones plugged in within 30 s should take the sound.
	C=$(pw-cli ls Device | awk '/^\tid /{id=$2} /device.api = "droid-hal"/{print id+0; exit}')
	card() { echo "$(pw-cli e "$C" Profile | grep -m1 -o 'String "[^"]*"') |$(pw-cli e "$C" Route | grep -o 'String "[a-z]*-[a-z_]*"' | sort -u | tr '\n' ' ')"; }
	sleep 3; echo "card $C: $(card)"
	[ -n "$DUMP" ] && for p in EnumRoute Route EnumProfile; do echo "$p:"; pw-cli e "$C" $p | grep -E "(index|name|device|available)\b" -A1 | grep -oE "(Int|String|Id) .*" | paste -sd" " | sed "s/Int \([0-9]*\) String/\n  \1/g"; done
	# HIDL=1: Android's audio passthrough helper runs too and logs what it gets.
	[ -n "$HIDL" ] && { HYBRIS_USE_VENDOR_NAMESPACE=yes /usr/libexec/audiosystem-passthrough/audiosystem-passthrough \
		-v -t af -i 18 -a unix:path=$T/pulse/dbus-socket > hidl.log 2>&1 & H=$!; }
	[ -n "$CALL" ] && { echo "now: call the phone, answer, speaker on and off, hang up (60 s)"
		for _ in $(seq 20); do sleep 3; echo "$(date +%T) $(card)"; done; }
	[ -n "$JACK" ] && { echo "now: plug the headphones in, wait, pull them out (30 s)"
		for _ in $(seq 10); do sleep 3; echo "$(date +%T) $(card)"; done; }
	[ -n "$HIDL" ] && { kill $H; echo "--- passthrough:"; tail -40 hidl.log; }
	grep -E "m-sailfish.*(route|card|call|steps|jack)" wp.log | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //' | head -40
elif [ "$1" = levels ]; then
	# Silent: ngfd, restarted, hands its levels to the module; zeros played as
	# the ringtone get the ringtone's level.
	pipewire-pulse > pp.log 2>&1 &
	XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user restart ngfd; sleep 6
	E=$(dbus-send --peer=unix:path=$T/pulse/dbus-socket --print-reply /org/pulseaudio/stream_restore1 \
		org.PulseAudio.Ext.StreamRestore1.GetEntryByName string:x-ringtone-volume | sed -n 's/.*object path "\(.*\)"/\1/p')
	echo "ringtone entry: $E"
	PULSE_SERVER=unix:/run/user/$(id -u)/pulse/native paplay --raw --client-name=tenrai-levels \
		--property=module-stream-restore.id=x-ringtone-volume /dev/zero & CAT=$!
	sleep 2; N=$(pw-cli ls Node | awk '/^\tid /{id=$2} /tenrai-levels/{print id+0; exit}')
	echo "stream $N: $(wpctl get-volume "$N")"
	kill $CAT; sleep 1
	grep -E "m-sailfish.*(level|stream [0-9]+:|keepalive)" wp.log | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //' | head -30
elif [ "$1" = keepalive ]; then
	# Silent: zeros play 2 min with the screen off, the phone must not suspend;
	# then 1 min with nothing playing, where it may.
	suspends() { cat /sys/power/suspend_stats/success; }
	pw-cat -p --raw --format s16 --rate 48000 --channels 2 - < /dev/zero & CAT=$!
	sleep 2; dbus-send --system --type=method_call --dest=com.nokia.mce /com/nokia/mce/request \
		com.nokia.mce.request.req_display_state_off
	S=$(suspends); sleep 120; echo "suspends while playing: $(($(suspends) - S))"
	kill $CAT; S=$(suspends); sleep 60; echo "suspends after: $(($(suspends) - S))"
	grep -E "m-sailfish.*keepalive" wp.log | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //'
elif [ "$1" = sounds ]; then
	# Audible, on the speaker at the phone's own levels: the ringtone 5 s, a
	# message tone, three dial tones.
	pipewire-pulse > pp.log 2>&1 &
	XDG_RUNTIME_DIR=/run/user/$(id -u) systemctl --user restart ngfd; sleep 6
	# One connection: ngfd stops an event when its client goes away.
	python3 - <<'PY'
import time
from gi.repository import Gio, GLib
bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
def ngf(method, args, kind):
    r = bus.call_sync("com.nokia.NonGraphicFeedback1.Backend", "/com/nokia/NonGraphicFeedback1",
        "com.nokia.NonGraphicFeedback1", method, GLib.Variant(kind, args), None, 0, -1)
    return r.unpack()[0] if r and r.n_children() else None
def play(event, props={}, secs=1.0):
    print(event, flush=True)
    i = ngf("Play", (event, props), "(sa{sv})")
    time.sleep(secs)
    try: ngf("Stop", (i,), "(u)")
    except GLib.Error: pass  # a short tone is over already
play("ringtone", secs=5); time.sleep(2)
play("sms_exists", secs=4)  # "sms" itself only vibrates
for d in (1, 2, 3):
    play("dtmf", {"tonegen.value": GLib.Variant("u", d)}, 0.3); time.sleep(0.3)
PY
	sleep 1
	grep -E "m-sailfish.*(stream [0-9]+|limit cstone)" wp.log | sed 's/.*module-sailfish.c:[0-9]*:[a-z_]*: <[^>]*> //' | head -20
	grep -i -E "error|warn" pp.log | tail -5
elif [ "$1" = usb ]; then
	# Silent: which cards and sinks exist with the USB headset plugged in.
	wpctl status | sed -n '/Devices:/,/Streams:/p'; pw-dump | grep -o '"device.name": "[^"]*"' | sort -u
	[ "$2" = play ] && { pw-cat -p --volume 0.3 /usr/share/sounds/jolla-ringtones/stereo/jolla-messagetone.ogg & CAT=$!; sleep 1.5; pw-link -l | grep -v -i midi; wait $CAT; echo "pw-cat exit $?"; }
elif [ "$1" = unplug ]; then
	# Silent (zeros): pull the USB cable in the next 40 s; ohmd must go back to ihf.
	head -c 7680000 /dev/zero | pw-cat -p --raw --format s16 --rate 48000 --channels 2 - & CAT=$!
	sleep 2; echo "stream on: $(pw-link -l | grep -c alsa_output) links"; echo "READY: unplug now"
	for _ in $(seq 40); do pw-link -l | grep -q alsa_output || break; sleep 1; done
	sleep 3; echo "after unplug:"; wpctl status | sed -n '/Sinks:/,/Sources:/p'; pw-link -l | grep -E "pw-cat|droid" | head
	grep -E "USB audio|route sink|route (ihf|usb)" wp.log | tail -6; kill $CAT 2>/dev/null
elif [ "$1" = usbkeys ]; then
	# Silent (zeros): the volume steps and the microphone of the USB headset. Speak from the "SPEAK" line for 5 s.
	A=unix:path=$T/pulse/dbus-socket
	P="/com/meego/mainvolume2 org.freedesktop.DBus.Properties"
	getp() { dbus-send --peer=$A --print-reply $P.Get string:com.Meego.MainVolume2 string:$1 | sed -n 's/.*uint32 //p'; }
	head -c 7680000 /dev/zero | pw-cat -p --raw --format s16 --rate 48000 --channels 2 - & CAT=$!
	sleep 3; echo "steps: $(getp StepCount)"
	for n in 4 8 12; do
		dbus-send --peer=$A --print-reply $P.Set string:com.Meego.MainVolume2 string:CurrentStep variant:uint32:$n >/dev/null
		sleep 1; echo "set step $n -> step $(getp CurrentStep) | $(wpctl get-volume @DEFAULT_AUDIO_SINK@)"
	done
	echo "source: $(wpctl inspect @DEFAULT_AUDIO_SOURCE@ | grep -m1 node.name) $(wpctl get-volume @DEFAULT_AUDIO_SOURCE@)"; echo "SPEAK"; pw-record --raw --format s16 --rate 48000 --channels 1 mic.raw & REC=$!
	sleep 8; kill -INT $REC; wait $REC 2>/dev/null; kill $CAT
	echo "mic peak: $(od -An -v -t d2 -w2 mic.raw | awk '{v=$1<0?-$1:$1; if(v>m)m=v} END{print m+0}') of 32767"
elif [ "$1" = mic ]; then
	# Speak after the beep: 4 s from the microphone, then played back.
	pw-cat -p --volume 0.5 /usr/share/sounds/jolla-ambient/stereo/general_warning.wav 2>/dev/null
	pw-record --rate 48000 --channels 1 mic.wav & CAT=$!
	sleep 4; kill -INT $CAT; wait $CAT
	pw-cat -p mic.wav; echo "pw-cat exit $?"
else
	pw-cat -p --volume 0.5 "${1:-/usr/share/sounds/jolla-ringtones/stereo/jolla-messagetone.ogg}" & CAT=$!
	sleep 1; pw-link -l
	wait $CAT; echo "pw-cat exit $?"
fi
echo "--- pipewire:"; grep -E "^\[E\]|^\[W\]|droid" pw.log | tail -20
echo "--- wireplumber:"; grep -v "^$" wp.log | tail -25
