#!/bin/sh
# Copies the plugin and the test to the phone and plays a sound through PipeWire.
#   ./run.sh [mode: see tenrai-test.sh] or [sound file on the phone]
set -e
cd "$(dirname "$0")"
PHONE=${PHONE:-jolla}
ssh "$PHONE" 'mkdir -p tenrai-dl && rm -rf tenrai-dl/cfg'
scp -qr ../build/droid/libspa-droid.so ../build/sailfish/libwireplumber-module-sailfish.so tenrai-test.sh cfg "$PHONE:tenrai-dl/"
scp -q ../dist/pipewire/pipewire-pulse.conf.d/60-tenrai-ngfd.conf "$PHONE:tenrai-dl/cfg/pipewire/pipewire-pulse.conf.d/"
ssh "$PHONE" "mkdir -p tenrai-dl/data/wireplumber/scripts/monitors"
scp -q ../droid/wireplumber/droid.lua "$PHONE:tenrai-dl/data/wireplumber/scripts/monitors/"
ssh "$PHONE" "tenrai-dl/tenrai-test.sh $*"
