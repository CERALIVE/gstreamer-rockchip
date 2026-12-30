#include "enc-window.h"

extern void mpp_mock_enc_reject_input(void);
extern void mpp_mock_enc_release_packets(unsigned count);

static GstHarness *live_encoder(GstBus *bus) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph264enc", INPUT_CAPS);
  g_object_set(h->element, "max-pending", 4, NULL);
  gst_element_set_bus(h->element, bus);
  return h;
}

static void stop_live_encoder(GstHarness *h, GstBus *bus) {
  gint64 start = g_get_monotonic_time();
  gst_harness_teardown(h);
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  fail_if(gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR));
  gst_object_unref(bus);
}

static void check_silence(gboolean refuse) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  if (refuse)
    mpp_mock_enc_reject_input();
  else
    mpp_mock_enc_arm_reset_drain();
  gint64 start = g_get_monotonic_time();
  GThread *producer = fill_window(h);
  GstMessage *message = gst_bus_timed_pop_filtered(bus, 3 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(message, "silent encoder posted no error");
  gint64 elapsed = g_get_monotonic_time() - start;
  fail_unless(elapsed >= 2 * G_USEC_PER_SEC && elapsed < 3 * G_USEC_PER_SEC);
  fail_unless(GST_MESSAGE_SRC(message) == GST_OBJECT(h->element));
  GError *error = NULL;
  gst_message_parse_error(message, &error, NULL);
  fail_unless(g_error_matches(error, GST_STREAM_ERROR, GST_STREAM_ERROR_ENCODE));
  fail_unless_equals_string(error->message, "encoder returned nothing for 2 s");
  g_clear_error(&error);
  gst_message_unref(message);
  fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_ERROR);
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  fail_unless_equals_int(enc_test_push(h, 5, 30), GST_FLOW_ERROR);
  fail_unless_equals_int(mpp_mock_enc_reset_generation(), 0);
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), refuse ? 0 : 4);
  g_print("silent MPP refuse=%d elapsed=%" G_GINT64_FORMAT "us\n", refuse, elapsed);
  stop_live_encoder(h, bus);
}

GST_START_TEST(test_silent_chip) { check_silence(FALSE); } GST_END_TEST
GST_START_TEST(test_refusing_chip) { check_silence(TRUE); } GST_END_TEST

GST_START_TEST(test_idle_then_temporary_silence) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  fail_if(gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_ERROR));
  mpp_mock_enc_arm_reset_drain();
  fail_unless_equals_int(enc_test_push(h, 1, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 2));
  fail_if(gst_bus_timed_pop_filtered(bus, GST_SECOND, GST_MESSAGE_ERROR));
  mpp_mock_enc_release_packets(2);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  stop_live_encoder(h, bus);
}
GST_END_TEST

GST_START_TEST(test_slow_peer_is_not_chip_silence) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  gst_harness_set_drop_buffers(h, FALSE);
  gst_harness_set_blocking_push_mode(h);
  mpp_mock_enc_arm_reset_drain();
  for (guint i = 0; i < 2; i++)
    fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 2));
  mpp_mock_enc_release_packets(1);
  gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
  while (!gst_harness_buffers_in_queue(h) && g_get_monotonic_time() < deadline)
    g_thread_yield();
  fail_unless_equals_int(gst_harness_buffers_in_queue(h), 1);
  fail_if(gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_ERROR));
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 0);
  gst_buffer_unref(gst_harness_pull(h));
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  fail_if(gst_bus_timed_pop_filtered(bus, GST_SECOND / 4, GST_MESSAGE_ERROR));
  mpp_mock_enc_release_packets(2);
  GstBuffer *packet = gst_harness_pull(h);
  fail_unless(packet);
  gst_buffer_unref(packet);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  stop_live_encoder(h, bus);
}
GST_END_TEST

static Suite *enc_stall_suite(void) {
  Suite *suite = suite_create("enc-stall");
  TCase *tc = tcase_create("progress");
  tcase_set_timeout(tc, 15);
  tcase_add_test(tc, test_silent_chip);
  tcase_add_test(tc, test_refusing_chip);
  tcase_add_test(tc, test_idle_then_temporary_silence);
  tcase_add_test(tc, test_slow_peer_is_not_chip_silence);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_stall)
