# Tenrai: PipeWire for the Jolla phone. `make help` lists the targets.
# PHONE: ssh host of the phone (default jolla).
PHONE ?= jolla
RPM    = $(firstword $(wildcard RPMS/tenrai-*.aarch64.rpm))

.PHONY: help package phone-install

help:
	@echo "make package         cross-build and pack RPMS/tenrai-*.aarch64.rpm"
	@echo "make phone-install   copy it to PHONE and reinstall it (devel-su asks the password)"

package:
	./package.sh

# --force: the version stays the same between builds. Then: tenrai-switch pipewire.
phone-install: package
	scp $(RPM) $(PHONE):
	ssh -t $(PHONE) devel-su rpm -U --force $(notdir $(RPM))
