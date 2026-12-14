#!/bin/sh
# test/bt-switch.sh: tenrai-switch against a fake BlueZ and oFono (test/fakebluez.py)
# on a private D-Bus, with a fake systemctl: 20 switches, each must leave the
# headset with an A2DP transport, and the drop-in must match the server.
# No phone, no Bluetooth, no sound. Needs dbus-daemon, busctl and python dbus + gi.
set -u
T=$(mktemp -d "${TMPDIR:-/tmp}/tenrai-bt.XXXXXX")
trap 'kill $FAKE $BUS 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/home"

eval "$(dbus-daemon --session --fork --print-address=1 --print-pid=1 |
	{ read -r a; read -r p; echo "DBUS_SYSTEM_BUS_ADDRESS='$a' BUS=$p"; })"
export DBUS_SYSTEM_BUS_ADDRESS

# The fake sound server: stop takes its A2DP endpoint away, start brings it back
# after 300 ms (the real one registers it some time after the unit is up).
cat > "$T/bin/systemctl" <<'EOF'
#!/bin/sh
[ "$1" = --user ] && shift
ctl() { busctl --system call org.bluez /test test.Ctl "$@"; }
case $1 in
stop) ctl Stop ;;
start) ctl Start u 300 ;;
is-active) echo active ;;
esac
exit 0
EOF
chmod +x "$T/bin/systemctl"

fail=0
for MODE in ok busy; do
	export MODE FAKE_LOG="$T/fake-$MODE.log"
	: > "$FAKE_LOG"
	/usr/bin/python3 test/fakebluez.py > "$T/ready" 2>"$T/fake.err" &
	FAKE=$!
	n=0; until grep -q ready "$T/ready" 2>/dev/null; do
		sleep 0.1; n=$((n+1)); [ $n -gt 50 ] && { cat "$T/fake.err"; exit 2; }
	done
	ok=0
	for i in $(seq 10); do
		for m in pipewire pulseaudio; do
			out=$(HOME="$T/home" PATH="$T/bin:$PATH" sh "${SWITCH:-dist/tenrai-switch}" $m 2>&1)
			d="$T/home/.config/systemd/user/pulseaudio.service.d"
			if [ $m = pipewire ]; then [ -L "$d/90-tenrai.conf" ] && dropin=0 || dropin=1
			else [ ! -e "$d" ] && dropin=0 || dropin=1; fi
			if [ $dropin -eq 0 ] && echo "$out" | grep -q "reconnected: Q.1513 (A2DP)"; then
				ok=$((ok+1))
			else
				echo "$MODE: switch $i to $m failed:"; echo "$out" | sed 's/^/  /'
			fi
		done
	done
	kill $FAKE; wait $FAKE 2>/dev/null
	echo "bt-switch $MODE: $ok/20 switches with A2DP back ($(grep -c Disconnect "$FAKE_LOG") full reconnects)"
	[ $ok -eq 20 ] || fail=1
done
exit $fail
