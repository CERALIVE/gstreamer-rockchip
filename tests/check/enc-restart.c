#include "enc-test-common.h"

#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/rk_venc_cfg.h>
#include "../mock_mpp.h"

extern int c_RkRgaBlit(void *src, void *dst, void *src1);

GST_START_TEST(test_mock_packet_ordinals_survive_ring_reuse) {
  mpp_mock_reset();
  for (unsigned generation = 0; generation < 2; generation++) {
    MppCtx ctx;
    MppApi *api;
    fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
    fail_unless_equals_int(mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC), MPP_OK);
    for (unsigned i = 0; i < 65; i++) {
      MppFrame frame, returned;
      MppPacket packet = NULL;
      fail_unless_equals_int(mpp_frame_init(&frame), MPP_OK);
      fail_unless_equals_int(api->encode_put_frame(ctx, frame), MPP_OK);
      fail_unless_equals_int(api->encode_get_packet(ctx, &packet), MPP_OK);
      fail_unless(packet != NULL);
      fail_unless_equals_int(mpp_meta_get_frame(mpp_packet_get_meta(packet),
                                               KEY_INPUT_FRAME, &returned), MPP_OK);
      fail_unless(returned == frame);
      mpp_frame_deinit(&returned);
      mpp_packet_deinit(&packet);
    }
    fail_unless_equals_int(mpp_mock_enc_duplicate_dequeues(), 0);
    fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 65 * (generation + 1));
    MockEncPicture last;
    fail_unless(mpp_mock_enc_picture(65 * (generation + 1) - 1, &last));
    fail_unless_equals_int(last.bitrate, 2000000);
    fail_unless_equals_int(mpp_destroy(ctx), MPP_OK);
    g_print("mock proof: generation %u: 65 packets, no duplicates\n", generation);
  }
}
GST_END_TEST

GST_START_TEST(test_mock_changed_settings_only_on_recreation) {
  MppApi *api;
  MppCtx ctx;
  MppEncCfg cfg, readback;
  RK_S32 value;
  mpp_mock_reset();
  mpp_mock_fail_next_create();
  fail_unless_equals_int(mpp_create(&ctx, &api), MPP_NOK);
  fail_unless(!ctx && !api);
  fail_unless_equals_int(mpp_enc_cfg_init(&cfg), MPP_OK);
  fail_unless_equals_int(mpp_enc_cfg_init(&readback), MPP_OK);
  mpp_mock_enc_cfg_reject_key("tune:missing");
  fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "tune:missing", 1), MPP_NOK);
  fail_unless_equals_int(mpp_mock_enc_rejected_writes("tune:missing"), 1);
  for (int i = 0; i < 2; i++) {
    fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
    fail_unless_equals_int(mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC), MPP_OK);
    if (!i) {
      fail_unless_equals_int(api->control(ctx, MPP_ENC_GET_CFG, cfg), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "prep:height", 1080), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", 1936), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", 1088), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", 1978), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denorm", 33), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", 1978), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denorm", 33), MPP_OK);
      fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "h264:level", 42), MPP_OK);
    }
    fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "prep:width", 1920), MPP_OK);
    fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, "rc:bps_target",
                                               i ? 9000000 : 10000000), MPP_OK);
    fail_unless_equals_int(api->control(ctx, MPP_ENC_SET_CFG, cfg), MPP_OK);
    fail_unless_equals_int(api->control(ctx, MPP_ENC_GET_CFG, readback), MPP_OK);
    fail_unless_equals_int(mpp_enc_cfg_get_s32(readback, "prep:width", &value), MPP_OK);
    fail_unless_equals_int(value, i ? 1280 : 1920);
    fail_unless_equals_int(mpp_enc_cfg_get_s32(readback, "rc:bps_target", &value), MPP_OK);
    fail_unless_equals_int(value, i ? 9000000 : 10000000);
    MppFrame frame;
    MppPacket packet;
    MockEncPicture pic;
    fail_unless_equals_int(mpp_frame_init(&frame), MPP_OK);
    mpp_frame_set_hor_stride(frame, 1952);
    mpp_frame_set_ver_stride(frame, 1104);
    mpp_mock_enc_fail_put(2, MPP_NOK);
    for (int n = 0; n < 2; n++) {
      fail_unless_equals_int(api->encode_put_frame(ctx, frame), MPP_NOK);
      fail_if(mpp_mock_enc_picture(i, &pic));
    }
    fail_unless_equals_int(api->encode_put_frame(ctx, frame), MPP_OK);
    fail_unless(mpp_mock_enc_picture(i, &pic));
    fail_unless_equals_int(pic.width, i ? 1280 : 1920);
    fail_unless_equals_int(pic.height, i ? 720 : 1080);
    fail_unless_equals_int(pic.hor_stride, i ? 1280 : 1936);
    fail_unless_equals_int(pic.ver_stride, i ? 720 : 1088);
    fail_unless_equals_int(pic.frame_hor_stride, 1952);
    fail_unless_equals_int(pic.frame_ver_stride, 1104);
    fail_unless_equals_int(pic.fps_in_num, i ? 30 : 1978);
    fail_unless_equals_int(pic.fps_in_denorm, i ? 1 : 33);
    fail_unless_equals_int(pic.fps_out_num, pic.fps_in_num);
    fail_unless_equals_int(pic.fps_out_denorm, pic.fps_in_denorm);
    fail_unless_equals_int(pic.bitrate, value);
    fail_unless_equals_int(pic.h264_level, i ? INT32_MIN : 42);
    g_print("mock proof: accepted %d after 2 refusals: %dx%d stride %dx%d "
            "%d/%d bitrate %d\n", i, pic.width, pic.height, pic.hor_stride,
            pic.ver_stride, pic.fps_in_num, pic.fps_in_denorm, pic.bitrate);
    fail_unless_equals_int(api->encode_get_packet(ctx, &packet), MPP_OK);
    fail_unless(packet != NULL);
    mpp_packet_deinit(&packet);
    mpp_frame_deinit(&frame);
    fail_unless_equals_int(mpp_destroy(ctx), MPP_OK);
  }
  mpp_enc_cfg_deinit(cfg);
  mpp_enc_cfg_deinit(readback);
}
GST_END_TEST

GST_START_TEST(test_mock_partial_groups_on_recreation) {
  static const char *keys[] = {
      "prep:width", "prep:height", "prep:hor_stride", "prep:ver_stride",
      "rc:fps_in_num", "rc:fps_in_denorm", "rc:fps_out_num", "rc:fps_out_denorm",
      "rc:bps_target", "rc:bps_min", "rc:bps_max"};
  /* Each row uses a fresh context but the same settings object. */
  static const RK_S32 expected[][G_N_ELEMENTS(keys)] = {
      {1920, 1080, 1936, 1088, 1978, 33, 1978, 33, 10000000, 8400000, 10600000},
      {1280, 720, 1280, 720, 30, 1, 30, 1, 9000000, 8400000, 10600000},
      {1920, 1080, 1952, 1088, 990, 33, 990, 33, 9000000, 8400000, 10000000},
      {1280, 720, 1280, 720, 991, 33, 30, 1, 2000000, 1500000, 2500000},
      {1280, 720, 1280, 720, 30, 1, 990, 34, 2000000, 1500000, 2500000},
      {1920, 1080, 1952, 1104, 30, 1, 30, 1, 2000000, 1500000, 2500000},
      {1280, 720, 1280, 720, 30, 1, 30, 1, 9000000, 8100000, 10000000},
  };
  static const struct {
    const char *key;
    RK_S32 value;
  } edits[][4] = {
      {{NULL, 0}}, /* First context seeds every key. */
      {{"prep:width", 1920}, {"rc:bps_target", 9000000}},
      {{"prep:hor_stride", 1952}, {"rc:fps_in_num", 990},
       {"rc:fps_out_num", 990}, {"rc:bps_max", 10000000}},
      {{"rc:fps_in_num", 991}, {"rc:fps_out_num", 990}},
      {{"rc:fps_out_denom", 34}},
      {{"prep:ver_stride", 1104}},
      {{"rc:bps_min", 8100000}},
  };
  G_STATIC_ASSERT(G_N_ELEMENTS(edits) == G_N_ELEMENTS(expected));
  MppEncCfg cfg, readback;
  mpp_mock_reset();
  fail_unless_equals_int(mpp_enc_cfg_init(&cfg), MPP_OK);
  fail_unless_equals_int(mpp_enc_cfg_init(&readback), MPP_OK);
  for (unsigned i = 0; i < G_N_ELEMENTS(expected); i++) {
    MppCtx ctx;
    MppApi *api;
    fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
    fail_unless_equals_int(mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC), MPP_OK);
    if (i == 0) {
      fail_unless_equals_int(api->control(ctx, MPP_ENC_GET_CFG, cfg), MPP_OK);
      for (unsigned k = 0; k < G_N_ELEMENTS(keys); k++)
        fail_unless_equals_int(mpp_enc_cfg_set_s32(cfg, keys[k], expected[0][k]), MPP_OK);
    }
    for (unsigned j = 0; j < G_N_ELEMENTS(edits[i]) && edits[i][j].key; j++)
      fail_unless_equals_int(
          mpp_enc_cfg_set_s32(cfg, edits[i][j].key, edits[i][j].value), MPP_OK);
    fail_unless_equals_int(api->control(ctx, MPP_ENC_SET_CFG, cfg), MPP_OK);
    fail_unless_equals_int(api->control(ctx, MPP_ENC_GET_CFG, readback), MPP_OK);
    for (unsigned k = 0; k < G_N_ELEMENTS(keys); k++) {
      RK_S32 value;
      fail_unless(mpp_enc_cfg_get_s32(readback, keys[k], &value) == MPP_OK,
                  "context %u missing %s", i, keys[k]);
      fail_unless(value == expected[i][k], "context %u %s: got %d, expected %d",
                  i, keys[k], value, expected[i][k]);
    }
    MppFrame frame;
    MppPacket packet;
    MockEncPicture pic;
    fail_unless_equals_int(mpp_frame_init(&frame), MPP_OK);
    fail_unless_equals_int(api->encode_put_frame(ctx, frame), MPP_OK);
    fail_unless(mpp_mock_enc_picture(i, &pic));
    const int observed[] = {pic.width, pic.height, pic.hor_stride, pic.ver_stride,
                            pic.fps_in_num, pic.fps_in_denorm, pic.fps_out_num,
                            pic.fps_out_denorm, pic.bitrate};
    for (unsigned k = 0; k < G_N_ELEMENTS(observed); k++)
      fail_unless_equals_int(observed[k], expected[i][k]);
    g_print("mock groups %u: %dx%d stride %dx%d in %d/%d out %d/%d bitrate %d\n",
            i, pic.width, pic.height, pic.hor_stride, pic.ver_stride, pic.fps_in_num,
            pic.fps_in_denorm, pic.fps_out_num, pic.fps_out_denorm, pic.bitrate);
    fail_unless_equals_int(api->encode_get_packet(ctx, &packet), MPP_OK);
    fail_unless(packet != NULL);
    mpp_packet_deinit(&packet);
    mpp_frame_deinit(&frame);
    fail_unless_equals_int(mpp_destroy(ctx), MPP_OK);
  }
  mpp_enc_cfg_deinit(cfg);
  mpp_enc_cfg_deinit(readback);
}
GST_END_TEST

GST_START_TEST(test_mock_jpeg_output_owns_matching_packet) {
  MppApi *api;
  MppCtx ctx;
  mpp_mock_dec_arm(320, 240);
  mpp_mock_dec_set_output_buffers(1);
  fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
  fail_unless_equals_int(mpp_init(ctx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG), MPP_OK);
  mpp_mock_jpeg_reject_input(1);
  for (int i = 0; i < 3; i++)
    fail_unless_equals_int(api->poll(ctx, MPP_PORT_INPUT, MPP_POLL_NON_BLOCK),
                           MPP_ERR_TIMEOUT);
  mpp_mock_jpeg_reject_input(0);
  mpp_mock_jpeg_set_input_timeouts(2);
  for (int i = 0; i < 2; i++)
    fail_unless_equals_int(api->poll(ctx, MPP_PORT_INPUT, MPP_POLL_NON_BLOCK), MPP_NOK);
  fail_unless_equals_int(api->poll(ctx, MPP_PORT_INPUT, MPP_POLL_NON_BLOCK), MPP_OK);
  mpp_mock_dec_set_strides(336, 256);
  mpp_mock_dec_plan_flags(1, 0, 1, 0);
  MppPacket packets[3];
  for (int i = 0; i < 3; i++) {
    MppTask task;
    MppFrame frame;
    MppBuffer buffer;
    fail_unless_equals_int(api->dequeue(ctx, MPP_PORT_INPUT, &task), MPP_OK);
    fail_unless_equals_int(mpp_frame_init(&frame), MPP_OK);
    fail_unless_equals_int(mpp_buffer_get(NULL, &buffer, 8), MPP_OK);
    fail_unless_equals_int(mpp_packet_init_with_buffer(&packets[i], buffer), MPP_OK);
    mpp_buffer_put(buffer);
    if (i == 2) {
      mpp_packet_set_eos(packets[i]);
    } else {
      mpp_mock_dec_set_frame_format(i ? MPP_FMT_YUV422SP : MPP_FMT_YUV420SP);
      fail_unless_equals_int(mpp_buffer_get(NULL, &buffer, 336 * 256 * 2), MPP_OK);
      mpp_frame_set_buffer(frame, buffer);
      mpp_buffer_put(buffer);
      mpp_packet_set_pts(packets[i], 100 + i);
      mpp_meta_set_packet(mpp_frame_get_meta(frame), KEY_INPUT_PACKET, packets[i]);
    }
    mpp_task_meta_set_packet(task, KEY_INPUT_PACKET, packets[i]);
    mpp_task_meta_set_frame(task, KEY_OUTPUT_FRAME, frame);
    fail_unless_equals_int(api->enqueue(ctx, MPP_PORT_INPUT, task), MPP_OK);
  }
  fail_unless_equals_int(mpp_mock_jpeg_attached(), 2);
  fail_unless_equals_int(mpp_mock_jpeg_released(), 0);
  mpp_mock_dec_set_next_output_result(MPP_ERR_STREAM);
  fail_unless_equals_int(api->poll(ctx, MPP_PORT_OUTPUT, MPP_POLL_NON_BLOCK),
                         MPP_ERR_STREAM);
  for (int i = 0; i < 3; i++) {
    MppTask task = NULL;
    MppFrame frame = NULL;
    MppPacket packet = NULL;
    fail_unless_equals_int(api->poll(ctx, MPP_PORT_OUTPUT, MPP_POLL_NON_BLOCK), MPP_OK);
    fail_unless_equals_int(api->dequeue(ctx, MPP_PORT_OUTPUT, &task), MPP_OK);
    fail_unless(task != NULL, "missing JPEG task %d", i);
    fail_unless_equals_int(mpp_task_meta_get_frame(task, KEY_OUTPUT_FRAME, &frame), MPP_OK);
    fail_unless(frame != NULL);
    fail_unless_equals_int(mpp_frame_get_eos(frame), i == 2);
    MPP_RET ret = mpp_meta_get_packet(mpp_frame_get_meta(frame), KEY_INPUT_PACKET, &packet);
    if (i == 2) {
      fail_unless(ret != MPP_OK && !packet && !mpp_frame_get_buffer(frame));
    } else {
      fail_unless(ret == MPP_OK && packet == packets[i]);
      fail_unless_equals_int(mpp_frame_get_fmt(frame),
                             i ? MPP_FMT_YUV422SP : MPP_FMT_YUV420SP);
      fail_unless_equals_int(mpp_frame_get_hor_stride(frame), 336);
      fail_unless_equals_int(mpp_frame_get_ver_stride(frame), 256);
      fail_unless_equals_int(mpp_frame_get_discard(frame), i);
      fail_unless_equals_int(mpp_frame_get_pts(frame), 100 + i);
      fail_unless_equals_int(mpp_buffer_get_size(mpp_frame_get_buffer(frame)), 336 * 256 * 2);
      mpp_packet_deinit(&packet);
      fail_unless_equals_int(mpp_mock_jpeg_released(), i + 1);
    }
    fail_unless_equals_int(api->enqueue(ctx, MPP_PORT_OUTPUT, task), MPP_OK);
    mpp_frame_deinit(&frame);
  }
  fail_unless_equals_int(api->poll(ctx, MPP_PORT_OUTPUT, MPP_POLL_NON_BLOCK),
                         MPP_ERR_TIMEOUT);
  fail_unless_equals_int(mpp_mock_dec_accepted_eos(), 1);
  mpp_packet_deinit(&packets[2]);
  fail_unless_equals_int(mpp_mock_jpeg_released(), 2);
  fail_unless_equals_int(mpp_mock_dec_double_deinits(), 0);
  g_print("mock proof: JPEG NV12 then NV16, 336x256, attached %u released %u\n",
          mpp_mock_jpeg_attached(), mpp_mock_jpeg_released());
  mpp_destroy(ctx);
  mpp_mock_dec_disarm();
  mpp_mock_dec_release_packets();
  fail_unless_equals_int(mpp_mock_dec_live_packets(), 0);
}
GST_END_TEST

GST_START_TEST(test_mock_interrupted_jpeg_is_not_a_release) {
  MppCtx ctx;
  MppApi *api;
  MppFrame frame;
  MppTask task;
  MppPacket packet;
  mpp_mock_dec_arm(320, 240);
  fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
  fail_unless_equals_int(mpp_init(ctx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG), MPP_OK);
  fail_unless_equals_int(api->dequeue(ctx, MPP_PORT_INPUT, &task), MPP_OK);
  fail_unless_equals_int(mpp_frame_init(&frame), MPP_OK);
  fail_unless_equals_int(mpp_packet_init(&packet, NULL, 0), MPP_OK);
  mpp_meta_set_packet(mpp_frame_get_meta(frame), KEY_INPUT_PACKET, packet);
  mpp_task_meta_set_packet(task, KEY_INPUT_PACKET, packet);
  mpp_task_meta_set_frame(task, KEY_OUTPUT_FRAME, frame);
  fail_unless_equals_int(api->enqueue(ctx, MPP_PORT_INPUT, task), MPP_OK);
  mpp_mock_rga_set_enabled(1);
  mpp_mock_jpeg_fail_next_conversion();
  fail_unless_equals_int(c_RkRgaBlit(NULL, NULL, NULL), -1);
  fail_unless_equals_int(c_RkRgaBlit(NULL, NULL, NULL), 0);
  mpp_mock_rga_set_enabled(0);
  mpp_destroy(ctx);
  mpp_mock_dec_disarm();
  mpp_mock_dec_release_packets();
  fail_unless_equals_int(mpp_mock_jpeg_attached(), 1);
  fail_unless_equals_int(mpp_mock_jpeg_released(), 0);
  fail_unless_equals_int(mpp_mock_dec_live_packets(), 0);
}
GST_END_TEST

GST_START_TEST(test_four_errors_exhaust_three_restart_budget) {
  mpp_mock_reset();
  mpp_mock_enc_fail_put(4, MPP_ERR_STREAM);
  GstHarness *h = enc_test_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  GstBus *bus = gst_bus_new();
  gst_element_set_bus(h->element, bus);
  unsigned creates_before = mpp_mock_enc_create_calls();
  unsigned destroys_before = mpp_mock_enc_destroy_calls();
  unsigned configs_before = mpp_mock_control_count(MPP_ENC_SET_CFG);

  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  GstMessage *message =
      gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(message != NULL, "restart exhaustion posted no stream error");
  GError *error = NULL;
  gchar *debug = NULL;
  gst_message_parse_error(message, &error, &debug);
  fail_unless(error->domain == GST_STREAM_ERROR);
  fail_unless_equals_int(error->code, GST_STREAM_ERROR_ENCODE);
  fail_unless(g_str_equal(error->message, "encoder restart budget exhausted"));

  guint64 restarts = 0;
  g_object_get(h->element, "encoder-restarts", &restarts, NULL);
  fail_unless_equals_uint64(restarts, 3);
  fail_unless_equals_int(mpp_mock_enc_create_calls(), creates_before + 3);
  fail_unless_equals_int(mpp_mock_enc_destroy_calls(), destroys_before + 3);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG),
                         configs_before + 3);
  g_clear_error(&error);
  g_free(debug);
  gst_message_unref(message);
  gst_element_set_bus(h->element, NULL);
  gst_harness_teardown(h);
  gst_object_unref(bus);
}
GST_END_TEST

GST_START_TEST(test_get_packet_error_restarts_but_timeout_does_not) {
  mpp_mock_reset();
  mpp_mock_enc_fail_get(1, MPP_ERR_TIMEOUT);
  GstHarness *h = enc_test_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  guint64 restarts = 1;
  g_object_get(h->element, "encoder-restarts", &restarts, NULL);
  fail_unless_equals_uint64(restarts, 0);
  gst_harness_teardown(h);

  mpp_mock_reset();
  mpp_mock_enc_fail_get(1, MPP_ERR_STREAM);
  h = enc_test_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  do {
    g_object_get(h->element, "encoder-restarts", &restarts, NULL);
    if (restarts == 1)
      break;
    g_usleep(1000);
  } while (g_get_monotonic_time() < deadline);
  fail_unless_equals_uint64(restarts, 1);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_mock_video_eos_marker_is_bufferless) {
  MppCtx ctx;
  MppApi *api;
  MppPacket packet;
  MppFrame frame = NULL;
  mpp_mock_dec_arm(320, 240);
  mpp_mock_dec_set_output_buffers(1);
  fail_unless_equals_int(mpp_create(&ctx, &api), MPP_OK);
  fail_unless_equals_int(mpp_init(ctx, MPP_CTX_DEC, MPP_VIDEO_CodingAVC), MPP_OK);
  MppFrameFormat format = MPP_FMT_YUV422SP;
  fail_unless_equals_int(api->control(ctx, MPP_DEC_SET_OUTPUT_FORMAT, &format), MPP_OK);
  fail_unless_equals_int(mpp_mock_dec_format_requests(), 1);
  fail_unless_equals_int(mpp_mock_dec_requested_format(), format);
  mpp_mock_dec_plan_flags(0, 1, 0, 1);
  /* A marker before the first picture must not consume its size change. */
  fail_unless_equals_int(mpp_packet_init(&packet, NULL, 0), MPP_OK);
  mpp_packet_set_eos(packet);
  fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_OK);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(frame && mpp_frame_get_eos(frame) && !mpp_frame_get_buffer(frame));
  mpp_frame_deinit(&frame);
  mpp_packet_deinit(&packet);
  fail_unless_equals_int(mpp_packet_init(&packet, NULL, 0), MPP_OK);
  mpp_mock_dec_set_put_result(0, MPP_ERR_BUFFER_FULL);
  for (int i = 0; i < 3; i++)
    fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_ERR_BUFFER_FULL);
  mpp_mock_dec_set_put_result(2, MPP_OK);
  for (int i = 0; i < 2; i++)
    fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_ERR_BUFFER_FULL);
  fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_OK);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(frame && mpp_frame_get_info_change(frame));
  mpp_frame_deinit(&frame);
  mpp_mock_dec_fail_next_ready();
  fail_unless_equals_int(api->control(ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL), MPP_NOK);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(!frame);
  fail_unless_equals_int(api->control(ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL), MPP_OK);
  mpp_mock_dec_set_next_output_result(MPP_ERR_STREAM);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_ERR_STREAM);
  fail_unless(!frame);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(frame && mpp_frame_get_buffer(frame));
  fail_unless(mpp_frame_get_eos(frame) && mpp_frame_get_errinfo(frame));
  fail_if(mpp_frame_get_discard(frame));
  mpp_frame_deinit(&frame);
  mpp_packet_deinit(&packet);
  fail_unless_equals_int(mpp_packet_init(&packet, NULL, 0), MPP_OK);
  mpp_packet_set_eos(packet);
  fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_OK);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(frame && mpp_frame_get_eos(frame));
  fail_unless(mpp_frame_get_buffer(frame) == NULL, "marker owns data");
  mpp_frame_deinit(&frame);
  fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_OK);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(frame && mpp_frame_get_eos(frame) && !mpp_frame_get_buffer(frame));
  mpp_frame_deinit(&frame);
  mpp_mock_dec_swallow_eos(1);
  fail_unless_equals_int(api->decode_put_packet(ctx, packet), MPP_OK);
  fail_unless_equals_int(mpp_mock_dec_accepted_eos(), 4);
  fail_unless_equals_int(api->decode_get_frame(ctx, &frame), MPP_OK);
  fail_unless(!frame);
  g_print("mock proof: initial marker, damaged EOS picture, 2 empty markers, "
          "1 swallowed EOS\n");
  mpp_packet_deinit(&packet);
  mpp_destroy(ctx);
  mpp_mock_dec_disarm();
  mpp_mock_dec_release_packets();
  fail_unless_equals_int(mpp_mock_dec_live_output_buffers(), 0);
}
GST_END_TEST

static Suite *enc_restart_suite(void) {
  Suite *suite = suite_create("enc-restart");
  TCase *test_case = tcase_create("restart-budget");
  TCase *mock = tcase_create("mock-lifetime");
  tcase_add_test(mock, test_mock_packet_ordinals_survive_ring_reuse);
  tcase_add_test(mock, test_mock_changed_settings_only_on_recreation);
  tcase_add_test(mock, test_mock_partial_groups_on_recreation);
  tcase_add_test(mock, test_mock_jpeg_output_owns_matching_packet);
  tcase_add_test(mock, test_mock_interrupted_jpeg_is_not_a_release);
  tcase_add_test(mock, test_mock_video_eos_marker_is_bufferless);
  suite_add_tcase(suite, mock);
  tcase_add_test(test_case, test_four_errors_exhaust_three_restart_budget);
  tcase_add_test(test_case,
                 test_get_packet_error_restarts_but_timeout_does_not);
  suite_add_tcase(suite, test_case);
  return suite;
}

GST_CHECK_MAIN(enc_restart)
