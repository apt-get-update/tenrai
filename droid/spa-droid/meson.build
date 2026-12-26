# SPDX-FileCopyrightText: Copyright (c) 2026 misc-de
# SPDX-License-Identifier: MIT
project('spa-droid', 'c',
  version : '0.1',
  meson_version : '>=1.1',
  default_options : ['c_std=gnu11', 'warning_level=1'])

# Tenrai: Jolla's droid sources (the submodule) and the AOSP headers sit
# next to this directory, in droid/.
fs = import('fs')
droid_dir = fs.parent(meson.project_source_root())
droid_root = get_option('droid_src')
if droid_root == ''
  droid_root = droid_dir / 'pulseaudio-modules-droid'
endif
droid_src = droid_root / 'src'

if not fs.is_dir(droid_src / 'common')
  error('droid sources not found at ' + droid_src + '/common: run "git submodule update --init"')
endif

cc = meson.get_compiler('c')
expat_dep = dependency('expat')
# No more libpulse: the 14 small things it was needed for (channel maps,
# sample formats, a tiny property list) now live in compat/pa-audio.c. The
# libpulse headers stay in use - the types have to match - only the code is
# ours now.
libpulse_dep = dependency('libpulse', required : false)
pulse_inc = include_directories()
hybris_dep = cc.find_library('hybris-common', required : false)
hw_dep = cc.find_library('hardware', required : false)

# The phone: its Android version, with that version's headers (the HAL's structs differ).
# jp2601: Jolla Phone 2026, MediaTek. xqbt52: Sony Xperia 10 III, Qualcomm.
device = get_option('device')
android = { 'jp2601' : ['16', 'android-headers'], 'xqbt52' : ['11', 'android-headers-11'] }[device]
android_inc = include_directories(droid_dir / android[1])
if device == 'xqbt52'
  add_project_arguments('-DDROID_QCOM', language : 'c')
endif

add_project_arguments(
  ['-DANDROID_VERSION_MAJOR=' + android[0], '-DANDROID_VERSION_MINOR=0', '-DANDROID_VERSION_PATCH=0',
   '-DHAVE_CONFIG_H', '-Wno-attributes', '-Wno-error=incompatible-pointer-types', '-Wno-int-conversion', '-Wno-unused-parameter'],
  language : 'c')

# config.h from the device's own headers, as Jolla's pulseaudio-modules-droid does
# (Tenrai: the enums differ between Android versions; compat/config.h was Halium 11's).
cdata = configuration_data()
cdata.set_quoted('PACKAGE_VERSION', 'tenrai')
cdata.set_quoted('VERSION', 'tenrai-0.1')
cdata.set_quoted('DROID_DEVICE_STRING', device)
foreach e : ['AUDIO_DEVICE_IN_FM_RX', 'AUDIO_DEVICE_IN_FM_RX_A2DP', 'AUDIO_SOURCE_ECHO_REFERENCE', 'AUDIO_SOURCE_FM_TUNER', 'AUDIO_SOURCE_FM_RX', 'AUDIO_SOURCE_FM_RX_A2DP', 'AUDIO_OUTPUT_FLAG_COMPRESS_PASSTHROUGH', 'AUDIO_OUTPUT_FLAG_GAPLESS_OFFLOAD', 'AUDIO_OUTPUT_FLAG_SPATIALIZER', 'AUDIO_OUTPUT_FLAG_ULTRASOUND', 'AUDIO_OUTPUT_FLAG_BIT_PERFECT', 'AUDIO_CHANNEL_IN_VOICE_CALL_MONO', 'AUDIO_CHANNEL_IN_VOICE_UPLINK_MONO', 'AUDIO_CHANNEL_IN_VOICE_DNLINK_MONO', 'AUDIO_FORMAT_PCM_OFFLOAD', 'AUDIO_FORMAT_FLAC', 'AUDIO_FORMAT_OPUS']
  if cc.has_header_symbol('system/audio.h', e, include_directories : android_inc, prefix : '#include <android-config.h>')
    cdata.set('HAVE_ENUM_' + e, 1)
    cdata.set('STRING_ENTRY_IF_' + e, 'STRING_ENTRY(' + e + '),')
    cdata.set('FANCY_ENTRY_IF_' + e + '(n)', '{' + e + ', n},')
  else
    cdata.set('STRING_ENTRY_IF_' + e, '')
    cdata.set('FANCY_ENTRY_IF_' + e + '(n)', '')
  endif
endforeach
configure_file(output : 'config.h', configuration : cdata)

compat_inc = include_directories('compat', '.')
droid_inc  = include_directories(droid_src / 'common', droid_src / 'common/include')

# droid-util.c: PA graph functions are excluded reproducibly
droid_util_spa = custom_target('droid-util-spa.c',
  input : droid_src / 'common/droid-util.c',
  output : 'droid-util-spa.c',
  command : [find_program('tools/port-droid-util.py'), '@INPUT@', '@OUTPUT@'])

# config-parser-xml.c with our fix (patches/: upstream has the bug too)
config_parser_xml = custom_target('config-parser-xml.c',
  input : [droid_src / 'common/config-parser-xml.c', 'patches/config-parser-xml-overread.patch'],
  output : 'config-parser-xml.c',
  command : [find_program('patch'), '-s', '-o', '@OUTPUT@', '@INPUT0@', '@INPUT1@'])

# The part of common/ ported without PulseAudio
droid_common = static_library('droid-common',
  [ droid_util_spa,
    'compat/pa-compat.c',
    'compat/pa-containers.c',
    'compat/pa-audio.c',
    droid_src / 'common/sllist.c',
    droid_src / 'common/utils.c',
    droid_src / 'common/conversion.c',
    config_parser_xml,
    droid_src / 'common/droid-config.c' ],
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [expat_dep])

executable('dump-droid-config', 'tools/dump-droid-config.c',
  include_directories : [compat_inc, droid_inc, android_inc],
  link_with : droid_common,
  build_by_default : false)

# --- SPA-Plugin ---
spa_dep = dependency('libspa-0.2')
# The USB card's reservation in a call (src/droid-reserve.c). PipeWire itself
# links libdbus-1 on the phone; the connection comes from its dbus support.
dbus_dep = dependency('dbus-1')

# -z nodelete: the plugin must never be unloaded.
#
# PipeWire drops an SPA plugin once nothing uses it any more - which happens
# whenever WirePlumber restarts and the nodes go away. That takes libhybris'
# Android linker state with it, and creating the nodes again re-initialises it
# inside a process that has meanwhile filled its address space (Bluetooth
# codecs, for one). The linker does not get the region it wants and faults, and
# the whole daemon goes down. Keeping the library resident keeps that state
# alive for the life of the process, which is what libhybris expects.
shared_module('spa-droid',
  ['src/droid-device.c', 'src/droid-pcm.c', 'src/droid-reserve.c'],
  name_prefix : 'lib',
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [spa_dep, dbus_dep, hybris_dep, hw_dep,
                  cc.find_library('pthread', required : false)],
  link_args : ['-Wl,-z,nodelete'],
  link_with : droid_common,
  install : false)

# --- tests ---
#
# The test includes droid-device.c, so it needs the same surroundings as the
# plugin. It opens no HAL: what it exercises are the decisions, not the device.
droid_device_test = executable('test-droid-device',
  'tests/test-droid-device.c',
  c_args : ['-DTEST_FIXTURE="' + meson.current_source_dir() / 'tests/audio-policy-fixture.xml' + '"',
            '-DTEST_FIXTURE_NO_PRIMARY="' + meson.current_source_dir() / 'tests/audio-policy-no-primary.xml' + '"',
            '-DTEST_FIXTURE_TOO_MANY="' + meson.current_source_dir() / 'tests/audio-policy-too-many.xml' + '"',
            '-DTEST_FIXTURE_FAST="' + meson.current_source_dir() / 'tests/audio-policy-fast.xml' + '"'],
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [spa_dep, hybris_dep, hw_dep,
                  cc.find_library('m', required : false),
                  cc.find_library('pthread', required : false)],
  link_with : droid_common,
  build_by_default : false)
test('droid-device', droid_device_test)

# The node's test links the configuration parser and our own compat code, but
# NOT droid-util - the HAL half is replaced by tests/hal-stub.c. Linking both
# would be two definitions of every pa_droid_* function.
droid_config_only = static_library('droid-config-only',
  [ 'compat/pa-compat.c',
    'compat/pa-containers.c',
    'compat/pa-audio.c',
    droid_src / 'common/sllist.c',
    droid_src / 'common/utils.c',
    droid_src / 'common/conversion.c',
    config_parser_xml,
    droid_src / 'common/droid-config.c' ],
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [expat_dep, libpulse_dep])

droid_pcm_test = executable('test-droid-pcm',
  ['tests/test-droid-pcm.c', 'tests/hal-stub.c'],
  c_args : ['-DTEST_FIXTURE="' + meson.current_source_dir() / 'tests/audio-policy-fixture.xml' + '"',
            '-DTEST_FIXTURE_NO_PRIMARY="' + meson.current_source_dir() / 'tests/audio-policy-no-primary.xml' + '"',
            '-DTEST_FIXTURE_FAST="' + meson.current_source_dir() / 'tests/audio-policy-fast.xml' + '"',
            '-DTEST_FIXTURE_USB="' + meson.current_source_dir() / 'tests/audio-policy-usb.xml' + '"'],
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [spa_dep, hybris_dep, hw_dep,
                  cc.find_library('m', required : false),
                  cc.find_library('dl', required : false),
                  cc.find_library('pthread', required : false)],
  link_with : droid_config_only,
  build_by_default : false)
test('droid-pcm', droid_pcm_test)

# The reservation against a real bus: a private one from dbus-run-session, with
# a stand-in for WirePlumber's side of the protocol on a second connection.
droid_reserve_test = executable('test-droid-reserve',
  ['tests/test-droid-reserve.c', 'src/droid-reserve.c'],
  include_directories : include_directories('src'),
  dependencies : [spa_dep, dbus_dep],
  build_by_default : false)
dbus_run_session = find_program('dbus-run-session', required : false)
if dbus_run_session.found()
  test('droid-reserve', dbus_run_session, args : ['--', droid_reserve_test])
else
  # Without it the test finds no bus and fails: visible, not skipped.
  test('droid-reserve', droid_reserve_test)
endif

compat_test = executable('test-compat',
  'tests/test-compat.c',
  include_directories : [compat_inc, droid_inc, android_inc],
  dependencies : [spa_dep, cc.find_library('pthread', required : false)],
  link_with : droid_common,
  build_by_default : false)
test('compat', compat_test)

executable('probe-droid-device', 'tools/probe-droid-device.c',
  dependencies : [spa_dep, cc.find_library('dl', required : false)],
  build_by_default : false)

executable('probe-droid-hal', 'tools/probe-droid-hal.c',
  include_directories : [compat_inc, droid_inc, android_inc],
  link_with : droid_common,
  dependencies : [hybris_dep, hw_dep,
                  cc.find_library('pthread', required : false)],
  build_by_default : false)

executable('probe-droid-node', 'tools/probe-droid-node.c',
  dependencies : [spa_dep, cc.find_library('dl', required : false)],
  build_by_default : false)

# A SCO link of our own, with no PipeWire in between - see tools/probe-bt-sco.c
# probe-bt-sco: needs libbluetooth (not in the Sailfish SDK)

# Does the HAL play to Bluetooth SCO when it is handed the device directly?
executable('probe-bt-sco-out', 'tools/probe-bt-sco-out.c',
  include_directories : [compat_inc, droid_inc, android_inc],
  link_with : droid_common,
  dependencies : [hybris_dep, hw_dep,
                  cc.find_library('m', required : false),
                  cc.find_library('pthread', required : false)],
  build_by_default : false)

executable('probe-bt-sco-in', 'tools/probe-bt-sco-in.c',
  include_directories : [compat_inc, droid_inc, android_inc],
  link_with : droid_common,
  dependencies : [hybris_dep, hw_dep,
                  cc.find_library('m', required : false),
                  cc.find_library('pthread', required : false)],
  build_by_default : false)
