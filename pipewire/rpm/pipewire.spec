Name:       pipewire
Summary:    Audio server, built for Sailfish OS (Tenrai)
Version:    1.6.12
Release:    3
License:    MIT and LGPLv2+
URL:        https://pipewire.org
Source0:    %{name}-%{version}.tar.bz2
# CVE-2026-14330: bound alloca sizes (upstream ed2c0ad4, by hand). sfdk skips
# the prep section: ../../sfdk-build.sh applies the Patch lines to a copy of upstream/.
Patch0:     0001-CVE-2026-14330-bound-alloca-sizes.patch
BuildRequires: meson >= 0.61.1
BuildRequires: ninja
BuildRequires: gcc-c++
BuildRequires: pkgconfig(dbus-1)
BuildRequires: pkgconfig(glib-2.0)
BuildRequires: pkgconfig(gio-2.0)
BuildRequires: pkgconfig(alsa)
BuildRequires: pkgconfig(libudev)
BuildRequires: pkgconfig(bluez)
BuildRequires: pkgconfig(sbc)
BuildRequires: pkgconfig(fdk-aac)
BuildRequires: pkgconfig(sndfile)
BuildRequires: pkgconfig(libpulse)
BuildRequires: pkgconfig(readline)

%description
PipeWire, a server for audio streams with a PulseAudio-compatible server
(pipewire-pulse). Installed switched off: nothing starts it by itself.

%package devel
Summary:    PipeWire development files
Requires:   %{name} = %{version}-%{release}

%description devel
Headers and pkg-config files for building against PipeWire and SPA.

%prep
%autosetup -p1 -n %{name}-%{version}/upstream

%build
# Audio only: no video, no JACK, no session manager (WirePlumber is its own package),
# no systemd units (Sailfish's systemd is 238; Tenrai starts it by hand while testing).
%meson \
    -Ddocs=disabled -Dman=disabled -Dexamples=disabled -Dtests=disabled \
    -Dinstalled_tests=disabled -Dsession-managers=[] \
    -Dgstreamer=disabled -Dgstreamer-device-provider=disabled \
    -Dlibsystemd=disabled -Dlogind=disabled \
    -Dsystemd-system-service=disabled -Dsystemd-user-service=disabled \
    -Dselinux=disabled -Dpipewire-alsa=disabled -Dpipewire-jack=disabled \
    -Dpipewire-v4l2=disabled -Djack-devel=false -Djack=disabled \
    -Dalsa=enabled -Dudev=enabled -Ddbus=enabled \
    -Dbluez5=enabled -Dbluez5-backend-ofono=enabled \
    -Dbluez5-backend-hsp-native=disabled -Dbluez5-backend-hfp-native=disabled \
    -Dbluez5-backend-native-mm=disabled -Dbluez5-backend-hsphfpd=disabled \
    -Dbluez5-codec-aptx=disabled -Dbluez5-codec-ldac=disabled \
    -Dbluez5-codec-ldac-dec=disabled -Dbluez5-codec-aac=enabled \
    -Dbluez5-codec-lc3plus=disabled -Dbluez5-codec-opus=disabled \
    -Dbluez5-codec-lc3=disabled -Dbluez5-codec-g722=disabled \
    -Dbluez5-plc-spandsp=disabled \
    -Dlibcamera=disabled -Dv4l2=disabled -Dvulkan=disabled -Dffmpeg=disabled \
    -Dpw-cat-ffmpeg=disabled -Devl=disabled -Dtest=disabled \
    -Dvideoconvert=disabled -Dvideotestsrc=disabled \
    -Dsdl2=disabled -Dsndfile=enabled -Dlibpulse=enabled -Dlibmysofa=disabled \
    -Droc=disabled -Davahi=disabled -Decho-cancel-webrtc=disabled -Dlibusb=disabled \
    -Draop=disabled -Dlv2=disabled -Dx11=disabled -Dx11-xfixes=disabled \
    -Dlibcanberra=disabled -Dlegacy-rtkit=false -Davb=disabled -Dflatpak=disabled \
    -Dreadline=enabled -Dgsettings=disabled -Dgsettings-pulse-schema=disabled \
    -Dcompress-offload=disabled -Dpam-defaults-install=false -Drlimits-install=false \
    -Dopus=disabled -Dlibffado=disabled -Dsnap=disabled -Debur128=disabled \
    -Dfftw=disabled -Donnxruntime=disabled
%meson_build

%install
%meson_install
# Leave the phone as it is: no ALSA default pointing at PipeWire, no udev rules.
rm -rf %{buildroot}%{_datadir}/alsa %{buildroot}%{_libdir}/alsa-lib %{buildroot}/usr/lib/udev
%find_lang %{name} || touch %{name}.lang

%files -f %{name}.lang
%license COPYING LICENSE
%{_bindir}/*
%{_libdir}/libpipewire-0.3.so.*
%{_libdir}/pipewire-0.3
%{_libdir}/spa-0.2
%{_datadir}/pipewire
%{_datadir}/spa-0.2
%{_datadir}/alsa-card-profile

%files devel
%{_includedir}/pipewire-0.3
%{_includedir}/spa-0.2
%{_libdir}/libpipewire-0.3.so
%{_libdir}/pkgconfig/*.pc
