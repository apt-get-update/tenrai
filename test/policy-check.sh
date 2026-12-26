#!/bin/sh
# test/policy-check.sh: dist/tenrai-policy-check with a fake rpm and a fake home screen
# (on a private D-Bus): who is told, and how often. Needs dbus-daemon, gdbus and python
# dbus + gi.
set -u
T=$(mktemp -d "${TMPDIR:-/tmp}/tenrai-policy.XXXXXX")
trap 'kill $FAKE $BUS 2>/dev/null; rm -rf "$T"' EXIT
FAKE=
eval "$(dbus-daemon --session --fork --print-address=1 --print-pid=1 |
	{ read -r a; read -r p; echo "DBUS_SESSION_BUS_ADDRESS='$a' BUS=$p"; })"
mkdir "$T/bin"
printf '#!/bin/sh\n[ -s "%s/release" ] && cat "%s/release"\n' "$T" "$T" > "$T/bin/rpm"
chmod +x "$T/bin/rpm"
export DBUS_SESSION_BUS_ADDRESS XDG_STATE_HOME="$T/state" PATH="$T/bin:$PATH"

# The home screen, up a second after the first check asks for it.
cat > "$T/screen.py" <<'PY'
import sys
import time
import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib


class Screen(dbus.service.Object):
    @dbus.service.method("org.freedesktop.Notifications", in_signature="susssasa{sv}i", out_signature="u")
    def Notify(self, app, old, icon, title, body, actions, hints, timeout):
        with open(sys.argv[1], "a", encoding="utf-8") as f:
            f.write("%s: %s %s\n" % (app, title, body))
        return 1


time.sleep(1)
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
screen = Screen(bus, "/org/freedesktop/Notifications")
name = dbus.service.BusName("org.freedesktop.Notifications", bus)
GLib.MainLoop().run()
PY
: > "$T/told"
/usr/bin/python3 "$T/screen.py" "$T/told" &
FAKE=$!

fail=0
# RELEASE TOLD WHAT: after a check on this release, so many notes in all
step() {
	echo "$1" > "$T/release"
	dist/tenrai-policy-check
	n=$(wc -l < "$T/told")
	if [ "$n" = "$2" ]; then echo "ok    $3"; else echo "FAIL  $3: $n told, not $2"; fail=1; fi
}
step 0.14.0-1.10.1.jolla 0 "never patched: not told"
step 0.14.0+HEAD.20261217-1 0 "patched: not told"
step 0.14.0-1.10.1.jolla 1 "an update put Jolla's back: told, though the home screen came up later"
step 0.14.0-1.10.1.jolla 1 "the next start: not told again"
step 0.15.0-1.1.1.jolla 2 "another of Jolla's: told once more"
step 0.15.0+HEAD.20270101-1 2 "patched again: not told"
step 0.15.0-1.1.1.jolla 3 "and undone again: told"
grep -q '^Tenrai: Android calls may have no voice .*(0.15.0-1.1.1.jolla)' "$T/told" || { echo "FAIL  the text: $(cat "$T/told")"; fail=1; }
exit $fail
