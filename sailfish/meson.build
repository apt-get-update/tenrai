# SPDX-License-Identifier: MIT
project('tenrai-sailfish', 'c',
  version : '0.1',
  meson_version : '>=1.1',
  default_options : ['c_std=gnu11', 'warning_level=2'])

add_project_arguments('-Wno-unused-parameter', language : 'c')

shared_module('wireplumber-module-sailfish', 'module-sailfish.c',
  name_prefix : 'lib',
  dependencies : [dependency('wireplumber-0.5'), dependency('gio-2.0'),
                  meson.get_compiler('c').find_library('m')])
