#!/bin/sh
# Cross-builds Tenrai for the phone (aarch64) on the PC:
#   build/droid/libspa-droid.so                     the droid SPA plugin, Jolla Phone 2026
#   build/droid-xqbt52/libspa-droid.so              the same for the Sony Xperia 10 III
#   build/sailfish/libwireplumber-module-sailfish.so the Sailfish glue
#   TARGET   Sailfish SDK target with pipewire-devel and wireplumber-devel unpacked in it
#   LINKROOT sysroot with the phone's glibc and glib for linking
#   PHONE    ssh host to copy libhardware and libhybris-common from (once)
set -e
cd "$(dirname "$0")"
D=$PWD
TARGET=${TARGET:-$HOME/SailfishOS/mersdk/targets/SailfishOS-5.1.0.11-aarch64.default}
LINKROOT=${LINKROOT:-$D/../ryugin/.sysroot}
PHONE=${PHONE:-jolla}
C=$D/.cross

if [ ! -e "$C/libhardware.so" ]; then
	mkdir -p "$C"
	scp -q "$PHONE:/usr/lib64/libhardware.so.2" "$PHONE:/usr/lib64/libhybris-common.so.1" "$C/"
	ln -sf libhardware.so.2 "$C/libhardware.so"
	ln -sf libhybris-common.so.1 "$C/libhybris-common.so"
fi

printf '#!/bin/sh\nPKG_CONFIG_SYSROOT_DIR=%s PKG_CONFIG_LIBDIR=%s/usr/lib64/pkgconfig:%s/usr/share/pkgconfig exec pkg-config "$@"\n' \
	"$TARGET" "$TARGET" "$TARGET" > "$C/pkg-config"
chmod +x "$C/pkg-config"
cat > "$C/cross.ini" <<INI
[binaries]
c = 'aarch64-linux-gnu-gcc'
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = '$C/pkg-config'
[built-in options]
c_args = ['--sysroot=$TARGET', '-isystem', '$TARGET/usr/include']
c_link_args = ['--sysroot=$LINKROOT', '-B$LINKROOT/usr/lib64', '-L$LINKROOT/usr/lib64', '-L$C', '-Wl,-rpath-link,$LINKROOT/usr/lib64']
[properties]
sys_root = '$TARGET'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
INI

for p in droid:droid/spa-droid droid-xqbt52:droid/spa-droid sailfish:sailfish; do
	b=build/${p%%:*}
	case $p in *xqbt52*) o=-Ddevice=xqbt52 ;; *) o= ;; esac
	[ -d "$b" ] || meson setup "$b" "${p#*:}" --cross-file "$C/cross.ini" $o
	ninja -C "$b"
done
