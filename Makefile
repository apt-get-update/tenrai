# Tenrai: PipeWire for the Jolla phone. `make help` lists the targets.
# PHONE: ssh host of the phone (default jolla).
PHONE ?= jolla

.PHONY: help package phone phone-install check check-baseline test test-baseline fuzz secrets clean

help:
	@echo "make package         cross-build and pack RPMS/tenrai-*.aarch64.rpm (make phone: the same)"
	@echo "make phone-install   copy it to PHONE and reinstall it (devel-su asks the password)"
	@echo "make check           static, fast (shellcheck, luacheck, spa-json, tools), then make secrets; fails on a new finding"
	@echo "make secrets         gitleaks: the git history, the changes and the new files (.gitleaksignore)"
	@echo "make test            runs code on the PC: -fanalyzer, ASan/UBSan and TSan tests, fuzz corpus replay"
	@echo "make fuzz            the two libFuzzer harnesses, 60 s each (new inputs: build/check/fuzz/)"
	@echo "make check-baseline  accept the current findings as known (test/check.baseline; test-baseline: test/test.baseline)"
	@echo "make clean           remove the build leftovers (the packages in RPMS/ stay)"

package:
	./package.sh

phone: package

# PipeWire, WirePlumber and fdk-aac first, when PHONE lacks them or has older ones (pkcon finds
# their libraries in the repos); then Tenrai, --force: its version stays the same between builds.
DEPS = pipewire/RPMS/fdk-aac-free-[0-9]*.aarch64.rpm pipewire/RPMS/pipewire-[0-9]*.aarch64.rpm \
	wireplumber/RPMS/wireplumber-[0-9]*.aarch64.rpm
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
	@rc=0; test/check.sh test || rc=1; sh test/bt-switch.sh || rc=1; exit $$rc

test-baseline:
	BASELINE=1 test/check.sh test

fuzz:
	test/fuzz.sh run 60

clean:
	rm -rf build .rpm build-*.log
