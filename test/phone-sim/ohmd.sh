#!/bin/sh
# test/phone-sim/ohmd.sh PHONE [POLICY.rpm]: the phone's own ohmd and its policy, copied
# into build/ohmd for the ohmd_* cases of test/phone-sim.sh, which run it under qemu.
# Read-only on the phone. Jolla's files: they stay in build/, never in git.
#   PHONE       its ssh name
#   POLICY.rpm  another policy-settings-common, in place of the phone's
# Again after an OS update: the policy may have changed.
set -eu
[ $# -ge 1 ] || { sed -n '2,8s/^# \{0,1\}//p' "$0"; exit 2; }
rpm=${2:+$(realpath "$2")}
cd "$(dirname "$0")/../.."
new=build/ohmd.new
rm -rf $new
mkdir -p $new
# What the packages list, the libraries they load, and Prolog's folder whole (its INDEX.pl
# is made at install, so no package lists it).
ssh "$1" sh -s <<'EOF' | tar -C $new -xf -
files=$(rpm -ql ohm prolog-resourcepolicy-extensions libprolog libdres libresource |
	grep -v '^/usr/share/\(doc\|man\|licenses\)' | while read -r f; do [ ! -f "$f" ] || echo "$f"; done)
libs=$(for f in /usr/sbin/ohmd /usr/lib64/ohm/*.so /usr/lib64/prolog/extensions/*.so; do ldd "$f"; done 2>/dev/null |
	grep -o '/[^ ]*\.so[^ ]*' | grep -v 'patchmanager\|tls-padding' | sort -u)
# shellcheck disable=SC2086 # lists of paths
tar -chf - $files $libs /usr/lib64/ohm /etc/ohm /usr/share/policy /usr/lib64/swipl-* 2>/dev/null
EOF
if [ -n "$rpm" ]; then
	bsdtar -C $new -xf "$rpm"
	cp $new/usr/share/policy/rules/basic/* $new/usr/share/policy/rules/current/
fi
[ -x $new/usr/sbin/ohmd ] || { echo "ohmd.sh: no ohmd in what $1 sent" >&2; exit 1; }
for d in proc dev tmp var sim; do mkdir -p $new/$d; done # the sandbox mounts on them
: > $new/qemu
rm -rf build/ohmd
mv $new build/ohmd
echo "build/ohmd: $(du -sh build/ohmd | cut -f1), the policy of ${rpm:-$1}"
