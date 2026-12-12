#!/bin/sh
# Builds the PipeWire RPMs with sfdk into pipewire/RPMS (fdk-aac's RPMs must be
# there first: they are build requires). sfdk builds in place and skips %prep,
# so the build runs in .work/, a copy of upstream/ with the spec's Patch lines
# applied (-p1, as %autosetup -p1 does): the submodule stays clean.
#   SFDK     sfdk command (default sfdk, or ~/SailfishOS/bin/sfdk)
#   TARGET   sfdk target (default: the newest aarch64 one)
set -eu
cd "$(dirname "$0")"
D=$PWD
W=$D/.work
SFDK=${SFDK:-$(command -v sfdk || echo "$HOME/SailfishOS/bin/sfdk")}

rm -rf "$W"
mkdir -p "$W/upstream" "$W/rpm"
git -C upstream archive HEAD | tar -x -C "$W/upstream"
cp rpm/pipewire.spec "$W/rpm/"
for p in $(sed -n 's/^Patch[0-9]*:[[:space:]]*//p' rpm/pipewire.spec); do
	cp "rpm/$p" "$W/rpm/"
	patch -s -p1 -d "$W/upstream" < "rpm/$p"
	echo "patched: $p"
done
cd "$W"
TARGET=${TARGET:-$($SFDK tools target list | awk '/-aarch64 / { t = $1 } END { print t }')}
# no-fix-version: .work sits in tenrai's git tree, so sfdk would take tenrai's tag as the version.
$SFDK -c target="$TARGET" -c no-fix-version -c output-dir="$D/RPMS" -c search-output-dir=quiet build
