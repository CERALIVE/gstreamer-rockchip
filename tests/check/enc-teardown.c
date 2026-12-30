#include "enc-test-common.h"
#include "../../gst/rockchipmpp/gstmppenc.h"

/* Widen the observed reset -> parent PAUSED_TO_READY window, without changing
 * the plugin's reset, dirty flag, frame admission, or negotiation code. */
typedef struct {
  GMutex mutex;
  GCond cond;
  GstElement *encoder;
  gboolean queued, reset_done, handled;
  guint buffers;
  GstFlowReturn flow;
  gint errors;
  guint configs;
  GstStateChangeReturn (*change_state)(GstElement *, GstStateChange);
  GstFlowReturn (*handle_frame)(GstVideoEncoder *, GstVideoCodecFrame *);
} Teardown;

static Teardown race;

static void wait_for(gboolean *condition) {
  gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  while (!*condition)
    fail_unless(g_cond_wait_until(&race.cond, &race.mutex, deadline),
                "teardown rendezvous timed out");
}

static GstPadProbeReturn hold_queued_frame(GstPad *pad, GstPadProbeInfo *info,
                                           gpointer data) {
  (void)pad;
  (void)info;
  (void)data;
  g_mutex_lock(&race.mutex);
  if (++race.buffers == 2) {
    race.queued = TRUE;
    g_cond_broadcast(&race.cond);
    wait_for(&race.reset_done);
  }
  g_mutex_unlock(&race.mutex);
  return GST_PAD_PROBE_OK;
}

static GstFlowReturn observe_frame(GstVideoEncoder *encoder,
                                   GstVideoCodecFrame *frame) {
  GstFlowReturn flow = race.handle_frame(encoder, frame);
  g_mutex_lock(&race.mutex);
  if (race.reset_done) {
    race.flow = flow;
    race.handled = TRUE;
    g_cond_broadcast(&race.cond);
  }
  g_mutex_unlock(&race.mutex);
  return flow;
}

static GstStateChangeReturn after_reset(GstElement *element,
                                        GstStateChange transition) {
  if (element == race.encoder && transition == GST_STATE_CHANGE_PAUSED_TO_READY) {
    GstMppEnc *mpp = (GstMppEnc *)element;
    fail_unless(g_atomic_int_get(&mpp->flushing));
    fail_unless(mpp->prop_dirty);
    fail_unless(gst_pad_get_task_state(GST_VIDEO_ENCODER_SRC_PAD(element)) !=
                GST_TASK_STARTED);
    /* The real board trace has already lost its src caps at this point. */
    fail_unless(gst_pad_set_active(GST_VIDEO_ENCODER_SRC_PAD(element), FALSE));
    fail_if(gst_pad_has_current_caps(GST_VIDEO_ENCODER_SRC_PAD(element)));
    race.configs = mpp_mock_control_count(MPP_ENC_SET_CFG);
    g_mutex_lock(&race.mutex);
    race.reset_done = TRUE;
    g_cond_broadcast(&race.cond);
    wait_for(&race.handled);
    g_mutex_unlock(&race.mutex);
  }
  return race.change_state(element, transition);
}

static GstBusSyncReply observe_bus(GstBus *bus, GstMessage *message,
                                   gpointer data) {
  (void)bus;
  (void)data;
  if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_error(message, &error, &debug);
    g_printerr("BUS_ERROR %s: %s (%s)\n", GST_OBJECT_NAME(message->src),
               error->message, debug ? debug : "");
    g_atomic_int_inc(&race.errors);
    g_clear_error(&error);
    g_free(debug);
  }
  return GST_BUS_PASS;
}

static void teardown_race(const gchar *factory) {
  mpp_mock_reset();
  race = (Teardown){0};
  g_mutex_init(&race.mutex);
  g_cond_init(&race.cond);
  gchar *description = g_strdup_printf(
      "videotestsrc ! video/x-raw,format=NV12,width=320,height=240,"
      "framerate=30/1 ! queue ! %s name=enc zero-copy-pkt=false ! "
      "fakesink sync=false async=false", factory);
  GError *error = NULL;
  GstElement *pipeline = gst_parse_launch(description, &error);
  g_free(description);
  fail_unless(error == NULL, "%s", error ? error->message : "");
  race.encoder = gst_bin_get_by_name(GST_BIN(pipeline), "enc");
  GstVideoEncoderClass *codec = GST_VIDEO_ENCODER_GET_CLASS(race.encoder);
  GstElementClass *base = g_type_class_ref(GST_TYPE_VIDEO_ENCODER);
  race.change_state = base->change_state;
  race.handle_frame = codec->handle_frame;
  base->change_state = after_reset;
  codec->handle_frame = observe_frame;
  GstPad *sink = gst_element_get_static_pad(race.encoder, "sink");
  gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, hold_queued_frame, NULL, NULL);
  GstBus *bus = gst_element_get_bus(pipeline);
  gst_bus_set_sync_handler(bus, observe_bus, NULL, NULL);
  fail_if(gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE);
  g_mutex_lock(&race.mutex);
  wait_for(&race.queued);
  g_mutex_unlock(&race.mutex);
  fail_unless_equals_int(g_atomic_int_get(&race.errors), 0);

  /* No FLUSH_START workaround: the upstream queue is still delivering while
   * the calling thread performs the real downward state transition. */
  fail_unless_equals_int(gst_element_set_state(pipeline, GST_STATE_READY),
                         GST_STATE_CHANGE_SUCCESS);
  guint configs = mpp_mock_control_count(MPP_ENC_SET_CFG) - race.configs;
  g_printerr("%s late-flow=%s property-applies=%u bus-errors=%d\n", factory,
             gst_flow_get_name(race.flow), configs, g_atomic_int_get(&race.errors));
  base->change_state = race.change_state;
  codec->handle_frame = race.handle_frame;
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
  gst_object_unref(bus);
  gst_object_unref(sink);
  gst_object_unref(race.encoder);
  gst_object_unref(pipeline);
  g_type_class_unref(base);
  g_cond_clear(&race.cond);
  g_mutex_clear(&race.mutex);
  fail_unless_equals_int(race.flow, GST_FLOW_FLUSHING);
  fail_unless_equals_int(configs, 0);
  fail_unless_equals_int(g_atomic_int_get(&race.errors), 0);
}

GST_START_TEST(test_h265_late_frame) { teardown_race("mpph265enc"); } GST_END_TEST
GST_START_TEST(test_h264_late_frame) { teardown_race("mpph264enc"); } GST_END_TEST
GST_START_TEST(test_vp8_late_frame) { teardown_race("mppvp8enc"); } GST_END_TEST
GST_START_TEST(test_jpeg_late_frame) { teardown_race("mppjpegenc"); } GST_END_TEST

extern unsigned mpp_mock_enc_queued_packets(void);
extern unsigned mpp_mock_enc_reset_generation(void);

#define INPUT_CAPS "video/x-raw,format=NV12,width=320,height=240,framerate=30/1"

static gpointer push_extra(gpointer data) {
  return GINT_TO_POINTER(enc_test_push(data, 4, 30));
}

static GThread *fill_window(GstHarness *h) {
  for (guint i = 0; i < 4; i++)
    fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_OK);
  GThread *producer = g_thread_new("full-window", push_extra, h);
  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
  gboolean converted;
  do {
    GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
    GList *frames = gst_video_encoder_get_frames(encoder);
    GstVideoCodecFrame *extra = g_list_nth_data(frames, 4);
    converted = extra && extra->output_buffer;
    g_list_free_full(frames, (GDestroyNotify)gst_video_codec_frame_unref);
    GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);
    if (!converted)
      g_thread_yield();
  } while (!converted && g_get_monotonic_time() < deadline);
  fail_unless(converted, "producer did not reach capacity wait");
  return producer;
}

GST_START_TEST(test_pad_flush_cancels_full_window) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph264enc", INPUT_CAPS);
  g_object_set(h->element, "max-pending", 4, NULL);
  for (guint i = 0; i < 2; i++) {
    mpp_mock_enc_arm_reset_drain();
    GThread *producer = fill_window(h);
    fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 4 * (i + 1)));
    gint64 start = g_get_monotonic_time();
    fail_unless(gst_harness_push_event(h, gst_event_new_flush_start()));
    fail_unless(gst_harness_push_event(h, gst_event_new_flush_stop(TRUE)));
    fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_FLUSHING);
    fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
    fail_unless_equals_int(mpp_mock_enc_reset_generation(), i + 1);
    fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 4 * (i + 1));
    GstSegment segment;
    gst_segment_init(&segment, GST_FORMAT_TIME);
    fail_unless(gst_harness_push_event(h, gst_event_new_segment(&segment)));
  }
  fail_unless_equals_int(enc_test_push(h, 5, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 9));
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_stop_never_pushes_converted_input) {
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();
  GstHarness *h = enc_test_harness("mpph264enc", INPUT_CAPS);
  gst_harness_set_drop_buffers(h, FALSE);
  g_object_set(h->element, "max-pending", 4, NULL);
  GThread *producer = fill_window(h);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 4));
  gint64 start = g_get_monotonic_time();
  fail_unless_equals_int(gst_element_set_state(h->element, GST_STATE_READY),
                         GST_STATE_CHANGE_SUCCESS);
  fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_FLUSHING);
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  GstBuffer *packet;
  while ((packet = gst_harness_try_pull(h))) {
    fail_unless_equals_uint64(gst_buffer_get_size(packet), 1);
    fail_if(GST_BUFFER_PTS(packet) == gst_util_uint64_scale(4, GST_SECOND, 30));
    gst_buffer_unref(packet);
  }
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 4);
  gst_harness_teardown(h);
}
GST_END_TEST

extern void mpp_mock_enc_reject_ref_cfg(int reject);

GST_START_TEST(test_refused_settings_keep_packet_times) {
  const char *factories[] = {"mpph264enc", "mpph265enc", "mppvp8enc", "mppjpegenc"};
  const guint accepted[] = {0, 3, 4, 5};
  for (guint k = 0; k < G_N_ELEMENTS(factories); k++) {
    mpp_mock_reset();
    GstHarness *h = enc_test_harness(factories[k], INPUT_CAPS);
    gst_harness_set_drop_buffers(h, FALSE);
    fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
    fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
    mpp_mock_enc_reject_ref_cfg(TRUE);
    g_object_set(h->element, "num-temporal-layers", 2, NULL);
    for (guint i = 1; i <= 2; i++)
      fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_NOT_NEGOTIATED);
    mpp_mock_enc_reject_ref_cfg(FALSE);
    for (guint i = 3; i <= 5; i++)
      fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_OK);
    fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 4));
    fail_unless_equals_int(gst_harness_buffers_in_queue(h), 4);
    for (guint i = 0; i < G_N_ELEMENTS(accepted); i++) {
      GstBuffer *b = gst_harness_try_pull(h);
      fail_unless(b);
      fail_unless_equals_uint64(GST_BUFFER_PTS(b),
                                gst_util_uint64_scale(accepted[i], GST_SECOND, 30));
      fail_unless_equals_uint64(GST_BUFFER_DTS(b), GST_BUFFER_PTS(b));
      gst_buffer_unref(b);
    }
    fail_if(gst_video_encoder_get_oldest_frame(GST_VIDEO_ENCODER(h->element)));
    gst_harness_teardown(h);
  }
}
GST_END_TEST

GST_START_TEST(test_invalid_level_stays_refused) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph264enc", INPUT_CAPS);
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  g_object_set(h->element, "bitrate", 2000000000, NULL);
  for (guint i = 1; i <= 2; i++)
    fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_NOT_NEGOTIATED);
  g_object_set(h->element, "bitrate", 500000, NULL);
  fail_unless_equals_int(enc_test_push(h, 3, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"), 500000);
  gst_harness_teardown(h);
}
GST_END_TEST

static GstHarness *late_peer;
static gboolean late_caps;

static GstStateChangeReturn deliver_late_event(GstElement *element,
                                               GstStateChange transition) {
  if (element == late_peer->element && transition == GST_STATE_CHANGE_PAUSED_TO_READY) {
    GstMppEnc *enc = (GstMppEnc *)element;
    fail_unless(g_atomic_int_get(&enc->flushing));
    guint configs = mpp_mock_control_count(MPP_ENC_SET_CFG);
    if (late_caps) {
      GstCaps *caps = gst_caps_from_string(INPUT_CAPS ",colorimetry=bt709");
      gst_harness_push_event(late_peer, gst_event_new_caps(caps));
      gst_caps_unref(caps);
    } else {
      fail_unless(gst_harness_push_event(late_peer, gst_event_new_flush_start()));
      fail_unless(gst_harness_push_event(late_peer, gst_event_new_flush_stop(TRUE)));
      GstSegment segment;
      gst_segment_init(&segment, GST_FORMAT_TIME);
      fail_unless(gst_harness_push_event(late_peer, gst_event_new_segment(&segment)));
    }
    GstFlowReturn flow = enc_test_push(late_peer, 1, 30);
    fail_if(gst_pad_get_task_state(GST_VIDEO_ENCODER_SRC_PAD(element)) == GST_TASK_STARTED);
    fail_unless(g_atomic_int_get(&enc->flushing));
    fail_unless(flow == GST_FLOW_FLUSHING || flow == GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG), configs);
  }
  return race.change_state(element, transition);
}

static void late_event(gboolean caps) {
  mpp_mock_reset();
  late_caps = caps;
  late_peer = enc_test_harness("mpph264enc", INPUT_CAPS);
  fail_unless_equals_int(enc_test_push(late_peer, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  GstElementClass *base = g_type_class_ref(GST_TYPE_VIDEO_ENCODER);
  race.change_state = base->change_state;
  base->change_state = deliver_late_event;
  gint64 start = g_get_monotonic_time();
  fail_unless_equals_int(gst_element_set_state(late_peer->element, GST_STATE_READY),
                         GST_STATE_CHANGE_SUCCESS);
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  base->change_state = race.change_state;
  g_type_class_unref(base);
  gst_harness_play(late_peer);
  gst_harness_set_src_caps_str(late_peer, INPUT_CAPS);
  fail_unless_equals_int(enc_test_push(late_peer, 2, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 2));
  gst_harness_teardown(late_peer);
}

GST_START_TEST(test_late_caps_cannot_restart) { late_event(TRUE); } GST_END_TEST
GST_START_TEST(test_late_flush_cannot_restart) { late_event(FALSE); } GST_END_TEST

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

static Suite *enc_teardown_suite(void) {
  Suite *suite = suite_create("enc-teardown");
  TCase *tc = tcase_create("late-input");
  tcase_set_timeout(tc, 15);
  tcase_add_test(tc, test_h265_late_frame);
  tcase_add_test(tc, test_h264_late_frame);
  tcase_add_test(tc, test_vp8_late_frame);
  tcase_add_test(tc, test_jpeg_late_frame);
  tcase_add_test(tc, test_pad_flush_cancels_full_window);
  tcase_add_test(tc, test_stop_never_pushes_converted_input);
  tcase_add_test(tc, test_refused_settings_keep_packet_times);
  tcase_add_test(tc, test_invalid_level_stays_refused);
  tcase_add_test(tc, test_late_caps_cannot_restart);
  tcase_add_test(tc, test_late_flush_cannot_restart);
  tcase_add_test(tc, test_silent_chip);
  tcase_add_test(tc, test_refusing_chip);
  tcase_add_test(tc, test_idle_then_temporary_silence);
  tcase_add_test(tc, test_slow_peer_is_not_chip_silence);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_teardown)
