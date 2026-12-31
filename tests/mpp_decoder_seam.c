/*
 * Host-only decoder-seam regression tests for mppvideodec.
 *
 * The cases run entirely on the mocked MPP (tests/mock_mpp.c) and touch no
 * Rockchip hardware. Accounting tests use bufferless output; delivery tests use
 * unique fd-backed buffers so frame identity is observable downstream.
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <fcntl.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/check/gstharness.h>
#include <gst/gst.h>
#include <gst/video/gstvideodecoder.h>
#include <gst/video/video.h>
#include <rockchip/rk_mpi.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../gst/rockchipmpp/gstmpprgabackend.h"
#include "../gst/rockchipmpp/gstmppdec.h"
#include "mock_mpp.h"

void mpp_mock_dec_arm (unsigned width, unsigned height);
void mpp_mock_dec_disarm (void);
void mpp_mock_dec_release_packets (void);
unsigned mpp_mock_dec_live_packets (void);
unsigned mpp_mock_dec_outputs (void);
unsigned mpp_mock_dec_queued (void);
void mpp_mock_dec_set_output_suppressed (int suppressed);
void mpp_mock_dec_set_output_pts (RK_S64 pts);
void mpp_mock_dec_set_output_buffers (int enabled);
void mpp_mock_dec_set_output_paused (int paused);
void mpp_mock_dec_plan_output (unsigned ordinal, RK_S64 pts,
    unsigned identity);
void mpp_mock_dec_plan_size (unsigned ordinal, unsigned width, unsigned height);
unsigned mpp_mock_dec_accounted_outputs (void);
unsigned mpp_mock_dec_live_output_buffers (void);
void mpp_mock_dec_track_glist_frees (int enabled);
unsigned mpp_mock_dec_glist_free_calls (void);
void mpp_mock_dec_set_frame_format (MppFrameFormat format);
void mpp_mock_dec_set_color_range (MppFrameColorRange range);
void mpp_mock_dec_set_put_result (unsigned buffer_full_count, MPP_RET terminal);
unsigned mpp_mock_dec_put_calls (void);
unsigned mpp_mock_dec_reset_calls (void);
void mpp_mock_dec_pause_next_reset (void);
unsigned mpp_mock_dec_reset_paused (void);
void mpp_mock_dec_resume_reset (void);
void mpp_mock_dec_set_next_packet_has_buffer (int has_buffer);
unsigned mpp_mock_dec_packet_buffer_queries (void);
unsigned mpp_mock_dec_packet_post_send_accesses (void);
unsigned mpp_mock_dec_packet_deinits (void);
unsigned mpp_mock_dec_wrong_owner_deinits (void);
unsigned mpp_mock_dec_double_deinits (void);
unsigned mpp_mock_dec_frame_deinits (void);
unsigned mpp_mock_internal_group_types (void);
void mpp_mock_jpeg_set_input_timeouts (unsigned count);
void mpp_mock_jpeg_set_input_timeouts_with_result (unsigned count,
    MPP_RET result);
unsigned mpp_mock_jpeg_input_poll_calls (void);
void mpp_mock_jpeg_block_input_poll (void);
unsigned mpp_mock_jpeg_input_poll_entered (void);
unsigned mpp_mock_jpeg_input_enqueues (void);
void mpp_mock_jpeg_set_input_poll_result (MPP_RET result);
void mpp_mock_jpeg_set_input_dequeue_timeouts (unsigned count);
unsigned mpp_mock_jpeg_input_dequeue_calls (void);
void mpp_mock_rga_set_enabled (int enabled);

#define DEC_WIDTH 320
#define DEC_HEIGHT 240
#define H264_BYTE_STREAM_CAPS                                          \
  "video/x-h264,parsed=(boolean)true,stream-format=(string)byte-stream," \
  "alignment=(string)au,width=(int)" G_STRINGIFY (DEC_WIDTH) ","        \
  "height=(int)" G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define H264_AVC_CAPS                                                   \
  "video/x-h264,parsed=(boolean)true,stream-format=(string)avc,"        \
  "alignment=(string)au,codec_data=(buffer)"                           \
  "014d4015ffe10017674d4015eca4bf2e0220000003002ee6b28001e2c5b2c001"  \
  "000468ebecb2,width=(int)" G_STRINGIFY (DEC_WIDTH) ",height=(int)"   \
  G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define H265_BYTE_STREAM_CAPS                                          \
  "video/x-h265,parsed=(boolean)true,stream-format=(string)byte-stream," \
  "alignment=(string)au,width=(int)" G_STRINGIFY (DEC_WIDTH) ","        \
  "height=(int)" G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define H265_HVC1_CAPS                                                  \
  "video/x-h265,parsed=(boolean)true,stream-format=(string)hvc1,"       \
  "alignment=(string)au,codec_data=(buffer)"                           \
  "0104080000009808000000003ff000fcfffcfc00000f,width=(int)"          \
  G_STRINGIFY (DEC_WIDTH) ",height=(int)" G_STRINGIFY (DEC_HEIGHT) "," \
  "framerate=(fraction)30/1"
#define H264_UNKNOWN_FORMAT_CAPS                                       \
  "video/x-h264,parsed=(boolean)true,alignment=(string)au,width=(int)" \
  G_STRINGIFY (DEC_WIDTH) ",height=(int)" G_STRINGIFY (DEC_HEIGHT) "," \
  "framerate=(fraction)30/1"
#define VP8_CAPS                                                        \
  "video/x-vp8,width=(int)" G_STRINGIFY (DEC_WIDTH) ",height=(int)"    \
  G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define VP9_CAPS                                                        \
  "video/x-vp9,width=(int)" G_STRINGIFY (DEC_WIDTH) ",height=(int)"    \
  G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define H263_CAPS                                                       \
  "video/x-h263,parsed=(boolean)true,width=(int)"                      \
  G_STRINGIFY (DEC_WIDTH) ",height=(int)" G_STRINGIFY (DEC_HEIGHT) "," \
  "framerate=(fraction)30/1"
#define AV1_CAPS                                                        \
  "video/x-av1,parsed=(boolean)true,width=(int)"                       \
  G_STRINGIFY (DEC_WIDTH) ",height=(int)" G_STRINGIFY (DEC_HEIGHT) "," \
  "framerate=(fraction)30/1"
#define MPEG4_CAPS                                                      \
  "video/mpeg,parsed=(boolean)true,mpegversion=(int)4,"                \
  "systemstream=(boolean)false,width=(int)" G_STRINGIFY (DEC_WIDTH) "," \
  "height=(int)" G_STRINGIFY (DEC_HEIGHT) ",framerate=(fraction)30/1"
#define JPEG_CAPS                                                       \
  "image/jpeg,parsed=(boolean)true,width=(int)"                        \
  G_STRINGIFY (DEC_WIDTH) ",height=(int)" G_STRINGIFY (DEC_HEIGHT) "," \
  "framerate=(fraction)30/1"
#define SINK_CAPS_STR H264_BYTE_STREAM_CAPS

#define PENDING_INPUTS 300
#define HEADER_INPUTS 300
#define NORMAL_INPUTS 8
#define DRAIN_TIMEOUT_US (20 * G_USEC_PER_SEC)
#define ACCOUNTING_TIMEOUT_US (2 * G_USEC_PER_SEC)

static guint accounting_failures;

#ifdef HAVE_RGA
/* mppvideodec converts only after the RGA driver has answered its version
 * probe, and a test host has no driver. These stand in for libc's versions and
 * answer that probe. The mock MPP library supplies the blit. */
__attribute__((visibility ("default")))
int
open (const char *path, int flags, ...)
{
  mode_t mode = 0;

  if (flags & O_CREAT) {
    va_list args;

    va_start (args, flags);
    mode = va_arg (args, mode_t);
    va_end (args);
  }
  if (!strcmp (path, "/dev/rga"))
    path = "/dev/null";
  return syscall (SYS_openat, AT_FDCWD, path, flags, mode);
}

__attribute__((visibility ("default")))
int
ioctl (int fd, unsigned long request, ...)
{
  va_list args;
  void *arg;

  va_start (args, request);
  arg = va_arg (args, void *);
  va_end (args);
  if (request == _IOR ('r', 1, GstMppRgaDriverVersion)) {
    *(GstMppRgaDriverVersion *) arg = (GstMppRgaDriverVersion) {
    1, 3, 11, "1.3.11"};
    return 0;
  }
  return syscall (SYS_ioctl, fd, request, arg);
}
#endif

/* Real parser fixtures copied from GStreamer's h264parse/h265parse tests. */
static const guint8 h264_parameter_sets_bytestream[] = {
  0x00, 0x00, 0x00, 0x01, 0x67, 0x4d, 0x40, 0x15,
  0xec, 0xa4, 0xbf, 0x2e, 0x02, 0x20, 0x00, 0x00,
  0x03, 0x00, 0x2e, 0xe6, 0xb2, 0x80, 0x01, 0xe2,
  0xc5, 0xb2, 0xc0,
  0x00, 0x00, 0x00, 0x01, 0x68, 0xeb, 0xec, 0xb2,
};

static const guint8 h264_parameter_sets_avc[] = {
  0x00, 0x00, 0x00, 0x17,
  0x67, 0x4d, 0x40, 0x15, 0xec, 0xa4, 0xbf, 0x2e,
  0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x2e, 0xe6,
  0xb2, 0x80, 0x01, 0xe2, 0xc5, 0xb2, 0xc0,
  0x00, 0x00, 0x00, 0x04, 0x68, 0xeb, 0xec, 0xb2,
};

static const guint8 h265_parameter_sets_bytestream[] = {
  0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
  0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
  0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
  0x3f, 0x95, 0x98, 0x09,
  0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
  0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
  0x03, 0x00, 0x00, 0x03, 0x00, 0x3f, 0xa0, 0x88,
  0x45, 0x96, 0x56, 0x6a, 0xbc, 0xaf, 0xff, 0x00,
  0x01, 0x00, 0x01, 0x6a, 0x0c, 0x02, 0x0c, 0x08,
  0x00, 0x00, 0x03, 0x00, 0x08, 0x00, 0x00, 0x03,
  0x00, 0xf0, 0x40,
  0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x73,
  0xd0, 0x89,
};

static const guint8 h265_parameter_sets_hvc1[] = {
  0x00, 0x00, 0x00, 0x18,
  0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60,
  0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
  0x00, 0x00, 0x03, 0x00, 0x3f, 0x95, 0x98, 0x09,
  0x00, 0x00, 0x00, 0x2f,
  0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03,
  0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
  0x00, 0x3f, 0xa0, 0x88, 0x45, 0x96, 0x56, 0x6a,
  0xbc, 0xaf, 0xff, 0x00, 0x01, 0x00, 0x01, 0x6a,
  0x0c, 0x02, 0x0c, 0x08, 0x00, 0x00, 0x03, 0x00,
  0x08, 0x00, 0x00, 0x03, 0x00, 0xf0, 0x40,
  0x00, 0x00, 0x00, 0x06, 0x44, 0x01, 0xc1, 0x73,
  0xd0, 0x89,
};

static const guint8 h264_idr_frame[] = {
  0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00,
  0x10, 0xff, 0xfe, 0xf6, 0xf0, 0xfe, 0x05, 0x36,
  0x56, 0x04, 0x50, 0x96, 0x7b, 0x3f, 0x53, 0xe1,
};

static const guint8 h264_idr_frame_avc[] = {
  0x00, 0x00, 0x00, 0x14, 0x65, 0x88, 0x84, 0x00,
  0x10, 0xff, 0xfe, 0xf6, 0xf0, 0xfe, 0x05, 0x36,
  0x56, 0x04, 0x50, 0x96, 0x7b, 0x3f, 0x53, 0xe1,
};

static const guint8 h264_idr_slice_1[] = {
  0x00, 0x00, 0x00, 0x01, 0x65, 0xb8, 0x00, 0x04,
  0x00, 0x00, 0x11, 0xff, 0xff, 0xf8, 0x22, 0x8a,
  0x1f, 0x1c, 0x00, 0x04, 0x0a, 0x63, 0x80, 0x00,
  0x81, 0xec, 0x9a, 0x93, 0x93, 0x93, 0x93, 0x93,
  0x93, 0xad, 0x57, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
  0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
  0x75, 0xd7, 0x5d, 0x78,
};

static const guint8 h264_idr_slice_2[] = {
  0x00, 0x00, 0x00, 0x01, 0x65, 0x04, 0x2e, 0x00,
  0x01, 0x00, 0x00, 0x04, 0x7f, 0xff, 0xfe, 0x08,
  0xa2, 0x87, 0xc7, 0x00, 0x01, 0x02, 0x98, 0xe0,
  0x00, 0x20, 0x7b, 0x26, 0xa4, 0xe4, 0xe4, 0xe4,
  0xe4, 0xe4, 0xeb, 0x55, 0xd7, 0x5d, 0x75, 0xd7,
  0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
  0xd7, 0x5d, 0x75, 0xd7, 0x5e,
};

static const guint8 h264_p_slice[] = {
  0x00, 0x00, 0x00, 0x01, 0x61, 0xe0, 0x00,
  0x40, 0x00, 0x9c, 0x82, 0x3c, 0x10, 0xc0,
};

static GstClockTime
input_pts (guint index)
{
  return 10 * GST_SECOND + index * (GST_SECOND / 30);
}

static GstBuffer *
make_sized_input_buffer (gsize size, GstClockTime pts)
{
  GstBuffer *buf = gst_buffer_new_allocate (NULL, size, NULL);

  gst_buffer_memset (buf, 0, 0, size);
  GST_BUFFER_PTS (buf) = pts;
  GST_BUFFER_DTS (buf) = pts;
  GST_BUFFER_DURATION (buf) = GST_SECOND / 30;
  return buf;
}

static GstBuffer *
make_fixture_input_buffer (const guint8 * data, gsize size, GstClockTime pts)
{
  GstBuffer *buf = gst_buffer_new_allocate (NULL, size, NULL);

  gst_buffer_fill (buf, 0, data, size);
  GST_BUFFER_PTS (buf) = pts;
  GST_BUFFER_DTS (buf) = pts;
  GST_BUFFER_DURATION (buf) = GST_SECOND / 30;
  return buf;
}

static GstBuffer *
make_composite_input_buffer (GstClockTime pts, const guint8 * const * parts,
    const gsize * sizes, guint count)
{
  GstBuffer *buf = gst_buffer_new ();
  guint i;

  for (i = 0; i < count; i++)
    buf = gst_buffer_append (buf,
        make_fixture_input_buffer (parts[i], sizes[i], pts));

  GST_BUFFER_PTS (buf) = pts;
  GST_BUFFER_DTS (buf) = pts;
  GST_BUFFER_DURATION (buf) = GST_SECOND / 30;
  return buf;
}

static GstBuffer *
make_input_buffer (guint index)
{
  /* Far above the mock's stale output PTS so the decoder's display-order
   * matcher can never pair an output with a pending frame. */
  return make_sized_input_buffer (64, input_pts (index));
}

static GstBuffer *
make_untimestamped_input_buffer (gsize size)
{
  return make_sized_input_buffer (size, GST_CLOCK_TIME_NONE);
}

static gboolean
wait_for_outputs (guint want)
{
  gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_US;

  while (mpp_mock_dec_outputs () < want) {
    if (g_get_monotonic_time () > deadline)
      return FALSE;
    g_usleep (1000);
  }
  return TRUE;
}

static gboolean
wait_for_accounted_outputs (guint want)
{
  gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_US;

  while (mpp_mock_dec_accounted_outputs () < want) {
    if (g_get_monotonic_time () > deadline)
      return FALSE;
    g_usleep (1000);
  }
  return TRUE;
}

static gboolean
wait_for_frame_deinits (guint want)
{
  gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_US;

  while (mpp_mock_dec_frame_deinits () < want) {
    if (g_get_monotonic_time () > deadline)
      return FALSE;
    g_usleep (1000);
  }
  return TRUE;
}

static GstCaps *
wait_for_current_src_caps (GstHarness * h)
{
  gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_US;
  GstCaps *caps;

  while (!(caps = gst_pad_get_current_caps (
              GST_VIDEO_DECODER_SRC_PAD (h->element)))) {
    if (g_get_monotonic_time () > deadline)
      return NULL;
    g_usleep (1000);
  }

  return caps;
}

static guint
pending_frame_count (GstHarness * h)
{
  GList *frames = gst_video_decoder_get_frames (GST_VIDEO_DECODER (h->element));
  guint n = g_list_length (frames);

  g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);
  return n;
}

static gboolean
wait_for_pending_count (GstHarness * h, guint want, gint64 timeout_us)
{
  gint64 deadline = g_get_monotonic_time () + timeout_us;

  while (pending_frame_count (h) != want) {
    if (g_get_monotonic_time () > deadline)
      return FALSE;
    g_usleep (1000);
  }
  return TRUE;
}

static GstBuffer *
wait_for_output_buffer (GstHarness * h)
{
  gint64 deadline = g_get_monotonic_time () + DRAIN_TIMEOUT_US;
  GstBuffer *buffer;

  while (!(buffer = gst_harness_try_pull (h))) {
    if (g_get_monotonic_time () > deadline)
      return NULL;
    g_usleep (1000);
  }
  return buffer;
}

static guint8
output_identity (GstBuffer * buffer)
{
  GstMapInfo map = GST_MAP_INFO_INIT;
  guint8 identity;

  g_assert_true (gst_buffer_map (buffer, &map, GST_MAP_READ));
  g_assert_cmpuint (map.size, >, 0);
  identity = map.data[0];
  gst_buffer_unmap (buffer, &map);
  return identity;
}

static GstHarness *
start_decoder_with_caps (gboolean dma_feature, const gchar * caps)
{
  GstHarness *h = gst_harness_new ("mppvideodec");

  g_assert_nonnull (h);
  g_object_set (h->element, "dma-feature", dma_feature, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  gst_harness_set_src_caps_str (h, caps);
  return h;
}

static GstHarness *
start_element_with_caps (const gchar * element, const gchar * caps)
{
  GstHarness *h;

  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  h = gst_harness_new (element);
  g_assert_nonnull (h);
  gst_harness_set_src_caps_str (h, caps);
  return h;
}

static GstHarness *
start_decoder (gboolean dma_feature)
{
  return start_decoder_with_caps (dma_feature, SINK_CAPS_STR);
}

/* Reclaim is only safe once the element has stopped, because it deinitializes
 * its own packets on the way down. Asserting emptiness here rather than
 * trusting a later arm/reset is what keeps the last test in the suite honest. */
static void
reclaim_mock_packets (void)
{
  mpp_mock_dec_release_packets ();
  g_assert_cmpuint (mpp_mock_dec_live_packets (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_live_output_buffers (), ==, 0);
}

/* Disarming a live output poll returns MPP_NOK, a real decoder error. */
static void
stop_decoder (GstHarness * h)
{
  gst_harness_teardown (h);
  mpp_mock_dec_disarm ();
  reclaim_mock_packets ();
}

static GstBus *
watch_errors (GstHarness * h)
{
  GstBus *bus = gst_bus_new ();

  gst_element_set_bus (h->element, bus);
  return bus;
}

/* Counts the errors posted since the last call. All must be decode errors. */
static guint
take_errors (GstBus * bus)
{
  GstMessage *message;
  guint count = 0;

  while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
    GError *error = NULL;
    gchar *detail = NULL;

    gst_message_parse_error (message, &error, &detail);
    g_print ("bus error: %s (%s)\n", error->message, detail);
    g_assert_error (error, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE);
    g_error_free (error);
    g_free (detail);
    gst_message_unref (message);
    count++;
  }
  return count;
}

static void
stop_watched_decoder (GstHarness * h, GstBus * bus)
{
  gst_element_set_bus (h->element, NULL);
  gst_object_unref (bus);
  stop_decoder (h);
}

static gboolean
negotiated_caps_have_dmabuf (gboolean dma_feature)
{
  GstHarness *h = start_decoder (dma_feature);
  GstCaps *caps;
  gchar *caps_str;
  gboolean have_dmabuf;

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));

  caps = gst_pad_get_current_caps (GST_VIDEO_DECODER_SRC_PAD (h->element));
  g_assert_nonnull (caps);
  have_dmabuf = gst_caps_features_contains (gst_caps_get_features (caps, 0),
      GST_CAPS_FEATURE_MEMORY_DMABUF);
  caps_str = gst_caps_to_string (caps);
  g_print ("dma-feature=%s -> negotiated caps %s\n",
      dma_feature ? "true" : "false", caps_str);

  g_free (caps_str);
  gst_caps_unref (caps);
  stop_decoder (h);
  return have_dmabuf;
}

#if GST_CHECK_VERSION(1, 24, 0)
static GstHarness *
start_afbc_decoder (void)
{
  GstHarness *h = gst_harness_new ("mppvideodec");

  g_assert_nonnull (h);
  g_object_set (h->element, "dma-feature", TRUE, "fbc", TRUE, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_dec_set_frame_format (
      MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V2);
  gst_harness_set_src_caps_str (h, SINK_CAPS_STR);
  return h;
}

static gboolean
query_dma_drm_only (GstPad * pad, GstObject * parent, GstQuery * query)
{
  if (GST_QUERY_TYPE (query) == GST_QUERY_CAPS) {
    GstCaps *accepted = gst_caps_from_string (
        "video/x-raw(memory:DMABuf),format=(string)DMA_DRM");
    GstCaps *result;
    GstCaps *filter;

    gst_query_parse_caps (query, &filter);
    result = filter ? gst_caps_intersect_full (accepted, filter,
        GST_CAPS_INTERSECT_FIRST) : gst_caps_ref (accepted);
    gst_query_set_caps_result (query, result);
    gst_caps_unref (result);
    gst_caps_unref (accepted);
    return TRUE;
  }

  return gst_pad_query_default (pad, parent, query);
}

static void
test_dma_drm_peer_selects_dma_drm_caps (void)
{
  GstHarness *h = start_decoder (TRUE);
  GstCaps *caps;
  const GstStructure *structure;
  const gchar *format;
  const gchar *drm_format;
  gchar *caps_str;

  g_print ("== DMA_DRM peer caps negotiation ==\n");

  gst_harness_set_sink_caps_str (h,
      "video/x-raw(memory:DMABuf),format=(string)DMA_DRM");
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));

  caps = gst_pad_get_current_caps (GST_VIDEO_DECODER_SRC_PAD (h->element));
  g_assert_nonnull (caps);
  structure = gst_caps_get_structure (caps, 0);
  format = gst_structure_get_string (structure, "format");
  drm_format = gst_structure_get_string (structure, "drm-format");
  caps_str = gst_caps_to_string (caps);
  g_print ("DMA_DRM-only peer -> negotiated caps %s\n", caps_str);

  g_assert_cmpstr (format, ==, "DMA_DRM");
  g_assert_nonnull (drm_format);
  g_assert_true (g_str_has_prefix (drm_format, "NV12"));

  g_free (caps_str);
  gst_caps_unref (caps);
  stop_decoder (h);
  g_print ("DMA_DRM peer caps negotiation: OK\n");
}

static void
test_afbc_output_is_never_advertised_as_linear_dma_drm (void)
{
  GstHarness *h = start_afbc_decoder ();
  GstCaps *caps;
  const GstStructure *structure;
  const gchar *format;
  gint afbc = 0;
  gchar *caps_str;

  g_print ("== AFBC output rejects linear DMA_DRM caps ==\n");

  gst_pad_set_query_function (h->sinkpad,
      GST_DEBUG_FUNCPTR (query_dma_drm_only));

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  caps = wait_for_current_src_caps (h);
  g_assert_nonnull (caps);
  structure = gst_caps_get_structure (caps, 0);
  format = gst_structure_get_string (structure, "format");
  caps_str = gst_caps_to_string (caps);
  g_print ("AFBC frame with DMA_DRM query peer -> negotiated caps %s\n",
      caps_str);

  g_assert_cmpstr (format, !=, "DMA_DRM");
  g_assert_true (gst_structure_get_int (structure, "arm-afbc", &afbc));
  g_assert_cmpint (afbc, ==, 1);

  g_free (caps_str);
  gst_caps_unref (caps);
  stop_decoder (h);
  g_print ("AFBC output rejects linear DMA_DRM caps: OK\n");
}
#endif

static void
test_decoder_allocator_requests_dma32 (void)
{
  GstHarness *h = start_decoder (FALSE);
  unsigned group_types;

  g_print ("== decoder allocator DMA32 request ==\n");

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  group_types = mpp_mock_internal_group_types ();
  g_print ("internal MPP buffer group type flags: 0x%x\n", group_types);
  g_assert_cmpuint (group_types & MPP_BUFFER_FLAGS_DMA32, ==,
      MPP_BUFFER_FLAGS_DMA32);

  stop_decoder (h);
  g_print ("decoder allocator DMA32 request: OK\n");
}

static void
test_packet_ownership_is_decided_before_send (void)
{
  GstHarness *h = start_decoder (FALSE);

  g_print ("== packet ownership before send ==\n");

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  g_assert_cmpuint (mpp_mock_dec_packet_buffer_queries (), ==, 1);
  g_assert_cmpuint (mpp_mock_dec_packet_post_send_accesses (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_packet_deinits (), ==, 1);
  g_assert_cmpuint (mpp_mock_dec_wrong_owner_deinits (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_double_deinits (), ==, 0);
  stop_decoder (h);

  h = start_decoder (FALSE);
  mpp_mock_dec_set_next_packet_has_buffer (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  g_assert_cmpuint (mpp_mock_dec_packet_buffer_queries (), ==, 1);
  g_assert_cmpuint (mpp_mock_dec_packet_post_send_accesses (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_packet_deinits (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_wrong_owner_deinits (), ==, 0);
  g_assert_cmpuint (mpp_mock_dec_double_deinits (), ==, 0);

  g_print ("copy packet released once; buffered packet transferred without "
      "post-send access\n");
  stop_decoder (h);
  g_print ("packet ownership before send: OK\n");
}

static void
test_reset_releases_cached_mpp_frame (void)
{
  GstHarness *h = start_decoder (FALSE);
  guint before_reset;

  g_print ("== reset cached-frame cleanup ==\n");

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  g_assert_true (wait_for_frame_deinits (1));
  before_reset = mpp_mock_dec_frame_deinits ();

  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  g_assert_cmpuint (mpp_mock_dec_frame_deinits (), ==, before_reset + 1);

  g_print ("cached MPP frame deinits: %u -> %u on reset\n", before_reset,
      mpp_mock_dec_frame_deinits ());
  stop_decoder (h);
  g_print ("reset cached-frame cleanup: OK\n");
}

static void
test_put_packet_result_drives_fullness (void)
{
  GstHarness *h = start_decoder (FALSE);

  g_print ("== put_packet fullness detection ==\n");

  mpp_mock_dec_set_put_result (3, MPP_OK);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, 4);
  g_assert_true (wait_for_outputs (1));

  g_print ("three MPP_ERR_BUFFER_FULL results retried; accepted on call %u\n",
      mpp_mock_dec_put_calls ());
  stop_decoder (h);

  h = start_decoder (FALSE);
  mpp_mock_dec_set_put_result (0, MPP_NOK);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==,
      GST_FLOW_ERROR);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, 1);

  g_print ("persistent MPP error rejected after %u call\n",
      mpp_mock_dec_put_calls ());
  stop_decoder (h);
  g_print ("put_packet fullness detection: OK\n");
}

static GstFlowReturn
finish_decoder (GstHarness * h)
{
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (h->element);
  GstVideoDecoderClass *klass = GST_VIDEO_DECODER_GET_CLASS (decoder);
  GstFlowReturn ret;

  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  ret = klass->finish (decoder);
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  return ret;
}

static void
test_repeat_preserves_queued_timestamp (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstHarness *rate = gst_harness_new ("videorate");
  GstBuffer *first, *repeat;
  guint i;

  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_plan_output (0, -1, 1);
  mpp_mock_dec_plan_output (1, input_pts (3), 2);
  for (i = 0; i < 2; i++)
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (3 * i)), ==,
        GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (2));
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);

  /* Leave both 30 Hz slots queued until videorate has stamped the repeat. */
  g_object_set (rate->element, "skip-to-first", TRUE, NULL);
  gst_harness_set_src_caps (rate,
      gst_pad_get_current_caps (GST_VIDEO_DECODER_SRC_PAD (h->element)));
  for (i = 0; i < 2; i++) {
    GstBuffer *picture = gst_harness_try_pull (h);

    g_assert_nonnull (picture);
    g_assert_cmpint (gst_harness_push (rate, picture), ==, GST_FLOW_OK);
  }
  first = gst_harness_try_pull (rate);
  repeat = gst_harness_try_pull (rate);
  g_assert_nonnull (first);
  g_assert_nonnull (repeat);
  g_assert_cmpuint (GST_BUFFER_PTS (first), ==, input_pts (0));
  g_assert_cmpuint (GST_BUFFER_PTS (repeat), ==, input_pts (1));
  g_assert_false (GST_BUFFER_FLAG_IS_SET (first, GST_BUFFER_FLAG_GAP));
  g_assert_true (GST_BUFFER_FLAG_IS_SET (repeat, GST_BUFFER_FLAG_GAP));
  g_assert_true (gst_buffer_peek_memory (first, 0) ==
      gst_buffer_peek_memory (repeat, 0));
  gst_buffer_unref (first);
  g_assert_cmpuint (output_identity (repeat), ==, 1);
  gst_buffer_unref (repeat);
  gst_harness_teardown (rate);
  stop_decoder (h);
}

static void
test_video_drain_classifies_put_packet_errors (void)
{
  GstHarness *h;
  guint calls_before;
  gint64 started;

  g_print ("== video drain put-packet error classification ==\n");
  h = start_decoder (FALSE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  calls_before = mpp_mock_dec_put_calls ();
  mpp_mock_dec_set_put_result (3, MPP_OK);
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, calls_before + 4);
  g_print ("drain retried three queue-full results and accepted EOS on call %u\n",
      mpp_mock_dec_put_calls ());
  stop_decoder (h);

  h = start_decoder (FALSE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  calls_before = mpp_mock_dec_put_calls ();
  mpp_mock_dec_set_put_result (0, MPP_NOK);
  started = g_get_monotonic_time ();
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_ERROR);
  g_assert_cmpint (g_get_monotonic_time () - started, <, G_USEC_PER_SEC);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, calls_before + 1);
  g_assert_cmpuint (mpp_mock_dec_reset_calls (), >, 0);
  g_print ("permanent drain error failed after one call and triggered reset\n");
  stop_decoder (h);
}

static void
test_drain_finishes_retained_tail_frame (void)
{
  GstHarness *h = start_decoder (FALSE);
  static const guint8 expected_identity[NORMAL_INPUTS] = {
    0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
  };
  guint delivered = 0;
  guint i;

  g_print ("== drain finishes retained tail frame ==\n");
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);

  for (i = 0; i < NORMAL_INPUTS; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1,
        expected_identity[i]);
    g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
                h264_p_slice, sizeof (h264_p_slice), input_pts (i))), ==,
        GST_FLOW_OK);
  }

  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (NORMAL_INPUTS));
  g_assert_true (wait_for_pending_count (h, 1, ACCOUNTING_TIMEOUT_US));
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  g_assert_true (wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US));

  while (TRUE) {
    GstBuffer *output = gst_harness_try_pull (h);
    guint8 identity;

    if (!output)
      break;
    identity = output_identity (output);
    if (identity) {
      g_assert_cmpuint (delivered, <, NORMAL_INPUTS);
      g_assert_cmpuint (identity, ==, expected_identity[delivered]);
      delivered++;
    }
    gst_buffer_unref (output);
  }
  g_print ("drain delivered %u/%u decoded data frames\n", delivered,
      NORMAL_INPUTS);
  g_assert_cmpuint (delivered, ==, NORMAL_INPUTS);

  stop_decoder (h);
  g_print ("drain delivered all %u decoded frames\n", NORMAL_INPUTS);
}

static void
test_reset_frees_copied_frame_list (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (h->element);
  GstVideoDecoderClass *klass = GST_VIDEO_DECODER_GET_CLASS (decoder);
  guint cycle;

  g_print ("== reset frees copied frame lists ==\n");
  mpp_mock_dec_set_output_paused (TRUE);

  for (cycle = 0; cycle < 4; cycle++) {
    guint frees_before;

    g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
                h264_p_slice, sizeof (h264_p_slice), input_pts (cycle))), ==,
        GST_FLOW_OK);
    g_assert_true (wait_for_pending_count (h, 1, ACCOUNTING_TIMEOUT_US));

    frees_before = mpp_mock_dec_glist_free_calls ();
    mpp_mock_dec_track_glist_frees (TRUE);
    GST_VIDEO_DECODER_STREAM_LOCK (decoder);
    g_assert_true (klass->flush (decoder));
    GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
    mpp_mock_dec_track_glist_frees (FALSE);

    g_assert_cmpuint (mpp_mock_dec_glist_free_calls (), ==, frees_before + 1);
    g_assert_true (wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US));
  }

  stop_decoder (h);
  g_print ("four reset cycles freed one copied GList each\n");
}

static void
test_jpeg_input_timeout_is_retried (void)
{
  GstHarness *h;
  GstBuffer *buffer;

  g_print ("== jpeg input timeout retry ==\n");
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_jpeg_set_input_timeouts (1);

  h = gst_harness_new ("mppjpegdec");
  g_assert_nonnull (h);
  gst_harness_set_src_caps_str (h,
      "image/jpeg,parsed=(boolean)true,width=(int)320,height=(int)240,"
      "framerate=(fraction)30/1");

  buffer = make_input_buffer (0);
  g_assert_cmpint (gst_harness_push (h, buffer), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), ==, 2);

  mpp_mock_dec_disarm ();
  gst_harness_teardown (h);
  reclaim_mock_packets ();
  g_print ("one pinned-MPP MPP_NOK timeout retried; accepted on poll 2\n");
}

static void
test_jpeg_input_poll_and_dequeue_results_are_preserved (void)
{
  GstHarness *h;

  g_print ("== jpeg input poll/dequeue result preservation ==\n");
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_jpeg_set_input_dequeue_timeouts (1);
  h = gst_harness_new ("mppjpegdec");
  g_assert_nonnull (h);
  gst_harness_set_src_caps_str (h, JPEG_CAPS);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_jpeg_input_dequeue_calls (), ==, 2);
  g_print ("dequeue timeout preserved and retried before successful enqueue\n");
  mpp_mock_dec_disarm ();
  gst_harness_teardown (h);
  reclaim_mock_packets ();

  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_jpeg_set_input_poll_result (MPP_ERR_INIT);
  h = gst_harness_new ("mppjpegdec");
  g_assert_nonnull (h);
  gst_harness_set_src_caps_str (h, JPEG_CAPS);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==,
      GST_FLOW_ERROR);
  g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), ==, 1);
  g_assert_cmpuint (mpp_mock_jpeg_input_dequeue_calls (), ==, 0);
  g_print ("MPP_ERR_INIT preserved as GST_FLOW_ERROR without dequeue\n");
  mpp_mock_dec_disarm ();
  gst_harness_teardown (h);
  reclaim_mock_packets ();
}

typedef struct
{
  GstHarness *h;
  GstFlowReturn result;
  gint done;
} DecoderFinishCall;

static gpointer
finish_decoder_thread (gpointer data)
{
  DecoderFinishCall *call = data;

  call->result = finish_decoder (call->h);
  g_atomic_int_set (&call->done, TRUE);
  return NULL;
}

static void
test_video_drain_failure_survives_concurrent_output_completion (void)
{
  DecoderFinishCall call = { 0, };
  GstHarness *h = start_decoder (FALSE);
  GThread *thread;
  gint64 deadline;

  g_print ("== video drain failure versus concurrent output ==\n");
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);
  mpp_mock_dec_plan_output (0, -1, 0x71);
  mpp_mock_dec_plan_output (1, (RK_S64) input_pts (1), 0x72);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_dec_queued (), ==, 2);

  mpp_mock_dec_set_put_result (0, MPP_NOK);
  mpp_mock_dec_pause_next_reset ();
  call.h = h;
  thread = g_thread_new ("video-drain-race", finish_decoder_thread, &call);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!mpp_mock_dec_reset_paused () && g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_true (mpp_mock_dec_reset_paused ());

  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (2));
  mpp_mock_dec_resume_reset ();

  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&call.done) && g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_true (g_atomic_int_get (&call.done));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_ERROR);
  g_print ("drain failure survived two concurrent output completions\n");
  stop_decoder (h);
}

static void
test_jpeg_blocked_drain_is_cancelled_by_flush (void)
{
  DecoderFinishCall call = { 0, };
  GstVideoDecoder *decoder;
  GstVideoDecoderClass *klass;
  GstHarness *h;
  GThread *thread;
  guint enqueues_before;
  gint64 deadline;

  g_print ("== jpeg blocked drain flush cancellation ==\n");
  alarm (5);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  h = gst_harness_new ("mppjpegdec");
  g_assert_nonnull (h);
  gst_harness_set_src_caps_str (h, JPEG_CAPS);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  enqueues_before = mpp_mock_jpeg_input_enqueues ();

  mpp_mock_jpeg_block_input_poll ();
  call.h = h;
  thread = g_thread_new ("jpeg-drain", finish_decoder_thread, &call);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!mpp_mock_jpeg_input_poll_entered () &&
      g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_true (mpp_mock_jpeg_input_poll_entered ());

  decoder = GST_VIDEO_DECODER (h->element);
  klass = GST_VIDEO_DECODER_GET_CLASS (decoder);
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  g_assert_true (klass->flush (decoder));
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);

  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&call.done) && g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_true (g_atomic_int_get (&call.done));
  g_thread_join (thread);
  g_assert_cmpuint (mpp_mock_jpeg_input_enqueues (), ==, enqueues_before);
  alarm (0);
  g_print ("non-draining reset woke blocked JPEG input poll within one second\n");

  mpp_mock_dec_disarm ();
  gst_harness_teardown (h);
  reclaim_mock_packets ();
}

static void
test_jpeg_drain_retries_mpp_nok_until_deadline (void)
{
  GstHarness *h;
  GstBus *bus;
  GstFlowReturn result;
  gint64 elapsed;

  g_print ("== jpeg drain MPP_NOK timeout deadline ==\n");
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  h = gst_harness_new ("mppjpegdec");
  g_assert_nonnull (h);
  bus = watch_errors (h);
  gst_harness_set_src_caps_str (h, JPEG_CAPS);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);

  mpp_mock_jpeg_set_input_timeouts_with_result (100000, MPP_NOK);
  elapsed = g_get_monotonic_time ();
  result = finish_decoder (h);
  elapsed = g_get_monotonic_time () - elapsed;
  g_assert_cmpint (result, ==, GST_FLOW_ERROR);
  g_assert_cmpint (elapsed, >=, 2 * G_USEC_PER_SEC);
  g_assert_cmpint (elapsed, <, 3 * G_USEC_PER_SEC);
  g_assert_cmpuint (take_errors (bus), ==, 1);
  gst_element_set_bus (h->element, NULL);
  gst_object_unref (bus);
  g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), >, 1);
  g_print ("MPP_NOK drain retried %u times for %.1f ms before failure\n",
      mpp_mock_jpeg_input_poll_calls (), elapsed / 1000.0);

  mpp_mock_dec_disarm ();
  gst_harness_teardown (h);
  reclaim_mock_packets ();
}

static void
test_dma_feature_reaches_negotiated_caps (void)
{
  g_print ("== dmabuf caps negotiation ==\n");

  if (!negotiated_caps_have_dmabuf (TRUE))
    g_error ("dma-feature=true did not put memory:DMABuf on the output caps");

  /* Negative control: without the property the feature must stay off, so a
   * gate that unconditionally stamped DMABuf could not pass. */
  if (negotiated_caps_have_dmabuf (FALSE))
    g_error ("dma-feature=false still exposed memory:DMABuf");

  g_print ("dmabuf caps negotiation: OK\n");
}

static void
test_unmatched_pts_pending_list_is_bounded (void)
{
  GstHarness *h = start_decoder (FALSE);
  guint burst_pending;
  guint sequential_pending = 0;
  guint i;
  gboolean constant_search_domain = TRUE;

  g_print ("== stale-PTS orphan accounting ==\n");

  for (i = 0; i < PENDING_INPUTS; i++)
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==,
        GST_FLOW_OK);

  if (!wait_for_outputs (PENDING_INPUTS))
    g_error ("decoder produced %u/%u outputs before the drain timeout",
        mpp_mock_dec_outputs (), PENDING_INPUTS);

  wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US);
  burst_pending = pending_frame_count (h);

  g_print ("burst: %u inputs, %u stale-PTS outputs, %u pending frames\n",
      PENDING_INPUTS, mpp_mock_dec_outputs (), burst_pending);
  stop_decoder (h);

  h = start_decoder (FALSE);
  for (i = 0; i < PENDING_INPUTS; i++) {
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==,
        GST_FLOW_OK);
    g_assert_true (wait_for_outputs (i + 1));
    if (!wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US)) {
      constant_search_domain = FALSE;
      sequential_pending = pending_frame_count (h);
      break;
    }
  }

  g_print ("sequential: %u/%u stale-PTS outputs completed with a one-frame "
      "matching domain; pending=%u\n", mpp_mock_dec_outputs (),
      PENDING_INPUTS, sequential_pending);

  stop_decoder (h);

  if (burst_pending != 0 || !constant_search_domain) {
    g_printerr ("ERROR: stale-PTS outputs left pending frames (burst=%u, "
        "sequential=%u); "
        "each output must consume one oldest pending orphan\n", burst_pending,
        sequential_pending);
    accounting_failures++;
  } else {
    g_print ("stale-PTS orphan accounting: OK\n");
  }
}

static void
run_parameter_set_fixture (const gchar * label, const gchar * caps,
    const guint8 * data, gsize size)
{
  GstHarness *h = start_decoder_with_caps (FALSE, caps);
  guint pending;
  guint i;

  mpp_mock_dec_set_output_suppressed (TRUE);
  for (i = 0; i < HEADER_INPUTS; i++)
    g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (data,
                size, GST_CLOCK_TIME_NONE)), ==, GST_FLOW_OK);

  pending = pending_frame_count (h);
  g_print ("%s: %u accepted, %u outputs, %u pending\n", label,
      mpp_mock_dec_put_calls (), mpp_mock_dec_outputs (), pending);
  stop_decoder (h);

  if (pending != 0) {
    g_printerr ("ERROR: %s retained %u/%u parameter-set frames\n", label,
        pending, HEADER_INPUTS);
    accounting_failures++;
  }
}

static void
test_parameter_set_only_inputs_are_released (void)
{
  g_print ("== codec-aware parameter-set accounting ==\n");
  run_parameter_set_fixture ("H.264 Annex-B SPS/PPS", H264_BYTE_STREAM_CAPS,
      h264_parameter_sets_bytestream,
      sizeof (h264_parameter_sets_bytestream));
  run_parameter_set_fixture ("H.264 AVC SPS/PPS", H264_AVC_CAPS,
      h264_parameter_sets_avc, sizeof (h264_parameter_sets_avc));
  run_parameter_set_fixture ("H.265 Annex-B VPS/SPS/PPS",
      H265_BYTE_STREAM_CAPS, h265_parameter_sets_bytestream,
      sizeof (h265_parameter_sets_bytestream));
  run_parameter_set_fixture ("H.265 hvc1 VPS/SPS/PPS", H265_HVC1_CAPS,
      h265_parameter_sets_hvc1, sizeof (h265_parameter_sets_hvc1));
  g_print ("codec-aware parameter-set accounting: complete\n");
}

static void
test_tiny_invalid_pts_vcl_is_never_header (void)
{
  static const guint8 * const exact_parts[] = {
    h264_idr_slice_1, h264_idr_slice_1, h264_idr_frame,
  };
  static const gsize exact_sizes[] = {
    sizeof (h264_idr_slice_1), sizeof (h264_idr_slice_1),
    sizeof (h264_idr_frame),
  };
  static const guint8 * const above_parts[] = {
    h264_idr_slice_1, h264_idr_slice_2, h264_idr_frame, h264_p_slice,
  };
  static const gsize above_sizes[] = {
    sizeof (h264_idr_slice_1), sizeof (h264_idr_slice_2),
    sizeof (h264_idr_frame), sizeof (h264_p_slice),
  };
  static const guint8 * const mixed_parts[] = {
    h264_parameter_sets_bytestream, h264_idr_frame,
  };
  static const gsize mixed_sizes[] = {
    sizeof (h264_parameter_sets_bytestream), sizeof (h264_idr_frame),
  };
  static const struct {
    const gchar *element;
    const gchar *label;
    const gchar *caps;
  } unsupported[] = {
    { "mppvideodec", "H.263", H263_CAPS },
    { "mppvideodec", "AV1", AV1_CAPS },
    { "mppvideodec", "VP8", VP8_CAPS },
    { "mppvideodec", "VP9", VP9_CAPS },
    { "mppvideodec", "MPEG-4", MPEG4_CAPS },
    { "mppjpegdec", "JPEG", JPEG_CAPS },
  };
  GstHarness *h;
  GstBuffer *buffer;
  guint pending;
  guint i;

  g_print ("== tiny invalid-PTS VCL negative controls ==\n");
  h = start_decoder_with_caps (FALSE, H264_BYTE_STREAM_CAPS);
  mpp_mock_dec_set_output_suppressed (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_idr_frame, sizeof (h264_idr_frame), GST_CLOCK_TIME_NONE)),
      ==, GST_FLOW_OK);
  buffer = make_composite_input_buffer (GST_CLOCK_TIME_NONE, exact_parts,
      exact_sizes, G_N_ELEMENTS (exact_parts));
  g_assert_cmpuint (gst_buffer_get_size (buffer), ==, 128);
  g_assert_cmpint (gst_harness_push (h, buffer), ==, GST_FLOW_OK);
  buffer = make_composite_input_buffer (GST_CLOCK_TIME_NONE, above_parts,
      above_sizes, G_N_ELEMENTS (above_parts));
  g_assert_cmpuint (gst_buffer_get_size (buffer), >, 128);
  g_assert_cmpint (gst_harness_push (h, buffer), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_composite_input_buffer (
              GST_CLOCK_TIME_NONE, mixed_parts, mixed_sizes,
              G_N_ELEMENTS (mixed_parts))), ==, GST_FLOW_OK);
  pending = pending_frame_count (h);
  g_print ("H.264 Annex-B VCL sizes %zu/128/%zu plus mixed AU: pending=%u\n",
      sizeof (h264_idr_frame),
      sizeof (h264_idr_slice_1) + sizeof (h264_idr_slice_2) +
      sizeof (h264_idr_frame) + sizeof (h264_p_slice), pending);
  stop_decoder (h);
  if (pending != 4) {
    g_printerr ("ERROR: H.264 VCL/mixed negatives retained %u/4 frames\n",
        pending);
    accounting_failures++;
  }

  h = start_decoder_with_caps (FALSE, H264_AVC_CAPS);
  mpp_mock_dec_set_output_suppressed (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_idr_frame_avc, sizeof (h264_idr_frame_avc),
              GST_CLOCK_TIME_NONE)), ==, GST_FLOW_OK);
  pending = pending_frame_count (h);
  stop_decoder (h);
  if (pending != 1) {
    g_printerr ("ERROR: AVC VCL negative retained %u/1 frames\n", pending);
    accounting_failures++;
  }

  for (i = 0; i < G_N_ELEMENTS (unsupported); i++) {
    h = start_element_with_caps (unsupported[i].element, unsupported[i].caps);
    mpp_mock_dec_set_output_suppressed (TRUE);
    g_assert_cmpint (gst_harness_push (h,
            make_untimestamped_input_buffer (32)), ==, GST_FLOW_OK);
    pending = pending_frame_count (h);
    g_print ("%s tiny invalid-PTS input: pending=%u\n",
        unsupported[i].label, pending);
    stop_decoder (h);
    if (pending != 1) {
      g_printerr ("ERROR: %s tiny invalid-PTS input retained %u/1 frames\n",
          unsupported[i].label, pending);
      accounting_failures++;
    }
  }

  h = start_decoder_with_caps (FALSE, H264_UNKNOWN_FORMAT_CAPS);
  mpp_mock_dec_set_output_suppressed (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_parameter_sets_bytestream,
              sizeof (h264_parameter_sets_bytestream), GST_CLOCK_TIME_NONE)),
      ==, GST_FLOW_OK);
  pending = pending_frame_count (h);
  stop_decoder (h);
  if (pending != 1) {
    g_printerr ("ERROR: unknown H.264 framing retained %u/1 frames\n",
        pending);
    accounting_failures++;
  }
}

static void
test_untimestamped_vcl_survives_later_match (void)
{
  GstHarness *h = start_decoder (FALSE);
  guint before_match;
  guint after_match;

  g_print ("== untimestamped VCL survives later match ==\n");

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (1));
  g_assert_true (wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US));

  mpp_mock_dec_set_output_suppressed (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_idr_frame, sizeof (h264_idr_frame), GST_CLOCK_TIME_NONE)),
      ==, GST_FLOW_OK);
  before_match = pending_frame_count (h);

  mpp_mock_dec_set_output_suppressed (FALSE);
  mpp_mock_dec_set_output_pts ((RK_S64) input_pts (1));
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_outputs (2));
  wait_for_pending_count (h, 0, ACCOUNTING_TIMEOUT_US);
  after_match = pending_frame_count (h);

  g_print ("untimestamped VCL pending: %u before later match, %u after\n",
      before_match, after_match);
  stop_decoder (h);

  if (before_match != 1 || after_match != 1) {
    g_printerr ("ERROR: later match retired untimestamped VCL (%u -> %u)\n",
        before_match, after_match);
    accounting_failures++;
  } else {
    g_print ("untimestamped VCL survives later match: OK\n");
  }
}

static void
test_ordered_stream_output_identity (void)
{
  GstHarness *h = start_decoder (FALSE);
  static const guint8 expected_identity[NORMAL_INPUTS] = {
    0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
  };
  GList *frames;
  gboolean valid = TRUE;
  guint i;

  g_print ("== eight-frame ordered output identity ==\n");
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);

  for (i = 0; i < NORMAL_INPUTS; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1,
        expected_identity[i]);
    g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
                h264_p_slice, sizeof (h264_p_slice), input_pts (i))), ==,
        GST_FLOW_OK);
  }
  g_assert_cmpuint (mpp_mock_dec_queued (), ==, NORMAL_INPUTS);

  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (NORMAL_INPUTS));
  g_assert_true (wait_for_pending_count (h, 1, ACCOUNTING_TIMEOUT_US));

  if (mpp_mock_dec_outputs () != NORMAL_INPUTS ||
      mpp_mock_dec_accounted_outputs () != NORMAL_INPUTS ||
      mpp_mock_dec_queued () != 0) {
    g_printerr ("ERROR: ordered stream accounting outputs=%u accounted=%u "
        "queued=%u; expected %u/8/0\n", mpp_mock_dec_outputs (),
        mpp_mock_dec_accounted_outputs (), mpp_mock_dec_queued (),
        NORMAL_INPUTS);
    valid = FALSE;
  }

  for (i = 0; i < NORMAL_INPUTS - 1; i++) {
    GstBuffer *output = wait_for_output_buffer (h);
    GstClockTime pts;
    guint8 identity;

    g_assert_nonnull (output);
    pts = GST_BUFFER_PTS (output);
    identity = output_identity (output);
    if (pts != input_pts (i) || identity != expected_identity[i]) {
      g_printerr ("ERROR: ordered output %u got pts=%" G_GUINT64_FORMAT
          " identity=0x%02x; expected pts=%" G_GUINT64_FORMAT
          " identity=0x%02x\n", i, pts, identity, input_pts (i),
          expected_identity[i]);
      valid = FALSE;
    }
    gst_buffer_unref (output);
  }

  {
    GstBuffer *unexpected = gst_harness_try_pull (h);

    if (unexpected) {
      g_printerr ("ERROR: ordered stream delivered an unexpected eighth "
          "downstream buffer with identity=0x%02x\n",
          output_identity (unexpected));
      gst_buffer_unref (unexpected);
      valid = FALSE;
    }
  }

  frames = gst_video_decoder_get_frames (GST_VIDEO_DECODER (h->element));
  if (g_list_length (frames) != 1) {
    g_printerr ("ERROR: ordered retained-tail accounting has %u frames; "
        "expected 1\n", g_list_length (frames));
    valid = FALSE;
  } else {
    GstVideoCodecFrame *tail = frames->data;
    guint8 identity = tail->output_buffer ?
        output_identity (tail->output_buffer) : 0;

    if (tail->system_frame_number != NORMAL_INPUTS - 1 ||
        tail->pts != input_pts (NORMAL_INPUTS - 1) ||
        identity != expected_identity[NORMAL_INPUTS - 1]) {
      g_printerr ("ERROR: ordered retained tail frame=%d pts=%"
          G_GUINT64_FORMAT " identity=0x%02x; expected frame=7 pts=%"
          G_GUINT64_FORMAT " identity=0x58\n", tail->system_frame_number,
          tail->pts, identity, input_pts (NORMAL_INPUTS - 1));
      valid = FALSE;
    }
    g_print ("ordered retained tail: frame=%d pts=%" G_GUINT64_FORMAT
        " identity=0x%02x (deferred by one-frame output queue)\n",
        tail->system_frame_number, tail->pts, identity);
  }
  g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);

  stop_decoder (h);
  if (!valid)
    accounting_failures++;
  else
    g_print ("eight-frame ordered output identity: OK\n");
}

static void
test_missing_mpp_pts_keeps_picture_order (gboolean burst)
{
  GstHarness *h = start_decoder_with_caps (FALSE, H265_BYTE_STREAM_CAPS);
  const gchar *scenario = burst ? "startup burst" : "untimestamped stream";
  guint count = burst ? 3 : 4;
  guint i;

  g_print ("== %s ==\n", scenario);
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (burst);
  for (i = 0; i < count; i++) {
    /* Until the first picture, even timestamped inputs go to MPP with -1. */
    mpp_mock_dec_plan_output (i, -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, burst ? make_input_buffer (i) :
            make_untimestamped_input_buffer (64)), ==, GST_FLOW_OK);
    if (!burst)
      g_assert_true (wait_for_accounted_outputs (i + 1));
  }
  if (burst) {
    g_assert_cmpuint (mpp_mock_dec_queued (), ==, count);
    mpp_mock_dec_set_output_paused (FALSE);
    g_assert_true (wait_for_accounted_outputs (count));
  }

  for (i = 0; i < count; i++) {
    GstBuffer *output;

    if (i == count - 1) {
      g_assert_null (gst_harness_try_pull (h));
      g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
    }
    output = gst_harness_try_pull (h);
    g_assert_nonnull (output);
    if (output_identity (output) != i + 1 ||
        (burst && GST_BUFFER_PTS (output) != input_pts (i))) {
      g_printerr ("ERROR: %s expected picture %u, got %u (pts=%"
          G_GUINT64_FORMAT ")\n", scenario, i + 1, output_identity (output),
          GST_BUFFER_PTS (output));
      accounting_failures++;
    }
    gst_buffer_unref (output);
  }
  g_assert_null (gst_harness_try_pull (h));
  stop_decoder (h);
}

static void
test_reordered_mixed_pts_output_identity (void)
{
  GstHarness *h = start_decoder (FALSE);
  static const GstClockTime expected_pts[] = {
    10 * GST_SECOND,
    10 * GST_SECOND + GST_SECOND / 30,
    10 * GST_SECOND + 2 * (GST_SECOND / 30),
  };
  static const guint8 expected_identity[] = { 0x10, 0x40, 0x20 };
  GList *frames;
  GstBuffer *invalid_input;
  gboolean valid = TRUE;
  guint i;

  g_print ("== reordered mixed-PTS output identity ==\n");
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_plan_output (0, -1, 0x10);

  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_idr_frame, sizeof (h264_idr_frame), 10 * GST_SECOND)),
      ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));

  mpp_mock_dec_set_output_paused (TRUE);
  mpp_mock_dec_plan_output (1,
      (RK_S64)(10 * GST_SECOND + GST_SECOND / 30), 0x40);
  mpp_mock_dec_plan_output (2, -1, 0x20);
  mpp_mock_dec_plan_output (3,
      (RK_S64)(10 * GST_SECOND + 2 * (GST_SECOND / 30)), 0x30);

  invalid_input = make_fixture_input_buffer (h264_p_slice,
      sizeof (h264_p_slice), GST_CLOCK_TIME_NONE);
  g_assert_false (GST_BUFFER_PTS_IS_VALID (invalid_input));
  g_assert_cmpint (gst_harness_push (h, invalid_input), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_idr_frame, sizeof (h264_idr_frame),
              10 * GST_SECOND + 2 * (GST_SECOND / 30))), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_p_slice, sizeof (h264_p_slice),
              10 * GST_SECOND + GST_SECOND / 30)), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_dec_queued (), ==, 3);

  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (4));

  for (i = 0; i < G_N_ELEMENTS (expected_pts); i++) {
    GstBuffer *output;
    GstClockTime pts;
    guint8 identity;

    output = wait_for_output_buffer (h);
    g_assert_nonnull (output);
    pts = GST_BUFFER_PTS (output);
    identity = output_identity (output);
    if (pts != expected_pts[i] || identity != expected_identity[i]) {
      g_printerr ("ERROR: output %u got pts=%" G_GUINT64_FORMAT
          " identity=0x%02x; expected pts=%" G_GUINT64_FORMAT
          " identity=0x%02x\n", i, pts, identity, expected_pts[i],
          expected_identity[i]);
      valid = FALSE;
    }
    gst_buffer_unref (output);
  }

  frames = gst_video_decoder_get_frames (GST_VIDEO_DECODER (h->element));
  if (g_list_length (frames) != 1) {
    g_printerr ("ERROR: retained-tail accounting has %u frames; expected 1\n",
        g_list_length (frames));
    valid = FALSE;
  } else {
    GstVideoCodecFrame *tail = frames->data;
    guint8 identity = tail->output_buffer ?
        output_identity (tail->output_buffer) : 0;

    if (tail->system_frame_number != 2 ||
        tail->pts != 10 * GST_SECOND + 2 * (GST_SECOND / 30) ||
        identity != 0x30) {
      g_printerr ("ERROR: retained tail frame=%d pts=%" G_GUINT64_FORMAT
          " identity=0x%02x; expected frame=2 identity=0x30\n",
          tail->system_frame_number, tail->pts, identity);
      valid = FALSE;
    }
    g_print ("retained tail: frame=%d pts=%" G_GUINT64_FORMAT
        " identity=0x%02x (deferred by one-frame output queue)\n",
        tail->system_frame_number, tail->pts, identity);
  }
  g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);

  g_print ("mixed invalid-PTS input delivered as identity=0x20 with "
      "decoder-derived pts=%" G_GUINT64_FORMAT "\n", expected_pts[2]);

  stop_decoder (h);
  if (!valid)
    accounting_failures++;
  else
    g_print ("reordered mixed-PTS output identity: OK\n");
}

static GstHarness *
start_labelled_decoder (const gchar * label, MppFrameColorRange range,
    const gchar * format, gboolean scale)
{
  GstHarness *h = gst_harness_new ("mppvideodec");
  GstCaps *caps = gst_caps_from_string (SINK_CAPS_STR);

  g_assert_nonnull (h);
  gst_util_set_object_arg (G_OBJECT (h->element), "format", format);
  if (scale)
    g_object_set (h->element, "width", DEC_WIDTH / 2, "height", DEC_HEIGHT / 2,
        NULL);
  if (label)
    gst_caps_set_simple (caps, "colorimetry", G_TYPE_STRING, label, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_dec_set_color_range (range);
  mpp_mock_dec_set_output_buffers (TRUE);
  gst_harness_set_src_caps (h, caps);
  return h;
}

/* The label on the output caps, and the range an element downstream reads. */
static gchar *
decoded_label (GstHarness * h, guint frame, GstVideoColorRange * range)
{
  GstVideoInfo info;
  GstCaps *caps;
  gchar *label;

  mpp_mock_dec_plan_output (frame, (RK_S64) input_pts (frame), frame + 1);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (frame)), ==,
      GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (frame + 1));
  caps = gst_pad_get_current_caps (GST_VIDEO_DECODER_SRC_PAD (h->element));
  g_assert_nonnull (caps);
  g_assert_true (gst_video_info_from_caps (&info, caps));
  *range = GST_VIDEO_INFO_COLORIMETRY (&info).range;
  label = g_strdup (gst_structure_get_string (gst_caps_get_structure (caps, 0),
          "colorimetry"));
  gst_caps_unref (caps);
  return label;
}

static void
test_missing_range_comes_from_the_decoded_frame (void)
{
  /* range:matrix:transfer:primaries, 0 is unknown. A label without a matrix
   * is read as the default one, which is limited range and, at this height,
   * matrix 4. */
  static const struct
  {
    const gchar *label;
    MppFrameColorRange frame;
    const gchar *expected;
    GstVideoColorRange read;
  } cases[] = {
    {"0:3:5:0", MPP_FRAME_RANGE_JPEG, "1:3:5:0", GST_VIDEO_COLOR_RANGE_0_255},
    {"0:3:5:0", MPP_FRAME_RANGE_MPEG, "2:3:5:0", GST_VIDEO_COLOR_RANGE_16_235},
    {"0:3:5:0", MPP_FRAME_RANGE_UNSPECIFIED, "0:3:5:0",
        GST_VIDEO_COLOR_RANGE_UNKNOWN},
    {"0:0:5:1", MPP_FRAME_RANGE_JPEG, "1:4:5:1", GST_VIDEO_COLOR_RANGE_0_255},
    {NULL, MPP_FRAME_RANGE_JPEG, "1:4:0:0", GST_VIDEO_COLOR_RANGE_0_255},
    /* Nothing to gain from a guessed matrix: these already read as limited. */
    {"0:0:5:1", MPP_FRAME_RANGE_MPEG, "0:0:5:1", GST_VIDEO_COLOR_RANGE_16_235},
    {NULL, MPP_FRAME_RANGE_MPEG, NULL, GST_VIDEO_COLOR_RANGE_16_235},
    /* A label that names its range is kept. */
    {"bt709", MPP_FRAME_RANGE_JPEG, "bt709", GST_VIDEO_COLOR_RANGE_16_235},
    {"1:3:5:1", MPP_FRAME_RANGE_MPEG, "1:3:5:1", GST_VIDEO_COLOR_RANGE_0_255},
  };
  GstVideoColorRange range;
  GstHarness *h;
  gchar *label;
  guint i;

  g_print ("== missing colour range ==\n");
  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    h = start_labelled_decoder (cases[i].label, cases[i].frame, "NV12", FALSE);
    label = decoded_label (h, 0, &range);
    g_print ("label %s, frame range %d -> label %s, read as %d\n",
        GST_STR_NULL (cases[i].label), cases[i].frame, GST_STR_NULL (label),
        range);
    g_assert_cmpstr (label, ==, cases[i].expected);
    g_assert_cmpint (range, ==, cases[i].read);
    g_free (label);
    stop_decoder (h);
  }

  /* A publisher can come back with the other range and the same size and
   * label, so the input caps do not change. */
  h = start_labelled_decoder ("0:3:5:0", MPP_FRAME_RANGE_MPEG, "NV12", FALSE);
  label = decoded_label (h, 0, &range);
  g_assert_cmpstr (label, ==, "2:3:5:0");
  g_free (label);
  mpp_mock_dec_set_color_range (MPP_FRAME_RANGE_JPEG);
  label = decoded_label (h, 1, &range);
  g_assert_cmpstr (label, ==, "1:3:5:0");
  g_free (label);
  stop_decoder (h);

  /* The frame's range describes its YUV samples, not an RGB conversion. */
  h = start_labelled_decoder ("0:3:5:0", MPP_FRAME_RANGE_MPEG, "BGRA8888",
      FALSE);
  label = decoded_label (h, 0, &range);
  g_assert_cmpstr (label, ==, "0:1:5:0");
  g_free (label);
  stop_decoder (h);
  g_print ("missing colour range: OK\n");
}

#define SWITCH_FRAMES 5

typedef struct
{
  GstClockTime pts;
  gchar *label;
  gint caps_width, caps_height;
  guint width, height;
  guint decoded;                /* pictures MPP had returned by then */
} DeliveredPicture;

/* Current caps at this point are the ones downstream applies to the buffer. */
static GstPadProbeReturn
record_picture (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  DeliveredPicture *picture = g_new0 (DeliveredPicture, 1);
  GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER (info);
  GstVideoMeta *meta = gst_buffer_get_video_meta (buffer);
  GstCaps *caps = gst_pad_get_current_caps (pad);
  GstStructure *structure;

  g_assert_nonnull (meta);
  g_assert_nonnull (caps);
  structure = gst_caps_get_structure (caps, 0);
  picture->pts = GST_BUFFER_PTS (buffer);
  picture->label =
      g_strdup (gst_structure_get_string (structure, "colorimetry"));
  g_assert_true (gst_structure_get_int (structure, "width",
          &picture->caps_width));
  g_assert_true (gst_structure_get_int (structure, "height",
          &picture->caps_height));
  picture->width = meta->width;
  picture->height = meta->height;
  picture->decoded = mpp_mock_dec_outputs ();
  gst_caps_unref (caps);
  g_async_queue_push (user_data, picture);
  return GST_PAD_PROBE_OK;
}

static void
check_every_picture_keeps_its_label (gboolean convert)
{
  /* No case changes the input caps, so only the pictures show the switch. */
  static const struct
  {
    const gchar *label;
    MppFrameColorRange frames[SWITCH_FRAMES];
    const gchar *expected[SWITCH_FRAMES];
  } cases[] = {
    {"0:3:5:0",
          {MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_JPEG, MPP_FRAME_RANGE_JPEG,
            MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_MPEG},
        {"2:3:5:0", "1:3:5:0", "1:3:5:0", "2:3:5:0", "2:3:5:0"}},
    {"0:3:5:0",
          {MPP_FRAME_RANGE_JPEG, MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_MPEG,
            MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_JPEG},
        {"1:3:5:0", "2:3:5:0", "2:3:5:0", "2:3:5:0", "1:3:5:0"}},
    /* Without a matrix, limited range is what no label already means. */
    {NULL,
          {MPP_FRAME_RANGE_JPEG, MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_JPEG,
            MPP_FRAME_RANGE_JPEG, MPP_FRAME_RANGE_MPEG},
        {"1:4:0:0", NULL, "1:4:0:0", "1:4:0:0", NULL}},
    /* A label that names its range is kept. */
    {"bt709",
          {MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_JPEG, MPP_FRAME_RANGE_JPEG,
            MPP_FRAME_RANGE_MPEG, MPP_FRAME_RANGE_JPEG},
        {"bt709", "bt709", "bt709", "bt709", "bt709"}},
  };
  guint wrong = 0;
  guint i, j;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GAsyncQueue *delivered = g_async_queue_new ();
    GstHarness *h = start_labelled_decoder (cases[i].label, cases[i].frames[0],
        "NV12", convert);

    gst_pad_add_probe (GST_VIDEO_DECODER_SRC_PAD (h->element),
        GST_PAD_PROBE_TYPE_BUFFER, record_picture, delivered, NULL);

    for (j = 0; j < SWITCH_FRAMES; j++) {
      mpp_mock_dec_set_color_range (cases[i].frames[j]);
      mpp_mock_dec_plan_output (j, j ? (RK_S64) input_pts (j) : -1, j + 1);
      g_assert_cmpint (gst_harness_push (h, make_input_buffer (j)), ==,
          GST_FLOW_OK);
      g_assert_true (wait_for_accounted_outputs (j + 1));
      /* MPP may still read the newest picture, so it is held back unless it
       * was copied. A switch must not let it out early. */
      g_assert_cmpint (g_async_queue_length (delivered), ==,
          convert ? j + 1 : j);
    }
    g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
    g_assert_cmpint (g_async_queue_length (delivered), ==, SWITCH_FRAMES);

    for (j = 0; j < SWITCH_FRAMES; j++) {
      DeliveredPicture *picture = g_async_queue_pop (delivered);

      g_assert_cmpuint (picture->pts, ==, input_pts (j));
      if (g_strcmp0 (picture->label, cases[i].expected[j])) {
        g_printerr ("ERROR: %s picture %u of input label %s is labelled %s; "
            "expected %s\n", convert ? "converted" : "direct", j,
            GST_STR_NULL (cases[i].label), GST_STR_NULL (picture->label),
            GST_STR_NULL (cases[i].expected[j]));
        wrong++;
      }
      g_free (picture->label);
      g_free (picture);
    }
    stop_decoder (h);
    g_async_queue_unref (delivered);
  }
  g_assert_cmpuint (wrong, ==, 0);
}

static void
test_range_switch_keeps_the_held_picture_label (void)
{
  g_print ("== range switch, direct output ==\n");
  check_every_picture_keeps_its_label (FALSE);
  g_print ("range switch, direct output: OK\n");
}

#define NO_BROKEN_PICTURE SWITCH_FRAMES

/* The camera sends one picture in its old size and then changes. The input caps
 * do not follow, because a parser keeps the size its own input caps name. */
static void
check_every_picture_keeps_its_size (gboolean fixed_output, guint broken)
{
  static const guint divisor[SWITCH_FRAMES] = { 1, 2, 2, 1, 1 };
  GAsyncQueue *delivered = g_async_queue_new ();
  GstHarness *h = gst_harness_new ("mppvideodec");
  guint wrong = 0;
  guint i;

  g_assert_nonnull (h);
  if (fixed_output)
    g_object_set (h->element, "width", DEC_WIDTH, "height", DEC_HEIGHT, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  gst_harness_set_src_caps_str (h, SINK_CAPS_STR);
  gst_pad_add_probe (GST_VIDEO_DECODER_SRC_PAD (h->element),
      GST_PAD_PROBE_TYPE_BUFFER, record_picture, delivered, NULL);

  for (i = 0; i < SWITCH_FRAMES; i++) {
    /* A picture without a buffer takes the path of one MPP marks as broken. */
    mpp_mock_dec_set_output_buffers (i != broken);
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    if (i && divisor[i] != divisor[i - 1])
      mpp_mock_dec_plan_size (i, DEC_WIDTH / divisor[i],
          DEC_HEIGHT / divisor[i]);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==,
        GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (i + 1));
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);

  for (i = 0; i < SWITCH_FRAMES; i++) {
    guint shown = fixed_output ? 1 : divisor[i];
    /* MPP may read the newest picture for the next one, also across a size
     * change (VP9), so only a scaled copy can leave before that one is out. */
    guint decoded = MIN (fixed_output && i ? i + 1 : i + 2, SWITCH_FRAMES);
    DeliveredPicture *picture;

    if (i == broken)
      continue;
    picture = g_async_queue_try_pop (delivered);
    g_assert_nonnull (picture);
    if (picture->pts != input_pts (i) ||
        picture->width != DEC_WIDTH / shown ||
        picture->height != DEC_HEIGHT / shown ||
        picture->caps_width != (gint) picture->width ||
        picture->caps_height != (gint) picture->height ||
        picture->decoded < decoded) {
      g_printerr ("ERROR: %s picture %u: pts=%" G_GUINT64_FORMAT
          " %ux%u under %dx%d caps after %u decoded; expected pts=%"
          G_GUINT64_FORMAT " %ux%u after %u\n",
          fixed_output ? "fixed-size" : "direct", i, picture->pts,
          picture->width, picture->height, picture->caps_width,
          picture->caps_height, picture->decoded, input_pts (i),
          DEC_WIDTH / shown, DEC_HEIGHT / shown, decoded);
      wrong++;
    }
    g_free (picture->label);
    g_free (picture);
  }
  g_assert_cmpint (g_async_queue_length (delivered), ==, 0);
  stop_decoder (h);
  g_async_queue_unref (delivered);
  g_assert_cmpuint (wrong, ==, 0);
}

static void
test_size_switch_keeps_the_held_picture_size (void)
{
  g_print ("== size switch, direct output ==\n");
  check_every_picture_keeps_its_size (FALSE, NO_BROKEN_PICTURE);
  g_print ("size switch, direct output: OK\n");
}

static void
test_size_switch_survives_a_broken_first_picture (void)
{
  g_print ("== size switch, broken first picture ==\n");
  check_every_picture_keeps_its_size (FALSE, 1);
  g_print ("size switch, broken first picture: OK\n");
}

static GstFlowReturn
refuse_picture (GstPad * pad, GstObject * parent, GstBuffer * buffer)
{
  (void) pad;
  (void) parent;
  gst_buffer_unref (buffer);
  return GST_FLOW_ERROR;
}

static void
count_freed_frame (gpointer user_data)
{
  g_atomic_int_inc ((gint *) user_data);
}

static void
test_refused_picture_at_range_switch_is_released (void)
{
  GstHarness *h = start_labelled_decoder ("0:3:5:0", MPP_FRAME_RANGE_MPEG,
      "NV12", FALSE);
  gint freed = 0;
  guint i;

  g_print ("== refused picture at a range switch ==\n");
  gst_pad_set_chain_function (h->sinkpad, refuse_picture);
  for (i = 0; i < 2; i++) {
    GList *frames;

    mpp_mock_dec_set_output_paused (TRUE);
    mpp_mock_dec_set_color_range (i ? MPP_FRAME_RANGE_JPEG :
        MPP_FRAME_RANGE_MPEG);
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==,
        GST_FLOW_OK);
    frames = gst_video_decoder_get_frames (GST_VIDEO_DECODER (h->element));
    g_assert_cmpuint (g_list_length (frames), ==, i + 1);
    gst_video_codec_frame_set_user_data (g_list_last (frames)->data, &freed,
        count_freed_frame);
    g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);
    mpp_mock_dec_set_output_paused (FALSE);
    g_assert_true (wait_for_accounted_outputs (i + 1));
  }
  stop_decoder (h);
  g_assert_cmpint (g_atomic_int_get (&freed), ==, 2);
  g_print ("refused picture at a range switch: OK\n");
}

#ifdef HAVE_RGA
static void
check_hd_round_trip (gboolean fixed)
{
  GstHarness *h = gst_harness_new ("mppvideodec");
  GAsyncQueue *pictures = g_async_queue_new ();
  guint i;

  if (fixed)
    g_object_set (h->element, "width", 1920, "height", 1080, NULL);
  mpp_mock_dec_arm (1920, 1080);
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_rga_set_enabled (TRUE);
  gst_harness_set_src_caps_str (h, "video/x-h264,parsed=true,"
      "stream-format=byte-stream,alignment=au,width=1920,height=1080,framerate=30/1");
  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER, record_picture,
      pictures, NULL);
  mpp_mock_dec_plan_size (1, 1280, 720);
  mpp_mock_dec_plan_size (2, 1920, 1080);
  for (i = 0; i < 3; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (i + 1));
    /* Only the scaled middle picture may leave without the next picture. */
    g_assert_cmpint (g_async_queue_length (pictures), ==, fixed && i == 1 ? 2 : i);
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < 3; i++) {
    DeliveredPicture *picture = g_async_queue_try_pop (pictures);
    GstBuffer *out = gst_harness_try_pull (h);
    gboolean scaled = fixed && i == 1;

    g_assert_nonnull (picture);
    g_assert_nonnull (out);
    if (!scaled)
      g_assert_cmpuint (output_identity (out), ==, i + 1);
    g_assert_cmpuint (picture->pts, ==, input_pts (i));
    g_assert_cmpuint (picture->width, ==, !fixed && i == 1 ? 1280 : 1920);
    g_assert_cmpuint (picture->height, ==, !fixed && i == 1 ? 720 : 1080);
    g_assert_cmpint (picture->caps_width, ==, (gint) picture->width);
    g_assert_cmpint (picture->caps_height, ==, (gint) picture->height);
    gst_buffer_unref (out);
    g_free (picture->label);
    g_free (picture);
  }
  g_assert_null (gst_harness_try_pull (h));
  g_assert_cmpint (g_async_queue_length (pictures), ==, 0);
  stop_decoder (h);
  g_async_queue_unref (pictures);
  mpp_mock_rga_set_enabled (FALSE);
}

static void
test_range_switch_reaches_converted_output (void)
{
  g_print ("== range switch, converted output ==\n");
  mpp_mock_rga_set_enabled (TRUE);
  check_every_picture_keeps_its_label (TRUE);
  mpp_mock_rga_set_enabled (FALSE);
  g_print ("range switch, converted output: OK\n");
}

static void
test_size_switch_to_scaled_output_keeps_the_order (void)
{
  g_print ("== size switch, fixed output size ==\n");
  mpp_mock_rga_set_enabled (TRUE);
  check_every_picture_keeps_its_size (TRUE, NO_BROKEN_PICTURE);
  mpp_mock_rga_set_enabled (FALSE);
  g_print ("size switch, fixed output size: OK\n");
}
#endif

static gpointer
push_thread (gpointer data)
{
  DecoderFinishCall *call = data;
  call->result = gst_harness_push (call->h, make_input_buffer (2));
  g_atomic_int_set (&call->done, TRUE);
  return NULL;
}

static gboolean
completed (DecoderFinishCall * call, gint64 limit)
{
  gint64 until = g_get_monotonic_time () + limit;
  while (!g_atomic_int_get (&call->done) && g_get_monotonic_time () < until)
    g_usleep (1000);
  return g_atomic_int_get (&call->done);
}

static void
wait_for_put (guint previous)
{
  gint64 until = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (mpp_mock_dec_put_calls () <= previous && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), >, previous);
}

static GstPadProbeReturn
block_picture (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  gint *blocked = data;
  gint64 until = g_get_monotonic_time () + 8 * G_USEC_PER_SEC;
  (void) pad;
  (void) info;
  g_atomic_int_set (blocked, TRUE);
  while (g_atomic_int_get (blocked) && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_false (g_atomic_int_get (blocked));
  return GST_PAD_PROBE_REMOVE;
}

static void
check_push_pause (gboolean drain)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  gint blocked = FALSE;
  GThread *thread;
  gint64 until;
  guint i;

  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);
  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER, block_picture,
      &blocked, NULL);
  for (i = 0; i < 2; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
  }
  if (!drain) {
    mpp_mock_dec_plan_output (2, input_pts (2), 3);
    mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  }
  thread = g_thread_new ("paused", drain ? finish_decoder_thread : push_thread,
      &call);
  wait_for_put (2);
  mpp_mock_dec_set_output_paused (FALSE);
  until = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&blocked) && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_true (g_atomic_int_get (&blocked));
  g_assert_false (completed (&call, 5 * G_USEC_PER_SEC));
  mpp_mock_dec_set_put_result (0, MPP_OK);
  g_atomic_int_set (&blocked, FALSE);
  g_assert_true (completed (&call, G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_OK);
  if (!drain)
    g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < (drain ? 2 : 3); i++) {
    GstBuffer *out = gst_harness_try_pull (h);
    g_assert_nonnull (out);
    g_assert_cmpuint (output_identity (out), ==, i + 1);
    gst_buffer_unref (out);
  }
  g_assert_null (gst_harness_try_pull (h));
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
}

static gpointer
start_flush_thread (gpointer data)
{
  g_assert_true (gst_pad_send_event (data, gst_event_new_flush_start ()));
  return NULL;
}

static GstPadProbeReturn
flush_after_admission (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  gboolean *entered = data;

  (void) info;
  /* The item passed the pad's flushing check, but not the decoder's. */
  g_thread_join (g_thread_new ("flush-start", start_flush_thread, pad));
  *entered = TRUE;
  return GST_PAD_PROBE_REMOVE;
}

/* The public event call returns a boolean, not finish's flow result. */
static GstFlowReturn (*video_finish) (GstVideoDecoder *);
static GstFlowReturn finish_result;

static GstFlowReturn
record_finish (GstVideoDecoder * decoder)
{
  finish_result = video_finish (decoder);
  return finish_result;
}

static void
check_flush_after_admission (void)
{
  static const gchar *names[] = { "EOS", "caps", "buffer" };
  guint i, failures = 0;

  for (i = 0; i < G_N_ELEMENTS (names); i++) {
    GstHarness *h = start_decoder (FALSE);
    GstPad *sink = GST_VIDEO_DECODER_SINK_PAD (h->element);
    GstBus *bus = gst_bus_new ();
    GstMessage *error;
    GstFlowReturn result;
    gboolean entered = FALSE;
    gint64 start, elapsed;
    guint calls;

    gst_element_set_bus (h->element, bus);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (1));
    calls = mpp_mock_dec_put_calls ();
    mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
    gst_pad_add_probe (sink, i == 2 ? GST_PAD_PROBE_TYPE_BUFFER :
        GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, flush_after_admission, &entered, NULL);
    start = g_get_monotonic_time ();
    if (i == 0) {
      GstVideoDecoderClass *klass = GST_VIDEO_DECODER_GET_CLASS (h->element);

      video_finish = klass->finish;
      finish_result = GST_FLOW_OK;
      klass->finish = record_finish;
      gst_pad_send_event (sink, gst_event_new_eos ());
      klass->finish = video_finish;
      result = finish_result;
    } else if (i == 1) {
      GstCaps *caps = gst_caps_from_string (SINK_CAPS_STR);

      gst_caps_set_simple (caps, "width", G_TYPE_INT, 640, NULL);
      result = gst_pad_send_event (sink, gst_event_new_caps (caps)) ?
          GST_FLOW_OK : GST_FLOW_NOT_NEGOTIATED;
      gst_caps_unref (caps);
    } else {
      result = gst_harness_push (h, make_input_buffer (1));
    }
    elapsed = g_get_monotonic_time () - start;
    g_assert_true (entered);
    calls = mpp_mock_dec_put_calls () - calls;
    error = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
    g_print ("%s admission: %s after %" G_GINT64_FORMAT " us, %u puts, error=%d\n",
        names[i], gst_flow_get_name (result), elapsed, calls, error != NULL);
    if (result != (i == 1 ? GST_FLOW_NOT_NEGOTIATED : GST_FLOW_FLUSHING) ||
        elapsed >= G_USEC_PER_SEC || calls || error)
      failures++;
    gst_clear_message (&error);
    g_assert_true (gst_pad_send_event (sink, gst_event_new_flush_stop (TRUE)));
    gst_element_set_bus (h->element, NULL);
    gst_object_unref (bus);
    stop_decoder (h);
  }
  g_assert_cmpuint (failures, ==, 0);
}

static void
check_poll_during_flush (GstHarness * h)
{
  GstMppDecClass *klass = (GstMppDecClass *) G_OBJECT_GET_CLASS (h->element);
  GstBus *bus = gst_bus_new ();

  /* No competing output task: the poll snapshots the already active flush. */
  gst_element_set_bus (h->element, bus);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
  mpp_mock_dec_set_next_output_result (MPP_ERR_INIT);
  g_assert_null (klass->poll_mpp_frame (GST_VIDEO_DECODER (h->element), 0));
  g_assert_null (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR));
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  gst_element_set_bus (h->element, NULL);
  gst_object_unref (bus);
  stop_decoder (h);
}

static gboolean (*video_shutdown) (GstVideoDecoder *, gboolean, GstFlowReturn *);

static gboolean
flush_before_shutdown (GstVideoDecoder * decoder, gboolean drain,
    GstFlowReturn * result)
{
  g_assert_true (drain);
  g_assert_true (gst_pad_send_event (decoder->sinkpad, gst_event_new_flush_start ()));
  return video_shutdown (decoder, drain, result);
}

static void
check_flush_at_shutdown_handoff (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstMppDecClass *klass = (GstMppDecClass *) G_OBJECT_GET_CLASS (h->element);
  GstFlowReturn result;
  gint64 start;
  guint calls;

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  calls = mpp_mock_dec_put_calls ();
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  /* Inject a real flush after stop_task drops the stream lock but before
   * the subclass can attempt its first EOS submission. */
  video_shutdown = klass->shutdown;
  klass->shutdown = flush_before_shutdown;
  start = g_get_monotonic_time ();
  result = finish_decoder (h);
  klass->shutdown = video_shutdown;
  g_print ("flush at shutdown handoff: %s in %" G_GINT64_FORMAT " us\n",
      gst_flow_get_name (result), g_get_monotonic_time () - start);
  g_assert_cmpint (result, ==, GST_FLOW_FLUSHING);
  g_assert_cmpint (g_get_monotonic_time () - start, <, G_USEC_PER_SEC);
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, calls);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  stop_decoder (h);
}

static void
check_drain_wait (GstHarness * h, gboolean cancel)
{
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  gint64 start;

  mpp_mock_dec_swallow_eos (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  start = g_get_monotonic_time ();
  thread = g_thread_new ("draining", finish_decoder_thread, &call);
  while (!mpp_mock_dec_accepted_eos () &&
      g_get_monotonic_time () - start < G_USEC_PER_SEC)
    g_usleep (1000);
  g_assert_cmpuint (mpp_mock_dec_accepted_eos (), ==, 1);
  if (cancel)
    g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
  g_assert_true (completed (&call, (cancel ? 1 : 3) * G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, cancel ? GST_FLOW_FLUSHING : GST_FLOW_ERROR);
  if (cancel)
    g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  else
    g_assert_cmpint (g_get_monotonic_time () - start, >=, 2 * G_USEC_PER_SEC);
  g_assert_cmpint (gst_pad_get_task_state (GST_VIDEO_DECODER_SRC_PAD (h->element)),
      ==, GST_TASK_STOPPED);
  g_assert_cmpuint (take_errors (bus), ==, cancel ? 0 : 1);
  stop_watched_decoder (h, bus);
}

static void
check_input_waits (void)
{
  GstHarness *h = start_decoder (FALSE);
  guint i;

  for (i = 0; i < 4; i++) {
    DecoderFinishCall call = { .h = h };
    guint before = mpp_mock_dec_put_calls ();
    gint64 start = g_get_monotonic_time ();
    GThread *thread;

    mpp_mock_dec_set_put_result (0, i == 2 ? MPP_ERR_TIMEOUT : MPP_ERR_BUFFER_FULL);
    thread = g_thread_new ("input", push_thread, &call);
    wait_for_put (before);
    if (!i) {
      g_assert_true (completed (&call, 3 * G_USEC_PER_SEC));
      g_assert_cmpint (g_get_monotonic_time () - start, >=, 2 * G_USEC_PER_SEC);
      g_assert_cmpint (call.result, ==, GST_FLOW_ERROR);
      g_thread_join (thread);
      stop_decoder (h);
      h = start_decoder (FALSE);
      continue;
    }
    if (i < 3) {
      GstSegment segment;
      g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
      g_assert_true (completed (&call, G_USEC_PER_SEC));
      g_assert_cmpint (call.result, ==, GST_FLOW_FLUSHING);
      g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
      gst_segment_init (&segment, GST_FORMAT_TIME);
      g_assert_true (gst_harness_push_event (h, gst_event_new_segment (&segment)));
    } else {
      g_assert_false (completed (&call, G_USEC_PER_SEC));
      mpp_mock_dec_set_put_result (0, MPP_OK);
      g_assert_true (completed (&call, G_USEC_PER_SEC));
      g_assert_cmpint (call.result, ==, GST_FLOW_OK);
    }
    g_thread_join (thread);
  }
  g_assert_true (wait_for_accounted_outputs (1));
  g_assert_true (gst_harness_set_time (h, 10 * GST_SECOND));
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (3)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (2));
  stop_decoder (h);
}

static void
check_picture_eos (guint count)
{
  GstHarness *h = start_decoder (FALSE);
  guint i;

  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);
  mpp_mock_dec_plan_flags (count - 1, FALSE, FALSE, TRUE);
  for (i = 0; i < count; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
  }
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (count));
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < count; i++) {
    GstBuffer *out = gst_harness_try_pull (h);
    g_assert_nonnull (out);
    g_assert_cmpuint (output_identity (out), ==, i + 1);
    g_assert_cmpuint (GST_BUFFER_PTS (out), ==, input_pts (i));
    gst_buffer_unref (out);
  }
  g_assert_null (gst_harness_try_pull (h));
  stop_decoder (h);
}

static void
check_close_timestamps (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstClockTime first = input_pts (1);
  GstClockTime later = first + 3 * GST_MSECOND;
  guint i;

  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);
  mpp_mock_dec_plan_output (0, -1, 1);
  mpp_mock_dec_plan_output (1, first + GST_MSECOND, 2);
  mpp_mock_dec_plan_output (2, later, 3);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_sized_input_buffer (64, later)),
      ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_sized_input_buffer (64, first)),
      ==, GST_FLOW_OK);
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (3));
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < 3; i++) {
    GstBuffer *out = gst_harness_try_pull (h);
    g_assert_nonnull (out);
    g_assert_cmpuint (output_identity (out), ==, i + 1);
    g_assert_cmpuint (GST_BUFFER_PTS (out), ==, i == 2 ? later : input_pts (i));
    gst_buffer_unref (out);
  }
  g_assert_null (gst_harness_try_pull (h));
  stop_decoder (h);
}

static MppApi *original_api;
static gpointer watched_allocator;
static guint detach_calls;
static gboolean refuse_detach;

static MPP_RET
observe_detach (MppCtx ctx, MpiCmd cmd, MppParam param)
{
  if (cmd == MPP_DEC_SET_EXT_BUF_GROUP && !param) {
    g_assert_nonnull (watched_allocator);
    detach_calls++;
    if (refuse_detach)
      return MPP_NOK;
  }
  return original_api->control (ctx, cmd, param);
}

static void
check_group_detach (gboolean refuse)
{
  GstHarness *h = start_decoder (FALSE);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;

  original_api = dec->mpi;
  observed.control = observe_detach;
  dec->mpi = &observed;
  detach_calls = 0;
  refuse_detach = refuse;
  mpp_mock_dec_set_output_suppressed (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_fixture_input_buffer (
              h264_parameter_sets_bytestream, sizeof (h264_parameter_sets_bytestream),
              GST_CLOCK_TIME_NONE)), ==, GST_FLOW_OK);
  watched_allocator = dec->allocator;
  g_object_add_weak_pointer (G_OBJECT (dec->allocator), &watched_allocator);
  g_assert_cmpint (finish_decoder (h), ==, refuse ? GST_FLOW_ERROR : GST_FLOW_OK);
  g_assert_cmpuint (detach_calls, ==, 1);
  if (refuse)
    g_assert_nonnull (watched_allocator);
  else
    g_assert_null (watched_allocator);
  stop_decoder (h);
  g_assert_null (watched_allocator);
}

static void
caps_freed (gpointer data, GstMiniObject * object)
{
  (void) object;
  g_atomic_int_set ((gint *) data, TRUE);
}

static void
wait_for_decoder_pause (GstHarness * h)
{
  GstPad *src = GST_VIDEO_DECODER_SRC_PAD (h->element);
  gint64 until = g_get_monotonic_time () + G_USEC_PER_SEC;

  while (gst_pad_get_task_state (src) != GST_TASK_PAUSED &&
      g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_cmpint (gst_pad_get_task_state (src), ==, GST_TASK_PAUSED);
}

static GstHarness *
start_jpeg (gboolean yuv422, gint width)
{
  GstHarness *h;

  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_dec_set_frame_format (yuv422 ? MPP_FMT_YUV422SP : MPP_FMT_YUV420SP);
  h = gst_harness_new ("mppjpegdec");
#ifdef HAVE_RGA
  g_object_set (h->element, "width", width, NULL);
#else
  (void) width;
#endif
  gst_harness_set_src_caps_str (h, yuv422 ? JPEG_CAPS ",format=Y42B" :
      JPEG_CAPS ",format=I420");
  return h;
}

static GstPad *flush_on_dequeue;

static MPP_RET
flush_after_dequeue (MppCtx ctx, MppPortType port, MppTask * task)
{
  MPP_RET ret = original_api->dequeue (ctx, port, task);

  if (port == MPP_PORT_INPUT && flush_on_dequeue)
    g_assert_true (gst_pad_send_event (flush_on_dequeue, gst_event_new_flush_start ()));
  return ret;
}

/* The flush arrives before the drain asks for an input task, or once it has
 * one. Either way no end of stream packet may reach MPP. */
static void
check_jpeg_handoff (gboolean has_task)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  GstMppDecClass *klass = (GstMppDecClass *) G_OBJECT_GET_CLASS (h->element);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;
  GstFlowReturn flow;

  original_api = dec->mpi;
  observed.dequeue = flush_after_dequeue;
  dec->mpi = &observed;
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  video_shutdown = klass->shutdown;
  if (has_task)
    flush_on_dequeue = GST_VIDEO_DECODER_SINK_PAD (h->element);
  else
    klass->shutdown = flush_before_shutdown;
  flow = finish_decoder (h);
  flush_on_dequeue = NULL;
  klass->shutdown = video_shutdown;
  g_assert_cmpint (flow, ==, GST_FLOW_FLUSHING);
  g_assert_cmpuint (mpp_mock_dec_accepted_eos (), ==, 0);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  stop_decoder (h);
}

static void
check_jpeg_waits (void)
{
  GstHarness *h;
  guint i;

  h = start_jpeg (FALSE, DEC_WIDTH);
  for (i = 0; i < 4; i++) {
    DecoderFinishCall call = { .h = h };
    guint before = mpp_mock_jpeg_input_poll_calls ();
    gint64 start = g_get_monotonic_time ();
    GThread *thread;

    mpp_mock_jpeg_reject_input (TRUE);
    thread = g_thread_new ("jpeg-input", push_thread, &call);
    while (mpp_mock_jpeg_input_poll_calls () == before &&
        g_get_monotonic_time () - start < G_USEC_PER_SEC)
      g_usleep (1000);
    g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), >, before);
    if (!i) {
      g_assert_true (completed (&call, 3 * G_USEC_PER_SEC));
      g_assert_cmpint (g_get_monotonic_time () - start, >=, 2 * G_USEC_PER_SEC);
      g_assert_cmpint (call.result, ==, GST_FLOW_ERROR);
      g_thread_join (thread);
      stop_decoder (h);
      h = start_jpeg (FALSE, DEC_WIDTH);
      continue;
    }
    if (i < 3) {
      GstSegment segment;
      g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
      g_assert_true (completed (&call, G_USEC_PER_SEC));
      g_assert_cmpint (call.result, ==, GST_FLOW_FLUSHING);
      g_assert_cmpuint (mpp_mock_jpeg_input_enqueues (), ==, 0);
      g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
      gst_segment_init (&segment, GST_FORMAT_TIME);
      g_assert_true (gst_harness_push_event (h, gst_event_new_segment (&segment)));
    } else {
      g_assert_false (completed (&call, G_USEC_PER_SEC));
      mpp_mock_jpeg_reject_input (FALSE);
      g_assert_true (completed (&call, G_USEC_PER_SEC));
      g_assert_cmpint (call.result, ==, GST_FLOW_OK);
    }
    g_thread_join (thread);
  }
  g_assert_true (wait_for_accounted_outputs (1));
  g_assert_true (gst_harness_set_time (h, 10 * GST_SECOND));
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (3)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (2));
  stop_decoder (h);

  check_drain_wait (start_jpeg (FALSE, DEC_WIDTH), FALSE);
  check_drain_wait (start_jpeg (FALSE, DEC_WIDTH), TRUE);
}

static void
check_jpeg_blocked_push (gboolean drain)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  gint blocked = FALSE;
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  gint64 until;
  guint i;

  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER, block_picture,
      &blocked, NULL);
  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  mpp_mock_jpeg_reject_input (!drain);
  thread = g_thread_new ("jpeg-push", drain ? finish_decoder_thread : push_thread,
      &call);
  until = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (mpp_mock_jpeg_input_poll_calls () <= 2 && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), >, 2);
  mpp_mock_dec_set_output_paused (FALSE);
  until = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&blocked) && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_true (g_atomic_int_get (&blocked));
  g_assert_false (completed (&call, 5 * G_USEC_PER_SEC));
  mpp_mock_jpeg_reject_input (FALSE);
  g_atomic_int_set (&blocked, FALSE);
  g_assert_true (completed (&call, G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_OK);
  if (!drain)
    g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < (drain ? 2 : 3); i++) {
    GstBuffer *out = gst_harness_try_pull (h);
    g_assert_nonnull (out);
    g_assert_cmpuint (GST_BUFFER_PTS (out), ==, input_pts (i));
    gst_buffer_unref (out);
  }
  g_assert_null (gst_harness_try_pull (h));
  stop_decoder (h);
  g_print ("JPEG: five-second blocked push (%s) OK\n", drain ? "EOS" : "live");
}

static void
check_jpeg_late_output (void)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  GstSegment segment;
  GstBuffer *out;

  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_start ()));
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 0);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  g_assert_true (gst_harness_push_event (h, gst_event_new_segment (&segment)));
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 2);
  g_assert_cmpuint (mpp_mock_dec_accounted_outputs (), ==, 1);
  out = gst_harness_try_pull (h);
  g_assert_nonnull (out);
  g_assert_cmpuint (GST_BUFFER_PTS (out), ==, input_pts (1));
  gst_buffer_unref (out);
  g_assert_null (gst_harness_try_pull (h));
  stop_decoder (h);
}

static void
check_jpeg_interrupted_stop (void)
{
  guint i;

#ifdef HAVE_RGA
  for (i = 0; i < 21; i++) {
#else
  for (i = 20; i < 21; i++) {
#endif
    GstHarness *h = start_jpeg (i % 2, i == 20 ? DEC_WIDTH : 160);
    gint64 start;

    mpp_mock_dec_set_output_paused (TRUE);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
    g_assert_cmpuint (mpp_mock_jpeg_attached (), ==, 2);
#ifdef HAVE_RGA
    if (i < 20) {
      mpp_mock_jpeg_fail_next_conversion ();
      mpp_mock_dec_set_output_paused (FALSE);
      wait_for_decoder_pause (h);
      g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 1);
      g_assert_null (gst_harness_try_pull (h));
    }
#endif

    /* Last case: even teardown cannot poll the two attached packets. */
    start = g_get_monotonic_time ();
    gst_harness_teardown (h);
    g_assert_cmpint (g_get_monotonic_time () - start, <, 3 * G_USEC_PER_SEC);
    g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 2);
    if (i < 20)
      g_assert_cmpuint (mpp_mock_dec_frame_deinits (), ==, 2);
    g_assert_cmpuint (mpp_mock_dec_double_deinits (), ==, 0);
    g_assert_cmpuint (mpp_mock_dec_wrong_owner_deinits (), ==, 0);
    mpp_mock_dec_disarm ();
    reclaim_mock_packets ();
  }
#ifdef HAVE_RGA
  g_print ("JPEG: 20 interrupted stops and one withheld pair released once\n");
#else
  g_print ("JPEG: withheld pair released once\n");
#endif
}

static gint late_polls;

/* Nothing is ready yet, as while the driver gives up on a stuck picture. */
static MPP_RET
poll_late_output (MppCtx ctx, MppPortType port, MppPollType timeout)
{
  if (port == MPP_PORT_OUTPUT && g_atomic_int_get (&late_polls) > 0) {
    g_atomic_int_add (&late_polls, -1);
    g_usleep (timeout * 1000);
    return MPP_NOK;
  }
  return original_api->poll (ctx, port, timeout);
}

static void
check_jpeg_slow_stop (void)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;
  gint64 start;

  original_api = dec->mpi;
  observed.poll = poll_late_output;
  dec->mpi = &observed;
  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  g_atomic_int_set (&late_polls, 50);
  mpp_mock_dec_set_output_paused (FALSE);
  start = g_get_monotonic_time ();
  gst_harness_teardown (h);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 3 * G_USEC_PER_SEC);
  /* MPP's worker needs its output slot back before it can be joined, so
   * releasing the packets after context destruction is too late. */
  g_assert_cmpuint (mpp_mock_dec_frame_deinits (), ==, 2);
  g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 2);
  g_assert_cmpuint (mpp_mock_dec_double_deinits (), ==, 0);
  mpp_mock_dec_disarm ();
  reclaim_mock_packets ();
}

static void
check_rejected_compression (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstVideoCodecState *state;
  gint freed = FALSE;

  mpp_mock_dec_set_frame_format (MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V2);
  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  mpp_mock_dec_set_output_paused (FALSE);
  wait_for_decoder_pause (h);
  state = gst_video_decoder_get_output_state (GST_VIDEO_DECODER (h->element));
  g_assert_nonnull (state);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (state->caps), caps_freed, &freed);
  gst_video_codec_state_unref (state);
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_NOT_NEGOTIATED);
  stop_decoder (h);
  g_assert_true (g_atomic_int_get (&freed));
}

static void
check_output_failure (GstHarness * h, gboolean ready)
{
  GstBus *bus = gst_bus_new ();
  GstMessage *message;
  GError *error = NULL;

  gst_element_set_bus (h->element, bus);
  mpp_mock_dec_set_next_output_result (MPP_ERR_TIMEOUT);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  g_assert_null (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR));
  if (ready) {
    mpp_mock_dec_set_output_paused (TRUE);
    mpp_mock_dec_plan_size (1, 640, 480);
    mpp_mock_dec_fail_next_ready ();
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
    mpp_mock_dec_set_output_paused (FALSE);
  } else {
    mpp_mock_dec_set_next_output_result (MPP_ERR_INIT);
  }
  message = gst_bus_timed_pop_filtered (bus, GST_SECOND, GST_MESSAGE_ERROR);
  g_assert_nonnull (message);
  gst_message_parse_error (message, &error, NULL);
  g_assert_error (error, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE);
  g_clear_error (&error);
  gst_message_unref (message);
  wait_for_decoder_pause (h);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (2)), ==, GST_FLOW_ERROR);
  g_assert_cmpint (gst_pad_get_task_state (GST_VIDEO_DECODER_SRC_PAD (h->element)),
      ==, GST_TASK_PAUSED);
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_ERROR);
  g_assert_cmpuint (mpp_mock_dec_outputs (), ==, 1);
  g_assert_null (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR));
  gst_element_set_bus (h->element, NULL);
  gst_object_unref (bus);
  stop_decoder (h);
}

/* Only the middle size needs the 2D converter. */
#ifdef HAVE_RGA
static void
check_jpeg_round_trip (gboolean yuv422)
{
  static const gint sizes[][2] = { {1280, 720}, {1920, 1080}, {1280, 720} };
  GstVideoFormat format = yuv422 ? GST_VIDEO_FORMAT_NV16 : GST_VIDEO_FORMAT_NV12;
  GAsyncQueue *pictures = g_async_queue_new ();
  GstHarness *h;
  guint i;

  mpp_mock_dec_arm (1280, 720);
  mpp_mock_dec_set_frame_format (yuv422 ? MPP_FMT_YUV422SP : MPP_FMT_YUV420SP);
  mpp_mock_dec_plan_size (1, 1920, 1080);
  mpp_mock_dec_plan_size (2, 1280, 720);
  h = gst_harness_new ("mppjpegdec");
  g_object_set (h->element, "width", 1280, "height", 720, NULL);
  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER, record_picture,
      pictures, NULL);
  for (i = 0; i < G_N_ELEMENTS (sizes); i++) {
    gchar *caps = g_strdup_printf ("image/jpeg,parsed=true,framerate=30/1,"
        "format=%s,width=%d,height=%d", yuv422 ? "Y42B" : "I420",
        sizes[i][0], sizes[i][1]);

    gst_harness_set_src_caps_str (h, caps);
    g_free (caps);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (i + 1));
    /* A direct picture is held for the next one. A converted one is a copy. */
    g_assert_cmpint (g_async_queue_length (pictures), ==, i == 1 ? 2 : i);
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 0; i < G_N_ELEMENTS (sizes); i++) {
    DeliveredPicture *picture = g_async_queue_try_pop (pictures);
    GstBuffer *out = gst_harness_try_pull (h);

    g_assert_nonnull (picture);
    g_assert_nonnull (out);
    g_assert_cmpuint (picture->pts, ==, input_pts (i));
    g_assert_cmpint (picture->caps_width, ==, 1280);
    g_assert_cmpint (picture->caps_height, ==, 720);
    g_assert_cmpuint (picture->width, ==, 1280);
    g_assert_cmpuint (picture->height, ==, 720);
    g_assert_cmpint (gst_buffer_get_video_meta (out)->format, ==, format);
    gst_buffer_unref (out);
    g_free (picture->label);
    g_free (picture);
  }
  g_assert_null (gst_harness_try_pull (h));
  g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 3);
  g_async_queue_unref (pictures);
  stop_decoder (h);
}
#endif

static guint dequeue_calls, returned_tasks;
static gboolean refuse_task_return;

/* A woken poll reports success with nothing queued. MPP says so only here. */
static MPP_RET
dequeue_task (MppCtx ctx, MppPortType port, MppTask * task)
{
  if (port == MPP_PORT_OUTPUT) {
    dequeue_calls++;
    if (dequeue_calls == 1)
      return MPP_NOK;
    if (dequeue_calls == 3 && !refuse_task_return)
      return MPP_ERR_INIT;
  }
  return original_api->dequeue (ctx, port, task);
}

static MPP_RET
return_task (MppCtx ctx, MppPortType port, MppTask task)
{
  MPP_RET ret = original_api->enqueue (ctx, port, task);

  if (port == MPP_PORT_OUTPUT && ++returned_tasks == 2 && refuse_task_return)
    return MPP_ERR_INIT;
  return ret;
}

static void
check_jpeg_task_failure (gboolean on_return)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;
  GstBus *bus = gst_bus_new ();
  GstMessage *message;
  GError *error = NULL;

  original_api = dec->mpi;
  observed.dequeue = dequeue_task;
  observed.enqueue = return_task;
  dec->mpi = &observed;
  dequeue_calls = returned_tasks = 0;
  refuse_task_return = on_return;
  gst_element_set_bus (h->element, bus);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  g_assert_null (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR));
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  message = gst_bus_timed_pop_filtered (bus, GST_SECOND, GST_MESSAGE_ERROR);
  g_assert_nonnull (message);
  gst_message_parse_error (message, &error, NULL);
  g_assert_error (error, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE);
  g_clear_error (&error);
  gst_message_unref (message);
  wait_for_decoder_pause (h);
  g_assert_cmpuint (mpp_mock_dec_accounted_outputs (), ==, 1);
  gst_element_set_bus (h->element, NULL);
  gst_object_unref (bus);
  gst_harness_teardown (h);
  g_assert_cmpuint (mpp_mock_jpeg_released (), ==, 2);
  g_assert_cmpuint (mpp_mock_dec_double_deinits (), ==, 0);
  mpp_mock_dec_disarm ();
  reclaim_mock_packets ();
}

static gpointer
change_format_thread (gpointer data)
{
  DecoderFinishCall *call = data;
  GstMppDec *dec = (GstMppDec *) call->h->element;
  GstCaps *caps = gst_caps_copy (dec->input_state->caps);

  gst_caps_set_simple (caps, "width", G_TYPE_INT, 640, NULL);
  call->result = gst_pad_send_event (GST_VIDEO_DECODER_SINK_PAD (dec),
      gst_event_new_caps (caps)) ? GST_FLOW_OK : GST_FLOW_NOT_NEGOTIATED;
  gst_caps_unref (caps);
  g_atomic_int_set (&call->done, TRUE);
  return NULL;
}

static void
check_jpeg_last_picture (GThreadFunc drain, guint delay_ms)
{
  GstHarness *h = start_jpeg (FALSE, DEC_WIDTH);
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  GstBuffer *out;
  gint64 until;

  /* The last picture holds the input slot needed for the EOS packet. */
  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  mpp_mock_jpeg_set_input_timeouts (100000);
  thread = g_thread_new ("jpeg-drain", drain, &call);
  until = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!mpp_mock_jpeg_input_poll_calls () && g_get_monotonic_time () < until)
    g_usleep (1000);
  g_assert_cmpuint (mpp_mock_jpeg_input_poll_calls (), >, 0);
  g_assert_false (completed (&call, delay_ms * 1000));
  mpp_mock_dec_set_output_paused (FALSE);
  mpp_mock_jpeg_set_input_timeouts (0);
  g_assert_true (completed (&call, G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_OK);
  out = gst_harness_try_pull (h);
  g_assert_nonnull (out);
  g_assert_cmpuint (GST_BUFFER_PTS (out), ==, input_pts (0));
  gst_buffer_unref (out);
  g_assert_null (gst_harness_try_pull (h));
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
  g_print ("JPEG: last picture delivered after %u ms\n", delay_ms);
}

static void
check_combined_drain_deadline (void)
{
  GstHarness *h = start_decoder (FALSE);
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  gint64 start, elapsed;

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  mpp_mock_dec_swallow_eos (TRUE);
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  start = g_get_monotonic_time ();
  thread = g_thread_new ("combined-drain", finish_decoder_thread, &call);
  wait_for_put (1);
  g_assert_false (completed (&call, 1500 * 1000));
  mpp_mock_dec_set_put_result (0, MPP_OK);
  g_assert_true (completed (&call, 3 * G_USEC_PER_SEC));
  elapsed = g_get_monotonic_time () - start;
  g_thread_join (thread);
  g_print ("combined drain: %" G_GINT64_FORMAT " us\n", elapsed);
  g_assert_cmpuint (mpp_mock_dec_accepted_eos (), ==, 1);
  g_assert_cmpint (call.result, ==, GST_FLOW_ERROR);
  g_assert_cmpint (elapsed, >=, 2 * G_USEC_PER_SEC);
  g_assert_cmpint (elapsed, <, 3 * G_USEC_PER_SEC);
  stop_decoder (h);
}

static void
check_slow_format_drain (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  GstBuffer *out;

  mpp_mock_dec_set_output_buffers (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  thread = g_thread_new ("change-format", change_format_thread, &call);
  wait_for_put (1);
  g_assert_false (completed (&call, G_USEC_PER_SEC));
  mpp_mock_dec_set_put_result (0, MPP_OK);
  g_assert_true (completed (&call, G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_OK);
  out = gst_harness_try_pull (h);
  g_assert_nonnull (out);
  g_assert_cmpuint (output_identity (out), ==, 1);
  gst_buffer_unref (out);
  g_assert_null (gst_harness_try_pull (h));
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
}

static void
check_failed_format_drain (gboolean jpeg)
{
  GstHarness *h = jpeg ? start_element_with_caps ("mppjpegdec", JPEG_CAPS) :
      start_decoder (FALSE);
  GstMppDec *dec = (GstMppDec *) h->element;
  GstPad *sink = GST_VIDEO_DECODER_SINK_PAD (h->element);
  GstCaps *original, *replacement;

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  original = gst_caps_ref (dec->input_state->caps);
  replacement = gst_caps_copy (original);
  gst_caps_set_simple (replacement, "width", G_TYPE_INT, 640, NULL);
  if (jpeg)
    mpp_mock_jpeg_set_input_poll_result (MPP_ERR_INIT);
  else
    mpp_mock_dec_set_put_result (0, MPP_NOK);
  g_assert_false (gst_pad_send_event (sink, gst_event_new_caps (replacement)));
  g_assert_true (gst_caps_is_equal (dec->input_state->caps, original));
  g_assert_nonnull (dec->allocator);
  mpp_mock_dec_set_put_result (0, MPP_OK);
  mpp_mock_jpeg_set_input_poll_result (MPP_OK);
  g_assert_true (gst_pad_send_event (sink, gst_event_new_caps (replacement)));
  g_assert_true (gst_caps_is_equal (dec->input_state->caps, replacement));
  gst_caps_unref (original);
  gst_caps_unref (replacement);
  stop_decoder (h);
}

/* The reset of a stuck MPP may never return, so the application has to hear
 * about the failure before it. */
static void
check_stuck_drain_reports_before_reset (void)
{
  static const struct
  {
    const gchar *name;
    GThreadFunc drain;
    MPP_RET eos_result;
    GstFlowReturn result;
    gboolean jpeg;
  } cases[] = {
    {"EOS, no output", finish_decoder_thread, MPP_OK, GST_FLOW_ERROR, FALSE},
    {"size change, no output", change_format_thread, MPP_OK,
        GST_FLOW_NOT_NEGOTIATED, FALSE},
    {"EOS, input full", finish_decoder_thread, MPP_ERR_BUFFER_FULL,
        GST_FLOW_ERROR, FALSE},
    {"size change, input full", change_format_thread, MPP_ERR_BUFFER_FULL,
        GST_FLOW_NOT_NEGOTIATED, FALSE},
    {"EOS, packet rejected", finish_decoder_thread, MPP_NOK, GST_FLOW_ERROR,
        FALSE},
    {"JPEG EOS, no output", finish_decoder_thread, MPP_OK, GST_FLOW_ERROR, TRUE},
  };
  guint i, failures = 0;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstHarness *h = cases[i].jpeg ?
        start_element_with_caps ("mppjpegdec", JPEG_CAPS) :
        start_decoder (FALSE);
    GstBus *bus = watch_errors (h);
    DecoderFinishCall call = { .h = h };
    GThread *thread;
    guint before, after;
    gint64 until;

    g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (1));
    mpp_mock_dec_swallow_eos (TRUE);
    mpp_mock_dec_set_put_result (0, cases[i].eos_result);
    mpp_mock_dec_pause_next_reset ();
    thread = g_thread_new ("stuck-drain", cases[i].drain, &call);
    until = g_get_monotonic_time () + 4 * G_USEC_PER_SEC;
    while (!mpp_mock_dec_reset_paused () && g_get_monotonic_time () < until)
      g_usleep (1000);
    g_assert_true (mpp_mock_dec_reset_paused ());
    before = take_errors (bus);
    if (cases[i].eos_result != MPP_OK) {
      /* The output thread is still polling the same broken decoder. */
      mpp_mock_dec_set_next_output_result (MPP_ERR_INIT);
      wait_for_decoder_pause (h);
    }
    g_assert_false (g_atomic_int_get (&call.done));
    after = take_errors (bus);
    mpp_mock_dec_resume_reset ();
    g_assert_true (completed (&call, G_USEC_PER_SEC));
    g_thread_join (thread);
    after += take_errors (bus);
    g_print ("%s: %s, %u error(s) at reset, %u later\n", cases[i].name,
        gst_flow_get_name (call.result), before, after);
    if (before != 1 || after || call.result != cases[i].result)
      failures++;
    if (!cases[i].jpeg) {
      /* The next run reports its own failure. */
      mpp_mock_dec_set_put_result (0, MPP_OK);
      g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==,
          GST_FLOW_OK);
      mpp_mock_dec_set_next_output_result (MPP_ERR_INIT);
      wait_for_decoder_pause (h);
      g_assert_cmpuint (take_errors (bus), ==, 1);
    }
    stop_watched_decoder (h, bus);
  }
  g_assert_cmpuint (failures, ==, 0);
}

/* A source ends the stream after an error, which drains the stuck decoder. */
static void
check_refused_input_reports_once (gboolean output_fails)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_ERROR);
  g_assert_cmpuint (take_errors (bus), ==, 1);
  if (output_fails) {
    mpp_mock_dec_set_next_output_result (MPP_ERR_INIT);
    wait_for_decoder_pause (h);
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_ERROR);
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
}

/* Nobody empties the decoder once the peer has refused a picture, so EOS no
 * longer fits. The decoder is not the one that failed. */
static void
check_refused_picture_during_drain (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  GThread *thread;
  guint i;

  gst_pad_set_chain_function (h->sinkpad, refuse_picture);
  mpp_mock_dec_set_output_buffers (TRUE);
  mpp_mock_dec_set_output_paused (TRUE);
  for (i = 0; i < 2; i++) {
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, i + 1);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
  }
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  thread = g_thread_new ("refused-picture", finish_decoder_thread, &call);
  wait_for_put (2);
  mpp_mock_dec_set_output_paused (FALSE);
  wait_for_decoder_pause (h);
  g_assert_true (completed (&call, 4 * G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_ERROR);
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
}

static GstPad *flush_on_put;

static MPP_RET
flush_during_input_retry (MppCtx ctx, MppPacket packet)
{
  MPP_RET result = original_api->decode_put_packet (ctx, packet);

  if (mpp_mock_dec_put_calls () == 2) {
    g_assert_true (gst_pad_send_event (flush_on_put, gst_event_new_flush_start ()));
    /* The first refusal started the decoder's stall limit, which uses the
     * system clock. */
    g_usleep (2 * G_USEC_PER_SEC);
  }
  return result;
}

/* The flush arrives while a refused packet is offered again, and that call is
 * refused only after the stall limit. The flush wins, it is not a failure. */
static void
check_flush_during_expired_input_retry (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;
  GstFlowReturn result;

  original_api = dec->mpi;
  observed.decode_put_packet = flush_during_input_retry;
  dec->mpi = &observed;
  mpp_mock_dec_set_put_result (0, MPP_ERR_BUFFER_FULL);
  flush_on_put = GST_VIDEO_DECODER_SINK_PAD (h->element);
  result = gst_harness_push (h, make_input_buffer (0));
  flush_on_put = NULL;
  g_assert_cmpuint (mpp_mock_dec_put_calls (), ==, 2);
  g_assert_cmpuint (take_errors (bus), ==, 0);
  g_assert_cmpint (result, ==, GST_FLOW_FLUSHING);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  stop_watched_decoder (h, bus);
}

static MPP_RET
flush_during_put (MppCtx ctx, MppPacket packet)
{
  if (!flush_on_put)
    return original_api->decode_put_packet (ctx, packet);
  g_assert_true (gst_pad_send_event (flush_on_put, gst_event_new_flush_start ()));
  return MPP_NOK;
}

static void
check_flush_during_refused_drain (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  GstMppDec *dec = (GstMppDec *) h->element;
  MppApi observed = *dec->mpi;
  GstFlowReturn result;

  original_api = dec->mpi;
  observed.decode_put_packet = flush_during_put;
  dec->mpi = &observed;
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  flush_on_put = GST_VIDEO_DECODER_SINK_PAD (h->element);
  result = finish_decoder (h);
  flush_on_put = NULL;
  g_assert_cmpuint (take_errors (bus), ==, 0);
  g_assert_cmpint (result, ==, GST_FLOW_FLUSHING);
  g_assert_true (gst_harness_push_event (h, gst_event_new_flush_stop (TRUE)));
  stop_watched_decoder (h, bus);
}

static void
check_camera_pause_and_slow_drain (void)
{
  GstHarness *h = start_decoder (FALSE);
  GstBus *bus = watch_errors (h);
  DecoderFinishCall call = { .h = h };
  GThread *thread;

  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  /* The decoder's deadline uses the system clock, so the silence is real. */
  g_usleep (2500 * 1000);
  mpp_mock_dec_set_output_paused (TRUE);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==, GST_FLOW_OK);
  thread = g_thread_new ("slow-drain", finish_decoder_thread, &call);
  g_assert_false (completed (&call, 1500 * 1000));
  g_assert_cmpuint (mpp_mock_dec_accepted_eos (), ==, 1);
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (completed (&call, G_USEC_PER_SEC));
  g_thread_join (thread);
  g_assert_cmpint (call.result, ==, GST_FLOW_OK);
  g_assert_cmpuint (mpp_mock_dec_accounted_outputs (), ==, 2);
  g_assert_cmpuint (take_errors (bus), ==, 0);
  stop_watched_decoder (h, bus);
}

static void
capture_video_drop (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  const gchar *text;

  (void) file;
  (void) function;
  (void) line;
  (void) object;
  if (level != GST_LEVEL_DEBUG ||
      strcmp (gst_debug_category_get_name (category), "mppdec"))
    return;
  text = gst_debug_message_get (message);
  if (g_str_has_prefix (text, "drop picture: "))
    g_async_queue_push (data, g_strdup (text));
}

static void
check_video_drop_reasons (void)
{
  static const gchar *reasons[] = {
    "decoder error", "discard flag", "missing buffer", "unmatched timestamp"
  };
  GstHarness *h = gst_harness_new ("mppvideodec");
  GAsyncQueue *messages = g_async_queue_new_full (g_free);
  guint i;

  g_object_set (h->element, "ignore-error", FALSE, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  gst_harness_set_src_caps_str (h, H264_BYTE_STREAM_CAPS);
  gst_debug_set_threshold_for_name ("mppdec", GST_LEVEL_DEBUG);
  gst_debug_add_log_function (capture_video_drop, messages, NULL);
  for (i = 0; i < 2 * G_N_ELEMENTS (reasons); i++) {
    guint reason = i % G_N_ELEMENTS (reasons);
    GstBuffer *input;
    gchar *actual, *expected;

    /* Hold the mock until the header-only input has left the pending list.
     * Its unsolicited output then has no frame to match. */
    mpp_mock_dec_set_output_paused (TRUE);
    mpp_mock_dec_set_output_buffers (reason != 2);
    mpp_mock_dec_plan_flags (i, reason == 0, reason == 1, FALSE);
    input = reason == 3 ? make_fixture_input_buffer (
        h264_parameter_sets_bytestream, sizeof (h264_parameter_sets_bytestream),
        input_pts (i)) : make_input_buffer (i);
    g_assert_cmpint (gst_harness_push (h, input), ==, GST_FLOW_OK);
    mpp_mock_dec_set_output_paused (FALSE);
    g_assert_true (wait_for_accounted_outputs (i + 1));
    actual = g_async_queue_try_pop (messages);
    expected = g_strdup_printf ("drop picture: %s (count=%u)", reasons[reason],
        i / (guint) G_N_ELEMENTS (reasons) + 1);
    g_assert_cmpstr (actual, ==, expected);
    g_free (actual);
    g_free (expected);
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  g_assert_null (gst_harness_try_pull (h));
  g_assert_null (g_async_queue_try_pop (messages));
  gst_debug_remove_log_function_by_data (messages);
  g_async_queue_unref (messages);
  stop_decoder (h);
}

static void
check_auto_ten_bit (gboolean is422, gboolean linear)
{
  GstHarness *h = gst_harness_new ("mppvideodec");
  MppFrameFormat format = is422 ? MPP_FMT_YUV422SP_10BIT : MPP_FMT_YUV420SP_10BIT;
  GstCaps *caps;
  const gchar *expected = is422 ? "NV16_10LE40" : "NV12_10LE40";

  /* Without a native packed format the decoder already converts to NV12. */
  if (gst_video_format_from_string (expected) == GST_VIDEO_FORMAT_UNKNOWN)
    linear = TRUE;
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  mpp_mock_dec_set_output_paused (TRUE);
  mpp_mock_dec_set_strides (400, DEC_HEIGHT);
  g_object_set (h->element, "fbc", TRUE, NULL);
  gst_harness_set_src_caps_str (h, is422 ?
      H265_BYTE_STREAM_CAPS ",chroma-format=4:2:2,bit-depth-luma=(uint)10" :
      H265_BYTE_STREAM_CAPS ",chroma-format=4:2:0,bit-depth-luma=(uint)10");
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_print ("10-bit %s: linear=%d requests=%u\n", is422 ? "4:2:2" : "4:2:0",
      linear, mpp_mock_dec_format_requests ());
  g_assert_cmpuint (mpp_mock_dec_format_requests (), ==, linear ? 0 : 1);
  if (!linear) {
    g_assert_cmpint (mpp_mock_dec_requested_format (), ==,
        MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V2);
    format |= MPP_FRAME_FBC_AFBC_V2;
  }
  mpp_mock_dec_set_frame_format (format);
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (1));
  caps = wait_for_current_src_caps (h);
  g_assert_nonnull (caps);
  g_assert_cmpstr (gst_structure_get_string (gst_caps_get_structure (caps, 0),
          "format"), ==, linear ? "NV12" : expected);
  gst_caps_unref (caps);
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  stop_decoder (h);
}

static void
capture_outdated_frame (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  guint frame;

  (void) file;
  (void) function;
  (void) line;
  (void) object;
  if (level == GST_LEVEL_WARNING &&
      !strcmp (gst_debug_category_get_name (category), "mppdec") &&
      sscanf (gst_debug_message_get (message),
          "discarding out-dated frame (#%u)", &frame) == 1)
    g_async_queue_push (data, GUINT_TO_POINTER (frame + 1));
}

static void
check_outdated_frames_are_logged (void)
{
  /* Input 1 has no timestamp, and MPP never returns inputs 2 and 3. */
  static const guint returned[] = { 0, 4, 5 };
  GstHarness *h = start_decoder (FALSE);
  GAsyncQueue *frames = g_async_queue_new ();
  guint i;

  gst_debug_set_threshold_for_name ("mppdec", GST_LEVEL_WARNING);
  gst_debug_add_log_function (capture_outdated_frame, frames, NULL);
  mpp_mock_dec_set_output_buffers (TRUE);
  for (i = 0; i < G_N_ELEMENTS (returned); i++)
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (returned[i]) : -1,
        returned[i] + 1);
  g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
  g_assert_true (wait_for_accounted_outputs (1));
  mpp_mock_dec_set_output_paused (TRUE);
  for (i = 1; i < 6; i++) {
    GstBuffer *input = i == 1 ? make_untimestamped_input_buffer (64) :
        make_input_buffer (i);

    g_assert_cmpint (gst_harness_push (h, input), ==, GST_FLOW_OK);
  }
  mpp_mock_dec_set_output_paused (FALSE);
  g_assert_true (wait_for_accounted_outputs (G_N_ELEMENTS (returned)));
  for (i = 2; i < 4; i++)
    g_assert_cmpuint (GPOINTER_TO_UINT (g_async_queue_try_pop (frames)), ==,
        i + 1);
  g_assert_null (g_async_queue_try_pop (frames));
  gst_debug_remove_log_function_by_data (frames);
  g_async_queue_unref (frames);
  stop_decoder (h);
}

static void
check_auto_compression (gboolean disable420, gboolean disable422)
{
  const gboolean supports420 =
      gst_video_format_from_string ("NV12_10LE40") != GST_VIDEO_FORMAT_UNKNOWN;
  const gboolean supports422 =
      gst_video_format_from_string ("NV16_10LE40") != GST_VIDEO_FORMAT_UNKNOWN;
  const gboolean packed420 = supports420 && !disable420;
  const gboolean packed422 = supports422 && !disable422;
  const struct
  {
    const gchar *fields;
    gboolean compressed;
  } cases[] = {
    {"chroma-format=4:0:0,bit-depth-luma=(uint)8,bit-depth-chroma=(uint)0",
        FALSE},
    {"chroma-format=4:0:0,bit-depth-luma=10", FALSE},
    {"chroma-format=4:0:0", FALSE},
    {"chroma-format=4:2:0,bit-depth-luma=8", TRUE},
    {"chroma-format=4:2:2,bit-depth-luma=8", TRUE},
    {"chroma-format=4:4:4,bit-depth-luma=8", TRUE},
    {"chroma-format=4:4:4,bit-depth-luma=10", TRUE},
    {"chroma-format=4:2:0,bit-depth-luma=10", packed420},
    {"chroma-format=4:2:2,bit-depth-chroma=(uint)10", packed422},
    {"chroma-format=4:2:0,bit-depth=10", packed420},
    {"chroma-format=4:2:0", !(supports420 && disable420)},
    {"chroma-format=4:2:2", !(supports422 && disable422)},
    {"chroma-format=4:4:4", TRUE},
    {"chroma-format=4:2:0,bit-depth-luma=8,bit-depth-chroma=10", FALSE},
    {"chroma-format=4:2:0,bit-depth-luma=9", FALSE},
    {"chroma-format=4:2:2,bit-depth-luma=12", FALSE},
    {"chroma-format=4:4:4,bit-depth-luma=16", FALSE},
    {"chroma-format=4:1:1,bit-depth-luma=8", FALSE},
    {"bit-depth-luma=10", packed420 && packed422},
    {"bit-depth-luma=8", TRUE},
    {"bit-depth-luma=0", FALSE},
    {"bit-depth-luma=(string)8", FALSE},
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstHarness *h = gst_harness_new ("mppvideodec");
    gchar *caps = g_strconcat (H265_BYTE_STREAM_CAPS ",", cases[i].fields, NULL);

    mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
    g_object_set (h->element, "fbc", TRUE, NULL);
    gst_harness_set_src_caps_str (h, caps);
    g_free (caps);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
    g_print ("%s: requests=%u\n", cases[i].fields,
        mpp_mock_dec_format_requests ());
    g_assert_cmpuint (mpp_mock_dec_format_requests (), ==, cases[i].compressed);
    if (cases[i].compressed) {
      g_assert_cmpint (mpp_mock_dec_requested_format (), ==,
          MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V2);
      g_assert_true (wait_for_accounted_outputs (1));
      gst_harness_set_src_caps_str (h, H265_BYTE_STREAM_CAPS
          ",chroma-format=4:0:0,bit-depth-luma=8");
      g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==,
          GST_FLOW_OK);
      g_assert_cmpuint (mpp_mock_dec_format_requests (), ==, 2);
      g_assert_cmpint (mpp_mock_dec_requested_format (), ==, MPP_FMT_YUV420SP);
    }
    stop_decoder (h);
  }
}

static void
check_video_compression (void)
{
  static const struct
  {
    const gchar *property, *value, *extra_caps;
    guint requests;
  } cases[] = {
    {NULL, NULL, "", 0},
    {"fbc", "true", "", 1},
#ifdef HAVE_RGA
    {"format", "NV12", ",chroma-format=4:2:0,bit-depth-luma=8", 1},
    {"format", "NV12", ",chroma-format=4:2:0,bit-depth-luma=(uint)8", 1},
    {"format", "NV12", ",chroma-format=4:2:2,bit-depth-luma=(uint)8", 0},
    {"format", "NV12", ",chroma-format=4:2:0,bit-depth-luma=(uint)10", 0},
    {"format", "NV12", ",chroma-format=4:2:2", 0},
    {"format", "NV12", ",bit-depth-luma=10", 0},
    {"format", "NV16", "", 0},
    {"rotation", "180", "", 0},
    {"width", "160", "", 0},
    {"height", "120", "", 0},
#endif
    {"crop-rectangle", "<2,0,0,0>", "", 0},
    {"crop-rectangle", "<0,2,0,0>", "", 0},
    {"crop-rectangle", "<0,0,160,0>", "", 0},
    {"crop-rectangle", "<0,0,0,120>", "", 0},
    {"crop-rectangle", "<0,0,0,0>", "", 1},
    {"crop-rectangle", "<2,2,160,120>", "", 0},
    {"fbc", "true", ",chroma-format=4:0:0,bit-depth-luma=8", 0},
#ifdef HAVE_RGA
    {"rotation", "90", "", 0},
    {"rotation", "270", "", 0},
    {"width", "320", "", 0},
    {"height", "240", "", 0},
    {"format", "NV21", "", 0},
    {"format", "I420", "", 0},
    {"format", "YV12", "", 0},
    {"format", "NV61", "", 0},
    {"format", "BGR16", "", 0},
    {"format", "RGB", "", 0},
    {"format", "BGR", "", 0},
    {"format", "RGBA", "", 0},
    {"format", "BGRA", "", 0},
    {"format", "RGBx", "", 0},
    {"format", "BGRx", "", 0},
#endif
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstHarness *h = gst_harness_new ("mppvideodec");
    gchar *caps = g_strconcat (H264_BYTE_STREAM_CAPS, cases[i].extra_caps, NULL);

    mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
    if (cases[i].property) {
      g_object_set (h->element, "fbc", TRUE, NULL);
      gst_util_set_object_arg (G_OBJECT (h->element), cases[i].property,
          cases[i].value);
    }
    gst_harness_set_src_caps_str (h, caps);
    g_free (caps);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (0)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (1));
    g_print ("compression case %u: %u requests\n", i,
        mpp_mock_dec_format_requests ());
    g_assert_cmpuint (mpp_mock_dec_format_requests (), ==, cases[i].requests);
    if (cases[i].requests)
      g_assert_cmpint (mpp_mock_dec_requested_format (), ==,
          MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V2);
    if (cases[i].requests && !strcmp (cases[i].property, "format")) {
      gst_harness_set_src_caps_str (h, H264_BYTE_STREAM_CAPS
          ",chroma-format=4:2:2,bit-depth-luma=8");
      g_assert_cmpint (gst_harness_push (h, make_input_buffer (1)), ==,
          GST_FLOW_OK);
      g_assert_cmpuint (mpp_mock_dec_format_requests (), ==, 2);
      g_assert_cmpint (mpp_mock_dec_requested_format (), ==, MPP_FMT_YUV420SP);
    }
    stop_decoder (h);
  }
}

static void
check_video_damage_policy (gboolean ignore)
{
  GstHarness *h = gst_harness_new ("mppvideodec");
  guint i;

  g_object_set (h->element, "ignore-error", ignore, NULL);
  mpp_mock_dec_arm (DEC_WIDTH, DEC_HEIGHT);
  gst_harness_set_src_caps_str (h, H264_BYTE_STREAM_CAPS);

  /* No backing, clean, damaged, discarded, then both marks on the tail. */
  mpp_mock_dec_plan_flags (2, TRUE, FALSE, FALSE);
  mpp_mock_dec_plan_flags (3, FALSE, TRUE, FALSE);
  mpp_mock_dec_plan_flags (4, TRUE, TRUE, TRUE);
  for (i = 0; i < 5; i++) {
    mpp_mock_dec_set_output_buffers (i != 0);
    mpp_mock_dec_plan_output (i, i ? (RK_S64) input_pts (i) : -1, 0x40 + i);
    g_assert_cmpint (gst_harness_push (h, make_input_buffer (i)), ==, GST_FLOW_OK);
    g_assert_true (wait_for_accounted_outputs (i + 1));
    if (!i)
      g_assert_cmpuint (pending_frame_count (h), ==, 0);
  }
  g_assert_cmpint (finish_decoder (h), ==, GST_FLOW_OK);
  for (i = 1; i <= (ignore ? 4 : 1); i++) {
    GstBuffer *out = gst_harness_try_pull (h);

    g_assert_nonnull (out);
    g_assert_cmpuint (output_identity (out), ==, 0x40 + i);
    g_assert_cmpuint (GST_BUFFER_PTS (out), ==, input_pts (i));
    gst_buffer_unref (out);
  }
  g_assert_null (gst_harness_try_pull (h));
  g_print ("ignore-error=%d: %u delivered, no bufferless output\n",
      ignore, ignore ? 4 : 1);
  stop_decoder (h);
}

static void
run_accounting_tests (void)
{
  test_unmatched_pts_pending_list_is_bounded ();
  test_parameter_set_only_inputs_are_released ();
  test_tiny_invalid_pts_vcl_is_never_header ();
  test_untimestamped_vcl_survives_later_match ();
  test_ordered_stream_output_identity ();
  test_missing_mpp_pts_keeps_picture_order (TRUE);
  test_missing_mpp_pts_keeps_picture_order (FALSE);
  test_reordered_mixed_pts_output_identity ();
  check_close_timestamps ();
}

int
main (int argc, char **argv)
{
  /* The blit the mock library provides is the legacy one. */
  g_setenv ("GST_MPP_RGA_LEGACY_BLIT", "1", TRUE);
  if (argc == 2 && g_str_has_prefix (argv[1], "auto-")) {
    gboolean both = !strcmp (argv[1], "auto-both");
    gboolean disable420 = both || !strcmp (argv[1], "auto-nv12-10");
    gboolean disable422 = both || !strcmp (argv[1], "auto-nv16-10");

    g_unsetenv ("GST_MPP_DEC_DISABLE_NV12_10");
    g_unsetenv ("GST_MPP_DEC_DISABLE_NV16_10");
    if (disable420)
      g_setenv ("GST_MPP_DEC_DISABLE_NV12_10", "1", TRUE);
    if (disable422)
      g_setenv ("GST_MPP_DEC_DISABLE_NV16_10", "1", TRUE);
    gst_init (&argc, &argv);
    check_auto_ten_bit (FALSE, disable420);
    check_auto_ten_bit (TRUE, disable422);
    check_auto_compression (disable420, disable422);
    goto done;
  }
  gst_init (&argc, &argv);

  if (argc == 2 && !strcmp (argv[1], "video-policy")) {
    check_video_damage_policy (FALSE);
    check_video_damage_policy (TRUE);
    check_video_compression ();
    check_video_drop_reasons ();
    check_outdated_frames_are_logged ();
    goto done;
  }

  if (argc == 2 && !strcmp (argv[1], "rfbc")) {
    g_assert_nonnull (g_getenv ("GST_MPP_DEC_FBC_IS_RFBC"));
    check_rejected_compression ();
    goto done;
  }

  if (argc == 2 && !strcmp (argv[1], "jpeg")) {
#ifdef HAVE_RGA
    mpp_mock_rga_set_enabled (TRUE);
    /* First: the converter remembers format pairs that failed, as below. */
    check_jpeg_round_trip (FALSE);
    check_jpeg_round_trip (TRUE);
#endif
    check_jpeg_last_picture (finish_decoder_thread, 500);
    check_jpeg_last_picture (change_format_thread, 1500);
    check_jpeg_late_output ();
    check_jpeg_interrupted_stop ();
    check_jpeg_slow_stop ();
    check_poll_during_flush (start_jpeg (FALSE, DEC_WIDTH));
    check_output_failure (start_jpeg (FALSE, DEC_WIDTH), FALSE);
    check_jpeg_task_failure (FALSE);
    check_jpeg_task_failure (TRUE);
    goto done;
  }

  if (argc == 2 && !strcmp (argv[1], "jpeg-waits")) {
    check_jpeg_waits ();
    check_jpeg_handoff (FALSE);
    check_jpeg_handoff (TRUE);
    check_jpeg_blocked_push (FALSE);
    check_jpeg_blocked_push (TRUE);
    goto done;
  }

  /* Keep the combined command for direct runs. Meson times each half. */
  if (argc == 2 && (!strcmp (argv[1], "stuck") ||
          !strcmp (argv[1], "stuck-drain"))) {
    check_stuck_drain_reports_before_reset ();
    check_flush_during_refused_drain ();
    check_flush_during_expired_input_retry ();
    if (!strcmp (argv[1], "stuck-drain"))
      goto done;
  }

  if (argc == 2 && (!strcmp (argv[1], "stuck") ||
          !strcmp (argv[1], "stuck-input"))) {
    check_refused_input_reports_once (FALSE);
    check_refused_input_reports_once (TRUE);
    check_refused_picture_during_drain ();
    check_camera_pause_and_slow_drain ();
    goto done;
  }

  if (argc == 2 && !strcmp (argv[1], "waits")) {
    check_flush_after_admission ();
    check_flush_at_shutdown_handoff ();
    check_drain_wait (start_decoder (FALSE), FALSE);
    check_drain_wait (start_decoder (FALSE), TRUE);
    check_push_pause (TRUE);
    check_input_waits ();
    check_push_pause (FALSE);
    goto done;
  }

  if (g_getenv ("MPP_DECODER_SEAM_ACCOUNTING_ONLY")) {
    run_accounting_tests ();
    goto done;
  }

  test_reset_releases_cached_mpp_frame ();
  check_poll_during_flush (start_decoder (FALSE));
  test_packet_ownership_is_decided_before_send ();
  test_put_packet_result_drives_fullness ();
  test_video_drain_classifies_put_packet_errors ();
  test_drain_finishes_retained_tail_frame ();
  check_picture_eos (2);
  check_picture_eos (1);
  test_repeat_preserves_queued_timestamp ();
  test_reset_frees_copied_frame_list ();
  test_video_drain_failure_survives_concurrent_output_completion ();
  test_jpeg_input_timeout_is_retried ();
  test_jpeg_input_poll_and_dequeue_results_are_preserved ();
  test_jpeg_blocked_drain_is_cancelled_by_flush ();
  test_jpeg_drain_retries_mpp_nok_until_deadline ();
  test_dma_feature_reaches_negotiated_caps ();
#if GST_CHECK_VERSION(1, 24, 0)
  test_dma_drm_peer_selects_dma_drm_caps ();
  test_afbc_output_is_never_advertised_as_linear_dma_drm ();
#else
  g_print ("DMA_DRM peer caps negotiation: SKIP (requires GStreamer >= 1.24)\n");
#endif
  test_decoder_allocator_requests_dma32 ();
  check_group_detach (FALSE);
  check_group_detach (TRUE);
  check_rejected_compression ();
  check_output_failure (start_decoder (FALSE), TRUE);
  check_output_failure (start_decoder (FALSE), FALSE);
  check_failed_format_drain (FALSE);
  check_failed_format_drain (TRUE);
  check_slow_format_drain ();
  check_combined_drain_deadline ();
  test_missing_range_comes_from_the_decoded_frame ();
  test_range_switch_keeps_the_held_picture_label ();
  test_refused_picture_at_range_switch_is_released ();
  test_size_switch_keeps_the_held_picture_size ();
  test_size_switch_survives_a_broken_first_picture ();
#ifdef HAVE_RGA
  test_range_switch_reaches_converted_output ();
  test_size_switch_to_scaled_output_keeps_the_order ();
  check_hd_round_trip (FALSE);
  check_hd_round_trip (TRUE);
#else
  g_print ("range switch, converted output: SKIP (built without RGA)\n");
  g_print ("size switch, fixed output size: SKIP (built without RGA)\n");
#endif
  run_accounting_tests ();

done:
  /* Nothing arms after the last test, so the catch-all reclaim has to be here
   * or its arena outlives the suite. */
  reclaim_mock_packets ();
  g_print ("mock packet arena at exit: %u\n", mpp_mock_dec_live_packets ());

  if (accounting_failures)
    g_error ("%u decoder accounting scenario(s) failed", accounting_failures);

  g_print ("mpp-decoder-seam: OK\n");
  return 0;
}
