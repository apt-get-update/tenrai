Name:       wireplumber
Summary:    Session manager for PipeWire, built for Sailfish OS (Tenrai)
Version:    0.5.19
Release:    2
License:    MIT
URL:        https://pipewire.pages.freedesktop.org/wireplumber/
Source0:    %{name}-%{version}.tar.bz2
# A call moved to another output played on both (our fix, not upstream yet).
# sfdk skips the prep section: ../../sfdk-build.sh applies it.
Patch0:     0001-role-link-local.patch
BuildRequires: meson >= 0.59.0
BuildRequires: ninja
BuildRequires: gcc-c++
BuildRequires: pkgconfig(glib-2.0) >= 2.68
BuildRequires: pkgconfig(gio-2.0)
BuildRequires: pkgconfig(gmodule-2.0)
BuildRequires: pkgconfig(gobject-2.0)
BuildRequires: pkgconfig(libpipewire-0.3) >= 1.0.2
BuildRequires: pkgconfig(lua)

%description
WirePlumber, the session manager that links PipeWire's devices and streams.
Installed switched off: nothing starts it by itself.

%package devel
Summary:    WirePlumber development files
Requires:   %{name} = %{version}-%{release}

%description devel
Headers and pkg-config files for building against WirePlumber.

%prep
%autosetup -p1 -n %{name}-%{version}/upstream

%build
# No systemd units (Sailfish's systemd is 238; Tenrai starts it by hand while testing).
%meson \
    -Dintrospection=disabled -Ddoc=disabled -Delogind=disabled -Dsystemd=disabled \
    -Dsystemd-system-service=false -Dsystemd-user-service=false \
    -Dsystem-lua=true -Dtests=false -Ddbus-tests=false
%meson_build

%install
%meson_install
rm -rf %{buildroot}%{_docdir} %{buildroot}%{_datadir}/bash-completion %{buildroot}%{_datadir}/zsh
%find_lang %{name} || touch %{name}.lang

%files -f %{name}.lang
%license LICENSE
%{_bindir}/*
%{_libdir}/libwireplumber-0.5.so.*
%{_libdir}/wireplumber-0.5
%{_datadir}/wireplumber

%files devel
%{_includedir}/wireplumber-0.5
%{_libdir}/libwireplumber-0.5.so
%{_libdir}/pkgconfig/*.pc
