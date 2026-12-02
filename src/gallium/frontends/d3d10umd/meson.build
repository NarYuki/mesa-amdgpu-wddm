inc_d3d10umd = include_directories('.')
_c_args_d3d10umd = []

_files_d3d10umd_hw = []
_inc_d3d10umd_hw = []
if with_radeonsi_wddm
  _c_args_d3d10umd += '-DD3D10UMD_HW_SCREEN'
  _files_d3d10umd_hw = files('WddmSurface.cpp', 'WindowBridge.cpp')
  _inc_d3d10umd_hw = [inc_gallium_winsys]
endif

if cc.get_argument_syntax() == 'gcc'
  _c_args_d3d10umd += '-Wno-unknown-pragmas'
endif

libd3d10umd = static_library(
  'd3d10umd',
  files(
    'Adapter.cpp',
    'Debug.cpp',
    'Device.cpp',
    'Draw.cpp',
    'DxgiFns.cpp',
    'Format.cpp',
    'InputAssembly.cpp',
    'OutputMerger.cpp',
    'Query.cpp',
    'Rasterizer.cpp',
    'Resource.cpp',
    'Shader.cpp',
    'ShaderDump.cpp',
    'ShaderParse.c',
    'ShaderTGSI.c',
    'D3DKMT.cpp',
  ) + _files_d3d10umd_hw,
  c_args : _c_args_d3d10umd,
  cpp_args : _c_args_d3d10umd,
  include_directories : [
    inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_winddk,
  ] + _inc_d3d10umd_hw,
  dependencies: idep_mesautilformat,
)
