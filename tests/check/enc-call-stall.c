/* MPP makes the caller of a live control wait for its own encoder thread. When
 * that thread is stuck the call never returns, while the stream lock is held. */
#include "enc-test-common.h"
#include "../../gst/rockchipmpp/gstmppenc.h"
#include "../mock_mpp.h"

extern unsigned mpp_mock_enc_queued_packets(void);
extern unsigned mpp_mock_enc_reset_generation(void);
extern void mpp_mock_enc_release_packets(unsigned count);

#define INPUT_CAPS "video/x-raw,format=NV12,width=320,height=240,framerate=30/1"

/* Only this instance's table is replaced. The shared mock stays read-only. */
static struct {
  GMutex lock;
  GCond cond;
  MppApi api;
  MpiCmd cmd;
  gboolean entered, released;
} held;

static MppApi *original;

static MPP_RET hold_first(MppCtx ctx, MpiCmd cmd, MppParam param) {
  g_mutex_lock(&held.lock);
  if (cmd == held.cmd && !held.entered) {
    held.entered = TRUE;
    g_cond_broadcast(&held.cond);
    while (!held.released)
      g_cond_wait(&held.cond, &held.lock);
  }
  g_mutex_unlock(&held.lock);
  return original->control(ctx, cmd, param);
}

static void wait_held(void) {
  gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  g_mutex_lock(&held.lock);
  while (!held.entered)
    fail_unless(g_cond_wait_until(&held.cond, &held.lock, deadline),
                "the control call never started");
  g_mutex_unlock(&held.lock);
}

static void release_held(void) {
  g_mutex_lock(&held.lock);
  held.released = TRUE;
  g_cond_broadcast(&held.cond);
  g_mutex_unlock(&held.lock);
}

static GstHarness *held_encoder(GstBus *bus, MpiCmd cmd) {
  mpp_mock_reset();
  GstHarness *h = enc_test_harness("mpph264enc", INPUT_CAPS);
  GstMppEnc *enc = (GstMppEnc *)h->element;
  gst_element_set_bus(h->element, bus);
  /* The first picture carries the initial settings through the real table. */
  fail_unless_equals_int(enc_test_push(h, 0, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 1));
  GST_VIDEO_ENCODER_STREAM_LOCK(enc);
  original = enc->mpi;
  held.api = *original;
  held.api.control = hold_first;
  held.cmd = cmd;
  enc->mpi = &held.api;
  GST_VIDEO_ENCODER_STREAM_UNLOCK(enc);
  return h;
}

/* Pretend the last accepted picture or packet was this much longer ago. */
static void age_progress(GstHarness *h, gint64 usec) {
  GstMppEnc *enc = (GstMppEnc *)h->element;
  GST_VIDEO_ENCODER_STREAM_LOCK(enc);
  enc->last_progress -= usec;
  GST_VIDEO_ENCODER_STREAM_UNLOCK(enc);
}

typedef struct {
  GstHarness *h;
  guint index;
} Push;

static gpointer push_picture(gpointer data) {
  Push *push = data;
  return GINT_TO_POINTER(enc_test_push(push->h, push->index, 30));
}

/* A setting blocks the thread that brings the picture. A key frame request
 * blocks the output task, and with it the thread that brings the next one. */
static GThread *enter_call(Push *push, MpiCmd cmd) {
  if (cmd == MPP_ENC_SET_IDR_FRAME) {
    fail_unless(gst_harness_push_upstream_event(
        push->h, gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0)));
    fail_unless_equals_int(enc_test_push(push->h, push->index++, 30), GST_FLOW_OK);
    wait_held();
  } else {
    g_object_set(push->h->element, "bitrate", 600, NULL);
  }
  GThread *producer = g_thread_new("producer", push_picture, push);
  wait_held();
  return producer;
}

static void stop_encoder(GstHarness *h, GstBus *bus) {
  gint64 start = g_get_monotonic_time();
  gst_harness_teardown(h);
  fail_unless(g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  fail_if(gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR), "a second error was posted");
  gst_object_unref(bus);
}

static void check_stuck(MpiCmd cmd, guint delay_ms) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = held_encoder(bus, cmd);
  mpp_mock_enc_arm_reset_drain();
  gint64 stalled = g_get_monotonic_time();
  for (guint i = 1; i < 4; i++)
    fail_unless_equals_int(enc_test_push(h, i, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 4));
  fail_if(gst_bus_timed_pop_filtered(bus, delay_ms * GST_MSECOND, GST_MESSAGE_ERROR));

  Push push = {h, 4};
  GThread *producer = enter_call(&push, cmd);
  GstMessage *message = gst_bus_timed_pop_filtered(bus, 3 * GST_SECOND, GST_MESSAGE_ERROR);
  gint64 elapsed = g_get_monotonic_time() - stalled;
  g_print("stuck control %x after %u ms: %s at %" G_GINT64_FORMAT " us\n", cmd,
          delay_ms, message ? "error" : "no error", elapsed);
  fail_unless(message, "no error while the call was stuck");
  fail_unless(elapsed >= 2 * G_USEC_PER_SEC && elapsed < 3 * G_USEC_PER_SEC);
  fail_unless(GST_MESSAGE_SRC(message) == GST_OBJECT(h->element));
  GError *error = NULL;
  gst_message_parse_error(message, &error, NULL);
  fail_unless(g_error_matches(error, GST_STREAM_ERROR, GST_STREAM_ERROR_ENCODE));
  fail_unless_equals_string(error->message, "encoder returned nothing for 2 s");
  g_clear_error(&error);
  gst_message_unref(message);
  fail_unless_equals_int(mpp_mock_enc_reset_generation(), 0);

  /* The call may still return. Going on with MPP would then meet a second
   * failure here, which has to stay off the bus. */
  mpp_mock_enc_fail_put(1, MPP_ERR_STREAM);
  mpp_mock_fail_next_create();
  release_held();
  fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_ERROR);
  fail_unless_equals_int(enc_test_push(h, 6, 30), GST_FLOW_ERROR);
  stop_encoder(h, bus);
}

GST_START_TEST(test_stuck_setting) { check_stuck(MPP_ENC_SET_CFG, 0); } GST_END_TEST
GST_START_TEST(test_stuck_key_frame) { check_stuck(MPP_ENC_SET_IDR_FRAME, 0); } GST_END_TEST
/* The limit counts from the stall, not from the setting that came later. */
GST_START_TEST(test_setting_late_in_a_stall) { check_stuck(MPP_ENC_SET_CFG, 1500); } GST_END_TEST

static void check_slow(MpiCmd cmd) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = held_encoder(bus, cmd);
  /* Nothing is pending, so a long camera pause must not count. */
  age_progress(h, 10 * G_USEC_PER_SEC);
  Push push = {h, 1};
  GThread *producer = enter_call(&push, cmd);
  fail_if(gst_bus_timed_pop_filtered(bus, GST_SECOND, GST_MESSAGE_ERROR));
  release_held();
  fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_OK);
  fail_unless_equals_int(enc_test_push(h, push.index + 1, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, push.index + 2));
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         cmd == MPP_ENC_SET_CFG ? 600 : 500);
  stop_encoder(h, bus);
}

GST_START_TEST(test_slow_setting) { check_slow(MPP_ENC_SET_CFG); } GST_END_TEST
GST_START_TEST(test_slow_key_frame) { check_slow(MPP_ENC_SET_IDR_FRAME); } GST_END_TEST

/* The chip answered while the call kept the output task from collecting it. */
GST_START_TEST(test_slow_setting_across_the_limit) {
  GstBus *bus = gst_bus_new();
  GstHarness *h = held_encoder(bus, MPP_ENC_SET_CFG);
  mpp_mock_enc_arm_reset_drain();
  fail_unless_equals_int(enc_test_push(h, 1, 30), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_queued_packets, 2));
  age_progress(h, 1600 * G_TIME_SPAN_MILLISECOND);
  Push push = {h, 2};
  GThread *producer = enter_call(&push, MPP_ENC_SET_CFG);
  mpp_mock_enc_release_packets(3);
  fail_if(gst_bus_timed_pop_filtered(bus, 600 * GST_MSECOND, GST_MESSAGE_ERROR));
  release_held();
  fail_unless_equals_int(GPOINTER_TO_INT(g_thread_join(producer)), GST_FLOW_OK);
  fail_unless(enc_test_wait_uint(mpp_mock_enc_packet_deinits, 3));
  stop_encoder(h, bus);
}
GST_END_TEST

static Suite *enc_call_stall_suite(void) {
  Suite *suite = suite_create("enc-call-stall");
  TCase *tc = tcase_create("control");
  tcase_set_timeout(tc, 15);
  tcase_add_test(tc, test_stuck_setting);
  tcase_add_test(tc, test_stuck_key_frame);
  tcase_add_test(tc, test_setting_late_in_a_stall);
  tcase_add_test(tc, test_slow_setting);
  tcase_add_test(tc, test_slow_key_frame);
  tcase_add_test(tc, test_slow_setting_across_the_limit);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(enc_call_stall)
