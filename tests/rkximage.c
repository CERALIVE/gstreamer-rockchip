/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Exercise the sink's static functions without a DRM device or X server. */
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include "../gst/rkximage/ximagesink.h"

static drmModeRes resources;
static uint32_t prop_id = 1;
static uint64_t blob_id = 2;
static drmModeObjectProperties properties = { 1, &prop_id, &blob_id };
static drmModePropertyRes in_formats = { .name = "IN_FORMATS" };
static drmModePropertyBlobRes formats_blob;

#define drmModeGetResources(fd) ((void) (fd), &resources)
#define drmModeObjectGetProperties(fd, id, type) \
    ((void) (fd), (void) (id), &properties)
#define drmModeGetProperty(fd, id) (&in_formats)
#define drmModeGetPropertyBlob(fd, id) (&formats_blob)
#define drmModeFreeResources(ptr) ((void) (ptr))
#define drmModeFreeObjectProperties(ptr) ((void) (ptr))
#define drmModeFreeProperty(ptr) ((void) (ptr))
#define drmModeFreePropertyBlob(ptr) ((void) (ptr))

#include "../gst/rkximage/gstkmsallocator.h"

static GstVideoRectangle destination;

#define gst_kms_memory_get_fb_id(mem) 1
#define XSetForeground(d, gc, color) ((void) (d), (void) (color))
#define XFillRectangle(d, win, gc, x, y, w, h) ((void) (win))
#define XGetWindowAttributes(d, win, attr) \
    ((void) (d), *(attr) = (XWindowAttributes) { .width = 2048, .height = 1200 })
#define XTranslateCoordinates(d, win, root, x, y, dx, dy, child) \
    (*(dx) = 8, *(dy) = 12, *(child) = None)
#define drmModeSetPlane(fd, plane, crtc, fb, flags, x, y, w, h, sx, sy, sw, sh) \
    record_plane (x, y, w, h, sx, sy, sw, sh)

static int
record_plane (int x, int y, int w, int h, guint sx, guint sy, guint sw, guint sh)
{
  g_assert_cmpuint (sx, ==, 4 << 16);
  g_assert_cmpuint (sy, ==, 6 << 16);
  g_assert_cmpuint (sw, ==, 600 << 16);
  g_assert_cmpuint (sh, ==, 450 << 16);
  destination = (GstVideoRectangle) { x, y, w, h };
  return 0;
}

#include "../gst/rkximage/ximagesink.c"

static void
test_modifier_mask (void)
{
  struct FormatBlob {
    struct drm_format_modifier_blob header;
    guint32 formats[72];
    struct drm_format_modifier modifier;
  } data = { 0 };
  static const struct {
    guint index;
    guint64 mask;
    gboolean supported;
  } cases[] = {
    {0, 1, TRUE},
    {31, 0x80000000ULL, TRUE},
    {31, 0x8000000000000000ULL, FALSE},
    {32, 0x100000000ULL, TRUE},
    {32, 1, FALSE},
    {63, 0x8000000000000000ULL, TRUE},
    {63, 0x80000000ULL, FALSE},
    {64, 1, FALSE},
  };
  GstRkXImageSink sink = { 0 };
  drmModePlane plane = { 0 };
  gboolean linear, afbc, rfbc;
  guint offset, i;

  data.header.count_formats = G_N_ELEMENTS (data.formats);
  data.header.formats_offset = G_STRUCT_OFFSET (struct FormatBlob, formats);
  data.header.count_modifiers = 1;
  data.header.modifiers_offset = G_STRUCT_OFFSET (struct FormatBlob, modifier);
  data.modifier.modifier = DRM_FORMAT_MOD_LINEAR;
  formats_blob.data = &data;
  formats_blob.length = sizeof (data);

  for (offset = 0; offset <= 7; offset += 7) {
    data.modifier.offset = offset;
    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
      guint index = offset + cases[i].index;

      g_test_message ("offset %u, index %u, case %u", offset, index, i);
      data.formats[index] = DRM_FORMAT_NV12;
      data.modifier.formats = cases[i].mask;
      check_fbc (&sink, &plane, DRM_FORMAT_NV12, &linear, &afbc, &rfbc);
      g_assert_cmpint (linear, ==, cases[i].supported);
      data.formats[index] = 0;
    }
  }
  formats_blob.data = NULL;
}

static void
test_aspect_ratio (void)
{
  GstRkXImageSink *sink = g_object_new (GST_TYPE_X_IMAGE_SINK, NULL);
  GstXWindow window = { .width = 2048, .height = 1200 };
  GstXContext context = { 0 };
  GstVideoCropMeta *crop;

  sink->xwindow = &window;
  sink->xcontext = &context;
  sink->hdisplay = 2048;
  sink->vdisplay = 1200;
  sink->mm_width = 512;
  sink->mm_height = 300;
  sink->render_rect = (GstVideoRectangle) { 40, 20, 1920, 1080 };
  gst_video_info_set_format (&sink->vinfo, GST_VIDEO_FORMAT_NV12, 640, 480);
  sink->last_buffer = gst_buffer_new_allocate (NULL, 1, NULL);
  crop = gst_buffer_add_video_crop_meta (sink->last_buffer);
  crop->x = 4;
  crop->y = 6;
  crop->width = 600;
  crop->height = 450;

  /* Default: center 4:3 within the render rectangle at window offset (8,12). */
  g_assert_true (gst_x_image_sink_ximage_put (sink, NULL));
  g_assert_cmpint (destination.w, ==, 1440);
  g_assert_cmpint (destination.h, ==, 1080);
  g_assert_cmpint (destination.x, ==, 288);
  g_assert_cmpint (destination.y, ==, 32);

  g_object_set (sink, "force-aspect-ratio", FALSE, NULL);
  g_assert_true (gst_x_image_sink_ximage_put (sink, NULL));
  g_assert_cmpint (destination.w, ==, 1920);
  g_assert_cmpint (destination.h, ==, 1080);
  g_assert_cmpint (destination.x, ==, 48);
  g_assert_cmpint (destination.y, ==, 32);

  sink->xwindow = NULL;
  sink->xcontext = NULL;
  gst_object_unref (sink);
}

int
main (int argc, char **argv)
{
  g_setenv ("KMSSINK_DISABLE_VSYNC", "1", TRUE);
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/rkximage/mask", test_modifier_mask);
  g_test_add_func ("/rkximage/aspect", test_aspect_ratio);
  return g_test_run ();
}
