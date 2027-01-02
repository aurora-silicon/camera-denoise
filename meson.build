project('aurora-camera-denoise', 'c',
  version : '0.1.0',
  license : 'MIT',
  meson_version : '>= 0.62',
  default_options : ['c_std=gnu11', 'warning_level=2', 'buildtype=release'])

cc = meson.get_compiler('c')
threads = dependency('threads')
dl = cc.find_library('dl', required : false)
m = cc.find_library('m', required : false)

pkgdatadir = get_option('prefix') / get_option('datadir') / 'aurora-camera-denoise'
backenddir = get_option('prefix') / get_option('libdir') / 'aurora-camera-denoise'
sysconfdir = get_option('prefix') / get_option('sysconfdir')
if get_option('prefix') == '/usr'
  sysconfdir = '/etc'
endif

add_project_arguments(
  '-DCDN_DATADIR="@0@"'.format(pkgdatadir),
  '-DCDN_SYSCONFDIR="@0@"'.format(sysconfdir),
  '-DCDN_BACKEND_DIR="@0@"'.format(backenddir),
  '-D_GNU_SOURCE',
  language : 'c')

core = static_library('cdn-core',
  'src/backend.c', 'src/cpu/denoise_cpu.c', 'src/trigger.c', 'src/config.c', 'src/gain.c', 'src/effects.c',
  dependencies : [threads, dl, m])
core_dep = declare_dependency(link_with : core, dependencies : [threads, dl, m])

fixture = shared_module('backend-fixture', 'tests/backend_fixture.c', name_prefix : '')
fixture_bad = shared_module('backend-fixture-bad', 'tests/backend_fixture.c',
  name_prefix : '', c_args : ['-DBAD_ABI'])
fixture_legacy = shared_module('backend-fixture-legacy', 'tests/backend_fixture.c',
  name_prefix : '', c_args : ['-DLEGACY'])
test('loader', executable('test_loader', 'tests/test_loader.c', dependencies : core_dep),
  args : [meson.current_build_dir(), fixture.full_path(), fixture_bad.full_path(), fixture_legacy.full_path()])

vulkan = dependency('vulkan', version : '>= 1.1', required : get_option('gpu'))
glslang = find_program('glslangValidator', required : get_option('gpu'))
gpu_headers = false
if vulkan.found()
  gpu_headers = cc.has_header('vulkan/vulkan.h', dependencies : vulkan, required : get_option('gpu'))
endif
if vulkan.found() and glslang.found() and gpu_headers and not get_option('gpu').disabled()
  python = import('python').find_installation('python3')
  spirv = []
  foreach shader : ['filter', 'noise']
    spirv += custom_target(shader + '-spirv',
      input : 'src/gpu' / (shader + '.comp'), output : shader + '.spv',
      depend_files : 'src/gpu/common.glsl',
      command : [glslang, '-V', '--target-env', 'vulkan1.1', '-I' + meson.current_source_dir() / 'src/gpu',
                 '-o', '@OUTPUT@', '@INPUT@'])
  endforeach
  shaders = custom_target('shaders', input : spirv, output : 'shaders.h',
    command : [python, files('tools/embed-spirv.py'), '@OUTPUT@', '@INPUT@'])
  gpu = shared_module('cdn-backend-gpu', 'src/gpu/denoise_gpu.c', shaders,
    name_prefix : '', dependencies : [vulkan, m], install : true, install_dir : backenddir)
  test_gpu = executable('test_gpu', 'tests/test_gpu.c', dependencies : core_dep)
  test('gpu', test_gpu, args : [gpu.full_path()],
    env : ['CDN_GPU_ALLOW_SOFTWARE=1', 'LP_NUM_THREADS=4'], timeout : 180)
  test('gpu-dmabuf', executable('test_gpu_dmabuf', 'tests/test_gpu_dmabuf.c',
    dependencies : [core_dep, vulkan]), args : [gpu.full_path()],
    env : ['CDN_GPU_ALLOW_SOFTWARE=1', 'LP_NUM_THREADS=4'], timeout : 180)
endif

pipewire = dependency('libpipewire-0.3', version : '>= 1.0', required : get_option('daemon'))
if pipewire.found()
  daemon = executable('aurora-camera-denoise', 'src/main.c', 'src/ctl.c', 'src/pipewire-frame.c',
    dependencies : [core_dep, pipewire], install : true)
  test('session-config', find_program('tests/check-session-config.sh'), args : [daemon])
  test('ctl', executable('test_ctl', 'tests/test_ctl.c', 'src/ctl.c',
    dependencies : [pipewire, m]))
  test('buffers', executable('test_buffers', 'tests/test_buffers.c', 'src/pipewire-frame.c',
    dependencies : [core_dep, pipewire]))
  test('formats', executable('test_formats', 'tests/test_formats.c', 'src/pipewire-frame.c',
    dependencies : [core_dep, pipewire]))
  test('late-camera', executable('test_late_camera', 'tests/test_late_camera.c',
    'src/ctl.c', 'src/pipewire-frame.c', dependencies : [core_dep, pipewire]),
    args : [meson.current_build_dir()])
endif

# The encoder MCTF temporal backend (V4L2 mem2mem, with the scaler's
# lossless form when it has one), loaded as a plugin.
if host_machine.system() == 'linux' and cc.has_header('linux/videodev2.h')
  shared_module('cdn-backend-ave', 'src/ave/backend_ave.c',
    name_prefix : '', gnu_symbol_visibility : 'hidden',
    install : true, install_dir : backenddir)
  test('ave', executable('test_ave', 'tests/test_ave.c', dependencies : m))
endif

# The Neural Engine low-light backend (accel/ane ABI 3, H16G/H17 programs from
# data/ane), loaded as a plugin. Needs _Float16.
if host_machine.system() == 'linux' and cc.compiles('_Float16 h = 1.0f; int main(void) { return (int)h - 1; }',
                                                    name : '_Float16')
  ane = shared_module('cdn-backend-ane', 'src/ane/backend_ane.c',
    name_prefix : '', gnu_symbol_visibility : 'hidden',
    install : true, install_dir : backenddir)
  test('ane', executable('test_ane', 'tests/test_ane.c', dependencies : core_dep),
    args : [ane.full_path(), meson.current_build_dir()])
  test('ane-process', executable('test_ane_process', 'tests/test_ane_process.c', dependencies : m))
  install_subdir('data/ane', install_dir : pkgdatadir, exclude_files : ['weights.bin'])
endif

executable('aurora-camera-denoise-bench', 'tools/cdn-bench.c',
  dependencies : core_dep, install : true)
executable('aurora-camera-denoise-compare', 'tools/cdn-compare.c',
  dependencies : m, install : true)
executable('aurora-camera-denoise-metrics', 'tools/cdn-metrics.c',
  dependencies : m, install : true)

install_data('data/boards.conf', install_dir : pkgdatadir)
install_data('data/denoise.conf', install_dir : pkgdatadir / 'examples')

if pipewire.found()
  wpdir = get_option('prefix') / get_option('datadir') / 'wireplumber'
  install_data('data/99-aurora-camera-denoise.conf', install_dir : wpdir / 'wireplumber.conf.d')
  install_data('data/aurora-camera-names.lua', install_dir : wpdir / 'scripts' / 'monitors' / 'v4l2')
  install_data('data/aurora-hide-raw-camera.lua', install_dir : wpdir / 'scripts' / 'node')
  lua = find_program('lua', 'lua5.4', required : false)
  if lua.found()
    test('hide-raw-camera-lua', lua,
      args : [files('tests/check-hide-raw-camera.lua'), files('data/aurora-hide-raw-camera.lua')])
  endif
endif

unitdir = get_option('systemduserunitdir')
if unitdir == ''
  systemd = dependency('systemd', required : false)
  unitdir = systemd.found() ? systemd.get_variable(pkgconfig : 'systemduserunitdir') : \
    get_option('prefix') / 'lib' / 'systemd' / 'user'
endif
if pipewire.found()
  user_unit = configure_file(input : 'data/aurora-camera-denoise.service.in',
    output : 'aurora-camera-denoise.service',
    configuration : {'bindir' : get_option('prefix') / get_option('bindir')},
    install_dir : unitdir)
  test('user-unit', find_program('sh'), args : [files('tests/check-unit.sh'), user_unit])
endif

test('cpu', executable('test_cpu', 'tests/test_cpu.c', dependencies : core_dep))
test('trigger', executable('test_trigger', 'tests/test_trigger.c', dependencies : core_dep))
test('config', executable('test_config', 'tests/test_config.c', dependencies : core_dep),
  args : [meson.current_build_dir(), files('data/boards.conf')])

test('effects', executable('test_effects', 'tests/test_effects.c', dependencies : core_dep))
chain_bg = shared_module('chain-background', 'tests/chain-plugin.c', name_prefix : '')
chain_fr = shared_module('chain-framing', 'tests/chain-plugin.c', name_prefix : '', c_args : ['-DROLE_FRAMING'])
chain_nv = shared_module('chain-framing-no-view', 'tests/chain-plugin.c', name_prefix : '',
  c_args : ['-DROLE_FRAMING', '-DNO_VIEW'])
test('effects-chain', executable('test_effects_chain', 'tests/test_effects_chain.c', dependencies : core_dep),
  args : [chain_bg.full_path(), chain_fr.full_path(), chain_nv.full_path()])

# Center Stage framing: the window logic and NV12 scaler are plain C and
# always tested; the effects plugin with the YuNet face detector needs OpenCV.
framing_core = static_library('cdn-framing',
  'src/framing/framing.c', 'src/framing/hw_scaler.c',
  dependencies : [m, threads], pic : true, gnu_symbol_visibility : 'hidden')
framing_core_dep = declare_dependency(link_with : framing_core, dependencies : m)
test('framing', executable('test_framing', 'tests/test_framing.c',
  dependencies : framing_core_dep))
if host_machine.system() == 'linux' and cc.has_header('linux/videodev2.h')
  test('framing-hw-scaler', executable('test_hw_scaler', 'tests/test_hw_scaler.c',
    dependencies : [m, threads]))
endif
sha256sum = find_program('sha256sum', required : false)
if sha256sum.found()
  test('framing-model', sha256sum, args : ['-c', 'face_detection_yunet_2023mar.onnx.sha256'],
    workdir : meson.current_source_dir() / 'data' / 'framing')
endif

have_framing = false
if not get_option('framing').disabled() and add_languages('cpp', required : get_option('framing'), native : false)
  opencv = dependency('opencv4', 'opencv5', version : '>= 4.8', required : get_option('framing'))
  if opencv.found()
    have_framing = meson.get_compiler('cpp').has_header('opencv2/objdetect/face.hpp',
      dependencies : opencv, required : get_option('framing'))
  endif
endif
if not have_framing
  message('OpenCV with cv::FaceDetectorYN not found: the framing plugin is not built')
else
  framing_cv = static_library('cdn-framing-cv', 'src/framing/plugin.cpp',
    cpp_args : ['-DCDN_DATADIR="@0@"'.format(pkgdatadir)],
    link_with : framing_core, dependencies : opencv, pic : true,
    gnu_symbol_visibility : 'hidden', override_options : ['cpp_std=c++17'])
  framing_plugin = shared_module('aurora-camera-framing', link_whole : framing_cv, dependencies : opencv,
    gnu_symbol_visibility : 'hidden', link_language : 'cpp',
    install : true, install_dir : backenddir)
  install_data('data/framing/face_detection_yunet_2023mar.onnx', 'data/framing/LICENSE.yunet',
    install_dir : pkgdatadir / 'framing')
  test('framing-detector', executable('test_framing_detector', 'tests/test_framing_detector.c',
    link_with : framing_cv, dependencies : [opencv, framing_core_dep], link_language : 'cpp'),
    args : [meson.current_source_dir() / 'data' / 'framing' / 'face_detection_yunet_2023mar.onnx',
            framing_plugin.full_path()],
    timeout : 120)
endif

gnome_ext_uuid = 'center-stage@aurorasilicon.org'
gnome_ext_dir = 'gnome-shell' / gnome_ext_uuid
if get_option('gnome-extension')
  install_data(
    gnome_ext_dir / 'metadata.json',
    gnome_ext_dir / 'extension.js',
    gnome_ext_dir / 'status.js',
    install_dir : get_option('prefix') / get_option('datadir') / 'gnome-shell' / 'extensions' / gnome_ext_uuid)
endif
gjs = find_program('gjs', required : false)
if gjs.found()
  test('gnome-extension', gjs,
    args : ['-m', files('tests/test_gnome_extension.js'),
            meson.current_source_dir() / gnome_ext_dir / 'metadata.json'])
endif
