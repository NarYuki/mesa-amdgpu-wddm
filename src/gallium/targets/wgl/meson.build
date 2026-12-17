# Copyright © Microsoft Corporation
# SPDX-License-Identifier: MIT

gallium_wgl_link_args = []

wgl_def = custom_target(
  'gallium_wgl.def',
  input: 'gallium_wgl.def.in',
  output : 'gallium_wgl.def',
  command : gen_vs_module_defs_normal_command,
)

gallium_wgl_name = get_option('gallium-wgl-dll-name')
_wgl_c_args = []
_wgl_vl = libgalliumvl_stub
_wgl_extra_deps = []
if with_radeonsi_wddm
  # radeonsi on the WDDM winsys as the OpenGL driver (wgl.c)
  _wgl_c_args += '-DGALLIUM_RADEONSI_WDDM'
  _wgl_vl = libgalliumvl
  _wgl_extra_deps += [driver_radeonsi, idep_xmlconfig]
endif
# The driver's version as a resource: applications read it from the OpenGL
# driver's file (Cinema 4D takes an AMD adapter whose driver file carries no
# version for a broken driver and turns its enhanced viewport off).
_wgl_ver = meson.project_version().split('-')[0].split('.')
_wgl_rc_conf = configuration_data()
_wgl_rc_conf.set('VER_MAJOR', _wgl_ver[0])
_wgl_rc_conf.set('VER_MINOR', _wgl_ver[1])
_wgl_rc_conf.set('VER_PATCH', _wgl_ver[2])
_wgl_rc_conf.set('NAME', gallium_wgl_name)
_wgl_rc = import('windows').compile_resources(configure_file(
  configuration : _wgl_rc_conf,
  input : 'gallium_wgl.rc.in',
  output : 'gallium_wgl.rc',
))

libgallium_wgl = shared_library(
  gallium_wgl_name,
  ['wgl.c', _wgl_rc],
  c_args : _wgl_c_args,
  vs_module_defs : wgl_def,
  include_directories : [
    inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_wgl, inc_gallium_winsys, inc_gallium_winsys_sw, inc_gallium_drivers,
  ],
  link_whole : [libwgl],
  link_with : [
    libgallium, libglsl, libmesa, libwsgdi, libglapi_bridge, libglapi, _wgl_vl,
  ],
  dependencies : [
    dep_ws2_32, idep_nir, idep_mesautil, driver_swrast,
    driver_d3d12, driver_zink, winsys_d3d12_wgl, _wgl_extra_deps
  ],
  link_args : gallium_wgl_link_args,
  name_prefix : '',
  install : true,
)
libgallium_wgl_build_dir = meson.current_build_dir()

shared_glapi_lib = libgallium_wgl
