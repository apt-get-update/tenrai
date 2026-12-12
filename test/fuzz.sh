#!/bin/sh
# libFuzzer harnesses (clang, ASan/UBSan) for the parsers fed by files:
#   xpolicy        module-sailfish's xpolicy.conf and mainvolume steps
#   droid-config   the droid audio policy XML parser
#   test/fuzz.sh build        build them in build/check/fuzz
#   test/fuzz.sh run [secs]   fuzz each one (default 60 s), seeded from
#                             test/fuzz/corpus/<name>; new inputs and crashes
#                             go to build/check/fuzz/<name>-new, -crash-*
#   test/fuzz.sh replay       run every corpus file once (make test)
# Exit 0 = all well, 1 = a crash, leak or sanitizer error, 2 = not built
# (the log path is printed).
# droid-config runs with leak detection off: the parser (Jolla's, in the
# submodule) leaks its element stack on truncated XML, once at startup.
set -u
cd "$(dirname "$0")/.." || exit 1
export LC_ALL=C
B=build/check/fuzz
C=test/fuzz/corpus
SAN=-fsanitize=fuzzer,address,undefined
mkdir -p "$B/tmp"
export FZDIR="$PWD/$B/tmp"
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1

build() {
	command -v clang >/dev/null || { echo "clang not installed"; return 2; }
	log=$B/build.log
	: > "$log"
	if [ ! -f "$B/droid/build.ninja" ]; then
		rm -rf "$B/droid"
		CC=clang meson setup "$B/droid" droid/spa-droid \
			-Dc_args='-fsanitize=fuzzer-no-link,address,undefined -Wno-parentheses' >> "$log" 2>&1 ||
			{ echo "meson setup failed: $log"; return 2; }
	fi
	wp=$(pkg-config --cflags --libs wireplumber-0.5 gio-2.0) ||
		{ echo "no wireplumber-0.5 or gio-2.0 (pkg-config)"; return 2; }
	ninja -C "$B/droid" libdroid-config-only.a >> "$log" 2>&1 &&
	clang -g -O1 $SAN -o "$B/droid-config" test/fuzz/droid-config.c \
		-I"$B/droid" -Idroid/spa-droid/compat -Idroid/spa-droid \
		-Idroid/pulseaudio-modules-droid/src/common/include \
		-Idroid/pulseaudio-modules-droid/src/common -Idroid/android-headers \
		-DANDROID_VERSION_MAJOR=16 -DANDROID_VERSION_MINOR=0 -DANDROID_VERSION_PATCH=0 \
		-DHAVE_CONFIG_H "$B/droid/libdroid-config-only.a" -lexpat >> "$log" 2>&1 &&
	# $wp: pkg-config's flags, split on purpose
	clang -g -O1 $SAN -Wno-unused-parameter -o "$B/xpolicy" test/fuzz/xpolicy.c -Isailfish \
		$wp -lm >> "$log" 2>&1 ||
		{ echo "build failed: $log"; return 2; }
}

# fz NAME ARGS: one fuzzer with its options. droid-config: no leak checks
# (ASan's at exit too), see the top.
fz() {
	n=$1; shift
	if [ "$n" = droid-config ]; then
		ASAN_OPTIONS=detect_leaks=0 "$B/$n" -detect_leaks=0 -artifact_prefix="$B/$n-" "$@"
	else
		"$B/$n" -artifact_prefix="$B/$n-" "$@"
	fi
}

case "${1:-}" in
build)
	build ;;
run)
	build || exit 2
	rc=0
	for f in xpolicy droid-config; do
		mkdir -p "$B/$f-new"
		echo "fuzz $f: ${2:-60} s"
		fz $f -max_total_time="${2:-60}" "$B/$f-new" "$C/$f" > "$B/$f-run.log" 2>&1 ||
			{ rc=1; echo "FAIL: $B/$f-run.log"; }
		tail -n 1 "$B/$f-run.log"
	done
	exit $rc ;;
replay)
	build || exit 2
	rc=0
	for f in xpolicy droid-config; do
		fz $f -runs=0 "$C/$f" > "$B/$f-replay.log" 2>&1 ||
			{ rc=1; echo "FAIL: $B/$f-replay.log"; }
	done
	exit $rc ;;
*)
	echo "usage: test/fuzz.sh build|run [secs]|replay"; exit 2 ;;
esac
