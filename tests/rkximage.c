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

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/rkximage/mask", test_modifier_mask);
  return g_test_run ();
}
