#!/bin/sh
# secrets.sh: gitleaks over the whole git history, the changes not yet committed and the new
# files not yet added (.gitignore'd ones aside), as the
# README's secrets badge: clean, or the leaks counted (red); a missing gitleaks fails too.
# A false positive: its fingerprint (gitleaks prints it) goes in .gitleaksignore, with a
# comment saying why. Needs gitleaks 8.19 or later (Arch: pacman -S gitleaks).
set -u
cd "$(dirname "$0")/.." || exit 1
badge() { test/badge.sh secrets "$1" ${2:+"$2"} > docs/secrets.svg; }
if ! command -v gitleaks >/dev/null 2>&1; then
	echo "secrets: not run, gitleaks not installed"
	badge "not run" fail
	exit 1
fi
[ "$(git rev-parse --is-shallow-repository)" = false ] || echo "secrets: a shallow clone, only its commits are scanned"
r=$(mktemp -d)
trap 'rm -rf "$r"' EXIT
rc=0
gitleaks git --no-banner --redact --exit-code 0 -f json -r "$r/history.json" . 2> "$r/log" || rc=1
gitleaks git --pre-commit --no-banner --redact --exit-code 0 -f json -r "$r/work.json" . 2>> "$r/log" || rc=1
# New files: copied as they are, scanned from there so that their paths stay the repo's.
echo '[]' > "$r/new.json"
if [ -n "$(git ls-files -o --exclude-standard | head -n 1)" ]; then
	mkdir "$r/new"
	git ls-files -z -o --exclude-standard | xargs -0 cp --parents -t "$r/new" || rc=1
	(cd "$r/new" && gitleaks dir --no-banner --redact --exit-code 0 -f json -r "$r/new.json" . 2>> "$r/log") || rc=1
fi
if [ $rc -ne 0 ]; then
	cat "$r/log"
	echo "secrets: gitleaks failed"
	badge failed fail
	exit 1
fi
n=$(cat "$r/history.json" "$r/work.json" "$r/new.json" | grep -c '"Fingerprint"')
if [ "$n" -eq 0 ]; then
	echo "secrets: no leaks, in $(git rev-list --count HEAD) commits, the changes and the new files"
	badge clean
	exit 0
fi
# file:line rule (fingerprint), one leak a line, the secret itself redacted
cat "$r/history.json" "$r/work.json" "$r/new.json" | awk -F '"' '
	$2 == "RuleID" { rule = $4 } $2 == "File" { file = $4 }
	$2 == "StartLine" { line = $3; gsub(/[^0-9]/, "", line) }
	$2 == "Fingerprint" { print file ":" line " " rule " (" $4 ")" }' | sort -u
echo "secrets: $n found; a false positive: its fingerprint in .gitleaksignore"
badge "$n found" fail
exit 1
