#!/bin/sh
# test/phone-sim/halrec.sh PHONE: records what the phone's real audio HAL answers to
# Tenrai, into build/hal-trace.log, for the fake one (halsim.c) to give the same.
# Silent (zeros), about a minute without sound: Tenrai's own test run
# (test/run.sh hal) goes through music, headphones, an app's call and a phone
# call's mode, with nobody on the line. It refuses while something plays or in
# a call. Needs build.sh's cross build.
set -eu
[ $# -eq 1 ] || { sed -n '2,8s/^# \{0,1\}//p' "$0"; exit 2; }
cd "$(dirname "$0")/../.."
TARGET=${TARGET:-$HOME/SailfishOS/mersdk/targets/SailfishOS-5.1.0.11-aarch64.default}
LINKROOT=${LINKROOT:-$PWD/../ryugin/.sysroot}
./build.sh > build/halrec.log 2>&1 || { echo "halrec: build.sh failed: build/halrec.log" >&2; exit 1; }
aarch64-linux-gnu-gcc --sysroot="$TARGET" -Wall -Wextra -Werror -O1 -fPIC -isystem droid/android-headers \
	-c test/phone-sim/halrec.c -o build/halrec.o
aarch64-linux-gnu-gcc --sysroot="$LINKROOT" -B"$LINKROOT/usr/lib64" -L"$LINKROOT/usr/lib64" \
	-shared build/halrec.o -o build/halrec.so -ldl
test/phone-sim/idle.sh "$1"
scp -q build/halrec.so "$1:tenrai-dl/"
PHONE=$1 test/run.sh hal
scp -q "$1:tenrai-dl/hal.log" build/hal-trace.log
echo "build/hal-trace.log: $(wc -l < build/hal-trace.log) lines"
