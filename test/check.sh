#!/bin/sh
# Checks on the PC, no phone. `make check` = static and fast, `make test` =
# runs code.
# test/check.sh check:
#   tools        the tools `test` needs are installed
#   scripts      shellcheck on the shell scripts
#   lua          luacheck on droid.lua, policy.lua and its test (WirePlumber's API names are globals)
#   spa-json     the PipeWire/WirePlumber config files parse
# test/check.sh test:
#   gcc          our C with -Wall and -fanalyzer, native build (host PipeWire =
#                phone's 1.6.12); cppcheck was tried: only SPA macro noise
#   asan/ubsan   spa-droid's tests, native build
#   tsan         spa-droid's tests under ThreadSanitizer
#   fuzz         the libFuzzer corpus replayed once (test/fuzz.sh)
# A step that cannot run (tool missing, meson setup or build failed) is the
# finding "<step>: not run"; its log stays in build/check/log/.
# Findings, line numbers stripped, go to build/check/<mode>-findings.txt.
# They are counted: a second finding of the same kind is a new one. The known
# ones are in test/<mode>.baseline; a new one fails. BASELINE=1 accepts them.
set -u
cd "$(dirname "$0")/.." || exit 1
export LC_ALL=C
M=${1:-check}
case $M in check|test) ;; *) echo "usage: test/check.sh [check|test]"; exit 2 ;; esac
B=build/check
L=$B/log
A=$B/$M-all
mkdir -p "$L"
# One run at a time: two would share the build dirs and the findings file.
mkdir "$B/lock" 2>/dev/null || { echo "another check or test runs (or remove $B/lock)"; exit 2; }
trap 'rmdir "$B/lock"' EXIT
trap 'exit 2' INT TERM
: > "$A"

# file:line:col: text -> file: text (lines move, findings stay)
strip() { sed -E "s#^(\.\./)*##; s#$PWD/##; s#^([^: ]+):[0-9]+(:[0-9]+)?:#\1:#; s#(\.[ch]):[0-9]+ in #\1 in #" ; }
ours() { grep -E '^(sailfish|droid/spa-droid|droid/wireplumber|dist|test|build\.sh|package\.sh)' ; }
# notrun STEP [WHY]: the step could not run - a finding, never a silent pass
notrun() { echo "$1: not run${2:+ ($2)}"; echo "$1: not run" >> "$A"; }
have() { command -v "$1" >/dev/null 2>&1 || { notrun "$1" "not installed"; return 1; }; }
# setup DIR SRC OPTIONS...: a native meson build dir, made once
setup() {
	d=$1; s=$2; shift 2
	[ -f "$d/build.ninja" ] && return 0
	rm -rf "$d"
	meson setup "$d" "$s" "$@" > "$L/${d##*/}-setup.log" 2>&1 && return 0
	rm -rf "$d"
	echo "meson setup failed: $L/${d##*/}-setup.log"
	return 1
}
# results DIR STEP: sanitizer reports and failed tests of a meson test run
results() {
	t=$1/meson-logs/testlog.txt
	[ -f "$t" ] || { notrun "$2" "no $t"; return; }
	grep -E '^SUMMARY: |runtime error:' "$t" | strip >> "$A"
	grep -E '^ *[0-9]+/[0-9]+ .* (FAIL|TIMEOUT)' "$t" |
		sed -E "s/ +[0-9.]+s.*//; s/ +/ /g; s#^ *[0-9]+/[0-9]+ #$2 test: #" >> "$A"
}
# sanitized DIR STEP OPTIONS...: build spa-droid's tests with OPTIONS, run them
sanitized() {
	d=$1; n=$2; shift 2
	setup "$d" droid/spa-droid "$@" || { notrun "$n"; return; }
	if ! ninja -C "$d" test-droid-device test-droid-pcm test-droid-reserve test-compat > "$L/${d##*/}.log" 2>&1; then
		notrun "$n" "build failed: $L/${d##*/}.log"
		return
	fi
	rm -f "$d/meson-logs/testlog.txt"
	meson test -q -C "$d" > "$L/${d##*/}-test.log" 2>&1
	results "$d" "$n"
}

if [ "$M" = check ]; then
	echo "tools"
	for t in meson ninja gcc clang pkg-config; do have $t; done

	echo "shellcheck"
	if have shellcheck; then
		# shellcheck disable=SC2046 # file names have no spaces
		shellcheck -f gcc -S warning $(git ls-files -co --exclude-standard '*.sh') \
			dist/tenrai-switch > "$L/shellcheck.log" 2>&1
		if [ $? -le 1 ]; then strip < "$L/shellcheck.log" >> "$A"
		else notrun shellcheck "$L/shellcheck.log"; fi
	fi

	echo "luacheck"
	if have luacheck; then
		luacheck --no-color --formatter plain --allow-defined-top --no-unused-args \
			--globals Log Core Constraint Interest EventInterest Feature Pod SimpleEventHook \
			SpaDevice Node ObjectManager Json Conf Settings Plugin Properties \
			-- droid/wireplumber/droid.lua sailfish/policy.lua test/policy-usb.lua > "$L/luacheck.log" 2>&1
		if [ $? -le 2 ]; then strip < "$L/luacheck.log" >> "$A"
		else notrun luacheck "$L/luacheck.log"; fi
	fi

	echo "spa-json"
	if have spa-json-dump; then
		for f in $(git ls-files -co --exclude-standard '*.conf' ':!test/phone-sim/root*'); do
			spa-json-dump "$f" >/dev/null 2>"$L/json" ||
				echo "$f: spa-json: $(head -n 1 "$L/json")" >> "$A"
		done
	fi
else
	echo "gcc -fanalyzer"
	for p in sailfish:sailfish droid:droid/spa-droid; do
		d=$B/${p%%:*}-an
		if ! setup "$d" "${p#*:}" -Dc_args='-fanalyzer -Wno-parentheses'; then
			notrun "gcc -fanalyzer ${p#*:}"
			continue
		fi
		ninja -C "$d" -t clean >/dev/null 2>&1
		if ninja -C "$d" > "$L/${d##*/}.log" 2>&1; then
			grep -E 'warning:|error:' "$L/${d##*/}.log" | strip | ours >> "$A"
		else
			notrun "gcc -fanalyzer ${p#*:}" "build failed: $L/${d##*/}.log"
		fi
	done

	echo "asan/ubsan tests"
	(export ASAN_OPTIONS=halt_on_error=0 UBSAN_OPTIONS=print_stacktrace=1
	 sanitized $B/droid asan/ubsan -Db_sanitize=address,undefined \
		-Dc_args='-Wno-parentheses -fsanitize-recover=all'
	 sanitized $B/droid-xqbt52 "asan/ubsan xqbt52" -Ddevice=xqbt52 -Db_sanitize=address,undefined \
		-Dc_args='-Wno-parentheses -fsanitize-recover=all')

	echo "tsan tests"
	(export TSAN_OPTIONS=halt_on_error=0
	 sanitized $B/droid-tsan tsan -Db_sanitize=thread -Dc_args=-Wno-parentheses)

	echo "fuzz corpus replay"
	test/fuzz.sh replay > "$L/fuzz.log" 2>&1
	case $? in
	0) ;;
	1)	for f in $(sed -n 's/^FAIL: //p' "$L/fuzz.log"); do
			n=${f##*/}; n=fuzz/${n%-replay.log}
			grep -E '^SUMMARY: ' "$f" | sed "s#^#$n: #" >> "$A"
			grep -q '^SUMMARY: ' "$f" || echo "$n: fails" >> "$A"
			echo "fuzz failed: $f"
		done ;;
	*)	notrun fuzz "$(tail -n 1 "$L/fuzz.log")" ;;
	esac
fi

F=$B/$M-findings.txt
K=test/$M.baseline
sort "$A" > "$F"
if [ "${BASELINE:-}" = 1 ]; then
	cp "$F" "$K"
	echo "baseline: $(wc -l < "$K") findings accepted ($K)"
	exit 0
fi
touch "$K"
new=$(comm -13 "$K" "$F")
gone=$(comm -23 "$K" "$F")
echo "findings: $(wc -l < "$F") ($F), known: $(wc -l < "$K")"
[ -n "$gone" ] && printf 'fixed (make %s-baseline to drop them):\n%s\n' "$M" "$gone"
# The README's badges: check = the linters, test = analyzer, sanitizers and fuzz; red with new findings.
[ "$M" = check ] && l=lint || l=tests
mkdir -p docs
if [ -z "$new" ]; then
	echo "$M: no new findings"
	n=$(wc -l < "$F")
	if [ "$n" -eq 0 ]; then v=clean; else v="pass, $n known"; fi
	test/badge.sh "$l" "$v" > "docs/$l.svg"
	exit 0
fi
test/badge.sh "$l" "$(printf '%s\n' "$new" | wc -l) new" fail > "docs/$l.svg"
printf 'NEW:\n%s\n' "$new"
exit 1
