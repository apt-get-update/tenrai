#!/bin/sh
# make check: static checks and sanitizer tests on the PC, no phone.
#   shell        shellcheck on the shell scripts
#   luacheck     droid.lua (WirePlumber's API names are globals)
#   spa-json     the PipeWire/WirePlumber config files parse
#   gcc          our C with -Wall and -fanalyzer, native build (host PipeWire
#                = phone's 1.6.12); cppcheck was tried: only SPA macro noise
#   asan/ubsan   spa-droid's tests, native build
# Findings without line numbers go to build/check/findings.txt. The known ones
# are in test/check.baseline; a new one fails. BASELINE=1 accepts all of them.
set -u
cd "$(dirname "$0")/.." || exit 1
export LC_ALL=C
B=build/check
O=$B/out
mkdir -p "$O"
: > "$O/all"

# file:line:col: text -> file: text (lines move, findings stay)
strip() { sed -E "s#^(\.\./)*##; s#$PWD/##; s#^([^: ]+):[0-9]+(:[0-9]+)?:#\1:#; s#(\.[ch]):[0-9]+ in #\1 in #" ; }
ours() { grep -E '^(sailfish|droid/spa-droid|droid/wireplumber|dist|test|build\.sh|package\.sh)' ; }

# Native build dirs
[ -d $B/droid ] || meson setup $B/droid droid/spa-droid -Db_sanitize=address,undefined -Dc_args='-Wno-parentheses -fsanitize-recover=all' >/dev/null 2>&1
for p in sailfish:sailfish droid:droid/spa-droid; do
	[ -d "$B/${p%%:*}-an" ] || meson setup "$B/${p%%:*}-an" "${p#*:}" -Dc_args='-fanalyzer -Wno-parentheses' >/dev/null 2>&1
done

echo "shellcheck"
# shellcheck disable=SC2046 # file names have no spaces
shellcheck -f gcc -S warning $(git ls-files '*.sh') dist/tenrai-switch | strip >> "$O/all"

echo "luacheck"
luacheck --no-color --formatter plain --allow-defined-top --no-unused-args \
	--globals Log Core Constraint Interest EventInterest Feature Pod SimpleEventHook \
	SpaDevice Node ObjectManager Json Conf Settings \
	-- droid/wireplumber/droid.lua | strip >> "$O/all"

echo "spa-json"
for f in $(git ls-files '*.conf'); do
	spa-json-dump "$f" >/dev/null 2>"$O/json" || echo "$f: spa-json: $(head -1 "$O/json")" >> "$O/all"
done

echo "gcc -fanalyzer"
for p in sailfish:sailfish droid:droid/spa-droid; do
	d=$B/${p%%:*}-an
	ninja -C "$d" -t clean >/dev/null 2>&1
	ninja -C "$d" 2>&1 | grep -E 'warning:|error:' | strip | ours | sort -u >> "$O/all"
done

echo "asan/ubsan tests"
d=$B/droid
ninja -C "$d" test-droid-device test-droid-pcm test-compat >/dev/null 2>&1 || echo "build: spa-droid tests do not build" >> "$O/all"
ASAN_OPTIONS=halt_on_error=0 UBSAN_OPTIONS=print_stacktrace=1 meson test -q -C "$d" >/dev/null 2>&1
grep -E '^SUMMARY: |runtime error:' "$d/meson-logs/testlog.txt" | strip | sort -u >> "$O/all"
grep -E '^ *[0-9]+/[0-9]+ .* (FAIL|TIMEOUT)' "$d/meson-logs/testlog.txt" | sed -E 's/ +[0-9.]+s.*//; s/^ *[0-9]+\/[0-9]+ /test: /' >> "$O/all"

sort -u "$O/all" > $B/findings.txt
if [ "${BASELINE:-}" = 1 ]; then
	cp $B/findings.txt test/check.baseline
	echo "baseline: $(wc -l < test/check.baseline) findings accepted"
	exit 0
fi
touch test/check.baseline
new=$(comm -13 test/check.baseline $B/findings.txt)
gone=$(comm -23 test/check.baseline $B/findings.txt)
echo "findings: $(wc -l < $B/findings.txt) ($B/findings.txt), known: $(wc -l < test/check.baseline)"
[ -n "$gone" ] && printf 'fixed (make check-baseline to drop them):\n%s\n' "$gone"
[ -z "$new" ] && { echo "check: no new findings"; exit 0; }
printf 'NEW:\n%s\n' "$new"
exit 1
