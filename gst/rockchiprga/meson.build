rockchiprga_sources = [
  'gstrockchiprga.c',
  'gstrgacompositor.c',
  'gstrgaconvert.c',
  'gstrgautil.c',
  '../rockchipmpp/gstmppconversionstats.c',
  '../rockchipmpp/gstmpprgabackend.c',
  '../rockchipmpp/gstmpprgatuple.c',
]

rockchiprga_inc = include_directories('../rockchipmpp')

rockchiprga = library('gstrockchiprga',
  rockchiprga_sources,
  c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA',
            '-DGST_MPP_RGA_ENABLE_IM2D'],
  include_directories : [configinc, rockchiprga_inc],
  dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, rga_dep],
  install : true,
  install_dir : plugins_install_dir,
)

gstcheck_dep = dependency('gstreamer-check-1.0', version : gst_req)
rgaconvert_check = executable('rgaconvert-check',
  ['../../tests/check/rgaconvert.c', 'gstrgaconvert.c', 'gstrgautil.c',
   '../rockchipmpp/gstmppconversionstats.c',
   '../rockchipmpp/gstmpprgatuple.c'],
  c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA',
            '-DGST_MPP_RGA_ENABLE_IM2D'],
  include_directories : [configinc, rockchiprga_inc],
  dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep,
                  rga_dep])

test('rockchiprga rgaconvert negotiation and DMA-BUF transform',
  rgaconvert_check,
  depends : rockchiprga,
  workdir : meson.project_build_root(),
  is_parallel : false)

test('rockchiprga d5 exact quality limits', find_program('bash'),
  args : [meson.project_source_root() / 'tests/d5-quality-contract.test.sh'])

rgacompositor_check = executable('rgacompositor-check',
  ['../../tests/check/rgacompositor.c', 'gstrgacompositor.c', 'gstrgautil.c',
   '../rockchipmpp/gstmppconversionstats.c',
   '../rockchipmpp/gstmpprgatuple.c'],
  c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA', '-DRGA_COMPOSITOR_CHECK',
            '-DGST_MPP_RGA_ENABLE_IM2D'],
  # Live edit tests run a property writer at the exact point a lock is dropped.
  link_args : '-Wl,--wrap=g_mutex_unlock',
  include_directories : [configinc, rockchiprga_inc],
  dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep,
                  dependency('gstreamer-controller-1.0', version : gst_req),
                  rga_dep])

test('rockchiprga rgacompositor layouts and DMA-BUF aggregation',
  rgacompositor_check,
  depends : rockchiprga,
  workdir : meson.project_build_root(),
  is_parallel : false)

if mpp_dep.found()
  camera_formats = executable('dec-camera-formats',
    ['../../tests/check/dec-camera-formats.c', 'gstrgaconvert.c',
     'gstrgautil.c', '../rockchipmpp/gstmppconversionstats.c',
     '../rockchipmpp/gstmpprgabackend.c', '../rockchipmpp/gstmpprgatuple.c'],
    c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA',
              '-DGST_MPP_RGA_ENABLE_IM2D'],
    include_directories : [configinc, rockchiprga_inc],
    dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep,
                    rga_dep, mpp_dep],
    link_with : mock_mpp)
  test('rockchipmpp camera formats through rgaconvert', camera_formats,
    depends : [rockchipmpp, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
      'GST_MPP_ALLOW_CPU_COPY=0',
      'GST_MPP_NO_RGA=1',
    ],
    workdir : meson.project_build_root(),
    is_parallel : false)

  enc_dmabuf = executable('enc-dmabuf', '../../tests/check/enc-dmabuf.c',
    dependencies : [gst_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep],
    link_with : mock_mpp)
  test('rockchipmpp compositor DMA-BUF boundary', enc_dmabuf,
    depends : [rockchipmpp, rockchiprga, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp' + ':' +
        meson.project_build_root() / 'gst/rockchiprga',
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
      'GST_MPP_ALLOW_CPU_COPY=0',
      'GST_MPP_NO_RGA=1',
    ],
    workdir : meson.project_build_root(),
    is_parallel : false)

  rgaconvert_encoder = executable('rgaconvert-encoder',
    ['../../tests/check/rgaconvert-encoder.c', 'gstrgaconvert.c',
     'gstrgautil.c', '../rockchipmpp/gstmppconversionstats.c',
     '../rockchipmpp/gstmpprgabackend.c', '../rockchipmpp/gstmpprgatuple.c'],
    c_args : [gst_rockchip_args, '-Wextra', '-DHAVE_RGA',
              '-DGST_MPP_RGA_ENABLE_IM2D'],
    include_directories : [configinc, rockchiprga_inc],
    dependencies : [gstbase_dep, gstvideo_dep, gstallocators_dep, gstcheck_dep,
                    rga_dep],
    link_with : mock_mpp)
  test('rockchiprga rgaconvert into the encoder buffer offer',
    rgaconvert_encoder,
    depends : [rockchipmpp, mock_mpp],
    env : [
      'GST_PLUGIN_PATH=' + meson.project_build_root() / 'gst/rockchipmpp',
      'MPP_MOCK_LOG=' + meson.project_build_root() / 'mpp-mock-rgaconvert.log',
      'LD_PRELOAD=' + meson.project_build_root() / 'gst/rockchipmpp/libmppmock.so',
      'GST_MPP_ALLOW_CPU_COPY=0',
      'GST_MPP_NO_RGA=1',
    ],
    timeout : 300,
    workdir : meson.project_build_root(),
    is_parallel : false)
endif
