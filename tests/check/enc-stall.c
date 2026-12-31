#include "enc-window.h"
#include "../../gst/rockchipmpp/gstmppenc.h"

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

extern void mpp_mock_dec_pause_next_reset(void);
extern unsigned mpp_mock_dec_reset_paused(void);
extern void mpp_mock_dec_resume_reset(void);

static gpointer push_eos(gpointer data) {
  return GINT_TO_POINTER(gst_harness_push_event(data, gst_event_new_eos()));
}

GST_START_TEST(test_eos_delivers_late_picture_before_reset) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  gst_harness_set_drop_buffers(h, FALSE);
  mpp_mock_enc_arm_reset_drain();
  for (guint i = 0; i < 3; i++)
    fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 3));
  mpp_mock_dec_pause_next_reset();
  GThread *eos = g_thread_new("eos", push_eos, h);
  GstMppEnc *enc = (GstMppEnc *)h->element;
  gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
  while (!g_atomic_int_get(&enc->flushing) && g_get_monotonic_time() < deadline)
    g_thread_yield();
  fail_unless(g_atomic_int_get(&enc->flushing));
  mpp_mock_enc_release_packets(2);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  fail_if(gst_bus_timed_pop_filtered(bus, 80 * GST_MSECOND, GST_MESSAGE_ERROR));
  mpp_mock_enc_release_packets(3);
  /* The mock also releases packets on reset. Count before that can hide loss. */
  fail_unless(enc_test_wait_uint(mpp_mock_dec_reset_paused, 1));
  guint delivered = gst_harness_buffers_in_queue(h);
  mpp_mock_dec_resume_reset();
  fail_unless(GPOINTER_TO_INT(g_thread_join(eos)));
  fail_unless_equals_int(delivered, 3);
  for (guint i = 0; i < 3; i++) {
    GstBuffer *packet = gst_harness_try_pull(h);
    fail_unless(packet);
    fail_unless_equals_uint64(GST_BUFFER_PTS(packet), gst_util_uint64_scale(i, GST_SECOND, 30));
    gst_buffer_unref(packet);
  }
  stop_live_encoder(h, bus);
}
GST_END_TEST

static gpointer push_picture_then_eos(gpointer data) {
  if (enc_test_push(data, 1, 30) != GST_FLOW_OK)
    return NULL;
  return push_eos(data);
}

GST_START_TEST(test_immediate_eos_delivers_queued_picture_before_reset) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  GstMppEnc *enc = (GstMppEnc *)h->element;
  GstPad *src = GST_VIDEO_ENCODER_SRC_PAD(enc);
  gst_harness_set_drop_buffers(h, FALSE);
  mpp_mock_enc_arm_reset_drain();
  mpp_mock_dec_pause_next_reset();

  /* Keep the output task from submitting the only picture until EOS. */
  GST_PAD_STREAM_LOCK(src);
  GThread *eos = g_thread_new("eos", push_picture_then_eos, h);
  gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
  while (!g_atomic_int_get(&enc->flushing) && g_get_monotonic_time() < deadline)
    g_thread_yield();
  fail_unless(g_atomic_int_get(&enc->flushing));
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), 0);
  GST_PAD_STREAM_UNLOCK(src);

  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 1));
  fail_if(gst_bus_timed_pop_filtered(bus, 500 * GST_MSECOND, GST_MESSAGE_ERROR));
  mpp_mock_enc_release_packets(1);
  fail_unless(enc_test_wait_uint(mpp_mock_dec_reset_paused, 1));
  GstBuffer *packet = gst_harness_try_pull(h);
  mpp_mock_dec_resume_reset();
  fail_unless(GPOINTER_TO_INT(g_thread_join(eos)));
  fail_unless(packet, "reset started before the queued picture was delivered");
  fail_unless_equals_uint64(GST_BUFFER_PTS(packet), GST_SECOND / 30);
  gst_buffer_unref(packet);
  fail_unless_equals_int(gst_harness_buffers_in_queue(h), 0);
  stop_live_encoder(h, bus);
}
GST_END_TEST

GST_START_TEST(test_eos_reports_stall_before_reset) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  mpp_mock_enc_arm_reset_drain();
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 1));
  mpp_mock_dec_pause_next_reset();
  gint64 start = g_get_monotonic_time();
  GThread *eos = g_thread_new("eos", push_eos, h);
  fail_unless(enc_test_wait_uint(mpp_mock_dec_reset_paused, 1));
  gint64 elapsed = g_get_monotonic_time() - start;
  GstMessage *message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
  mpp_mock_dec_resume_reset();
  g_thread_join(eos);
  fail_unless(message, "reset started without an encoder stall error");
  fail_unless(elapsed >= 2 * G_USEC_PER_SEC && elapsed < 3 * G_USEC_PER_SEC);
  GError *error = NULL;
  gst_message_parse_error(message, &error, NULL);
  fail_unless(g_error_matches(error, GST_STREAM_ERROR, GST_STREAM_ERROR_ENCODE));
  fail_unless_equals_string(error->message, "encoder returned nothing for 2 s");
  g_clear_error(&error);
  gst_message_unref(message);
  stop_live_encoder(h, bus);
}
GST_END_TEST

static gpointer flush_stop(gpointer data) {
  return GINT_TO_POINTER(gst_harness_push_event(data, gst_event_new_flush_stop(TRUE)));
}

GST_START_TEST(test_reset_first_poll_miss_does_not_cross_segments) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  GstMppEnc *enc = (GstMppEnc *)h->element;
  gst_harness_set_drop_buffers(h, FALSE);
  mpp_mock_enc_arm_reset_drain();
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 1));
  mpp_mock_dec_pause_next_reset();
  gint64 start = g_get_monotonic_time();
  fail_unless(gst_harness_push_event(h, gst_event_new_flush_start()));
  GThread *stop = g_thread_new("flush-stop", flush_stop, h);
  fail_unless(enc_test_wait_uint(mpp_mock_dec_reset_paused, 1));
  mpp_mock_enc_fail_get(1, MPP_ERR_TIMEOUT);
  mpp_mock_dec_resume_reset();
  fail_unless(GPOINTER_TO_INT(g_thread_join(stop)));
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  GstSegment segment;
  gst_segment_init(&segment, GST_FORMAT_TIME);
  fail_unless(gst_harness_push_event(h, gst_event_new_segment(&segment)));
  fail_unless_equals_int(enc_test_push(h, 100, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  GstBuffer *packet = gst_harness_try_pull(h);
  guint8 id;
  fail_unless(packet && gst_buffer_extract(packet, 0, &id, 1) == 1);
  fail_unless_equals_uint64(GST_BUFFER_PTS(packet), gst_util_uint64_scale(100, GST_SECOND, 30));
  gst_buffer_unref(packet);
  GstMessage *error = gst_bus_timed_pop_filtered(bus, 2500 * GST_MSECOND, GST_MESSAGE_ERROR);
  g_print("new packet=%u pending=%d idle error=%d\n", id,
          g_atomic_int_get(&enc->pending_frames), error != NULL);
  fail_unless_equals_int(id, 2);
  fail_unless_equals_int(g_atomic_int_get(&enc->pending_frames), 0);
  fail_if(error);
  fail_unless_equals_int(gst_harness_buffers_in_queue(h), 0);
  stop_live_encoder(h, bus);
}
GST_END_TEST

GST_START_TEST(test_flush_poll_error_allows_new_segment) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  /* Let the output loop finish its last empty poll before arming reset. */
  GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
  mpp_mock_enc_fail_get(1, MPP_ERR_STREAM);
  GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);
  fail_unless(gst_harness_push_event(h, gst_event_new_flush_start()));
  gst_harness_push_event(h, gst_event_new_flush_stop(TRUE));
  GstSegment segment;
  gst_segment_init(&segment, GST_FORMAT_TIME);
  fail_unless(gst_harness_push_event(h, gst_event_new_segment(&segment)));
  GstFlowReturn results[5];
  for (guint i = 0; i < G_N_ELEMENTS(results); i++)
    results[i] = enc_test_push(h, i + 1, 30);
  for (guint i = 0; i < G_N_ELEMENTS(results); i++)
    fail_unless_equals_int(results[i], GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 6));
  stop_live_encoder(h, bus);
}
GST_END_TEST

GST_START_TEST(test_unresolved_reset_blocks_new_input) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = live_encoder(bus);
  mpp_mock_enc_arm_reset_drain();
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 1));
  mpp_mock_enc_fail_get(G_MAXUINT, MPP_ERR_TIMEOUT);
  gint64 start = g_get_monotonic_time();
  fail_unless(gst_harness_push_event(h, gst_event_new_flush_start()));
  gst_harness_push_event(h, gst_event_new_flush_stop(TRUE));
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 0);
  GstSegment segment;
  gst_segment_init(&segment, GST_FORMAT_TIME);
  fail_unless(gst_harness_push_event(h, gst_event_new_segment(&segment)));
  fail_unless_equals_int(enc_test_push(h, 1, 30), GST_FLOW_ERROR);
  mpp_mock_enc_fail_get(0, MPP_ERR_TIMEOUT);
  fail_unless(gst_harness_push_event(h, gst_event_new_flush_start()));
  fail_unless(gst_harness_push_event(h, gst_event_new_flush_stop(TRUE)));
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 1);
  fail_unless(gst_harness_push_event(h, gst_event_new_segment(&segment)));
  fail_unless_equals_int(enc_test_push(h, 2, 30), GST_FLOW_OK);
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
  tcase_add_test(tc, test_reset_first_poll_miss_does_not_cross_segments);
  tcase_add_test(tc, test_flush_poll_error_allows_new_segment);
  tcase_add_test(tc, test_unresolved_reset_blocks_new_input);
  tcase_add_test(tc, test_eos_delivers_late_picture_before_reset);
  tcase_add_test(tc, test_immediate_eos_delivers_queued_picture_before_reset);
  tcase_add_test(tc, test_eos_reports_stall_before_reset);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_stall)
