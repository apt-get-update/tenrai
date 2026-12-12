# Tenrai: PipeWire for the Jolla phone. `make help` lists the targets.
# PHONE: ssh host of the phone (default jolla).
PHONE ?= jolla

.PHONY: help package phone phone-install check check-baseline clean

help:
	@echo "make package         cross-build and pack RPMS/tenrai-*.aarch64.rpm (make phone: the same)"
	@echo "make phone-install   copy it to PHONE and reinstall it (devel-su asks the password)"
	@echo "make check           linters, analyzer, sanitizer tests on the PC; fails on a new finding"
	@echo "make check-baseline  accept the current findings as known (test/check.baseline)"
	@echo "make clean           remove the build leftovers (the packages in RPMS/ stay)"

package:
	./package.sh

phone: package

# --force: the version stays the same between builds. Then: tenrai-switch pipewire.
phone-install: package
	@rpm=$$(ls -t RPMS/tenrai-*.aarch64.rpm | head -1) && [ -n "$$rpm" ] && \
	scp "$$rpm" $(PHONE): && ssh -t $(PHONE) devel-su rpm -U --force "$${rpm##*/}" && \
	ssh $(PHONE) rm "$${rpm##*/}" && echo "installed on $(PHONE): now tenrai-switch pipewire there"

check:
	test/check.sh

check-baseline:
	BASELINE=1 test/check.sh

clean:
	rm -rf build .rpm build-*.log
