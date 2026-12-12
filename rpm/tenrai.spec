# Packs what build.sh cross-built: see package.sh.
Name:       tenrai
Summary:    PipeWire on Sailfish OS: the droid plugin, the Sailfish module, the switch
Version:    0.1.2
Release:    1
License:    MIT and LGPLv2+
URL:        https://git.neptune.one/dragon/tenrai
AutoReqProv: no
Requires:   pipewire >= 1.6.12-3
Requires:   wireplumber >= 0.5.19
Requires:   systemd
# The volume steps and levels the glue module reads: /etc/pulse and /var/lib/nemo-pulseaudio-parameters.
Requires:   droid-config-pulseaudio-settings

%global debug_package %{nil}
%global __os_install_post %{nil}

%description
Plays and records through the phone's Android audio HAL with PipeWire, and
speaks to lipstick, ohmd and ngfd as PulseAudio did. Installed, nothing
changes: "tenrai-switch pipewire" makes it the sound server, "tenrai-switch
pulseaudio" goes back.

%install
R=%{tenrai_root}
install -Dm755 $R/build/droid/libspa-droid.so %{buildroot}%{_libdir}/spa-0.2/droid/libspa-droid.so
install -Dm755 $R/build/sailfish/libwireplumber-module-sailfish.so %{buildroot}%{_libdir}/wireplumber-0.5/libwireplumber-module-sailfish.so
aarch64-linux-gnu-strip --strip-unneeded %{buildroot}%{_libdir}/spa-0.2/droid/*.so %{buildroot}%{_libdir}/wireplumber-0.5/*.so
install -Dm644 $R/droid/wireplumber/droid.lua %{buildroot}%{_datadir}/wireplumber/scripts/monitors/droid.lua
cp -r $R/dist/pipewire $R/dist/wireplumber %{buildroot}%{_datadir}/
install -Dm644 -t %{buildroot}%{_userunitdir} $R/dist/systemd/*.service
install -Dm644 $R/dist/systemd/90-tenrai.conf %{buildroot}%{_datadir}/tenrai/90-tenrai.conf
install -Dm755 $R/dist/tenrai-switch %{buildroot}%{_bindir}/tenrai-switch
install -Dm644 $R/droid/spa-droid/NOTICE %{buildroot}%{_datadir}/licenses/%{name}/NOTICE

%preun
# Removed while switched: PulseAudio must come back (Sailfish has one user).
if [ $1 -eq 0 ]; then rm -f /home/*/.config/systemd/user/pulseaudio.service.d/90-tenrai.conf; fi

%triggerin -- pipewire, wireplumber
# New daemons on disk, old ones still running: restart them for every user who
# has switched (tenrai-switch is idempotent). Also runs when tenrai itself is installed.
for f in /home/*/.config/systemd/user/pulseaudio.service.d/90-tenrai.conf; do
	[ -e "$f" ] || continue
	su -s /bin/sh "$(stat -c %U "$f")" -c "/usr/bin/tenrai-switch pipewire" >/dev/null 2>&1 || :
done

%files
%{_libdir}/spa-0.2/droid
%{_libdir}/wireplumber-0.5/libwireplumber-module-sailfish.so
%{_datadir}/wireplumber/scripts/monitors/droid.lua
%{_datadir}/wireplumber/wireplumber.conf.d/40-tenrai.conf
%{_datadir}/pipewire/pipewire.conf.d/40-tenrai.conf
%{_datadir}/pipewire/pipewire-pulse.conf.d/40-tenrai.conf
%{_userunitdir}/tenrai-*.service
%{_datadir}/tenrai
%{_bindir}/tenrai-switch
%{_datadir}/licenses/%{name}
