# Tenrai: PipeWire for the Jolla phone. `make help` lists the targets.
# PHONE: ssh host of the phone (default jolla).
PHONE ?= jolla

.PHONY: help deps build docs package phone phone-install check check-baseline test test-baseline sim fuzz secrets clean

help:
	@echo "make deps            the fdk-aac, PipeWire and WirePlumber RPMs, with sfdk (into */RPMS)"
	@echo "make build           cross-build build/droid and build/sailfish (no package)"
	@echo "make docs            render the README pictures: docs/*.mmd to PNG, the Harpoon QR code"
	@echo "make package         cross-build and pack RPMS/tenrai-*.aarch64.rpm (make phone: the same)"
	@echo "make phone-install   copy it to PHONE and reinstall it (devel-su asks the password)"
	@echo "make check           static, fast (shellcheck, luacheck, spa-json, tools), then make secrets; fails on a new finding"
	@echo "make secrets         gitleaks: the git history, the changes and the new files (.gitleaksignore)"
	@echo "make test            runs code on the PC: -fanalyzer, ASan/UBSan and TSan tests, fuzz corpus replay,"
	@echo "                     the call policy's USB routes, a USB DAC unplugged and plugged in again, make sim"
	@echo "make sim             all of Tenrai on a fake phone, no sound; CASE=call for one (test/phone-sim.sh -l lists them);"
	@echo "                     SIM=xqbt52 for a fake Xperia 10 III"
	@echo "make fuzz            the two libFuzzer harnesses, 60 s each (new inputs: build/check/fuzz/)"
	@echo "make check-baseline  accept the current findings as known (test/check.baseline; test-baseline: test/test.baseline)"
	@echo "make clean           remove the build leftovers (the packages in RPMS/ stay)"

build:
	./build.sh

# The RPMs Tenrai needs, with sfdk, in order: fdk-aac, PipeWire (needs fdk-aac), WirePlumber
# (needs PipeWire). Each build finds the one before it in its own RPMS/ (search-output-dir).
SFDK ?= $(shell command -v sfdk || echo $(HOME)/SailfishOS/bin/sfdk)
SFDK_TARGET ?= $(shell $(SFDK) tools target list | awk '/-aarch64 / { t = $$1 } END { print t }')
SFDK_BUILD = $(SFDK) -c target="$(SFDK_TARGET)" -c no-fix-version -c search-output-dir=quiet
deps:
	cd fdk-aac && $(SFDK_BUILD) -c output-dir="$(CURDIR)/fdk-aac/RPMS" build
	mkdir -p pipewire/RPMS && cp fdk-aac/RPMS/fdk-aac-free-*.rpm pipewire/RPMS/
	SFDK="$(SFDK)" TARGET="$(SFDK_TARGET)" ./sfdk-build.sh pipewire
	mkdir -p wireplumber/RPMS && cp pipewire/RPMS/pipewire-*.rpm wireplumber/RPMS/
	SFDK="$(SFDK)" TARGET="$(SFDK_TARGET)" ./sfdk-build.sh wireplumber

# The README pictures. PNG, not SVG: a browser that forces a dark theme inverts SVG boxes.
# mmdc's puppeteer needs a Chromium: CHROME=/path/to/it when neither name is on PATH.
CHROME ?= $(shell command -v chromium || command -v helium)
docs:
	@mkdir -p build
	@printf '{"executablePath":"%s","args":["--no-sandbox","--headless=new","--allow-file-access-from-files"]}' "$(CHROME)" > build/puppeteer.json
	mmdc -q -p build/puppeteer.json -i docs/tenrai.mmd -o docs/tenrai.png -s 2 --theme dark -b '#16181d'
	mmdc -q -p build/puppeteer.json -i docs/call-routing/target.mmd -o docs/call-routing-target.png -s 2 --theme dark -b '#16181d'
	qrencode -o docs/add-to-harpoon.png -s 8 -m 2 https://github.com/apt-get-update/tenrai

package:
	./package.sh

phone: package

# PipeWire, WirePlumber and fdk-aac first, when PHONE lacks them or has older ones (pkcon finds
# their libraries in the repos); then Tenrai, --force: its version stays the same between builds.
newest = $(shell ls -v $(1)-[0-9]*.aarch64.rpm 2>/dev/null | tail -1)
DEPS = $(call newest,pipewire/RPMS/fdk-aac-free) $(call newest,pipewire/RPMS/pipewire) \
	$(call newest,wireplumber/RPMS/wireplumber)
phone-install: package
	@rpm=$$(ls -t RPMS/tenrai-*.aarch64.rpm | head -1) && [ -n "$$rpm" ] && \
	files=$$(for f in $(DEPS) $$rpm; do printf ' %s' "$${f##*/}"; done) && \
	scp -q $(DEPS) "$$rpm" $(PHONE): && \
	new=$$(ssh $(PHONE) "for f in$$files; do case \$$f in tenrai-*) ;; *) rpm -U --test --nodeps \$$f >/dev/null 2>&1 && echo \$$f;; esac; done") && \
	if [ -n "$$new" ]; then echo "also:" $$new; inst="pkcon -y install-local $$(echo $$new) &&"; else inst=; fi && \
	ssh -t $(PHONE) devel-su sh -c "'$$inst rpm -U --force $${rpm##*/}'" && \
	ssh $(PHONE) rm$$files && echo "installed on $(PHONE): now tenrai-switch pipewire there"

check:
	@rc=0; test/check.sh check || rc=1; test/secrets.sh || rc=1; exit $$rc

secrets:
	test/secrets.sh

check-baseline:
	BASELINE=1 test/check.sh check

test:
	@rc=0; test/check.sh test || rc=1; sh test/bt-switch.sh || rc=1; \
	lua test/policy-usb.lua || rc=1; sh test/replug.sh || rc=1; sh test/alarm.sh || rc=1; \
	test/policy-check.sh || rc=1; \
	test/phone-sim.sh || rc=1; test/phone-sim.sh -p xqbt52 || rc=1; exit $$rc

sim:
	test/phone-sim.sh -p $(or $(SIM),jp2601) $(CASE)

test-baseline:
	BASELINE=1 test/check.sh test

fuzz:
	test/fuzz.sh run 60

clean:
	rm -rf build .rpm build-*.log
