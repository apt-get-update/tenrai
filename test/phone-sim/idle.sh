#!/bin/sh
# test/phone-sim/idle.sh PHONE: may a round take the sound? Not while something plays or in a call.
ssh "$1" sh -s <<'EOF'
LC_ALL=C pactl list short sinks | grep -q RUNNING && { echo "something plays on the phone, stop it first"; exit 1; }
busctl --system call org.ofono /ril_0 org.ofono.VoiceCallManager GetCalls 2>/dev/null |
	grep -q '^a(oa{sv}) 0' || { echo "a call, or no answer from oFono"; exit 1; }
mkdir -p tenrai-dl
EOF
