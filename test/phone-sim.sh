#!/bin/sh
# test/phone-sim.sh: Tenrai on a fake phone, all of it, on the PC.
#
# The shipped parts run as they are: libspa-droid.so with Jolla's droid-util,
# module-sailfish, policy.lua, droid.lua and the config in dist/, on the PC's
# PipeWire and WirePlumber (the phone's versions). Around them, in a bwrap
# sandbox (its own /etc/pulse, /vendor, /dev/input, processes, no network):
#   phone-sim/halsim.c      the Android audio HAL and the headset jack
#   phone-sim/fakephone.py  ohmd, mce, BlueZ, oFono, a music player
#   phone-sim/root/         the phone's own files Tenrai reads (root-xqbt52/: the Xperia's)
#   phone-sim/run.py        the cases
#   build/ohmd              the phone's own ohmd (phone-sim/ohmd.sh PHONE copies it), under
#                           qemu, for the ohmd_* cases: what it grants App Support, really
# The players send a tone and the fake HAL measures how loud it arrives, on
# which output. Nothing reaches the PC's own sound.
#
# test/phone-sim.sh [-p PHONE] [-a DIR] [-l] [-k] [CASE...]
#   -p  the phone: jp2601 (Jolla Phone 2026, MediaTek; the default) or xqbt52
#       (Sony Xperia 10 III, Qualcomm), with its HAL's rules, files and build
#   -a  an app's own cases instead: DIR is /app in the sandbox, and DIR/cases.py
#       has the CASES (it takes Phone's helpers from the module "sim", run.py)
#   -l  lists the cases, -k keeps the logs
# SIM_DEBUG=s-linking:5 adds log topics to WirePlumber's log.
# Needs bwrap, meson, ninja, gcc, pipewire, pipewire-pulse, wireplumber,
# pactl, pacat, pw-cli, dbus-daemon, python with dbus and gi.
set -u
APP='' P=jp2601
[ "${1:-}" = -p ] && { P=${2:-}; shift 2; }
case $P in
jp2601) R=test/phone-sim/root S='' A=droid/android-headers Q='' ;;
xqbt52) R=test/phone-sim/root-xqbt52 S=-xqbt52 A=droid/android-headers-11 Q=-DDROID_QCOM ;;
*) echo "phone-sim: no phone '$P' (jp2601, xqbt52)"; exit 2 ;;
esac
if [ "${1:-}" = -a ]; then
	APP=$(cd "${2:-}" 2>/dev/null && pwd) && [ -f "$APP/cases.py" ] || { echo "phone-sim: no cases.py in '${2:-}'"; exit 2; }
	shift 2
fi
cd "$(dirname "$0")/.." || exit 2
for t in bwrap meson ninja gcc pipewire pipewire-pulse wireplumber pactl pacat pw-cli dbus-daemon; do
	command -v $t >/dev/null 2>&1 || { echo "phone-sim: not run ($t missing)"; exit 2; }
done
/usr/bin/python3 -c 'import dbus, gi' 2>/dev/null || { echo "phone-sim: not run (python dbus or gi missing)"; exit 2; }

B=build/check/sim
mkdir -p $B
# build DIR SRC TARGET [OPTION]: a native build, as test/check.sh's
build() {
	{ [ -f "$B/$1/build.ninja" ] || meson setup "$B/$1" "$2" ${4:+"$4"}; } > "$B/$1.log" 2>&1 &&
		ninja -C "$B/$1" "$3" >> "$B/$1.log" 2>&1 && return 0
	echo "phone-sim: not run (build failed: $B/$1.log)"
	exit 2
}
build sailfish sailfish libwireplumber-module-sailfish.so
build droid$S droid/spa-droid libspa-droid.so -Ddevice=$P
gcc -Wall -Wextra -Werror -g -O1 -shared -fPIC -isystem $A $Q \
	test/phone-sim/halsim.c -o $B/halsim$S.so -lm || { echo "phone-sim: not run (halsim.c)"; exit 2; }

T=$(mktemp -d "${TMPDIR:-/tmp}/tenrai-sim.XXXXXX")
bwrap --unshare-all --die-with-parent \
	--ro-bind /usr /usr --symlink usr/bin /bin --symlink usr/bin /sbin \
	--symlink usr/lib /lib --symlink usr/lib /lib64 --ro-bind /etc /etc \
	--ro-bind $R/etc/pulse /etc/pulse --ro-bind $R/vendor /vendor --ro-bind $R/var /var \
	--proc /proc --dev /dev --dir /dev/input --tmpfs /tmp \
	--ro-bind "$PWD" /src --ro-bind-try "${OHMD:-build/ohmd}" /ohm --ro-bind "${APP:-$PWD/test/phone-sim}" /app --bind "$T" /sim --chdir /sim \
	--clearenv --setenv PATH /usr/bin --setenv HOME /sim --setenv LC_ALL C.UTF-8 \
	--setenv SIM_BUILD "/src/$B" --setenv SIM_PHONE $P --setenv SIM_DEBUG "${SIM_DEBUG:-}" --setenv PYTHONDONTWRITEBYTECODE 1 \
	/usr/bin/python3 /src/test/phone-sim/run.py "$@"
rc=$?
case " $* " in *" -k "*) keep=1 ;; *) keep= ;; esac
if [ $rc = 0 ] && [ -z "$keep" ]; then rm -rf "$T"; else echo "logs: $T"; fi
exit $rc
