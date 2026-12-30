/*
 * Copyright 2026 CERALIVE <contact@ceralive.tv>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#define _GNU_SOURCE
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <gst/check/gstcheck.h>
#include <rga/im2d.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../gst/rockchipmpp/gstmpp.h"

typedef struct
{
  guint blits;
  rga_info_t source;
} FakeRga;

typedef struct
{
  guint alignment;
  guint offset8;
} AlignmentWarnings;

static GstMppRgaBackend *default_backend;
static guint default_backend_lookups;

GstMppRgaBackend *
__wrap_gst_mpp_rga_backend_get_default (void)
{
  default_backend_lookups++;
  return default_backend;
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
  FakeRga *fake = data;

  (void) dst;
  fake->blits++;
  fake->source = *src;
  return 0;
}

static void
capture_warning (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  AlignmentWarnings *warnings = data;
  const gchar *text = gst_debug_message_get (message);

  (void) category;
  (void) file;
  (void) function;
  (void) line;
  (void) object;
  if (level == GST_LEVEL_WARNING && text && strstr (text, "address offset")) {
    warnings->alignment++;
    if (strstr (text, "address offset 8"))
      warnings->offset8++;
  }
}

static GstBuffer *
new_system_buffer (gsize offset, gpointer * expected_address)
{
  guint8 *allocation = g_malloc0 (1024 + 31);
  guint8 *aligned = (guint8 *) (((guintptr) allocation + 15) & ~(guintptr) 15);
  GstBuffer *buffer = gst_buffer_new ();
  GstMemory *memory = gst_memory_new_wrapped (0, aligned, 1024 + 16, offset,
      1024, allocation, g_free);

  *expected_address = aligned + offset;
  gst_buffer_append_memory (buffer, memory);
  return buffer;
}

static GstMemory *
new_dma_memory (gsize size)
{
  GstAllocator *allocator = gst_dmabuf_allocator_new ();
  GstMemory *memory;
  gint fd = memfd_create ("rga-alignment", MFD_CLOEXEC);

  fail_unless (fd >= 0);
  fail_unless_equals_int (ftruncate (fd, size), 0);
  memory = gst_dmabuf_allocator_alloc (allocator, fd, size);
  gst_object_unref (allocator);
  fail_unless (memory != NULL);
  return memory;
}

static gboolean
check_system_request (const FakeRga * fake, gpointer expected_address)
{
  return fake->source.virAddr == expected_address && fake->source.fd == 0 &&
      fake->source.rect.width == 16 && fake->source.rect.height == 16 &&
      fake->source.rect.wstride == 16 && fake->source.rect.hstride == 16 &&
      fake->source.rect.format == RK_FORMAT_YCbCr_420_SP;
}

GST_START_TEST (test_system_memory_alignment_warning_preserves_conversion)
{
  GstMppRgaBackendOps ops = {
    .probe = fake_probe,
    .init = fake_init,
    .blit = fake_blit,
  };
  FakeRga fake = { 0 };
  GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&ops, &fake);
  GstVideoInfo src_info, dst_info;
  rga_info_t unaligned_request = { 0, };
  gboolean conversions_ok = TRUE;
  gboolean requests_ok = TRUE;
  gpointer unaligned_address, aligned_address;
  GstBuffer *unaligned = new_system_buffer (8, &unaligned_address);
  GstBuffer *aligned = new_system_buffer (0, &aligned_address);
  GstBuffer *dma = gst_buffer_new ();
  GstMemory *dma_memory = new_dma_memory (1024);
  GstMemory *output = new_dma_memory (1024);
  AlignmentWarnings warnings = { 0, };
  guint aligned_warnings, dma_warnings;
  guint i;

  fail_unless_equals_int ((guintptr) unaligned_address & 15, 8);
  fail_unless_equals_int ((guintptr) aligned_address & 15, 0);
  gst_buffer_append_memory (dma, dma_memory);
  fail_unless (gst_video_info_set_format (&src_info, GST_VIDEO_FORMAT_NV12,
          16, 16));
  fail_unless (gst_video_info_set_format (&dst_info, GST_VIDEO_FORMAT_NV12,
          16, 16));
  g_unsetenv ("GST_MPP_NO_RGA");
  default_backend = backend;
  gst_mpp_init_debug_category ();
  gst_debug_set_threshold_for_name ("mpp", GST_LEVEL_WARNING);
  gst_debug_add_log_function (capture_warning, &warnings, NULL);
  fail_unless_equals_int (gst_mpp_rga_convert (aligned, &src_info,
          output, &dst_info, 0, GST_MPP_RGA_OP_ENCODE_CONVERT, NULL),
      GST_MPP_RGA_SUCCESS);
  aligned_warnings = warnings.alignment;
  fail_unless_equals_int (fake.blits, 1);
  fail_unless (check_system_request (&fake, aligned_address));
  fake.blits = 0;

  {
    GstMppRgaResult result = gst_mpp_rga_convert (dma, &src_info,
        output, &dst_info, 0, GST_MPP_RGA_OP_ENCODE_CONVERT, NULL);

    conversions_ok &= result == GST_MPP_RGA_SUCCESS;
    requests_ok &= fake.blits == 1;
    if (result == GST_MPP_RGA_SUCCESS && fake.blits == 1)
      requests_ok &= fake.source.fd == gst_dmabuf_memory_get_fd (dma_memory) &&
          fake.source.virAddr == NULL;
  }
  dma_warnings = warnings.alignment;
  fake.blits = 0;

  for (i = 0; i < 10; i++) {
    GstMppRgaResult result = gst_mpp_rga_convert (unaligned, &src_info,
        output, &dst_info, 0, GST_MPP_RGA_OP_ENCODE_CONVERT, NULL);

    conversions_ok &= result == GST_MPP_RGA_SUCCESS;
    requests_ok &= fake.blits == i + 1;
    if (result == GST_MPP_RGA_SUCCESS && fake.blits == i + 1) {
      requests_ok &= check_system_request (&fake, unaligned_address);
      if (i == 0)
        unaligned_request = fake.source;
      else
        requests_ok &= memcmp (&fake.source, &unaligned_request,
            sizeof (unaligned_request)) == 0;
    }
  }

  gst_debug_remove_log_function (capture_warning);
  gst_memory_unref (output);
  gst_buffer_unref (unaligned);
  gst_buffer_unref (aligned);
  gst_buffer_unref (dma);
  gst_mpp_rga_backend_free (backend);
  fail_unless (conversions_ok, "RGA refused an input picture");
  fail_unless (requests_ok, "backend request differed from the input memory");
  fail_unless (aligned_warnings == 0 && dma_warnings == 0,
      "aligned warnings=%u DMA warnings=%u", aligned_warnings, dma_warnings);
  fail_unless_equals_int (warnings.alignment, 1);
  fail_unless_equals_int (warnings.offset8, 1);
}
GST_END_TEST;

GST_START_TEST (test_disabled_rga_does_not_acquire_default_backend)
{
  GstMppRgaBackendOps ops = {
    .probe = fake_probe,
    .init = fake_init,
    .blit = fake_blit,
  };
  FakeRga fake = { 0 };
  GstMppRgaBackend *backend = gst_mpp_rga_backend_new (&ops, &fake);
  GstVideoInfo src_info, dst_info;
  gpointer address;
  GstBuffer *input = new_system_buffer (0, &address);
  gpointer unaligned_address;
  GstBuffer *unaligned = new_system_buffer (8, &unaligned_address);
  AlignmentWarnings warnings = { 0, };
  GstMemory *output = new_dma_memory (1024);
  GstMppRgaResult result, unaligned_result;
  guint lookups;

  fail_unless_equals_int ((guintptr) address & 15, 0);
  fail_unless_equals_int ((guintptr) unaligned_address & 15, 8);
  fail_unless (gst_video_info_set_format (&src_info, GST_VIDEO_FORMAT_NV12,
          16, 16));
  fail_unless (gst_video_info_set_format (&dst_info, GST_VIDEO_FORMAT_NV12,
          16, 16));
  gst_mpp_init_debug_category ();
  g_setenv ("GST_MPP_NO_RGA", "1", TRUE);
  default_backend = backend;
  default_backend_lookups = 0;

  gst_debug_set_threshold_for_name ("mpp", GST_LEVEL_WARNING);
  gst_debug_add_log_function (capture_warning, &warnings, NULL);
  result = gst_mpp_rga_convert (input, &src_info, output, &dst_info, 0,
      GST_MPP_RGA_OP_ENCODE_CONVERT, NULL);
  unaligned_result = gst_mpp_rga_convert (unaligned, &src_info, output,
      &dst_info, 0, GST_MPP_RGA_OP_ENCODE_CONVERT, NULL);
  gst_debug_remove_log_function (capture_warning);
  lookups = default_backend_lookups;
  gst_memory_unref (output);
  gst_buffer_unref (input);
  gst_buffer_unref (unaligned);
  gst_mpp_rga_backend_free (backend);
  fail_unless_equals_int (result, GST_MPP_RGA_UNAVAILABLE);
  fail_unless_equals_int (unaligned_result, GST_MPP_RGA_UNAVAILABLE);
  fail_unless (lookups == 0,
      "disabled RGA must not acquire the default backend");
  fail_unless_equals_int (warnings.alignment, 0);
}
GST_END_TEST;

int
main (int argc, char **argv)
{
  Suite *suite = suite_create ("rga-alignment");
  TCase *test_case = tcase_create ("alignment");
  SRunner *runner;
  int failed;
  gboolean disabled_test;

  gst_check_init (&argc, &argv);
  suite_add_tcase (suite, test_case);
  disabled_test = g_getenv ("RGA_ALIGNMENT_DISABLED") != NULL;
  if (disabled_test)
    tcase_add_test (test_case, test_disabled_rga_does_not_acquire_default_backend);
  else
    tcase_add_test (test_case,
        test_system_memory_alignment_warning_preserves_conversion);
  runner = srunner_create (suite);
  srunner_run_all (runner, CK_NORMAL);
  failed = srunner_ntests_failed (runner);
  srunner_free (runner);
  return failed ? 1 : 0;
}
