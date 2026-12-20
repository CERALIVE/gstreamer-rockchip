#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>
#include <gst/video/gstvideometa.h>
#include <gst/video/gstvideopool.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rga/im2d.h>

#include "../../gst/rockchiprga/gstrgaconvert.h"
#include "../../gst/rockchipmpp/gstmpprgatuple.h"
/* The existing eventfd/pipe fences supply real poll readiness. Only the
 * sync_file ioctl is mocked, independently of readiness, for this test binary.
 * Atomics also cover the element-independent reaper; no FakeRga is retained. */
static gint fake_sync_status = 1;
static gint fake_sync_errno;
static gint fake_sync_interrupts;
static gint fake_sync_queries;

static int
fake_sync_ioctl (int fd, unsigned long request, void *arg)
{
  struct sync_file_info *info = arg;
  struct sync_file_info empty = { 0, };

  if (request != SYNC_IOC_FILE_INFO)
    return ioctl (fd, request, arg);
  fail_unless (memcmp (info, &empty, sizeof empty) == 0);
  g_atomic_int_inc (&fake_sync_queries);
  if (g_atomic_int_compare_and_exchange (&fake_sync_interrupts, 1, 0)) {
    errno = EINTR;
    return -1;
  }
  if (g_atomic_int_get (&fake_sync_errno)) {
    errno = g_atomic_int_get (&fake_sync_errno);
    return -1;
  }
  info->status = g_atomic_int_get (&fake_sync_status);
  info->num_fences = 1;
  return 0;
}

/* Capture the actual health key at admission, before the hardware callback
 * loses it. Concurrent submissions must not overwrite each other's keys. */
static _Thread_local GstMppRgaTupleKey admitted;

static gboolean
observe_admission (GstMppRgaTupleTable *table, const GstMppRgaTupleKey *key)
{
  admitted = *key;
  return gst_mpp_rga_tuple_should_try (table, key);
}

/* Exercise the real im2d submission below the injected hardware probe. */
#undef GST_CAT_DEFAULT
#define ioctl fake_sync_ioctl
#define gst_mpp_rga_tuple_should_try observe_admission
#include "../../gst/rockchipmpp/gstmpprgabackend.c"
#undef gst_mpp_rga_tuple_should_try
#undef ioctl
#undef GST_CAT_DEFAULT
#define GST_CAT_DEFAULT check_debug

static rga_buffer_t submitted_src;
static rga_buffer_t submitted_dst;
static guint submitted_calls;
static gint submitted_interp;
static gint submitted_usage;
static im_rect submitted_srect;
static im_rect submitted_drect;
static guint legacy_calls;
static GMutex import_lock;
static gint imported_fds[32768];
static guint import_calls, release_calls, outstanding_imports, peak_imports;
static guint failed_imports;

rga_buffer_handle_t
importbuffer_fd (int fd, im_handle_param_t * param)
{
  guint handle;

  fail_unless (param->width > 0 && param->height > 0);
  g_mutex_lock (&import_lock);
  if (failed_imports) {
    failed_imports--;
    g_mutex_unlock (&import_lock);
    return 0;
  }
  handle = ++import_calls;
  fail_unless (handle < G_N_ELEMENTS (imported_fds));
  imported_fds[handle] = dup (fd);
  fail_unless (imported_fds[handle] >= 0);
  outstanding_imports++;
  peak_imports = MAX (peak_imports, outstanding_imports);
  g_mutex_unlock (&import_lock);
  return handle;
}

IM_STATUS
releasebuffer_handle (rga_buffer_handle_t handle)
{
  g_mutex_lock (&import_lock);
  fail_unless (handle > 0 && handle <= import_calls);
  fail_unless (imported_fds[handle] >= 0, "double release: %u", handle);
  fail_unless_equals_int (close (imported_fds[handle]), 0);
  imported_fds[handle] = -1;
  release_calls++;
  outstanding_imports--;
  g_mutex_unlock (&import_lock);
  return IM_STATUS_SUCCESS;
}

rga_buffer_t
wrapbuffer_handle_t (rga_buffer_handle_t handle, int width, int height,
    int wstride, int hstride, int format)
{
  rga_buffer_t buffer = { 0, };

  buffer.handle = handle;
  buffer.width = width;
  buffer.height = height;
  buffer.wstride = wstride;
  buffer.hstride = hstride;
  buffer.format = format;
  return buffer;
}

static IM_STATUS
fake_process_opt (rga_buffer_t src, rga_buffer_t dst, rga_buffer_t pat,
    im_rect srect, im_rect drect, im_rect prect, int acquire, int *release,
    im_opt_t *opt, int usage)
{
  fail_unless_equals_int (acquire, -1);
  fail_unless (release == NULL);
  fail_unless (opt != NULL);
  fail_unless_equals_int (opt->version, RGA_CURRENT_API_HEADER_VERSION);
  fail_unless (usage & IM_SYNC);
  submitted_interp = opt->interp;
  return improcess (src, dst, pat, srect, drect, prect, usage);
}

int
c_RkRgaInit (void)
{
  return 0;
}

int
c_RkRgaBlit (rga_info_t * src, rga_info_t * dst, rga_info_t * src1)
{
  legacy_calls++;
  (void) src;
  (void) dst;
  (void) src1;
  return 0;
}

rga_buffer_t
wrapbuffer_fd_t (int fd, int width, int height, int wstride, int hstride,
    int format)
{
  rga_buffer_t buffer = { 0, };

  buffer.fd = fd;
  buffer.width = width;
  buffer.height = height;
  buffer.wstride = wstride;
  buffer.hstride = hstride;
  buffer.format = format;
  return buffer;
}

IM_STATUS
imconfig (IM_CONFIG_NAME name, uint64_t value)
{
  (void) name;
  (void) value;
  return IM_STATUS_SUCCESS;
}

IM_STATUS
improcess (rga_buffer_t src, rga_buffer_t dst, rga_buffer_t pat,
    im_rect src_rect, im_rect dst_rect, im_rect pat_rect, int usage)
{
  submitted_src = src;
  submitted_dst = dst;
  submitted_calls++;
  submitted_usage = usage;
  submitted_srect = src_rect;
  submitted_drect = dst_rect;
  if (src.handle || dst.handle) {
    guint8 value;

    fail_unless (src.handle && dst.handle);
    g_mutex_lock (&import_lock);
    fail_unless (imported_fds[src.handle] >= 0);
    fail_unless (imported_fds[dst.handle] >= 0);
    fail_unless_equals_int (pread (imported_fds[src.handle], &value, 1, 0), 1);
    fail_unless_equals_int (pwrite (imported_fds[dst.handle], &value, 1, 0), 1);
    g_mutex_unlock (&import_lock);
  }
  (void) pat;
  (void) src_rect;
  (void) pat_rect;
  (void) usage;
  return IM_STATUS_SUCCESS;
}

#define FAKE_RGA_MAX_FENCES 16

typedef struct
{
  gboolean available;
  gint process_result;
  guint process_calls;
  gboolean submit_im2d;
  GstMppRgaIm2dRequest last_request;
  GstMppRgaIm2dRequest jobs[5];
  GstMppRgaTupleKey keys[5];
  gboolean asynchronous[5];
  guint job_count;
  guint fail_job;
  guint flush_job;
  GstBaseTransform *flush_target;
  gboolean flush_before_async;
  gboolean async_supported;
  gboolean unsignalled;
  gboolean missing_fence;
  gboolean block_submit;
  gint submit_entered;
  gint submit_release;
  gint async_result;
  guint process_async_calls;
  guint fences_handed_out;
  gint fences[FAKE_RGA_MAX_FENCES];
} FakeRga;

typedef struct
{
  GstRgaConvert *convert;
  GstMppRgaBackend *backend;
} TestConvert;

static gboolean
fake_probe (gpointer user_data, GstMppRgaDriverVersion * version,
    gint * error_number)
{
  FakeRga *fake = user_data;

  if (!fake->available) {
    *error_number = ENOENT;
    return FALSE;
  }
  version->major = 1;
  version->minor = 3;
  version->revision = 11;
  g_strlcpy (version->string, "1.3.11", sizeof (version->string));
  return TRUE;
}

static gint
fake_init (gpointer user_data)
{
  (void) user_data;
  return 0;
}

static gint
fake_blit (rga_info_t * src, rga_info_t * dst, gpointer user_data)
{
  (void) src;
  (void) dst;
  (void) user_data;
  return 0;
}

static void
inject_flush_pair (GstBaseTransform *base)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);

  klass->sink_event (base, gst_event_new_flush_start ());
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
}

static void
record_request (FakeRga *fake, const GstMppRgaIm2dRequest *request,
    gboolean asynchronous)
{
  guint index = fake->job_count;

  if (index < G_N_ELEMENTS (fake->jobs)) {
    fake->keys[index] = admitted;
    fake->asynchronous[index] = asynchronous;
    fake->jobs[index] = *request;
    fake->job_count++;
  }
}

static gint
fake_process (const GstMppRgaIm2dRequest * request, gpointer user_data)
{
  FakeRga *fake = user_data;

  fake->process_calls++;
  fake->last_request = *request;
  record_request (fake, request, FALSE);
  if (fake->job_count == fake->fail_job)
    return IM_STATUS_FAILED;
  if (fake->job_count == fake->flush_job)
    inject_flush_pair (fake->flush_target);
  if (fake->submit_im2d) {
    gint status = gst_mpp_rga_real_process (request, NULL);

    fail_unless_equals_int (submitted_drect.x, request->dst_x);
    fail_unless_equals_int (submitted_drect.y, request->dst_y);
    fail_unless_equals_int (submitted_drect.width, request->dst_rect_width);
    fail_unless_equals_int (submitted_drect.height, request->dst_rect_height);
    return status;
  }
  return fake->process_result;
}

static gboolean
fake_async_supported (gpointer user_data)
{
  FakeRga *fake = user_data;

  if (fake->flush_before_async) {
    fake->flush_before_async = FALSE;
    inject_flush_pair (fake->flush_target);
  }
  return fake->async_supported;
}

/* A signalled eventfd stands in for a release fence: poll() reports POLLIN at
 * once, so the tests measure ownership and ordering rather than timing. */
static gint
fake_process_async (const GstMppRgaIm2dRequest * request,
    gint * release_fence_fd, gpointer user_data)
{
  FakeRga *fake = user_data;

  fake->process_async_calls++;
  record_request (fake, request, TRUE);
  if (fake->missing_fence) {
    *release_fence_fd = -1;
    return fake->async_result;
  }
  fake->last_request = *request;
  *release_fence_fd = eventfd (fake->unsignalled ? 0 : 1,
      EFD_CLOEXEC | EFD_NONBLOCK);
  fail_unless (*release_fence_fd >= 0);
  fail_unless (fake->fences_handed_out < FAKE_RGA_MAX_FENCES);
  fake->fences[fake->fences_handed_out++] = *release_fence_fd;
  if (fake->job_count == fake->flush_job)
    inject_flush_pair (fake->flush_target);
  if (fake->block_submit) {
    g_atomic_int_set (&fake->submit_entered, 1);
    while (!g_atomic_int_get (&fake->submit_release))
      g_usleep (1000);
  }
  return fake->async_result;
}

static void
fail_unless_fences_closed (const FakeRga * fake)
{
  guint i;

  for (i = 0; i < fake->fences_handed_out; i++)
    fail_unless (fcntl (fake->fences[i], F_GETFD) == -1 && errno == EBADF,
        "release fence %d (index %u) was leaked", fake->fences[i], i);
}

static const GstMppRgaBackendOps fake_ops = {
  .probe = fake_probe,
  .init = fake_init,
  .blit = fake_blit,
  .process = fake_process,
  .async_supported = fake_async_supported,
  .process_async = fake_process_async,
};

static TestConvert
test_convert_new (FakeRga * fake)
{
  TestConvert test;

  test.backend = gst_mpp_rga_backend_new (&fake_ops, fake);
  test.convert = g_object_new (GST_TYPE_RGA_CONVERT, NULL);
  rga_process_opt = fake_process_opt;
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  return test;
}

static void
test_convert_clear (TestConvert * test)
{
  gst_object_unref (test->convert);
  gst_mpp_rga_backend_free (test->backend);
}

static GstCaps *
caps_from_string (const gchar * string)
{
  GstCaps *caps = gst_caps_from_string (string);

  fail_unless (caps != NULL);
  return caps;
}

static void
set_convert_caps (GstRgaConvert * convert, const gchar * input_string,
    const gchar * output_string)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (convert);
  GstCaps *input = caps_from_string (input_string);
  GstCaps *output = caps_from_string (output_string);

  fail_unless (klass->set_caps (GST_BASE_TRANSFORM (convert), input, output));
  gst_caps_unref (input);
  gst_caps_unref (output);
}

static GstBuffer *
new_video_buffer (gboolean dmabuf, GstVideoFormat format, guint width,
    guint height, guint n_planes, const gsize * offsets, const gint * strides,
    gsize size)
{
  GstBuffer *buffer;

  if (dmabuf) {
    GstAllocator *allocator = gst_dmabuf_allocator_new ();
    GstMemory *memory;
    GError *error = NULL;
    gchar *name = NULL;
    gint fd = g_file_open_tmp ("rgaconvert-test-XXXXXX", &name, &error);

    fail_unless (fd >= 0, "%s", error ? error->message : "open failed");
    fail_unless_equals_int (ftruncate (fd, size), 0);
    g_unlink (name);
    g_clear_error (&error);
    g_free (name);
    memory = gst_dmabuf_allocator_alloc (allocator, fd, size);
    fail_unless (memory != NULL);
    buffer = gst_buffer_new ();
    gst_buffer_append_memory (buffer, memory);
    gst_object_unref (allocator);
  } else {
    buffer = gst_buffer_new_allocate (NULL, size, NULL);
  }

  fail_unless (gst_buffer_add_video_meta_full (buffer,
          GST_VIDEO_FRAME_FLAG_NONE, format, width, height, n_planes, offsets,
          strides) != NULL);
  return buffer;
}

static GstBuffer *
new_nv16_buffer (gboolean dmabuf, guint width, guint height, guint stride,
    guint hstride)
{
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, stride * hstride, };
  gint strides[GST_VIDEO_MAX_PLANES] = { stride, stride, };

  return new_video_buffer (dmabuf, GST_VIDEO_FORMAT_NV16, width, height, 2,
      offsets, strides, stride * hstride * 2);
}

static GstBuffer *
new_nv12_buffer (gboolean dmabuf, guint width, guint height, guint stride,
    guint hstride)
{
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, stride * hstride, };
  gint strides[GST_VIDEO_MAX_PLANES] = { stride, stride, };

  return new_video_buffer (dmabuf, GST_VIDEO_FORMAT_NV12, width, height, 2,
      offsets, strides, stride * hstride * 3 / 2);
}

typedef struct {
  GstDmaBufAllocator parent;
  gboolean refuse_tile;
  guint refused_tiles;
  guint tiles;
  gint tile_fd;
  GstBaseTransform *flush_on_alloc;
  gsize refuse_size;
  guint allocations;
  gint allocated_fd[3];
  guint zero_fd_at;
} TestDmaAllocator;
typedef struct { GstDmaBufAllocatorClass parent; } TestDmaAllocatorClass;
G_DEFINE_TYPE (TestDmaAllocator, test_dma_allocator, GST_TYPE_DMABUF_ALLOCATOR);

static GstMemory *
test_dma_alloc (GstAllocator * allocator, gsize size, GstAllocationParams * params)
{
  TestDmaAllocator *test = (TestDmaAllocator *) allocator;
  gboolean tile = size == 512 * 512 * 3 / 2 || size == 512 * 512 * 4;
  gchar *name = NULL;
  gint fd;
  (void) params;
  if (test->flush_on_alloc) {
    inject_flush_pair (test->flush_on_alloc);
    test->flush_on_alloc = NULL;
  }
  if (size == test->refuse_size)
    return NULL;
  if (tile) {
    if (test->refuse_tile) {
      test->refused_tiles++;
      return NULL;
    }
    test->tiles++;
  }
  fd = g_file_open_tmp ("rga-pool-test-XXXXXX", &name, NULL);
  fail_unless (fd >= 0);
  if (test->zero_fd_at == test->allocations + 1 && fd != 0) {
    fail_unless_equals_int (dup2 (fd, 0), 0);
    close (fd);
    fd = 0;
  }
  if (tile)
    test->tile_fd = fd;
  if (test->allocations < G_N_ELEMENTS (test->allocated_fd))
    test->allocated_fd[test->allocations] = fd;
  test->allocations++;
  fail_unless_equals_int (ftruncate (fd, size), 0);
  if (tile) {
    /* Fresh sparse files are already zero. A short clear of the RGB or
     * full-range Y plane must not mistake that for a painted black tile. */
    const guint8 dirty[] = {0xa5, 0xa5, 0xa5, 0xa5};
    fail_unless_equals_int (pwrite (fd, dirty, 4, size - 4), 4);
    fail_unless_equals_int (pwrite (fd, dirty, 4, 512 * 512 - 4), 4);
  }
  g_unlink (name);
  g_free (name);
  return gst_dmabuf_allocator_alloc (allocator, fd, size);
}

static void
test_dma_allocator_class_init (TestDmaAllocatorClass * klass)
{
  GST_ALLOCATOR_CLASS (klass)->alloc = test_dma_alloc;
}

static void
test_dma_allocator_init (TestDmaAllocator * allocator)
{
  (void) allocator;
}

static GstCaps *
fixate_output (GstRgaConvert * convert, GstCaps * input, GstCaps * filter)
{
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (convert);
  GstCaps *output = klass->transform_caps (GST_BASE_TRANSFORM (convert),
      GST_PAD_SINK, input, filter);

  fail_unless (output != NULL);
  fail_if (gst_caps_is_empty (output));
  return klass->fixate_caps (GST_BASE_TRANSFORM (convert), GST_PAD_SINK,
      input, output);
}

static GstMessage *
pop_error (GstBus * bus)
{
  GstMessage *message = gst_bus_timed_pop_filtered (bus, GST_SECOND,
      GST_MESSAGE_ERROR);

  fail_unless (message != NULL);
  return message;
}

static void
clear_cpu_copy_env (void)
{
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  g_unsetenv ("GST_MPP_RGA_HANDLE_CACHE");
  g_atomic_int_set (&fake_sync_status, 1);
  g_atomic_int_set (&fake_sync_errno, 0);
  g_atomic_int_set (&fake_sync_interrupts, 0);
  g_atomic_int_set (&fake_sync_queries, 0);
}

static TestDmaAllocator *
fit_allocator (TestConvert * test)
{
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);

  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test->convert, allocator);
  gst_object_unref (allocator);
  return (TestDmaAllocator *) allocator;
}

static void
check_job (const GstMppRgaIm2dRequest * job, gint x, gint y, gint w, gint h)
{
  gint sw = job->src_rect_width, sh = job->src_rect_height;
  gboolean turn = job->usage & (IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_ROT_270);
  gint dw = turn ? h : w, dh = turn ? w : h;

  fail_unless_equals_int (job->dst_x, x);
  fail_unless_equals_int (job->dst_y, y);
  fail_unless_equals_int (job->dst_rect_width, w);
  fail_unless_equals_int (job->dst_rect_height, h);
  fail_unless (sw >= 68 && sh >= 2 && w >= 68 && h >= 2);
  fail_unless (sw <= 8 * dw && dw <= 8 * sw && sh <= 8 * dh && dh <= 8 * sh);
  fail_if ((sw | sh | job->src_x | job->src_y | x | y | w | h |
          job->src_hstride | job->dst_hstride) & 1);
  fail_unless (job->src_x >= 0 && job->src_y >= 0 && x >= 0 && y >= 0);
  fail_unless (job->src_x + sw <= job->src_width &&
      job->src_y + sh <= job->src_height && x + w <= job->dst_width &&
      y + h <= job->dst_height);
  fail_unless (job->src_wstride >= job->src_width &&
      job->src_hstride >= job->src_height &&
      job->dst_wstride >= job->dst_width && job->dst_hstride >= job->dst_height);
  fail_unless_equals_int (job->src_wstride %
      (job->src_format == RK_FORMAT_BGRA_8888 ? 4 : 16), 0);
  fail_unless_equals_int (job->dst_wstride %
      (job->dst_format == RK_FORMAT_BGRA_8888 ? 4 : 16), 0);
  g_print ("JOB %dx%d -> (%d,%d,%d,%d) canvas %dx%d strides %d/%d usage %#x\n",
      sw, sh, x, y, w, h, job->dst_width, job->dst_height,
      job->src_wstride, job->dst_wstride, job->usage);
}

static void
check_bar_source (const GstMppRgaIm2dRequest *bar, const TestDmaAllocator *alloc)
{
  guint8 pixel[4];
  const guint8 bgra[] = { 0, 0, 0, 255 };

  fail_unless (alloc->tiles > 0);
  fail_unless_equals_int (bar->src_fd, alloc->tile_fd);
  fail_unless (bar->src_fd != bar->dst_fd);
  fail_unless_equals_int (bar->src_handle, 0);
  fail_unless_equals_int (bar->src_format, bar->dst_format);
  fail_unless_equals_int (bar->src_x, 0);
  fail_unless_equals_int (bar->src_y, 0);
  fail_unless_equals_int (bar->src_wstride, 512);
  fail_unless_equals_int (bar->src_hstride, 512);
  fail_unless_equals_int (bar->usage, 0);
  fail_unless_equals_int (bar->interp, IM_INTERP_DEFAULT);
  fail_unless_equals_int (bar->src_color_space_mode, IM_COLOR_SPACE_DEFAULT);
  fail_unless_equals_int (bar->dst_color_space_mode, IM_COLOR_SPACE_DEFAULT);
  fail_unless (gst_video_colorimetry_is_equal (&bar->colorspace_in,
          &bar->colorspace_out));
  fail_if (bar->csc_fallback);
  fail_unless_equals_int (pread (bar->src_fd, pixel, sizeof pixel, 0), 4);
  if (bar->src_format == RK_FORMAT_BGRA_8888) {
    fail_unless (memcmp (pixel, bgra, sizeof pixel) == 0);
  } else {
    fail_unless_equals_int (bar->src_format, RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (pixel[0],
        bar->colorspace_out.range == GST_VIDEO_COLOR_RANGE_0_255 ? 0 : 16);
    fail_unless_equals_int (pread (bar->src_fd, pixel, 2, 512 * 512), 2);
    fail_unless_equals_int (pixel[0], 128);
    fail_unless_equals_int (pixel[1], 128);
  }
}

GST_START_TEST (test_fit_rectangles_and_pixel_aspect_changes)
{
  const struct
  {
    gint width, height, p, q, crop_x, crop_w, rotation, canvas_w, canvas_h;
    gint x, y, w, h;
  } cases[] = {
    {1440, 1080, 1, 1, 0, 0, 0, 1920, 1080, 240, 0, 1440, 1080},
    {1440, 1080, 4, 3, 0, 0, 0, 1920, 1080, 0, 0, 1920, 1080},
    {1080, 1920, 1, 1, 0, 0, 0, 1920, 1080, 656, 0, 608, 1080},
    {1920, 1200, 1, 1, 0, 0, 0, 1920, 1080, 96, 0, 1728, 1080},
    {1920, 1080, 1, 1, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    /* At full height 850 * 1701/1700 = 850.5. The 1.5 pixel gap fills
     * even though nearest-even alone would round down to 850. */
    {850, 480, 1701, 1700, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    {850, 480, 851, 850, 0, 0, 0, 852, 480, 0, 0, 852, 480},
    /* Square pixels leave exactly 852 - 850 = 2, outside the strict rule.
     * x = 2 * floor(2/4) = 0, so both spare pixels go on the right. */
    {850, 480, 1, 1, 0, 0, 0, 852, 480, 0, 0, 850, 480},
    /* Full width keeps h = 1078. The gap is 1080 - 1078 = 2, so
     * y = 2 * floor(2/4) = 0, not 1. Both spare rows go below. */
    {1920, 1078, 1, 1, 0, 0, 0, 1920, 1080, 0, 0, 1920, 1078},
    {1920, 1080, 1, 1, 240, 1440, 0, 1920, 1080, 240, 0, 1440, 1080},
    {1920, 1080, 1, 1, 0, 0, 90, 1920, 1080, 656, 0, 608, 1080},
    {1440, 1080, 4, 3, 0, 0, 270, 1920, 1080, 656, 0, 608, 1080},
    {1918, 1080, 1, 1, 0, 0, 0, 1920, 1080, 0, 0, 1918, 1080},
    {1920, 1080, 1, 1, 0, 0, 0, 1080, 1920, 0, 656, 1080, 608},
    {4096, 4096, G_MAXINT, G_MAXINT - 1, 0, 0, 0, 4096, 4096, 0, 0, 4096, 4096},
  };
  const gchar *formats[] = { "NV12", "BGRA" };
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBus *bus = gst_bus_new ();
  TestDmaAllocator *allocator = fit_allocator (&test);
  FakeRga painting = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert painter = test_convert_new (&painting);
  TestDmaAllocator *paint_alloc = fit_allocator (&painter);
  guint i, j;

  gst_element_set_bus (GST_ELEMENT (base), bus);
  g_object_set (base, "fit", TRUE, NULL);
  allocator->refuse_tile = TRUE;
  g_object_set (painter.convert, "fit", TRUE, "interpolation", IM_INTERP_LINEAR,
      NULL);
  for (j = 0; j < G_N_ELEMENTS (formats); j++) {
    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
      const gint cw = cases[i].canvas_w, ch = cases[i].canvas_h;
      gint width = cases[i].width, height = cases[i].height;
      g_autofree gchar *src = g_strdup_printf ("video/x-raw(memory:DMABuf),"
          "format=NV12,width=%d,height=%d,pixel-aspect-ratio=%d/%d",
          width, height, cases[i].p, cases[i].q);
      g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
          "format=%s,width=%d,height=%d,pixel-aspect-ratio=1/1",
          formats[j], cw, ch);
      gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
      gint strides[GST_VIDEO_MAX_PLANES] = { GST_ROUND_UP_4 (cw) * 4, };
      GstBuffer *input = new_nv12_buffer (TRUE, width, height,
          GST_ROUND_UP_16 (width), height);
      GstBuffer *output = j ? new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA,
          cw, ch, 1, offsets, strides, strides[0] * ch) :
          new_nv12_buffer (TRUE, cw, ch, GST_ROUND_UP_16 (cw), ch);
      guint before = fake.process_calls;
      gint x, y, w, h;
      GstFlowReturn flow;

      set_convert_caps (test.convert, src, dst);
      /* The first two frames differ only in the input pixel aspect. */
      if (i != 1)
        g_object_set (base, "crop-x", cases[i].crop_x, "crop-w",
            cases[i].crop_w, "rotation", cases[i].rotation, NULL);
      /* A missing black source must still fail closed with the exact
       * computed geometry. Then exercise the same frame with a real tile. */
      flow = klass->transform (base, input, output);
      if (cases[i].w == cw && cases[i].h == ch) {
        fail_unless_equals_int (flow, GST_FLOW_OK);
        fail_unless_equals_int (fake.process_calls, before + 1);
        x = fake.last_request.dst_x;
        y = fake.last_request.dst_y;
        w = fake.last_request.dst_rect_width;
        h = fake.last_request.dst_rect_height;
      } else {
        const GstStructure *details;
        GstMessage *message;

        fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
        fail_unless_equals_int (fake.process_calls, before);
        message = pop_error (bus);
        gst_message_parse_error_details (message, &details);
        fail_unless (details && gst_structure_get (details,
                "x", G_TYPE_INT, &x, "y", G_TYPE_INT, &y,
                "width", G_TYPE_INT, &w, "height", G_TYPE_INT, &h, NULL));
        gst_message_unref (message);
      }
      fail_unless_equals_int (x, cases[i].x);
      fail_unless_equals_int (y, cases[i].y);
      fail_unless_equals_int (w, cases[i].w);
      fail_unless_equals_int (h, cases[i].h);
      set_convert_caps (painter.convert, src, dst);
      if (i != 1)
        g_object_set (painter.convert, "crop-x", cases[i].crop_x, "crop-w",
            cases[i].crop_w, "rotation", cases[i].rotation, NULL);
      painting.job_count = 0;
      before = painting.process_calls;
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (
                  painter.convert), input, output), GST_FLOW_OK);
      /* Check each exposed edge, including both 656-row horizontal bars
       * for a wide camera on a portrait canvas and single spare pairs. */
      for (guint edge = 0; edge < (guint) ((x != 0) + (w != cw) +
              (y != 0) + (h != ch)); edge++) {
        check_bar_source (&painting.jobs[edge], paint_alloc);
        fail_unless (painting.jobs[edge].src_fd !=
            gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0)));
      }
      if (w != cw && x < 68) {
        fail_unless_equals_int (painting.process_calls, before + 3);
        check_job (&painting.jobs[0], 0, w, ch, 2);
        check_job (&painting.jobs[1], 0, 0, ch, w);
        check_job (&painting.jobs[2], 0, 0, cw, ch);
        fail_unless_equals_int (painting.jobs[0].src_rect_height, 2);
        fail_unless_equals_int (painting.jobs[2].interp, IM_INTERP_DEFAULT);
        fail_unless_equals_int (painting.jobs[2].dst_color_space_mode,
            IM_COLOR_SPACE_DEFAULT);
        fail_unless (gst_video_colorimetry_is_equal (
                &painting.jobs[2].colorspace_in, &painting.jobs[2].colorspace_out));
      } else {
        guint n = 0;

        if (x)
          check_job (&painting.jobs[n++], 0, 0, x, ch);
        if (w != cw)
          check_job (&painting.jobs[n++], x + w, 0, cw - w - x, ch);
        if (y)
          check_job (&painting.jobs[n++], 0, 0, cw, y);
        if (h != ch)
          check_job (&painting.jobs[n++], 0, y + h, cw, ch - h - y);
        check_job (&painting.jobs[n++], x, y, w, h);
        fail_unless_equals_int (painting.process_calls, before + n);
      }
      g_print ("FIT %s %dx%d PAR %d/%d crop %d:%d rotation %d -> %dx%d "
          "rect (%d,%d,%d,%d) requests=%u\n", formats[j], width, height,
          cases[i].p, cases[i].q, cases[i].crop_x, cases[i].crop_w,
          cases[i].rotation, cw, ch, x, y, w, h, painting.process_calls - before);
      gst_buffer_unref (input);
      gst_buffer_unref (output);
    }
  }
  gst_element_set_bus (GST_ELEMENT (base), NULL);
  gst_object_unref (bus);
  test_convert_clear (&painter);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_full_frame_matches_default_request)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv12_buffer (TRUE, 1280, 720, 1280, 720);
  GstBuffer *output = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
  GstMppRgaIm2dRequest original;
  GParamSpec *spec = g_object_class_find_property (G_OBJECT_GET_CLASS (base),
      "fit");
  gboolean fit;

  fail_unless (spec && (spec->flags & GST_PARAM_MUTABLE_READY));
  g_object_get (base, "fit", &fit, NULL);
  fail_if (fit);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720",
      "video/x-raw(memory:DMABuf),format=NV12,width=1920,height=1080");
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  original = fake.last_request;
  fail_unless_equals_int (gst_element_set_state (GST_ELEMENT (base),
          GST_STATE_READY), GST_STATE_CHANGE_SUCCESS);
  g_object_set (base, "fit", TRUE, NULL);
  g_object_get (base, "fit", &fit, NULL);
  fail_unless (fit);
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 2);
  fail_unless (memcmp (&original, &fake.last_request, sizeof original) == 0);
  fail_unless_equals_int (gst_element_set_state (GST_ELEMENT (base),
          GST_STATE_PAUSED), GST_STATE_CHANGE_SUCCESS);
  g_object_set (base, "fit", FALSE, NULL);
  g_object_get (base, "fit", &fit, NULL);
  fail_unless (fit);
  gst_element_set_state (GST_ELEMENT (base), GST_STATE_NULL);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_colorimetry_identity)
{
  const struct { const gchar *format, *color; } cases[] = {
#if GST_CHECK_VERSION(1, 24, 0)
    {"DMA_DRM,drm-format=NV12", "bt709"},
    {"DMA_DRM,drm-format=AR24", "sRGB"},
#endif
    {"NV12", "bt709"},
    {"BGRA", "sRGB"},
  };
  const GstPadDirection directions[] = { GST_PAD_SINK, GST_PAD_SRC };
  FakeRga fake = {.available = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  guint i, j;

  g_object_set (base, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autofree gchar *text = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=1440,height=1080,framerate=30/1", cases[i].format);
    g_autoptr (GstCaps) plain = caps_from_string (text);

    for (j = 0; j < G_N_ELEMENTS (directions); j++) {
      GstPadDirection direction = directions[j];
      g_autoptr (GstCaps) caps = gst_caps_copy (plain);
      g_autoptr (GstCaps) offers = NULL;
      guint k;

      gst_caps_set_simple (caps, "colorimetry", G_TYPE_STRING, cases[i].color,
          "pixel-aspect-ratio", GST_TYPE_FRACTION, j ? 1 : 4, j ? 1 : 3, NULL);
      offers = klass->transform_caps (base, direction, caps, NULL);
      fail_if (gst_caps_is_empty (offers));
      /* Check the preferred offer, its fixation, and fixation when the
       * peer supplies the same format but omits colorimetry. */
      for (k = 0; k < 3; k++) {
        g_autoptr (GstCaps) result = k ? klass->fixate_caps (base, direction,
            caps, gst_caps_copy (k == 1 ? offers : plain)) :
            gst_caps_copy_nth (offers, 0);
        const GstStructure *s = gst_caps_get_structure (result, 0);
        const gchar *color = gst_structure_get_string (s, "colorimetry");
        gint n, d;

        fail_unless (g_strcmp0 (color, cases[i].color) == 0,
            "%s %s %s lost %s", cases[i].format, j ? "reverse" : "forward",
            k ? "fixation" : "identity", cases[i].color);
        fail_unless (gst_caps_can_intersect (result, plain));
        fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d));
        fail_unless_equals_int (n, 30);
        fail_unless_equals_int (d, 1);
        if (direction == GST_PAD_SINK) {
          fail_unless (gst_structure_get_fraction (s, "pixel-aspect-ratio",
                  &n, &d));
          fail_unless_equals_int (n, 1);
          fail_unless_equals_int (d, 1);
        } else {
          fail_if (gst_structure_has_field (s, "pixel-aspect-ratio"));
        }
      }
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_caps_both_directions)
{
  FakeRga fake = {.available = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstCaps *src = caps_from_string ("video/x-raw(memory:DMABuf),format=NV16,"
      "width=1440,height=1080,pixel-aspect-ratio=4/3,colorimetry=bt709,"
      "framerate=30/1");
  GstCaps *offers, *fixed;
  const struct { const gchar *fields; gboolean allowed; } cases[] = {
    {"format=NV12,pixel-aspect-ratio=1/1", TRUE},
    {"format=BGRA", TRUE},
    {"format=NV16", FALSE},
    {"format=NV12,pixel-aspect-ratio=4/3", FALSE},
    {"format=BGRA,width=853", FALSE},
    {"format=NV12,height=66", FALSE},
    {"format=NV12,width=4098", FALSE},
#if GST_CHECK_VERSION(1, 24, 0)
    {"format=DMA_DRM,drm-format=NV12", TRUE},
    {"format=DMA_DRM,drm-format=AR24", TRUE},
    {"format=DMA_DRM,drm-format=AB24", FALSE},
    {"format=DMA_DRM,drm-format=NV12:0x0100000000000001", FALSE},
#endif
  };
  guint i;

  g_object_set (base, "fit", TRUE, NULL);
  offers = klass->transform_caps (base, GST_PAD_SINK, src, NULL);
  for (i = 0; i < gst_caps_get_size (offers); i++) {
    GstStructure *s = gst_caps_get_structure (offers, i);
    gint n, d;

    fail_unless (gst_structure_get_fraction (s, "pixel-aspect-ratio", &n, &d));
    fail_unless_equals_int (n, 1);
    fail_unless_equals_int (d, 1);
    fail_unless (gst_structure_get_fraction (s, "framerate", &n, &d));
    fail_unless_equals_int (n, 30);
    fail_unless_equals_int (d, 1);
  }
  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autofree gchar *text = g_strconcat ("video/x-raw(memory:DMABuf),",
        cases[i].fields, ",framerate=30/1", NULL);
    GstCaps *dst = caps_from_string (text);
    GstCaps *reverse = klass->transform_caps (base, GST_PAD_SRC, dst, NULL);

    fail_unless_equals_int (gst_caps_can_intersect (offers, dst),
        cases[i].allowed);
    fail_unless_equals_int (gst_caps_is_empty (reverse), !cases[i].allowed);
    if (cases[i].allowed) {
      GstCaps *negotiated = fixate_output (test.convert, src, dst);

      fail_unless (gst_caps_can_intersect (reverse, src));
      fail_unless (klass->set_caps (base, src, negotiated));
      gst_caps_unref (negotiated);
    }
    gst_caps_unref (reverse);
    gst_caps_unref (dst);
  }
  gst_caps_unref (offers);
  fixed = fixate_output (test.convert, src, NULL);
  fail_unless (gst_caps_features_contains (gst_caps_get_features (fixed, 0),
          GST_CAPS_FEATURE_MEMORY_DMABUF));
  fail_unless_equals_string (gst_structure_get_string (
          gst_caps_get_structure (fixed, 0), "colorimetry"), "bt709");
  fail_unless (klass->set_caps (base, src, fixed));
  gst_caps_unref (fixed);
  /* Exercise a PAR-only CAPS event through the running element, not just
   * the set_caps vfunc. A rejected second frame must never reach the peer. */
  {
    GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
    GstHarness *h;

    gst_object_ref_sink (test.convert);
    gst_object_ref_sink (allocator);
    gst_rga_convert_set_allocator_for_test (test.convert, allocator);
    fake.process_result = IM_STATUS_SUCCESS;
    h = gst_harness_new_with_element (GST_ELEMENT (base), "sink", "src");
    gst_harness_set_propose_allocator (h, allocator, NULL);
    gst_harness_set_caps_str (h,
        "video/x-raw(memory:DMABuf),format=NV16,width=1440,height=1080,"
        "pixel-aspect-ratio=4/3,framerate=30/1",
        "video/x-raw(memory:DMABuf),format=NV12,width=1920,height=1080,"
        "pixel-aspect-ratio=1/1,framerate=30/1");
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    gst_buffer_unref (gst_harness_pull (h));
    gst_harness_set_src_caps_str (h,
        "video/x-raw(memory:DMABuf),format=NV16,width=1440,height=1080,"
        "pixel-aspect-ratio=1/1,framerate=30/1");
    ((TestDmaAllocator *) allocator)->refuse_tile = TRUE;
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless_equals_int (fake.process_calls, 1);
    ((TestDmaAllocator *) allocator)->refuse_tile = FALSE;
    fail_unless_equals_int (gst_harness_push (h,
            new_nv16_buffer (TRUE, 1440, 1080, 1440, 1080)), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (fake.process_calls, 4);
    check_job (&fake.last_request, 240, 0, 1440, 1080);
    gst_buffer_unref (gst_harness_pull (h));
    gst_harness_teardown (h);
  }
  gst_caps_unref (src);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_refuses_invalid_geometry)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstCaps *src = caps_from_string ("video/x-raw,format=NV12,width=68,height=68");
  GstCaps *dst = gst_caps_copy (src);
  GstBuffer *input = new_nv12_buffer (TRUE, 68, 68, 68, 68);
  GstBuffer *output = new_nv12_buffer (TRUE, 68, 68, 68, 68);
  gint p;

  g_object_set (base, "fit", TRUE, NULL);
  for (p = -1; p <= 0; p++) {
    gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION, p, 1,
        NULL);
    fail_if (klass->set_caps (base, src, dst));
  }
  gst_caps_set_simple (src, "pixel-aspect-ratio", G_TYPE_STRING,
      "2147483648/1", NULL);
  fail_if (klass->set_caps (base, src, dst));
  gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION,
      G_MAXINT, 1, NULL);
  fail_unless (klass->set_caps (base, src, dst));
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless (klass->set_caps (base, dst, dst));
  g_object_set (base, "crop-x", 68, NULL);
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  gst_caps_set_simple (src, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
      "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT, 69, NULL);
  fail_if (klass->set_caps (base, dst, src));
  gst_buffer_unref (input);
  gst_buffer_unref (output);

  /* width * PAR numerator * canvas height exceeds UINT64_MAX. The ideal
   * height rounds to zero; wrapping would instead produce a near square. */
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=2097154,height=2,"
      "pixel-aspect-ratio=2147483647/2147483646",
      "video/x-raw,format=NV12,width=4096,height=4096");
  g_object_set (base, "crop-x", 0, NULL);
  input = new_nv12_buffer (TRUE, 2097154, 2, 2097154, 2);
  output = new_nv12_buffer (TRUE, 4096, 4096, 4096, 4096);
  fail_unless_equals_int (klass->transform (base, input, output),
      GST_FLOW_NOT_NEGOTIATED);
  {
    guint64 rejected;
    g_object_get (base, "layout-rejections", &rejected, NULL);
    fail_unless_equals_uint64 (rejected, 3);
  }
  fail_unless_equals_int (fake.process_calls, 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  gst_caps_unref (src);
  gst_caps_unref (dst);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_caps_and_property_contract)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstElementClass *klass = GST_ELEMENT_GET_CLASS (test.convert);
  GstPadTemplate *sink = gst_element_class_get_pad_template (klass, "sink");
  GstCaps *caps = gst_pad_template_get_caps (sink);
  gchar *caps_string = gst_caps_to_string (caps);
  const gchar *formats[] = {
    "NV12", "NV16", "NV21", "NV61", "I420", "YUY2", "UYVY", "BGR",
    "RGB", "BGRA", "RGBA", "RGB16",
  };
  const gchar *properties[] = {
    "rotation", "hflip", "vflip", "core-mask", "priority", "crop-x",
    "crop-y", "crop-w", "crop-h", "conversion-fallback-frames",
    "conversion-dropped-frames", "layout-rejections",
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (formats); i++)
    fail_unless (g_strstr_len (caps_string, -1, formats[i]) != NULL);
  fail_unless (g_strstr_len (caps_string, -1, "memory:DMABuf") != NULL);
  fail_unless (g_strstr_len (caps_string, -1, "P010") == NULL);
  fail_unless (g_strstr_len (caps_string, -1, "NV15") == NULL);
  for (i = 0; i < G_N_ELEMENTS (properties); i++)
    fail_unless (g_object_class_find_property (G_OBJECT_GET_CLASS
            (test.convert), properties[i]) != NULL);

  g_free (caps_string);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_rotation_and_crop_fixate_natural_output_dimensions)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=1920,height=1080,framerate=60/1,interlace-mode=progressive");
  GstCaps *output;
  GstStructure *structure;
  gint width;
  gint height;

  g_object_set (test.convert, "rotation", GST_RGA_ROTATION_90, "crop-x", 16,
      "crop-y", 8, "crop-w", 1280, "crop-h", 720, NULL);
  output = fixate_output (test.convert, input, NULL);
  structure = gst_caps_get_structure (output, 0);
  fail_unless (gst_structure_get_int (structure, "width", &width));
  fail_unless (gst_structure_get_int (structure, "height", &height));
  fail_unless_equals_int (width, 720);
  fail_unless_equals_int (height, 1280);

  gst_caps_unref (output);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_caps_negotiation_matrix)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  const struct
  {
    const gchar *input;
    const gchar *output;
    GstRgaRotation rotation;
  } cases[] = {
    {"video/x-raw(memory:DMABuf),format=NV16,width=1920,height=1080,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=NV12,width=720,height=1280,framerate=60/1,interlace-mode=progressive",
        GST_RGA_ROTATION_90},
    {"video/x-raw(memory:DMABuf),format=BGR,width=3840,height=2160,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=RGBA,width=1920,height=1080,framerate=60/1,interlace-mode=progressive",
        GST_RGA_ROTATION_0},
    {"video/x-raw,format=I420,width=1280,height=720,framerate=30/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=RGB16,width=640,height=360,framerate=30/1,interlace-mode=progressive",
        GST_RGA_ROTATION_180},
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstCaps *input = caps_from_string (cases[i].input);
    GstCaps *filter = caps_from_string (cases[i].output);
    GstCaps *output;

    g_object_set (test.convert, "rotation", cases[i].rotation, NULL);
    output = fixate_output (test.convert, input, filter);
    fail_unless (gst_caps_is_subset (output, filter));
    gst_caps_unref (output);
    gst_caps_unref (filter);
    gst_caps_unref (input);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fixation_preserves_omitted_yuv_colorimetry)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  GstCaps *output = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=3840,height=2160");
  const gchar *color;

  output = klass->fixate_caps (GST_BASE_TRANSFORM (test.convert), GST_PAD_SINK,
      input, output);
  color = gst_structure_get_string (gst_caps_get_structure (output, 0),
      "colorimetry");
  fail_unless (color != NULL, "NV16 to NV12 fixation dropped input colorimetry");
  fail_unless_equals_string (color, "2:4:7:1");
  gst_caps_unref (output);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_transform_caps_prefers_identity_colorimetry_both_directions)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  const GstPadDirection directions[] = { GST_PAD_SINK, GST_PAD_SRC };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (directions); i++) {
    GstCaps *output = klass->transform_caps (GST_BASE_TRANSFORM (test.convert),
        directions[i], input, NULL);
    const gchar *color = gst_structure_get_string
        (gst_caps_get_structure (output, 0), "colorimetry");

    fail_unless (color != NULL, "transform_caps lost identity colorimetry");
    fail_unless_equals_string (color, "2:4:7:1");
    gst_caps_unref (output);
  }
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fixation_does_not_relabel_explicit_bt709_or_rgb)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstCaps *input = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV16,width=3840,height=2160,colorimetry=2:4:7:1");
  GstCaps *filter = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=3840,height=2160,colorimetry=bt709");
  GstCaps *output = fixate_output (test.convert, input, filter);

  fail_unless_equals_string (gst_structure_get_string
      (gst_caps_get_structure (output, 0), "colorimetry"), "bt709");
  gst_caps_unref (output);
  gst_caps_unref (filter);
  filter = caps_from_string
      ("video/x-raw(memory:DMABuf),format=BGR,width=3840,height=2160");
  output = fixate_output (test.convert, input, filter);
  fail_if (gst_structure_has_field (gst_caps_get_structure (output, 0),
      "colorimetry"), "YUV matrix must not be copied into RGB caps");
  gst_caps_unref (output);
  gst_caps_unref (filter);
  gst_caps_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_one_process_call_honors_stride_crop_and_transform)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;
  GstFlowReturn flow;
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = G_MAXUINT64;
  guint64 rejected = G_MAXUINT64;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  g_object_set (test.convert, "rotation", GST_RGA_ROTATION_90, "hflip", TRUE,
      "core-mask", GST_RGA_CORE_RGA3_CORE0 | GST_RGA_CORE_RGA3_CORE1,
      "priority", 4, "crop-x", 16, "crop-y", 8, "crop-w", 600,
      "crop-h", 440, NULL);
  input = new_nv16_buffer (TRUE, 640, 480, 672, 496);
  output = new_nv12_buffer (TRUE, 320, 240, 352, 256);
  flow = klass->transform (GST_BASE_TRANSFORM (test.convert), input, output);

  fail_unless_equals_int (flow, GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.last_request.src_width, 640);
  fail_unless_equals_int (fake.last_request.src_height, 480);
  fail_unless_equals_int (fake.last_request.src_wstride, 672);
  fail_unless_equals_int (fake.last_request.src_hstride, 496);
  fail_unless_equals_int (fake.last_request.dst_wstride, 352);
  fail_unless_equals_int (fake.last_request.dst_hstride, 256);
  fail_unless_equals_int (fake.last_request.src_x, 16);
  fail_unless_equals_int (fake.last_request.src_y, 8);
  fail_unless_equals_int (fake.last_request.src_rect_width, 600);
  fail_unless_equals_int (fake.last_request.src_rect_height, 440);
  fail_unless_equals_int (fake.last_request.dst_rect_width, 320);
  fail_unless_equals_int (fake.last_request.dst_rect_height, 240);
  fail_unless ((fake.last_request.usage & IM_HAL_TRANSFORM_ROT_90) != 0);
  fail_unless ((fake.last_request.usage & IM_HAL_TRANSFORM_FLIP_H) != 0);
  fail_unless_equals_int (fake.last_request.core_mask,
      GST_RGA_CORE_RGA3_CORE0 | GST_RGA_CORE_RGA3_CORE1);
  fail_unless_equals_int (fake.last_request.priority, 4);
  fail_unless (gst_buffer_get_video_meta (output) != NULL);
  g_object_get (test.convert, "conversion-fallback-frames", &fallback,
      "conversion-dropped-frames", &dropped, "layout-rejections", &rejected,
      NULL);
  fail_unless_equals_uint64 (fallback, 0);
  fail_unless_equals_uint64 (dropped, 0);
  fail_unless_equals_uint64 (rejected, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_system_memory_input_is_typed_refusal)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstBus *bus = gst_element_get_bus (pipeline);
  GstBuffer *input;
  GstBuffer *output;
  GstMessage *message;
  GError *error = NULL;
  gchar *debug = NULL;
  guint64 fallback = G_MAXUINT64;
  guint64 dropped = 0;

  gst_bin_add (GST_BIN (pipeline), GST_ELEMENT (test.convert));
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (FALSE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  message = pop_error (bus);
  gst_message_parse_error (message, &error, &debug);
  fail_unless_equals_int (error->domain, GST_CORE_ERROR);
  fail_unless_equals_int (error->code, GST_CORE_ERROR_NEGOTIATION);
  fail_unless (g_strstr_len (error->message, -1, "system-memory input") !=
      NULL);
  g_object_get (test.convert, "conversion-fallback-frames", &fallback,
      "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (fallback, 0);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (fake.process_calls, 0);

  g_clear_error (&error);
  g_free (debug);
  gst_message_unref (message);
  gst_buffer_unref (output);
  gst_buffer_unref (input);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  gst_mpp_rga_backend_free (test.backend);
}
GST_END_TEST;

GST_START_TEST (test_invalid_stride_layout_updates_rejection_counters)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, 640 * 480 + 1, };
  gint strides[GST_VIDEO_MAX_PLANES] = { 640, 640, };
  GstBuffer *input;
  GstBuffer *output;
  guint64 dropped = 0;
  guint64 rejected = 0;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_video_buffer (TRUE, GST_VIDEO_FORMAT_NV16, 640, 480, 2,
      offsets, strides, 640 * 480 * 2 + 1);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped,
      "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_uint64 (rejected, 1);
  fail_unless_equals_int (fake.process_calls, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_backend_failure_updates_drop_counter)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_NOT_SUPPORTED };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;
  guint64 dropped = 0;
  guint64 rejected = G_MAXUINT64;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped,
      "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_uint64 (rejected, 0);
  fail_unless_equals_int (fake.process_calls, 1);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_unavailable_backend_fails_ready_with_typed_error)
{
  FakeRga fake = {.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstBus *bus = gst_element_get_bus (pipeline);
  GstMessage *message;
  GError *error = NULL;
  gchar *debug = NULL;

  gst_bin_add (GST_BIN (pipeline), GST_ELEMENT (test.convert));
  fail_unless_equals_int (gst_element_set_state (pipeline, GST_STATE_READY),
      GST_STATE_CHANGE_FAILURE);
  message = pop_error (bus);
  gst_message_parse_error (message, &error, &debug);
  fail_unless_equals_int (error->domain, GST_RESOURCE_ERROR);
  fail_unless_equals_int (error->code, GST_RESOURCE_ERROR_NOT_FOUND);
  fail_unless (g_strstr_len (error->message, -1, "trial-verified RGA backend")
      != NULL);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  g_clear_error (&error);
  g_free (debug);
  gst_message_unref (message);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  gst_mpp_rga_backend_free (test.backend);
}
GST_END_TEST;

GST_START_TEST (test_allocation_offers_and_accepts_dmabuf_pool)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstAllocator *allocator = gst_dmabuf_allocator_new ();
  GstCaps *input_caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=BGR,width=1919,height=1079,framerate=60/1,interlace-mode=progressive");
  GstCaps *output_caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720,framerate=60/1,interlace-mode=progressive");
  GstQuery *propose = gst_query_new_allocation (input_caps, TRUE);
  GstQuery *decide = gst_query_new_allocation (output_caps, TRUE);
  GstBufferPool *downstream_pool = gst_video_buffer_pool_new ();
  GstStructure *config;
  GstBufferPool *pool;
  GstAllocator *pool_allocator = NULL;
  GstAllocationParams params;
  guint size;
  guint min;
  guint max;

  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  fail_unless (klass->propose_allocation (GST_BASE_TRANSFORM (test.convert),
          NULL, propose));
  fail_unless (gst_query_get_n_allocation_pools (propose) > 0);
  gst_query_parse_nth_allocation_pool (propose, 0, &pool, &size, &min, &max);
  fail_unless (pool != NULL);
  config = gst_buffer_pool_get_config (pool);
  fail_unless (gst_buffer_pool_config_has_option (config,
          GST_BUFFER_POOL_OPTION_VIDEO_META));
  fail_unless (gst_buffer_pool_config_has_option (config,
          GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT));
  gst_buffer_pool_config_get_allocator (config, &pool_allocator, &params);
  fail_unless (pool_allocator == allocator);
  fail_unless (size > 1919 * 1079 * 3);
  gst_structure_free (config);
  gst_object_unref (pool);

  config = gst_buffer_pool_get_config (downstream_pool);
  gst_buffer_pool_config_set_params (config, output_caps, 1280 * 720 * 3 / 2,
      2, 0);
  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
  fail_unless (gst_buffer_pool_set_config (downstream_pool, config));
  gst_query_add_allocation_pool (decide, downstream_pool,
      1280 * 720 * 3 / 2, 2, 0);
  fail_unless (klass->decide_allocation (GST_BASE_TRANSFORM (test.convert),
          decide));
  gst_query_parse_nth_allocation_pool (decide, 0, &pool, &size, &min, &max);
  fail_unless (pool == downstream_pool);
  config = gst_buffer_pool_get_config (pool);
  gst_buffer_pool_config_get_allocator (config, &pool_allocator, &params);
  fail_unless (pool_allocator == allocator);
  gst_structure_free (config);

  gst_object_unref (pool);
  gst_object_unref (downstream_pool);
  gst_query_unref (decide);
  gst_query_unref (propose);
  gst_caps_unref (output_caps);
  gst_caps_unref (input_caps);
  gst_object_unref (allocator);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_allocation_query_pool_references_are_released)
{
  guint variant;

  for (variant = 0; variant < 4; variant++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
    GstAllocator *allocator = gst_dmabuf_allocator_new ();
    GstCaps *caps = caps_from_string
        ("video/x-raw(memory:DMABuf),format=NV12,width=1280,height=720,framerate=30/1,interlace-mode=progressive");
    GstQuery *query = gst_query_new_allocation (caps, TRUE);
    GWeakRef weak[2];
    guint count;
    guint i;

    gst_rga_convert_set_allocator_for_test (test.convert, allocator);
    if (variant == 1 || variant == 3) {
      GstBufferPool *first = variant == 1 ? gst_video_buffer_pool_new () : NULL;

      gst_query_add_allocation_pool (query, first, 1280 * 720 * 3 / 2, 2, 0);
      gst_clear_object (&first);
    }
    if (variant != 2) {
      GstBufferPool *pool = gst_video_buffer_pool_new ();
      GstStructure *config = gst_buffer_pool_get_config (pool);

      gst_buffer_pool_config_set_params (config, caps, 1280 * 720 * 3 / 2, 2, 0);
      gst_buffer_pool_config_set_allocator (config, allocator, NULL);
      fail_unless (gst_buffer_pool_set_config (pool, config));
      gst_query_add_allocation_pool (query, pool, 1280 * 720 * 3 / 2, 2, 0);
      gst_object_unref (pool);
    }

    fail_unless (klass->decide_allocation (GST_BASE_TRANSFORM (test.convert),
            query));
    count = gst_query_get_n_allocation_pools (query);
    fail_unless (count > 0 && count <= G_N_ELEMENTS (weak));
    for (i = 0; i < count; i++) {
      GstBufferPool *pool;
      gpointer alive;

      gst_query_parse_nth_allocation_pool (query, i, &pool, NULL, NULL, NULL);
      g_weak_ref_init (&weak[i], pool);
      alive = g_weak_ref_get (&weak[i]);
      fail_unless (i != 0 || alive != NULL);
      gst_clear_object (&alive);
      gst_clear_object (&pool);
    }
    gst_query_unref (query);
    gst_caps_unref (caps);
    gst_object_unref (allocator);
    test_convert_clear (&test);
    for (i = 0; i < count; i++) {
      gpointer retained = g_weak_ref_get (&weak[i]);

      fail_unless (retained == NULL,
          "variant %u pool %u retained after query and converter teardown",
          variant, i);
      g_weak_ref_clear (&weak[i]);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_colorimetry_reaches_improcess)
{
  const struct
  {
    const gchar *color;
    gint y2r;
    gint r2y;
  } cases[] = {
    {"bt601", IM_YUV_TO_RGB_BT601_LIMIT, IM_RGB_TO_YUV_BT601_LIMIT},
    {"bt709", IM_YUV_TO_RGB_BT709_LIMIT, IM_RGB_TO_YUV_BT709_LIMIT},
    {"1:4:16:4", IM_YUV_TO_RGB_BT601_FULL, IM_RGB_TO_YUV_BT601_FULL},
    {"1:3:5:1", 0, 0},
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;
  guint direction;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    for (direction = 0; direction < 2; direction++) {
      gchar *yuv_caps = g_strdup_printf (
          "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=%s",
          cases[i].color);
      const gchar *rgb_caps =
          "video/x-raw(memory:DMABuf),format=BGR,width=640,height=480,colorimetry=sRGB";
      gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
      gint strides[GST_VIDEO_MAX_PLANES] = { 640 * 3, };
      GstBuffer *yuv = new_nv12_buffer (TRUE, 640, 480, 672, 496);
      GstBuffer *rgb = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGR,
          640, 480, 1, offsets, strides, 640 * 480 * 3);

      set_convert_caps (test.convert, direction ? rgb_caps : yuv_caps,
          direction ? yuv_caps : rgb_caps);
      submitted_calls = 0;
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
              direction ? rgb : yuv, direction ? yuv : rgb), GST_FLOW_OK);
      fail_unless_equals_int (submitted_calls, 1);
      fail_unless_equals_int (submitted_src.color_space_mode, 0);
      fail_unless_equals_int (submitted_dst.color_space_mode,
          direction ? cases[i].r2y : cases[i].y2r);
      gst_buffer_unref (rgb);
      gst_buffer_unref (yuv);
      g_free (yuv_caps);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_unspecified_colorimetry_uses_video_info_defaults)
{
  const guint heights[] = { 480, 576, 578, 1080, 2160 };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;
  guint direction;

  for (i = 0; i < G_N_ELEMENTS (heights); i++) {
    guint height = heights[i];
    gchar *yuv_caps = g_strdup_printf (
        "video/x-raw(memory:DMABuf),format=NV12,width=640,height=%u", height);
    const gchar *rgb_caps =
        "video/x-raw(memory:DMABuf),format=BGR,width=320,height=240";
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0, };
    gint strides[GST_VIDEO_MAX_PLANES] = { 320 * 3, };
    GstBuffer *yuv = new_nv12_buffer (TRUE, 640, height, 640, height);
    GstBuffer *rgb = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGR,
        320, 240, 1, offsets, strides, 320 * 240 * 3);

    for (direction = 0; direction < 2; direction++) {
      set_convert_caps (test.convert, direction ? rgb_caps : yuv_caps,
          direction ? yuv_caps : rgb_caps);
      fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
              direction ? rgb : yuv, direction ? yuv : rgb), GST_FLOW_OK);
      fail_unless_equals_int (submitted_src.color_space_mode, 0);
      fail_unless_equals_int (submitted_dst.color_space_mode,
          direction ? (height > 576 ? IM_RGB_TO_YUV_BT709_LIMIT :
              IM_RGB_TO_YUV_BT601_LIMIT) :
          (height > 576 ? IM_YUV_TO_RGB_BT709_LIMIT : IM_YUV_TO_RGB_BT601_LIMIT));
    }
    gst_buffer_unref (rgb);
    gst_buffer_unref (yuv);
    g_free (yuv_caps);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_stride_only_does_not_request_csc)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  const gchar *caps =
      "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=bt709";
  GstBuffer *input = new_nv12_buffer (TRUE, 640, 480, 672, 496);
  GstBuffer *output = new_nv12_buffer (TRUE, 640, 480, 640, 480);

  set_convert_caps (test.convert, caps, caps);
  submitted_calls = 0;
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (submitted_calls, 1);
  fail_unless_equals_int (submitted_src.color_space_mode, 0);
  fail_unless_equals_int (submitted_dst.color_space_mode, 0);
  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_color_space_changes_and_unsupported_modes)
{
  const struct
  {
    GstVideoFormat input_format;
    GstVideoFormat output_format;
    const gchar *input_color;
    const gchar *output_color;
    gboolean supported;
    gint src_mode;
    gint dst_mode;
  } cases[] = {
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV16, "bt709", "bt709",
        TRUE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_RGBA, "sRGB", "sRGB",
        TRUE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12, "bt601", "bt709",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12, "bt709", "1:3:5:1",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_BGR, "bt2020", "sRGB",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_NV12, "sRGB", "bt2020",
        FALSE, 0, 0},
    {GST_VIDEO_FORMAT_BGR, GST_VIDEO_FORMAT_NV12, "2:1:7:1", "bt709",
        FALSE, 0, 0},
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoInfo infos[2];
    GstBuffer *buffers[2];
    guint side;
    gchar *caps[2];
    guint64 before;
    guint64 after;

    for (side = 0; side < 2; side++) {
      GstVideoFormat format = side ? cases[i].output_format :
          cases[i].input_format;

      gst_video_info_set_format (&infos[side], format, 640, 480);
      caps[side] = g_strdup_printf (
          "video/x-raw(memory:DMABuf),format=%s,width=640,height=480,colorimetry=%s",
          gst_video_format_to_string (format),
          side ? cases[i].output_color : cases[i].input_color);
      buffers[side] = new_video_buffer (TRUE, format, 640, 480,
          GST_VIDEO_INFO_N_PLANES (&infos[side]), infos[side].offset,
          infos[side].stride, infos[side].size);
    }
    set_convert_caps (test.convert, caps[0], caps[1]);
    g_object_get (test.convert, "csc-fallback-frames", &before, NULL);
    submitted_calls = 0;
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            buffers[0], buffers[1]), GST_FLOW_OK);
    fail_unless_equals_int (submitted_calls, 1);
    fail_unless_equals_int (submitted_src.color_space_mode, cases[i].src_mode);
    fail_unless_equals_int (submitted_dst.color_space_mode, cases[i].dst_mode);
    g_object_get (test.convert, "csc-fallback-frames", &after, NULL);
    fail_unless_equals_uint64 (after - before, cases[i].supported ? 0 : 1);
    for (side = 0; side < 2; side++) {
      gst_buffer_unref (buffers[side]);
      g_free (caps[side]);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_interpolation_and_seven_argument_fallback)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,colorimetry=bt709";
  GstBuffer *input = new_nv12_buffer (TRUE, 640, 480, 672, 496);
  GstBuffer *output = new_nv12_buffer (TRUE, 640, 480, 640, 480);
  gint mode;

  set_convert_caps (test.convert, caps, caps);
  g_object_get (test.convert, "interpolation", &mode, NULL);
  fail_unless_equals_int (mode, IM_INTERP_DEFAULT);
  for (mode = IM_INTERP_DEFAULT; mode <= IM_INTERP_CUBIC; mode++) {
    g_object_set (test.convert, "interpolation", mode, NULL);
    submitted_interp = -1;
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            input, output), GST_FLOW_OK);
    fail_unless_equals_int (submitted_interp, mode);
  }
  rga_process_opt = NULL;
  submitted_interp = -1;
  submitted_calls = 0;
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (submitted_calls, 1);
  fail_unless_equals_int (submitted_interp, -1);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_mpp_blit_uses_im2d_and_explicit_rollback)
{
  const gint rotations[] = { 0, HAL_TRANSFORM_ROT_90,
    HAL_TRANSFORM_ROT_180, HAL_TRANSFORM_ROT_270 };
  const gint usages[] = { 0, IM_HAL_TRANSFORM_ROT_90,
    IM_HAL_TRANSFORM_ROT_180, IM_HAL_TRANSFORM_ROT_270 };
  rga_info_t src = { 0, }, dst = { 0, };
  guint8 virtual_input;
  guint i;

  gst_mpp_rga_backend_get_default ();
  rga_process_opt = fake_process_opt;
  src.fd = 11;
  dst.fd = 12;
  rga_set_rect (&src.rect, 16, 32, 640, 480, 672, 528, RK_FORMAT_YCbCr_420_SP);
  rga_set_rect (&dst.rect, 0, 0, 320, 240, 320, 240, RK_FORMAT_BGR_888);
  dst.color_space_mode = IM_YUV_TO_RGB_BT709_LIMIT;
  g_unsetenv ("GST_MPP_RGA_LEGACY_BLIT");
  legacy_calls = submitted_calls = 0;
  for (i = 0; i < G_N_ELEMENTS (rotations); i++) {
    src.rotation = rotations[i];
    fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
    fail_unless_equals_int (submitted_usage, usages[i] | IM_SYNC);
    fail_unless_equals_int (submitted_srect.x, 16);
    fail_unless_equals_int (submitted_srect.y, 32);
    fail_unless_equals_int (submitted_src.wstride, 672);
    fail_unless_equals_int (submitted_src.hstride, 528);
    fail_unless_equals_int (submitted_src.width, 656);
    fail_unless_equals_int (submitted_src.height, 512);
    fail_unless_equals_int (submitted_dst.color_space_mode, IM_YUV_TO_RGB_BT709_LIMIT);
    src.virAddr = &virtual_input;
    fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
    fail_unless_equals_int (submitted_usage, usages[i] | IM_SYNC);
    fail_unless_equals_int (submitted_srect.x, 16);
    fail_unless_equals_int (submitted_srect.y, 32);
    fail_unless_equals_int (submitted_src.width, 656);
    fail_unless_equals_int (submitted_src.height, 512);
    fail_unless_equals_int (submitted_src.wstride, 672);
    fail_unless_equals_int (submitted_src.hstride, 528);
    src.virAddr = NULL;
  }
  fail_unless_equals_int (submitted_calls, 8);
  fail_unless_equals_int (legacy_calls, 0);
  g_setenv ("GST_MPP_RGA_LEGACY_BLIT", "1", TRUE);
  fail_unless_equals_int (gst_mpp_rga_real_blit (&src, &dst, NULL), 0);
  fail_unless_equals_int (legacy_calls, 1);
  fail_unless_equals_int (submitted_calls, 8);
  g_unsetenv ("GST_MPP_RGA_LEGACY_BLIT");
}
GST_END_TEST;

GST_START_TEST (test_async_depth_property_contract_and_default_is_synchronous)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GParamSpec *pspec = g_object_class_find_property (G_OBJECT_GET_CLASS
      (test.convert), "async-depth");
  GstBuffer *input;
  GstBuffer *output;
  guint depth = G_MAXUINT;

  fail_unless (pspec != NULL);
  fail_unless (G_IS_PARAM_SPEC_UINT (pspec));
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->minimum, 0);
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->maximum, 1);
  fail_unless_equals_int (((GParamSpecUInt *) pspec)->default_value, 0);

  g_object_get (test.convert, "async-depth", &depth, NULL);
  fail_unless_equals_int (depth, 0);

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 1);
  fail_unless_equals_int (fake.process_async_calls, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_async_depth_one_submits_async_only_when_the_runtime_can)
{
  const gboolean capable[] = { TRUE, FALSE };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (capable); i++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
      .async_supported = capable[i],.async_result = IM_STATUS_SUCCESS
    };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
    GstBuffer *input;
    GstBuffer *output;

    g_object_set (test.convert, "async-depth", 1, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
        "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
    input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
    output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
            input, output), GST_FLOW_OK);

    if (capable[i]) {
      fail_unless_equals_int (fake.process_async_calls, 1);
      fail_unless_equals_int (fake.process_calls, 0);
      fail_unless_equals_int (fake.fences_handed_out, 1);
    } else {
      fail_unless_equals_int (fake.process_async_calls, 0);
      fail_unless_equals_int (fake.process_calls, 1);
      fail_unless_equals_int (fake.fences_handed_out, 0);
    }

    gst_buffer_unref (output);
    gst_buffer_unref (input);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}

GST_END_TEST;

GST_START_TEST (test_async_submit_is_never_reached_without_a_dmabuf_pair)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstBuffer *input;
  GstBuffer *output;

  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=640,height=480,framerate=60/1,interlace-mode=progressive",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=60/1,interlace-mode=progressive");
  input = new_nv16_buffer (FALSE, 640, 480, 640, 480);
  output = new_nv12_buffer (TRUE, 320, 240, 320, 240);

  fail_unless_equals_int (klass->transform (GST_BASE_TRANSFORM (test.convert),
          input, output), GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.process_async_calls, 0);
  fail_unless_equals_int (fake.process_calls, 0);
  fail_unless_equals_int (fake.fences_handed_out, 0);

  gst_buffer_unref (output);
  gst_buffer_unref (input);
  test_convert_clear (&test);
}

GST_END_TEST;

static GstBuffer *
release_pipelined (GstRgaConvert * convert, FakeRga * fake, GstBuffer * frame)
{
  GstBuffer *out = NULL;
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);

  fail_unless (fence >= 0);
  fail_unless (fake->fences_handed_out < FAKE_RGA_MAX_FENCES);
  fake->fences[fake->fences_handed_out++] = fence;
  fail_unless_equals_int (gst_rga_convert_release_pipelined (convert, frame,
          fence, &out), GST_FLOW_OK);
  return out;
}

GST_START_TEST (test_unsignalled_fence_timeout_keeps_descriptor_owned)
{
  gint fds[2];

  fail_unless_equals_int (pipe (fds), 0);
  fail_if (gst_mpp_rga_fence_wait (fds[0], 0));
  fail_unless (fcntl (fds[0], F_GETFD) >= 0,
      "timeout must not close an outstanding hardware fence");
  close (fds[0]);
  close (fds[1]);
}

GST_END_TEST;

GST_START_TEST (test_timeout_never_returns_unfinished_output)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame_one = gst_buffer_new ();
  GstBuffer *frame_two = gst_buffer_new ();
  GstBuffer *out = NULL;
  gint fds[2];
  gint signalled = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 dropped = 0;

  fail_unless_equals_int (pipe (fds), 0);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame_one), fds[0], &out), GST_FLOW_OK);
  fail_unless (out == NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame_two), signalled, &out), GST_FLOW_OK);
  fail_unless (out == NULL, "an unsignalled output must never reach downstream");
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_one), 2);
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (write (fds[1], "x", 1), 1);
  test_convert_clear (&test);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_one), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame_two), 1);
  fail_unless (fcntl (fds[0], F_GETFD) == -1 && errno == EBADF);
  close (fds[1]);
  gst_buffer_unref (frame_one);
  gst_buffer_unref (frame_two);
}

GST_END_TEST;

GST_START_TEST (test_depth_one_holds_a_frame_and_eos_drains_it_in_order)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstCaps *caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  GstSegment segment;
  GstBuffer *frames[3];
  GstBuffer *out;
  guint i;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  fail_unless (gst_pad_push_event (srcpad,
          gst_event_new_stream_start ("rgaconvert-async")));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_caps (caps)));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_segment (&segment)));

  g_object_set (test.convert, "async-depth", 1, NULL);
  for (i = 0; i < G_N_ELEMENTS (frames); i++) {
    frames[i] = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    GST_BUFFER_PTS (frames[i]) = i * GST_SECOND;
  }

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[0]));
  fail_unless (out == NULL, "the first frame must be held, not pushed");

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[1]));
  fail_unless (out == frames[0], "frame 0 must be released when 1 is submitted");
  gst_buffer_unref (out);

  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frames[2]));
  fail_unless (out == frames[1]);
  gst_buffer_unref (out);

  fail_unless_equals_int (g_list_length (buffers), 0);
  fail_unless (klass->sink_event (GST_BASE_TRANSFORM (test.convert),
          gst_event_new_eos ()));
  fail_unless_equals_int (g_list_length (buffers), 1);
  fail_unless (buffers->data == frames[2], "EOS must drain the held frame");

  fail_unless_fences_closed (&fake);

  gst_check_drop_buffers ();
  for (i = 0; i < G_N_ELEMENTS (frames); i++)
    gst_buffer_unref (frames[i]);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}

GST_END_TEST;

static GstPadProbeReturn
observe_flush (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  (void) pad;
  if (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info)) == GST_EVENT_FLUSH_START)
    g_atomic_int_inc ((gint *) data);
  return GST_PAD_PROBE_OK;
}

GST_START_TEST (test_flush_start_quarantines_input_and_output_without_waiting)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstPad *sink = gst_pad_new ("sink", GST_PAD_SINK);
  GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint observed = 0;
  gint64 started;
  guint64 signal = 1;

  gst_pad_set_active (sink, TRUE);
  gst_pad_set_active (base->srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (base->srcpad, sink), GST_PAD_LINK_OK);
  gst_pad_add_probe (sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
      GST_PAD_PROBE_TYPE_EVENT_FLUSH, observe_flush, &observed, NULL);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 2);
  started = g_get_monotonic_time ();
  fail_unless (klass->sink_event (base, gst_event_new_flush_start ()));
  fail_unless (g_get_monotonic_time () - started < 100 * 1000);
  fail_unless_equals_int (g_atomic_int_get (&observed), 1);
  fail_unless (fcntl (fake.fences[0], F_GETFD) >= 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 2);
  fail_unless (klass->sink_event (base, gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal), sizeof signal);
  fail_unless (klass->sink_event (base, gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (output), 1);
  fail_unless_fences_closed (&fake);
  gst_pad_unlink (base->srcpad, sink);
  gst_object_unref (sink);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  test_convert_clear (&test);
}

GST_END_TEST;

typedef struct
{
  GstRgaConvert *convert;
  gint started;
  gint finished;
} StopWait;

static gpointer
stop_wait_thread (gpointer data)
{
  StopWait *wait = data;
  GstBaseTransform *base = GST_BASE_TRANSFORM (wait->convert);

  g_atomic_int_set (&wait->started, 1);
  GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base);
  g_atomic_int_set (&wait->finished, 1);
  return NULL;
}

GST_START_TEST (test_stop_retains_never_signalled_frame_past_error_deadline)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame = gst_buffer_new ();
  GstBuffer *out = NULL;
  GstBus *bus = gst_bus_new ();
  GstMessage *message;
  gint fds[2];
  StopWait wait = { .convert = test.convert };
  GThread *thread;

  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  fail_unless_equals_int (pipe (fds), 0);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame), fds[0], &out), GST_FLOW_OK);
  thread = g_thread_new ("stop-wait", stop_wait_thread, &wait);
  while (!g_atomic_int_get (&wait.started))
    g_usleep (1000);
  g_usleep (2200000);
  fail_unless_equals_int (g_atomic_int_get (&wait.finished), 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 2);
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  fail_unless (message != NULL);
  gst_message_unref (message);
  fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL);
  fail_unless_equals_int (write (fds[1], "x", 1), 1);
  g_thread_join (thread);
  fail_unless_equals_int (g_atomic_int_get (&wait.finished), 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 1);
  fail_unless (fcntl (fds[0], F_GETFD) == -1 && errno == EBADF);
  close (fds[1]);
  gst_buffer_unref (frame);
  gst_object_unref (bus);
  test_convert_clear (&test);
}

GST_END_TEST;

static gboolean (*observed_set_caps_parent) (GstBaseTransform *, GstCaps *, GstCaps *);
static void
escaped_buffer_destroyed (gpointer data, GstMiniObject * object)
{
  (void) object;
  g_atomic_int_inc ((gint *) data);
}

GST_START_TEST (test_stop_escape_reaps_after_element_finalization)
{
  gint destroyed[2] = { 0, 0 };
  gint fences[2], signals[2];
  guint i;

  /* Leave the first fence pending while a SECOND element escapes and completes.
   * A FIFO reaper waiting on its first frame would silently leak the second. */
  for (i = 0; i < 2; i++) {
    FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
    };
    TestConvert test = test_convert_new (&fake);
    GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
    GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
    GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    GstBus *bus = gst_bus_new ();
    GstMessage *message;
    GWeakRef weak;
    gint64 begin, elapsed;
    guint errors = 0;
    gchar *expected_count = g_strdup_printf ("quarantine-escapes=%u", i + 1);

    gst_element_set_bus (GST_ELEMENT (test.convert), bus);
    g_weak_ref_init (&weak, test.convert);
    g_object_set (test.convert, "async-depth", 1, NULL);
    set_convert_caps (test.convert,
        "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
        "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
    gst_mini_object_weak_ref (GST_MINI_OBJECT (input),
        escaped_buffer_destroyed, &destroyed[i]);
    gst_mini_object_weak_ref (GST_MINI_OBJECT (output),
        escaped_buffer_destroyed, &destroyed[i]);
    fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
    fences[i] = fake.fences[0];
    signals[i] = dup (fences[i]);
    fail_unless (signals[i] >= 0);
    gst_buffer_unref (input);
    gst_buffer_unref (output);

    begin = g_get_monotonic_time ();
    fail_unless (klass->stop (base));
    elapsed = g_get_monotonic_time () - begin;
    fail_unless (elapsed >= 5 * G_USEC_PER_SEC &&
        elapsed < 6500 * 1000, "stop wait was %" G_GINT64_FORMAT " us", elapsed);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[i]), 0);
    fail_unless (fcntl (fences[i], F_GETFD) >= 0);
    while ((message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR))) {
      GError *error = NULL;
      gchar *debug = NULL;

      gst_message_parse_error (message, &error, &debug);
      if (errors == 0) {
        fail_unless (strstr (error->message, "within 2 s") != NULL);
      } else {
        fail_unless (strstr (error->message, "5 s") != NULL);
        fail_unless (strstr (debug, expected_count) != NULL);
        fail_unless (strstr (debug, "escaped-frames=1") != NULL);
      }
      errors++;
      g_clear_error (&error);
      g_free (debug);
      gst_message_unref (message);
    }
    fail_unless_equals_int (errors, 2);
    g_free (expected_count);
    begin = g_get_monotonic_time ();
    fail_unless (klass->stop (base));
    test_convert_clear (&test);
    fail_unless (g_get_monotonic_time () - begin < G_USEC_PER_SEC,
        "repeated stop/finalize must not wait on escaped frames again");
    fail_unless (g_weak_ref_get (&weak) == NULL,
        "the reaper must not retain the owning element");
    g_weak_ref_clear (&weak);
    gst_object_unref (bus);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[i]), 0);
  }

  /* The element AND its injected backend are gone before either fence signals.
   * This proves actual reclamation rather than detaching a permanent leak. */
  for (i = 2; i > 0; i--) {
    guint index = i - 1;
    guint64 signal = 1;
    gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;

    fail_unless_equals_int (write (signals[index], &signal, sizeof signal),
        sizeof signal);
    close (signals[index]);
    while (g_atomic_int_get (&destroyed[index]) != 2 &&
        g_get_monotonic_time () < deadline)
      g_usleep (1000);
    fail_unless_equals_int (g_atomic_int_get (&destroyed[index]), 2);
    fail_unless (fcntl (fences[index], F_GETFD) == -1 && errno == EBADF);
    if (index == 1)
      fail_unless_equals_int (g_atomic_int_get (&destroyed[0]), 0);
  }
}

GST_END_TEST;

GST_START_TEST (test_old_but_completed_frame_does_not_report_stop_timeout)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *out = NULL;
  GstBus *bus = gst_bus_new ();
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);

  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_new (), fence, &out), GST_FLOW_OK);
  g_usleep (2100000);
  fail_unless (GST_BASE_TRANSFORM_GET_CLASS (base)->stop (base));
  fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL,
      "frame age is not evidence that an already signalled fence timed out");
  gst_object_unref (bus);
  test_convert_clear (&test);
}

GST_END_TEST;

typedef struct
{
  GstBaseTransform *base;
  GstBuffer *input;
  GstBuffer *output;
} EscapedSubmit;

static gpointer
escaped_submit_thread (gpointer data)
{
  EscapedSubmit *submit = data;
  GstFlowReturn ret = GST_BASE_TRANSFORM_GET_CLASS (submit->base)->transform
      (submit->base, submit->input, submit->output);

  return GINT_TO_POINTER (ret);
}

GST_START_TEST (test_stop_escape_keeps_inflight_submit_alive)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.block_submit = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  EscapedSubmit submit = { base,
    new_nv16_buffer (TRUE, 640, 480, 640, 480),
    new_nv12_buffer (TRUE, 320, 240, 320, 240)
  };
  GWeakRef weak;
  GThread *thread;
  gpointer retained;
  gint destroyed = 0;
  gint64 deadline, begin;

  g_weak_ref_init (&weak, test.convert);
  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  gst_mini_object_weak_ref (GST_MINI_OBJECT (submit.input),
      escaped_buffer_destroyed, &destroyed);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (submit.output),
      escaped_buffer_destroyed, &destroyed);
  thread = g_thread_new ("escaped-submit", escaped_submit_thread, &submit);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (!g_atomic_int_get (&fake.submit_entered) &&
      g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless (g_atomic_int_get (&fake.submit_entered));
  gst_buffer_unref (submit.input);
  gst_buffer_unref (submit.output);
  begin = g_get_monotonic_time ();
  fail_unless (klass->stop (base));
  fail_unless (g_get_monotonic_time () - begin < 6500 * 1000);
  fail_if (klass->start (base), "restart must not race an old native submission");
  gst_object_unref (test.convert);
  retained = g_weak_ref_get (&weak);
  fail_unless (retained != NULL, "the in-flight callback must keep self alive");
  gst_object_unref (retained);
  g_usleep (200000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 0);
  fail_unless (fcntl (fake.fences[0], F_GETFD) >= 0);
  g_atomic_int_set (&fake.submit_release, 1);
  fail_unless_equals_int (GPOINTER_TO_INT (g_thread_join (thread)),
      GST_FLOW_FLUSHING);
  fail_unless (g_weak_ref_get (&weak) == NULL);
  g_weak_ref_clear (&weak);
  gst_mpp_rga_backend_free (test.backend);
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (g_atomic_int_get (&destroyed) != 2 &&
      g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
  fail_unless_fences_closed (&fake);
}

GST_END_TEST;

static guint observed_set_caps_calls;

static gboolean
observed_set_caps (GstBaseTransform * base, GstCaps * input, GstCaps * output)
{
  observed_set_caps_calls++;
  return observed_set_caps_parent (base, input, output);
}

static GstPadProbeReturn
record_output_order (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  GString *order = data;
  (void) pad;

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    g_string_append_c (order, 'B');
  } else {
    switch (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info))) {
      case GST_EVENT_TAG:
        g_string_append_c (order, 'T');
        break;
      case GST_EVENT_CUSTOM_DOWNSTREAM:
        g_string_append_c (order, 'U');
        break;
      case GST_EVENT_CAPS:
        g_string_append_c (order, 'C');
        break;
      default:
        break;
    }
  }
  return GST_PAD_PROBE_OK;
}

GST_START_TEST (test_real_transform_chain_orders_buffers_events_and_caps)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstHarness *h;
  GstBuffer *input, *out;
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GString *order = g_string_new (NULL);
  gsize before_event;
  guint before_caps;
  guint i;

  observed_set_caps_parent = klass->set_caps;
  observed_set_caps_calls = 0;
  klass->set_caps = observed_set_caps;
  gst_object_ref_sink (test.convert);
  gst_object_ref_sink (allocator);
  gst_rga_convert_set_allocator_for_test (test.convert, allocator);
  g_object_set (test.convert, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_pad_add_probe (h->sinkpad, GST_PAD_PROBE_TYPE_BUFFER |
      GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, record_output_order, order, NULL);
  gst_harness_set_propose_allocator (h, allocator, NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240,framerate=30/1");
  for (i = 0; i < 2; i++) {
    input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GST_BUFFER_PTS (input) = i * GST_SECOND;
    GST_BUFFER_DURATION (input) = GST_SECOND / 30;
    fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), i);
  }
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), 0);
  fail_unless_equals_uint64 (GST_BUFFER_DURATION (out), GST_SECOND / 30);
  gst_buffer_unref (out);
  before_event = order->len;
  fail_unless (gst_harness_push_event (h,
          gst_event_new_tag (gst_tag_list_new_empty ())));
  fail_unless_equals_string (order->str + before_event, "BT");
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  out = gst_harness_pull (h);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (out), GST_SECOND);
  gst_buffer_unref (out);

  input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  before_event = order->len;
  fail_unless (gst_harness_push_event (h, gst_event_new_custom (
              GST_EVENT_CUSTOM_DOWNSTREAM, gst_structure_new_empty ("ordered"))));
  fail_unless_equals_string (order->str + before_event, "BU");
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  gst_buffer_unref (gst_harness_pull (h));

  input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  before_event = order->len;
  before_caps = observed_set_caps_calls;
  gst_harness_set_sink_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=640,height=480,framerate=30/1");
  gst_harness_set_src_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480,framerate=30/1");
  fail_unless_equals_string (order->str + before_event, "BC");
  fail_unless_equals_int (observed_set_caps_calls, before_caps + 1);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
  out = gst_harness_pull (h);
  fail_unless_equals_int (gst_buffer_get_video_meta (out)->width, 320);
  gst_buffer_unref (out);
  input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  fail_unless_equals_int (gst_harness_push (h, input), GST_FLOW_OK);
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  out = gst_harness_pull (h);
  fail_unless_equals_int (gst_buffer_get_video_meta (out)->width, 640);
  gst_buffer_unref (out);
  gst_harness_teardown (h);
  klass->set_caps = observed_set_caps_parent;
  g_string_free (order, TRUE);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_a_synchronous_frame_never_overtakes_a_pipelined_one)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstCaps *caps = caps_from_string
      ("video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  GstSegment segment;
  GstBuffer *pipelined = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *immediate = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *out = NULL;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  fail_unless (gst_pad_push_event (srcpad,
          gst_event_new_stream_start ("rgaconvert-order")));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_caps (caps)));
  fail_unless (gst_pad_push_event (srcpad, gst_event_new_segment (&segment)));

  g_object_set (test.convert, "async-depth", 1, NULL);
  fail_unless (release_pipelined (test.convert, &fake,
          gst_buffer_ref (pipelined)) == NULL);

  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (immediate), -1, &out), GST_FLOW_OK);
  fail_unless (out == immediate);
  fail_unless_equals_int (g_list_length (buffers), 1);
  fail_unless (buffers->data == pipelined,
      "the held frame must be pushed before the synchronous one is returned");
  gst_buffer_unref (out);

  fail_unless_fences_closed (&fake);

  gst_check_drop_buffers ();
  gst_buffer_unref (immediate);
  gst_buffer_unref (pipelined);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  gst_caps_unref (caps);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_flush_stop_discards_the_held_frame_and_never_pushes_it)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  GstPad *srcpad = GST_BASE_TRANSFORM_SRC_PAD (test.convert);
  GstPad *sinkpad = gst_pad_new ("sink", GST_PAD_SINK);
  GstBuffer *frame = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *out;

  gst_pad_set_chain_function (sinkpad, gst_check_chain_func);
  gst_pad_set_active (sinkpad, TRUE);
  gst_pad_set_active (srcpad, TRUE);
  fail_unless_equals_int (gst_pad_link (srcpad, sinkpad), GST_PAD_LINK_OK);

  g_object_set (test.convert, "async-depth", 1, NULL);
  out = release_pipelined (test.convert, &fake, gst_buffer_ref (frame));
  fail_unless (out == NULL);

  fail_unless (klass->sink_event (GST_BASE_TRANSFORM (test.convert),
          gst_event_new_flush_stop (TRUE)));
  fail_unless_equals_int (g_list_length (buffers), 0);
  fail_unless (GST_MINI_OBJECT_REFCOUNT (frame) == 1,
      "the discarded frame must be unreffed exactly once");
  fail_unless_fences_closed (&fake);

  gst_buffer_unref (frame);
  gst_pad_set_active (sinkpad, FALSE);
  gst_pad_set_active (srcpad, FALSE);
  gst_pad_unlink (srcpad, sinkpad);
  gst_object_unref (sinkpad);
  test_convert_clear (&test);
}

GST_END_TEST;

GST_START_TEST (test_backend_async_capability_and_fence_ownership)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_NOT_SUPPORTED
  };
  GstMppRgaIm2dRequest request = { 0, };
  GstMppRgaBackendOps sync_only = fake_ops;
  GstMppRgaBackend *backend;
  gint fence = 0;

  sync_only.async_supported = NULL;
  sync_only.process_async = NULL;
  backend = gst_mpp_rga_backend_new (&sync_only, &fake);
  fail_if (gst_mpp_rga_backend_supports_async (backend));
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_UNAVAILABLE);
  fail_unless_equals_int (fence, -1);
  gst_mpp_rga_backend_free (backend);

  backend = gst_mpp_rga_backend_new (&fake_ops, &fake);
  fail_unless (gst_mpp_rga_backend_supports_async (backend));
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_NOT_SUPPORTED);
  fail_unless (fence >= 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 1000));
  fail_unless_equals_int (fake.process_async_calls, 1);
  fail_unless_fences_closed (&fake);

  fake.async_result = IM_STATUS_SUCCESS;
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_SUCCESS);
  fail_unless (fence >= 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 1000));
  fail_unless (gst_mpp_rga_fence_wait (-1, 0));
  fail_unless_fences_closed (&fake);
  fake.missing_fence = TRUE;
  fail_unless_equals_int (gst_mpp_rga_backend_process_async (backend,
          GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV16, GST_VIDEO_FORMAT_NV12,
          &request, &fence), GST_MPP_RGA_BLIT_FAILED);
  fail_unless_equals_int (fence, GST_MPP_RGA_FENCE_MISSING);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_PENDING);
  gst_mpp_rga_backend_free (backend);
}

GST_END_TEST;

static TestConvert
cache_convert_new (FakeRga * fake)
{
  TestConvert test;

  g_setenv ("GST_MPP_RGA_HANDLE_CACHE", "1", TRUE);
  test = test_convert_new (fake);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  return test;
}

static void
cache_transform (TestConvert * test, GstBuffer * input, GstBuffer * output)
{
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test->convert)->transform
      (GST_BASE_TRANSFORM (test->convert), input, output), GST_FLOW_OK);
}

GST_START_TEST (test_cache_reuses_handles_and_dispose_releases_every_import)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstMemory *memory = gst_buffer_peek_memory (input, 0);
  guint handle;

  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  fail_unless (handle != 0);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (memory), 2);
  for (guint i = 0; i < 10000; i++) {
    cache_transform (&test, input, output);
    fail_unless_equals_int (submitted_src.handle, handle);
  }
  fail_unless_equals_int (import_calls, 2);
  fail_unless_equals_int (release_calls, 0);
  g_object_run_dispose (G_OBJECT (test.convert));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (release_calls, import_calls);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (memory), 1);
  test_convert_clear (&test);
  fail_unless_equals_int (release_calls, 2);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_new_fd_and_recycled_fd_import_current_bytes)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *a = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *b = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint a_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (a, 0));
  gint b_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (b, 0));
  gint out_fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (output, 0));
  guint a_handle, b_handle;
  guint8 value = 0x37;

  fail_unless_equals_int (pwrite (a_fd, &value, 1, 0), 1);
  cache_transform (&test, a, output);
  a_handle = submitted_src.handle;
  value = 0xa9;
  fail_unless_equals_int (pwrite (b_fd, &value, 1, 0), 1);
  cache_transform (&test, b, output);
  b_handle = submitted_src.handle;
  fail_unless (b_handle != a_handle);
  /* Same fd AND same GstMemory wrapper, different live inode, same size. */
  fail_unless_equals_int (dup2 (b_fd, a_fd), a_fd);
  cache_transform (&test, a, output);
  fail_unless (submitted_src.handle != a_handle);
  fail_unless (submitted_src.handle != b_handle);
  fail_unless_equals_int (pread (out_fd, &value, 1, 0), 1);
  fail_unless_equals_int (value, 0xa9);
  fail_unless_equals_int (import_calls, 4);
  fail_unless_equals_int (release_calls, 1);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (a);
  gst_buffer_unref (b);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_lru_bound_and_import_failure_fd_fallback)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *inputs[40];
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint first, recent;

  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++)
    inputs[i] = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  cache_transform (&test, inputs[0], output);
  first = submitted_src.handle;
  for (guint i = 1; i < G_N_ELEMENTS (inputs); i++)
    cache_transform (&test, inputs[i], output);
  recent = submitted_src.handle;
  fail_unless_equals_int (peak_imports, 32);
  fail_unless_equals_int (outstanding_imports, 32);
  cache_transform (&test, inputs[39], output);
  fail_unless_equals_int (submitted_src.handle, recent);
  cache_transform (&test, inputs[0], output);
  fail_unless (submitted_src.handle != first);
  failed_imports = 1;
  cache_transform (&test, inputs[1], output);
  fail_unless_equals_int (submitted_src.handle, 0);
  fail_unless_equals_int (submitted_dst.handle, 0);
  cache_transform (&test, inputs[1], output);
  fail_unless (submitted_src.handle != 0);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++) {
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE
        (gst_buffer_peek_memory (inputs[i], 0)), 1);
    gst_buffer_unref (inputs[i]);
  }
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_default_off_and_stop_restart_reimport)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBaseTransformClass *klass;
  guint handle;

  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  cache_transform (&test, input, output);
  fail_unless_equals_int (import_calls, 0);
  fail_unless_equals_int (submitted_src.handle, 0);
  fail_unless_equals_int (submitted_dst.handle, 0);
  test_convert_clear (&test);
  test = cache_convert_new (&fake);
  klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  fail_unless (klass->stop (GST_BASE_TRANSFORM (test.convert)));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless (klass->start (GST_BASE_TRANSFORM (test.convert)));
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_real_pool_recycles_without_reimport)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBufferPool *pool = gst_video_buffer_pool_new ();
  GstAllocator *allocator = g_object_new (test_dma_allocator_get_type (), NULL);
  GstStructure *config = gst_buffer_pool_get_config (pool);
  GstCaps *caps = caps_from_string
      ("video/x-raw,format=NV16,width=320,height=240");
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  guint first = 0;

  gst_buffer_pool_config_set_params (config, caps, 320 * 240 * 2, 1, 1);
  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  fail_unless (gst_buffer_pool_set_config (pool, config));
  fail_unless (gst_buffer_pool_set_active (pool, TRUE));
  for (guint i = 0; i < 20; i++) {
    GstBuffer *input;
    fail_unless_equals_int (gst_buffer_pool_acquire_buffer (pool, &input, NULL),
        GST_FLOW_OK);
    cache_transform (&test, input, output);
    if (!first)
      first = submitted_src.handle;
    fail_unless_equals_int (submitted_src.handle, first);
    gst_buffer_unref (input);
  }
  fail_unless_equals_int (import_calls, 2);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless (gst_buffer_pool_set_active (pool, FALSE));
  gst_object_unref (pool);
  gst_object_unref (allocator);
  gst_caps_unref (caps);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_size_and_layout_changes_invalidate_import)
{
  FakeRga fake = { .available = TRUE, .submit_im2d = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 256);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstVideoMeta *meta = gst_buffer_get_video_meta (input);
  gint fd = gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0));
  guint handle;

  cache_transform (&test, input, output);
  handle = submitted_src.handle;
  meta->offset[1] = 320 * 240;
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  handle = submitted_src.handle;
  fail_unless_equals_int (ftruncate (fd, 320 * 256 * 2 + 4096), 0);
  cache_transform (&test, input, output);
  fail_unless (submitted_src.handle != handle);
  fail_unless_equals_int (import_calls, 4);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

GST_START_TEST (test_cache_quarantined_imports_survive_eviction_and_caps_change)
{
  FakeRga fake = { .available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE };
  TestConvert test = cache_convert_new (&fake);
  GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (test.convert);
  guint src, dst;
  guint64 signal = 1;

  g_object_set (test.convert, "async-depth", 1, NULL);
  cache_transform (&test, input, output);
  src = fake.last_request.src_handle;
  dst = fake.last_request.dst_handle;
  fail_unless (src && dst);
  klass->sink_event (GST_BASE_TRANSFORM (test.convert), gst_event_new_flush_start ());
  klass->sink_event (GST_BASE_TRANSFORM (test.convert), gst_event_new_flush_stop (TRUE));
  g_object_set (test.convert, "async-depth", 0, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=320,height=240",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  for (guint i = 0; i < 50; i++) {
    GstBuffer *next = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *out = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    cache_transform (&test, next, out);
    gst_buffer_unref (next);
    gst_buffer_unref (out);
    fail_unless (imported_fds[src] >= 0 && imported_fds[dst] >= 0);
    fail_unless (outstanding_imports <= 32);
  }
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 2);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal), sizeof signal);
  fail_unless (klass->stop (GST_BASE_TRANSFORM (test.convert)));
  fail_unless_equals_int (outstanding_imports, 0);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (input), 1);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
}
GST_END_TEST;

typedef struct
{
  GMutex lock;
  GCond cond;
  gboolean entered, resume;
  guint handle;
  TestConvert *test;
  GstBuffer *input, *output;
} CacheSubmit;

static gint
held_cache_process (const GstMppRgaIm2dRequest * request, gpointer data)
{
  CacheSubmit *held = data;

  g_mutex_lock (&held->lock);
  if (!held->entered) {
    held->entered = TRUE;
    held->handle = request->src_handle;
    g_cond_broadcast (&held->cond);
    while (!held->resume)
      g_cond_wait (&held->cond, &held->lock);
    g_mutex_lock (&import_lock);
    fail_unless (imported_fds[held->handle] >= 0);
    g_mutex_unlock (&import_lock);
  }
  g_mutex_unlock (&held->lock);
  return IM_STATUS_SUCCESS;
}

static gboolean
cache_probe (gpointer data, GstMppRgaDriverVersion * version, gint * error)
{
  FakeRga fake = { .available = TRUE };
  (void) data;
  return fake_probe (&fake, version, error);
}

static gpointer
cache_submit_thread (gpointer data)
{
  CacheSubmit *held = data;
  cache_transform (held->test, held->input, held->output);
  return NULL;
}

GST_START_TEST (test_cache_eviction_during_concurrent_submission_keeps_lease)
{
  FakeRga fake = { .available = TRUE };
  TestConvert test = cache_convert_new (&fake);
  CacheSubmit held = { .test = &test };
  GstMppRgaBackendOps ops = fake_ops;
  GThread *thread;

  ops.probe = cache_probe;
  ops.process = held_cache_process;
  gst_mpp_rga_backend_free (test.backend);
  test.backend = gst_mpp_rga_backend_new (&ops, &held);
  gst_rga_convert_set_backend_for_test (test.convert, test.backend);
  g_mutex_init (&held.lock);
  g_cond_init (&held.cond);
  held.input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
  held.output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  thread = g_thread_new ("held-cache-submit", cache_submit_thread, &held);
  g_mutex_lock (&held.lock);
  while (!held.entered)
    g_cond_wait (&held.cond, &held.lock);
  g_mutex_unlock (&held.lock);
  for (guint i = 0; i < 40; i++) {
    GstBuffer *input = new_nv16_buffer (TRUE, 320, 240, 320, 240);
    GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
    cache_transform (&test, input, output);
    gst_buffer_unref (input);
    gst_buffer_unref (output);
  }
  fail_unless (held.handle != 0);
  fail_unless (imported_fds[held.handle] >= 0);
  fail_unless_equals_int (peak_imports, 32);
  g_mutex_lock (&held.lock);
  held.resume = TRUE;
  g_cond_broadcast (&held.cond);
  g_mutex_unlock (&held.lock);
  g_thread_join (thread);
  test_convert_clear (&test);
  fail_unless_equals_int (import_calls, release_calls);
  fail_unless_equals_int (outstanding_imports, 0);
  gst_buffer_unref (held.input);
  gst_buffer_unref (held.output);
  g_mutex_clear (&held.lock);
  g_cond_clear (&held.cond);
}
GST_END_TEST;

GST_START_TEST (test_readable_error_fence_is_not_successful_completion)
{
  gint fence = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 signal = 1;
  struct pollfd pfd = { fence, POLLIN, 0 };

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, -EIO);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 0);
  fail_unless_equals_int (write (fence, &signal, sizeof signal), sizeof signal);
  fail_unless_equals_int (poll (&pfd, 1, 0), 1);
  fail_unless_equals_int (pfd.revents, POLLIN);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fence, 0),
      GST_MPP_RGA_FENCE_ERROR);
  fail_unless (fcntl (fence, F_GETFD) >= 0, "status query must not close fd");
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
  g_atomic_int_set (&fake_sync_status, 1);
}

GST_END_TEST;

GST_START_TEST (test_error_fence_reclaims_quarantine_without_early_release)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS,.unsignalled = TRUE
  };
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstBuffer *input = new_nv16_buffer (TRUE, 640, 480, 640, 480);
  GstBuffer *output = new_nv12_buffer (TRUE, 320, 240, 320, 240);
  gint destroyed = 0;
  gint fence, signal_fd;
  guint64 signal = 1;
  gint64 deadline;

  g_object_set (test.convert, "async-depth", 1, NULL);
  set_convert_caps (test.convert,
      "video/x-raw(memory:DMABuf),format=NV16,width=640,height=480",
      "video/x-raw(memory:DMABuf),format=NV12,width=320,height=240");
  gst_mini_object_weak_ref (GST_MINI_OBJECT (input),
      escaped_buffer_destroyed, &destroyed);
  gst_mini_object_weak_ref (GST_MINI_OBJECT (output),
      escaped_buffer_destroyed, &destroyed);
  fail_unless_equals_int (klass->transform (base, input, output), GST_FLOW_OK);
  fence = fake.fences[0];
  signal_fd = dup (fence);
  fail_unless (signal_fd >= 0);
  gst_buffer_unref (input);
  gst_buffer_unref (output);
  g_atomic_int_set (&fake_sync_status, -EIO);
  if (__i__) {
    fail_unless (klass->stop (base));
    test_convert_clear (&test);
  } else {
    klass->sink_event (base, gst_event_new_flush_start ());
  }
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 0);
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 0);
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  fail_unless_equals_int (write (signal_fd, &signal, sizeof signal), sizeof signal);
  close (signal_fd);
  if (!__i__) {
    klass->sink_event (base, gst_event_new_flush_stop (TRUE));
    test_convert_clear (&test);
  }
  deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (g_atomic_int_get (&destroyed) != 2 && g_get_monotonic_time () < deadline)
    g_usleep (1000);
  fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
  fail_unless (g_atomic_int_get (&fake_sync_queries) > 0);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
}

GST_END_TEST;

GST_START_TEST (test_readable_fence_requires_verified_terminal_status)
{
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  gint fds[2];

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, 0);
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  g_atomic_int_set (&fake_sync_status, 1);
  g_atomic_int_set (&fake_sync_errno, ENOTTY);
  fail_if (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless (fcntl (fence, F_GETFD) >= 0);
  g_atomic_int_set (&fake_sync_errno, 0);
  g_atomic_int_set (&fake_sync_interrupts, 1);
  g_atomic_int_set (&fake_sync_queries, 0);
  fail_unless (gst_mpp_rga_fence_wait (fence, 0));
  fail_unless_equals_int (g_atomic_int_get (&fake_sync_queries), 2);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);

  /* A broken fd is not evidence of DMA completion, even with POLLHUP. */
  fail_unless_equals_int (pipe (fds), 0);
  close (fds[1]);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fds[0], 0),
      GST_MPP_RGA_FENCE_PENDING);
  fail_unless (fcntl (fds[0], F_GETFD) >= 0);
  close (fds[0]);
  fail_unless_equals_int (gst_mpp_rga_fence_status (fds[0], 0),
      GST_MPP_RGA_FENCE_PENDING);
}

GST_END_TEST;

GST_START_TEST (test_error_fence_drops_output_and_releases_terminal_frame)
{
  FakeRga fake = {.available = TRUE,.process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE,.async_result = IM_STATUS_SUCCESS
  };
  TestConvert test = test_convert_new (&fake);
  GstBuffer *frame = gst_buffer_new ();
  GstBuffer *next = gst_buffer_new ();
  GstBuffer *out = NULL;
  gint fence = eventfd (1, EFD_CLOEXEC | EFD_NONBLOCK);
  guint64 dropped = 0;

  fail_unless (fence >= 0);
  g_atomic_int_set (&fake_sync_status, -EBUSY);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (frame), fence, &out), GST_FLOW_OK);
  fail_unless (out == NULL);
  fail_unless_equals_int (gst_rga_convert_release_pipelined (test.convert,
          gst_buffer_ref (next), -1, &out), GST_FLOW_ERROR);
  fail_unless (out == NULL, "error-signalled pixels must never be returned");
  g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (dropped, 1);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (frame), 1);
  fail_unless (fcntl (fence, F_GETFD) == -1 && errno == EBADF);
  test_convert_clear (&test);
  fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (next), 1);
  gst_buffer_unref (frame);
  gst_buffer_unref (next);
  g_atomic_int_set (&fake_sync_status, 1);
}

GST_END_TEST;

static GstFlowReturn
fit_nv12 (TestConvert * test, gint width, gint height, gint w, gint h)
{
  g_autofree gchar *src = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=NV12,width=%d,height=%d,colorimetry=bt709", width, height);
  g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
      "format=NV12,width=%d,height=%d,colorimetry=bt709", w, h);
  g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, width, height,
      GST_ROUND_UP_16 (width), height);
  g_autoptr (GstBuffer) output = new_nv12_buffer (TRUE, w, h,
      GST_ROUND_UP_16 (w), h);

  set_convert_caps (test->convert, src, dst);
  return GST_BASE_TRANSFORM_GET_CLASS (test->convert)->transform (
      GST_BASE_TRANSFORM (test->convert), input, output);
}

GST_START_TEST (test_fit_even_side_bars_at_rga_minimum)
{
  /* Odd nominal margins cannot be submitted. Center on the preceding
   * even column and give the spare pair to the right. A single narrow
   * side requires painting the entire canvas clockwise. */
  const struct {
    gint nominal, left, right;
    gboolean scratch;
  } cases[] = {
    {65, 64, 66, TRUE}, {66, 66, 66, TRUE},
    {67, 66, 68, TRUE}, {68, 68, 68, FALSE}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstMppRgaIm2dRequest *jobs = fake.jobs;

  TestDmaAllocator *allocator = fit_allocator (&test);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    gint width = 320 + 2 * cases[i].nominal;
    gint left = cases[i].left, right = cases[i].right;

    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 320, 320, width, 320), GST_FLOW_OK);
    check_bar_source (jobs, allocator);
    check_bar_source (jobs + 1, allocator);
    fail_unless_equals_int (jobs[0].src_rect_width, 68);
    fail_unless_equals_int (jobs[1].src_rect_width, 68);
    if (cases[i].scratch) {
      fail_unless_equals_int (fake.job_count, 4);
      check_job (jobs, 0, 0, 320, left);
      check_job (jobs + 1, 0, left + 320, 320, right);
      check_job (jobs + 2, 0, left, 320, 320);
      check_job (jobs + 3, 0, 0, width, 320);
      fail_unless_equals_int (jobs[2].usage, IM_HAL_TRANSFORM_ROT_90);
      fail_unless_equals_int (jobs[3].usage, IM_HAL_TRANSFORM_ROT_270);
      fail_unless_equals_int (jobs[3].src_rect_width, 320);
      fail_unless_equals_int (jobs[3].src_rect_height, width);
    } else {
      fail_unless_equals_int (fake.job_count, 3);
      check_job (jobs, 0, 0, left, 320);
      check_job (jobs + 1, left + 320, 0, right, 320);
      check_job (jobs + 2, left, 0, 320, 320);
      fail_unless_equals_int (jobs[2].usage, 0);
    }
    g_print ("SIDE %d -> %d/%d jobs=%u\n", cases[i].nominal, left, right,
        fake.job_count);
  }
  /* First even bar wider than the minimum source can cover at 8x. */
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 1412, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (jobs, 0, 0, 546, 320);
  check_job (jobs + 1, 866, 0, 546, 320);
  for (guint i = 0; i < 2; i++) {
    check_bar_source (jobs + i, allocator);
    fail_unless_equals_int (jobs[i].src_rect_width, 70);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_repaints_black_and_replaces_tile_on_color_change)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  const gchar *formats[] = {"NV12,colorimetry=bt709",
    "NV12,colorimetry=1:3:5:1", "BGRA,colorimetry=sRGB"};
  g_autoptr (GstBuffer) input = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
  guint i, j;

  g_object_set (test.convert, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (formats); i++) {
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw(memory:DMABuf),"
        "format=%s,width=1920,height=1080", formats[i]);
    gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
    gint strides[GST_VIDEO_MAX_PLANES] = {1920 * 4};
    g_autoptr (GstBuffer) output = i == 2 ?
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 1920, 1080, 1,
            offsets, strides, 1920 * 1080 * 4) :
        new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
    gint size = i == 2 ? 512 * 512 * 4 : 512 * 512 * 3 / 2;
    g_autofree guint8 *bytes = g_malloc (size);

    set_convert_caps (test.convert, "video/x-raw(memory:DMABuf),format=NV12,"
        "width=1080,height=1920,colorimetry=bt709", dst);
    for (j = 0; j < 2; j++) {
      GstMppRgaIm2dRequest *bar = fake.jobs;
      gint k;

      fake.job_count = 0;
      cache_transform (&test, input, output);
      fail_unless_equals_int (fake.job_count, 3);
      check_job (bar, 0, 0, 656, 1080);
      check_job (bar + 1, 1264, 0, 656, 1080);
      check_job (bar + 2, 656, 0, 608, 1080);
      fail_unless_equals_int (bar->src_fd, bar[1].src_fd);
      fail_unless_equals_int (bar[2].src_fd,
          gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (input, 0)));
      for (k = 0; k < 3; k++)
        fail_unless_equals_int (bar[k].dst_fd,
            gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (output, 0)));
      for (k = 0; k < 2; k++) {
        check_bar_source (bar + k, allocator);
        fail_unless_equals_int (bar[k].src_width, 512);
        fail_unless_equals_int (bar[k].src_height, 512);
        fail_unless_equals_int (bar[k].src_format,
            i == 2 ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
        fail_unless_equals_int (bar[k].dst_format, bar[k].src_format);
        fail_unless_equals_int (bar[k].src_rect_width, 82);
        fail_unless_equals_int (bar[k].src_rect_height, 136);
        fail_unless_equals_int (bar[k].usage, 0);
        fail_unless_equals_int (bar[k].dst_color_space_mode, 0);
      }
      fail_unless_equals_int (allocator->tiles, i + 1);
      fail_unless_equals_int (pread (bar->src_fd, bytes, size, 0), size);
      for (k = 0; k < size; k++) {
        guint8 expected = i == 2 ? (k % 4 == 3 ? 255 : 0) :
            (k < 512 * 512 ? (i ? 0 : 16) : 128);
        if (bytes[k] != expected)
          fail ("%s tile byte %d = %u, expected %u", formats[i], k,
              bytes[k], expected);
      }
      g_print ("BLACK %s frame %u: %d bytes checked\n", formats[i], j, size);
    }
  }
  {
    g_autoptr (GstBuffer) output = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
    guint before = fake.process_calls;

    set_convert_caps (test.convert, "video/x-raw,format=NV12,width=1080,"
        "height=1920", "video/x-raw,format=NV12,width=1920,height=1080,"
        "colorimetry=0:3:5:1");
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform
        (GST_BASE_TRANSFORM (test.convert), input, output), GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.process_calls, before);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_reduction_boundary_and_rotated_scale)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstMppRgaIm2dRequest *jobs = fake.jobs;
  const gint sizes[][2] = {{360, 640}, {270, 480}};
  guint i;

  fit_allocator (&test);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (i = 0; i < G_N_ELEMENTS (sizes); i++) {
    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, sizes[i][0],
            sizes[i][1]), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 1);
    check_job (jobs, 0, 0, sizes[i][0], sizes[i][1]);
  }
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, 640, 360), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 4);
  check_job (jobs, 0, 0, 218, 360);
  check_job (jobs + 1, 420, 0, 220, 360);
  check_job (jobs + 2, 0, 0, 270, 480);
  check_job (jobs + 3, 218, 0, 202, 360);
  fail_unless_equals_int (jobs[2].dst_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (jobs[2].dst_fd, jobs[3].src_fd);
  fail_unless_equals_int (jobs[3].src_rect_width, 270);
  fail_unless_equals_int (jobs[3].src_rect_height, 480);
  fake.job_count = 0;
  g_object_set (test.convert, "rotation", 90, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 3840, 2160, 360, 640), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 1);
  check_job (jobs, 0, 0, 360, 640);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 3840, 2160, 180, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 2);
  check_job (jobs, 0, 0, 480, 270);
  check_job (jobs + 1, 0, 0, 180, 320);
  fail_unless_equals_int (jobs[1].usage, IM_HAL_TRANSFORM_ROT_90);
  /* Neither dimension is a proxy for the other. Just two extra source
   * pixels on one axis require a second pass even with identical DAR. */
  g_object_set (test.convert, "rotation", 0, NULL);
  for (i = 0; i < 2; i++) {
    gint width = i ? 2560 : 2562, height = i ? 2562 : 2560;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,pixel-aspect-ratio=%d/%d", width, height,
        height, width);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, width, height,
        GST_ROUND_UP_16 (width), height);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);

    set_convert_caps (test.convert, src,
        "video/x-raw,format=NV12,width=320,height=320");
    fake.job_count = 0;
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 2);
    check_job (jobs, 0, 0, i ? 320 : 322, i ? 322 : 320);
    check_job (jobs + 1, 0, 0, 320, 320);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

static void
check_nv12_scratch (const GstMppRgaIm2dRequest *writer,
    const GstMppRgaIm2dRequest *reader, gint width, gint height,
    gint pitch, gint rows, gint uv_offset)
{
  struct stat info;

  fail_unless_equals_int (writer->dst_fd, reader->src_fd);
  fail_unless_equals_int (writer->dst_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (reader->src_format, RK_FORMAT_YCbCr_420_SP);
  fail_unless_equals_int (writer->dst_width, width);
  fail_unless_equals_int (writer->dst_height, height);
  fail_unless_equals_int (reader->src_width, width);
  fail_unless_equals_int (reader->src_height, height);
  fail_unless_equals_int (reader->src_x, 0);
  fail_unless_equals_int (reader->src_y, 0);
  fail_unless_equals_int (reader->src_rect_width, width);
  fail_unless_equals_int (reader->src_rect_height, height);
  fail_unless_equals_int (writer->dst_wstride, pitch);
  fail_unless_equals_int (reader->src_wstride, pitch);
  fail_unless_equals_int (writer->dst_hstride, rows);
  fail_unless_equals_int (reader->src_hstride, rows);
  fail_unless_equals_int (writer->dst_wstride * writer->dst_hstride, uv_offset);
  fail_unless_equals_int (reader->src_wstride * reader->src_hstride, uv_offset);
  fail_unless_equals_int (fstat (reader->src_fd, &info), 0);
  fail_unless_equals_uint64 (info.st_size, uv_offset + uv_offset / 2);
  g_print ("NV12 scratch %dx%d pitch=%d rows=%d UV=%d\n", width, height,
      pitch, rows, uv_offset);
}

typedef enum { CAMERA, TILE, REDUCED, CANVAS, OUTPUT } FitSurface;

typedef struct {
  gint fd;
  GstVideoFormat format;
  gint width, height, pitch, rows;
} ExpectedImage;

typedef struct {
  GstMppRgaOperation operation;
  FitSurface from, to;
  im_rect src, dst;
  gint usage;
  gboolean async;
} ExpectedJob;

static gint
buffer_fd (GstBuffer *buffer)
{
  return gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (buffer, 0));
}

/* These cases negotiate BT.709 NV12 input and BT.709 NV12 or sRGB BGRA
 * output. The expected layout comes from the fixture, never from a job. */
static void
check_request_list (const FakeRga *fake, const ExpectedImage images[],
    const ExpectedJob jobs[], guint count)
{
  const GstVideoColorimetry yuv = {GST_VIDEO_COLOR_RANGE_16_235,
    GST_VIDEO_COLOR_MATRIX_BT709, GST_VIDEO_TRANSFER_BT709,
    GST_VIDEO_COLOR_PRIMARIES_BT709};
  const GstVideoColorimetry rgb = {GST_VIDEO_COLOR_RANGE_0_255,
    GST_VIDEO_COLOR_MATRIX_RGB, GST_VIDEO_TRANSFER_SRGB,
    GST_VIDEO_COLOR_PRIMARIES_BT709};

  fail_unless_equals_int (fake->process_calls + fake->process_async_calls, count);
  fail_unless_equals_int (fake->job_count, count);
  for (guint i = 0; i < count; i++) {
    const ExpectedJob *job = &jobs[i];
    const ExpectedImage *src = &images[job->from], *dst = &images[job->to];
    const GstMppRgaIm2dRequest *actual = &fake->jobs[i];
    gboolean from_rgb = src->format == GST_VIDEO_FORMAT_BGRA;
    gboolean to_rgb = dst->format == GST_VIDEO_FORMAT_BGRA;
    gboolean image = job->operation == GST_MPP_RGA_OP_CONVERT ||
        job->operation == GST_MPP_RGA_OP_REDUCE;

    fail_unless_equals_int (fake->keys[i].operation, job->operation);
    fail_unless_equals_int (fake->keys[i].in_format, src->format);
    fail_unless_equals_int (fake->keys[i].out_format, dst->format);
    fail_unless_equals_int (fake->asynchronous[i], job->async);
    fail_unless_equals_int (actual->src_fd, src->fd);
    fail_unless_equals_int (actual->dst_fd, dst->fd);
    fail_unless_equals_int (actual->src_handle, 0);
    fail_unless_equals_int (actual->dst_handle, 0);
    fail_unless_equals_int (actual->src_format,
        from_rgb ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (actual->dst_format,
        to_rgb ? RK_FORMAT_BGRA_8888 : RK_FORMAT_YCbCr_420_SP);
    fail_unless_equals_int (actual->src_width, src->width);
    fail_unless_equals_int (actual->src_height, src->height);
    fail_unless_equals_int (actual->src_wstride, src->pitch);
    fail_unless_equals_int (actual->src_hstride, src->rows);
    fail_unless_equals_int (actual->dst_width, dst->width);
    fail_unless_equals_int (actual->dst_height, dst->height);
    fail_unless_equals_int (actual->dst_wstride, dst->pitch);
    fail_unless_equals_int (actual->dst_hstride, dst->rows);
    fail_unless_equals_int (actual->src_x, job->src.x);
    fail_unless_equals_int (actual->src_y, job->src.y);
    fail_unless_equals_int (actual->src_rect_width, job->src.width);
    fail_unless_equals_int (actual->src_rect_height, job->src.height);
    check_job (actual, job->dst.x, job->dst.y, job->dst.width, job->dst.height);
    fail_unless_equals_int (actual->usage, job->usage);
    fail_unless_equals_int (actual->core_mask, GST_RGA_CORE_RGA3_CORE1);
    fail_unless_equals_int (actual->priority, 4);
    fail_unless_equals_int (actual->interp, image ? IM_INTERP_CUBIC : IM_INTERP_DEFAULT);
    fail_unless_equals_int (actual->src_color_space_mode, IM_COLOR_SPACE_DEFAULT);
    fail_unless_equals_int (actual->dst_color_space_mode,
        !from_rgb && to_rgb ? IM_YUV_TO_RGB_BT709_LIMIT : IM_COLOR_SPACE_DEFAULT);
    fail_unless (gst_video_colorimetry_is_equal (&actual->colorspace_in,
            from_rgb ? &rgb : &yuv));
    fail_unless (gst_video_colorimetry_is_equal (&actual->colorspace_out,
            to_rgb ? &rgb : &yuv));
    fail_if (actual->csc_fallback);
  }
}

static void
check_pending_images (TestConvert *test, const FakeRga *fake,
    const ExpectedImage images[])
{
  guint64 signal = 1;
  GstBaseTransform *base = GST_BASE_TRANSFORM (test->convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);

  fail_unless_equals_int (fake->fences_handed_out, 1);
  for (guint phase = 0; phase < 2; phase++) {
    if (phase)
      inject_flush_pair (base);
    fail_unless_equals_int (gst_mpp_rga_fence_status (fake->fences[0], 0),
        GST_MPP_RGA_FENCE_PENDING);
    for (guint i = TILE; i <= CANVAS; i++) {
      const ExpectedImage *img = &images[i];
      struct stat st;
      if (!img->width)
        continue;
      fail_unless_equals_int (fstat (img->fd, &st), 0);
      fail_unless_equals_uint64 (st.st_size,
          img->format == GST_VIDEO_FORMAT_BGRA ? img->pitch * img->rows * 4 :
          img->pitch * img->rows * 3 / 2);
    }
  }
  fail_unless_equals_int (write (fake->fences[0], &signal, sizeof signal), sizeof signal);
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
  fail_unless_fences_closed (fake);
  for (guint i = REDUCED; i <= CANVAS; i++)
    if (images[i].width)
      fail_unless (fcntl (images[i].fd, F_GETFD) == -1 && errno == EBADF);
}

static void
configure_request_case (TestConvert *test, guint depth)
{
  g_object_set (test->convert, "fit", TRUE, "async-depth", depth,
      "core-mask", GST_RGA_CORE_RGA3_CORE1, "priority", 4,
      "interpolation", IM_INTERP_CUBIC, NULL);
}

GST_START_TEST (test_fit_direct_request_lists)
{
  const ExpectedJob horizontal[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,136,82}, {0,0,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,136,82}, {0,1264,1080,656}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {0,656,1080,608}, IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  const ExpectedJob vertical[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,82,136}, {0,0,656,1080}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,82,136}, {1264,0,656,1080}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {656,0,608,1080}, IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  const ExpectedJob fill[] = {
    {GST_MPP_RGA_OP_CONVERT, CAMERA, OUTPUT, {16,8,1920,1080},
        {0,0,1920,1080}, IM_HAL_TRANSFORM_FLIP_V, FALSE}
  };
  for (guint i = 0; i < 3; i++) {
    FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    gint w = i ? 1920 : 1080, h = i ? 1080 : 1920;
    gint pitch = i ? 1920 : 1088, rows = i ? 1088 : 1920;
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 1936, 1088, 1936, 1088);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, w, h, pitch, rows);
    ExpectedImage images[] = {
      [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 1936, 1088, 1936, 1088},
      [TILE] = {-1, GST_VIDEO_FORMAT_NV12, 512, 512, 512, 512},
      [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, w, h, pitch, rows}
    };

    configure_request_case (&test, 0);
    g_object_set (test.convert, "crop-x", 16u, "crop-y", 8u, "vflip", TRUE,
        "rotation", i == 1 ? 90 : 0, NULL);
    set_convert_caps (test.convert,
        "video/x-raw,format=NV12,width=1936,height=1088,colorimetry=bt709",
        i ? "video/x-raw,format=NV12,width=1920,height=1080,colorimetry=bt709" :
        "video/x-raw,format=NV12,width=1080,height=1920,colorimetry=bt709");
    cache_transform (&test, in, out);
    fail_unless_equals_int (alloc->allocations, i == 2 ? 0 : 1);
    images[TILE].fd = alloc->tile_fd;
    check_request_list (&fake, images, i == 2 ? fill : i ? vertical : horizontal,
        i == 2 ? 1 : 3);
    guint64 fallback;
    g_object_get (test.convert, "csc-fallback-frames", &fallback, NULL);
    fail_unless_equals_uint64 (fallback, 0);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_reduce_only_picture_fence)
{
  for (guint bars = 0; bars <= 1; bars++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
      .unsignalled = TRUE};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 2160, 3840, 2160, 3840);
    g_autoptr (GstBuffer) out = bars ? new_nv12_buffer (TRUE, 640, 360, 640, 368) :
        new_nv12_buffer (TRUE, 180, 320, 192, 320);
    ExpectedImage images[] = {
      [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 2160, 3840, 2160, 3840},
      [REDUCED] = {-1, GST_VIDEO_FORMAT_NV12, 270, 480, 272, 480},
      [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, bars ? 640 : 180,
        bars ? 360 : 320, bars ? 640 : 192, bars ? 368 : 320}
    };
    const ExpectedJob jobs[] = {
      {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,68,46}, {0,0,218,360}, 0, FALSE},
      {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,68,46}, {420,0,220,360}, 0, FALSE},
      {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED, {0,0,2160,3840},
          {0,0,270,480}, 0, FALSE},
      {GST_MPP_RGA_OP_CONVERT, REDUCED, OUTPUT, {0,0,270,480},
          {bars ? 218 : 0, 0, bars ? 202 : 180, bars ? 360 : 320}, 0, TRUE}
    };

    configure_request_case (&test, 1);
    set_convert_caps (test.convert,
        "video/x-raw,format=NV12,width=2160,height=3840,colorimetry=bt709",
        bars ? "video/x-raw,format=NV12,width=640,height=360,colorimetry=bt709" :
        "video/x-raw,format=NV12,width=180,height=320,colorimetry=bt709");
    cache_transform (&test, in, out);
    fail_unless_equals_int (alloc->allocations, 1 + bars);
    if (bars)
      images[TILE] = (ExpectedImage) {alloc->allocated_fd[0],
        GST_VIDEO_FORMAT_NV12, 512, 512, 512, 512};
    images[REDUCED].fd = alloc->allocated_fd[bars];
    check_request_list (&fake, images, jobs + (bars ? 0 : 2), bars ? 4 : 2);
    check_pending_images (&test, &fake, images);
    test_convert_clear (&test);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_rotated_canvas_requests_and_sizes)
{
  const struct {
    gint side, width, pitch, rows, left, right, source_height;
    gboolean reduce;
  } geometry[] = {
    {320, 452, 320, 464, 66, 66, 10, FALSE},
    {322, 388, 336, 400, 32, 34, 4, FALSE},
    {320, 386, 320, 400, 32, 34, 4, TRUE}
  };
  const struct {
    gboolean horizontal, vertical;
    gint rotated;
  } flips[] = {
    {FALSE, TRUE, IM_HAL_TRANSFORM_FLIP_H},
    {TRUE, FALSE, IM_HAL_TRANSFORM_FLIP_V},
    {TRUE, TRUE, IM_HAL_TRANSFORM_FLIP_H_V},
    {FALSE, FALSE, 0}
  };
  const gint turns[] = {IM_HAL_TRANSFORM_ROT_90, IM_HAL_TRANSFORM_ROT_180,
    IM_HAL_TRANSFORM_ROT_270, 0};

  for (guint i = 0; i < G_N_ELEMENTS (geometry); i++) {
    gint side = geometry[i].side, width = geometry[i].width;
    gint pitch = geometry[i].pitch, rows = geometry[i].rows;
    gint left = geometry[i].left, right = geometry[i].right;
    gboolean reduce = geometry[i].reduce;
    gint src = reduce ? 2880 : side, input_pitch = reduce ? 2880 : pitch;
    gint picture = reduce ? 360 : side;
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, src, src, input_pitch, src);
    g_autofree gchar *input_caps = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,colorimetry=bt709", src, src);

    for (guint bgra = 0; bgra <= 1; bgra++) {
      GstVideoFormat fmt = bgra ? GST_VIDEO_FORMAT_BGRA : GST_VIDEO_FORMAT_NV12;
      gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
      gint strides[GST_VIDEO_MAX_PLANES] = {rows * 4};
      g_autoptr (GstBuffer) out = bgra ?
          new_video_buffer (TRUE, fmt, width, side, 1, offsets, strides,
              strides[0] * side) : new_nv12_buffer (TRUE, width, side, rows, pitch);
      g_autofree gchar *output_caps = g_strdup_printf ("video/x-raw,format=%s,"
          "width=%d,height=%d,colorimetry=%s", bgra ? "BGRA" : "NV12",
          width, side, bgra ? "sRGB" : "bt709");

      /* Cross every rotation with every flip on the 66-pixel boundary.
       * The other layouts vary padding and intermediate ownership. */
      guint variants = i == 0 ? G_N_ELEMENTS (turns) * G_N_ELEMENTS (flips) :
          G_N_ELEMENTS (flips);
      for (guint variant = 0; variant < variants; variant++) {
        FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
          .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
          .unsignalled = TRUE};
        TestConvert test = test_convert_new (&fake);
        TestDmaAllocator *alloc = fit_allocator (&test);
        guint f = variant % G_N_ELEMENTS (flips);
        guint turn = variant / G_N_ELEMENTS (flips);
        ExpectedImage images[] = {
          [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, src, src, input_pitch, src},
          [OUTPUT] = {buffer_fd (out), fmt, width, side, rows, bgra ? side : pitch}
        };
        ExpectedJob jobs[5] = {
          {GST_MPP_RGA_OP_BAR, TILE, CANVAS, {0,0,68,geometry[i].source_height},
              {0,0,side,left}, 0, FALSE},
          {GST_MPP_RGA_OP_BAR, TILE, CANVAS, {0,0,68,i ? 6 : 10},
              {0,side + left,side,right}, 0, FALSE}
        };
        guint n = 2;

        configure_request_case (&test, 1);
        g_object_set (test.convert, "rotation", turn * 90, "hflip",
            flips[f].horizontal, "vflip", flips[f].vertical, NULL);
        set_convert_caps (test.convert, input_caps, output_caps);
        cache_transform (&test, in, out);
        fail_unless_equals_int (alloc->allocations, 2 + reduce);
        images[TILE] = (ExpectedImage) {alloc->allocated_fd[0], fmt, 512, 512, 512, 512};
        images[CANVAS] = (ExpectedImage) {alloc->allocated_fd[1], fmt, side,
          width, pitch, rows};
        if (reduce) {
          images[REDUCED] = (ExpectedImage) {alloc->allocated_fd[2],
            GST_VIDEO_FORMAT_NV12, 360, 360, 368, 368};
          jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED,
            {0,0,2880,2880}, {0,0,360,360}, 0, FALSE};
        }
        jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_CONVERT,
          reduce ? REDUCED : CAMERA, CANVAS, {0,0,picture,picture},
          {0,left,side,side}, turns[turn] | flips[f].rotated, FALSE};
        jobs[n++] = (ExpectedJob) {GST_MPP_RGA_OP_ROTATE_CANVAS, CANVAS, OUTPUT,
          {0,0,side,width}, {0,0,width,side}, IM_HAL_TRANSFORM_ROT_270, TRUE};
        check_request_list (&fake, images, jobs, n);
        check_pending_images (&test, &fake, images);
        test_convert_clear (&test);
      }
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_anamorphic_mixed_scale)
{
  /* PAR maps either extreme raster to the canvas. One axis needs a
   * reduction pass; the other must not be enlarged by that pass. */
  const struct {
    gint sw, sh, w, h;
  } cases[] = {
    {68, 2562, 320, 320}, {2562, 68, 320, 320},
    {68, 2562, 640, 320}, {2562, 68, 320, 640},
    {68, 2562, 560, 320}, {2562, 68, 320, 560},
    {4608, 544, 68, 68}, {544, 4608, 68, 68}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);

  fit_allocator (&test);
  g_object_set (base, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    gint sw = cases[i].sw, sh = cases[i].sh, w = cases[i].w, h = cases[i].h;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d,pixel-aspect-ratio=%d/%d", sw, sh, w * sh, h * sw);
    g_autofree gchar *dst = g_strdup_printf ("video/x-raw,format=NV12,"
        "width=%d,height=%d", w, h);
    g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, sw, sh,
        GST_ROUND_UP_16 (sw), sh);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, w, h, GST_ROUND_UP_16 (w), h);
    GstFlowReturn flow;

    set_convert_caps (test.convert, src, dst);
    fake.job_count = 0;
    flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
    if (w != 320 || h != 320) {
      fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
      fail_unless_equals_int (fake.job_count, 0);
    } else {
      fail_unless_equals_int (flow, GST_FLOW_OK);
      fail_unless_equals_int (fake.job_count, 2);
      check_job (fake.jobs, 0, 0, sw == 68 ? 68 : 322, sh == 68 ? 68 : 322);
      check_job (fake.jobs + 1, 0, 0, 320, 320);
    }
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_rotated_reduction_minimum_pitch)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 68, 2560, 80, 2560);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 256, 128, 256, 128);
  /* A rotated 256x64 picture needs the first pass to keep a legal
   * 68-pixel source width even though the final height is only 64. */
  const ExpectedJob jobs[] = {
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,68,4}, {0,0,256,32}, 0, FALSE},
    {GST_MPP_RGA_OP_BAR, TILE, OUTPUT, {0,0,68,4}, {0,96,256,32}, 0, FALSE},
    {GST_MPP_RGA_OP_REDUCE, CAMERA, REDUCED, {0,0,68,2560}, {0,0,68,320}, 0, FALSE},
    {GST_MPP_RGA_OP_CONVERT, REDUCED, OUTPUT, {0,0,68,320}, {0,32,256,64},
        IM_HAL_TRANSFORM_ROT_90, FALSE}
  };
  ExpectedImage images[] = {
    [CAMERA] = {buffer_fd (in), GST_VIDEO_FORMAT_NV12, 68, 2560, 80, 2560},
    [TILE] = {-1, GST_VIDEO_FORMAT_NV12, 512, 512, 512, 512},
    [REDUCED] = {-1, GST_VIDEO_FORMAT_NV12, 68, 320, 80, 320},
    [OUTPUT] = {buffer_fd (out), GST_VIDEO_FORMAT_NV12, 256, 128, 256, 128}
  };

  configure_request_case (&test, 0);
  g_object_set (test.convert, "rotation", 90, NULL);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=68,height=2560,"
      "pixel-aspect-ratio=160/17,colorimetry=bt709",
      "video/x-raw,format=NV12,width=256,height=128,colorimetry=bt709");
  cache_transform (&test, in, out);
  fail_unless_equals_int (alloc->allocations, 2);
  images[TILE].fd = alloc->allocated_fd[0];
  images[REDUCED].fd = alloc->allocated_fd[1];
  check_request_list (&fake, images, jobs, G_N_ELEMENTS (jobs));
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_reduction_crops_once_and_converts_on_the_rgb_leg)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstMppRgaIm2dRequest *reduce = fake.jobs + 2, *picture = fake.jobs + 3;
  gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
  gint input_stride[GST_VIDEO_MAX_PLANES] = { 2160 * 4 };
  gint output_stride[GST_VIDEO_MAX_PLANES] = { 640 * 4 };

  g_object_set (test.convert, "fit", TRUE, "crop-y", 8u, NULL);
  for (guint rgb_in = 0; rgb_in <= 1; rgb_in++) {
    g_autoptr (GstBuffer) in = rgb_in ?
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 2160, 3848, 1,
            offsets, input_stride, 2160 * 3848 * 4) :
        new_nv12_buffer (TRUE, 2160, 3848, 2160, 3848);
    g_autoptr (GstBuffer) out = rgb_in ?
        new_nv12_buffer (TRUE, 640, 360, 640, 368) :
        new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA, 640, 360, 1,
            offsets, output_stride, 640 * 360 * 4);

    set_convert_caps (test.convert, rgb_in ?
        "video/x-raw,format=BGRA,width=2160,height=3848,colorimetry=sRGB" :
        "video/x-raw,format=NV12,width=2160,height=3848,colorimetry=bt709",
        rgb_in ? "video/x-raw,format=NV12,width=640,height=360,colorimetry=bt709" :
        "video/x-raw,format=BGRA,width=640,height=360,colorimetry=sRGB");
    fake.job_count = 0;
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 4);
    check_bar_source (fake.jobs, allocator);
    check_bar_source (fake.jobs + 1, allocator);
    check_job (reduce, 0, 0, 270, 480);
    check_job (picture, 218, 0, 202, 360);
    fail_unless_equals_int (reduce->src_y, 8);
    fail_unless_equals_int (reduce->src_rect_height, 3840);
    fail_unless_equals_int (picture->src_y, 0);
    fail_unless_equals_int (reduce->dst_color_space_mode,
        rgb_in ? IM_RGB_TO_YUV_BT709_LIMIT : IM_COLOR_SPACE_DEFAULT);
    fail_unless_equals_int (picture->dst_color_space_mode,
        rgb_in ? IM_COLOR_SPACE_DEFAULT : IM_YUV_TO_RGB_BT709_LIMIT);
    fail_unless_equals_int (reduce->colorspace_out.matrix, GST_VIDEO_COLOR_MATRIX_BT709);
    fail_unless (gst_video_colorimetry_is_equal (&reduce->colorspace_out,
            &picture->colorspace_in));
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_thin_sides_and_intermediate_survive_quarantine)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS,
    .unsignalled = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  GstMppRgaIm2dRequest *jobs = fake.jobs;
  guint64 signal = 1;
  gint canvas, intermediate;

  TestDmaAllocator *allocator = fit_allocator (&test);
  g_object_set (base, "fit", TRUE, "async-depth", 1, "rotation", 270,
      "hflip", TRUE, "crop-x", 16u, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 2896, 2880, 386, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.process_calls, 4);
  fail_unless_equals_int (fake.process_async_calls, 1);
  check_bar_source (jobs, allocator);
  check_bar_source (jobs + 1, allocator);
  check_job (jobs, 0, 0, 320, 32);
  check_job (jobs + 1, 0, 352, 320, 34);
  check_job (jobs + 2, 0, 0, 360, 360);
  check_job (jobs + 3, 0, 32, 320, 320);
  check_job (jobs + 4, 0, 0, 386, 320);
  fail_unless_equals_int (jobs[2].src_x, 16);
  fail_unless_equals_int (jobs[2].usage, 0);
  fail_unless_equals_int (jobs[3].usage, IM_HAL_TRANSFORM_FLIP_V);
  fail_unless_equals_int (jobs[4].usage, IM_HAL_TRANSFORM_ROT_270);
  canvas = jobs[4].src_fd;
  intermediate = jobs[2].dst_fd;
  fail_unless_equals_int (jobs[3].src_fd, intermediate);
  fail_unless_equals_int (jobs[0].dst_fd, canvas);
  fail_unless_equals_int (jobs[1].dst_fd, canvas);
  fail_unless_equals_int (jobs[3].dst_fd, canvas);
  fail_unless (canvas != jobs[4].dst_fd && canvas != intermediate);
  /* The UV plane follows padded Y rows, not the visible 360 or 386.
   * All three writers must address the same canvas as the final reader. */
  check_nv12_scratch (jobs + 2, jobs + 3, 360, 360, 368, 368, 135424);
  check_nv12_scratch (jobs, jobs + 4, 320, 386, 320, 400, 128000);
  check_nv12_scratch (jobs + 1, jobs + 4, 320, 386, 320, 400, 128000);
  check_nv12_scratch (jobs + 3, jobs + 4, 320, 386, 320, 400, 128000);
  klass->sink_event (base, gst_event_new_flush_start ());
  klass->sink_event (base, gst_event_new_flush_stop (TRUE));
  fail_unless (fcntl (canvas, F_GETFD) >= 0 && fcntl (intermediate, F_GETFD) >= 0);
  fail_unless_equals_int (write (fake.fences[0], &signal, sizeof signal),
      sizeof signal);
  fail_unless (klass->stop (base));
  fail_unless (fcntl (canvas, F_GETFD) == -1 && errno == EBADF);
  fail_unless (fcntl (intermediate, F_GETFD) == -1 && errno == EBADF);
  fail_unless_fences_closed (&fake);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_while_planning_or_before_async)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);

  g_object_set (base, "fit", TRUE, "async-depth", 1, NULL);
  fake.flush_target = base;
  allocator->flush_on_alloc = base;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
      GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.job_count, 0);
  fake.flush_before_async = TRUE;
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
      GST_FLOW_FLUSHING);
  fail_unless_equals_int (fake.job_count, 2);
  fail_unless_equals_int (fake.process_async_calls, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_at_last_bar_and_picture)
{
  for (guint depth = 0; depth <= 1; depth++) {
    /* Flush on return from the first bar (before the second), inside the
     * second, then inside the picture itself. A full pair leaves flushing
     * false, so only the generation can prevent stale publication. */
    for (guint job = 1; job <= 3; job++) {
      FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
        .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
      TestConvert test = test_convert_new (&fake);
      TestDmaAllocator *allocator = fit_allocator (&test);
      GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
      GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
      g_autoptr (GstBus) bus = gst_bus_new ();
      GstBuffer *in = new_nv12_buffer (TRUE, 1920, 1080, 1920, 1088);
      GstBuffer *out = new_nv12_buffer (TRUE, 1080, 1920, 1088, 1920);
      gint destroyed = 0;
      guint async_jobs = depth && job == 3;

      gst_mini_object_weak_ref (GST_MINI_OBJECT (in),
          escaped_buffer_destroyed, &destroyed);
      gst_mini_object_weak_ref (GST_MINI_OBJECT (out),
          escaped_buffer_destroyed, &destroyed);
      fake.flush_target = base;
      fake.flush_job = job;
      gst_element_set_bus (GST_ELEMENT (base), bus);
      g_object_set (base, "fit", TRUE, "async-depth", depth, NULL);
      set_convert_caps (test.convert,
          "video/x-raw,format=NV12,width=1920,height=1080",
          "video/x-raw,format=NV12,width=1080,height=1920");
      fail_unless_equals_int (klass->transform (base, in, out), GST_FLOW_FLUSHING);
      fail_unless_equals_int (fake.job_count, job);
      fail_unless_equals_int (fake.process_calls, job - async_jobs);
      fail_unless_equals_int (fake.process_async_calls, async_jobs);
      check_bar_source (fake.jobs, allocator);
      check_job (fake.jobs, 0, 0, 1080, 656);
      if (job >= 2) {
        check_bar_source (fake.jobs + 1, allocator);
        check_job (fake.jobs + 1, 0, 1264, 1080, 656);
      }
      if (job == 3)
        check_job (fake.jobs + 2, 0, 656, 1080, 608);
      gst_buffer_unref (in);
      gst_buffer_unref (out);
      fail_unless (klass->stop (base));
      fail_unless_equals_int (g_atomic_int_get (&destroyed), 2);
      fail_unless_fences_closed (&fake);
      fail_unless (gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR) == NULL);
      gst_element_set_bus (GST_ELEMENT (base), NULL);
      fail_unless (fcntl (allocator->tile_fd, F_GETFD) == -1 && errno == EBADF);
      g_print ("FLUSH depth=%u jobs=%u async=%u released=%d\n",
          depth, job, async_jobs, destroyed);
      test_convert_clear (&test);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_flush_between_jobs)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  guint i;

  fit_allocator (&test);
  fake.flush_target = GST_BASE_TRANSFORM (test.convert);
  g_object_set (test.convert, "fit", TRUE, "async-depth", 1, NULL);
  for (i = 1; i <= 4; i++) {
    fake.flush_job = i;
    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
        GST_FLOW_FLUSHING);
    fail_unless_equals_int (fake.job_count, i);
    fail_unless_equals_int (fake.process_async_calls, 0);
    fail_unless (fcntl (fake.jobs[0].dst_fd, F_GETFD) == -1 && errno == EBADF);
    if (i >= 3)
      fail_unless (fcntl (fake.jobs[2].dst_fd, F_GETFD) == -1 && errno == EBADF);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_failure_stops_publication_and_isolates_picture)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstHarness *h;
  guint64 dropped;
  guint i;
  const guint faults[] = {4, 2, 3, 4, 5};
  const guint picture_failures[] = {1, 1, 1, 2, 0};
  const GstMppRgaOperation failed_op[] = { GST_MPP_RGA_OP_CONVERT,
    GST_MPP_RGA_OP_BAR, GST_MPP_RGA_OP_REDUCE, GST_MPP_RGA_OP_CONVERT,
    GST_MPP_RGA_OP_ROTATE_CANVAS };
  TestDmaAllocator *allocator = fit_allocator (&test);

  gst_object_ref_sink (test.convert);
  g_object_set (test.convert, "fit", TRUE, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test.convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (allocator), NULL);
  gst_harness_set_caps_str (h,
      "video/x-raw(memory:DMABuf),format=NV12,width=2880,height=2880,framerate=30/1",
      "video/x-raw(memory:DMABuf),format=NV12,width=384,height=320,framerate=30/1");
  for (i = 0; i < G_N_ELEMENTS (faults); i++) {
    fake.job_count = 0;
    fake.fail_job = faults[i];
    fail_unless_equals_int (gst_harness_push (h,
            new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880)), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, faults[i]);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
    fail_unless_equals_uint64 (dropped, i + 1);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        picture_failures[i]);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            failed_op[i], GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        i == 3 ? 2 : 1);
    g_print ("FAILED %s job %u: dropped=%" G_GUINT64_FORMAT
        " queued=0 picture failures=%u\n",
        gst_mpp_rga_operation_name (failed_op[i]), faults[i], dropped,
        picture_failures[i]);
  }
  /* A failed synchronous prefix at depth one must not lose the previous
   * good frame, or leave the ready slot occupied for the next input. */
  fake.async_supported = TRUE;
  fake.async_result = IM_STATUS_SUCCESS;
  g_object_set (test.convert, "async-depth", 1, NULL);
  for (i = 0; i < 3; i++) {
    GstBuffer *in = new_nv12_buffer (TRUE, 2880, 2880, 2880, 2880);

    GST_BUFFER_PTS (in) = i * GST_SECOND;
    fake.job_count = 0;
    fake.fail_job = i == 1 ? 1 : 0;
    fail_unless_equals_int (gst_harness_push (h, in),
        i == 1 ? GST_FLOW_ERROR : GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), i == 2);
  }
  fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 2);
  for (i = 0; i < 2; i++) {
    GstBuffer *out = gst_harness_pull (h);

    fail_unless_equals_uint64 (GST_BUFFER_PTS (out), 2 * i * GST_SECOND);
    gst_buffer_unref (out);
  }
  fail_unless_equals_int (fake.process_async_calls, 2);
  fail_unless_fences_closed (&fake);
  gst_harness_teardown (h);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_bgra_pitch_before_any_bar)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  const gint pitches[] = { 606, 608, 612 };

  g_object_set (base, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=BGRA,width=606,height=320,colorimetry=sRGB");
  for (guint i = 0; i < G_N_ELEMENTS (pitches); i++) {
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
    gint strides[GST_VIDEO_MAX_PLANES] = { 4 * pitches[i] };
    g_autoptr (GstBuffer) out = new_video_buffer (TRUE, GST_VIDEO_FORMAT_BGRA,
        606, 320, 1, offsets, strides, strides[0] * 320);
    GstFlowReturn flow;

    fake.job_count = 0;
    flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
    if (pitches[i] == 606) {
      fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
      fail_unless_equals_int (fake.process_calls, 0);
      fail_unless_equals_int (fake.process_async_calls, 0);
    } else {
      fail_unless_equals_int (flow, GST_FLOW_OK);
      fail_unless_equals_int (fake.job_count, 3);
      check_bar_source (fake.jobs, allocator);
      check_bar_source (fake.jobs + 1, allocator);
      check_job (fake.jobs, 0, 0, 142, 320);
      check_job (fake.jobs + 1, 462, 0, 144, 320);
      check_job (fake.jobs + 2, 142, 0, 320, 320);
      for (guint j = 0; j < 3; j++)
        fail_unless_equals_int (fake.jobs[j].dst_wstride, pitches[i]);
    }
    g_print ("BGRA width=606 pitch=%d flow=%d jobs=%u\n",
        pitches[i], flow, fake.job_count);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_reuses_only_matching_imports_and_counts_csc_once)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
  TestConvert test = cache_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 640, 320, 640, 320);
  g_autoptr (GstBuffer) thin = new_nv12_buffer (TRUE, 386, 320, 400, 320);
  guint src_handle = 0, dst_handle = 0;
  guint64 count;

  g_object_set (test.convert, "fit", TRUE, NULL);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=NV12,width=640,height=320,colorimetry=bt601");
  for (guint i = 0; i < 3; i++) {
    fake.job_count = 0;
    g_object_set (test.convert, "async-depth", i == 1, NULL);
    cache_transform (&test, in, out);
    fail_unless_equals_int (fake.job_count, 3);
    check_bar_source (fake.jobs, allocator);
    check_bar_source (fake.jobs + 1, allocator);
    if (!i) {
      src_handle = fake.last_request.src_handle;
      dst_handle = fake.last_request.dst_handle;
      fail_unless (src_handle && dst_handle);
    }
    fail_unless_equals_int (fake.last_request.src_handle, src_handle);
    fail_unless_equals_int (fake.last_request.dst_handle, dst_handle);
    if (i == 1)
      inject_flush_pair (GST_BASE_TRANSFORM (test.convert));
    g_object_get (test.convert, "csc-fallback-frames", &count, NULL);
    fail_unless_equals_uint64 (count, i + 1);
  }
  fail_unless_fences_closed (&fake);
  /* Here the picture is synchronous and the last job is a same-format
   * rotation. It must read the scratch FD, not a cached camera handle. */
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=320,height=320,colorimetry=bt709",
      "video/x-raw,format=NV12,width=386,height=320,colorimetry=bt601");
  fake.job_count = 0;
  cache_transform (&test, in, thin);
  fail_unless_equals_int (fake.job_count, 4);
  fail_unless (fake.jobs[2].csc_fallback);
  fail_if (fake.jobs[3].csc_fallback);
  fail_unless_equals_int (fake.jobs[3].src_handle, 0);
  fail_unless_equals_int (fake.jobs[3].dst_handle, 0);
  fail_unless_equals_int (fake.jobs[3].src_fd, fake.jobs[2].dst_fd);
  g_object_get (test.convert, "csc-fallback-frames", &count, NULL);
  fail_unless_equals_uint64 (count, 4);
  test_convert_clear (&test);
  fail_unless_equals_int (outstanding_imports, 0);
}
GST_END_TEST;

GST_START_TEST (test_fit_off_preserves_ready_frame_on_async_error)
{
  FakeRga fake = {.available = TRUE, .async_supported = TRUE,
    .async_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *alloc = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstHarness *h;
  GstBuffer *ready = NULL;
  GstBuffer *previous = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=320,"
      "height=320,framerate=30/1";

  gst_object_ref_sink (test.convert);
  g_object_set (base, "fit", FALSE, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (base), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, caps, caps);
  GST_BUFFER_PTS (previous) = GST_SECOND;
  fail_unless_equals_int (gst_harness_push (h, previous), GST_FLOW_OK);
  fake.async_result = IM_STATUS_FAILED;
  fail_unless_equals_int (gst_harness_push (h,
          new_nv12_buffer (TRUE, 320, 320, 320, 320)), GST_FLOW_ERROR);
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->generate_output (
          base, &ready), GST_FLOW_OK);
  fail_unless (ready != NULL);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (ready), GST_SECOND);
  gst_buffer_unref (ready);
  gst_harness_teardown (h);
  test_convert_clear (&test);
  fail_unless_fences_closed (&fake);
}
GST_END_TEST;

/* Depth one over identical DMA-BUF caps. The output pool is built on the
 * test allocator, so a test can make it refuse a buffer. */
static GstHarness *
refusal_harness (TestConvert * test, TestDmaAllocator * alloc, gboolean fit)
{
  const gchar *caps = "video/x-raw(memory:DMABuf),format=NV12,width=320,"
      "height=320,framerate=30/1";
  GstHarness *h;

  gst_object_ref_sink (test->convert);
  g_object_set (test->convert, "fit", fit, "async-depth", 1, NULL);
  h = gst_harness_new_with_element (GST_ELEMENT (test->convert), "sink", "src");
  gst_harness_set_propose_allocator (h, gst_object_ref (alloc), NULL);
  gst_harness_set_caps_str (h, caps, caps);
  return h;
}

static GstFlowReturn
push_second (GstHarness * h, guint second, GstBuffer ** kept)
{
  GstBuffer *in = new_nv12_buffer (TRUE, 320, 320, 320, 320);

  GST_BUFFER_PTS (in) = second * GST_SECOND;
  if (kept)
    *kept = gst_buffer_ref (in);
  return gst_harness_push (h, in);
}

/* Take every free output buffer, then refuse the pool's size, so the next
 * input cannot get an output until recover_output(). */
static guint
refuse_output (GstHarness * h, TestDmaAllocator * alloc, GstBuffer ** held)
{
  GstBufferPoolAcquireParams params = {
    .flags = GST_BUFFER_POOL_ACQUIRE_FLAG_DONTWAIT };
  GstBufferPool *pool =
      gst_base_transform_get_buffer_pool (GST_BASE_TRANSFORM (h->element));
  GstStructure *config;
  GstFlowReturn flow;
  guint size, n = 0;

  fail_unless (pool != NULL);
  config = gst_buffer_pool_get_config (pool);
  fail_unless (gst_buffer_pool_config_get_params (config, NULL, &size, NULL,
          NULL));
  gst_structure_free (config);
  alloc->refuse_size = size;
  while ((flow = gst_buffer_pool_acquire_buffer (pool, &held[n], &params)) ==
      GST_FLOW_OK)
    fail_unless (++n < 2);
  fail_unless_equals_int (flow, GST_FLOW_ERROR);
  gst_object_unref (pool);
  return n;
}

static void
recover_output (TestDmaAllocator * alloc, GstBuffer ** held, guint n)
{
  alloc->refuse_size = 0;
  for (guint i = 0; i < n; i++)
    gst_buffer_unref (held[i]);
}

static void
pull_seconds (GstHarness * h, const guint * seconds, guint n)
{
  fail_unless_equals_int (gst_harness_buffers_in_queue (h), n);
  for (guint i = 0; i < n; i++) {
    GstBuffer *out = gst_harness_pull (h);

    fail_unless_equals_uint64 (GST_BUFFER_PTS (out), seconds[i] * GST_SECOND);
    gst_buffer_unref (out);
  }
}

GST_START_TEST (test_fit_output_pool_refusal)
{
  /* Downstream holds output 0 and frame 1 waits, so input 2 needs a new
   * pool buffer and is refused. Frame 1 must come out once the pool
   * recovers, ahead of input 3. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 1, 3 };

    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (push_second (h, 1, &waiting), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (refuse_output (h, alloc, held), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.process_async_calls, 2);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 1);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    recover_output (alloc, held, 0);
    fail_unless_equals_int (push_second (h, 3, NULL), GST_FLOW_OK);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 3);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_on_first_frame)
{
  /* Nothing waits yet: the pool cannot even fill its first buffers. The
   * refused frame must leave both slots free for the frames after it. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBufferPool *pool;
    GstStructure *config;
    guint size;
    const guint order[] = { 1, 2 };

    alloc->refuse_size = 320 * 320 * 3 / 2;
    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, 0);
    fail_unless_equals_int (fake.fences_handed_out, 0);
    pool = gst_base_transform_get_buffer_pool (GST_BASE_TRANSFORM (h->element));
    fail_unless (pool != NULL);
    fail_if (gst_buffer_pool_is_active (pool));
    config = gst_buffer_pool_get_config (pool);
    fail_unless (gst_buffer_pool_config_get_params (config, NULL, &size, NULL,
            NULL));
    fail_unless_equals_int (size, alloc->refuse_size);
    gst_structure_free (config);
    gst_object_unref (pool);
    alloc->refuse_size = 0;
    fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_OK);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_during_flush)
{
  /* A flush pair runs inside the refused allocation. The flush owns the
   * waiting frame and releases it; nothing may bring it back. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    GstSegment segment;
    const guint order[] = { 2 };
    guint n;

    fail_unless_equals_int (push_second (h, 0, &waiting), GST_FLOW_OK);
    n = refuse_output (h, alloc, held);
    fail_unless_equals_int (n, 1);
    alloc->flush_on_alloc = GST_BASE_TRANSFORM (h->element);
    fail_unless_equals_int (push_second (h, 1, NULL), GST_FLOW_ERROR);
    fail_unless (alloc->flush_on_alloc == NULL);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    recover_output (alloc, held, n);
    gst_segment_init (&segment, GST_FORMAT_TIME);
    fail_unless (gst_harness_push_event (h, gst_event_new_segment (&segment)));
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_OK);
    fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_twice)
{
  /* The spare buffer is held, so inputs 1 and 2 are both refused while
   * frame 0 waits. Frame 0 must survive both and lead after recovery. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 3 };
    guint n;

    fail_unless_equals_int (push_second (h, 0, &waiting), GST_FLOW_OK);
    n = refuse_output (h, alloc, held);
    fail_unless_equals_int (n, 1);
    for (guint i = 1; i <= 2; i++) {
      fail_unless_equals_int (push_second (h, i, NULL), GST_FLOW_ERROR);
      fail_unless_equals_int (gst_harness_buffers_in_queue (h), 0);
      fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    }
    fail_unless_equals_int (fake.process_async_calls, 1);
    recover_output (alloc, held, n);
    fail_unless_equals_int (push_second (h, 3, NULL), GST_FLOW_OK);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_output_pool_refusal_then_eos)
{
  /* End of stream follows the refusal while the pool is still refusing.
   * The waiting frame needs no new buffer and must still come out. */
  const gboolean fit_modes[] = { TRUE, FALSE };

  for (guint m = 0; m < G_N_ELEMENTS (fit_modes); m++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
      .async_supported = TRUE, .async_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);
    GstHarness *h = refusal_harness (&test, alloc, fit_modes[m]);
    GstBuffer *held[2] = { NULL, NULL }, *waiting;
    const guint order[] = { 0, 1 };

    fail_unless_equals_int (push_second (h, 0, NULL), GST_FLOW_OK);
    fail_unless_equals_int (push_second (h, 1, &waiting), GST_FLOW_OK);
    fail_unless_equals_int (refuse_output (h, alloc, held), 0);
    fail_unless_equals_int (push_second (h, 2, NULL), GST_FLOW_ERROR);
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 2);
    fail_unless (gst_harness_push_event (h, gst_event_new_eos ()));
    fail_unless_equals_int (GST_MINI_OBJECT_REFCOUNT_VALUE (waiting), 1);
    pull_seconds (h, order, G_N_ELEMENTS (order));
    fail_unless_equals_int (fake.process_async_calls, 2);
    recover_output (alloc, held, 0);
    gst_buffer_unref (waiting);
    gst_harness_teardown (h);
    test_convert_clear (&test);
    fail_unless_fences_closed (&fake);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_fault_charges_only_submitted_operation)
{
  const GstMppRgaOperation types[] = {GST_MPP_RGA_OP_BAR,
    GST_MPP_RGA_OP_REDUCE, GST_MPP_RGA_OP_CONVERT, GST_MPP_RGA_OP_ROTATE_CANVAS};
  const struct {
    guint width, height, output, job;
    GstMppRgaOperation failed;
    gboolean last;
  } cases[] = {
    {320, 320, 452, 1, GST_MPP_RGA_OP_BAR, FALSE},
    {320, 320, 452, 2, GST_MPP_RGA_OP_BAR, FALSE},
    {2880, 2880, 452, 3, GST_MPP_RGA_OP_REDUCE, FALSE},
    {2880, 2880, 452, 4, GST_MPP_RGA_OP_CONVERT, FALSE},
    {320, 320, 640, 3, GST_MPP_RGA_OP_CONVERT, TRUE},
    {320, 320, 452, 4, GST_MPP_RGA_OP_ROTATE_CANVAS, TRUE}
  };

  /* Distinct operation identifiers must stay distinguishable in backend
   * diagnostics. Neither English sentences nor particular names matter. */
  for (guint i = 0; i < G_N_ELEMENTS (types); i++) {
    const gchar *name = gst_mpp_rga_operation_name (types[i]);
    fail_if (g_strcmp0 (name, gst_mpp_rga_operation_name ((GstMppRgaOperation) -1)) == 0);
    for (guint j = 0; j < i; j++)
      fail_if (g_strcmp0 (name, gst_mpp_rga_operation_name (types[j])) == 0);
  }
  for (guint depth = 0; depth <= 1; depth++) {
    for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
      gboolean async = depth && cases[i].last;
      FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
        .async_supported = TRUE, .async_result = IM_STATUS_FAILED,
        .fail_job = cases[i].job};
      TestConvert test = test_convert_new (&fake);
      guint64 dropped;

      fit_allocator (&test);
      configure_request_case (&test, depth);
      fail_unless_equals_int (fit_nv12 (&test, cases[i].width, cases[i].height,
              cases[i].output, 320), GST_FLOW_ERROR);
      fail_unless_equals_int (fake.process_calls, cases[i].job - async);
      fail_unless_equals_int (fake.process_async_calls, async);
      g_object_get (test.convert, "conversion-dropped-frames", &dropped, NULL);
      fail_unless_equals_uint64 (dropped, 1);
      for (guint k = 0; k < G_N_ELEMENTS (types); k++)
        fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
                types[k], GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
            types[k] == cases[i].failed);
      fail_unless_equals_int (fake.keys[cases[i].job - 1].operation, cases[i].failed);
      test_convert_clear (&test);
      fail_unless_fences_closed (&fake);
    }
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_picture_demotion_despite_successful_bars)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS,
    .fail_job = 3};
  TestConvert test = test_convert_new (&fake);
  g_autoptr (GstBus) bus = gst_bus_new ();

  fit_allocator (&test);
  gst_element_set_bus (GST_ELEMENT (test.convert), bus);
  g_object_set (test.convert, "fit", TRUE, NULL);
  for (guint i = 0; i <= GST_MPP_RGA_DEMOTION_THRESHOLD; i++) {
    gboolean demoted = i == GST_MPP_RGA_DEMOTION_THRESHOLD;
    g_autoptr (GstMessage) message = NULL;
    g_autoptr (GError) error = NULL;

    fake.job_count = 0;
    fail_unless_equals_int (fit_nv12 (&test, 320, 320, 640, 320),
        demoted ? GST_FLOW_NOT_NEGOTIATED : GST_FLOW_ERROR);
    fail_unless_equals_int (fake.job_count, demoted ? 2 : 3);
    message = pop_error (bus);
    gst_message_parse_error (message, &error, NULL);
    fail_unless (g_error_matches (error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION));
    /* The ninth picture is refused before submission. It cannot charge
     * another failure or disturb the healthy bar tuple. */
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_CONVERT, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12),
        demoted ? GST_MPP_RGA_DEMOTION_THRESHOLD : i + 1);
    fail_unless_equals_int (gst_mpp_rga_backend_tuple_failures (test.backend,
            GST_MPP_RGA_OP_BAR, GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_NV12), 0);
  }
  gst_element_set_bus (GST_ELEMENT (test.convert), NULL);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_zero_is_a_valid_dma_fd)
{
  /* Give fd 0 to each private surface in turn. Preserve the runner's
   * stdin across each case, including when running without Check forks. */
  gint saved = fcntl (STDIN_FILENO, F_DUPFD_CLOEXEC, 3);

  fail_unless (saved >= 0 || errno == EBADF);
  if (saved < 0)
    fail_unless_equals_int (open ("/dev/null", O_RDONLY), 0);
  for (guint which = 1; which <= 3; which++) {
    FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
    TestConvert test = test_convert_new (&fake);
    TestDmaAllocator *alloc = fit_allocator (&test);

    alloc->zero_fd_at = which;
    configure_request_case (&test, 0);
    fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320), GST_FLOW_OK);
    fail_unless_equals_int (fake.job_count, 5);
    fail_unless_equals_int (alloc->allocated_fd[which - 1], 0);
    fail_unless_equals_int (fake.jobs[which == 1 ? 0 : which == 2 ? 4 : 3].src_fd, 0);
    test_convert_clear (&test);
    fail_unless_equals_int (open ("/dev/null", O_RDONLY), 0);
  }
  if (saved >= 0) {
    fail_unless_equals_int (dup2 (saved, STDIN_FILENO), STDIN_FILENO);
    close (saved);
  } else {
    close (STDIN_FILENO);
  }
}
GST_END_TEST;

GST_START_TEST (test_fit_missing_dma_allocator)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 640, 320, 640, 320);
  struct rlimit original, limited;
  GstFlowReturn flow;
  GstAllocator *saved = gst_allocator_find (NULL);
  TestDmaAllocator *fallback = g_object_new (test_dma_allocator_get_type (), NULL);

  fail_unless (saved != NULL);
  gst_object_ref_sink (fallback);
  fallback->refuse_tile = TRUE;
  configure_request_case (&test, 0);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=320,height=320",
      "video/x-raw,format=NV12,width=640,height=320");
  /* Only this test process, only during transform: the lazy allocator
   * cannot open a heap even if one is installed. Existing FDs stay live. */
  fail_unless_equals_int (getrlimit (RLIMIT_NOFILE, &original), 0);
  limited = original;
  limited.rlim_cur = 0;
  gst_allocator_set_default (gst_object_ref (fallback));
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &limited), 0);
  flow = GST_BASE_TRANSFORM_GET_CLASS (base)->transform (base, in, out);
  fail_unless_equals_int (setrlimit (RLIMIT_NOFILE, &original), 0);
  gst_allocator_set_default (saved);
  fail_unless_equals_int (fallback->refused_tiles, 0);
  gst_object_unref (fallback);
  fail_unless_equals_int (flow, GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fake.job_count, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_unavailable_scratch_and_debug_staging)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) in = new_nv12_buffer (TRUE, 320, 320, 320, 320);
  g_autoptr (GstBuffer) out = new_nv12_buffer (FALSE, 320, 320, 320, 320);
  guint64 rejected, dropped;

  g_object_set (base, "fit", TRUE, NULL);
  allocator->refuse_size = 320 * 400 * 3 / 2;
  fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
      GST_FLOW_NOT_NEGOTIATED);
  allocator->refuse_size = 368 * 368 * 3 / 2;
  fail_unless_equals_int (fit_nv12 (&test, 2880, 2880, 386, 320),
      GST_FLOW_NOT_NEGOTIATED);
  g_object_get (base, "layout-rejections", &rejected,
      "conversion-dropped-frames", &dropped, NULL);
  fail_unless_equals_uint64 (rejected, 2);
  fail_unless_equals_uint64 (dropped, 2);
  g_setenv ("GST_MPP_ALLOW_CPU_COPY", "1", TRUE);
  set_convert_caps (test.convert, "video/x-raw,format=NV12,width=320,height=320",
      "video/x-raw,format=NV12,width=320,height=320");
  fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (
          base, in, out), GST_FLOW_NOT_NEGOTIATED);
  g_unsetenv ("GST_MPP_ALLOW_CPU_COPY");
  fail_unless_equals_int (fake.process_calls, 0);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_input_stride_and_crop_limits)
{
  const struct {
    GstVideoFormat format;
    gint pitch, rows, x, y, w, h;
    GstFlowReturn expected;
  } cases[] = {
    {GST_VIDEO_FORMAT_YUY2, 328, 320, 0, 0, 320, 320, GST_FLOW_OK},
    {GST_VIDEO_FORMAT_YUY2, 324, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 328, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 320, 321, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 65536, 320, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_NV16, 320, 65536, 0, 0, 320, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 1, 0, 318, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 319, 320, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 320, 319, GST_FLOW_NOT_NEGOTIATED},
    {GST_VIDEO_FORMAT_BGRA, 320, 320, 0, 0, 66, 320, GST_FLOW_NOT_NEGOTIATED}
  };
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);

  TestDmaAllocator *alloc = fit_allocator (&test);
  guint64 rejected;
  g_object_set (base, "fit", TRUE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    GstVideoFormat format = cases[i].format;
    g_autofree gchar *src = g_strdup_printf ("video/x-raw,format=%s,"
        "width=320,height=320", gst_video_format_to_string (format));
    gsize offsets[GST_VIDEO_MAX_PLANES] = { 0 };
    gint stride[GST_VIDEO_MAX_PLANES] = {
      cases[i].pitch * (format == GST_VIDEO_FORMAT_BGRA ? 4 : 2)
    };
    g_autoptr (GstBuffer) in = format == GST_VIDEO_FORMAT_NV16 ?
        new_nv16_buffer (TRUE, 320, 320, cases[i].pitch, cases[i].rows) :
        new_video_buffer (TRUE, format, 320, 320, 1, offsets, stride,
            stride[0] * 320);

    set_convert_caps (test.convert, src, "video/x-raw,format=NV12,width=320,height=320");
    g_object_set (base, "crop-x", cases[i].x, "crop-y", cases[i].y,
        "crop-w", cases[i].w, "crop-h", cases[i].h, NULL);
    fake.job_count = 0;
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (base)->transform (
            base, in, out), cases[i].expected);
    fail_unless_equals_int (fake.job_count, cases[i].expected == GST_FLOW_OK);
  }
  /* Invalid source rectangles must be refused before allocating any
   * surface, not belatedly after constructing the bar list. */
  fail_unless_equals_int (alloc->allocations, 0);
  g_object_get (base, "layout-rejections", &rejected, NULL);
  fail_unless_equals_uint64 (rejected, G_N_ELEMENTS (cases) - 1);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_visible_size_endpoints)
{
  FakeRga fake = {.available = TRUE, .submit_im2d = TRUE};
  TestConvert test = test_convert_new (&fake);
  TestDmaAllocator *allocator = fit_allocator (&test);

  g_object_set (test.convert, "fit", TRUE, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 320, 2, 320, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_bar_source (fake.jobs, allocator);
  check_bar_source (fake.jobs + 1, allocator);
  check_job (fake.jobs, 0, 0, 320, 158);
  check_job (fake.jobs + 1, 0, 160, 320, 160);
  check_job (fake.jobs + 2, 0, 158, 320, 2);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 8176, 544, 1022, 68), GST_FLOW_OK);
  fail_unless_equals_int (fit_nv12 (&test, 544, 8176, 68, 1022), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 2);
  check_job (fake.jobs, 0, 0, 1022, 68);
  check_job (fake.jobs + 1, 0, 0, 68, 1022);
  /* A legal even crop cannot make an out-of-range backing raster legal. */
  for (guint i = 0; i < 2; i++) {
    g_autoptr (GstBuffer) in = i ?
        new_nv16_buffer (TRUE, 544, 8177, 544, 8192) :
        new_nv16_buffer (TRUE, 8177, 544, 8192, 544);
    g_autoptr (GstBuffer) out = i ?
        new_nv12_buffer (TRUE, 68, 1022, 80, 1024) :
        new_nv12_buffer (TRUE, 1022, 68, 1024, 80);
    set_convert_caps (test.convert, i ?
        "video/x-raw,format=NV16,width=544,height=8177" :
        "video/x-raw,format=NV16,width=8177,height=544", i ?
        "video/x-raw,format=NV12,width=68,height=1022" :
        "video/x-raw,format=NV12,width=1022,height=68");
    g_object_set (test.convert, "crop-w", i ? 544u : 8176u,
        "crop-h", i ? 8176u : 544u, NULL);
    fail_unless_equals_int (GST_BASE_TRANSFORM_GET_CLASS (test.convert)->transform (
            GST_BASE_TRANSFORM (test.convert), in, out), GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (fake.job_count, 2);
  }
  g_object_set (test.convert, "crop-w", 0u, "crop-h", 0u, NULL);
  g_object_set (test.convert, "rotation", 270, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 2160, 3840, 640, 360), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (fake.jobs + 2, 0, 0, 640, 360);
  test_convert_clear (&test);
}
GST_END_TEST;

GST_START_TEST (test_fit_checks_scale_minimum_alignment_and_enlargement)
{
  FakeRga fake = {.available = TRUE, .process_result = IM_STATUS_SUCCESS};
  TestConvert test = test_convert_new (&fake);
  GstBaseTransform *base = GST_BASE_TRANSFORM (test.convert);
  GstBaseTransformClass *klass = GST_BASE_TRANSFORM_GET_CLASS (base);
  gint statuses[] = {IM_STATUS_SUCCESS, IM_STATUS_NOT_SUPPORTED, IM_STATUS_FAILED};
  guint i;

  fit_allocator (&test);
  g_object_set (base, "fit", TRUE, NULL);
  fail_unless_equals_int (fit_nv12 (&test, 66, 66, 320, 320),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 320, 1600, 320, 320),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 4608, 4608, 68, 68),
      GST_FLOW_NOT_NEGOTIATED);
  fail_unless_equals_int (fit_nv12 (&test, 8180, 8180, 2048, 2048),
      GST_FLOW_NOT_NEGOTIATED);
  set_convert_caps (test.convert,
      "video/x-raw,format=NV16,width=320,height=320",
      "video/x-raw,format=NV12,width=320,height=320");
  {
    g_autoptr (GstBuffer) in = new_nv16_buffer (TRUE, 320, 320, 320, 320);
    g_autoptr (GstBuffer) out = new_nv12_buffer (TRUE, 320, 320, 320, 320);
    g_object_set (base, "crop-y", 1u, "crop-h", 318u, NULL);
    fail_unless_equals_int (klass->transform (base, in, out),
        GST_FLOW_NOT_NEGOTIATED);
    g_object_set (base, "crop-y", 0u, "crop-h", 0u, NULL);
  }
  set_convert_caps (test.convert,
      "video/x-raw,format=NV12,width=606,height=320",
      "video/x-raw,format=NV12,width=606,height=320");
  {
    g_autoptr (GstBuffer) bad = new_nv12_buffer (TRUE, 606, 320, 606, 320);
    g_autoptr (GstBuffer) good = new_nv12_buffer (TRUE, 606, 320, 608, 320);
    fail_unless_equals_int (klass->transform (base, bad, good),
        GST_FLOW_NOT_NEGOTIATED);
    fail_unless_equals_int (klass->transform (base, good, bad),
        GST_FLOW_NOT_NEGOTIATED);
  }
  fail_unless_equals_int (fake.process_calls, 0);
  /* Exactly 68 wide is legal without scratch; neither side may be
   * rounded up over the picture. */
  fail_unless_equals_int (fit_nv12 (&test, 320, 320, 456, 320), GST_FLOW_OK);
  fail_unless_equals_int (fake.job_count, 3);
  check_job (fake.jobs, 0, 0, 68, 320);
  check_job (fake.jobs + 1, 388, 0, 68, 320);
  check_job (fake.jobs + 2, 68, 0, 320, 320);
  fake.job_count = 0;
  fail_unless_equals_int (fit_nv12 (&test, 606, 320, 606, 320), GST_FLOW_OK);
  check_job (fake.jobs, 0, 0, 606, 320);
  fail_unless_equals_int (fit_nv12 (&test, 4352, 4352, 68, 68), GST_FLOW_OK);
  check_job (fake.jobs + 1, 0, 0, 544, 544);
  check_job (fake.jobs + 2, 0, 0, 68, 68);
  for (i = 0; i < G_N_ELEMENTS (statuses); i++) {
    GstFlowReturn legacy;
    guint before = fake.process_calls;

    fake.process_result = statuses[i];
    g_object_set (base, "fit", FALSE, NULL);
    legacy = fit_nv12 (&test, 320, 180, 3840, 2160);
    g_object_set (base, "fit", TRUE, NULL);
    fail_unless_equals_int (fit_nv12 (&test, 320, 180, 3840, 2160), legacy);
    fail_unless_equals_int (fake.process_calls, before + 2);
    fail_unless_equals_int (fake.last_request.src_rect_width, 320);
    fail_unless_equals_int (fake.last_request.src_rect_height, 180);
    fail_unless_equals_int (fake.last_request.dst_rect_width, 3840);
    fail_unless_equals_int (fake.last_request.dst_rect_height, 2160);
    g_print ("12x backend %d legacy and fit flow %d\n", statuses[i], legacy);
  }
  test_convert_clear (&test);
}
GST_END_TEST;

static Suite *
rgaconvert_suite (void)
{
  Suite *suite = suite_create ("rgaconvert");
  TCase *test_case = tcase_create ("element");
  tcase_add_test (test_case, test_interpolation_and_seven_argument_fallback);
  tcase_add_test (test_case, test_cache_reuses_handles_and_dispose_releases_every_import);
  tcase_add_test (test_case, test_cache_new_fd_and_recycled_fd_import_current_bytes);
  tcase_add_test (test_case, test_cache_lru_bound_and_import_failure_fd_fallback);
  tcase_add_test (test_case, test_cache_default_off_and_stop_restart_reimport);
  tcase_add_test (test_case, test_cache_real_pool_recycles_without_reimport);
  tcase_add_test (test_case, test_cache_size_and_layout_changes_invalidate_import);
  tcase_add_test (test_case, test_cache_eviction_during_concurrent_submission_keeps_lease);
  tcase_add_test (test_case, test_cache_quarantined_imports_survive_eviction_and_caps_change);
  tcase_add_test (test_case, test_mpp_blit_uses_im2d_and_explicit_rollback);

  tcase_set_timeout (test_case, 15);
  tcase_add_checked_fixture (test_case, clear_cpu_copy_env,
      clear_cpu_copy_env);
  tcase_add_test (test_case, test_caps_and_property_contract);
  tcase_add_test (test_case, test_fit_rectangles_and_pixel_aspect_changes);
  tcase_add_test (test_case, test_fit_full_frame_matches_default_request);
  tcase_add_test (test_case, test_fit_caps_both_directions);
  tcase_add_test (test_case, test_fit_colorimetry_identity);
  tcase_add_test (test_case, test_fit_refuses_invalid_geometry);
  tcase_add_test (test_case, test_fit_even_side_bars_at_rga_minimum);
  tcase_add_test (test_case, test_fit_repaints_black_and_replaces_tile_on_color_change);
  tcase_add_test (test_case, test_fit_reduction_boundary_and_rotated_scale);
  tcase_add_test (test_case, test_fit_reduce_only_picture_fence);
  tcase_add_test (test_case, test_fit_direct_request_lists);
  tcase_add_test (test_case, test_fit_rotated_canvas_requests_and_sizes);
  tcase_add_test (test_case, test_fit_anamorphic_mixed_scale);
  tcase_add_test (test_case, test_fit_rotated_reduction_minimum_pitch);
  tcase_add_test (test_case, test_fit_reduction_crops_once_and_converts_on_the_rgb_leg);
  tcase_add_test (test_case, test_fit_thin_sides_and_intermediate_survive_quarantine);
  tcase_add_test (test_case, test_fit_flush_between_jobs);
  tcase_add_test (test_case, test_fit_flush_at_last_bar_and_picture);
  tcase_add_test (test_case, test_fit_flush_while_planning_or_before_async);
  tcase_add_test (test_case, test_fit_unavailable_scratch_and_debug_staging);
  tcase_add_test (test_case, test_fit_missing_dma_allocator);
  tcase_add_test (test_case, test_fit_zero_is_a_valid_dma_fd);
  tcase_add_test (test_case, test_fit_reuses_only_matching_imports_and_counts_csc_once);
  tcase_add_test (test_case, test_fit_picture_demotion_despite_successful_bars);
  tcase_add_test (test_case, test_fit_fault_charges_only_submitted_operation);
  tcase_add_test (test_case, test_fit_off_preserves_ready_frame_on_async_error);
  tcase_add_test (test_case, test_fit_output_pool_refusal);
  tcase_add_test (test_case, test_fit_output_pool_refusal_on_first_frame);
  tcase_add_test (test_case, test_fit_output_pool_refusal_during_flush);
  tcase_add_test (test_case, test_fit_output_pool_refusal_twice);
  tcase_add_test (test_case, test_fit_output_pool_refusal_then_eos);
  tcase_add_test (test_case, test_fit_failure_stops_publication_and_isolates_picture);
  tcase_add_test (test_case, test_fit_bgra_pitch_before_any_bar);
  tcase_add_test (test_case, test_fit_input_stride_and_crop_limits);
  tcase_add_test (test_case, test_fit_visible_size_endpoints);
  tcase_add_test (test_case, test_fit_checks_scale_minimum_alignment_and_enlargement);
  tcase_add_test (test_case,
      test_rotation_and_crop_fixate_natural_output_dimensions);
  tcase_add_test (test_case, test_caps_negotiation_matrix);
  tcase_add_test (test_case, test_fixation_preserves_omitted_yuv_colorimetry);
  tcase_add_test (test_case,
      test_transform_caps_prefers_identity_colorimetry_both_directions);
  tcase_add_test (test_case, test_fixation_does_not_relabel_explicit_bt709_or_rgb);
  tcase_add_test (test_case, test_colorimetry_reaches_improcess);
  tcase_add_test (test_case, test_unspecified_colorimetry_uses_video_info_defaults);
  tcase_add_test (test_case, test_stride_only_does_not_request_csc);
  tcase_add_test (test_case, test_color_space_changes_and_unsupported_modes);
  tcase_add_test (test_case,
      test_one_process_call_honors_stride_crop_and_transform);
  tcase_add_test (test_case, test_system_memory_input_is_typed_refusal);
  tcase_add_test (test_case,
      test_invalid_stride_layout_updates_rejection_counters);
  tcase_add_test (test_case, test_backend_failure_updates_drop_counter);
  tcase_add_test (test_case,
      test_unavailable_backend_fails_ready_with_typed_error);
  tcase_add_test (test_case,
      test_allocation_offers_and_accepts_dmabuf_pool);
  tcase_add_test (test_case,
      test_allocation_query_pool_references_are_released);
  tcase_add_test (test_case,
      test_async_depth_property_contract_and_default_is_synchronous);
  tcase_add_test (test_case,
      test_async_depth_one_submits_async_only_when_the_runtime_can);
  tcase_add_test (test_case,
      test_async_submit_is_never_reached_without_a_dmabuf_pair);
  tcase_add_test (test_case,
      test_depth_one_holds_a_frame_and_eos_drains_it_in_order);
  tcase_add_test (test_case, test_unsignalled_fence_timeout_keeps_descriptor_owned);
  tcase_add_test (test_case, test_timeout_never_returns_unfinished_output);
  tcase_add_test (test_case,
      test_flush_start_quarantines_input_and_output_without_waiting);
  tcase_add_test (test_case,
      test_stop_retains_never_signalled_frame_past_error_deadline);
  tcase_add_test (test_case, test_stop_escape_reaps_after_element_finalization);
  tcase_add_test (test_case, test_stop_escape_keeps_inflight_submit_alive);
  tcase_add_test (test_case,
      test_old_but_completed_frame_does_not_report_stop_timeout);
  tcase_add_test (test_case,
      test_real_transform_chain_orders_buffers_events_and_caps);
  tcase_add_test (test_case,
      test_a_synchronous_frame_never_overtakes_a_pipelined_one);
  tcase_add_test (test_case,
      test_flush_stop_discards_the_held_frame_and_never_pushes_it);
  tcase_add_test (test_case, test_backend_async_capability_and_fence_ownership);
  tcase_add_test (test_case,
      test_readable_error_fence_is_not_successful_completion);
  tcase_add_test (test_case,
      test_readable_fence_requires_verified_terminal_status);
  tcase_add_test (test_case,
      test_error_fence_drops_output_and_releases_terminal_frame);
  tcase_add_loop_test (test_case,
      test_error_fence_reclaims_quarantine_without_early_release, 0, 2);
  suite_add_tcase (suite, test_case);
  return suite;
}

GST_CHECK_MAIN (rgaconvert);
