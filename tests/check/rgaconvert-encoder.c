/*
 * Copyright 2026 CERALIVE <contact@ceralive.tv>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

/* rgaconvert against the buffers the real MPP encoder elements offer. Only the
 * RGA device and libmpp are faked. The encoder runs without RGA and without CPU
 * copies, so it takes a frame as it is or fails. */

#define _GNU_SOURCE
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>
#include <rga/im2d.h>
#include <rockchip/mpp_frame.h>
#include <sys/mman.h>
#include <unistd.h>

#include "gstrgaconvert.h"
#include "gstrgautil.h"

extern void mpp_mock_reset (void);
extern int mpp_mock_last_cfg_s32 (const char *name);

/* The smallest side a fitted canvas can have. */
#define FIT_MIN_SIDE 68

typedef struct
{
  guint width, height;
} Size;

/* The output tiers, and the size used without one. */
static const Size tiers[] = {
  {640, 480}, {852, 480}, {1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160},
};

/* Both shapes of every tier, the common camera shapes inside 1920x1080, and
 * the preview in both shapes. The first VARIANT_SIZES have padded and plain
 * rows, wide and tall. */
#define VARIANT_SIZES 4
static const Size sizes[] = {
  {852, 480}, {1080, 1920}, {480, 852}, {1920, 1080}, {1280, 720}, {720, 1280},
  {2560, 1440}, {1440, 2560}, {3840, 2160}, {2160, 3840}, {640, 480},
  {480, 640}, {1620, 1080}, {1080, 1620}, {1440, 1080}, {1080, 1440},
  {1350, 1080}, {1080, 1350}, {1920, 886}, {886, 1920}, {640, 360}, {360, 640},
};

typedef GstDmaBufAllocator MemfdAllocator;
typedef GstDmaBufAllocatorClass MemfdAllocatorClass;
G_DEFINE_TYPE (MemfdAllocator, memfd_allocator, GST_TYPE_DMABUF_ALLOCATOR);

static GstMemory *
memfd_alloc (GstAllocator * allocator, gsize size, GstAllocationParams * params)
{
  gint fd = memfd_create ("rgaconvert-encoder", MFD_CLOEXEC);

  (void) params;
  fail_unless (fd >= 0);
  fail_unless_equals_int (ftruncate (fd, size), 0);
  return gst_dmabuf_allocator_alloc (allocator, fd, size);
}

static void
memfd_allocator_class_init (MemfdAllocatorClass * klass)
{
  GST_ALLOCATOR_CLASS (klass)->alloc = memfd_alloc;
}

static void
memfd_allocator_init (MemfdAllocator * allocator)
{
  (void) allocator;
}

static gboolean
fake_probe (gpointer data, GstMppRgaDriverVersion * version, gint * error)
{
  (void) data;
  (void) error;
  version->major = 1;
  version->minor = 3;
  version->revision = 11;
  g_strlcpy (version->string, "1.3.11", sizeof (version->string));
  return TRUE;
}

static gint
fake_init (gpointer data)
{
  (void) data;
  return 0;
}

static gint
fake_blit (rga_info_t * src, rga_info_t * dst, gpointer data)
{
  (void) src;
  (void) dst;
  (void) data;
  return -1;
}

static gint
fake_process (const GstMppRgaIm2dRequest * request, gpointer data)
{
  *(GstMppRgaIm2dRequest *) data = *request;
  return IM_STATUS_SUCCESS;
}

static const GstMppRgaBackendOps fake_ops = {
  .probe = fake_probe,
  .init = fake_init,
  .blit = fake_blit,
  .process = fake_process,
};

typedef struct
{
  GstRgaConvert *element;
  GstAllocator *allocator;
  GstMppRgaBackend *backend;
  GstMppRgaIm2dRequest last;    /* the job that finished the frame */
} Converter;

static void
converter_init (Converter * converter, gboolean fit)
{
  memset (converter, 0, sizeof (*converter));
  converter->backend = gst_mpp_rga_backend_new (&fake_ops, &converter->last);
  converter->allocator = g_object_new (memfd_allocator_get_type (), NULL);
  gst_object_ref_sink (converter->allocator);
  converter->element = g_object_new (GST_TYPE_RGA_CONVERT, "fit", fit, NULL);
  gst_object_ref_sink (converter->element);
  gst_rga_convert_set_backend_for_test (converter->element, converter->backend);
  gst_rga_convert_set_allocator_for_test (converter->element,
      converter->allocator);
}

static void
converter_clear (Converter * converter)
{
  gst_object_unref (converter->element);
  gst_mpp_rga_backend_free (converter->backend);
  gst_object_unref (converter->allocator);
}

static GstCaps *
nv12_caps (Size size, gboolean dmabuf)
{
  g_autofree gchar *string = g_strdup_printf ("video/x-raw%s,format=NV12,"
      "width=%u,height=%u,framerate=30/1,interlace-mode=progressive,"
      "pixel-aspect-ratio=1/1", dmabuf ? "(memory:DMABuf)" : "", size.width,
      size.height);

  return gst_caps_from_string (string);
}

static GstBuffer *
new_frame (GstAllocator * allocator, Size size)
{
  GstBuffer *buffer;
  GstVideoInfo info;

  gst_video_info_set_format (&info, GST_VIDEO_FORMAT_NV12, size.width,
      size.height);
  buffer = gst_buffer_new_allocate (allocator, info.size, NULL);
  gst_buffer_add_video_meta_full (buffer, GST_VIDEO_FRAME_FLAG_NONE,
      GST_VIDEO_FORMAT_NV12, size.width, size.height, 2, info.offset,
      info.stride);
  GST_BUFFER_PTS (buffer) = 0;
  GST_BUFFER_DURATION (buffer) = GST_SECOND / 30;
  return buffer;
}

static void
fail_unless_counters_zero (GstElement * element, const gchar * where)
{
  static const gchar *names[] = { "conversion-fallback-frames",
    "conversion-dropped-frames", "layout-rejections"
  };

  for (guint i = 0; i < G_N_ELEMENTS (names); i++) {
    guint64 value;

    g_object_get (element, names[i], &value, NULL);
    fail_unless (value == 0, "%s: %s is %" G_GUINT64_FORMAT, where, names[i],
        value);
  }
}

/* One frame through camera -> rgaconvert -> caps -> encoder. `label` is the
 * camera's colorimetry, if it has one, and names a full range. */
static void
encode_one (const gchar * codec, Size size, gboolean fit, gboolean dmabuf,
    const gchar * label)
{
  const Size camera = { 1920, 1080 };
  g_autofree gchar *where = g_strdup_printf ("%ux%u %s fit=%d dmabuf=%d",
      size.width, size.height, codec, fit, dmabuf);
  g_autoptr (GstCaps) caps = nv12_caps (size, dmabuf);
  GstCaps *camera_caps = nv12_caps (camera, TRUE);
  GstElement *bin = gst_bin_new (NULL);
  GstElement *filter = gst_element_factory_make ("capsfilter", NULL);
  GstElement *encoder = gst_element_factory_make (codec, NULL);
  GstBuffer *encoded;
  GstFlowReturn flow;
  Converter converter;
  GstHarness *h;
  GstPad *pad;

  mpp_mock_reset ();
  converter_init (&converter, fit);
  fail_unless (filter && encoder);
  g_object_set (filter, "caps", caps, NULL);
  g_object_set (encoder, "level", g_str_equal (codec, "mpph265enc") ? 153 : 51,
      NULL);
  gst_bin_add_many (GST_BIN (bin), gst_object_ref (converter.element), filter,
      encoder, NULL);
  fail_unless (gst_element_link_many (GST_ELEMENT (converter.element), filter,
          encoder, NULL));
  pad = gst_element_get_static_pad (GST_ELEMENT (converter.element), "sink");
  gst_element_add_pad (bin, gst_ghost_pad_new ("sink", pad));
  gst_object_unref (pad);
  pad = gst_element_get_static_pad (encoder, "src");
  gst_element_add_pad (bin, gst_ghost_pad_new ("src", pad));
  gst_object_unref (pad);

  h = gst_harness_new_with_element (bin, "sink", "src");
  if (label)
    gst_caps_set_simple (camera_caps, "colorimetry", G_TYPE_STRING, label,
        NULL);
  gst_harness_set_src_caps (h, camera_caps);
  flow = gst_harness_push (h, new_frame (converter.allocator, camera));
  fail_unless (flow == GST_FLOW_OK, "%s: refused with %s", where,
      gst_flow_get_name (flow));
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  encoded = gst_harness_try_pull (h);
  fail_unless (encoded != NULL, "%s: nothing was encoded", where);
  gst_buffer_unref (encoded);

  fail_unless_equals_int (converter.last.dst_width, size.width);
  fail_unless_equals_int (converter.last.dst_height, size.height);
  fail_unless (converter.last.dst_wstride == (gint) GST_ROUND_UP_16 (size.width),
      "%s: RGA was given a row of %d", where, converter.last.dst_wstride);
  fail_unless_equals_int (mpp_mock_last_cfg_s32 ("prep:hor_stride"),
      converter.last.dst_wstride);
  fail_unless_equals_int (mpp_mock_last_cfg_s32 ("prep:ver_stride"),
      converter.last.dst_hstride);
  fail_unless_equals_int (mpp_mock_last_cfg_s32 ("prep:range"),
      label ? MPP_FRAME_RANGE_JPEG : G_MININT32);
  fail_unless_counters_zero (GST_ELEMENT (converter.element), where);
  fail_unless_counters_zero (encoder, where);

  gst_harness_teardown (h);
  gst_object_unref (bin);
  converter_clear (&converter);
}

GST_START_TEST (test_frames_reach_the_encoder_at_every_common_size)
{
  Size size = sizes[__i__];

  encode_one ("mpph264enc", size, TRUE, FALSE, NULL);
  if (__i__ < VARIANT_SIZES) {
    encode_one ("mpph265enc", size, TRUE, FALSE, NULL);
    encode_one ("mpph264enc", size, TRUE, TRUE, NULL);
    encode_one ("mpph264enc", size, FALSE, FALSE, NULL);
  }
}

GST_END_TEST;

GST_START_TEST (test_full_range_label_without_primaries_reaches_the_encoder)
{
  /* What mppvideodec says about a stream that names everything else. */
  encode_one ("mpph264enc", sizes[0], TRUE, FALSE, "1:3:5:0");
}

GST_END_TEST;

/* Let the converter settle on an output pool for `query` and convert `input`
 * into one of its buffers. */
static GstBuffer *
convert_into_offer (Converter * converter, GstQuery * query, Size from,
    GstBuffer * input, Size size, gboolean dmabuf)
{
  GstBaseTransform *base = GST_BASE_TRANSFORM (converter->element);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  g_autoptr (GstCaps) in_caps = nv12_caps (from, TRUE);
  g_autoptr (GstCaps) out_caps = nv12_caps (size, dmabuf);
  GstBufferPool *pool = NULL;
  GstBuffer *output = NULL;
  GstFlowReturn flow;

  fail_unless (klass->set_caps (base, in_caps, out_caps));
  fail_unless (klass->decide_allocation (base, query));
  gst_query_parse_nth_allocation_pool (query, 0, &pool, NULL, NULL, NULL);
  fail_unless (gst_buffer_pool_set_active (pool, TRUE));
  fail_unless_equals_int (gst_buffer_pool_acquire_buffer (pool, &output, NULL),
      GST_FLOW_OK);
  flow = klass->transform (base, input, output);
  fail_unless (flow == GST_FLOW_OK, "%ux%u refused with %s", size.width,
      size.height, gst_flow_get_name (flow));
  fail_unless_equals_int (converter->last.dst_width, size.width);
  fail_unless_equals_int (converter->last.dst_height, size.height);
  fail_unless (gst_buffer_pool_set_active (pool, FALSE));
  gst_object_unref (pool);
  return output;
}

typedef struct
{
  Converter program, preview;
  GstHarness *encoder;
  GstBuffer *camera;
  /* Previews already drawn, by long side minus short and orientation. */
  gboolean seen[2][2][641];
  guint programs, previews, too_small;
} Engine;

static GstQuery *
encoder_offer (Engine * engine, Size size, guint * padding)
{
  g_autoptr (GstCaps) caps = nv12_caps (size, FALSE);
  GstQuery *query = gst_query_new_allocation (caps, TRUE);
  const GstStructure *params;
  guint index;

  fail_unless (gst_pad_peer_query (engine->encoder->srcpad, query));
  fail_unless (gst_query_find_allocation_meta (query, GST_VIDEO_META_API_TYPE,
          &index));
  gst_query_parse_nth_allocation_meta (query, index, &params);
  fail_unless (gst_structure_get_uint (params, "padding-right", padding));
  return query;
}

/* The preview fills 640x360 along the program's longer side and rounds the
 * other one down to even. Within half a percent of 16:9 it is 640x360. */
static Size
preview_of (Size program)
{
  guint64 x = MAX (program.width, program.height);
  guint64 y = MIN (program.width, program.height);
  guint64 a = 640 * y, b = 360 * x;
  Size box = { 640, 360 };

  if ((MAX (a, b) - MIN (a, b)) * 200 >= MAX (a, b)) {
    if (a > b)
      box.width = (b / y) & ~1;
    else
      box.height = (a / x) & ~1;
  }
  return program.width < program.height ?
      (Size) { box.height, box.width } : box;
}

static void
program_and_preview (Engine * engine, Size size)
{
  const Size camera = { 1920, 1080 };
  Size small = preview_of (size);
  gboolean tall = small.width < small.height;
  guint width = tall ? small.height : small.width;
  gboolean *seen = &engine->seen[tall][width == 640][width == 640 ?
      (tall ? small.width : small.height) : width];
  GstBuffer *frame, *preview;
  GstQuery *query;
  guint padding;

  query = encoder_offer (engine, size, &padding);
  frame = convert_into_offer (&engine->program, query, camera, engine->camera,
      size, FALSE);
  gst_query_unref (query);
  fail_unless_equals_int (engine->program.last.dst_wstride,
      size.width + padding);
  fail_unless_equals_int (engine->program.last.dst_wstride % 16, 0);
  engine->programs++;

  if (!*seen && MIN (small.width, small.height) < FIT_MIN_SIDE) {
    /* Refused with the caps, before any frame. */
    GstBaseTransform *base = GST_BASE_TRANSFORM (engine->preview.element);
    g_autoptr (GstCaps) in_caps = nv12_caps (size, TRUE);
    g_autoptr (GstCaps) out_caps = nv12_caps (small, FALSE);

    fail_if (GST_BASE_TRANSFORM_GET_CLASS (base)->set_caps (base, in_caps,
            out_caps));
    engine->too_small++;
  } else if (!*seen) {
    query = encoder_offer (engine, small, &padding);
    preview = convert_into_offer (&engine->preview, query, size, frame, small,
        FALSE);
    gst_query_unref (query);
    fail_unless_equals_int (engine->preview.last.dst_wstride,
        small.width + padding);
    gst_buffer_unref (preview);
    engine->previews++;
  }
  *seen = TRUE;
  gst_buffer_unref (frame);
}

GST_START_TEST (test_every_engine_size_fits_the_encoder_offer)
{
  /* The engine fits a camera's shape inside a tier: one side is the tier's,
   * the other any even length from 128 up. Either side can be the taller. */
  const Size camera = { 1920, 1080 };
  Size tier = tiers[__i__];
  Engine engine = { 0, };

  mpp_mock_reset ();
  converter_init (&engine.program, TRUE);
  converter_init (&engine.preview, TRUE);
  engine.camera = new_frame (engine.program.allocator, camera);
  engine.encoder = gst_harness_new ("mpph264enc");
  gst_harness_set_src_caps (engine.encoder, nv12_caps (camera, FALSE));

  for (guint side = 128; side <= tier.width; side += 2) {
    program_and_preview (&engine, (Size) {side, tier.height});
    program_and_preview (&engine, (Size) {tier.height, side});
  }
  for (guint side = 128; side <= tier.height; side += 2) {
    program_and_preview (&engine, (Size) {tier.width, side});
    program_and_preview (&engine, (Size) {side, tier.width});
  }
  fail_unless_equals_int (engine.programs,
      tier.width + tier.height - 2 * 128 + 4);
  fail_unless (engine.previews > 100);
  /* Only a picture more than 9.4 times as long as wide gets there. */
  fail_unless_equals_int (engine.too_small > 0, tier.width * 10 > 128 * 94);
  fail_unless_counters_zero (GST_ELEMENT (engine.program.element), "program");
  fail_unless_counters_zero (GST_ELEMENT (engine.preview.element), "preview");

  gst_buffer_unref (engine.camera);
  gst_harness_teardown (engine.encoder);
  converter_clear (&engine.program);
  converter_clear (&engine.preview);
}

GST_END_TEST;

GST_START_TEST (test_padded_pools_keep_working_at_every_common_size)
{
  /* Without an encoder offer the converter uses its own pool, and a second
   * converter downstream offers one. Both already pad rows and lines. */
  const Size camera = { 1920, 1080 };
  Size size = sizes[__i__];

  for (guint downstream = 0; downstream < 2; downstream++) {
    g_autoptr (GstCaps) caps = nv12_caps (size, TRUE);
    GstQuery *query = gst_query_new_allocation (caps, TRUE);
    Converter converter, peer;
    GstBuffer *input, *output;

    converter_init (&converter, TRUE);
    converter_init (&peer, TRUE);
    if (downstream) {
      GstBaseTransform *base = GST_BASE_TRANSFORM (peer.element);

      fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->propose_allocation
          (base, NULL, query));
    }
    input = new_frame (converter.allocator, camera);
    output = convert_into_offer (&converter, query, camera, input, size, TRUE);
    fail_unless_equals_int (converter.last.dst_wstride,
        GST_ROUND_UP_16 (size.width));
    fail_unless_equals_int (converter.last.dst_hstride,
        GST_ROUND_UP_16 (size.height));
    gst_buffer_unref (output);
    gst_buffer_unref (input);
    gst_query_unref (query);
    converter_clear (&converter);
    converter_clear (&peer);
  }
}

GST_END_TEST;

static Suite *
rgaconvert_encoder_suite (void)
{
  Suite *suite = suite_create ("rgaconvert-encoder");
  TCase *test_case = tcase_create ("sizes");

  tcase_set_timeout (test_case, 120);
  tcase_add_loop_test (test_case,
      test_frames_reach_the_encoder_at_every_common_size, 0,
      G_N_ELEMENTS (sizes));
  tcase_add_test (test_case,
      test_full_range_label_without_primaries_reaches_the_encoder);
  tcase_add_loop_test (test_case, test_every_engine_size_fits_the_encoder_offer,
      0, G_N_ELEMENTS (tiers));
  tcase_add_loop_test (test_case,
      test_padded_pools_keep_working_at_every_common_size, 0,
      G_N_ELEMENTS (sizes));
  suite_add_tcase (suite, test_case);
  return suite;
}

GST_CHECK_MAIN (rgaconvert_encoder);
