# Copyright © 2026 the ps4-uefi authors
# SPDX-License-Identifier: MIT

libamdgpuwinsys = static_library(
  'amdgpuwddmwinsys',
  files(
    'amdgpu_wddm_bo.c', 'amdgpu_wddm_cs.c', 'amdgpu_wddm_kmt.c', 'amdgpu_wddm_kmt.h',
    'amdgpu_wddm_public.h', 'amdgpu_wddm_surface.c', 'amdgpu_wddm_winsys.c',
    'amdgpu_wddm_winsys.h',
    # The caps-blob parser shared with RADV's WDDM2 winsys (MIT, no Windows dependency).
    '../../../../amd/vulkan/winsys/wddm2/radv_wddm2_caps.c',
  ),
  include_directories : [
    inc_amd, inc_gallium, inc_gallium_aux, inc_include, inc_src, inc_amd_common,
    include_directories('../../../../amd/vulkan'),
  ],
  gnu_symbol_visibility : 'hidden',
  link_with : libamdgpu_addrlib,
  dependencies : [idep_amd_generated_headers, idep_mesautil],
)

# On-console winsys test (ps4-uefi windows/ps4gpu/umd/RADEONSI.md, M2): rsitest.exe bo
rsitest = executable(
  'rsitest',
  files('tests/rsitest.c'),
  include_directories : [
    inc_amd, inc_gallium, inc_gallium_aux, inc_include, inc_src, inc_amd_common,
    include_directories('.', '../../../../amd/vulkan'),
  ],
  link_with : [libamdgpuwinsys, libamd_common, libamdgpu_addrlib],
  dependencies : [idep_amd_generated_headers, idep_mesautil],
  build_by_default : false,
)
