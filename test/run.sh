#!/bin/sh
# Copies the plugin and the test to the phone and plays a sound through PipeWire.
#   ./run.sh [mode: see tenrai-test.sh] or [sound file on the phone]
set -e
cd "$(dirname "$0")"
PHONE=${PHONE:-jolla}
case $(ssh "$PHONE" '. /etc/hw-release; echo "$MER_HA_DEVICE"; mkdir -p tenrai-dl; rm -rf tenrai-dl/cfg') in
xqbt52) DROID=droid-xqbt52 ;;
*) DROID=droid ;;
esac
scp -qr ../build/$DROID/libspa-droid.so ../build/sailfish/libwireplumber-module-sailfish.so tenrai-test.sh cfg "$PHONE:tenrai-dl/"
# This tree's config and scripts, over the installed ones of the same name.
ssh "$PHONE" "mkdir -p tenrai-dl/cfg/wireplumber/wireplumber.conf.d tenrai-dl/data/wireplumber/scripts/monitors tenrai-dl/data/wireplumber/scripts/tenrai"
scp -q ../dist/pipewire/pipewire-pulse.conf.d/40-tenrai.conf "$PHONE:tenrai-dl/cfg/pipewire/pipewire-pulse.conf.d/"
scp -q ../dist/wireplumber/wireplumber.conf.d/40-tenrai.conf "$PHONE:tenrai-dl/cfg/wireplumber/wireplumber.conf.d/"
scp -q ../droid/wireplumber/droid.lua "$PHONE:tenrai-dl/data/wireplumber/scripts/monitors/"
scp -q ../sailfish/policy.lua "$PHONE:tenrai-dl/data/wireplumber/scripts/tenrai/"
ssh "$PHONE" "tenrai-dl/tenrai-test.sh $*"
