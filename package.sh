#!/bin/sh
# Builds the phone's tenrai RPM into RPMS/: cross-builds (build.sh), then packs.
set -e
cd "$(dirname "$0")"
./build.sh
rpmbuild -bb --target aarch64 --define "_topdir $PWD/.rpm" --define "tenrai_root $PWD" \
	--define "_userunitdir /usr/lib/systemd/user" --define "_libdir /usr/lib64" \
	--define "_binary_payload w9.gzdio" rpm/tenrai.spec
mkdir -p RPMS && mv .rpm/RPMS/aarch64/*.rpm RPMS/ && ls RPMS
