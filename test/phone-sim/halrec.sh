#!/bin/sh
# test/phone-sim/halrec.sh PHONE: records what the phone's real audio HAL answers to
# Tenrai, into build/hal-<phone>.log (jp2601, xqbt52), for the fake one (halsim.c)
# to give the same, with the sound devices the kernel has open at each step.
# Silent (zeros), about a minute without sound: Tenrai's own test run
# (test/run.sh hal) goes through music, headphones, an app's call and a phone
# call's mode, with nobody on the line. It refuses while something plays or in
# a call. Needs build.sh's cross build.
set -eu
[ $# -eq 1 ] || { sed -n '2,9s/^# \{0,1\}//p' "$0"; exit 2; }
cd "$(dirname "$0")/../.."
TARGET=${TARGET:-$HOME/SailfishOS/mersdk/targets/SailfishOS-5.1.0.11-aarch64.default}
LINKROOT=${LINKROOT:-$PWD/../ryugin/.sysroot}
P=$(ssh "$1" '. /etc/hw-release; echo "$MER_HA_DEVICE"')
case $P in
jp2601) A=droid/android-headers ;;
xqbt52) A=droid/android-headers-11 ;;
*) echo "halrec: no phone '$P' (jp2601, xqbt52)" >&2; exit 1 ;;
esac
./build.sh > build/halrec.log 2>&1 || { echo "halrec: build.sh failed: build/halrec.log" >&2; exit 1; }
aarch64-linux-gnu-gcc --sysroot="$TARGET" -Wall -Wextra -Werror -O1 -fPIC -isystem $A \
	-c test/phone-sim/halrec.c -o build/halrec.o
aarch64-linux-gnu-gcc --sysroot="$LINKROOT" -B"$LINKROOT/usr/lib64" -L"$LINKROOT/usr/lib64" \
	-shared build/halrec.o -o build/halrec.so -ldl
test/phone-sim/idle.sh "$1"
scp -q build/halrec.so "$1:tenrai-dl/"
PHONE=$1 test/run.sh hal
scp -q "$1:tenrai-dl/hal.log" "build/hal-$P.log"
echo "build/hal-$P.log: $(wc -l < "build/hal-$P.log") lines"
