# Copyright © 2021 VMware, Inc
# Copyright © 2018 Intel Corporation
# SPDX-License-Identifier: MIT

libgallium_d3d10_def = custom_target(
  'd3d10.def',
  input: 'd3d10.def.in',
  output : 'd3d10.def',
  command : gen_vs_module_defs_normal_command,
)

gallium_d3d10_name = get_option('gallium-d3d10-dll-name')
if with_radeonsi_wddm
  _d3d10_target_src = ['d3d10_radeonsi.c']
  _d3d10_target_libs = [libgallium, libgalliumvl]
  _d3d10_target_deps = [dep_ws2_32, idep_nir, driver_radeonsi, idep_mesautil, idep_xmlconfig]
else
  _d3d10_target_src = ['d3d10_gdi.c']
  _d3d10_target_libs = [libgallium, libwsgdi]
  _d3d10_target_deps = [dep_ws2_32, idep_nir, driver_swrast, idep_mesautil]
endif
libgallium_d3d10 = shared_library(
  gallium_d3d10_name,
  _d3d10_target_src,
  vs_module_defs : libgallium_d3d10_def,
  include_directories : [
    inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_d3d10umd, inc_gallium_winsys, inc_gallium_winsys_sw, inc_gallium_drivers, inc_winddk
  ],
  link_whole : [libd3d10umd],
  link_with : _d3d10_target_libs,
  dependencies : _d3d10_target_deps,
  name_prefix: '',
  install : true,
)

if with_tests
  test(
    'd3d10',
    executable(
      'test_d3d10',
      files('tests/tri.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      dependencies : [cpp.find_library('d3d11')],
      link_with : [libgallium_d3d10],
    ),
    suite : ['d3d10'],
  )
endif

if with_radeonsi_wddm
  # First radeonsi jobs without the D3D runtime (RADEONSI.md M4): rsiclear.exe
  executable(
    'rsiclear',
    files('tests/rsi_clear.c'),
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_winsys],
    link_with : _d3d10_target_libs,
    dependencies : [_d3d10_target_deps, idep_mesautil],
    build_by_default : false,
  )
  # The full D3D path on the AMD adapter (M4): rsid3d11.exe
  executable(
    'rsid3d11',
    files('tests/rsi_d3d11_clear.c'),
    link_args : ['d3d11.lib', 'dxgi.lib', 'dxguid.lib', 'psapi.lib'],
    build_by_default : false,
  )
endif
if with_radeonsi_wddm
  # D3D11 draws, a swapchain frame loop and a soak (toward DWM): rsid3d11draw.exe
  executable(
    'rsid3d11draw',
    files('tests/rsi_d3d11_draw.c'),
    link_args : ['d3d11.lib', 'dxgi.lib', 'dxguid.lib', 'psapi.lib', 'user32.lib', 'gdi32.lib', 'advapi32.lib'],
    build_by_default : false,
  )
endif
