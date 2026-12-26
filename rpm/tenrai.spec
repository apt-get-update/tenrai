# Packs what build.sh cross-built: see package.sh.
Name:       tenrai
Summary:    PipeWire on Sailfish OS: the droid plugin, the Sailfish module, the switch
Version:    0.4.0
Release:    1
License:    MIT and LGPLv2+
URL:        https://git.neptune.one/dragon/tenrai
AutoReqProv: no
Requires:   pipewire >= 1.6.12-3
Requires:   wireplumber >= 0.5.19-2
# PipeWire's AAC codec for Bluetooth (in no Sailfish repo). Named here so Harpoon takes the
# release's fdk-aac-free RPM too: it installs only what the app's package names.
Requires:   fdk-aac-free >= 2.0.3
Requires:   systemd
# The volume steps and levels the glue module reads: /etc/pulse and /var/lib/nemo-pulseaudio-parameters.
Requires:   droid-config-pulseaudio-settings
# The phones it has a droid plugin for: Jolla Phone 2026, Sony Xperia 10 III.
Requires:   (droid-hal-version-jp2601 or droid-hal-version-xqbt52)
# The Sounds row: jolla-settings, and Nemo.DBus to call systemd.
Requires:   jolla-settings
Requires:   nemo-qml-plugin-dbus-qt5

%global debug_package %{nil}
%global __os_install_post %{nil}

%description
Plays and records through the phone's Android audio HAL with PipeWire, and
speaks to lipstick, ohmd and ngfd as PulseAudio did. Installed, nothing
changes: "tenrai-switch pipewire" makes it the sound server, "tenrai-switch
pulseaudio" goes back. The Patchmanager patch "Tenrai: sound server in
Sounds" puts the same switch in Settings → Sounds.

%install
R=%{tenrai_root}
# A folder for each phone, by its MER_HA_DEVICE (tenrai-pipewire.service).
install -Dm755 $R/build/droid/libspa-droid.so %{buildroot}%{_libdir}/spa-0.2/tenrai/jp2601/droid/libspa-droid.so
install -Dm755 $R/build/droid-xqbt52/libspa-droid.so %{buildroot}%{_libdir}/spa-0.2/tenrai/xqbt52/droid/libspa-droid.so
install -Dm755 $R/build/sailfish/libwireplumber-module-sailfish.so %{buildroot}%{_libdir}/wireplumber-0.5/libwireplumber-module-sailfish.so
aarch64-linux-gnu-strip --strip-unneeded %{buildroot}%{_libdir}/spa-0.2/tenrai/*/droid/*.so %{buildroot}%{_libdir}/wireplumber-0.5/*.so
install -Dm644 $R/droid/wireplumber/droid.lua %{buildroot}%{_datadir}/wireplumber/scripts/monitors/droid.lua
install -Dm644 $R/sailfish/policy.lua %{buildroot}%{_datadir}/wireplumber/scripts/tenrai/policy.lua
cp -r $R/dist/pipewire $R/dist/wireplumber %{buildroot}%{_datadir}/
install -Dm644 -t %{buildroot}%{_userunitdir} $R/dist/systemd/*.service
install -Dm644 $R/dist/systemd/90-tenrai.conf %{buildroot}%{_datadir}/tenrai/90-tenrai.conf
install -Dm755 $R/dist/tenrai-switch %{buildroot}%{_bindir}/tenrai-switch
install -Dm755 $R/dist/tenrai-policy-check %{buildroot}%{_datadir}/tenrai/policy-check
install -Dm644 $R/dist/settings/tenrai.json %{buildroot}%{_datadir}/jolla-settings/entries/tenrai.json
install -Dm644 -t %{buildroot}%{_datadir}/jolla-settings/pages/tenrai $R/dist/settings/*.qml
# The Sounds row's text: catalog "tenrai", loaded by jolla-settings from tenrai.json (as Jolla's own
# sounds.json loads settings-system). Qt 5's lrelease: Settings runs on Qt 5.
mkdir -p %{buildroot}%{_datadir}/translations
lrelease-qt5 -silent -idbased $R/dist/translations/tenrai.ts -qm %{buildroot}%{_datadir}/translations/tenrai_eng_en.qm
for t in $R/dist/translations/tenrai-*.ts; do
	lrelease-qt5 -silent -idbased "$t" -qm %{buildroot}%{_datadir}/translations/$(basename "$t" .ts).qm
done
install -Dm644 -t %{buildroot}%{_datadir}/patchmanager/patches/tenrai-sounds $R/dist/patchmanager/tenrai-sounds/*
install -Dm644 $R/dist/applications/tenrai.desktop %{buildroot}%{_datadir}/applications/tenrai.desktop
for s in 86 108 128 172; do
	install -Dm644 $R/dist/icons/${s}x${s}/tenrai.png %{buildroot}%{_datadir}/icons/hicolor/${s}x${s}/apps/tenrai.png
done
install -Dm644 $R/droid/spa-droid/NOTICE %{buildroot}%{_datadir}/licenses/%{name}/NOTICE

%post
# A first install: PipeWire for every user. Only the drop-in, as the user, so
# it is theirs; the trigger below, which runs next, switches them. An upgrade
# keeps their choice.
if [ "$1" -eq 1 ]; then
	for h in /home/*; do
		[ -d "$h/.config" ] || continue
		u=$(stat -c %U "$h")
		[ "$u" = root ] && continue
		su -s /bin/sh "$u" -c 'd="$HOME/.config/systemd/user/pulseaudio.service.d"; mkdir -p "$d" && ln -sf /usr/share/tenrai/90-tenrai.conf "$d/90-tenrai.conf"' >/dev/null 2>&1 || :
	done
fi

%preun
# Removed while switched: PulseAudio must come back (Sailfish has one user).
if [ $1 -eq 0 ]; then rm -f /home/*/.config/systemd/user/pulseaudio.service.d/90-tenrai.conf; fi
# The Sounds patch uses pages/tenrai: take it off first, or Settings → Sounds breaks.
if [ $1 -eq 0 ] && [ -x /usr/sbin/patchmanager ]; then /usr/sbin/patchmanager -u tenrai-sounds >/dev/null 2>&1 || :; fi

%triggerin -- pipewire, wireplumber
# New daemons on disk, old ones still running: restart them for every user who
# has switched (tenrai-switch is idempotent). Also runs when tenrai itself is installed.
for f in /home/*/.config/systemd/user/pulseaudio.service.d/90-tenrai.conf; do
	[ -e "$f" ] || continue
	su -s /bin/sh "$(stat -c %U "$f")" -c "/usr/bin/tenrai-switch pipewire" >/dev/null 2>&1 || :
done

%files
%{_libdir}/spa-0.2/tenrai
%{_libdir}/wireplumber-0.5/libwireplumber-module-sailfish.so
%{_datadir}/wireplumber/scripts/monitors/droid.lua
%{_datadir}/wireplumber/scripts/tenrai
%{_datadir}/wireplumber/wireplumber.conf.d/40-tenrai.conf
%{_datadir}/pipewire/pipewire.conf.d/40-tenrai.conf
%{_datadir}/pipewire/pipewire-pulse.conf.d/40-tenrai.conf
%{_userunitdir}/tenrai-*.service
%{_datadir}/tenrai
%{_bindir}/tenrai-switch
%{_datadir}/jolla-settings/entries/tenrai.json
%{_datadir}/jolla-settings/pages/tenrai
%{_datadir}/translations/tenrai*.qm
%{_datadir}/patchmanager/patches/tenrai-sounds
%{_datadir}/applications/tenrai.desktop
%{_datadir}/icons/hicolor/*/apps/tenrai.png
%{_datadir}/licenses/%{name}
