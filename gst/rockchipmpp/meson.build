rockchipmpp_sources = [
  'gstmpp.c',
  'gstmppconversionstats.c',
  'gstmppfaultbridge.c',
  'gstmpprgabackend.c',
  'gstmpprgatuple.c',
  'gstmppallocator.c',
  'gstmppdec.c',
  'gstmppjpegdec.c',
  'gstmppvideodec.c',
  'gstmppenc.c',
  'gstmppjpegenc.c',
  'gstmpph264enc.c',
  'gstmpph265enc.c',
  'gstmppvp8enc.c',
]

if vpxalphadec
  rockchipmpp_sources += ['gstmppalphadecodebin.c', 'gstmppvpxalphadecodebin.c']
endif

if not mpp_dep.found()
  subdir_done()
endif

rockchipmpp = library('gstrockchipmpp',
  rockchipmpp_sources,
  c_args : [gst_rockchip_args, '-Wextra'],
  include_directories : configinc,
  dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstpbutils_dep, mpp_dep, rga_dep],
  install : true,
  install_dir : plugins_install_dir,
)


mock_mpp = shared_library('mppmock', '../../tests/mock_mpp.c',
  c_args : ['-fvisibility=default'],
  dependencies : [glib_dep, mpp_dep], install : false)

gstcheck_dep = dependency('gstreamer-check-1.0', version : gst_req)
mpp_harness = executable('mpp-gstharness', '../../tests/mpp_gstharness.c',
  c_args : gst_rockchip_args,
  include_directories : configinc,
  dependencies : [gst_dep, gstvideo_dep, gstcheck_dep, mpp_dep],
  link_with : mock_mpp)

test('rockchipmpp GstHarness factories and caps', mpp_harness,
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-harness.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

fault_bridge_seam = executable('fault-bridge',
  ['../../tests/check/fault-bridge.c', 'gstmppfaultbridge.c'],
  c_args : [gst_rockchip_args, '-Wextra'],
  include_directories : configinc,
  dependencies : [gst_dep, gstcheck_dep])

test('rockchipmpp kernel fault bridge correlation and ownership',
  fault_bridge_seam,
  workdir : meson.project_build_root(),
  is_parallel : false)

foreach encoder_test : ['enc-latency', 'enc-restart', 'enc-colorimetry', 'enc-framerate', 'idr-nal', 'enc-teardown', 'enc-fault-bridge']
  encoder_exe = executable(encoder_test, '../../tests/check/' + encoder_test + '.c',
    c_args : gst_rockchip_args,
    include_directories : configinc,
    dependencies : [gst_dep, gstvideo_dep, gstcheck_dep, mpp_dep],
    link_with : mock_mpp)
  test('rockchipmpp ' + encoder_test, encoder_exe,
    depends : [rockchipmpp, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
      'MPP_MOCK_LOG=' + meson.project_build_root() / ('mpp-mock-' + encoder_test + '.log'),
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
      'GST_MPP_ALLOW_CPU_COPY=1',
    ],
    workdir : meson.project_build_root(),
    is_parallel : false)
endforeach

# Keep real-time silence and slow-peer checks within their own TSan budget.
enc_stall = executable('enc-stall', '../../tests/check/enc-stall.c',
  c_args : gst_rockchip_args,
  include_directories : configinc,
  dependencies : [gst_dep, gstvideo_dep, gstcheck_dep, mpp_dep],
  link_with : mock_mpp)
test('rockchipmpp enc-stall', enc_stall,
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-enc-stall.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
    'GST_MPP_ALLOW_CPU_COPY=1',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

# Real-time stuck control calls also need their own TSan budget.
enc_call_stall = executable('enc-call-stall', '../../tests/check/enc-call-stall.c',
  c_args : gst_rockchip_args,
  include_directories : configinc,
  dependencies : [gst_dep, gstvideo_dep, gstcheck_dep, mpp_dep],
  link_with : mock_mpp)
test('rockchipmpp enc-call-stall', enc_call_stall,
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-enc-call-stall.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
    'GST_MPP_ALLOW_CPU_COPY=1',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

mpp_allocator_seam = executable('mpp-allocator-seam',
  ['../../tests/mpp_allocator_seam.c', 'gstmppallocator.c'],
  c_args : [gst_rockchip_args, '-Wextra'],
  include_directories : configinc,
  dependencies : [gst_dep, gstallocators_dep, gstcheck_dep, mpp_dep],
  link_with : mock_mpp,
  link_args : ['-Wl,--wrap=dup', '-Wl,--wrap=gst_fd_allocator_alloc'])

test('rockchipmpp allocator import error handling', mpp_allocator_seam,
  depends : mock_mpp,
  workdir : meson.project_build_root(),
  is_parallel : false)

if rga_dep.found()
  mpp_rga_backend = executable('mpp-rga-backend',
    ['../../tests/check/mpp_rga_backend.c', 'gstmppconversionstats.c',
     'gstmpprgabackend.c', 'gstmpprgatuple.c'],
    c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA'],
    include_directories : configinc,
    dependencies : [gstvideo_dep, gstcheck_dep, rga_dep])

  test('rockchipmpp trial-verified RGA backend', mpp_rga_backend,
    workdir : meson.project_build_root(),
    is_parallel : false)

  rga_alignment = executable('rga-alignment',
    ['../../tests/check/rga-alignment.c'] + rockchipmpp_sources,
    c_args : [gst_rockchip_args, '-Wextra'],
    include_directories : configinc,
    dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstpbutils_dep,
                    gstcheck_dep, mpp_dep, rga_dep],
    link_args : ['-Wl,--wrap=gst_mpp_rga_backend_get_default'])

  test('rockchipmpp RGA input alignment', rga_alignment,
    workdir : meson.project_build_root(),
    is_parallel : false)

  test('rockchipmpp disabled RGA does not acquire backend', rga_alignment,
    env : ['RGA_ALIGNMENT_DISABLED=1'],
    workdir : meson.project_build_root(),
    is_parallel : false)
endif

# The test answers the plugin's RGA driver probe, so the plugin has to see its symbols.
decoder_seam = executable('mpp-decoder-seam', '../../tests/mpp_decoder_seam.c',
  c_args : gst_rockchip_args,
  include_directories : configinc,
  dependencies : [gst_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep, mpp_dep, rga_dep],
  link_with : mock_mpp,
  export_dynamic : true)

test('rockchipmpp decoder dmabuf caps and pending-frame bound', decoder_seam,
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-decoder.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchipmpp decoder waits', decoder_seam,
  args : ['waits'],
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-waits.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchipmpp decoder JPEG restart', decoder_seam,
  args : ['jpeg'],
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-jpeg.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchipmpp decoder JPEG waits', decoder_seam,
  args : ['jpeg-waits'],
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-jpeg-waits.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  timeout : 60,
  workdir : meson.project_build_root(),
  is_parallel : false)

foreach policy : ['auto-native', 'auto-nv12-10', 'auto-nv16-10', 'auto-both']
  test('rockchipmpp decoder ' + policy, decoder_seam,
    args : [policy],
    depends : [rockchipmpp, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
      'MPP_MOCK_LOG=' + meson.project_build_root() / ('mpp-mock-' + policy + '.log'),
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
    ],
    workdir : meson.project_build_root(),
    is_parallel : false)
endforeach

# Keep the real two-second stalls in separate 30-second groups.
foreach group : ['drain', 'input']
  test('rockchipmpp decoder stuck ' + group, decoder_seam,
    args : ['stuck-' + group],
    depends : [rockchipmpp, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
      'MPP_MOCK_LOG=' + meson.project_build_root() / ('mpp-mock-stuck-' + group + '.log'),
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
    ],
    workdir : meson.project_build_root(),
    timeout : 30,
    is_parallel : false)
endforeach

test('rockchipmpp decoder video policy', decoder_seam,
  args : ['video-policy'],
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-video-policy.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchipmpp decoder rejected RFBC', decoder_seam,
  args : ['rfbc'],
  depends : [rockchipmpp, mock_mpp],
  env : [
    'GST_MPP_DEC_FBC_IS_RFBC=1',
    'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
    'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-rfbc.log',
    'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
  ],
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchipmpp plugin registration and properties',
  find_program('../../tests/plugin_tests.sh'),
  env : [
    'MESON_BUILD_ROOT=' + meson.project_build_root(),
    'MESON_SOURCE_ROOT=' + meson.project_source_root(),
  ],
  depends : [rockchipmpp, mock_mpp],
  workdir : meson.project_build_root(),
  is_parallel : false)
