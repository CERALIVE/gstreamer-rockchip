#ifndef CERALIVE_ENC_WINDOW_H
#define CERALIVE_ENC_WINDOW_H

#include "enc-test-common.h"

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

#endif
