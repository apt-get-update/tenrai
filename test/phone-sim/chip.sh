#!/bin/sh
# test/phone-sim/chip.sh PHONE: what the phone's audio chip does with the sound it gets.
# A 19 kHz tone, too high to be heard, on each output, about a minute and a half without
# other sound: the chip's own switches (read-only) and the phone's microphone tell where
# it comes out and how loud. It refuses while something plays or in a call. The report:
# build/chip.log. Needs build.sh's cross build.
set -eu
[ $# -eq 1 ] || { sed -n '2,7s/^# \{0,1\}//p' "$0"; exit 2; }
cd "$(dirname "$0")/../.."
./build.sh > build/chip-build.log 2>&1 || { echo "chip: build.sh failed: build/chip-build.log" >&2; exit 1; }
test/phone-sim/idle.sh "$1"
scp -q test/phone-sim/chip.py "$1:tenrai-dl/"
PHONE=$1 test/run.sh chip > build/chip.log 2>&1
# The verdict: heard = the tone stands 20 dB and more over the noise beside it.
awk '
function say(ok, what) { print (ok ? "ok    " : "FAIL  ") what; bad += !ok }
/^== .*: tone / {
	name = substr($0, 4); sub(/: tone .*/, "", name)
	if (got[name]) next                                   # the first time counts
	n = split($0, w, " "); t = w[n - 2] + 0; heard[name] = t - w[n] > 20; tone[name] = t; got[name] = 1
	next
}
/^== the end/ { ended = 1; left = $4 + 0 }
/^== / { name = ""; next }
/^   I2SOUT1_CH1 DL_24CH_CH1 = 1/ { amp[name] = 1 }        # the way to the speaker amplifier
function out(name, want, what) {
	if (!got[name]) return say(0, what ": not measured")
	say(heard[name] == want, what " (" tone[name] " dB)")
}
END {
	out("speaker, step 11", 1, "the speaker sounds at the top step")
	say(tone["speaker, step 11"] > tone["speaker, step 8"] && tone["speaker, step 8"] > tone["speaker, step 6"] && \
		tone["speaker, step 6"] > tone["speaker, step 3"], "each lower step is quieter")
	out("speaker, step 0", 0, "step 0 is silent")
	out("headphones, none plugged in", 0, "on headphones the speaker is silent")
	say(!amp["headphones, none plugged in"] && amp["speaker, step 11"], "and its amplifier is off")
	out("speaker again", 1, "the speaker is back after an Android call")
	out("speaker after the call", 1, "and after a phone call")
	say(ended && left == 0, "the chip ends as it began")
	exit bad > 0
}' build/chip.log
