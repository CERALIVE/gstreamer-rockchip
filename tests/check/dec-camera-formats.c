/*
 * Copyright 2026 CERALIVE <contact@ceralive.tv>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */
#define _GNU_SOURCE
#include <gst/check/gstharness.h>
#include <rga/im2d.h>
#include <sys/mman.h>
#include <unistd.h>
#include "gstrgaconvert.h"
#include "gstrgautil.h"
#include "../mock_mpp.h"

void mpp_mock_dec_plan_output (unsigned ordinal, RK_S64 pts, unsigned identity);
void mpp_mock_dec_plan_size (unsigned ordinal, unsigned width, unsigned height);
unsigned mpp_mock_dec_put_calls (void);
unsigned mpp_mock_jpeg_input_poll_calls (void);
unsigned mpp_mock_dec_accounted_outputs (void);

/* As in rgaconvert-encoder, only the DMA heap and device calls are fake. */
typedef GstDmaBufAllocator CameraHeap;
typedef GstDmaBufAllocatorClass CameraHeapClass;
G_DEFINE_TYPE (CameraHeap, camera_heap, GST_TYPE_DMABUF_ALLOCATOR);

static GstMemory *
allocate (GstAllocator * allocator, gsize size, GstAllocationParams * params)
{
  int fd = memfd_create ("camera", MFD_CLOEXEC);
  (void) params;
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (ftruncate (fd, size), ==, 0);
  return gst_dmabuf_allocator_alloc (allocator, fd, size);
}

static void
camera_heap_class_init (CameraHeapClass * klass)
{
  GST_ALLOCATOR_CLASS (klass)->alloc = allocate;
}

static void
camera_heap_init (CameraHeap * heap)
{
  (void) heap;
}

static gboolean
probe (gpointer data, GstMppRgaDriverVersion * version, gint * error)
{
  (void) data;
  (void) error;
  version->major = 1;
  version->minor = 3;
  version->revision = 11;
  return TRUE;
}

static gint
init (gpointer data)
{
  (void) data;
  return 0;
}

static gint
blit (rga_info_t * src, rga_info_t * dst, gpointer data)
{
  (void) src;
  (void) dst;
  (void) data;
  return -1;
}

typedef struct {
  const gchar *caps;
  gboolean jpeg;
  GstVideoFormat format;
} Camera;

typedef struct {
  gint w, h;
} Size;

typedef struct {
  const Camera *camera;
  gint n, d;
  guint count, decoded, jobs, converted;
  gboolean real_silence;
  Size size[5];
  GstClockTime pts[5];
} Stream;

static gint
process (const GstMppRgaIm2dRequest * job, gpointer data)
{
  Stream *s = data;
  g_assert_cmpuint (s->jobs, <, s->count);
  Size size = s->size[s->jobs++];
  g_assert_cmpint (job->src_width, ==, size.w);
  g_assert_cmpint (job->src_height, ==, size.h);
  g_assert_cmpint (job->src_wstride, ==, GST_ROUND_UP_16 (size.w));
  g_assert_cmpint (job->src_hstride, ==, GST_ROUND_UP_16 (size.h));
  g_assert_cmpint (job->src_format, ==, s->camera->format == GST_VIDEO_FORMAT_NV16
      ? RK_FORMAT_YCbCr_422_SP : RK_FORMAT_YCbCr_420_SP);
  return IM_STATUS_SUCCESS;
}

/* Read caps where each buffer crosses the pad, not after the next resize. */
static GstPadProbeReturn
picture (GstPad * pad, GstPadProbeInfo * probe_info, gpointer data)
{
  Stream *s = data;
  gboolean output = GST_PAD_IS_SRC (pad);
  guint i = output ? s->converted++ : s->decoded++;
  GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER (probe_info);
  GstVideoMeta *meta = gst_buffer_get_video_meta (buf);
  g_autoptr (GstCaps) caps = gst_pad_get_current_caps (pad);
  g_autofree gchar *text = gst_caps_to_string (caps);
  GstVideoInfo info;

  g_assert_cmpuint (i, <, s->count);
  Size size = s->size[i];
  g_assert_nonnull (meta);
  g_print ("%s %u %" G_GSIZE_FORMAT " %d/%d %" G_GSIZE_FORMAT
      " %" GST_TIME_FORMAT " %" GST_TIME_FORMAT " %s\n",
      output ? "out" : "in", i, gst_buffer_get_size (buf), meta->stride[0],
      meta->stride[1], meta->offset[1], GST_TIME_ARGS (GST_BUFFER_PTS (buf)),
      GST_TIME_ARGS (GST_BUFFER_DURATION (buf)), text);
  g_assert_true (gst_video_info_from_caps (&info, caps));
  g_assert_true (gst_caps_features_contains (gst_caps_get_features (caps, 0),
          GST_CAPS_FEATURE_MEMORY_DMABUF));
  g_assert_true (gst_is_dmabuf_memory (gst_buffer_peek_memory (buf, 0)));
  g_assert_cmpint (info.width, ==, size.w);
  g_assert_cmpint (info.height, ==, size.h);
  g_assert_cmpint (info.fps_n, ==, s->n);
  g_assert_cmpint (info.fps_d, ==, s->d);
  g_assert_cmpint (GST_VIDEO_INFO_FORMAT (&info), ==,
      output ? GST_VIDEO_FORMAT_NV12 : s->camera->format);
  g_assert_cmpint (meta->format, ==, GST_VIDEO_INFO_FORMAT (&info));
  g_assert_cmpuint (meta->width, ==, size.w);
  g_assert_cmpuint (meta->height, ==, size.h);
  g_assert_cmpuint (meta->n_planes, ==, 2);
  g_assert_cmpint (meta->stride[0], ==, GST_ROUND_UP_16 (size.w));
  g_assert_cmpint (meta->stride[1], ==, meta->stride[0]);
  g_assert_cmpuint (meta->offset[1], ==, meta->stride[0] * GST_ROUND_UP_16 (size.h));
  g_assert_cmpuint (gst_buffer_get_size (buf), ==,
      meta->offset[1] * (meta->format == GST_VIDEO_FORMAT_NV16 ? 4 : 3) / 2);
  g_assert_cmpuint (GST_BUFFER_PTS (buf), ==, s->pts[i]);
  g_assert_cmpuint (GST_BUFFER_DURATION (buf), ==,
      gst_util_uint64_scale (GST_SECOND, s->d, s->n));
  return GST_PAD_PROBE_OK;
}

static void
await_count (unsigned (*counter) (void), unsigned want)
{
  gint64 until = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
  while (counter () < want && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_cmpuint (counter (), >=, want);
}

typedef struct {
  unsigned before;
  gboolean jpeg;
} Refusal;

static gpointer
recover (gpointer data)
{
  Refusal *r = data;
  unsigned (*calls) (void) = r->jpeg ? mpp_mock_jpeg_input_poll_calls :
      mpp_mock_dec_put_calls;

  await_count (calls, r->before + 1);
  /* The plugin's refusal deadline uses monotonic time, not pipeline time. */
  g_usleep (G_USEC_PER_SEC);
  g_assert_cmpuint (calls (), >, r->before + 1);
  if (r->jpeg)
    mpp_mock_jpeg_reject_input (FALSE);
  else
    mpp_mock_dec_set_put_result (0, MPP_OK);
  return NULL;
}

static void
send_picture (GstHarness * h, Stream * s, guint i)
{
  Size size = s->size[i];
  gboolean jpeg = s->camera->jpeg;
  gboolean change = !s->real_silence && i >= 3;
  GstClockTime duration = gst_util_uint64_scale (GST_SECOND, s->d, s->n);
  gsize bytes = !s->real_silence && i == 2 ? size.w * size.h + 4097 : 1024;
  GstBuffer *buf = gst_buffer_new_allocate (NULL, bytes, NULL);
  GThread *thread = NULL;
  Refusal refusal = { .jpeg = jpeg };

  if (change)
    mpp_mock_dec_plan_size (i, size.w, size.h);
  if (!i || i == 1 || (jpeg && change)) {
    GstCaps *caps = gst_caps_from_string (s->camera->caps);
    gst_caps_set_simple (caps, "parsed", G_TYPE_BOOLEAN, TRUE,
        "width", G_TYPE_INT, size.w, "height", G_TYPE_INT, size.h,
        "framerate", GST_TYPE_FRACTION, s->n, s->d, NULL);
    if (!i)
      gst_harness_set_src_caps (h, caps);
    else {
      g_assert_true (gst_harness_push_event (h, gst_event_new_caps (caps)));
      gst_caps_unref (caps);
    }
  }
  mpp_mock_dec_set_strides (GST_ROUND_UP_16 (size.w), GST_ROUND_UP_16 (size.h));
  if (!s->real_silence && i == 2) {
    g_assert_true (gst_harness_set_time (h, 2500 * GST_MSECOND));
    refusal.before = jpeg ? mpp_mock_jpeg_input_poll_calls () :
        mpp_mock_dec_put_calls ();
    if (jpeg)
      mpp_mock_jpeg_reject_input (TRUE);
    else
      mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
    thread = g_thread_new ("recover", recover, &refusal);
  }
  s->pts[i] = GST_SECOND + i * duration + (i >= 2 ? 2500 * GST_MSECOND : 0);
  if (!jpeg)
    mpp_mock_dec_plan_output (i, i ? (RK_S64) s->pts[i] : -1, i + 1);
  gst_buffer_memset (buf, 0, 0xaa, bytes);
  GST_BUFFER_PTS (buf) = GST_BUFFER_DTS (buf) = s->pts[i];
  GST_BUFFER_DURATION (buf) = duration;
  GstFlowReturn flow = gst_harness_push (h, buf);
  if (thread)
    g_thread_join (thread);
  g_assert_cmpint (flow, ==, GST_FLOW_OK);
  /* Let EOS drain steady pairs. Synchronize before a pause or resize. */
  if (s->count > 2)
    await_count (mpp_mock_dec_accounted_outputs, i + 1);
}

static void
wait_for_camera (GstBus * bus)
{
  /* No input, refused packet or clock advance. An idle decoder must not
   * report a stall even after the two-second refusal deadline. */
  gint64 start = g_get_monotonic_time ();
  g_autoptr (GstMessage) msg = gst_bus_timed_pop_filtered (bus,
      2500 * GST_MSECOND, GST_MESSAGE_ERROR);
  if (msg) {
    GError *error = NULL;
    gst_message_parse_error (msg, &error, NULL);
    g_error ("Decoder failed during camera silence: %s", error->message);
  }
  g_assert_cmpint (g_get_monotonic_time () - start, >=, 2500000);
}

static void
run (Stream * s)
{
  static const GstMppRgaBackendOps ops = {
    .probe = probe, .init = init, .blit = blit, .process = process
  };
  GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&ops, s);
  GstAllocator *heap = g_object_new (camera_heap_get_type (), NULL);
  GstElement *bin = gst_bin_new (NULL);
  g_autoptr (GstBus) bus = s->real_silence ? gst_bus_new () : NULL;
  GstElement *decoder = gst_element_factory_make (s->camera->jpeg ?
      "mppjpegdec" : "mppvideodec", NULL);
  GstElement *convert = g_object_new (GST_TYPE_RGA_CONVERT, NULL);
  GstHarness *h;

  g_print ("camera %s %dx%d %d/%d %u\n", s->camera->caps, s->size[0].w,
      s->size[0].h, s->n, s->d, s->count);
  g_assert_nonnull (decoder);
  g_object_set (decoder, "dma-feature", TRUE, NULL);
  mpp_mock_dec_arm (s->size[0].w, s->size[0].h);
  mpp_mock_dec_set_frame_format (s->camera->format == GST_VIDEO_FORMAT_NV16 ?
      MPP_FMT_YUV422SP : MPP_FMT_YUV420SP);
  mpp_mock_dec_set_output_buffers (TRUE);
  gst_rga_convert_set_backend_for_test (GST_RGA_CONVERT (convert), backend);
  gst_rga_convert_set_allocator_for_test (GST_RGA_CONVERT (convert), heap);
  gst_bin_add_many (GST_BIN (bin), decoder, convert, NULL);
  if (bus)
    gst_element_set_bus (bin, bus);
  g_assert_true (gst_element_link (decoder, convert));
  for (guint i = 0; i < 2; i++) {
    const gchar *name = i ? "src" : "sink";
    g_autoptr (GstPad) pad = gst_element_get_static_pad (convert, name);
    g_autoptr (GstPad) end = gst_element_get_static_pad (i ? convert : decoder, name);
    gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, picture, s, NULL);
    g_assert_true (gst_element_add_pad (bin, gst_ghost_pad_new (name, end)));
  }
  h = gst_harness_new_with_element (bin, "sink", "src");
  gst_harness_set_propose_allocator (h, heap, NULL);
  gst_harness_set_sink_caps_str (h, "video/x-raw(memory:DMABuf),format=NV12");
  for (guint i = 0; i < s->count; i++) {
    if (s->real_silence && i == 2) {
      g_assert_cmpuint (gst_harness_buffers_received (h), ==, 1);
      wait_for_camera (bus);
    }
    send_picture (h, s, i);
  }
  /* The first resumed picture must reach the converter before EOS. */
  if (s->real_silence)
    g_assert_cmpuint (gst_harness_buffers_received (h), ==, 3);
  g_assert_true (gst_harness_push_event (h, gst_event_new_eos ()));
  if (bus) {
    g_assert_null (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR));
    /* Queued teardown messages would keep their source bin alive. */
    gst_element_set_bus (bin, NULL);
  }
  g_assert_cmpuint (gst_harness_buffers_received (h), ==, s->count);
  gst_harness_teardown (h);
  gst_object_unref (bin);
  gst_mpp_rga_backend_free (backend);
  g_assert_cmpuint (s->decoded, ==, s->count);
  g_assert_cmpuint (s->jobs, ==, s->count);
  g_assert_cmpuint (s->converted, ==, s->count);
  mpp_mock_dec_disarm ();
  mpp_mock_dec_release_packets ();
  g_assert_cmpuint (mpp_mock_dec_live_packets (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_live_output_buffers (), ==, 0);
}

int
main (int argc, char **argv)
{
  const Camera cameras[] = {
    {"video/x-h264,stream-format=byte-stream,alignment=au", FALSE, GST_VIDEO_FORMAT_NV12},
    {"video/x-h265,stream-format=byte-stream,alignment=au", FALSE, GST_VIDEO_FORMAT_NV12},
    {"image/jpeg,format=I420", TRUE, GST_VIDEO_FORMAT_NV12},
    {"image/jpeg,format=Y42B", TRUE, GST_VIDEO_FORMAT_NV16},
  };
  const Size sizes[] = { {640, 360}, {1280, 720}, {1920, 1080},
    {1080, 1920}, {2560, 1440}, {3840, 2160} };
  const gint rates[][2] = { {30, 1}, {60000, 1001}, {10000000, 333333} };

  gst_init (&argc, &argv);
  run (&(Stream) { .camera = &cameras[0], .n = 30, .d = 1, .count = 4,
      .real_silence = TRUE, .size = {sizes[1], sizes[1], sizes[1], sizes[1]} });
  for (guint c = 0; c < G_N_ELEMENTS (cameras); c++) {
    run (&(Stream) { .camera = &cameras[c], .n = 30, .d = 1, .count = 5,
        .size = {sizes[0], sizes[0], sizes[0], sizes[2], sizes[0]} });
    for (guint i = 0; i < G_N_ELEMENTS (sizes); i++)
      for (guint j = 0; j < G_N_ELEMENTS (rates); j++)
        run (&(Stream) { .camera = &cameras[c], .n = rates[j][0],
            .d = rates[j][1], .count = 2, .size = {sizes[i], sizes[i]} });
  }
  gst_deinit ();
  return 0;
}
