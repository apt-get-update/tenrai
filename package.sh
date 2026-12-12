#!/bin/sh
# Builds the phone's tenrai RPM into RPMS/: cross-builds (build.sh), then packs.
set -e
cd "$(dirname "$0")"
./build.sh
rpmbuild -bb --target aarch64 --define "_topdir $PWD/.rpm" --define "tenrai_root $PWD" \
	--define "_userunitdir /usr/lib/systemd/user" --define "_libdir /usr/lib64" \
	--define "_binary_payload w9.gzdio" rpm/tenrai.spec
# Only the new one stays in RPMS/ (phone-install takes it).
mkdir -p RPMS && rm -f RPMS/tenrai-*.rpm && mv .rpm/RPMS/aarch64/*.rpm RPMS/
for f in RPMS/*.rpm; do echo "built: $f"; done
