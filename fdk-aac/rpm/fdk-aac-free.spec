Name:       fdk-aac-free
Summary:    AAC codec library, built for Sailfish OS (Tenrai)
Version:    2.0.3
Release:    1
License:    FDK-AAC
URL:        https://gitlab.freedesktop.org/wtaymans/fdk-aac-stripped
Source0:    %{name}-%{version}.tar.bz2
BuildRequires: autoconf
BuildRequires: automake
BuildRequires: libtool
BuildRequires: gcc-c++

%description
Fraunhofer's AAC codec without the patent-encumbered parts, as Fedora ships
it. PipeWire uses it for AAC on Bluetooth headphones.

%package devel
Summary:    fdk-aac-free development files
Requires:   %{name} = %{version}-%{release}

%description devel
Headers and pkg-config file for building against fdk-aac.

%prep
%autosetup -n %{name}-%{version}/upstream

%build
autoreconf -fiv
%configure --disable-static
%make_build

%install
%make_install
rm -f %{buildroot}%{_libdir}/*.la

%files
%license NOTICE
%{_libdir}/libfdk-aac.so.*

%files devel
%{_includedir}/fdk-aac
%{_libdir}/libfdk-aac.so
%{_libdir}/pkgconfig/fdk-aac.pc
