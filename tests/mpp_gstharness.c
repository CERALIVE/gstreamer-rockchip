#include "config.h"
#include "mock_mpp.h"

#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>
#include <gst/video/video.h>
#include <limits.h>
#include <rockchip/rk_mpi_cmd.h>
#include <stdatomic.h>
#include <unistd.h>
extern int mpp_mock_last_cfg_s32(const char *name);
extern int64_t mpp_mock_enc_cfg_record_value(unsigned index, const char *name);
extern unsigned mpp_mock_enc_cfg_record_count(void);
extern unsigned mpp_mock_enc_cfg_record_dropped(void);
extern int mpp_mock_enc_cfg_record_s32(unsigned index, const char *name);
extern void mpp_mock_enc_cfg_reject_key(const char *key);
extern void mpp_mock_enc_pause_next_bps_target(void);
extern unsigned mpp_mock_enc_bps_target_paused(void);
extern void mpp_mock_enc_resume_bps_target(void);
extern void mpp_mock_enc_pause_next_set_cfg(void);
extern unsigned mpp_mock_enc_set_cfg_paused(void);
extern void mpp_mock_enc_resume_set_cfg(void);
extern unsigned mpp_mock_control_count(int cmd);
extern void mpp_mock_enc_reject_ref_cfg(int reject);
extern unsigned mpp_mock_enc_ref_cfg_calls(void);
extern unsigned mpp_mock_enc_ref_cfg_resets(void);
extern unsigned mpp_mock_frame_set_buffer_count(void);
extern void mpp_mock_enc_arm_reset_drain(void);
extern void mpp_mock_enc_release_packets(unsigned count);
extern void mpp_mock_enc_reject_input(void);
extern void mpp_mock_enc_accept_input(void);
extern unsigned mpp_mock_enc_put_rejections(void);
extern unsigned mpp_mock_enc_geometry_record_count(void);
extern unsigned mpp_mock_enc_geometry_width(unsigned index);
extern unsigned mpp_mock_enc_geometry_height(unsigned index);
extern void mpp_mock_enc_set_empty_polls_between_packets(unsigned count);
extern unsigned mpp_mock_enc_gap_empty_polls(void);
extern void mpp_mock_enc_set_packet_length(unsigned ordinal, size_t length);
extern void mpp_mock_enc_set_packet_intra(unsigned ordinal, int intra);
extern unsigned mpp_mock_enc_queued_packets(void);
extern unsigned mpp_mock_enc_dequeued_packets(void);
extern unsigned mpp_mock_enc_queue_depth(void);
extern unsigned mpp_mock_enc_duplicate_dequeues(void);
extern unsigned mpp_mock_enc_reset_generation(void);
extern unsigned mpp_mock_enc_empty_polls_for_generation(unsigned generation);
extern unsigned mpp_mock_enc_packet_deinits(void);
extern unsigned mpp_mock_enc_packet_double_deinits(void);
extern unsigned mpp_mock_enc_live_packets(void);
extern unsigned mpp_mock_enc_live_buffers(void);
extern void mpp_mock_arm_unmappable_buffer(void);
extern unsigned mpp_mock_unmappable_buffers(void);
extern void mpp_mock_rga_set_enabled(int enabled);
extern void mpp_mock_reset(void);

static atomic_uint reset_output_count;
static guint8 reset_output_ids[8];
static GstClockTime reset_output_pts[8];
static atomic_int fail_first_reset_output;

typedef struct {
  GstElement *element;
  guint bitrate;
  atomic_int failed;
} PausedPropertySet;

typedef struct {
  GstElement *element;
  guint final_bitrate;
  atomic_int failed;
} PropertyHammer;

typedef struct {
  GstHarness *harness;
  guint frame_index;
  atomic_int started;
  atomic_int done;
  GstFlowReturn result;
} BlockingPush;

typedef struct {
  GstHarness *harness;
  atomic_int started;
  atomic_int done;
  gboolean result;
} FlushRequest;

/* gst_mpp_enc_handle_frame() only queues the frame and broadcasts; the
 * mpp_frame_set_buffer() call happens later on the encoder's srcpad task
 * thread. Sampling the counter straight after gst_harness_push() therefore
 * races the encode task, so wait for it instead. */
static gboolean wait_for_encoder_frame(void) {
  gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
  while (!mpp_mock_frame_set_buffer_count()) {
    if (g_get_monotonic_time() > deadline)
      return FALSE;
    g_usleep(1000);
  }
  return TRUE;
}

static gboolean wait_for_uint(unsigned (*read_value)(void), unsigned want) {
  gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
  while (read_value() < want) {
    if (g_get_monotonic_time() > deadline)
      return FALSE;
    g_usleep(1000);
  }
  return TRUE;
}

static gboolean wait_for_atomic(atomic_int *value, gint64 timeout_us) {
  gint64 deadline = g_get_monotonic_time() + timeout_us;
  while (!atomic_load(value)) {
    if (g_get_monotonic_time() >= deadline)
      return FALSE;
    g_usleep(1000);
  }
  return TRUE;
}

static unsigned encoder_frame_count(GstElement *element) {
  GList *frames = gst_video_encoder_get_frames(GST_VIDEO_ENCODER(element));
  unsigned count = g_list_length(frames);
  g_list_free_full(frames, (GDestroyNotify)gst_video_codec_frame_unref);
  return count;
}

static gpointer push_blocked_frame(gpointer data) {
  BlockingPush *push = data;
  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  GST_BUFFER_PTS(frame) = push->frame_index * (GST_SECOND / 30);
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  atomic_store(&push->started, 1);
  push->result = gst_harness_push(push->harness, frame);
  atomic_store(&push->done, 1);
  return NULL;
}

/* Exercise reset ordering without FLUSH_START waking the push first. */
static gpointer flush_encoder(gpointer data) {
  FlushRequest *flush = data;
  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(flush->harness->element);
  GstVideoEncoderClass *klass = GST_VIDEO_ENCODER_GET_CLASS(encoder);
  atomic_store(&flush->started, 1);
  GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
  flush->result = klass->flush(encoder);
  GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);
  atomic_store(&flush->done, 1);
  return NULL;
}

static gpointer send_flush_events(gpointer data) {
  FlushRequest *flush = data;
  atomic_store(&flush->started, 1);
  flush->result =
      gst_harness_push_event(flush->harness, gst_event_new_flush_start()) &&
      gst_harness_push_event(flush->harness, gst_event_new_flush_stop(TRUE));
  atomic_store(&flush->done, 1);
  return NULL;
}

static gpointer set_bitrate_at_bps_pause(gpointer data) {
  PausedPropertySet *set = data;
  if (!wait_for_uint(mpp_mock_enc_bps_target_paused, 1)) {
    atomic_store(&set->failed, 1);
    mpp_mock_enc_resume_bps_target();
    return NULL;
  }

  g_object_set(set->element, "bitrate", set->bitrate, NULL);
  mpp_mock_enc_resume_bps_target();
  return NULL;
}

static gpointer hammer_bitrate_until_set_cfg_pause(gpointer data) {
  PropertyHammer *hammer = data;

  for (guint i = 0; i < 4096; i++) {
    guint bitrate = 800000 + (i % 128) * 16000;
    guint observed = 0;
    g_object_set(hammer->element, "bitrate", bitrate, NULL);
    g_object_get(hammer->element, "bitrate", &observed, NULL);
    if (observed != bitrate) {
      atomic_store(&hammer->failed, 1);
      break;
    }
    if (!(i % 64))
      g_thread_yield();
  }

  if (!wait_for_uint(mpp_mock_enc_set_cfg_paused, 1)) {
    atomic_store(&hammer->failed, 1);
    mpp_mock_enc_resume_set_cfg();
    return NULL;
  }

  g_object_set(hammer->element, "bitrate", hammer->final_bitrate, NULL);
  mpp_mock_enc_resume_set_cfg();
  return NULL;
}

static void push_runtime_property_frame(GstHarness *h, guint index) {
  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = index * (GST_SECOND / 30);
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  fail_unless_equals_int(gst_harness_push(h, frame), GST_FLOW_OK);
}

#define RESOLUTION_CAPTURE_CAPACITY 8
typedef struct {
  guint width;
  guint height;
} ResolutionCaps;
static atomic_uint resolution_output_count;
static ResolutionCaps resolution_output_caps[RESOLUTION_CAPTURE_CAPACITY];

static unsigned read_resolution_output_count(void) {
  return atomic_load(&resolution_output_count);
}

static GstFlowReturn capture_resolution_output(GstPad *pad, GstObject *parent,
                                               GstBuffer *buffer) {
  (void)parent;
  unsigned index = atomic_load(&resolution_output_count);
  fail_unless(index < G_N_ELEMENTS(resolution_output_caps));

  GstCaps *caps = gst_pad_get_current_caps(pad);
  fail_unless(caps != NULL, "output %u arrived without negotiated caps", index);
  const GstStructure *structure = gst_caps_get_structure(caps, 0);
  gint width = 0;
  gint height = 0;
  fail_unless(gst_structure_get_int(structure, "width", &width));
  fail_unless(gst_structure_get_int(structure, "height", &height));
  resolution_output_caps[index].width = (guint)width;
  resolution_output_caps[index].height = (guint)height;
  gst_caps_unref(caps);

  atomic_store(&resolution_output_count, index + 1);
  gst_buffer_unref(buffer);
  return GST_FLOW_OK;
}

static gboolean recorded_bitrate(guint bitrate) {
  unsigned count = mpp_mock_enc_cfg_record_count();
  for (unsigned i = 0; i < count; i++)
    if (mpp_mock_enc_cfg_record_s32(i, "rc:bps_target") == (int)bitrate)
      return TRUE;
  return FALSE;
}

static void assert_coherent_bitrate_records(unsigned first) {
  unsigned count = mpp_mock_enc_cfg_record_count();
  fail_unless(count > first, "no encoder config was recorded");
  fail_unless_equals_int(mpp_mock_enc_cfg_record_dropped(), 0);

  for (unsigned i = first; i < count; i++) {
    int target = mpp_mock_enc_cfg_record_s32(i, "rc:bps_target");
    int minimum = mpp_mock_enc_cfg_record_s32(i, "rc:bps_min");
    int maximum = mpp_mock_enc_cfg_record_s32(i, "rc:bps_max");
    fail_unless(target != INT32_MIN && minimum != INT32_MIN &&
                    maximum != INT32_MIN,
                "config %u omitted a bitrate field", i);
    fail_unless_equals_int(minimum, (int)((gint64)target * 15 / 16));
    fail_unless_equals_int(maximum, (int)((gint64)target * 17 / 16));
  }
}

static unsigned read_reset_output_count(void) {
  return atomic_load(&reset_output_count);
}

static GstFlowReturn capture_reset_output(GstPad *pad, GstObject *parent,
                                          GstBuffer *buffer) {
  (void)pad;
  (void)parent;
  unsigned index = atomic_load(&reset_output_count);
  guint8 id = 0;
  fail_unless(index < G_N_ELEMENTS(reset_output_ids));
  fail_unless_equals_int(gst_buffer_extract(buffer, 0, &id, 1), 1);
  reset_output_ids[index] = id;
  reset_output_pts[index] = GST_BUFFER_PTS(buffer);
  atomic_store(&reset_output_count, index + 1);
  gst_buffer_unref(buffer);
  if (atomic_exchange(&fail_first_reset_output, 0))
    return GST_FLOW_ERROR;
  return GST_FLOW_OK;
}

static void push_reset_frame(GstHarness *h, guint pts_index) {
  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = pts_index * (GST_SECOND / 30);
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  fail_unless_equals_int(gst_harness_push(h, frame), GST_FLOW_OK);
}

/*
 * Everything below is sampled where the encoder actually delivers -- inside the
 * peer chain function, and from the QoS message GstVideoEncoder posts while it
 * drops a frame. Reading element state after the fact would let a mutant that
 * merely reorders the delivery path keep passing.
 */
#define OUTPUT_CAPTURE_CAPACITY 8
typedef struct {
  gsize size;
  GstClockTime pts;
  gboolean delta_unit;
  guint8 payload;
} CapturedOutput;
static atomic_uint output_capture_count;
static CapturedOutput output_capture[OUTPUT_CAPTURE_CAPACITY];

static unsigned read_output_capture_count(void) {
  return atomic_load(&output_capture_count);
}

static GstFlowReturn capture_output_buffer(GstPad *pad, GstObject *parent,
                                           GstBuffer *buffer) {
  (void)pad;
  (void)parent;
  unsigned index = atomic_load(&output_capture_count);
  fail_unless(index < G_N_ELEMENTS(output_capture));
  CapturedOutput *out = &output_capture[index];
  out->size = gst_buffer_get_size(buffer);
  out->pts = GST_BUFFER_PTS(buffer);
  out->delta_unit = GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
  out->payload = 0;
  if (out->size)
    gst_buffer_extract(buffer, 0, &out->payload, 1);
  atomic_store(&output_capture_count, index + 1);
  gst_buffer_unref(buffer);
  return GST_FLOW_OK;
}

static void reset_output_capture(void) {
  atomic_store(&output_capture_count, 0);
  memset(output_capture, 0, sizeof(output_capture));
}

static void read_qos_frame_counts(GstBus *bus, guint64 *processed,
                                  guint64 *dropped) {
  GstMessage *message;
  *processed = 0;
  *dropped = 0;
  while ((message = gst_bus_pop_filtered(bus, GST_MESSAGE_QOS))) {
    GstFormat format = GST_FORMAT_UNDEFINED;
    guint64 seen_processed = 0;
    guint64 seen_dropped = 0;
    gst_message_parse_qos_stats(message, &format, &seen_processed,
                                &seen_dropped);
    if (format == GST_FORMAT_BUFFERS) {
      *processed = MAX(*processed, seen_processed);
      *dropped = MAX(*dropped, seen_dropped);
    }
    gst_message_unref(message);
  }
}

static void assert_no_frames_left_pending(GstElement *element) {
  GList *frames = gst_video_encoder_get_frames(GST_VIDEO_ENCODER(element));
  guint pending = g_list_length(frames);
  g_list_free_full(frames, (GDestroyNotify)gst_video_codec_frame_unref);
  fail_unless_equals_int(pending, 0);
}

/*
 * MPP signals a rate-controller drop with a packet that still carries its
 * MppBuffer but reports zero length. The frame produced no access unit, so
 * nothing may reach the muxer and the encoder must account it as dropped.
 *
 * Both packet-delivery modes are exercised because they fail differently: the
 * zero-copy branch (the property default) wraps the drop as a genuine zero-byte
 * GstBuffer, while the copy branch asks for a zero-sized output buffer, which
 * is a GLib precondition violation.
 */
static void check_rc_drop_is_not_pushed(gboolean zero_copy_pkt) {
  const GstClockTime frame_duration = GST_SECOND / 30;
  mpp_mock_reset();
  reset_output_capture();
  mpp_mock_enc_set_packet_length(1, 0);

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "drop-mode", 1, "zero-copy-pkt",
               zero_copy_pkt, NULL);
  GstBus *bus = gst_bus_new();
  gst_element_set_bus(h->element, bus);
  gst_pad_set_chain_function(h->sinkpad,
                             GST_DEBUG_FUNCPTR(capture_output_buffer));
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_play(h);

  for (guint i = 0; i < 3; i++)
    push_reset_frame(h, i);

  /* Deinit happens after finish_frame, so three deinits means all three
   * packets are fully processed and no further output can appear. */
  fail_unless(wait_for_uint(mpp_mock_enc_packet_deinits, 3),
              "encoder did not finish processing every packet");

  for (unsigned i = 0; i < read_output_capture_count(); i++)
    fail_unless(output_capture[i].size > 0,
                "output %u reached the peer as a %" G_GSIZE_FORMAT
                "-byte buffer",
                i, output_capture[i].size);
  fail_unless_equals_int(read_output_capture_count(), 2);
  fail_unless_equals_uint64(output_capture[0].pts, 0);
  fail_unless_equals_uint64(output_capture[1].pts, 2 * frame_duration);
  fail_unless_equals_int(output_capture[0].payload, 1);
  fail_unless_equals_int(output_capture[1].payload, 3);

  guint64 processed = 0;
  guint64 dropped = 0;
  read_qos_frame_counts(bus, &processed, &dropped);
  /* The QoS message carries the encoder's totals as of the drop itself, so
   * exactly one frame had been processed when the second one was dropped. */
  fail_unless_equals_uint64(dropped, 1);
  fail_unless_equals_uint64(processed, 1);
  assert_no_frames_left_pending(h->element);
  g_print("rc drop (zero-copy-pkt=%s): outputs=%u payloads=%u,%u "
          "processed=%" G_GUINT64_FORMAT " dropped=%" G_GUINT64_FORMAT
          " deinits=%u live-packets=%u\n",
          zero_copy_pkt ? "true" : "false", read_output_capture_count(),
          output_capture[0].payload, output_capture[1].payload, processed,
          dropped, mpp_mock_enc_packet_deinits(),
          mpp_mock_enc_live_packets());

  gst_element_set_bus(h->element, NULL);
  gst_harness_teardown(h);
  gst_object_unref(bus);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}

GST_START_TEST(test_zero_length_rc_drop_is_not_pushed_downstream) {
  check_rc_drop_is_not_pushed(TRUE);
}
GST_END_TEST

static GstFlowReturn finish_encoder(GstHarness *h) {
  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  GstVideoEncoderClass *klass = GST_VIDEO_ENCODER_GET_CLASS(encoder);
  GstFlowReturn result;
  GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
  result = klass->finish(encoder);
  GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);
  return result;
}

static GstHarness *start_backpressured_encoder(void) {
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt",
               FALSE, "max-pending", 4, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  return h;
}

GST_START_TEST(test_eos_drain_waits_through_temporary_packet_gaps) {
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();
  mpp_mock_enc_set_empty_polls_between_packets(3);
  GstHarness *h = start_backpressured_encoder();

  for (guint i = 0; i < 4; i++)
    push_reset_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_queued_packets, 4),
              "encoder did not queue the EOS backlog");

  GstFlowReturn result = finish_encoder(h);
  fail_unless_equals_int(result, GST_FLOW_OK);
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 4);
  fail_unless(mpp_mock_enc_gap_empty_polls() >= 9,
              "EOS drain stopped at the first temporary empty poll");
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 4);
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  gst_harness_teardown(h);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

GST_START_TEST(test_eos_backpressure_is_bounded_and_not_reported_as_success) {
  mpp_mock_reset();
  mpp_mock_enc_reject_input();
  GstHarness *h = start_backpressured_encoder();

  for (guint i = 0; i < 4; i++)
    push_reset_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_put_rejections, 1),
              "mock MPP did not reject the queued input");
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), 0);

  gint64 started = g_get_monotonic_time();
  GstFlowReturn result = finish_encoder(h);
  gint64 elapsed = g_get_monotonic_time() - started;
  fail_unless(result != GST_FLOW_OK,
              "incomplete EOS drain was silently reported as GST_FLOW_OK");
  fail_unless(elapsed < 2 * G_USEC_PER_SEC,
              "incomplete EOS drain exceeded its bounded deadline");
  fail_unless_equals_int(encoder_frame_count(h->element), 4);
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 0);
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  gst_harness_teardown(h);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

static void check_missing_oldest_frame_is_safe(gboolean rc_drop) {
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();
  if (rc_drop)
    mpp_mock_enc_set_packet_length(0, 0);

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt",
               FALSE, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  push_reset_frame(h, 0);
  fail_unless(wait_for_uint(mpp_mock_enc_queued_packets, 1),
              "mock MPP did not accept the frame");

  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
  GstVideoCodecFrame *frame = gst_video_encoder_get_oldest_frame(encoder);
  fail_unless(frame != NULL);
  gst_buffer_replace(&frame->output_buffer, NULL);
  gst_video_encoder_finish_frame(encoder, frame);
  GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);

  mpp_mock_enc_release_packets(1);
  fail_unless(wait_for_uint(mpp_mock_enc_packet_deinits, 1),
              "orphan packet was not released");
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  gst_harness_teardown(h);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}

GST_START_TEST(test_missing_oldest_frame_drops_normal_packet_safely) {
  check_missing_oldest_frame_is_safe(FALSE);
}
GST_END_TEST

GST_START_TEST(test_missing_oldest_frame_drops_rc_packet_safely) {
  check_missing_oldest_frame_is_safe(TRUE);
}
GST_END_TEST

static void check_pending_full_flush(GThreadFunc flush_func) {
  const guint max_pending = 4;
  const gint64 wake_deadline_us = G_USEC_PER_SEC;
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt",
               FALSE, "max-pending", max_pending, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);

  for (guint i = 0; i < max_pending; i++)
    push_reset_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_queued_packets, max_pending),
              "mock MPP did not accept the full pending window");
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), max_pending);

  BlockingPush push = {.harness = h,
                       .frame_index = max_pending,
                       .result = GST_FLOW_OK};
  GThread *push_thread = g_thread_new("pending-full-push", push_blocked_frame,
                                      &push);
  fail_unless(wait_for_atomic(&push.started, G_USEC_PER_SEC),
              "extra push thread did not start");

  /* The frame is listed before handle_frame takes the encoder mutex. Once
   * converted, it releases the stream lock at the pending-full wait. */
  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  gint64 frame_deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
  gboolean converted = FALSE;
  do {
    GST_VIDEO_ENCODER_STREAM_LOCK(encoder);
    GstVideoCodecFrame *frame = gst_video_encoder_get_frame(encoder, max_pending);
    if (frame) {
      converted = frame->output_buffer != NULL;
      gst_video_codec_frame_unref(frame);
    }
    GST_VIDEO_ENCODER_STREAM_UNLOCK(encoder);
    if (!converted)
      g_usleep(1000);
  } while (!converted && g_get_monotonic_time() < frame_deadline);
  fail_unless(converted, "extra frame did not reach the pending-full wait");
  fail_unless_equals_int(encoder_frame_count(h->element), max_pending + 1);
  fail_unless(!atomic_load(&push.done),
              "extra frame did not block at the pending-full wait");
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), max_pending);

  alarm(10);
  FlushRequest flush = {.harness = h, .result = FALSE};
  GThread *flush_thread = g_thread_new("pending-full-flush", flush_func, &flush);
  gboolean flush_started = wait_for_atomic(&flush.started, G_USEC_PER_SEC);
  gint64 wake_started = g_get_monotonic_time();
  gboolean push_woke =
      flush_started && wait_for_atomic(&push.done, wake_deadline_us);
  gint64 wake_elapsed = g_get_monotonic_time() - wake_started;

  if (!push_woke)
    mpp_mock_enc_release_packets(max_pending);
  gboolean push_finished = wait_for_atomic(&push.done, 2 * G_USEC_PER_SEC);

  gboolean flush_finished = wait_for_atomic(&flush.done, 5 * G_USEC_PER_SEC);
  if (!flush_finished) {
    mpp_mock_enc_release_packets(max_pending);
    flush_finished = wait_for_atomic(&flush.done, 2 * G_USEC_PER_SEC);
  }
  if (!push_finished || !flush_finished) {
    alarm(1);
    while (TRUE)
      g_usleep(G_USEC_PER_SEC);
  }

  g_thread_join(push_thread);
  g_thread_join(flush_thread);
  alarm(0);
  fail_unless(flush_started, "flush thread did not start");
  fail_unless(push_woke,
              "pending-full frame missed the flush wake deadline");
  fail_unless(flush_finished,
              "flush did not complete before the outer deadline");
  fail_unless_equals_int(push.result, GST_FLOW_FLUSHING);
  fail_unless(flush.result);
  g_print("pending-full flush wake: latency=%" G_GINT64_FORMAT
          "us queued=%u\n",
          wake_elapsed, mpp_mock_enc_queued_packets());

  gst_harness_teardown(h);
}

GST_START_TEST(test_flush_wakes_pending_full_frame) {
  check_pending_full_flush(flush_encoder);
}
GST_END_TEST

GST_START_TEST(test_flush_events_wake_pending_full_frame) {
  check_pending_full_flush(send_flush_events);
}
GST_END_TEST

GST_START_TEST(test_zero_length_rc_drop_is_not_pushed_when_copying) {
  check_rc_drop_is_not_pushed(FALSE);
}
GST_END_TEST

/*
 * pre_push() runs inside gst_video_encoder_finish_frame(), holding the very
 * frame that is about to be pushed, so the sync-point flag is read where the
 * encoder actually delivers rather than from element state afterwards.
 */
#define SYNC_CAPTURE_CAPACITY 8
static atomic_uint sync_capture_count;
static gboolean sync_capture_flag[SYNC_CAPTURE_CAPACITY];
static guint32 sync_capture_frame[SYNC_CAPTURE_CAPACITY];

static GstFlowReturn capture_sync_point(GstVideoEncoder *encoder,
                                        GstVideoCodecFrame *frame) {
  (void)encoder;
  unsigned index = atomic_load(&sync_capture_count);
  fail_unless(index < G_N_ELEMENTS(sync_capture_flag));
  sync_capture_flag[index] = GST_VIDEO_CODEC_FRAME_IS_SYNC_POINT(frame);
  sync_capture_frame[index] = frame->system_frame_number;
  atomic_store(&sync_capture_count, index + 1);
  return GST_FLOW_OK;
}

/*
 * MPP flags an intra/IDR output with KEY_OUTPUT_INTRA. A sync point must reach
 * the peer without DELTA_UNIT, and a predicted frame must carry it.
 *
 * The pinned MPP writes the key on every output packet, IDR or not
 * (mpp/codec/mpp_enc_impl.cpp:2481), so ordinals 0 and 2 -- present-and-set and
 * present-and-zero -- are the two real shapes. Ordinal 1 omits the key entirely,
 * which MPP does not currently do; it is defensive coverage proving an absent
 * key cannot read as a set one.
 */
GST_START_TEST(test_intra_output_is_marked_as_a_sync_point) {
  mpp_mock_reset();
  reset_output_capture();
  atomic_store(&sync_capture_count, 0);
  memset(sync_capture_flag, 0, sizeof(sync_capture_flag));
  memset(sync_capture_frame, 0, sizeof(sync_capture_frame));
  mpp_mock_enc_set_packet_intra(0, 1);
  mpp_mock_enc_set_packet_intra(2, 0);

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, NULL);
  GstVideoEncoderClass *klass = GST_VIDEO_ENCODER_GET_CLASS(h->element);
  GstFlowReturn (*saved_pre_push)(GstVideoEncoder *, GstVideoCodecFrame *) =
      klass->pre_push;
  klass->pre_push = capture_sync_point;
  gst_pad_set_chain_function(h->sinkpad,
                             GST_DEBUG_FUNCPTR(capture_output_buffer));
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_play(h);

  for (guint i = 0; i < 3; i++)
    push_reset_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_packet_deinits, 3),
              "encoder did not finish processing every packet");

  fail_unless_equals_int(read_output_capture_count(), 3);
  fail_unless_equals_int(atomic_load(&sync_capture_count), 3);
  for (unsigned i = 0; i < 3; i++) {
    gboolean want_sync = (i == 0);
    fail_unless_equals_int(sync_capture_frame[i], i);
    fail_unless(sync_capture_flag[i] == want_sync,
                "frame %u reached the push path with sync-point=%d, expected %d",
                i, sync_capture_flag[i], want_sync);
    fail_unless(output_capture[i].delta_unit == !want_sync,
                "output %u carried DELTA_UNIT=%d, expected %d", i,
                output_capture[i].delta_unit, !want_sync);
  }
  g_print("intra sync points: sync=%d,%d,%d delta-unit=%d,%d,%d\n",
          sync_capture_flag[0], sync_capture_flag[1], sync_capture_flag[2],
          output_capture[0].delta_unit, output_capture[1].delta_unit,
          output_capture[2].delta_unit);

  klass->pre_push = saved_pre_push;
  gst_harness_teardown(h);
}
GST_END_TEST

/*
 * A source memory the CPU cannot read at all, standing in for input the
 * software-conversion fallback cannot touch (a protected or already
 * exclusively-held buffer). It is not a dmabuf, so the encoder's zero-copy
 * import declines it and the frame reaches the conversion path, where
 * gst_video_frame_map(GST_MAP_READ) is the first thing that can fail.
 */
#define TEST_TYPE_UNMAPPABLE_ALLOCATOR (test_unmappable_allocator_get_type())
G_DECLARE_FINAL_TYPE(TestUnmappableAllocator, test_unmappable_allocator, TEST,
                     UNMAPPABLE_ALLOCATOR, GstAllocator)
struct _TestUnmappableAllocator {
  GstAllocator parent;
};
G_DEFINE_TYPE(TestUnmappableAllocator, test_unmappable_allocator,
              GST_TYPE_ALLOCATOR)

static gpointer test_unmappable_map(GstMemory *mem, gsize maxsize,
                                    GstMapFlags flags) {
  (void)mem;
  (void)maxsize;
  (void)flags;
  return NULL;
}

static void test_unmappable_unmap(GstMemory *mem) { (void)mem; }

static GstMemory *test_unmappable_alloc(GstAllocator *allocator, gsize size,
                                        GstAllocationParams *params) {
  (void)params;
  GstMemory *mem = g_new0(GstMemory, 1);
  gst_memory_init(mem, GST_MEMORY_FLAG_NO_SHARE, allocator, NULL, size, 0, 0,
                  size);
  return mem;
}

static void test_unmappable_free(GstAllocator *allocator, GstMemory *mem) {
  (void)allocator;
  g_free(mem);
}

static void
test_unmappable_allocator_class_init(TestUnmappableAllocatorClass *klass) {
  GstAllocatorClass *allocator_class = GST_ALLOCATOR_CLASS(klass);
  allocator_class->alloc = test_unmappable_alloc;
  allocator_class->free = test_unmappable_free;
}

static void test_unmappable_allocator_init(TestUnmappableAllocator *self) {
  GstAllocator *allocator = GST_ALLOCATOR_CAST(self);
  allocator->mem_type = "test-unmappable";
  allocator->mem_map = test_unmappable_map;
  allocator->mem_unmap = test_unmappable_unmap;
  GST_OBJECT_FLAG_SET(self, GST_ALLOCATOR_FLAG_CUSTOM_ALLOC);
}

#define CONVERT_FRAME_WIDTH 320
#define CONVERT_FRAME_HEIGHT 240
#define CONVERT_FRAME_SIZE (CONVERT_FRAME_WIDTH * CONVERT_FRAME_HEIGHT * 3 / 2)

static GstHarness *start_conversion_harness(gint rotation) {
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt", FALSE,
               NULL);
  if (rotation)
    g_object_set(h->element, "rotation", rotation, NULL);
  gst_harness_set_src_caps_str(h, "video/x-raw,format=NV12,width=320,"
                                  "height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  return h;
}

static GstFlowReturn push_conversion_frame(GstHarness *h, GstBuffer *frame) {
  GST_BUFFER_PTS(frame) = 0;
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  return gst_harness_push(h, frame);
}

/*
 * A GstVideoFrame map that is never released leaves the memory locked, and a
 * locked memory refuses a write map. Nothing else in the suite notices a
 * leaked map, so the conversion paths check it here on the input memory they
 * were handed.
 */
static void assert_memory_is_unmapped(GstMemory *mem) {
  GstMapInfo info;
  fail_unless(gst_memory_map(mem, &info, GST_MAP_WRITE),
              "the conversion left a map on the input memory");
  gst_memory_unmap(mem, &info);
}

/*
 * gst_mpp_enc_convert() appends the freshly allocated MPP memory to the output
 * buffer before it knows the conversion will work, so the buffer owns that
 * memory from then on. A rotation the RGA blit cannot service -- RGA is
 * compiled in, so set_format accepts the property, but no RGA hardware exists
 * here so the blit fails -- lands on the error path with the append already
 * done. Releasing the local reference there is a second release of memory the
 * buffer is about to release itself.
 *
 * The flow return is an error either way, so what marks the defect is not an
 * assertion here but GStreamer's own parent tracking: gst_buffer_append_memory()
 * registers the buffer as a parent of the memory, and finalising the memory
 * while that registration stands raises "object finalizing but still has 1
 * parents", which gst_check turns into a failure.
 */
GST_START_TEST(test_failed_rotation_leaves_appended_memory_singly_owned) {
  mpp_mock_reset();
  g_unsetenv("GST_MPP_ALLOW_CPU_COPY");
  GstHarness *h = start_conversion_harness(90);

  GstFlowReturn ret = push_conversion_frame(
      h, gst_buffer_new_allocate(NULL, CONVERT_FRAME_SIZE, NULL));

  fail_unless_equals_int(ret, GST_FLOW_NOT_NEGOTIATED);
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = 0;
  g_object_get(h->element, "conversion-fallback-frames", &fallback,
               "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64(fallback, 0);
  fail_unless_equals_uint64(dropped, 1);
  assert_no_frames_left_pending(h->element);
  g_print("failed rotation: flow=%s\n", gst_flow_get_name(ret));

  gst_harness_teardown(h);
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

/*
 * When the source frame cannot be mapped there is nothing to copy from, so the
 * MPP buffer still holds whatever the allocator last left in it. Falling
 * through as "software converted" hands that uninitialised memory to the
 * encoder, which is why the submission count is read after teardown: by then
 * the encoder task has drained, so a submitted frame cannot hide behind the
 * race between the pushing thread and the task that consumes the queue.
 */
GST_START_TEST(test_unreadable_source_frame_fails_the_conversion) {
  mpp_mock_reset();
  g_setenv("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  GstHarness *h = start_conversion_harness(0);

  GstAllocator *unmappable = g_object_new(TEST_TYPE_UNMAPPABLE_ALLOCATOR, NULL);
  GstBuffer *frame = gst_buffer_new();
  gst_buffer_append_memory(
      frame, gst_allocator_alloc(unmappable, CONVERT_FRAME_SIZE, NULL));

  GstFlowReturn ret = push_conversion_frame(h, frame);

  fail_unless_equals_int(ret, GST_FLOW_NOT_NEGOTIATED);
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = 0;
  g_object_get(h->element, "conversion-fallback-frames", &fallback,
               "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64(fallback, 0);
  fail_unless_equals_uint64(dropped, 1);
  assert_no_frames_left_pending(h->element);

  gst_harness_teardown(h);
  gst_object_unref(unmappable);
  g_print("unreadable source: flow=%s mpp-frames=%u\n", gst_flow_get_name(ret),
          mpp_mock_enc_queued_packets());
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

/*
 * The mirror case: the source maps but the destination MPP buffer cannot be
 * mapped by the CPU, so gst_video_frame_copy() never runs. The failure is one
 * level deeper than the source case -- the outer map succeeded -- and the
 * fall-through is just as silent.
 *
 * The buffer must be unmappable rather than merely read-only: gst_buffer_map()
 * goes through gst_memory_make_mapped(), which falls back to copying the
 * memory when the direct map fails, and that copy only needs a READ map. A
 * read-only destination therefore write-maps successfully and proves nothing.
 */
GST_START_TEST(test_unwritable_destination_frame_fails_the_conversion) {
  mpp_mock_reset();
  g_setenv("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  GstHarness *h = start_conversion_harness(0);

  /* Armed here so the buffer gst_mpp_enc_convert() allocates for this frame is
   * the unmappable one; handle_frame() converts on the pushing thread, so no
   * other allocation can slip in between. */
  mpp_mock_arm_unmappable_buffer();
  GstBuffer *frame = gst_buffer_new_allocate(NULL, CONVERT_FRAME_SIZE, NULL);
  GstMemory *input = gst_memory_ref(gst_buffer_peek_memory(frame, 0));
  GstFlowReturn ret = push_conversion_frame(h, frame);

  fail_unless_equals_int(mpp_mock_unmappable_buffers(), 1);
  fail_unless_equals_int(ret, GST_FLOW_NOT_NEGOTIATED);
  assert_memory_is_unmapped(input);
  gst_memory_unref(input);
  assert_no_frames_left_pending(h->element);

  gst_harness_teardown(h);
  g_print("unwritable destination: flow=%s mpp-frames=%u\n",
          gst_flow_get_name(ret), mpp_mock_enc_queued_packets());
  fail_unless_equals_int(mpp_mock_enc_queued_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

/*
 * The control for the two failure cases: a conversion that actually runs must
 * still leave both frames unmapped. Only this path reaches the unmap after the
 * copy, so without it a leaked map there would go unnoticed by the whole suite.
 */
GST_START_TEST(test_completed_software_conversion_releases_its_frame_maps) {
  mpp_mock_reset();
  g_setenv("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  GstHarness *h = start_conversion_harness(0);

  GstBuffer *frame = gst_buffer_new_allocate(NULL, CONVERT_FRAME_SIZE, NULL);
  GstMemory *input = gst_memory_ref(gst_buffer_peek_memory(frame, 0));
  GstFlowReturn ret = push_conversion_frame(h, frame);

  fail_unless_equals_int(ret, GST_FLOW_OK);
  guint64 fallback = 0;
  guint64 dropped = G_MAXUINT64;
  g_object_get(h->element, "conversion-fallback-frames", &fallback,
               "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64(fallback, 1);
  fail_unless_equals_uint64(dropped, 0);
  assert_memory_is_unmapped(input);
  gst_memory_unref(input);
  g_print("completed conversion: flow=%s input memory remappable\n",
          gst_flow_get_name(ret));

  gst_harness_teardown(h);
  fail_unless_equals_int(mpp_mock_enc_live_buffers(), 0);
}
GST_END_TEST

static void check_factory(const char *name, const char *property) {
  GstElementFactory *f = gst_element_factory_find(name);
  fail_unless(f != NULL, "missing %s", name);
  GstElement *e = gst_element_factory_create(f, NULL);
  fail_unless(e != NULL);
  guint n = 0;
  GParamSpec **ps = g_object_class_list_properties(G_OBJECT_GET_CLASS(e), &n);
  fail_unless(n > 0);
  fail_unless(g_object_class_find_property(G_OBJECT_GET_CLASS(e), property) !=
              NULL);
  const char *counter_names[] = {"conversion-fallback-frames",
                                 "conversion-dropped-frames",
                                 "layout-rejections"};
  for (guint i = 0; i < G_N_ELEMENTS(counter_names); i++) {
    GParamSpec *counter = g_object_class_find_property(G_OBJECT_GET_CLASS(e),
                                                       counter_names[i]);
    fail_unless(counter != NULL);
    fail_unless((counter->flags & G_PARAM_READABLE) != 0);
    fail_unless((counter->flags & G_PARAM_WRITABLE) == 0);
  }
  g_free(ps);
  gst_object_unref(e);
  gst_object_unref(f);
}

GST_START_TEST(test_factories_properties) {
  check_factory("mpph264enc", "bitrate");
  check_factory("mpph265enc", "bitrate");
  check_factory("mppvideodec", "fbc");
  check_factory("mppjpegdec", "format");
}
GST_END_TEST
GST_START_TEST(test_runtime_property_snapshot_is_coherent_and_eventually_applied) {
  const guint before_pause_bitrate = 1600000;
  const guint during_pause_bitrate = 3200000;
  const guint final_bitrate = 6400000;
  mpp_mock_reset();

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 1000000, "rc-mode", 1,
               "zero-copy-pkt", FALSE, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);

  unsigned first_record = mpp_mock_enc_cfg_record_count();
  g_object_set(h->element, "bitrate", before_pause_bitrate, NULL);
  mpp_mock_enc_pause_next_bps_target();
  PausedPropertySet paused_set = {
      .element = h->element,
      .bitrate = during_pause_bitrate,
  };
  atomic_init(&paused_set.failed, 0);
  GThread *setter =
      g_thread_new("mpp-bitrate-setter", set_bitrate_at_bps_pause, &paused_set);
  push_runtime_property_frame(h, 0);
  g_thread_join(setter);
  fail_unless_equals_int(atomic_load(&paused_set.failed), 0);
  assert_coherent_bitrate_records(first_record);

  g_object_set(h->element, "bitrate", 960000, NULL);
  mpp_mock_enc_pause_next_set_cfg();
  PropertyHammer hammer = {
      .element = h->element,
      .final_bitrate = final_bitrate,
  };
  atomic_init(&hammer.failed, 0);
  setter = g_thread_new("mpp-bitrate-hammer",
                        hammer_bitrate_until_set_cfg_pause, &hammer);
  push_runtime_property_frame(h, 1);
  g_thread_join(setter);
  fail_unless_equals_int(atomic_load(&hammer.failed), 0);

  for (guint i = 2; i < 128 && !recorded_bitrate(final_bitrate); i++)
    push_runtime_property_frame(h, i);
  fail_unless(recorded_bitrate(final_bitrate),
              "the final quiescent bitrate was never applied");
  assert_coherent_bitrate_records(first_record);

  gst_harness_teardown(h);
}
GST_END_TEST
GST_START_TEST(test_encoder_reset_drains_old_packets_before_new_session) {
  mpp_mock_reset();
  mpp_mock_enc_arm_reset_drain();
  atomic_store(&reset_output_count, 0);
  atomic_store(&fail_first_reset_output, 1);
  memset(reset_output_ids, 0, sizeof(reset_output_ids));
  memset(reset_output_pts, 0, sizeof(reset_output_pts));

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt", FALSE,
               "max-pending", 16, NULL);
  gst_pad_set_chain_function(h->sinkpad,
                             GST_DEBUG_FUNCPTR(capture_reset_output));
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_play(h);

  for (guint i = 0; i < 16; i++)
    push_reset_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_queued_packets, 16),
              "encoder did not queue the maximum old-session backlog");

  mpp_mock_enc_release_packets(1);
  fail_unless(wait_for_uint(read_reset_output_count, 1),
              "first packet did not pause the encoder task");
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 1);
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), 15);

  unsigned reset_generation = mpp_mock_enc_reset_generation() + 1;
  fail_unless(gst_element_set_state(h->element, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(mpp_mock_enc_reset_generation() >= reset_generation);
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 16);
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), 0);
  fail_unless(mpp_mock_enc_empty_polls_for_generation(reset_generation) > 1,
              "reset drain did not wait through an idle interval");
  fail_unless_equals_int(mpp_mock_enc_duplicate_dequeues(), 0);
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 16);
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  g_print("reset generation %u drained old packets: dequeued=%u depth=%u "
          "empty-polls=%u deinits=%u double-deinits=%u live=%u duplicates=%u\n",
          reset_generation,
          mpp_mock_enc_dequeued_packets(), mpp_mock_enc_queue_depth(),
          mpp_mock_enc_empty_polls_for_generation(reset_generation),
          mpp_mock_enc_packet_deinits(),
          mpp_mock_enc_packet_double_deinits(), mpp_mock_enc_live_packets(),
          mpp_mock_enc_duplicate_dequeues());

  fail_unless_equals_int(reset_output_ids[0], 1);
  fail_unless_equals_uint64(reset_output_pts[0], 0);

  gst_harness_play(h);
  push_reset_frame(h, 100);
  fail_unless(wait_for_uint(read_reset_output_count, 2),
              "new-session packet was not produced");
  fail_unless_equals_int(reset_output_ids[1], 17);
  fail_unless_equals_uint64(reset_output_pts[1], 100 * (GST_SECOND / 30));
  fail_unless(wait_for_uint(mpp_mock_enc_packet_deinits, 17),
              "new-session packet was not released");
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 17);
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), 0);
  fail_unless_equals_int(mpp_mock_enc_duplicate_dequeues(), 0);
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 17);
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  g_print("new session output: packet=%u pts=%" G_GUINT64_FORMAT
          " dequeued=%u depth=%u deinits=%u live=%u\n",
          reset_output_ids[1], reset_output_pts[1],
          mpp_mock_enc_dequeued_packets(), mpp_mock_enc_queue_depth(),
          mpp_mock_enc_packet_deinits(), mpp_mock_enc_live_packets());

  mpp_mock_enc_arm_reset_drain();
  atomic_store(&fail_first_reset_output, 1);
  push_reset_frame(h, 200);
  push_reset_frame(h, 201);
  fail_unless(wait_for_uint(mpp_mock_enc_queued_packets, 19),
              "encoder did not queue the variable-backlog reset packets");

  mpp_mock_enc_release_packets(18);
  fail_unless(wait_for_uint(read_reset_output_count, 3),
              "packet 18 did not pause the encoder task");
  fail_unless_equals_int(reset_output_ids[2], 18);
  fail_unless_equals_uint64(reset_output_pts[2], 200 * (GST_SECOND / 30));
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 18);
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), 1);

  reset_generation = mpp_mock_enc_reset_generation() + 1;
  fail_unless(gst_element_set_state(h->element, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless_equals_int(mpp_mock_enc_dequeued_packets(), 19);
  fail_unless_equals_int(mpp_mock_enc_queue_depth(), 0);
  fail_unless(mpp_mock_enc_empty_polls_for_generation(reset_generation) > 1,
              "variable reset drain did not wait through an idle interval");
  fail_unless_equals_int(mpp_mock_enc_packet_deinits(), 19);
  fail_unless_equals_int(mpp_mock_enc_packet_double_deinits(), 0);
  fail_unless_equals_int(mpp_mock_enc_live_packets(), 0);
  fail_unless_equals_int(mpp_mock_enc_duplicate_dequeues(), 0);
  g_print("reset generation %u variable backlog: dequeued=%u depth=%u "
          "empty-polls=%u deinits=%u live=%u\n",
          reset_generation, mpp_mock_enc_dequeued_packets(),
          mpp_mock_enc_queue_depth(),
          mpp_mock_enc_empty_polls_for_generation(reset_generation),
          mpp_mock_enc_packet_deinits(), mpp_mock_enc_live_packets());

  gst_harness_teardown(h);
}
GST_END_TEST
static gboolean
format_is_expected (const gchar * format, const gchar * const * expected,
    gsize expected_len)
{
  for (gsize i = 0; i < expected_len; i++) {
    if (g_str_equal (format, expected[i]))
      return TRUE;
  }

  return FALSE;
}

static void
assert_src_template_formats (GstElement * element,
    const gchar * const * expected, gsize expected_len)
{
  static const gchar * const all_formats[] = {
    "NV12", "NV16", "NV12_10LE40", "NV16_10LE40", "NV21", "I420",
    "YV12", "NV61", "BGR16", "RGB16", "RGB", "BGR", "RGBA", "BGRA",
    "RGBx", "BGRx", "ABGR", "ARGB", "xBGR", "xRGB",
  };
  GstPad *src = gst_element_get_static_pad (element, "src");
  GstCaps *caps;

  fail_unless (src != NULL);
  caps = gst_pad_get_pad_template_caps (src);
  fail_unless (caps != NULL);

  for (gsize i = 0; i < G_N_ELEMENTS (all_formats); i++) {
    gchar *description = g_strdup_printf ("video/x-raw,format=%s", all_formats[i]);
    GstCaps *format_caps = gst_caps_from_string (description);
    gboolean advertised = gst_caps_can_intersect (caps, format_caps);
    gboolean wanted = format_is_expected (all_formats[i], expected, expected_len);

    fail_unless (advertised == wanted,
        "%s caps %s %s but build deliverability requires it to be %s",
        GST_OBJECT_NAME (element), all_formats[i],
        advertised ? "advertise" : "omit", wanted ? "advertised" : "omitted");
    gst_caps_unref (format_caps);
    g_free (description);
  }

  gst_caps_unref (caps);
  gst_object_unref (src);
}

GST_START_TEST(test_jpeg_caps_with_harness) {
  static const gchar * const expected_formats[] = {
    "NV12", "NV16",
#ifdef HAVE_NV12_10LE40
    "NV12_10LE40",
#endif
#ifdef HAVE_NV16_10LE40
    "NV16_10LE40",
#endif
#ifdef HAVE_RGA
    "NV21", "I420", "YV12", "NV61", "BGR16", "RGB16", "RGB", "BGR",
    "RGBA", "BGRA", "RGBx", "BGRx", "ABGR", "ARGB", "xBGR", "xRGB",
#endif
  };
  GstHarness *h = gst_harness_new_empty();
  fail_unless(h != NULL);
  GstElement *e = gst_element_factory_make("mppjpegdec", NULL);
  fail_unless(e != NULL);
  GstPad *src = gst_element_get_static_pad(e, "src");
  fail_unless(src != NULL);
  gst_harness_add_element_src_pad(h, src);
  GstCaps *caps = gst_pad_get_pad_template_caps(src);
  GstCaps *nv12 = gst_caps_from_string("video/x-raw,format=NV12");
  GstCaps *nv12_range = gst_caps_from_string(
      "video/x-raw,format=NV12,width=[1,MAX],height=[1,MAX]");
  fail_unless(gst_caps_can_intersect(caps, nv12));
  fail_unless(gst_caps_can_intersect(caps, nv12_range));
  fail_unless(gst_caps_is_fixed(caps) == FALSE);
  assert_src_template_formats(e, expected_formats,
      G_N_ELEMENTS(expected_formats));
  gst_caps_unref(nv12);
  gst_caps_unref(nv12_range);
  gst_caps_unref(caps);
  gst_object_unref(src);
  gst_harness_teardown(h);
  gst_object_unref(e);
}
GST_END_TEST
GST_START_TEST(test_video_decoder_caps_truth) {
  static const gchar * const expected_formats[] = {
    "NV12", "NV16",
#ifdef HAVE_NV12_10LE40
    "NV12_10LE40",
#endif
#ifdef HAVE_NV16_10LE40
    "NV16_10LE40",
#endif
#ifdef HAVE_RGA
    "NV21", "I420", "YV12", "NV61", "BGR16", "RGB", "BGR", "RGBA",
    "BGRA", "RGBx", "BGRx",
#endif
  };
  GstElementFactory *factory = gst_element_factory_find("mppvideodec");
  fail_unless(factory != NULL);
  GstElement *element = gst_element_factory_create(factory, NULL);
  fail_unless(element != NULL);
  const GList *templates =
      gst_element_factory_get_static_pad_templates(factory);
  GstCaps *sink_caps = NULL;
  GstCaps *src_caps = NULL;
  for (const GList *item = templates; item != NULL; item = item->next) {
    GstStaticPadTemplate *templ = item->data;
    GstCaps *caps = gst_static_caps_get(&templ->static_caps);
    if (templ->direction == GST_PAD_SINK)
      sink_caps = caps;
    else if (templ->direction == GST_PAD_SRC)
      src_caps = caps;
    else
      gst_caps_unref(caps);
  }
  fail_unless(sink_caps != NULL);
  fail_unless(src_caps != NULL);
  GstCaps *h264 = gst_caps_from_string("video/x-h264,parsed=true,alignment=au");
  GstCaps *h265 = gst_caps_from_string("video/x-h265,parsed=true,alignment=au");
  GstCaps *av1 = gst_caps_from_string("video/x-av1,parsed=true");
  GstCaps *nv12 = gst_caps_from_string("video/x-raw,format=NV12");
  fail_unless(gst_caps_can_intersect(sink_caps, h264));
  fail_unless(gst_caps_can_intersect(sink_caps, h265));
  fail_unless(gst_caps_can_intersect(sink_caps, av1));
  fail_unless(gst_caps_can_intersect(src_caps, nv12));
  assert_src_template_formats(element, expected_formats,
      G_N_ELEMENTS(expected_formats));
  gst_caps_unref(h264);
  gst_caps_unref(h265);
  gst_caps_unref(av1);
  gst_caps_unref(nv12);
  gst_caps_unref(sink_caps);
  gst_caps_unref(src_caps);
  gst_object_unref(element);
  gst_object_unref(factory);
}
GST_END_TEST
static void check_encoder_lifecycle(const char *factory) {
  GstHarness *h = gst_harness_new(factory);
  fail_unless(h != NULL, "could not create %s", factory);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt", FALSE,
               NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_play(h);
  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = 0;
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  gst_harness_set_drop_buffers(h, TRUE);
  fail_unless_equals_int(gst_harness_push(h, frame), GST_FLOW_OK);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:width"), 320);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:height"), 240);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:mode"), 1);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"), 500);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:fps_in_num"), 30);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:fps_in_denorm"), 1);
  fail_unless(mpp_mock_control_count(MPP_ENC_SET_CFG) > 0);
  fail_unless(mpp_mock_control_count(MPP_ENC_SET_SEI_CFG) > 0);
  fail_unless(mpp_mock_control_count(MPP_ENC_SET_HEADER_MODE) > 0);
  fail_unless(wait_for_encoder_frame(),
              "encoder frame must stay inside the mock MPP ABI");
  gst_harness_teardown(h);
}
static GstHarness *start_encoder_harness(const char *caps) {
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, NULL);
  gst_harness_set_src_caps_str(h, caps);
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  return h;
}

GST_START_TEST(test_drop_threshold_uses_the_key_mpp_actually_registers) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  g_object_set(h->element, "bitrate", 500, "drop-mode", 1, "drop-threshold", 42,
               NULL);
  push_runtime_property_frame(h, 0);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:drop_thd"), 42);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:drop_threshold"), INT32_MIN);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_rejected_config_key_fails_the_apply) {
  mpp_mock_reset();
  mpp_mock_enc_cfg_reject_key("rc:drop_thd");

  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "bitrate", 500, "rc-mode", 1, "zero-copy-pkt", FALSE,
               NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);

  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = 0;
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  fail_unless_equals_int(gst_harness_push(h, frame), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG), 0);
  gst_harness_teardown(h);
}
GST_END_TEST

static GstFlowReturn push_encoder_frame(GstHarness *h, guint index) {
  GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = index * (GST_SECOND / 30);
  GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
  return gst_harness_push(h, frame);
}

/* A refused reference structure must fail the apply and stay outstanding. The
 * parent discarded the return and cleared the request, so MPP kept encoding
 * flat IPPP while the element reported the requested layer count -- and because
 * the setter short-circuits on an unchanged value, re-requesting the same count
 * could never revive the transition. */
GST_START_TEST(test_refused_temporal_ref_cfg_fails_the_apply_and_retries) {
  mpp_mock_reset();
  mpp_mock_enc_reject_ref_cfg(TRUE);

  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  g_object_set(h->element, "bitrate", 500, NULL);
  fail_unless_equals_int(push_encoder_frame(h, 0), GST_FLOW_OK);

  unsigned set_cfg_before = mpp_mock_control_count(MPP_ENC_SET_CFG);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_calls(), 0);

  g_object_set(h->element, "num-temporal-layers", 2, NULL);
  fail_unless_equals_int(push_encoder_frame(h, 1), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_calls(), 1);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG),
                         set_cfg_before);

  guint layers = 0;
  g_object_get(h->element, "num-temporal-layers", &layers, NULL);
  fail_unless_equals_int(layers, 2);

  /* The request survived the failure: the next pass retries it without the
   * property being written again, which the parent's cleared flag could not. */
  fail_unless_equals_int(push_encoder_frame(h, 2), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_calls(), 2);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG),
                         set_cfg_before);

  mpp_mock_enc_reject_ref_cfg(FALSE);
  fail_unless_equals_int(push_encoder_frame(h, 3), GST_FLOW_OK);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_calls(), 3);
  fail_unless(mpp_mock_control_count(MPP_ENC_SET_CFG) > set_cfg_before);

  /* Returning to flat IPPP is the same contract on the NULL-cfg branch. */
  mpp_mock_enc_reject_ref_cfg(TRUE);
  g_object_set(h->element, "num-temporal-layers", 0, NULL);
  fail_unless_equals_int(push_encoder_frame(h, 4), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_resets(), 1);

  mpp_mock_enc_reject_ref_cfg(FALSE);
  fail_unless_equals_int(push_encoder_frame(h, 5), GST_FLOW_OK);
  fail_unless_equals_int(mpp_mock_enc_ref_cfg_resets(), 2);

  gst_harness_teardown(h);
}
GST_END_TEST

static void assert_src_caps_string(GstHarness *h, const char *field,
                                   const char *want) {
  GstCaps *caps = gst_pad_get_current_caps(h->sinkpad);
  fail_unless(caps != NULL, "the encoder never negotiated src caps");
  const GstStructure *s = gst_caps_get_structure(caps, 0);
  const char *got = gst_structure_get_string(s, field);
  /* GST_PTR_FORMAT is a GLib printf extension and Check formats through plain
   * vsnprintf, so the caps have to be serialised before they are reported. */
  gchar *described = gst_caps_to_string(caps);
  if (!got)
    fail("src caps carry no '%s' field: %s", field, described);
  if (!g_str_equal(got, want))
    fail("src caps %s is '%s', expected '%s' (%s)", field, got, want,
         described);
  g_free(described);
  gst_caps_unref(caps);
}

static GstHarness *start_level_harness(const char *factory, const char *caps,
                                       guint bitrate) {
  GstHarness *h = gst_harness_new(factory);
  fail_unless(h != NULL, "could not create %s", factory);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "bitrate",
               bitrate, NULL);
  gst_harness_set_src_caps_str(h, caps);
  return h;
}

static void check_h264_peer(const char *profile, const char *expected) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  gst_util_set_object_arg(G_OBJECT(h->element), "profile", profile);
  g_object_set(h->element, "zero-copy-pkt", FALSE, NULL);
  gchar *caps = g_strdup_printf("video/x-h264,profile=%s", expected);
  gst_harness_set_sink_caps_str(h, caps);
  g_free(caps);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=30/1");
  assert_src_caps_string(h, "profile", expected);
  fail_unless_equals_int(push_encoder_frame(h, 0), GST_FLOW_OK);
  GstBuffer *out = gst_harness_pull(h);
  fail_unless(out != NULL);
  gst_buffer_unref(out);
  gst_harness_teardown(h);
}

GST_START_TEST(test_h264_strict_profile_peers) {
  check_h264_peer("high", "high");
  check_h264_peer("main", "main");
}
GST_END_TEST

GST_START_TEST(test_h264_baseline_matches_constrained_peer) {
  check_h264_peer("baseline", "constrained-baseline");
}
GST_END_TEST

/* 1920x1088 is 8160 macroblocks, inside level 4's 8192 frame-size limit, so
 * MPP's own correction (h264e_sps.c tests max_MBs and nothing else) leaves the
 * level alone -- while 60fps of them is 489600 MB/s against level 4's 245760
 * ceiling. Level 4.2 is the first that admits the rate. */
GST_START_TEST(test_h264_level_is_raised_for_an_out_of_level_frame_rate) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1", 8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 42);
  assert_src_caps_string(h, "level", "4.2");

  gint declared = 0;
  g_object_get(h->element, "level", &declared, NULL);
  fail_unless_equals_int(declared, 40);

  gst_harness_teardown(h);
}
GST_END_TEST

/* Same 1080p30 frame and macroblock rate that level 4 admits, but a peak rate
 * above its 20000 x 1250 bits/s High-profile ceiling. */
GST_START_TEST(test_h264_level_is_raised_for_an_out_of_level_bitrate) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1",
      30000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 41);
  assert_src_caps_string(h, "level", "4.1");
  gst_harness_teardown(h);
}
GST_END_TEST

/* The declared level must survive a configuration it genuinely carries, or the
 * property would be advisory only -- and a level declared far above what the
 * stream needs must not be pulled down to the minimum either. This only ever
 * raises. */
GST_START_TEST(test_h264_level_is_kept_when_the_stream_conforms) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1", 8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 40);
  assert_src_caps_string(h, "level", "4");
  gst_harness_teardown(h);

  mpp_mock_reset();
  h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=320,height=240,framerate=30/1", 500000);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 40);
  assert_src_caps_string(h, "level", "4");
  gst_harness_teardown(h);
}
GST_END_TEST

/* Level 1b's value is 99, above every other level's, so ordering by value puts
 * the weakest level at the top and silently accepts anything declared at it.
 * The comparison is by table position for exactly this reason. */
GST_START_TEST(test_h264_level_1b_is_raised_despite_its_numeric_value) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "bitrate",
               8000000, "level", 99, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1");

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 40);
  assert_src_caps_string(h, "level", "4");
  gst_harness_teardown(h);
}
GST_END_TEST

/* The frame size has to be counted in whole macroblocks the way MPP counts it
 * (MPP_ALIGN 16 on both axes). 1920x1090 is 8175 raw macroblocks, inside level
 * 4's 8192 limit, but 8280 aligned ones, outside it -- and MPP would then raise
 * the level past ours on its own, putting the caps back out of step with the
 * SPS. */
GST_START_TEST(test_h264_level_counts_partial_macroblock_rows) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=1920,height=1090,framerate=30/1", 8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 42);
  gst_harness_teardown(h);
}
GST_END_TEST

/* 1920x1080 is 2073600 luma samples, inside level 4's 2228224 picture-size
 * limit that h265e_ps.c checks, but 60fps of them is 124416000 samples/s
 * against level 4's 66846720 ceiling. */
GST_START_TEST(test_h265_level_is_raised_for_an_out_of_level_frame_rate) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph265enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1", 8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h265:level"), 123);

  gint declared = 0;
  g_object_get(h->element, "level", &declared, NULL);
  fail_unless_equals_int(declared, 120);

  gst_harness_teardown(h);
}
GST_END_TEST

/* The main tier's 12000 x 1000 bits/s ceiling at level 4; the high tier's is
 * 30000 x 1000 and admits the same stream. */
GST_START_TEST(test_h265_level_follows_the_tier_bitrate_ceiling) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph265enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1",
      16000000);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h265:level"), 123);
  gst_harness_teardown(h);

  mpp_mock_reset();
  h = gst_harness_new("mpph265enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "bitrate",
               16000000, "tier", 1, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1");
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h265:level"), 120);
  gst_harness_teardown(h);
}
GST_END_TEST

/* H.264 has published profile and level since the fork point; H.265 published
 * neither, so everything downstream of it -- h265parse, the muxers, an SDP
 * writer -- had to guess or re-parse the bitstream to learn what it was handed.
 * The caps carry the EFFECTIVE level, so the raise above is visible here too. */
GST_START_TEST(test_h265_src_caps_publish_profile_tier_and_level) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph265enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1", 8000000);
  assert_src_caps_string(h, "profile", "main");
  assert_src_caps_string(h, "tier", "main");
  assert_src_caps_string(h, "level", "4");
  gst_harness_teardown(h);

  mpp_mock_reset();
  h = gst_harness_new("mpph265enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "bitrate",
               8000000, "profile", 2, "tier", 1, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1");
  assert_src_caps_string(h, "profile", "main-10");
  assert_src_caps_string(h, "tier", "high");
  assert_src_caps_string(h, "level", "4.1");
  gst_harness_teardown(h);
}
GST_END_TEST

/* A level ceiling can fall between two whole framerates, so the rate has to be
 * carried as the exact rational MPP is given. 1080p is 8160 macroblocks; at
 * 753/25 fps that is 245779.2 MB/s, over level 4's 245760 ceiling. Truncating
 * to 30 fps gives 244800 and accepts level 4, which is the whole bug. Level 4.1
 * shares the ceiling, so 4.2 is the answer. */
GST_START_TEST(test_h264_level_uses_the_exact_fractional_frame_rate) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph264enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=753/25",
      8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 42);
  assert_src_caps_string(h, "level", "4.2");
  gst_harness_teardown(h);
}
GST_END_TEST

/* 1080p is 2073600 luma samples; at 806/25 fps that is 66852864 samples/s, over
 * level 4's 66846720 ceiling. Truncating to 32 fps gives 66355200 and accepts
 * level 4. */
GST_START_TEST(test_h265_level_uses_the_exact_fractional_frame_rate) {
  mpp_mock_reset();
  GstHarness *h = start_level_harness(
      "mpph265enc",
      "video/x-raw,format=NV12,width=1920,height=1080,framerate=806/25",
      8000000);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h265:level"), 123);
  assert_src_caps_string(h, "level", "4.1");
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_h265_level_counts_coded_samples_and_axis_limits) {
  static const struct {
    const char *caps;
    int level;
    const char *label;
  } cases[] = {
      /* 1920x1082 fits level 4 at 32.1 fps, but 1920x1088 does not. */
      {"width=1920,height=1082,framerate=321/10", 123, "4.1"},
      {"width=1922,height=1158,framerate=30/1", 150, "5"},
      {"width=4608,height=480,framerate=30/1", 150, "5"},
      {"width=480,height=4608,framerate=30/1", 150, "5"},
      {"width=2048,height=1086,framerate=30/1", 120, "4"},
  };
  for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
    mpp_mock_reset();
    gchar *caps = g_strconcat("video/x-raw,format=NV12,", cases[i].caps, NULL);
    GstHarness *h = start_level_harness("mpph265enc", caps, 8000000);
    g_free(caps);
    fail_unless_equals_int(mpp_mock_last_cfg_s32("h265:level"), cases[i].level);
    assert_src_caps_string(h, "level", cases[i].label);
    assert_src_caps_string(h, "tier", "main");
    gst_harness_teardown(h);
  }
}
GST_END_TEST

/* There is nothing to raise to when the stream is outside every level, and
 * clamping to the highest would publish a level the bitstream is known to
 * exceed -- the exact lie this validation exists to remove. Level 6.2 tops out
 * at 800000 x 1250 bits/s for High profile, so a 2 Gbit/s request is outside
 * H.264 entirely and must fail negotiation rather than encode. */
static void check_over_maximum_level_is_rejected(const char *factory,
                                                 const char *level_key) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new(factory);
  fail_unless(h != NULL, "could not create %s", factory);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "bitrate",
               2000000000u, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);

  fail_unless_equals_int(push_encoder_frame(h, 0), GST_FLOW_NOT_NEGOTIATED);
  /* Not merely uncommitted -- never written, so MPP keeps the last level that
   * was actually valid. */
  fail_unless_equals_int(mpp_mock_last_cfg_s32(level_key), INT32_MIN);
  fail_unless_equals_int(mpp_mock_control_count(MPP_ENC_SET_CFG), 0);

  GstCaps *caps = gst_pad_get_current_caps(h->sinkpad);
  fail_unless(caps == NULL, "a stream outside every level still published caps");

  gst_harness_teardown(h);
}

GST_START_TEST(test_h264_stream_outside_every_level_is_rejected) {
  check_over_maximum_level_is_rejected("mpph264enc", "h264:level");
}
GST_END_TEST

GST_START_TEST(test_h265_stream_outside_every_level_is_rejected) {
  check_over_maximum_level_is_rejected("mpph265enc", "h265:level");
}
GST_END_TEST

/* Fixed-QP hands MPP no rate target at all, so no level bitrate limit applies
 * and the frame/rate axes decide alone. */
GST_START_TEST(test_level_ignores_bitrate_under_fixed_qp) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 2, "zero-copy-pkt", FALSE, "bitrate",
               30000000, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1");

  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 40);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_zero_valued_tuning_resets_reach_mpp) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  g_object_set(h->element, "bitrate", 500, "scene-mode", 1, "anti-flicker", 3,
               "super-mode", 1, "super-i-thd", 90000, "super-p-thd", 30000,
               "debreath", TRUE, "debreath-strength", 20, NULL);
  push_runtime_property_frame(h, 0);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("tune:scene_mode"), 1);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("tune:anti_flicker_str"), 3);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:super_i_thd"), 90000);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:super_p_thd"), 30000);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:debreath_strength"), 20);

  g_object_set(h->element, "scene-mode", 0, "anti-flicker", 0,
               "debreath-strength", 0, NULL);
  push_runtime_property_frame(h, 1);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("tune:scene_mode"), 0);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("tune:anti_flicker_str"), 0);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:debreath_strength"), 0);
  gst_harness_teardown(h);
}
GST_END_TEST

/*
 * The super-frame thresholds are NOT plain zero-resettable fields, so they are
 * asserted apart from the four above. MPP classifies a frame as super with
 * `(RK_U32) bit_real >= bits_thr` (mpp/codec/rc/rc_model_v2.c:1276), so writing
 * a raw 0 while the mode is on marks every frame super -- and under
 * SUPER_FRM_DROP that same branch rewrites the rate controller's drop_mode.
 * "Unset" therefore has to reach MPP as a threshold nothing attains.
 */
static unsigned delivered_enc_cfg(unsigned before, const char *phase) {
  unsigned now = mpp_mock_enc_cfg_record_count();
  fail_unless(now > before, "%s: nothing was delivered to MPP_ENC_SET_CFG",
              phase);
  return now - 1;
}

static void check_super_thresholds(unsigned record, const char *phase,
                                   gint mode, gint64 i_thd, gint64 p_thd) {
  fail_unless_equals_int(mpp_mock_enc_cfg_record_s32(record, "rc:super_mode"),
                         mode);
  fail_unless(mpp_mock_enc_cfg_record_value(record, "rc:super_i_thd") == i_thd,
              "%s: I threshold reached MPP as %" G_GINT64_FORMAT
              ", expected %" G_GINT64_FORMAT,
              phase, mpp_mock_enc_cfg_record_value(record, "rc:super_i_thd"),
              i_thd);
  fail_unless(mpp_mock_enc_cfg_record_value(record, "rc:super_p_thd") == p_thd,
              "%s: P threshold reached MPP as %" G_GINT64_FORMAT
              ", expected %" G_GINT64_FORMAT,
              phase, mpp_mock_enc_cfg_record_value(record, "rc:super_p_thd"),
              p_thd);
}

GST_START_TEST(test_super_frame_thresholds_reset_to_unreachable_not_zero) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");

  unsigned before = mpp_mock_enc_cfg_record_count();
  g_object_set(h->element, "bitrate", 500, "super-mode", 1, "super-i-thd",
               90000, "super-p-thd", 30000, NULL);
  push_runtime_property_frame(h, 0);
  check_super_thresholds(delivered_enc_cfg(before, "enable"), "enable", 1,
                         90000, 30000);

  /* Thresholds cleared while the mode is OFF must still reach MPP, or they
   * resurrect at the next enable. */
  before = mpp_mock_enc_cfg_record_count();
  g_object_set(h->element, "super-mode", 0, "super-i-thd", 0, "super-p-thd", 0,
               NULL);
  push_runtime_property_frame(h, 1);
  check_super_thresholds(delivered_enc_cfg(before, "disabled clear"),
                         "disabled clear", 0, 0xFFFFFFFFLL, 0xFFFFFFFFLL);

  /* Re-enabling must neither restore the old thresholds nor hand MPP a 0 that
   * classifies every frame as super. */
  before = mpp_mock_enc_cfg_record_count();
  g_object_set(h->element, "super-mode", 1, NULL);
  push_runtime_property_frame(h, 2);
  check_super_thresholds(delivered_enc_cfg(before, "re-enable"), "re-enable", 1,
                         0xFFFFFFFFLL, 0xFFFFFFFFLL);
  gst_harness_teardown(h);
}
GST_END_TEST

static void push_sized_frame(GstHarness *h, guint index, gsize size,
                             gint fps) {
  GstBuffer *frame = gst_buffer_new_allocate(NULL, size, NULL);
  fail_unless(frame != NULL);
  GST_BUFFER_PTS(frame) = index * (GST_SECOND / fps);
  GST_BUFFER_DURATION(frame) = GST_SECOND / fps;
  fail_unless_equals_int(gst_harness_push(h, frame), GST_FLOW_OK);
}

GST_START_TEST(test_h264_default_level_matrix) {
  static const struct {
    int width, height;
    int level[2];
    const char *label[2];
  } cases[] = {
      {640, 360, {40, 40}, {"4", "4"}},
      {1280, 720, {40, 40}, {"4", "4"}},
      {1920, 1080, {40, 42}, {"4", "4.2"}},
      {1080, 1920, {40, 42}, {"4", "4.2"}},
      {2560, 1440, {50, 51}, {"5", "5.1"}},
      {3840, 2160, {51, 52}, {"5.1", "5.2"}},
  };

  for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
    for (int j = 0; j < 2; j++) {
      mpp_mock_reset();
      GstHarness *h = gst_harness_new("mpph264enc");
      fail_unless(h != NULL);
      int fps = j ? 60 : 30;
      gchar *caps = g_strdup_printf(
          "video/x-raw,format=NV12,width=%d,height=%d,framerate=%d/1",
          cases[i].width, cases[i].height, fps);
      gst_harness_set_src_caps_str(h, caps);
      g_free(caps);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:profile"), 100);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"),
                             cases[i].level[j]);
      fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                             cases[i].width * cases[i].height / 8 * fps);
      assert_src_caps_string(h, "level", cases[i].label[j]);
      gst_harness_teardown(h);
    }
  }
}
GST_END_TEST

static guint take_caps_events(GstHarness *h) {
  guint count = 0;
  GstEvent *event;
  while ((event = gst_harness_try_pull_event(h))) {
    if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS)
      count++;
    gst_event_unref(event);
  }
  return count;
}

static void check_auto_axis(int width, int height, int level, const char *label) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  gst_util_set_object_arg(G_OBJECT(h->element), "profile", "baseline");
  gst_util_set_object_arg(G_OBJECT(h->element), "level", "auto");
  g_object_set(h->element, "bitrate", 1500000, NULL);
  gchar *caps = g_strdup_printf(
      "video/x-raw,format=NV12,width=%d,height=%d,framerate=30/1", width, height);
  gst_harness_set_src_caps_str(h, caps);
  g_free(caps);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), level);
  assert_src_caps_string(h, "level", label);
  gst_harness_teardown(h);
}

/* Level 3 allows 113 macroblocks per axis. Two extra pixels require 114. */
GST_START_TEST(test_h264_auto_level_checks_coded_width) {
  check_auto_axis(1920, 128, 31, "3.1");
  check_auto_axis(1808, 128, 30, "3");
  check_auto_axis(1810, 128, 31, "3.1");
}
GST_END_TEST

GST_START_TEST(test_h264_auto_level_checks_coded_height) {
  check_auto_axis(128, 1920, 31, "3.1");
  check_auto_axis(128, 1808, 30, "3");
  check_auto_axis(128, 1810, 31, "3.1");
}
GST_END_TEST

GST_START_TEST(test_h264_auto_level_only_rises_until_new_format) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  gst_util_set_object_arg(G_OBJECT(h->element), "level", "auto");
  g_object_set(h->element, "zero-copy-pkt", FALSE, "bitrate", 1500000, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=640,height=360,framerate=60/1");
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 31);
  assert_src_caps_string(h, "level", "3.1");
  fail_unless_equals_int(take_caps_events(h), 1);

  for (guint i = 0; i < 10; i++) {
    guint target = 2000000 + i * 100000;
    g_object_set(h->element, "bitrate", target, NULL);
    push_sized_frame(h, i, 640 * 360 * 3 / 2, 60);
    fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"), target);
  }
  fail_unless_equals_int(take_caps_events(h), 0);
  g_object_set(h->element, "bitrate", 30000000, NULL);
  push_sized_frame(h, 10, 640 * 360 * 3 / 2, 60);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 41);
  assert_src_caps_string(h, "level", "4.1");
  fail_unless_equals_int(take_caps_events(h), 1);
  g_object_set(h->element, "bitrate", 1500000, NULL);
  push_sized_frame(h, 11, 640 * 360 * 3 / 2, 60);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 41);
  assert_src_caps_string(h, "level", "4.1");
  fail_unless_equals_int(take_caps_events(h), 0);

  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=640,height=360,framerate=30/1");
  fail_unless_equals_int(mpp_mock_last_cfg_s32("h264:level"), 30);
  assert_src_caps_string(h, "level", "3");
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_auto_bitrate_recomputes_for_new_output_geometry) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  push_sized_frame(h, 0, 115200, 30);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:width"), 320);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         320 * 240 / 8 * 30);

  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=640,height=480,framerate=30/1");
  push_sized_frame(h, 1, 460800, 30);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:width"), 640);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         640 * 480 / 8 * 30);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_auto_bitrate_keeps_the_zero_sentinel) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  push_sized_frame(h, 0, 115200, 30);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         320 * 240 / 8 * 30);

  guint reported = 1;
  g_object_get(h->element, "bitrate", &reported, NULL);
  fail_unless_equals_int(reported, 0);
  gst_harness_teardown(h);
}
GST_END_TEST

/*
 * The automatic target is derived while the caps event is handled, so these
 * saturation cases need no buffer -- which is what makes them affordable, since
 * a real frame at these geometries is 100MB and 1.6GB respectively.
 *
 * 8192x8192 at the 256 fps-out ceiling puts width*height/8*fps at exactly 2^31,
 * the boundary where 32-bit arithmetic turns negative. 32768x32768 is simply a
 * large geometry GStreamer accepts for NV12; it is not a universal ceiling,
 * because gst_video_info_from_caps() bounds the frame by format
 * (round_up_128(width) * height against G_MAXUINT / bpp), so the limit differs
 * per format and is not a property of this element.
 */
static void check_auto_bitrate_saturates(const char *caps) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "fps-out", 256,
               NULL);
  gst_harness_set_src_caps_str(h, caps);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"), G_MAXINT);
  /* The derived bounds saturate too. In CBR they are target*17/16 and
   * target*15/16, which overflow a signed 32-bit int at this target. */
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_max"), G_MAXINT);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_min"),
                         (gint)((gint64)G_MAXINT * 15 / 16));
  gst_harness_teardown(h);
}

GST_START_TEST(test_auto_bitrate_clamps_instead_of_overflowing) {
  check_auto_bitrate_saturates(
      "video/x-raw,format=NV12,width=8192,height=8192,framerate=30/1");
}
GST_END_TEST

GST_START_TEST(test_auto_bitrate_saturates_at_a_large_nv12_geometry) {
  check_auto_bitrate_saturates(
      "video/x-raw,format=NV12,width=32768,height=32768,framerate=30/1");
}
GST_END_TEST

/*
 * The runtime width/height ladder reaches the encoder through
 * gst_mpp_enc_apply_pending_resolution(), a different path from a caps change:
 * apply_strides() cannot mark properties dirty here because it is handed the
 * strides it just read back out of the same info, so its equality check always
 * short-circuits. Without an explicit prop_dirty on that path the automatic
 * bitrate keeps the geometry it was first negotiated with.
 */
GST_START_TEST(test_auto_bitrate_recomputes_for_runtime_resolution_property) {
  mpp_mock_reset();
  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  push_sized_frame(h, 0, 115200, 30);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         320 * 240 / 8 * 30);

  g_object_set(h->element, "width", 160, "height", 120, NULL);

  /* The rescale itself needs real RGA hardware, so these pushes are expected to
   * fail downstream of the config work; the assertion is on what reached MPP,
   * not on the flow return. The first frame applies the new config and
   * later pushes must keep it. */
  for (guint i = 1; i < 4; i++) {
    GstBuffer *frame = gst_buffer_new_allocate(NULL, 115200, NULL);
    fail_unless(frame != NULL);
    GST_BUFFER_PTS(frame) = i * (GST_SECOND / 30);
    GST_BUFFER_DURATION(frame) = GST_SECOND / 30;
    gst_harness_push(h, frame);
  }

  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:width"), 160);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("prep:height"), 120);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         160 * 120 / 8 * 30);
  gst_harness_teardown(h);
}
GST_END_TEST

static void check_first_resized_picture(const char *factory, gboolean avc) {
  mpp_mock_reset();
  mpp_mock_rga_set_enabled(TRUE);
  GstHarness *h = gst_harness_new(factory);
  fail_unless(h != NULL);
  g_object_set(h->element, "width", 1280, "height", 720, "zero-copy-pkt",
               FALSE, NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1");
  for (guint i = 0; i < 2; i++) {
    if (i)
      g_object_set(h->element, "width", 1920, "height", 1080, NULL);
    push_sized_frame(h, i, 1920 * 1080 * 3 / 2, 60);
    GstBuffer *out = gst_harness_pull(h);
    fail_unless(out != NULL);
    gst_buffer_unref(out);
    MockEncPicture pic;
    fail_unless(mpp_mock_enc_picture(i, &pic));
    fail_unless_equals_int(pic.width, i ? 1920 : 1280);
    fail_unless_equals_int(pic.height, i ? 1080 : 720);
    fail_unless_equals_int(avc ? pic.h264_level : pic.h265_level,
                           avc ? (i ? 42 : 40) : (i ? 123 : 120));
    fail_unless_equals_int(pic.bitrate, pic.width * pic.height / 8 * 60);
    assert_src_caps_string(h, "level", i ? (avc ? "4.2" : "4.1") : "4");
    fail_unless_equals_int(take_caps_events(h), 1);
  }
  gst_harness_teardown(h);
  mpp_mock_rga_set_enabled(FALSE);
}

GST_START_TEST(test_first_resized_picture_has_new_level) {
  check_first_resized_picture("mpph264enc", TRUE);
  check_first_resized_picture("mpph265enc", FALSE);
}
GST_END_TEST

GST_START_TEST(test_runtime_resolution_drains_old_geometry_before_caps_switch) {
  const guint old_width = 320;
  const guint old_height = 240;
  const guint new_width = 160;
  const guint new_height = 120;
  const guint old_frames = 4;
  const guint one_gop_frames = 30;

  mpp_mock_reset();
  mpp_mock_rga_set_enabled(TRUE);
  mpp_mock_enc_reject_input();
  atomic_store(&resolution_output_count, 0);
  memset(resolution_output_caps, 0, sizeof(resolution_output_caps));

  GstHarness *h =
      start_encoder_harness("video/x-raw,format=NV12,width=320,height=240,"
                            "framerate=30/1");
  gst_pad_set_chain_function(h->sinkpad,
                             GST_DEBUG_FUNCPTR(capture_resolution_output));

  for (guint i = 0; i < old_frames; i++)
    push_runtime_property_frame(h, i);
  fail_unless(wait_for_uint(mpp_mock_enc_put_rejections, 1),
              "mock MPP never backpressured the old-geometry queue");
  fail_unless_equals_int(encoder_frame_count(h->element), old_frames);

  GstVideoEncoder *encoder = GST_VIDEO_ENCODER(h->element);
  fail_unless(gst_pad_stop_task(GST_VIDEO_ENCODER_SRC_PAD(encoder)),
              "failed to stop the output task at the resolution boundary");
  mpp_mock_enc_accept_input();

  gint64 requested_at = g_get_monotonic_time();
  g_object_set(h->element, "width", new_width, "height", new_height, NULL);
  push_runtime_property_frame(h, old_frames);

  fail_unless(wait_for_uint(mpp_mock_enc_geometry_record_count, old_frames + 1),
              "new-geometry frame never reached MPP");
  fail_unless(wait_for_uint(read_resolution_output_count, old_frames + 1),
              "not every frame crossed the caps boundary");
  gint64 drain_elapsed_us = g_get_monotonic_time() - requested_at;

  for (guint i = 0; i < old_frames; i++) {
    fail_unless_equals_int(mpp_mock_enc_geometry_width(i), old_width);
    fail_unless_equals_int(mpp_mock_enc_geometry_height(i), old_height);
    fail_unless_equals_int(resolution_output_caps[i].width, old_width);
    fail_unless_equals_int(resolution_output_caps[i].height, old_height);
  }
  fail_unless_equals_int(mpp_mock_enc_geometry_width(old_frames), new_width);
  fail_unless_equals_int(mpp_mock_enc_geometry_height(old_frames), new_height);
  fail_unless_equals_int(resolution_output_caps[old_frames].width, new_width);
  fail_unless_equals_int(resolution_output_caps[old_frames].height, new_height);
  fail_unless(old_frames <= one_gop_frames,
              "resolution drain crossed more than one GOP (%u > %u frames)",
              old_frames, one_gop_frames);
  fail_unless(drain_elapsed_us < G_USEC_PER_SEC,
              "resolution drain took an unbounded %.3f ms",
              drain_elapsed_us / 1000.0);
  g_print("runtime resolution drain: %u old frames, %.3f ms, caps %ux%u -> "
          "%ux%u at a frame boundary\n",
          old_frames, drain_elapsed_us / 1000.0, old_width, old_height,
          new_width, new_height);

  gst_harness_teardown(h);
  mpp_mock_rga_set_enabled(FALSE);
}
GST_END_TEST

GST_START_TEST(test_gop_and_auto_bitrate_follow_fps_out) {
  mpp_mock_reset();
  GstHarness *h = gst_harness_new("mpph264enc");
  fail_unless(h != NULL);
  g_object_set(h->element, "rc-mode", 1, "zero-copy-pkt", FALSE, "fps-out", 30,
               NULL);
  gst_harness_set_src_caps_str(
      h, "video/x-raw,format=NV12,width=320,height=240,framerate=60/1");
  gst_harness_set_drop_buffers(h, TRUE);
  gst_harness_play(h);
  push_sized_frame(h, 0, 115200, 60);

  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:fps_in_num"), 60);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:fps_out_num"), 30);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:gop"), 30);
  fail_unless_equals_int(mpp_mock_last_cfg_s32("rc:bps_target"),
                         320 * 240 / 8 * 30);
  gst_harness_teardown(h);
}
GST_END_TEST

GST_START_TEST(test_h264_encoder_lifecycle) {
  mpp_mock_reset();
  check_encoder_lifecycle("mpph264enc");
}
GST_END_TEST
GST_START_TEST(test_h265_encoder_lifecycle) {
  mpp_mock_reset();
  check_encoder_lifecycle("mpph265enc");
}
GST_END_TEST

static void
enable_debug_cpu_copy (void)
{
  g_setenv("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
}

Suite *mpp_gstharness_suite(void) {
  Suite *s = suite_create("rockchipmpp");
  TCase *tc = tcase_create("caps");
  tcase_set_timeout(tc, 15);
  tcase_add_checked_fixture(tc, enable_debug_cpu_copy, NULL);
  tcase_add_test(tc, test_factories_properties);
  tcase_add_test(tc, test_jpeg_caps_with_harness);
  tcase_add_test(tc, test_video_decoder_caps_truth);
  tcase_add_test(tc, test_drop_threshold_uses_the_key_mpp_actually_registers);
  tcase_add_test(tc, test_rejected_config_key_fails_the_apply);
  tcase_add_test(tc, test_refused_temporal_ref_cfg_fails_the_apply_and_retries);
  tcase_add_test(tc, test_h264_strict_profile_peers);
  tcase_add_test(tc, test_h264_baseline_matches_constrained_peer);
  tcase_add_test(tc, test_h264_default_level_matrix);
  tcase_add_test(tc, test_h264_auto_level_only_rises_until_new_format);
  tcase_add_test(tc, test_h264_auto_level_checks_coded_width);
  tcase_add_test(tc, test_h264_auto_level_checks_coded_height);
  tcase_add_test(tc, test_first_resized_picture_has_new_level);
  tcase_add_test(tc, test_h264_level_is_raised_for_an_out_of_level_frame_rate);
  tcase_add_test(tc, test_h264_level_is_raised_for_an_out_of_level_bitrate);
  tcase_add_test(tc, test_h264_level_is_kept_when_the_stream_conforms);
  tcase_add_test(tc, test_h264_level_1b_is_raised_despite_its_numeric_value);
  tcase_add_test(tc, test_h264_level_counts_partial_macroblock_rows);
  tcase_add_test(tc, test_h265_level_is_raised_for_an_out_of_level_frame_rate);
  tcase_add_test(tc, test_h265_level_follows_the_tier_bitrate_ceiling);
  tcase_add_test(tc, test_h264_level_uses_the_exact_fractional_frame_rate);
  tcase_add_test(tc, test_h265_level_uses_the_exact_fractional_frame_rate);
  tcase_add_test(tc, test_h265_level_counts_coded_samples_and_axis_limits);
  tcase_add_test(tc, test_h264_stream_outside_every_level_is_rejected);
  tcase_add_test(tc, test_h265_stream_outside_every_level_is_rejected);
  tcase_add_test(tc, test_level_ignores_bitrate_under_fixed_qp);
  tcase_add_test(tc, test_h265_src_caps_publish_profile_tier_and_level);
  tcase_add_test(tc, test_zero_valued_tuning_resets_reach_mpp);
  tcase_add_test(tc, test_super_frame_thresholds_reset_to_unreachable_not_zero);
  tcase_add_test(tc, test_auto_bitrate_recomputes_for_new_output_geometry);
  tcase_add_test(tc,
                 test_auto_bitrate_recomputes_for_runtime_resolution_property);
  tcase_add_test(tc,
                 test_runtime_resolution_drains_old_geometry_before_caps_switch);
  tcase_add_test(tc, test_auto_bitrate_keeps_the_zero_sentinel);
  tcase_add_test(tc, test_auto_bitrate_clamps_instead_of_overflowing);
  tcase_add_test(tc, test_auto_bitrate_saturates_at_a_large_nv12_geometry);
  tcase_add_test(tc, test_gop_and_auto_bitrate_follow_fps_out);
  tcase_add_test(tc, test_h264_encoder_lifecycle);
  tcase_add_test(tc, test_h265_encoder_lifecycle);
  tcase_add_test(tc, test_zero_length_rc_drop_is_not_pushed_downstream);
  tcase_add_test(tc, test_zero_length_rc_drop_is_not_pushed_when_copying);
  tcase_add_test(tc, test_intra_output_is_marked_as_a_sync_point);
  tcase_add_test(tc, test_failed_rotation_leaves_appended_memory_singly_owned);
  tcase_add_test(tc, test_unreadable_source_frame_fails_the_conversion);
  tcase_add_test(tc, test_unwritable_destination_frame_fails_the_conversion);
  tcase_add_test(tc,
                 test_completed_software_conversion_releases_its_frame_maps);
  tcase_add_test(
      tc, test_runtime_property_snapshot_is_coherent_and_eventually_applied);
  tcase_add_test(tc, test_encoder_reset_drains_old_packets_before_new_session);
  tcase_add_test(tc, test_eos_drain_waits_through_temporary_packet_gaps);
  tcase_add_test(tc,
                 test_eos_backpressure_is_bounded_and_not_reported_as_success);
  tcase_add_test(tc, test_flush_wakes_pending_full_frame);
  tcase_add_test(tc, test_flush_events_wake_pending_full_frame);
  tcase_add_test(tc, test_missing_oldest_frame_drops_normal_packet_safely);
  tcase_add_test(tc, test_missing_oldest_frame_drops_rc_packet_safely);
  suite_add_tcase(s, tc);
  return s;
}
GST_CHECK_MAIN(mpp_gstharness)
