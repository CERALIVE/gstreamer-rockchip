#include "enc-test-common.h"
#include "../mock_mpp.h"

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

static Suite *enc_framerate_suite(void) {
  Suite *suite = suite_create("enc-framerate");
  TCase *tc = tcase_create("rate-control");
  tcase_add_test(tc, test_mpp_rates_preserve_caps_across_live_bitrate_changes);
  tcase_add_test(tc, test_fps_out_overrides_only_the_output_rate);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_framerate)
