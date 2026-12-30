#include "enc-test-common.h"
#include "../mock_mpp.h"
#include "../../gst/rockchipmpp/gstmppenc.h"

#define RAW_CAPS "video/x-raw,format=NV12,width=320,height=240,framerate="

static MockEncPicture push_picture(GstHarness *h, guint index, guint bitrate) {
  MockEncPicture picture;
  g_object_set(h->element, "bitrate", bitrate, NULL);
  fail_unless_equals_int(enc_test_push(h, index, 60), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, index + 1));
  fail_unless(mpp_mock_enc_picture(index, &picture));
  fail_unless_equals_int(picture.bitrate, bitrate);
  return picture;
}

GST_START_TEST(test_mpp_rates_preserve_caps_across_live_bitrate_changes) {
  static const struct {
    gint num, den, mpp_num, mpp_den;
  } rates[] = {
      {60000, 1001, 1978, 33}, {30000, 1001, 989, 33},
      {7013, 234, 989, 33},    {24000, 1001, 959, 40},
      {10000000, 333333, 30, 1}, {1, 100, 1, 40},
      {1199, 40, 1199, 40}, {25, 1, 25, 1}, {30, 1, 30, 1},
      {50, 1, 50, 1}, {60, 1, 60, 1},
  };
  for (guint i = 0; i < G_N_ELEMENTS(rates); i++) {
    mpp_mock_reset();
    gchar *caps = g_strdup_printf(RAW_CAPS "%d/%d", rates[i].num, rates[i].den);
    GstHarness *h = enc_test_harness("mpph264enc", caps);
    g_free(caps);
    for (guint j = 0; j < 2; j++) {
      MockEncPicture pic = push_picture(h, j, j ? 100000000 : 10000000);
      fail_unless_equals_int(pic.fps_in_num, rates[i].mpp_num);
      fail_unless_equals_int(pic.fps_in_denorm, rates[i].mpp_den);
      fail_unless_equals_int(pic.fps_out_num, pic.fps_in_num);
      fail_unless_equals_int(pic.fps_out_denorm, pic.fps_in_denorm);

      GstCaps *out = gst_pad_get_current_caps(h->sinkpad);
      gint num, den;
      fail_unless(out != NULL);
      fail_unless(gst_structure_get_fraction(gst_caps_get_structure(out, 0),
                                             "framerate", &num, &den));
      fail_unless_equals_int(num, rates[i].num);
      fail_unless_equals_int(den, rates[i].den);
      gst_caps_unref(out);
    }
    gst_harness_teardown(h);
  }
}
GST_END_TEST

GST_START_TEST(test_100_mbps_peak_fits_mpp_at_start_and_after_live_change) {
  static const struct {
    guint target, peak, cbr_min, vbr_min;
  } rates[] = {
      {100000000, 104857599, 93750000, 6250000},
      {98000000, 104125000, 91875000, 6125000},
      {100000000, 104857599, 93750000, 6250000},
  };
  const gint modes[] = {MPP_ENC_RC_MODE_CBR, MPP_ENC_RC_MODE_VBR};
  for (guint m = 0; m < G_N_ELEMENTS(modes); m++) {
    mpp_mock_reset();
    GstHarness *h = gst_harness_new("mpph264enc");
    fail_unless(h != NULL);
    g_object_set(h->element, "bitrate", rates[0].target, "rc-mode", modes[m],
                 "zero-copy-pkt", FALSE, NULL);
    gst_harness_set_src_caps_str(h, RAW_CAPS "60000/1001");
    gst_harness_set_drop_buffers(h, TRUE);
    gst_harness_play(h);
    for (guint i = 0; i < G_N_ELEMENTS(rates); i++) {
      push_picture(h, i, rates[i].target);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_max"), rates[i].peak);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_min"),
                             modes[m] == MPP_ENC_RC_MODE_CBR ? rates[i].cbr_min
                                                             : rates[i].vbr_min);
    }
    gst_harness_teardown(h);
  }
}
GST_END_TEST

GST_START_TEST(test_explicit_peak_is_limited_only_at_mpp) {
  static const struct {
    guint target, requested, peak;
  } rates[] = {
      {100000000, 106250000, 104857599},
      {99000000, 102000000, 102000000},
      {100000000, 104857600, 104857599},
  };
  gint mode = __i__ == 0 ? MPP_ENC_RC_MODE_CBR : MPP_ENC_RC_MODE_VBR;
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", mode, "bitrate", rates[0].target,
               "bitrate-max", rates[0].requested, "bitrate-min", 94000000u,
               "zero-copy-pkt", FALSE, NULL);
  gst_harness_set_src_caps_str(h, RAW_CAPS "60000/1001");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  for (guint i = 0; i < G_N_ELEMENTS(rates); i++) {
    guint reported = 0;
    if (i)
      g_object_set(h->element, "bitrate-max", rates[i].requested, NULL);
    push_picture(h, i, rates[i].target);
    g_object_get(h->element, "bitrate-max", &reported, NULL);
    fail_unless_equals_int(reported, rates[i].requested);
    fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_min"), 94000000);
    fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_max"), rates[i].peak);
  }
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_fps_out_overrides_only_the_output_rate) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph265enc", RAW_CAPS "60000/1001");
  g_object_set(h->element, "fps-out", 25, NULL);
  MockEncPicture pic = push_picture(h, 0, 10000000);
  fail_unless_equals_int(pic.fps_in_num, 1978);
  fail_unless_equals_int(pic.fps_in_denorm, 33);
  fail_unless_equals_int(pic.fps_out_num, 25);
  fail_unless_equals_int(pic.fps_out_denorm, 1);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_anti_flicker_fallback_is_cached_per_encoder) {
  for (guint instance = 0; instance < 2; instance++) {
    mpp_mock_reset();
    mpp_mock_enc_cfg_reject_key("tune:anti_flicker_str");
    GstHarness *h = gst_harness_new("mpph264enc");
    fail_unless(h != NULL);
    g_object_set(h->element, "anti-flicker", 3, "bitrate", 10000000u,
                 "rc-mode", 1, "zero-copy-pkt", FALSE, NULL);
    gst_harness_set_src_caps_str(h, RAW_CAPS "60000/1001");
    gst_harness_set_drop_buffers(h, TRUE);
    gst_harness_play(h);
    for (guint i = 0; i <= 10; i++) {
      if (i == 10)
        g_object_set(h->element, "anti-flicker", 0, NULL);
      push_picture(h, i, 10000000 + i * 1000000);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("tune:atf_str"),
                             i == 10 ? 0 : 3);
      fail_unless_equals_int(
          mpp_mock_enc_rejected_writes("tune:anti_flicker_str"), 1);
    }
    gst_harness_teardown(h);
  }
}
GST_END_TEST

GST_START_TEST(test_refusing_both_anti_flicker_names_blocks_start) {
  mpp_mock_reset();
  mpp_mock_enc_cfg_reject_key("tune:anti_flicker_str");
  mpp_mock_enc_cfg_reject_key("tune:atf_str");
  GstHarness *h = enc_test_harness("mpph264enc", RAW_CAPS "30/1");
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(mpp_mock_enc_rejected_writes("tune:anti_flicker_str"), 1);
  fail_unless_equals_int(mpp_mock_enc_rejected_writes("tune:atf_str"), 1);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG), 0);
  gst_harness_teardown(h);
}
GST_END_TEST

/* Only this instance refuses a control. The shared mock dispatch is read-only. */
extern unsigned mpp_mock_enc_ref_cfg_calls(void);
static MppApi *original;
static MpiCmd refused;
static unsigned attempts;

static MPP_RET refuse_once(MppCtx ctx, MpiCmd cmd, MppParam param) {
  if (cmd == refused && ++attempts == 1)
    return MPP_NOK;
  return original->control(ctx, cmd, param);
}

static void retry_control(MpiCmd cmd) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph264enc", RAW_CAPS "30/1");
  GstMppEnc *enc = (GstMppEnc *)h->element;
  gst_harness_set_drop_buffers(h, FALSE);
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  gst_buffer_unref(gst_harness_pull(h));
  GST_VIDEO_ENCODER_STREAM_LOCK(enc);
  original = enc->mpi;
  MppApi api = *original;
  refused = cmd;
  attempts = 0;
  api.control = refuse_once;
  enc->mpi = &api;
  GST_VIDEO_ENCODER_STREAM_UNLOCK(enc);
  g_object_set(h->element, "header-mode", 1, "sei-mode", 1, "bitrate", 500000,
               "num-temporal-layers", 2, NULL);
  GstFlowReturn refusal_flow = enc_test_push(h, 1, 30);
  int header = enc->applied_header, sei = enc->applied_sei;
  fail_unless_equals_int(enc_test_push(h, 2, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  GST_VIDEO_ENCODER_STREAM_LOCK(enc);
  enc->mpi = original;
  GST_VIDEO_ENCODER_STREAM_UNLOCK(enc);
  g_print("control %d attempts=%u refusal_flow=%d header=%d sei=%d\n", cmd, attempts, refusal_flow, header, sei);
  fail_unless_equals_int(attempts, 2);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_calls(), 2);
  fail_unless_equals_int(refusal_flow, GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(header, 0);
  fail_unless_equals_int(sei, 0);
  fail_unless_equals_int(enc->applied_header, 1);
  fail_unless_equals_int(enc->applied_sei, 1);
  MockEncPicture picture;
  fail_unless(mpp_mock_enc_picture(1, &picture));
  fail_unless_equals_int(picture.bitrate, 500000);
  GstBuffer *output = gst_harness_try_pull(h);
  fail_unless(output);
  fail_unless_equals_uint64(GST_BUFFER_PTS(output), gst_util_uint64_scale(2, GST_SECOND, 30));
  gst_buffer_unref(output);
  gst_harness_teardown(h);
}

GST_START_TEST(test_header_retry) { retry_control(MPP_ENC_SET_HEADER_MODE); } GST_END_TEST
GST_START_TEST(test_sei_retry) { retry_control(MPP_ENC_SET_SEI_CFG); } GST_END_TEST
GST_START_TEST(test_cfg_retry) { retry_control(MPP_ENC_SET_CFG); } GST_END_TEST

extern void mpp_mock_enc_set_packet_intra(unsigned ordinal, int intra);
extern unsigned mpp_mock_enc_queued_packets(void);
extern void mpp_mock_enc_release_packets(unsigned count);

GST_START_TEST(test_pending_header_does_not_relabel_intra) {
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();
  mpp_mock_enc_set_packet_intra(0, TRUE);
  GstHarness *h = enc_test_harness("mpph264enc", RAW_CAPS "30/1");
  gst_harness_set_drop_buffers(h, FALSE);
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 1));
  g_object_set(h->element, "header-mode", 1, NULL);
  mpp_mock_enc_release_packets(1);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  GstBuffer *packet = gst_harness_try_pull(h);
  fail_unless(packet);
  fail_if(GST_BUFFER_FLAG_IS_SET(packet, GST_BUFFER_FLAG_HEADER));
  gst_buffer_unref(packet);
  gst_harness_teardown(h);
}
GST_END_TEST

static Suite *enc_framerate_suite(void) {
  Suite *suite = suite_create("enc-framerate");
  TCase *tc = tcase_create("rate-control");
  tcase_add_test(tc, test_mpp_rates_preserve_caps_across_live_bitrate_changes);
  tcase_add_test(tc, test_100_mbps_peak_fits_mpp_at_start_and_after_live_change);
  tcase_add_loop_test(tc, test_explicit_peak_is_limited_only_at_mpp, 0, 2);
  tcase_add_test(tc, test_fps_out_overrides_only_the_output_rate);
  tcase_add_test(tc, test_anti_flicker_fallback_is_cached_per_encoder);
  tcase_add_test(tc, test_refusing_both_anti_flicker_names_blocks_start);
  tcase_add_test(tc, test_header_retry);
  tcase_add_test(tc, test_sei_retry);
  tcase_add_test(tc, test_cfg_retry);
  tcase_add_test(tc, test_pending_header_does_not_relabel_intra);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_framerate)
