# Changes for Nagi (amdgpu-wddm), 2026-12-13 to 2026-12-17: Copyright (c) 2026 D-Ogi. GNU LGPL 2.1 or later, see NOTICE.

project('dxil-spirv', ['cpp'], version : '0.0', meson_version : '>= 0.49', default_options : ['b_ndebug=if-release'])

dxil_spirv_compiler      = meson.get_compiler('cpp')
dxil_spirv_cpp_std       = 'c++14'
dxil_spirv_warning_level = '2' # Equivelant of -Wall -Wextra

add_project_arguments('-DAMD_EXTENSIONS',          language : 'cpp')
add_project_arguments('-DHAVE_LLVMBC',             language : 'cpp')
add_project_arguments('-DNOMINMAX',                language : 'cpp')

dxil_spirv_include_dirs = include_directories([
  'bc',
  'debug',
  'util',
  'third_party/bc-decoder',
  'third_party/glslang-spirv',
  'third_party/spirv-headers/include/spirv/unified1',
])

add_project_arguments(dxil_spirv_compiler.get_supported_arguments([
    '-Wno-missing-field-initializers',
    '-Wno-empty-body',
    '-Wno-unused-parameter',
    '-fno-exceptions',
    '-fvisibility=hidden',
    '/wd4267',   # Narrowing conversions
    '/wd4244',   # Narrowing conversions
    '/wd4996']), # Secure no warnings
  language : 'cpp')

dxil_spirv_src = [
  # dxil-spirv-c
  'dxil_spirv_c.cpp',

  # bc-decoder
  'third_party/bc-decoder/llvm_decoder.cpp',

  # glslang-spirv-builder
  'third_party/glslang-spirv/SpvBuilder.cpp',

  # llvm-bc
  'bc/value.cpp',
  'bc/instruction.cpp',
  'bc/function.cpp',
  'bc/context.cpp',
  'bc/type.cpp',
  'bc/module.cpp',
  'bc/metadata.cpp',
  'bc/disassembler.cpp',

  # spirv-module
  'spirv_module.cpp',
  'descriptor_qa.cpp',
  'spirv_module_instrumentation.cpp',

  # dxil-converter
  'memory_stream.cpp',
  'llvm_bitcode_parser.cpp',

  'dxil_converter.cpp',
  'cfg_structurizer.cpp',
  'cfg_structurizer_debug.cpp',
  'cfg_structurizer_operations.cpp',
  'cfg_structurizer_passes.cpp',
  'cfg_structurizer_traversal.cpp',
  'node_pool.cpp',
  'node.cpp',
  'dxil_parser.cpp',

  'opcodes/dxil/dxil_ags.cpp',
  'opcodes/dxil/dxil_nvapi.cpp',
  'opcodes/dxil/dxil_common.cpp',
  'opcodes/dxil/dxil_resources.cpp',
  'opcodes/dxil/dxil_compute.cpp',
  'opcodes/dxil/dxil_arithmetic.cpp',
  'opcodes/dxil/dxil_pixel_ops.cpp',
  'opcodes/dxil/dxil_geometry.cpp',
  'opcodes/dxil/dxil_linalg.cpp',
  'opcodes/dxil/dxil_tessellation.cpp',
  'opcodes/dxil/dxil_waveops.cpp',
  'opcodes/dxil/dxil_sampling.cpp',
  'opcodes/dxil/dxil_buffer.cpp',
  'opcodes/dxil/dxil_ray_tracing.cpp',
  'opcodes/dxil/dxil_mesh.cpp',
  'opcodes/dxil/dxil_workgraph.cpp',
  'opcodes/opcodes_llvm_builtins.cpp',
  'opcodes/opcodes_dxil_builtins.cpp',

  # dxil-utils
  'util/thread_local_allocator.cpp',

  # debug
  'debug/logging.cpp',
]

dxbc_spirv_options = {
  'enable_sm3'    : false,
  'enable_sm5'    : true,
  'enable_spirv'  : false,
}

dxbc_spirv = subproject('dxbc-spirv', default_options : dxbc_spirv_options)

dxbc_spirv_include_dirs = include_directories([
  'subprojects/dxbc-spirv'
])

dxbc_spirv_dep = dependency('dxbc-spirv',
  fallback        : [ 'dxbc-spirv', 'dxbc_spv_dep' ],
  default_options : [ 'cpp_std=c++17' ])

dxbc_spv_module = static_library('dxbc_spv_module', files('bc/module_dxbc_ir.cpp'),
  include_directories : [ dxil_spirv_include_dirs ],
  dependencies        : [ dxbc_spirv_dep ],
  override_options    : [ 'cpp_std=c++17' ])

dxil_spirv_lib = static_library('dxil-spirv', dxil_spirv_src,
  include_directories : [ dxil_spirv_include_dirs ],
  link_with           : [ dxbc_spv_module ],
  override_options    : [
    'cpp_std='       + dxil_spirv_cpp_std,
    'warning_level=' + dxil_spirv_warning_level
  ])

dxil_spirv_dep = declare_dependency(
  include_directories : include_directories('.'),
  link_with           : [ dxil_spirv_lib ])

if not meson.is_subproject()
  external_function_link_test = executable('external_function_link_test',
    'tests/external_function_link_test.cpp',
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('external-function-link', external_function_link_test, timeout : 60)

  wave_active_all_equal_test = executable('wave_active_all_equal_test',
    'tests/wave_active_all_equal_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('wave-active-all-equal', wave_active_all_equal_test, timeout : 60)

  dxbc_subroutine_depth_test = executable('dxbc_subroutine_depth_test',
    'tests/dxbc_subroutine_depth_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('dxbc-subroutine-depth', dxbc_subroutine_depth_test, timeout : 60)

  view_instancing_patch_mesh_test = executable('view_instancing_patch_mesh_test',
    'tests/view_instancing_patch_mesh_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('view-instancing-patch-mesh', view_instancing_patch_mesh_test, timeout : 60)

  sm610_baseline_test = executable('sm610_baseline_test',
    'tests/sm610_baseline_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('sm610-baseline', sm610_baseline_test, timeout : 60)

  sm610_linalg_test = executable('sm610_linalg_test',
    'tests/sm610_linalg_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('sm610-linalg', sm610_linalg_test, timeout : 60)

  coopmat_scope_test = executable('coopmat_scope_test',
    'tests/coopmat_scope_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('coopmat-scope', coopmat_scope_test, timeout : 60)

  wg_stride64_test = executable('wg_stride64_test',
    'tests/wg_stride64_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('wg-stride64', wg_stride64_test, timeout : 60)

  wg_output_blocks_test = executable('wg_output_blocks_test',
    'tests/wg_output_blocks_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('wg-output-blocks', wg_output_blocks_test, timeout : 60)

  wg_rw_input_test = executable('wg_rw_input_test',
    'tests/wg_rw_input_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('wg-rw-input', wg_rw_input_test, timeout : 60)

  wg_v1_abi_test = executable('wg_v1_abi_test',
    'tests/wg_v1_abi_test.cpp',
    include_directories : [ dxil_spirv_include_dirs ],
    dependencies : [ dxil_spirv_dep ],
    override_options : [ 'cpp_std=' + dxil_spirv_cpp_std ])
  test('wg-v1-abi', wg_v1_abi_test, timeout : 60)

  if add_languages('c', required : false)
    dxil_spirv_c_compiler = meson.get_compiler('c')
    sm610_c_api_args = dxil_spirv_c_compiler.get_supported_arguments([
      '/W4', '/WX', '-Wall', '-Wextra', '-Werror'
    ])
    sm610_c_api_test = executable('sm610_c_api_test',
      'tests/sm610_c_api_test.c',
      c_args : sm610_c_api_args,
      dependencies : [ dxil_spirv_dep ])
    test('sm610-c-api', sm610_c_api_test, timeout : 60)
  endif
endif
