/*
 * Copyright 2026 CERALIVE <contact@ceralive.tv>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include <gst/allocators/gstdmabuf.h>
#include <gst/video/gstvideometa.h>
#include <gst/video/gstvideopool.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if GST_CHECK_VERSION(1, 24, 0)
#include <gst/video/video-info-dma.h>
#endif
#include <rga/im2d.h>

#include "gstrgaconvert.h"
#include "gstrgautil.h"
#include "gstmppconversionstats.h"

#define GST_RGA_FORMATS \
  "{ NV12, NV16, NV21, NV61, I420, YUY2, UYVY, BGR, RGB, BGRA, RGBA, RGB16 }"
#define GST_RGA_CAPS_SUFFIX ", interlace-mode = (string) progressive"
#if GST_CHECK_VERSION(1, 24, 0)
#define GST_RGA_DMA_DRM_FORMATS \
  "{ NV12, NV16, NV21, NV61, YU12, YUYV, UYVY, RG24, BG24, AR24, AB24, RG16 }"
#define GST_RGA_DMA_DRM_CAPS \
  "; " GST_VIDEO_DMA_DRM_CAPS_MAKE \
  ", drm-format = (string) " GST_RGA_DMA_DRM_FORMATS GST_RGA_CAPS_SUFFIX
#else
#define GST_RGA_DMA_DRM_CAPS ""
#endif
#define GST_RGA_CAPS \
  GST_VIDEO_CAPS_MAKE_WITH_FEATURES (GST_CAPS_FEATURE_MEMORY_DMABUF, \
      GST_RGA_FORMATS) GST_RGA_CAPS_SUFFIX \
  "; " GST_VIDEO_CAPS_MAKE (GST_RGA_FORMATS) GST_RGA_CAPS_SUFFIX \
  GST_RGA_DMA_DRM_CAPS

GST_DEBUG_CATEGORY_STATIC (rga_convert_debug);
#define GST_CAT_DEFAULT rga_convert_debug

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
    GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS (GST_RGA_CAPS));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS (GST_RGA_CAPS));

#define FIT_CANVAS ", width=(int)[68,4096,2], height=(int)[68,4096,2]" \
    ", pixel-aspect-ratio=(fraction)1/1"
#define FIT_FORMATS ", format=(string){ NV12, BGRA }" FIT_CANVAS
#if GST_CHECK_VERSION(1, 24, 0)
#define FIT_DRM "; video/x-raw(memory:DMABuf), format=DMA_DRM," \
    " drm-format=(string){ NV12, AR24 }" FIT_CANVAS
#else
#define FIT_DRM ""
#endif
static GstStaticCaps fit_caps = GST_STATIC_CAPS (
    "video/x-raw(memory:DMABuf)" FIT_FORMATS "; video/x-raw" FIT_FORMATS FIT_DRM);

typedef enum
{
  GST_RGA_MEMORY_SYSTEM,
  GST_RGA_MEMORY_DMABUF,
  GST_RGA_MEMORY_DMA_DRM,
} GstRgaMemoryKind;

typedef struct
{
  GstVideoFormat format;
  RgaSURF_FORMAT rga_format;
  guint width;
  guint height;
  guint wstride;
  guint hstride;
  guint n_planes;
  gsize offset[GST_VIDEO_MAX_PLANES];
  gint stride[GST_VIDEO_MAX_PLANES];
  gsize required_size;
} GstRgaVideoLayout;

/* Count includes leased/quarantined imports, not just idle LRU entries. */
#define GST_RGA_HANDLE_CACHE_MAX 32

typedef struct
{
  GstMemory *memory;
  gint fd;
  gint owned_fd;
  struct stat identity;
  im_handle_param_t param;
  rga_buffer_handle_t handle;
  gint users;
  gboolean retired;
} GstRgaImport;

typedef struct
{
  gatomicrefcount refs;
  GstBuffer *input;
  GstBuffer *output;
  GstBuffer *intermediate;
  GstBuffer *canvas;
  gint fence;
  gint64 submitted_at;
  gboolean submitted;
  GstRgaImport *src_import;
  GstRgaImport *dst_import;
} GstRgaPendingFrame;

struct _GstRgaConvert
{
  GstBaseTransform parent;
  GMutex lock;
  GstVideoInfo in_info;
  GstVideoInfo out_info;
  gboolean have_caps;
  GstRgaMemoryKind in_memory;
  GstRgaMemoryKind out_memory;
  GstMppRgaBackend *backend;
  GstAllocator *allocator;
  GstBuffer *black;
  guint black_pixels;
  GstVideoFormat black_format;
  GstVideoColorRange black_range;
  GstRgaRotation rotation;
  gboolean fit;
  gboolean hflip;
  gboolean vflip;
  guint core_mask;
  gint priority;
  gint interpolation;
  guint crop_x;
  guint crop_y;
  guint crop_w;
  guint crop_h;
  guint async_depth;
  GstRgaPendingFrame *pending;
  GstRgaPendingFrame *ready;
  GList *quarantine;
  gboolean flushing;
  gboolean async_disabled;
  gboolean custom_output;
  gboolean quarantine_error_posted;
  guint flush_generation;
  guint active_waiters;
  guint active_submits;
  gboolean handle_cache_enabled;
  GQueue imports;
};

#define GST_RGA_CONVERT_ASYNC_DEPTH_MAX 1
#define GST_RGA_CONVERT_FENCE_TIMEOUT_MS 100
#define GST_RGA_CONVERT_STOP_TIMEOUT_US (5 * G_USEC_PER_SEC)
#define GST_RGA_REAPER_POLL_US (100 * 1000)
#define GST_RGA_REAPER_REPORT_US (30 * G_USEC_PER_SEC)

#define gst_rga_convert_parent_class parent_class
G_DEFINE_TYPE (GstRgaConvert, gst_rga_convert, GST_TYPE_BASE_TRANSFORM);

enum
{
  PROP_0,
  PROP_ROTATION,
  PROP_HFLIP,
  PROP_VFLIP,
  PROP_CORE_MASK,
  PROP_PRIORITY,
  PROP_CROP_X,
  PROP_CROP_Y,
  PROP_CROP_W,
  PROP_CROP_H,
  PROP_CONVERSION_FALLBACK_FRAMES,
  PROP_CONVERSION_DROPPED_FRAMES,
  PROP_LAYOUT_REJECTIONS,
  PROP_INTERPOLATION,
  PROP_CSC_FALLBACK_FRAMES,
  PROP_ASYNC_DEPTH,
  PROP_FIT,
};

static GType
gst_rga_interpolation_get_type (void)
{
  static gsize type;
  static const GEnumValue values[] = {
    {IM_INTERP_DEFAULT, "Library default", "default"},
    {IM_INTERP_LINEAR, "Linear", "linear"},
    {IM_INTERP_CUBIC, "Cubic", "cubic"},
    {0, NULL, NULL},
  };
  if (g_once_init_enter (&type)) {
    GType registered = g_enum_register_static ("GstRgaInterpolation", values);
    g_once_init_leave (&type, registered);
  }
  return type;
}

GType
gst_rga_rotation_get_type (void)
{
  static gsize type = 0;
  static const GEnumValue values[] = {
    {GST_RGA_ROTATION_0, "No rotation", "0"},
    {GST_RGA_ROTATION_90, "Rotate clockwise 90 degrees", "90"},
    {GST_RGA_ROTATION_180, "Rotate 180 degrees", "180"},
    {GST_RGA_ROTATION_270, "Rotate clockwise 270 degrees", "270"},
    {0, NULL, NULL},
  };

  if (g_once_init_enter (&type)) {
    GType registered = g_enum_register_static ("GstRgaRotation", values);
    g_once_init_leave (&type, registered);
  }
  return type;
}

GType
gst_rga_core_mask_get_type (void)
{
  static gsize type = 0;
  static const GFlagsValue values[] = {
    {GST_RGA_CORE_AUTO, "Automatic core selection", "auto"},
    {GST_RGA_CORE_RGA3_CORE0, "RGA3 core 0", "rga3-core0"},
    {GST_RGA_CORE_RGA3_CORE1, "RGA3 core 1", "rga3-core1"},
    {GST_RGA_CORE_RGA2, "RGA2 core", "rga2"},
    {0, NULL, NULL},
  };

  if (g_once_init_enter (&type)) {
    GType registered = g_flags_register_static ("GstRgaCoreMask", values);
    g_once_init_leave (&type, registered);
  }
  return type;
}

static RgaSURF_FORMAT
gst_rga_convert_format_to_rga (GstVideoFormat format)
{
  switch (format) {
    case GST_VIDEO_FORMAT_NV12:
      return RK_FORMAT_YCbCr_420_SP;
    case GST_VIDEO_FORMAT_NV16:
      return RK_FORMAT_YCbCr_422_SP;
    case GST_VIDEO_FORMAT_NV21:
      return RK_FORMAT_YCrCb_420_SP;
    case GST_VIDEO_FORMAT_NV61:
      return RK_FORMAT_YCrCb_422_SP;
    case GST_VIDEO_FORMAT_I420:
      return RK_FORMAT_YCbCr_420_P;
    case GST_VIDEO_FORMAT_YUY2:
      return RK_FORMAT_YUYV_422;
    case GST_VIDEO_FORMAT_UYVY:
      return RK_FORMAT_UYVY_422;
    case GST_VIDEO_FORMAT_BGR:
      return RK_FORMAT_BGR_888;
    case GST_VIDEO_FORMAT_RGB:
      return RK_FORMAT_RGB_888;
    case GST_VIDEO_FORMAT_BGRA:
      return RK_FORMAT_BGRA_8888;
    case GST_VIDEO_FORMAT_RGBA:
      return RK_FORMAT_RGBA_8888;
    case GST_VIDEO_FORMAT_RGB16:
      return RK_FORMAT_BGR_565;
    default:
      return RK_FORMAT_UNKNOWN;
  }
}

static GstRgaMemoryKind
gst_rga_convert_memory_kind (const GstCaps * caps, guint index)
{
#if GST_CHECK_VERSION(1, 24, 0)
  GstCaps *single;
  gboolean dma_drm;

  single = gst_caps_copy_nth (caps, index);
  dma_drm = gst_video_is_dma_drm_caps (single);
  gst_caps_unref (single);
  if (dma_drm)
    return GST_RGA_MEMORY_DMA_DRM;
#endif

  if (gst_caps_features_contains (gst_caps_get_features (caps, index),
          GST_CAPS_FEATURE_MEMORY_DMABUF))
    return GST_RGA_MEMORY_DMABUF;
  return GST_RGA_MEMORY_SYSTEM;
}

static gboolean
gst_rga_convert_info_from_caps (GstCaps * caps, GstVideoInfo * info,
    GstRgaMemoryKind * memory)
{
  *memory = gst_rga_convert_memory_kind (caps, 0);
#if GST_CHECK_VERSION(1, 24, 0)
  if (*memory == GST_RGA_MEMORY_DMA_DRM) {
    GstVideoInfoDmaDrm drm_info;

    gst_video_info_dma_drm_init (&drm_info);
    if (!gst_video_info_dma_drm_from_caps (&drm_info, caps) ||
        drm_info.drm_modifier != 0 ||
        !gst_video_info_dma_drm_to_video_info (&drm_info, info))
      return FALSE;
  } else {
#endif
    if (!gst_video_info_from_caps (info, caps))
      return FALSE;
#if GST_CHECK_VERSION(1, 24, 0)
  }
#endif

  return gst_rga_convert_format_to_rga (GST_VIDEO_INFO_FORMAT (info)) !=
      RK_FORMAT_UNKNOWN;
}

static gboolean
gst_rga_convert_layout_from_buffer (GstBuffer * buffer,
    const GstVideoInfo * info, GstRgaVideoLayout * layout,
    const gchar ** reason)
{
  GstVideoMeta *meta = gst_buffer_get_video_meta (buffer);
  guint pixel_stride;
  guint i;

  layout->format = GST_VIDEO_INFO_FORMAT (info);
  layout->rga_format = gst_rga_convert_format_to_rga (layout->format);
  layout->width = GST_VIDEO_INFO_WIDTH (info);
  layout->height = GST_VIDEO_INFO_HEIGHT (info);
  layout->n_planes = GST_VIDEO_INFO_N_PLANES (info);

  if (meta) {
    if (meta->format != layout->format || meta->width != layout->width ||
        meta->height != layout->height ||
        meta->n_planes != layout->n_planes) {
      *reason = "GstVideoMeta does not match negotiated caps";
      return FALSE;
    }
    for (i = 0; i < layout->n_planes; i++) {
      layout->offset[i] = meta->offset[i];
      layout->stride[i] = meta->stride[i];
    }
  } else {
    for (i = 0; i < layout->n_planes; i++) {
      layout->offset[i] = GST_VIDEO_INFO_PLANE_OFFSET (info, i);
      layout->stride[i] = GST_VIDEO_INFO_PLANE_STRIDE (info, i);
    }
  }

  if (layout->offset[0] != 0 || layout->stride[0] <= 0) {
    *reason = "RGA requires a zero first-plane offset and positive stride";
    return FALSE;
  }

  switch (layout->format) {
    case GST_VIDEO_FORMAT_YUY2:
    case GST_VIDEO_FORMAT_UYVY:
    case GST_VIDEO_FORMAT_RGB16:
      pixel_stride = 2;
      break;
    case GST_VIDEO_FORMAT_BGR:
    case GST_VIDEO_FORMAT_RGB:
      pixel_stride = 3;
      break;
    case GST_VIDEO_FORMAT_BGRA:
    case GST_VIDEO_FORMAT_RGBA:
      pixel_stride = 4;
      break;
    default:
      pixel_stride = 1;
      break;
  }

  if ((guint) layout->stride[0] % pixel_stride != 0) {
    *reason = "byte stride is not an integral pixel stride";
    return FALSE;
  }
  layout->wstride = layout->stride[0] / pixel_stride;
  layout->hstride = layout->height;

  /* The row and byte counts below would wrap and could then fit a small
   * buffer. */
  if (layout->n_planes > 1 && layout->offset[1] > G_MAXINT) {
    *reason = "chroma plane offset is out of range";
    return FALSE;
  }

  switch (layout->format) {
    case GST_VIDEO_FORMAT_NV12:
    case GST_VIDEO_FORMAT_NV21:
    case GST_VIDEO_FORMAT_NV16:
    case GST_VIDEO_FORMAT_NV61:
      if (layout->n_planes != 2 || layout->stride[1] != layout->stride[0] ||
          layout->offset[1] == 0 ||
          layout->offset[1] % layout->stride[0] != 0) {
        *reason = "semi-planar offsets or strides are not RGA-linear";
        return FALSE;
      }
      layout->hstride = layout->offset[1] / layout->stride[0];
      if (layout->hstride < layout->height) {
        *reason = "semi-planar vertical stride is smaller than frame height";
        return FALSE;
      }
      if (layout->format == GST_VIDEO_FORMAT_NV12 ||
          layout->format == GST_VIDEO_FORMAT_NV21) {
        if (layout->hstride % 2 != 0) {
          *reason = "4:2:0 vertical stride must be even";
          return FALSE;
        }
        layout->required_size = layout->offset[1] +
            layout->stride[1] * (layout->hstride / 2);
      } else {
        layout->required_size = layout->offset[1] +
            layout->stride[1] * layout->hstride;
      }
      break;
    case GST_VIDEO_FORMAT_I420:
      if (layout->n_planes != 3 || layout->stride[0] % 2 != 0 ||
          layout->stride[1] != layout->stride[0] / 2 ||
          layout->stride[2] != layout->stride[1] ||
          layout->offset[1] == 0 ||
          layout->offset[1] % layout->stride[0] != 0) {
        *reason = "I420 offsets or strides are not RGA-linear";
        return FALSE;
      }
      layout->hstride = layout->offset[1] / layout->stride[0];
      if (layout->hstride < layout->height || layout->hstride % 2 != 0 ||
          layout->offset[2] != layout->offset[1] +
          layout->stride[1] * (layout->hstride / 2)) {
        *reason = "I420 plane offsets do not describe one linear image";
        return FALSE;
      }
      layout->required_size = layout->offset[2] +
          layout->stride[2] * (layout->hstride / 2);
      break;
    default:
      if (layout->n_planes != 1) {
        *reason = "packed format unexpectedly has multiple planes";
        return FALSE;
      }
      layout->required_size = (gsize) layout->stride[0] * layout->height;
      break;
  }

  if (layout->wstride < layout->width ||
      gst_buffer_get_size (buffer) < layout->required_size) {
    *reason = "buffer is smaller than its negotiated stride layout";
    return FALSE;
  }
  return TRUE;
}

static gboolean
gst_rga_convert_get_dmabuf_fd (GstBuffer * buffer, gint * fd,
    const gchar ** reason)
{
  GstMemory *memory;
  gsize offset;

  if (gst_buffer_n_memory (buffer) != 1) {
    *reason = "RGA requires one DMA-BUF containing every video plane";
    return FALSE;
  }

  memory = gst_buffer_peek_memory (buffer, 0);
  if (!gst_is_dmabuf_memory (memory)) {
    *reason = "buffer memory is not DMA-BUF";
    return FALSE;
  }

  gst_memory_get_sizes (memory, &offset, NULL);
  if (offset != 0) {
    *reason = "DMA-BUF memory has a non-zero base offset";
    return FALSE;
  }

  *fd = gst_dmabuf_memory_get_fd (memory);
  if (*fd < 0) {
    *reason = "DMA-BUF has no importable file descriptor";
    return FALSE;
  }
  return TRUE;
}

static void
gst_rga_import_free (GstRgaImport * entry)
{
  IM_STATUS status;

  g_assert (g_atomic_int_get (&entry->users) == 0);
  status = releasebuffer_handle (entry->handle);
  if (status != IM_STATUS_SUCCESS && status != IM_STATUS_NOERROR)
    GST_WARNING ("releasebuffer_handle(%u) failed: %d", entry->handle, status);
  close (entry->owned_fd);
  gst_memory_unref (entry->memory);
  g_free (entry);
}

/* Called with self->lock. Busy entries stay bounded and cannot be reused after
 * caps/backend invalidation, but only terminal frame destruction drops leases. */
static void
gst_rga_convert_clear_imports_locked (GstRgaConvert * self)
{
  GList *item = self->imports.head;

  while (item) {
    GList *next = item->next;
    GstRgaImport *entry = item->data;

    entry->retired = TRUE;
    if (g_atomic_int_get (&entry->users) == 0) {
      g_queue_delete_link (&self->imports, item);
      gst_rga_import_free (entry);
    }
    item = next;
  }
}

static void
gst_rga_import_put (GstRgaImport * entry)
{
  if (entry)
    g_atomic_int_add (&entry->users, -1);
}

/* fd is a lookup key, never an identity. A duplicate pins the inode until
 * release, preventing inode recycling too (including DONT_CLOSE wrappers).
 * The frame's GstBuffer reference keeps fd stable during fstat/import. */
static GstRgaImport *
gst_rga_convert_import_locked (GstRgaConvert * self, GstBuffer * buffer,
    gint fd, const GstRgaVideoLayout * layout)
{
  struct stat identity;
  GstRgaImport *entry;
  GList *item, *victim = NULL;
  im_handle_param_t param = { 0, };
  gint owned_fd;
  rga_buffer_handle_t handle;

  if (!self->handle_cache_enabled || fstat (fd, &identity) != 0)
    return NULL;
  param.width = layout->wstride;
  param.height = layout->hstride;
  param.format = layout->rga_format;
  for (item = self->imports.head; item; item = item->next) {
    entry = item->data;
    if (entry->fd == fd && !entry->retired) {
      if (entry->identity.st_dev == identity.st_dev &&
          entry->identity.st_ino == identity.st_ino &&
          entry->identity.st_size == identity.st_size &&
          entry->param.width == param.width &&
          entry->param.height == param.height &&
          entry->param.format == param.format) {
        g_queue_unlink (&self->imports, item);
        g_queue_push_tail_link (&self->imports, item);
        g_atomic_int_inc (&entry->users);
        return entry;
      }
      entry->retired = TRUE;
    }
    if (g_atomic_int_get (&entry->users) == 0 &&
        (!victim || entry->retired))
      victim = item;
  }
  if (self->imports.length == GST_RGA_HANDLE_CACHE_MAX ||
      (victim && ((GstRgaImport *) victim->data)->retired)) {
    if (!victim)
      return NULL;
    entry = victim->data;
    g_queue_delete_link (&self->imports, victim);
    gst_rga_import_free (entry);
  }

  owned_fd = fcntl (fd, F_DUPFD_CLOEXEC, 0);
  if (owned_fd < 0)
    return NULL;
  handle = importbuffer_fd (owned_fd, &param);
  if (!handle) {
    close (owned_fd);
    GST_DEBUG_OBJECT (self, "DMA-BUF import failed; retaining FD submission");
    return NULL;
  }
  entry = g_new0 (GstRgaImport, 1);
  entry->memory = gst_memory_ref (gst_buffer_peek_memory (buffer, 0));
  entry->fd = fd;
  entry->owned_fd = owned_fd;
  entry->identity = identity;
  entry->param = param;
  entry->handle = handle;
  entry->users = 1;
  g_queue_push_tail (&self->imports, entry);
  return entry;
}

static gboolean
gst_rga_convert_crop_valid (const GstRgaVideoLayout * layout, guint x,
    guint y, guint width, guint height, const gchar ** reason)
{
  if (x >= layout->width || y >= layout->height || width == 0 || height == 0 ||
      width > layout->width - x || height > layout->height - y) {
    *reason = "crop rectangle falls outside the input frame";
    return FALSE;
  }

  switch (layout->format) {
    case GST_VIDEO_FORMAT_NV12:
    case GST_VIDEO_FORMAT_NV21:
    case GST_VIDEO_FORMAT_I420:
      if ((x | y | width | height) & 1) {
        *reason = "4:2:0 crop coordinates and dimensions must be even";
        return FALSE;
      }
      break;
    case GST_VIDEO_FORMAT_NV16:
    case GST_VIDEO_FORMAT_NV61:
    case GST_VIDEO_FORMAT_YUY2:
    case GST_VIDEO_FORMAT_UYVY:
      if ((x | width) & 1) {
        *reason = "4:2:2 crop x and width must be even";
        return FALSE;
      }
      break;
    default:
      break;
  }
  return TRUE;
}

static gboolean
gst_rga_convert_output_geometry_valid (const GstRgaVideoLayout * layout,
    const gchar ** reason)
{
  switch (layout->format) {
    case GST_VIDEO_FORMAT_NV12:
    case GST_VIDEO_FORMAT_NV21:
    case GST_VIDEO_FORMAT_I420:
      if ((layout->width | layout->height) & 1) {
        *reason = "4:2:0 output dimensions must be even";
        return FALSE;
      }
      break;
    case GST_VIDEO_FORMAT_NV16:
    case GST_VIDEO_FORMAT_NV61:
    case GST_VIDEO_FORMAT_YUY2:
    case GST_VIDEO_FORMAT_UYVY:
      if (layout->width & 1) {
        *reason = "4:2:2 output width must be even";
        return FALSE;
      }
      break;
    default:
      break;
  }
  return TRUE;
}

static GstAllocator *
gst_rga_convert_get_allocator (GstRgaConvert * self)
{
  GstAllocator *allocator;

  g_mutex_lock (&self->lock);
  if (!self->allocator)
    self->allocator = gst_rga_dma_heap_allocator_new ();
  allocator = self->allocator ? gst_object_ref (self->allocator) : NULL;
  g_mutex_unlock (&self->lock);
  return allocator;
}

static GstBufferPool *
gst_rga_convert_create_pool (GstRgaConvert * self, GstCaps * caps,
    const GstVideoInfo * info, guint * size)
{
  GstAllocator *allocator;
  GstBufferPool *pool;

  allocator = gst_rga_convert_get_allocator (self);
  if (!allocator)
    return NULL;
  pool = gst_rga_dma_heap_pool_new (GST_OBJECT (self), allocator, caps, info,
      size);
  gst_object_unref (allocator);
  return pool;
}

static GstBuffer *
gst_rga_convert_new_staging_buffer (GstRgaConvert * self,
    const GstRgaVideoLayout * layout)
{
  GstAllocator *allocator = gst_rga_convert_get_allocator (self);
  GstBuffer *buffer;

  if (!allocator)
    return NULL;
  buffer = gst_buffer_new_allocate (allocator, layout->required_size, NULL);
  gst_object_unref (allocator);
  if (!buffer)
    return NULL;

  gst_buffer_add_video_meta_full (buffer, GST_VIDEO_FRAME_FLAG_NONE,
      layout->format, layout->width, layout->height, layout->n_planes,
      layout->offset, layout->stride);
  return buffer;
}

static gboolean
gst_rga_convert_copy_to_staging (GstBuffer * input, GstBuffer * staging,
    gsize size)
{
  GstMapInfo map = GST_MAP_INFO_INIT;
  gsize copied;

  if (!gst_buffer_map (staging, &map, GST_MAP_WRITE))
    return FALSE;
  copied = gst_buffer_extract (input, 0, map.data, size);
  gst_buffer_unmap (staging, &map);
  return copied == size;
}

static gboolean
gst_rga_convert_copy_from_staging (GstBuffer * staging, GstBuffer * output,
    gsize size)
{
  GstMapInfo map = GST_MAP_INFO_INIT;
  gsize copied;

  if (!gst_buffer_map (staging, &map, GST_MAP_READ))
    return FALSE;
  copied = gst_buffer_fill (output, 0, map.data, size);
  gst_buffer_unmap (staging, &map);
  return copied == size;
}

static GstFlowReturn
gst_rga_convert_not_negotiated (GstRgaConvert * self, const gchar * reason,
    gboolean layout_rejection)
{
  GstMppConversionStats *stats = gst_mpp_conversion_stats_get (G_OBJECT (self));

  if (layout_rejection)
    gst_mpp_conversion_stats_layout_rejected (stats);
  gst_mpp_conversion_stats_dropped (stats);
  GST_ELEMENT_ERROR (self, CORE, NEGOTIATION,
      ("no 2D converter available for rgaconvert: %s", reason), (NULL));
  return GST_FLOW_NOT_NEGOTIATED;
}

static void
gst_rga_convert_copy_caps_field (GstStructure * output,
    const GstStructure * input, const gchar * field)
{
  const GValue *value = gst_structure_get_value (input, field);

  if (value)
    gst_structure_set_value (output, field, value);
}

static gboolean
gst_rga_convert_fit_enabled (GstBaseTransform * transform)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  gboolean fit;

  g_mutex_lock (&self->lock);
  fit = self->fit;
  g_mutex_unlock (&self->lock);
  return fit;
}

static GstCaps *
gst_rga_convert_fit_caps (GstCaps * caps)
{
  g_autoptr (GstCaps) allowed = gst_static_caps_get (&fit_caps);

  return gst_caps_intersect_full (caps, allowed, GST_CAPS_INTERSECT_FIRST);
}

static gboolean
gst_rga_convert_valid_par (const GstStructure * structure)
{
  gint p, q;

  return !gst_structure_has_field (structure, "pixel-aspect-ratio") ||
      (gst_structure_get_fraction (structure, "pixel-aspect-ratio", &p, &q) &&
      p > 0 && q > 0);
}

static GstRgaMemoryKind
gst_rga_convert_negotiation_kind (const GstCaps * caps, guint index,
    gboolean fit)
{
  /* Unlike fixed caps, a DMA_DRM template still has a list of fourccs.
   * Match its format tag so it participates in the identity pass. */
  if (fit && g_strcmp0 (gst_structure_get_string (
              gst_caps_get_structure (caps, index), "format"), "DMA_DRM") == 0)
    return GST_RGA_MEMORY_DMA_DRM;
  return gst_rga_convert_memory_kind (caps, index);
}

static GstCaps *
gst_rga_convert_transform_caps (GstBaseTransform * transform,
    GstPadDirection direction, GstCaps * caps, GstCaps * filter)
{
  GstPad *other_pad = direction == GST_PAD_SINK ?
      GST_BASE_TRANSFORM_SRC_PAD (transform) :
      GST_BASE_TRANSFORM_SINK_PAD (transform);
  GstCaps *templates = gst_pad_get_pad_template_caps (other_pad);
  GstCaps *result = gst_caps_new_empty ();
  gboolean fit = gst_rga_convert_fit_enabled (transform);
  g_autoptr (GstCaps) restricted = NULL;
  guint input_index;
  guint pass;

  if (fit && direction == GST_PAD_SRC) {
    restricted = gst_rga_convert_fit_caps (caps);
    caps = restricted;
  }
  for (pass = 0; pass < 2; pass++) {
    for (input_index = 0; input_index < gst_caps_get_size (caps);
        input_index++) {
      const GstStructure *input = gst_caps_get_structure (caps, input_index);
      GstRgaMemoryKind input_kind = gst_rga_convert_negotiation_kind (caps,
          input_index, fit);
      guint template_index;

      if (fit && direction == GST_PAD_SINK &&
          gst_structure_has_field_typed (input, "pixel-aspect-ratio",
              GST_TYPE_FRACTION) && !gst_rga_convert_valid_par (input))
        continue;
      for (template_index = 0;
          template_index < gst_caps_get_size (templates); template_index++) {
        GstRgaMemoryKind template_kind = gst_rga_convert_negotiation_kind (
            templates, template_index, fit);
        GstStructure *output;
        GstCapsFeatures *features;

        if ((pass == 0) != (input_kind == template_kind))
          continue;
        output = gst_structure_copy (gst_caps_get_structure (templates,
                template_index));
        gst_rga_convert_copy_caps_field (output, input, "framerate");
        if (!fit)
          gst_rga_convert_copy_caps_field (output, input,
              "pixel-aspect-ratio");
        features = gst_caps_features_copy (gst_caps_get_features (templates,
                template_index));
        if (pass == 0 && gst_structure_has_field (input, "colorimetry")) {
          GstStructure *identity = gst_structure_copy (output);

          /* Prefer keeping the colour interpretation without constraining CSC
           * alternatives, which still need the unrestricted template below. */
          gst_rga_convert_copy_caps_field (identity, input, "format");
          gst_rga_convert_copy_caps_field (identity, input, "drm-format");
          gst_rga_convert_copy_caps_field (identity, input, "colorimetry");
          gst_caps_append_structure_full (result, identity,
              gst_caps_features_copy (features));
        }
        if (gst_caps_is_subset_structure_full (result, output, features)) {
          gst_structure_free (output);
          gst_caps_features_free (features);
        } else {
          gst_caps_append_structure_full (result, output, features);
        }
      }
    }
  }
  gst_caps_unref (templates);

  /* Restrict the identity alternative too, after it has copied the format. */
  if (fit && direction == GST_PAD_SINK) {
    GstCaps *intersection = gst_rga_convert_fit_caps (result);
    gst_caps_unref (result);
    result = intersection;
  }
  if (filter) {
    GstCaps *intersection = gst_caps_intersect_full (filter, result,
        GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref (result);
    result = intersection;
  }
  GST_DEBUG_OBJECT (transform, "transformed %" GST_PTR_FORMAT " into %"
      GST_PTR_FORMAT, caps, result);
  return result;
}

static GstCaps *
gst_rga_convert_fixate_caps (GstBaseTransform * transform,
    GstPadDirection direction, GstCaps * caps, GstCaps * othercaps)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  GstVideoInfo info;
  GstRgaMemoryKind memory;
  GstStructure *output;
  GstRgaRotation rotation;
  guint crop_x;
  guint crop_y;
  guint crop_w;
  guint crop_h;
  guint width;
  guint height;
  gboolean fit = gst_rga_convert_fit_enabled (transform);

  if (direction == GST_PAD_SINK && fit) {
    GstCaps *restricted = gst_rga_convert_fit_caps (othercaps);
    gst_caps_unref (othercaps);
    if (gst_caps_is_empty (restricted))
      return restricted;
    othercaps = restricted;
  }
  othercaps = gst_caps_truncate (othercaps);
  othercaps = gst_caps_make_writable (othercaps);
  output = gst_caps_get_structure (othercaps, 0);

  if (gst_rga_convert_info_from_caps (caps, &info, &memory)) {
    const gchar *format = gst_video_format_to_string
        (GST_VIDEO_INFO_FORMAT (&info));

#if GST_CHECK_VERSION(1, 24, 0)
    /* The peer may still offer a list of fourccs. */
    if (g_strcmp0 (gst_structure_get_string (output, "format"),
            "DMA_DRM") == 0) {
      guint32 fourcc = gst_video_dma_drm_fourcc_from_format
          (GST_VIDEO_INFO_FORMAT (&info));
      gchar *drm_format = gst_video_dma_drm_fourcc_to_string (fourcc, 0);

      if (drm_format) {
        gst_structure_fixate_field_string (output, "drm-format", drm_format);
        g_free (drm_format);
      }
    } else {
#endif
      if (format)
        gst_structure_fixate_field_string (output, "format", format);
#if GST_CHECK_VERSION(1, 24, 0)
    }
#endif

    g_mutex_lock (&self->lock);
    rotation = self->rotation;
    crop_x = self->crop_x;
    crop_y = self->crop_y;
    crop_w = self->crop_w;
    crop_h = self->crop_h;
    g_mutex_unlock (&self->lock);

    width = GST_VIDEO_INFO_WIDTH (&info);
    height = GST_VIDEO_INFO_HEIGHT (&info);
    if (direction == GST_PAD_SINK) {
      if (crop_x < width)
        width = crop_w ? crop_w : width - crop_x;
      if (crop_y < height)
        height = crop_h ? crop_h : height - crop_y;
    }
    if (rotation == GST_RGA_ROTATION_90 ||
        rotation == GST_RGA_ROTATION_270) {
      guint swap = width;
      width = height;
      height = swap;
    }
    gst_structure_fixate_field_nearest_int (output, "width", width);
    gst_structure_fixate_field_nearest_int (output, "height", height);
    if (!gst_structure_has_field (output, "colorimetry")) {
      const gchar *out_format = gst_structure_get_string (output, "format");
      const GstVideoFormatInfo *out_info = out_format ?
          gst_video_format_get_info (gst_video_format_from_string (out_format)) :
          NULL;

#if GST_CHECK_VERSION(1, 24, 0)
      if (g_strcmp0 (out_format, "DMA_DRM") == 0) {
        const gchar *drm = gst_structure_get_string (output, "drm-format");
        guint64 modifier;

        if (drm) {
          guint32 fourcc = gst_video_dma_drm_fourcc_from_string (drm, &modifier);

          out_info = gst_video_format_get_info (
              gst_video_dma_drm_fourcc_to_format (fourcc));
        }
      }
#endif
      /* Geometry and YUV subsampling do not change the matrix/range. Do not
       * copy a YUV matrix into RGB or overwrite an explicit CSC request. */
      if (out_info &&
          ((GST_VIDEO_INFO_IS_YUV (&info) &&
                  GST_VIDEO_FORMAT_INFO_IS_YUV (out_info)) ||
              (GST_VIDEO_INFO_IS_RGB (&info) &&
                  GST_VIDEO_FORMAT_INFO_IS_RGB (out_info))))
        gst_rga_convert_copy_caps_field (output,
            gst_caps_get_structure (caps, 0), "colorimetry");
    }
  }
  return gst_caps_fixate (othercaps);
}

static gboolean
gst_rga_convert_set_caps (GstBaseTransform * transform, GstCaps * input_caps,
    GstCaps * output_caps)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  GstVideoInfo input_info;
  GstVideoInfo output_info;
  GstRgaMemoryKind input_memory;
  GstRgaMemoryKind output_memory;

  if (gst_rga_convert_fit_enabled (transform)) {
    g_autoptr (GstCaps) allowed = gst_static_caps_get (&fit_caps);

    if (!gst_caps_is_fixed (input_caps) || !gst_caps_is_fixed (output_caps) ||
        !gst_rga_convert_valid_par (gst_caps_get_structure (input_caps, 0)) ||
        !gst_caps_can_intersect (output_caps, allowed))
      return FALSE;
  }

  if (!gst_rga_convert_info_from_caps (input_caps, &input_info,
          &input_memory) ||
      !gst_rga_convert_info_from_caps (output_caps, &output_info,
          &output_memory)) {
    GST_ELEMENT_ERROR (self, CORE, NEGOTIATION,
        ("rgaconvert received unsupported or non-linear caps"),
        ("input=%" GST_PTR_FORMAT " output=%" GST_PTR_FORMAT, input_caps,
            output_caps));
    return FALSE;
  }

  g_mutex_lock (&self->lock);
  self->in_info = input_info;
  gst_rga_convert_clear_imports_locked (self);
  self->out_info = output_info;
  self->in_memory = input_memory;
  self->out_memory = output_memory;
  self->have_caps = TRUE;
  g_mutex_unlock (&self->lock);
  gst_base_transform_set_passthrough (transform, FALSE);
  return TRUE;
}

static gboolean
gst_rga_convert_get_unit_size (GstBaseTransform * transform, GstCaps * caps,
    gsize * size)
{
  GstVideoInfo info;
  GstRgaMemoryKind memory;

  (void) transform;
  if (!gst_rga_convert_info_from_caps (caps, &info, &memory))
    return FALSE;
  *size = GST_VIDEO_INFO_SIZE (&info);
  return TRUE;
}

static gboolean
gst_rga_convert_propose_allocation (GstBaseTransform * transform,
    GstQuery * decide_query, GstQuery * query)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  GstVideoAlignment alignment;
  GstVideoInfo info;
  GstVideoInfo aligned;
  GstRgaMemoryKind memory;
  GstBufferPool *pool;
  GstStructure *params;
  GstCaps *caps;
  gboolean proposed_pool = FALSE;
  gboolean parent_result;
  guint size;

  gst_query_parse_allocation (query, &caps, NULL);
  if (!caps || !gst_rga_convert_info_from_caps (caps, &info, &memory) ||
      !gst_rga_video_info_align (&info, &aligned, &alignment))
    return FALSE;

  params = gst_structure_new ("video-meta",
      "padding-top", G_TYPE_UINT, alignment.padding_top,
      "padding-bottom", G_TYPE_UINT, alignment.padding_bottom,
      "padding-left", G_TYPE_UINT, alignment.padding_left,
      "padding-right", G_TYPE_UINT, alignment.padding_right, NULL);
  gst_query_add_allocation_meta (query, GST_VIDEO_META_API_TYPE, params);
  gst_structure_free (params);

  pool = gst_rga_convert_create_pool (self, caps, &info, &size);
  if (pool) {
    GstAllocator *allocator = gst_rga_convert_get_allocator (self);

    gst_query_add_allocation_pool (query, pool, size, 2, 0);
    proposed_pool = TRUE;
    if (allocator) {
      gst_query_add_allocation_param (query, allocator, NULL);
      gst_object_unref (allocator);
    }
    gst_object_unref (pool);
  }

  parent_result = GST_BASE_TRANSFORM_CLASS (parent_class)->propose_allocation
      (transform, decide_query, query);
  return proposed_pool || parent_result;
}

/* A video pool ignores the padding its owner configured until the user asks
 * for GstVideoMeta as well. RGA reads rows in multiples of 16 pixels, so take
 * the peer's padding and round its rows up where that is not enough. */
static void
gst_rga_convert_pad_peer_pool (GstRgaConvert * self, GstBufferPool * pool,
    const GstVideoInfo * info)
{
  GstVideoAlignment padding;
  GstStructure *config;
  guint width;

  if (!gst_buffer_pool_has_option (pool, GST_BUFFER_POOL_OPTION_VIDEO_META) ||
      !gst_buffer_pool_has_option (pool,
          GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT))
    return;

  config = gst_buffer_pool_get_config (pool);
  gst_video_alignment_reset (&padding);
  gst_buffer_pool_config_get_video_alignment (config, &padding);
  width = GST_VIDEO_INFO_WIDTH (info) + padding.padding_right;
  padding.padding_right += GST_ROUND_UP_N (width, GST_RGA_DMA_HEAP_ALIGNMENT) -
      width;
  gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
  gst_buffer_pool_config_add_option (config,
      GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT);
  gst_buffer_pool_config_set_video_alignment (config, &padding);
  if (!gst_buffer_pool_set_config (pool, config))
    GST_WARNING_OBJECT (self, "%" GST_PTR_FORMAT " refused padded rows", pool);
}

static gboolean
gst_rga_convert_decide_allocation (GstBaseTransform * transform,
    GstQuery * query)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  GstCaps *caps;
  GstVideoInfo info;
  GstRgaMemoryKind memory;
  guint selected = G_MAXUINT;
  guint i;

  gst_query_parse_allocation (query, &caps, NULL);
  if (!caps || !gst_rga_convert_info_from_caps (caps, &info, &memory))
    return FALSE;

  for (i = 0; i < gst_query_get_n_allocation_pools (query); i++) {
    GstBufferPool *pool;
    gboolean uses_dmabuf;
    guint size;
    guint min;
    guint max;

    gst_query_parse_nth_allocation_pool (query, i, &pool, &size, &min, &max);
    uses_dmabuf = gst_rga_buffer_pool_uses_dmabuf (pool);
    gst_clear_object (&pool);
    if (uses_dmabuf) {
      selected = i;
      break;
    }
  }

  if (selected != G_MAXUINT && selected != 0) {
    GstBufferPool *first_pool;
    GstBufferPool *selected_pool;
    guint first_size;
    guint first_min;
    guint first_max;
    guint selected_size;
    guint selected_min;
    guint selected_max;

    gst_query_parse_nth_allocation_pool (query, 0, &first_pool, &first_size,
        &first_min, &first_max);
    gst_query_parse_nth_allocation_pool (query, selected, &selected_pool,
        &selected_size, &selected_min, &selected_max);
    gst_query_set_nth_allocation_pool (query, 0, selected_pool, selected_size,
        selected_min, selected_max);
    gst_query_set_nth_allocation_pool (query, selected, first_pool, first_size,
        first_min, first_max);
    gst_clear_object (&first_pool);
    gst_clear_object (&selected_pool);
  } else if (selected == G_MAXUINT && memory != GST_RGA_MEMORY_SYSTEM) {
    GstBufferPool *pool;
    guint size;

    pool = gst_rga_convert_create_pool (self, caps, &info, &size);
    if (!pool)
      return FALSE;
    if (gst_query_get_n_allocation_pools (query) == 0)
      gst_query_add_allocation_pool (query, pool, size, 2, 0);
    else
      gst_query_set_nth_allocation_pool (query, 0, pool, size, 2, 0);
    gst_object_unref (pool);
  }

  if (memory != GST_RGA_MEMORY_SYSTEM &&
      gst_query_get_n_allocation_params (query) == 0 &&
      gst_query_get_n_allocation_pools (query) > 0) {
    GstAllocationParams params;
    GstAllocator *allocator = NULL;
    GstBufferPool *pool;
    GstStructure *config;

    gst_query_parse_nth_allocation_pool (query, 0, &pool, NULL, NULL, NULL);
    config = gst_buffer_pool_get_config (pool);
    gst_buffer_pool_config_get_allocator (config, &allocator, &params);
    if (allocator)
      gst_query_add_allocation_param (query, allocator, &params);
    gst_structure_free (config);
    gst_object_unref (pool);
  }

  /* A DMA_DRM pool other than our own describes buffers without planes. */
  if (selected != G_MAXUINT && memory != GST_RGA_MEMORY_DMA_DRM &&
      gst_query_find_allocation_meta (query, GST_VIDEO_META_API_TYPE, NULL)) {
    GstBufferPool *pool;

    gst_query_parse_nth_allocation_pool (query, 0, &pool, NULL, NULL, NULL);
    gst_rga_convert_pad_peer_pool (self, pool, &info);
    gst_object_unref (pool);
  }

  return GST_BASE_TRANSFORM_CLASS (parent_class)->decide_allocation (transform,
      query);
}

static gboolean
gst_rga_convert_transform_meta (GstBaseTransform * transform,
    GstBuffer * output, GstMeta * meta, GstBuffer * input)
{
  if (meta->info->api == GST_VIDEO_META_API_TYPE ||
      meta->info->api == GST_VIDEO_CROP_META_API_TYPE)
    return FALSE;
  return GST_BASE_TRANSFORM_CLASS (parent_class)->transform_meta (transform,
      output, meta, input);
}

static gint
gst_rga_convert_usage (GstRgaRotation rotation, gboolean hflip,
    gboolean vflip)
{
  gint usage = 0;

  switch (rotation) {
    case GST_RGA_ROTATION_90:
      usage |= IM_HAL_TRANSFORM_ROT_90;
      break;
    case GST_RGA_ROTATION_180:
      usage |= IM_HAL_TRANSFORM_ROT_180;
      break;
    case GST_RGA_ROTATION_270:
      usage |= IM_HAL_TRANSFORM_ROT_270;
      break;
    default:
      break;
  }
  if (hflip && vflip)
    usage |= IM_HAL_TRANSFORM_FLIP_H_V;
  else if (hflip)
    usage |= IM_HAL_TRANSFORM_FLIP_H;
  else if (vflip)
    usage |= IM_HAL_TRANSFORM_FLIP_V;
  return usage;
}

static GstFlowReturn gst_rga_convert_transform (GstBaseTransform * transform,
    GstBuffer * input, GstBuffer * output);

static GstRgaPendingFrame *
gst_rga_frame_new (GstBuffer * input, GstBuffer * output, gint fence)
{
  GstRgaPendingFrame *frame = g_new0 (GstRgaPendingFrame, 1);

  g_atomic_ref_count_init (&frame->refs);
  frame->input = input ? gst_buffer_ref (input) : NULL;
  frame->output = output;
  frame->fence = fence;
  frame->submitted = TRUE;
  frame->submitted_at = g_get_monotonic_time ();
  return frame;
}

static void
gst_rga_frame_free (gpointer data)
{
  GstRgaPendingFrame *frame = data;

  if (frame->fence >= 0)
    close (frame->fence);
  gst_rga_import_put (frame->src_import);
  gst_rga_import_put (frame->dst_import);
  gst_clear_buffer (&frame->input);
  gst_clear_buffer (&frame->output);
  gst_clear_buffer (&frame->intermediate);
  gst_clear_buffer (&frame->canvas);
  g_free (frame);
}

static GstRgaPendingFrame *
gst_rga_frame_ref (GstRgaPendingFrame * frame)
{
  g_atomic_ref_count_inc (&frame->refs);
  return frame;
}

static void
gst_rga_frame_unref (GstRgaPendingFrame * frame)
{
  if (g_atomic_ref_count_dec (&frame->refs))
    gst_rga_frame_free (frame);
}

/* Like cerastream-transport/src/{rist.rs,srt_transport.rs}: retire an owning
 * reference under the owner's lock, destroy on a reaper only when it is sole
 * owner. Here sole ownership ALSO needs a terminal DMA fence. No element or
 * backend pointer escapes. GStreamer loads plugin modules resident; this lazy
 * process-lifetime worker is never joined by element stop/finalize. */
static struct
{
  GMutex lock;
  GCond wake;
  GList *incoming;
  guint64 escapes;
  guint64 outstanding;
  gboolean started;
} frame_reaper;

static gpointer
gst_rga_frame_reaper_thread (gpointer unused)
{
  GList *frames = NULL;
  gint64 next_report = g_get_monotonic_time () + GST_RGA_REAPER_REPORT_US;

  (void) unused;
  for (;;) {
    GList *item;
    guint reaped = 0;
    guint64 escapes, outstanding;

    g_mutex_lock (&frame_reaper.lock);
    if (!frames) {
      while (!frame_reaper.incoming)
        g_cond_wait (&frame_reaper.wake, &frame_reaper.lock);
      next_report = g_get_monotonic_time () + GST_RGA_REAPER_REPORT_US;
    } else if (!frame_reaper.incoming) {
      g_cond_wait_until (&frame_reaper.wake, &frame_reaper.lock,
          g_get_monotonic_time () + GST_RGA_REAPER_POLL_US);
    }
    frames = g_list_concat (frames, frame_reaper.incoming);
    frame_reaper.incoming = NULL;
    g_mutex_unlock (&frame_reaper.lock);

    /* Poll every record, not just the oldest: a permanently wedged fence must
     * not hold up reclamation of unrelated completed frames. No unref under
     * the queue lock: buffer/pool finalizers can call back into this plugin. */
    for (item = frames; item;) {
      GList *next = item->next;
      GstRgaPendingFrame *frame = item->data;

      /* Once sole-owned, no submitter/poller can acquire another reference or
       * mutate these fields. The atomic refcount publishes their final writes,
       * including a fence returned by a submission that outlived stop(). */
      if (g_atomic_ref_count_compare (&frame->refs, 1) && frame->submitted &&
          gst_mpp_rga_fence_status (frame->fence, 0) !=
          GST_MPP_RGA_FENCE_PENDING) {
        frames = g_list_delete_link (frames, item);
        gst_rga_frame_unref (frame);
        reaped++;
      }
      item = next;
    }
    g_mutex_lock (&frame_reaper.lock);
    frame_reaper.outstanding -= reaped;
    outstanding = frame_reaper.outstanding;
    escapes = frame_reaper.escapes;
    g_mutex_unlock (&frame_reaper.lock);
    if (reaped)
      GST_WARNING ("RGA quarantine reaper: reaped-frames=%u "
          "quarantine-escapes=%" G_GUINT64_FORMAT " outstanding-frames=%"
          G_GUINT64_FORMAT, reaped, escapes, outstanding);
    if (outstanding && g_get_monotonic_time () >= next_report) {
      GST_WARNING ("RGA quarantine still retains DMA buffers: "
          "quarantine-escapes=%" G_GUINT64_FORMAT " outstanding-frames=%"
          G_GUINT64_FORMAT "; hardware completion is not proven",
          escapes, outstanding);
      next_report = g_get_monotonic_time () + GST_RGA_REAPER_REPORT_US;
    }
  }
  return NULL;
}

static void
gst_rga_frame_reaper_retire (GstRgaConvert * self, GList * frames,
    guint waiters, guint submits)
{
  guint count = g_list_length (frames);
  guint64 escapes, outstanding;
  GError *error = NULL;

  g_mutex_lock (&frame_reaper.lock);
  escapes = ++frame_reaper.escapes;
  outstanding = frame_reaper.outstanding += count;
  frame_reaper.incoming = g_list_concat (frame_reaper.incoming, frames);
  if (!frame_reaper.started) {
    GThread *thread = g_thread_try_new ("rga-quarantine",
        gst_rga_frame_reaper_thread, NULL, &error);

    if (thread) {
      frame_reaper.started = TRUE;
      g_thread_unref (thread);
    }
  }
  g_cond_signal (&frame_reaper.wake);
  g_mutex_unlock (&frame_reaper.lock);
  GST_ELEMENT_ERROR (self, RESOURCE, FAILED,
      ("RGA stop exceeded 5 s; unresolved DMA ownership escaped to quarantine"),
      ("quarantine-escapes=%" G_GUINT64_FORMAT " escaped-frames=%u "
          "outstanding-frames=%" G_GUINT64_FORMAT " active-waiters=%u "
          "active-submits=%u; buffers/fences retained until terminal completion",
          escapes, count, outstanding, waiters, submits));
  if (error) {
    GST_ERROR ("RGA quarantine reaper could not start: %s; "
        "quarantine-escapes=%" G_GUINT64_FORMAT " outstanding-frames=%"
        G_GUINT64_FORMAT "; buffers retained, next escape retries thread creation",
        error->message, escapes, outstanding);
    g_error_free (error);
  }
}

/* lock owns the state; a poller's record reference keeps its fd alive even
 * when FLUSH_START moves that record to quarantine on another thread. */
static void
gst_rga_convert_quarantine_locked (GstRgaConvert * self)
{
  if (self->ready) {
    self->quarantine = g_list_append (self->quarantine, self->ready);
    self->ready = NULL;
  }
  if (self->pending) {
    self->quarantine = g_list_append (self->quarantine, self->pending);
    self->pending = NULL;
  }
}

static void
gst_rga_convert_reap (GstRgaConvert * self, gboolean stopping)
{
  GList *snapshot = NULL, *item;
  gboolean report = FALSE;

  g_mutex_lock (&self->lock);
  self->active_waiters++;
  for (item = self->quarantine; item; item = item->next) {
    GstRgaPendingFrame *frame = item->data;

    snapshot = g_list_prepend (snapshot, gst_rga_frame_ref (frame));
  }
  g_mutex_unlock (&self->lock);

  for (item = snapshot; item; item = item->next) {
    GstRgaPendingFrame *frame = item->data;
    GstMppRgaFenceStatus status;
    gboolean submitted;
    gint fence;
    gboolean removed = FALSE;

    g_mutex_lock (&self->lock);
    submitted = frame->submitted;
    fence = frame->fence;
    g_mutex_unlock (&self->lock);
    status = submitted ? gst_mpp_rga_fence_status (fence, 0) :
        GST_MPP_RGA_FENCE_PENDING;
    g_mutex_lock (&self->lock);
    if (status == GST_MPP_RGA_FENCE_PENDING &&
        !self->quarantine_error_posted &&
        g_list_find (self->quarantine, frame) &&
        g_get_monotonic_time () - frame->submitted_at >= 2 * G_USEC_PER_SEC) {
      self->quarantine_error_posted = TRUE;
      report = TRUE;
    }
    if (status != GST_MPP_RGA_FENCE_PENDING &&
        g_list_find (self->quarantine, frame)) {
      self->quarantine = g_list_remove (self->quarantine, frame);
      removed = TRUE;
    }
    g_mutex_unlock (&self->lock);
    if (removed)
      gst_rga_frame_unref (frame);
  }
  g_list_free_full (snapshot, (GDestroyNotify) gst_rga_frame_unref);
  g_mutex_lock (&self->lock);
  self->active_waiters--;
  g_mutex_unlock (&self->lock);
  if (report)
    GST_ELEMENT_ERROR (self, RESOURCE, FAILED,
        ("RGA fence did not signal within 2 s%s", stopping ? " during stop" : ""),
        ("DMA buffers remain quarantined until the fence is terminal"));
}

static GstFlowReturn
gst_rga_convert_take_ready (GstRgaConvert * self, GstBuffer ** output)
{
  GstRgaPendingFrame *frame;
  GstMppRgaFenceStatus status = GST_MPP_RGA_FENCE_PENDING;
  gint64 deadline = g_get_monotonic_time () +
      GST_RGA_CONVERT_FENCE_TIMEOUT_MS * 1000;
  GstFlowReturn ret = GST_FLOW_OK;
  gboolean release_state = FALSE;

  *output = NULL;
  g_mutex_lock (&self->lock);
  frame = self->ready;
  if (frame) {
    gst_rga_frame_ref (frame);
    self->active_waiters++;
  }
  g_mutex_unlock (&self->lock);
  if (!frame)
    return GST_FLOW_OK;

  do {
    g_mutex_lock (&self->lock);
    if (self->flushing || self->ready != frame) {
      g_mutex_unlock (&self->lock);
      ret = GST_FLOW_FLUSHING;
      break;
    }
    g_mutex_unlock (&self->lock);
    status = gst_mpp_rga_fence_status (frame->fence, 10);
  } while (status == GST_MPP_RGA_FENCE_PENDING &&
      g_get_monotonic_time () < deadline);

  g_mutex_lock (&self->lock);
  if (self->flushing || self->ready != frame) {
    ret = GST_FLOW_FLUSHING;
  } else {
    self->ready = NULL;
    if (status == GST_MPP_RGA_FENCE_PENDING) {
      self->async_disabled = TRUE;
      self->quarantine = g_list_append (self->quarantine, frame);
      gst_mpp_conversion_stats_dropped (gst_mpp_conversion_stats_get
          (G_OBJECT (self)));
    } else {
      release_state = TRUE;
      if (status == GST_MPP_RGA_FENCE_COMPLETE) {
        *output = frame->output;
        frame->output = NULL;
      } else {
        self->async_disabled = TRUE;
        gst_mpp_conversion_stats_dropped (gst_mpp_conversion_stats_get
            (G_OBJECT (self)));
        ret = GST_FLOW_ERROR;
      }
    }
  }
  g_mutex_unlock (&self->lock);
  if (release_state)
    gst_rga_frame_unref (frame);
  gst_rga_frame_unref (frame);
  g_mutex_lock (&self->lock);
  self->active_waiters--;
  g_mutex_unlock (&self->lock);
  if (ret == GST_FLOW_ERROR)
    GST_ELEMENT_ERROR (self, RESOURCE, FAILED,
        ("RGA completion fence reported an error"),
        ("The failed frame was dropped, not pushed downstream"));
  gst_rga_convert_reap (self, FALSE);
  return ret;
}

static GstFlowReturn
gst_rga_convert_drain_pending (GstRgaConvert * self, gboolean push)
{
  GstFlowReturn ret = GST_FLOW_OK;

  if (!push) {
    g_mutex_lock (&self->lock);
    gst_rga_convert_quarantine_locked (self);
    g_mutex_unlock (&self->lock);
    gst_rga_convert_reap (self, FALSE);
    return GST_FLOW_OK;
  }
  for (;;) {
    GstBuffer *output = NULL;
    gboolean have_frame;

    g_mutex_lock (&self->lock);
    if (!self->ready) {
      self->ready = self->pending;
      self->pending = NULL;
    }
    have_frame = self->ready != NULL;
    g_mutex_unlock (&self->lock);
    if (!have_frame)
      return ret;
    ret = gst_rga_convert_take_ready (self, &output);
    if (ret != GST_FLOW_OK)
      return ret;
    if (output) {
      ret = gst_pad_push (GST_BASE_TRANSFORM_SRC_PAD (self), output);
      if (ret != GST_FLOW_OK)
        return ret;
    }
  }
}

GstFlowReturn
gst_rga_convert_release_pipelined (GstRgaConvert * self, GstBuffer * produced,
    gint release_fence_fd, GstBuffer ** outbuf)
{
  g_autoptr (GstRgaConvert) operation_ref = NULL;
  GstFlowReturn ret;
  GstRgaPendingFrame *frame;

  g_return_val_if_fail (GST_IS_RGA_CONVERT (self), GST_FLOW_ERROR);
  g_return_val_if_fail (outbuf != NULL, GST_FLOW_ERROR);

  operation_ref = gst_object_ref (self);
  *outbuf = NULL;
  if (release_fence_fd == -1 && produced) {
    /* A synchronous frame must never overtake an older pipelined one. */
    ret = gst_rga_convert_drain_pending (self, TRUE);
    if (ret != GST_FLOW_OK) {
      gst_buffer_unref (produced);
      return ret;
    }
    *outbuf = produced;
    return GST_FLOW_OK;
  }
  frame = gst_rga_frame_new (NULL, produced, release_fence_fd);
  g_mutex_lock (&self->lock);
  if (self->flushing) {
    self->quarantine = g_list_append (self->quarantine, frame);
    g_mutex_unlock (&self->lock);
    return GST_FLOW_FLUSHING;
  }
  g_assert (self->ready == NULL);
  self->ready = self->pending;
  self->pending = frame;
  g_mutex_unlock (&self->lock);
  return gst_rga_convert_take_ready (self, outbuf);
}

static GstFlowReturn
gst_rga_convert_submit_input_buffer (GstBaseTransform * transform,
    gboolean is_discont, GstBuffer * input)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  g_autoptr (GstRgaConvert) operation_ref = gst_object_ref (self);
  GstBaseTransformClass *parent = GST_BASE_TRANSFORM_CLASS (parent_class);
  GstBuffer *output = NULL;
  GstFlowReturn ret;
  gboolean enabled;

  gst_rga_convert_reap (self, FALSE);
  ret = parent->submit_input_buffer (transform, is_discont, input);
  if (ret != GST_FLOW_OK)
    return ret;

  g_mutex_lock (&self->lock);
  enabled = self->async_depth > 0 && !self->async_disabled &&
      gst_mpp_rga_backend_supports_async (self->backend);
  self->custom_output = FALSE;
  if (self->flushing) {
    g_mutex_unlock (&self->lock);
    gst_clear_buffer (&transform->queued_buf);
    return GST_FLOW_FLUSHING;
  }
  g_mutex_unlock (&self->lock);
  if (!enabled || gst_base_transform_is_passthrough (transform))
    return gst_rga_convert_drain_pending (self, TRUE);
  input = transform->queued_buf;
  transform->queued_buf = NULL;
  if (!input)
    return GST_FLOW_OK;

  g_mutex_lock (&self->lock);
  g_assert (self->ready == NULL);
  self->ready = self->pending;
  self->pending = NULL;
  self->custom_output = TRUE;
  g_mutex_unlock (&self->lock);
  ret = parent->prepare_output_buffer (transform, input, &output);
  if (ret == GST_FLOW_OK && output) {
    ret = gst_rga_convert_transform (transform, input, output);
    if (ret == GST_FLOW_OK) {
      g_mutex_lock (&self->lock);
      if (!self->pending && !self->flushing) {
        self->pending = gst_rga_frame_new (NULL, gst_buffer_ref (output), -1);
      }
      g_mutex_unlock (&self->lock);
    }
  }
  if (ret != GST_FLOW_OK) {
    /* A failed input never reaches generate_output. Leave the previous
     * completed frame available for the next submission or EOS. Outside fit
     * mode a failed async submission turns async off instead, and the next
     * input or event drains that frame from ready. */
    g_mutex_lock (&self->lock);
    if ((self->fit || !self->async_disabled) && !self->pending) {
      self->pending = self->ready;
      self->ready = NULL;
    }
    g_mutex_unlock (&self->lock);
  }
  gst_clear_buffer (&output);
  gst_buffer_unref (input);
  return ret;
}

static GstFlowReturn
gst_rga_convert_generate_output (GstBaseTransform * transform,
    GstBuffer ** outbuf)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  g_autoptr (GstRgaConvert) operation_ref = gst_object_ref (self);
  gboolean custom, flushing;

  gst_rga_convert_reap (self, FALSE);
  g_mutex_lock (&self->lock);
  custom = self->custom_output;
  flushing = self->flushing;
  g_mutex_unlock (&self->lock);
  *outbuf = NULL;
  if (flushing)
    return GST_FLOW_FLUSHING;
  if (custom)
    return gst_rga_convert_take_ready (self, outbuf);
  return GST_BASE_TRANSFORM_CLASS (parent_class)->generate_output (transform,
      outbuf);
}

static gboolean
gst_rga_convert_start (GstBaseTransform * transform)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);

  g_mutex_lock (&self->lock);
  if (self->active_waiters || self->active_submits) {
    g_mutex_unlock (&self->lock);
    GST_ELEMENT_ERROR (self, RESOURCE, BUSY,
        ("RGA host operation from the previous stop is still active"), (NULL));
    return FALSE;
  }
  self->flushing = FALSE;
  self->async_disabled = FALSE;
  self->custom_output = FALSE;
  self->quarantine_error_posted = FALSE;
  g_mutex_unlock (&self->lock);
  return TRUE;
}

static gboolean
gst_rga_convert_sink_event (GstBaseTransform * transform, GstEvent * event)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  g_autoptr (GstRgaConvert) operation_ref = gst_object_ref (self);
  gboolean flush_stop = GST_EVENT_TYPE (event) == GST_EVENT_FLUSH_STOP;
  gboolean ret;

  if (GST_EVENT_TYPE (event) == GST_EVENT_FLUSH_START) {
    g_mutex_lock (&self->lock);
    self->flushing = TRUE;
    self->flush_generation++;
    gst_rga_convert_quarantine_locked (self);
    g_mutex_unlock (&self->lock);
  } else if (flush_stop) {
    gst_rga_convert_drain_pending (self, FALSE);
  } else if (GST_EVENT_IS_SERIALIZED (event)) {
    gst_rga_convert_drain_pending (self, TRUE);
  }
  ret = GST_BASE_TRANSFORM_CLASS (parent_class)->sink_event (transform, event);
  if (flush_stop) {
    g_mutex_lock (&self->lock);
    self->flushing = FALSE;
    g_mutex_unlock (&self->lock);
  }
  return ret;
}

static gboolean
gst_rga_convert_stop (GstBaseTransform * transform)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  g_autoptr (GstBuffer) black = NULL;
  gint64 deadline = g_get_monotonic_time () + GST_RGA_CONVERT_STOP_TIMEOUT_US;

  g_mutex_lock (&self->lock);
  self->flushing = TRUE;
  self->flush_generation++;
  black = g_steal_pointer (&self->black);
  gst_rga_convert_quarantine_locked (self);
  g_mutex_unlock (&self->lock);
  for (;;) {
    gboolean empty;

    gst_rga_convert_reap (self, TRUE);
    g_mutex_lock (&self->lock);
    empty = self->quarantine == NULL && self->active_waiters == 0 &&
        self->active_submits == 0;
    if (empty)
      gst_rga_convert_clear_imports_locked (self);
    if (!empty && g_get_monotonic_time () >= deadline) {
      GList *escaped = self->quarantine;
      guint waiters = self->active_waiters, submits = self->active_submits;

      self->quarantine = NULL;
      gst_rga_convert_clear_imports_locked (self);
      g_mutex_unlock (&self->lock);
      gst_rga_frame_reaper_retire (self, escaped, waiters, submits);
      return TRUE;
    }
    g_mutex_unlock (&self->lock);
    if (empty)
      return TRUE;
    g_usleep (10000);
  }
}

static GstClockTime
gst_rga_convert_pipeline_latency (GstRgaConvert * self)
{
  GstClockTime latency = 0;

  g_mutex_lock (&self->lock);
  if (self->async_depth > 0 && self->have_caps &&
      GST_VIDEO_INFO_FPS_N (&self->in_info) > 0 &&
      GST_VIDEO_INFO_FPS_D (&self->in_info) > 0)
    latency = gst_util_uint64_scale (self->async_depth * GST_SECOND,
        GST_VIDEO_INFO_FPS_D (&self->in_info),
        GST_VIDEO_INFO_FPS_N (&self->in_info));
  g_mutex_unlock (&self->lock);
  return latency;
}

static gboolean
gst_rga_convert_query (GstBaseTransform * transform, GstPadDirection direction,
    GstQuery * query)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  GstClockTime extra;
  GstClockTime min;
  GstClockTime max;
  gboolean live;

  if (direction != GST_PAD_SRC || GST_QUERY_TYPE (query) != GST_QUERY_LATENCY)
    return GST_BASE_TRANSFORM_CLASS (parent_class)->query (transform, direction,
        query);

  if (!GST_BASE_TRANSFORM_CLASS (parent_class)->query (transform, direction,
          query))
    return FALSE;

  extra = gst_rga_convert_pipeline_latency (self);
  if (extra == 0)
    return TRUE;

  gst_query_parse_latency (query, &live, &min, &max);
  if (GST_CLOCK_TIME_IS_VALID (min))
    min += extra;
  if (GST_CLOCK_TIME_IS_VALID (max))
    max += extra;
  gst_query_set_latency (query, live, min, max);
  return TRUE;
}

/* Round the ideal dimension n/d to even, absorbing sub-two-pixel gaps. */
static guint
gst_rga_convert_fit_axis (guint length, __uint128_t n, __uint128_t d)
{
  return length * d - n < 2 * d ? length : 2 * ((n + d) / (2 * d));
}

static gboolean
gst_rga_convert_fit_picture (GstMppRgaIm2dRequest * request,
    const GstVideoInfo * input, GstRgaRotation rotation, guint cw, guint ch,
    guint width, guint height)
{
  __uint128_t a = (__uint128_t) cw * GST_VIDEO_INFO_PAR_N (input);
  __uint128_t b = (__uint128_t) ch * GST_VIDEO_INFO_PAR_D (input);
  guint w = width, h = height;

  if (!a || !b)
    return FALSE;
  if (rotation == GST_RGA_ROTATION_90 || rotation == GST_RGA_ROTATION_270) {
    __uint128_t swap = a;
    a = b;
    b = swap;
  }
  if (a * height <= b * width)
    w = gst_rga_convert_fit_axis (width, height * a, b);
  else
    h = gst_rga_convert_fit_axis (height, width * b, a);
  request->dst_x = 2 * ((width - w) / 4);
  request->dst_y = 2 * ((height - h) / 4);
  request->dst_rect_width = w;
  request->dst_rect_height = h;
  return w && h;
}

typedef struct
{
  GstMppRgaOperation op;
  GstVideoFormat src, dst;
  GstMppRgaIm2dRequest request;
} FitJob;

typedef struct
{
  FitJob jobs[5];               /* two bars, reduction, picture, rotation */
  guint count;
  GstBuffer *tile, *intermediate, *canvas;
  gint tile_pitch, tile_rows;
} FitPlan;

static void
fit_plan_clear (FitPlan * plan)
{
  gst_clear_buffer (&plan->tile);
  gst_clear_buffer (&plan->intermediate);
  gst_clear_buffer (&plan->canvas);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (FitPlan, fit_plan_clear)

static gboolean
fit_rect_valid (gint x, gint y, gint w, gint h, gint width, gint height,
    gint stride, gint rows, RgaSURF_FORMAT format)
{
  gint alignment;

  switch (format) {
    case RK_FORMAT_RGBA_8888:
    case RK_FORMAT_BGRA_8888:
      alignment = 4;
      break;
    case RK_FORMAT_YUYV_422:
    case RK_FORMAT_UYVY_422:
    case RK_FORMAT_BGR_565:
      alignment = 8;
      break;
    default:
      alignment = 16;
      break;
  }
  return width >= 68 && height >= 2 && width <= 8176 && height <= 8176 &&
      stride >= width && rows >= height && stride <= G_MAXUINT16 &&
      rows <= G_MAXUINT16 && stride % alignment == 0 &&
      x >= 0 && y >= 0 && w >= 68 && h >= 2 &&
      !((x | y | w | h | rows) & 1) && x <= width - w && y <= height - h;
}

static gboolean
fit_job_valid (const FitJob * job, gboolean direct_picture)
{
  const GstMppRgaIm2dRequest *r = &job->request;
  gboolean turn = r->usage & (IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_ROT_270);
  gint w = turn ? r->dst_rect_height : r->dst_rect_width;
  gint h = turn ? r->dst_rect_width : r->dst_rect_height;

  if (!fit_rect_valid (r->src_x, r->src_y, r->src_rect_width,
          r->src_rect_height, r->src_width, r->src_height, r->src_wstride,
          r->src_hstride, r->src_format) ||
      !fit_rect_valid (r->dst_x, r->dst_y, r->dst_rect_width,
          r->dst_rect_height, r->dst_width, r->dst_height, r->dst_wstride,
          r->dst_hstride, r->dst_format))
    return FALSE;
  if (r->src_rect_width > 8 * w || r->src_rect_height > 8 * h)
    return FALSE;
  /* A direct enlargement keeps the legacy backend's verdict, including a
   * refusal. Never manufacture extra passes to make it succeed. */
  if (w > 8 * r->src_rect_width || h > 8 * r->src_rect_height)
    return direct_picture && job->op == GST_MPP_RGA_OP_CONVERT;
  return TRUE;
}

static gint
fit_allocate (GstRgaConvert * self, GstBuffer ** buffer, GstVideoFormat format,
    gint width, gint height)
{
  g_autoptr (GstAllocator) allocator = gst_rga_convert_get_allocator (self);
  gsize pixels = GST_ROUND_UP_16 (width) * GST_ROUND_UP_16 (height);
  gsize size = format == GST_VIDEO_FORMAT_NV12 ? pixels * 3 / 2 : pixels * 4;
  const gchar *reason;
  gint fd;

  if (!allocator)
    return -1;
  *buffer = gst_buffer_new_allocate (allocator, size, NULL);
  if (!*buffer || !gst_rga_convert_get_dmabuf_fd (*buffer, &fd, &reason))
    return -1;
  return fd;
}

/* Both endpoints describe the same private DMA surface. Keep visible
 * dimensions separate from the padded plane pitch and chroma offset. */
static void
fit_connect (GstMppRgaIm2dRequest * writer, GstMppRgaIm2dRequest * reader,
    gint fd, RgaSURF_FORMAT format, gint w, gint h)
{
  writer->dst_fd = reader->src_fd = fd;
  writer->dst_format = reader->src_format = format;
  writer->dst_width = reader->src_width = w;
  writer->dst_height = reader->src_height = h;
  writer->dst_wstride = reader->src_wstride = GST_ROUND_UP_16 (w);
  writer->dst_hstride = reader->src_hstride = GST_ROUND_UP_16 (h);
  reader->src_x = reader->src_y = 0;
  reader->src_rect_width = w;
  reader->src_rect_height = h;
}

static gboolean
fit_reduce (GstRgaConvert * self, FitPlan * plan, FitJob * picture,
    const GstVideoInfo * input, const GstVideoInfo * output)
{
  GstMppRgaIm2dRequest *r = &picture->request;
  gboolean turn = r->usage & (IM_HAL_TRANSFORM_ROT_90 | IM_HAL_TRANSFORM_ROT_270);
  gint w = turn ? r->dst_rect_height : r->dst_rect_width;
  gint h = turn ? r->dst_rect_width : r->dst_rect_height;
  GstVideoInfo mid;
  FitJob *reduce;
  gint fd;

  if (r->src_rect_width <= 8 * w && r->src_rect_height <= 8 * h)
    return TRUE;
  /* Reduce in source orientation. An axis already within range need not
   * shrink past its target or enlarge on the first pass. */
  w = MAX (68, MAX (2 * ((r->src_rect_width + 15) / 16),
          MIN (r->src_rect_width, w)));
  h = MAX (2 * ((r->src_rect_height + 15) / 16), MIN (r->src_rect_height, h));
  fd = fit_allocate (self, &plan->intermediate, GST_VIDEO_FORMAT_NV12, w, h);
  if (fd < 0 || !gst_video_info_set_format (&mid, GST_VIDEO_FORMAT_NV12, w, h))
    return FALSE;
  if (GST_VIDEO_INFO_IS_YUV (input))
    mid.colorimetry = input->colorimetry;
  else if (GST_VIDEO_INFO_IS_YUV (output))
    mid.colorimetry = output->colorimetry;
  reduce = &plan->jobs[plan->count++];
  *reduce = *picture;
  reduce->op = GST_MPP_RGA_OP_REDUCE;
  reduce->dst = picture->src = GST_VIDEO_FORMAT_NV12;
  reduce->request.usage = 0;
  reduce->request.dst_x = reduce->request.dst_y = 0;
  reduce->request.dst_rect_width = w;
  reduce->request.dst_rect_height = h;
  fit_connect (&reduce->request, r, fd, RK_FORMAT_YCbCr_420_SP, w, h);
  gst_mpp_rga_request_set_colorimetry (&reduce->request, input, &mid);
  gst_mpp_rga_request_set_colorimetry (r, &mid, output);
  return TRUE;
}

/* Only this immutable source is CPU-written. The output and both scratch
 * surfaces stay in DMA throughout, even with debug staging enabled. */
static gint
fit_black_tile (GstRgaConvert * self, FitPlan * plan, const GstVideoInfo * in,
    const GstVideoInfo * out)
{
  GstVideoFormat format = GST_VIDEO_INFO_FORMAT (out);
  GstVideoColorRange range = out->colorimetry.range;
  GstMapInfo map = GST_MAP_INFO_INIT;
  const guint pixels = plan->tile_pitch * plan->tile_rows;
  g_autoptr (GstBuffer) old = NULL;
  gint fd;

  /* An output that states no range holds what the picture brings: the levels
   * of a YUV input, which RGA copies to YUV unchanged. RGB input is converted
   * to limited range by default, and limited is what YUV video means when
   * neither side says. */
  if (range == GST_VIDEO_COLOR_RANGE_UNKNOWN && GST_VIDEO_INFO_IS_YUV (in))
    range = in->colorimetry.range;
  if (range == GST_VIDEO_COLOR_RANGE_UNKNOWN)
    range = GST_VIDEO_COLOR_RANGE_16_235;
  if (format == GST_VIDEO_FORMAT_BGRA)
    range = GST_VIDEO_COLOR_RANGE_0_255;
  g_mutex_lock (&self->lock);
  /* Uniform planes can change shape, but not their chroma offset. */
  if (self->black && self->black_format == format && self->black_range == range &&
      self->black_pixels == pixels)
    plan->tile = gst_buffer_ref (self->black);
  g_mutex_unlock (&self->lock);
  if (plan->tile)
    return gst_dmabuf_memory_get_fd (gst_buffer_peek_memory (plan->tile, 0));

  fd = fit_allocate (self, &plan->tile, format, plan->tile_pitch, plan->tile_rows);
  if (fd < 0 || !gst_buffer_map (plan->tile, &map, GST_MAP_WRITE))
    return -1;
  if (format == GST_VIDEO_FORMAT_BGRA) {
    memset (map.data, 0, pixels * 4);
    for (guint i = 3; i < pixels * 4; i += 4)
      map.data[i] = 255;
  } else {
    memset (map.data, range == GST_VIDEO_COLOR_RANGE_16_235 ? 16 : 0, pixels);
    memset (map.data + pixels, 128, pixels / 2);
  }
  gst_buffer_unmap (plan->tile, &map);
  g_mutex_lock (&self->lock);
  if (!self->flushing) {
    old = self->black;
    self->black = gst_buffer_ref (plan->tile);
    self->black_pixels = pixels;
    self->black_format = format;
    self->black_range = range;
  }
  g_mutex_unlock (&self->lock);
  return fd;
}

static void
fit_bar (FitPlan * plan, const FitJob * picture, gint fd, im_rect rect)
{
  FitJob *bar;
  GstMppRgaIm2dRequest *r;

  if (!rect.width || !rect.height)
    return;
  bar = &plan->jobs[plan->count++];
  *bar = *picture;
  bar->op = GST_MPP_RGA_OP_BAR;
  bar->src = bar->dst;
  r = &bar->request;
  r->src_fd = fd;
  r->src_format = r->dst_format;
  r->src_width = r->src_wstride = plan->tile_pitch;
  r->src_height = r->src_hstride = plan->tile_rows;
  r->src_x = r->src_y = 0;
  /* Bypass both RGA3 scaler axes. Enlarging even a uniform source can
   * introduce coloured pixels inside the bar on RK3588. */
  r->src_rect_width = rect.width;
  r->src_rect_height = rect.height;
  r->dst_x = rect.x;
  r->dst_y = rect.y;
  r->dst_rect_width = rect.width;
  r->dst_rect_height = rect.height;
  r->usage = 0;
  r->interp = IM_INTERP_DEFAULT;
  r->colorspace_in = r->colorspace_out;
  r->src_color_space_mode = r->dst_color_space_mode = IM_COLOR_SPACE_DEFAULT;
  r->csc_fallback = FALSE;
}

static gboolean
fit_plan_jobs (GstRgaConvert * self, FitPlan * plan, FitJob picture,
    const GstVideoInfo * input, const GstVideoInfo * output,
    GstRgaRotation rotation, gboolean hflip, gboolean vflip)
{
  GstMppRgaIm2dRequest *r = &picture.request;
  FitJob finish = picture;
  gint x = r->dst_x, y = r->dst_y;
  gint w = r->dst_rect_width, h = r->dst_rect_height;
  gint right = r->dst_width - x - w, bottom = r->dst_height - y - h;

  if (right || bottom) {
    gboolean turn = right && x < 68;
    gint tile;

    /* Even centering gives the spare pair to the right or bottom, so
     * that bar also covers the first one. Thin sides are painted turned. */
    plan->tile_pitch = GST_ROUND_UP_16 (right ? right : w);
    plan->tile_rows = GST_ROUND_UP_16 (right ? h : bottom);
    if (turn) {
      gint pitch = plan->tile_pitch;
      plan->tile_pitch = plan->tile_rows;
      plan->tile_rows = pitch;
    }
    tile = fit_black_tile (self, plan, input, output);
    if (tile < 0)
      return FALSE;
    /* On the clockwise canvas the left bar becomes the top bar. Keep the
     * asymmetric spare pair on the right by using the original x, not a
     * second centering calculation. Output flip axes turn with the canvas. */
    if (turn) {
      gint fd = fit_allocate (self, &plan->canvas, picture.dst,
          r->dst_height, r->dst_width);

      if (fd < 0)
        return FALSE;
      fit_connect (r, &finish.request, fd, r->dst_format,
          finish.request.dst_height, finish.request.dst_width);
      r->dst_x = 0;
      r->dst_y = x;
      r->dst_rect_width = h;
      r->dst_rect_height = w;
      r->usage = gst_rga_convert_usage ((rotation + 90) % 360, vflip, hflip);
      finish.op = GST_MPP_RGA_OP_ROTATE_CANVAS;
      finish.src = picture.dst;
      finish.request.dst_x = finish.request.dst_y = 0;
      finish.request.dst_rect_width = finish.request.dst_width;
      finish.request.dst_rect_height = finish.request.dst_height;
      finish.request.usage = IM_HAL_TRANSFORM_ROT_270;
      finish.request.interp = IM_INTERP_DEFAULT;
      gst_mpp_rga_request_set_colorimetry (&finish.request, output, output);
      bottom = right;
      right = 0;
    }
    if (right) {
      fit_bar (plan, &picture, tile, (im_rect) {0, 0, x, h});
      fit_bar (plan, &picture, tile, (im_rect) {x + w, 0, right, h});
    } else {
      fit_bar (plan, &picture, tile, (im_rect) {0, 0, r->dst_width, r->dst_y});
      fit_bar (plan, &picture, tile, (im_rect) {0, r->dst_y + r->dst_rect_height,
              r->dst_width, bottom});
    }
  }
  if (!fit_reduce (self, plan, &picture, input, output))
    return FALSE;
  plan->jobs[plan->count++] = picture;
  if (plan->canvas)
    plan->jobs[plan->count++] = finish;
  for (guint i = 0; i < plan->count; i++)
    if (!fit_job_valid (&plan->jobs[i], !plan->intermediate))
      return FALSE;
  return TRUE;
}

static GstFlowReturn
gst_rga_convert_transform (GstBaseTransform * transform, GstBuffer * input,
    GstBuffer * output)
{
  GstRgaConvert *self = GST_RGA_CONVERT (transform);
  /* A timed-out stop may return while this native submission is still inside
   * librga. Keep self alive until ALL callback work has returned, independently
   * of the frame reference transferred to the process-lifetime reaper. */
  g_autoptr (GstRgaConvert) operation_ref = gst_object_ref (self);
  GstVideoInfo input_info;
  GstVideoInfo output_info;
  GstRgaVideoLayout input_layout = { 0, };
  GstRgaVideoLayout output_layout = { 0, };
  GstMppRgaIm2dRequest request = { 0, };
  GstMppRgaBackend *backend;
  GstBuffer *input_staging = NULL;
  GstBuffer *output_staging = NULL;
  GstBuffer *rga_input = input;
  GstBuffer *rga_output = output;
  GstRgaRotation rotation;
  gboolean fit;
  gboolean hflip;
  gboolean vflip;
  guint core_mask;
  gint priority;
  guint crop_x;
  guint crop_y;
  guint crop_w;
  guint crop_h;
  guint async_depth;
  guint effective_crop_w;
  guint effective_crop_h;
  gboolean allow_cpu_copy;
  gboolean used_cpu_copy = FALSE;
  const gchar *reason = NULL;
  GstMppRgaResult result;
  gint input_fd;
  gint output_fd;
  GstFlowReturn failure_flow = GST_FLOW_NOT_NEGOTIATED;
  GstRgaImport *src_import = NULL, *dst_import = NULL;
  g_auto (FitPlan) plan = { .count = 0 };
  GstMppRgaOperation operation = GST_MPP_RGA_OP_CONVERT;
  GstVideoFormat source_format;
  guint start_generation;
  gboolean csc_fallback = FALSE;

  g_mutex_lock (&self->lock);
  if (!self->have_caps) {
    g_mutex_unlock (&self->lock);
    return gst_rga_convert_not_negotiated (self,
        "input and output caps are not configured", FALSE);
  }
  input_info = self->in_info;
  output_info = self->out_info;
  backend = self->backend;
  rotation = self->rotation;
  fit = self->fit;
  start_generation = self->flush_generation;
  hflip = self->hflip;
  vflip = self->vflip;
  core_mask = self->core_mask;
  priority = self->priority;
  request.interp = self->interpolation;
  crop_x = self->crop_x;
  crop_y = self->crop_y;
  crop_w = self->crop_w;
  crop_h = self->crop_h;
  async_depth = self->async_disabled ? 0 : self->async_depth;
  g_mutex_unlock (&self->lock);

  gst_mpp_rga_request_set_colorimetry (&request, &input_info, &output_info);

  if (!gst_rga_convert_layout_from_buffer (input, &input_info, &input_layout,
          &reason) ||
      !gst_rga_convert_layout_from_buffer (output, &output_info, &output_layout,
          &reason) ||
      !gst_rga_convert_output_geometry_valid (&output_layout, &reason))
    return gst_rga_convert_not_negotiated (self, reason, TRUE);

  effective_crop_w = crop_w ? crop_w : input_layout.width -
      MIN (crop_x, input_layout.width);
  effective_crop_h = crop_h ? crop_h : input_layout.height -
      MIN (crop_y, input_layout.height);
  if (!gst_rga_convert_crop_valid (&input_layout, crop_x, crop_y,
          effective_crop_w, effective_crop_h, &reason))
    return gst_rga_convert_not_negotiated (self, reason, TRUE);

  request.dst_rect_width = output_layout.width;
  request.dst_rect_height = output_layout.height;
  if (fit) {
    if (!gst_rga_convert_fit_picture (&request, &input_info, rotation,
            effective_crop_w, effective_crop_h, output_layout.width,
            output_layout.height))
      return gst_rga_convert_not_negotiated (self, "empty fitted picture", TRUE);

    if (!fit_rect_valid (crop_x, crop_y, effective_crop_w, effective_crop_h,
            input_layout.width, input_layout.height, input_layout.wstride,
            input_layout.hstride, input_layout.rga_format))
      return gst_rga_convert_not_negotiated (self, "invalid fit input", TRUE);
  }

  allow_cpu_copy = !fit && gst_mpp_cpu_copy_allowed ();
  if (!gst_rga_convert_get_dmabuf_fd (input, &input_fd, &reason)) {
    if (!allow_cpu_copy)
      return gst_rga_convert_not_negotiated (self,
          "system-memory input is disabled; set GST_MPP_ALLOW_CPU_COPY=1 for debug staging",
          FALSE);
    input_staging = gst_rga_convert_new_staging_buffer (self, &input_layout);
    if (!input_staging ||
        !gst_rga_convert_copy_to_staging (input, input_staging,
            input_layout.required_size)) {
      reason = "system-memory input could not be copied into a DMA-BUF";
      goto refuse;
    }
    rga_input = input_staging;
    used_cpu_copy = TRUE;
    if (!gst_rga_convert_get_dmabuf_fd (rga_input, &input_fd, &reason))
      goto refuse;
  }

  if (!gst_rga_convert_get_dmabuf_fd (output, &output_fd, &reason)) {
    if (!allow_cpu_copy) {
      reason =
          "system-memory output is disabled; set GST_MPP_ALLOW_CPU_COPY=1 for debug staging";
      goto refuse;
    }
    output_staging = gst_rga_convert_new_staging_buffer (self, &output_layout);
    if (!output_staging) {
      reason = "system-memory output has no DMA-BUF staging allocation";
      goto refuse;
    }
    rga_output = output_staging;
    used_cpu_copy = TRUE;
    if (!gst_rga_convert_get_dmabuf_fd (rga_output, &output_fd, &reason))
      goto refuse;
  }

  if (!gst_buffer_get_video_meta (output))
    gst_buffer_add_video_meta_full (output, GST_VIDEO_FRAME_FLAG_NONE,
        output_layout.format, output_layout.width, output_layout.height,
        output_layout.n_planes, output_layout.offset, output_layout.stride);

  request.src_fd = input_fd;
  request.src_width = input_layout.width;
  request.src_height = input_layout.height;
  request.src_wstride = input_layout.wstride;
  request.src_hstride = input_layout.hstride;
  request.src_format = input_layout.rga_format;
  request.dst_fd = output_fd;
  request.dst_width = output_layout.width;
  request.dst_height = output_layout.height;
  request.dst_wstride = output_layout.wstride;
  request.dst_hstride = output_layout.hstride;
  request.dst_format = output_layout.rga_format;
  request.src_x = crop_x;
  request.src_y = crop_y;
  request.src_rect_width = effective_crop_w;
  request.src_rect_height = effective_crop_h;
  request.usage = gst_rga_convert_usage (rotation, hflip, vflip);
  request.core_mask = core_mask;
  request.priority = priority;
  source_format = input_layout.format;
  if (fit) {
    FitJob picture = {operation, source_format, output_layout.format, request};
    const FitJob *last;

    if (!fit_plan_jobs (self, &plan, picture, &input_info, &output_info,
            rotation, hflip, vflip)) {
      GstMppConversionStats *stats = gst_mpp_conversion_stats_get (G_OBJECT (self));

      gst_mpp_conversion_stats_layout_rejected (stats);
      gst_mpp_conversion_stats_dropped (stats);
      GST_ELEMENT_ERROR_WITH_DETAILS (self, CORE, NEGOTIATION,
          ("Cannot allocate or represent fitted picture on RGA"), (NULL),
          ("x", G_TYPE_INT, request.dst_x, "y", G_TYPE_INT, request.dst_y,
              "width", G_TYPE_INT, request.dst_rect_width,
              "height", G_TYPE_INT, request.dst_rect_height, NULL));
      return GST_FLOW_NOT_NEGOTIATED;
    }
    last = &plan.jobs[plan.count - 1];
    operation = last->op;
    source_format = last->src;
    request = last->request;
  }

  g_mutex_lock (&self->lock);
  if (self->flushing || (fit && start_generation != self->flush_generation)) {
    g_mutex_unlock (&self->lock);
    gst_clear_buffer (&input_staging);
    gst_clear_buffer (&output_staging);
    return GST_FLOW_FLUSHING;
  }
  self->active_submits++;
  /* Stream the prefix synchronously. A complete FLUSH_START/STOP pair
   * during even one job invalidates the whole frame. */
  for (guint i = 0; i + 1 < plan.count; i++) {
    const FitJob *job = &plan.jobs[i];

    g_mutex_unlock (&self->lock);
    result = gst_mpp_rga_backend_process (backend, job->op, job->src,
        job->dst, &job->request);
    g_mutex_lock (&self->lock);
    if (result == GST_MPP_RGA_DEVICE_LOST)
      gst_rga_convert_clear_imports_locked (self);
    if (self->flushing || start_generation != self->flush_generation) {
      self->active_submits--;
      g_mutex_unlock (&self->lock);
      return GST_FLOW_FLUSHING;
    }
    if (result != GST_MPP_RGA_SUCCESS) {
      self->active_submits--;
      g_mutex_unlock (&self->lock);
      failure_flow = gst_mpp_rga_result_to_flow (result);
      reason = gst_mpp_rga_operation_name (job->op);
      goto refuse;
    }
    csc_fallback |= job->request.csc_fallback;
  }
  /* A scratch source is not the input's cached import. Use FD addressing
   * on both channels for that pair. */
  if (!plan.intermediate && !plan.canvas) {
    src_import = gst_rga_convert_import_locked (self, rga_input, input_fd,
        &input_layout);
    dst_import = gst_rga_convert_import_locked (self, rga_output, output_fd,
        &output_layout);
  }
  /* librga requires both channels to use the same addressing mode. */
  if (src_import && dst_import) {
    request.src_handle = src_import->handle;
    request.dst_handle = dst_import->handle;
  }
  g_mutex_unlock (&self->lock);

  /* CPU staging reads the destination on this thread as soon as the blit
   * returns, so it can only ever be submitted synchronously. */
  if (async_depth > 0 && !input_staging && !output_staging &&
      gst_mpp_rga_backend_supports_async (backend)) {
    gint fence = -1;
    GstRgaPendingFrame *frame =
        gst_rga_frame_new (input, gst_buffer_ref (output), -1);
    guint generation;
    gboolean flushed;

    g_mutex_lock (&self->lock);
    frame->src_import = src_import;
    frame->dst_import = dst_import;
    frame->canvas = g_steal_pointer (&plan.canvas);
    frame->intermediate = g_steal_pointer (&plan.intermediate);
    src_import = dst_import = NULL;
    if (self->flushing || (fit && start_generation != self->flush_generation)) {
      g_mutex_unlock (&self->lock);
      gst_rga_frame_unref (frame);
      g_mutex_lock (&self->lock);
      self->active_submits--;
      g_mutex_unlock (&self->lock);
      return GST_FLOW_FLUSHING;
    }
    generation = self->flush_generation;
    g_assert (self->pending == NULL);
    frame->submitted = FALSE;
    self->pending = gst_rga_frame_ref (frame);
    g_mutex_unlock (&self->lock);
    result = gst_mpp_rga_backend_process_async (backend,
        operation, source_format, output_layout.format,
        &request, &fence);
    g_mutex_lock (&self->lock);
    frame->fence = fence;
    frame->submitted = TRUE;
    flushed = self->flushing || generation != self->flush_generation;
    if (result != GST_MPP_RGA_SUCCESS) {
      if (self->pending == frame) {
        self->pending = NULL;
        self->quarantine = g_list_append (self->quarantine, frame);
      }
      self->async_disabled = TRUE;
    }
    g_mutex_unlock (&self->lock);
    gst_rga_frame_unref (frame);
    g_mutex_lock (&self->lock);
    if (result == GST_MPP_RGA_DEVICE_LOST)
      gst_rga_convert_clear_imports_locked (self);
    self->active_submits--;
    g_mutex_unlock (&self->lock);
    if (fence == GST_MPP_RGA_FENCE_MISSING)
      GST_ELEMENT_ERROR (self, RESOURCE, FAILED,
          ("Async RGA submission returned no completion fence"),
          ("Cannot prove DMA completion; buffers remain quarantined"));
    if (flushed)
      return GST_FLOW_FLUSHING;
  } else {
    gboolean flushed;

    result = gst_mpp_rga_backend_process (backend, operation,
        source_format, output_layout.format, &request);
    gst_rga_import_put (src_import);
    gst_rga_import_put (dst_import);
    g_mutex_lock (&self->lock);
    if (result == GST_MPP_RGA_DEVICE_LOST)
      gst_rga_convert_clear_imports_locked (self);
    flushed = fit && (self->flushing || start_generation != self->flush_generation);
    self->active_submits--;
    g_mutex_unlock (&self->lock);
    if (flushed)
      return GST_FLOW_FLUSHING;
  }
  if (result != GST_MPP_RGA_SUCCESS) {
    failure_flow = gst_mpp_rga_result_to_flow (result);
    reason = result == GST_MPP_RGA_TUPLE_DEMOTED ?
        "the conversion tuple is temporarily demoted" :
        "the trial-verified RGA backend rejected the conversion";
    goto refuse;
  }

  request.csc_fallback |= csc_fallback;
  gst_mpp_rga_count_csc_fallback (&request,
      gst_mpp_conversion_stats_get (G_OBJECT (self)));

  if (output_staging &&
      !gst_rga_convert_copy_from_staging (output_staging, output,
          output_layout.required_size)) {
    reason = "DMA-BUF output could not be copied into system memory";
    goto refuse;
  }
  if (used_cpu_copy)
    gst_mpp_conversion_stats_fallback (gst_mpp_conversion_stats_get
        (G_OBJECT (self)));

  gst_clear_buffer (&input_staging);
  gst_clear_buffer (&output_staging);
  return GST_FLOW_OK;

refuse:
  gst_clear_buffer (&input_staging);
  gst_clear_buffer (&output_staging);
  gst_rga_convert_not_negotiated (self, reason, FALSE);
  return failure_flow;
}

static void
gst_rga_convert_set_property (GObject * object, guint prop_id,
    const GValue * value, GParamSpec * pspec)
{
  GstRgaConvert *self = GST_RGA_CONVERT (object);
  gboolean reconfigure = FALSE;
  gboolean latency_changed = FALSE;

  if (prop_id == PROP_FIT) {
    GST_OBJECT_LOCK (self);
    if (GST_STATE (self) <= GST_STATE_READY &&
        GST_STATE_PENDING (self) <= GST_STATE_READY) {
      g_mutex_lock (&self->lock);
      reconfigure = self->fit != g_value_get_boolean (value);
      self->fit = g_value_get_boolean (value);
      g_mutex_unlock (&self->lock);
    }
    GST_OBJECT_UNLOCK (self);
    if (reconfigure)
      gst_base_transform_reconfigure_src (GST_BASE_TRANSFORM (self));
    return;
  }

  g_mutex_lock (&self->lock);
  switch (prop_id) {
    case PROP_INTERPOLATION:
      self->interpolation = g_value_get_enum (value);
      break;
    case PROP_ASYNC_DEPTH:
      latency_changed = self->async_depth != g_value_get_uint (value);
      self->async_depth = g_value_get_uint (value);
      if (self->async_depth &&
          !gst_mpp_rga_backend_supports_async (self->backend)) {
        GST_WARNING_OBJECT (self, "async-depth requires improcessOpt; keeping 0");
        self->async_depth = 0;
      }
      break;
    case PROP_ROTATION:
      self->rotation = g_value_get_enum (value);
      reconfigure = TRUE;
      break;
    case PROP_HFLIP:
      self->hflip = g_value_get_boolean (value);
      break;
    case PROP_VFLIP:
      self->vflip = g_value_get_boolean (value);
      break;
    case PROP_CORE_MASK:
      self->core_mask = g_value_get_flags (value);
      break;
    case PROP_PRIORITY:
      self->priority = g_value_get_int (value);
      break;
    case PROP_CROP_X:
      self->crop_x = g_value_get_uint (value);
      reconfigure = TRUE;
      break;
    case PROP_CROP_Y:
      self->crop_y = g_value_get_uint (value);
      reconfigure = TRUE;
      break;
    case PROP_CROP_W:
      self->crop_w = g_value_get_uint (value);
      reconfigure = TRUE;
      break;
    case PROP_CROP_H:
      self->crop_h = g_value_get_uint (value);
      reconfigure = TRUE;
      break;
    default:
      g_mutex_unlock (&self->lock);
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      return;
  }
  g_mutex_unlock (&self->lock);
  if (reconfigure)
    gst_base_transform_reconfigure_src (GST_BASE_TRANSFORM (self));
  if (latency_changed)
    gst_element_post_message (GST_ELEMENT (self),
        gst_message_new_latency (GST_OBJECT (self)));
}

static void
gst_rga_convert_get_property (GObject * object, guint prop_id, GValue * value,
    GParamSpec * pspec)
{
  GstRgaConvert *self = GST_RGA_CONVERT (object);

  if (prop_id == PROP_CONVERSION_FALLBACK_FRAMES ||
      prop_id == PROP_CONVERSION_DROPPED_FRAMES ||
      prop_id == PROP_LAYOUT_REJECTIONS || prop_id == PROP_CSC_FALLBACK_FRAMES) {
    GstMppConversionStatsSnapshot stats;

    gst_mpp_conversion_stats_snapshot (gst_mpp_conversion_stats_get (object),
        &stats);
    if (prop_id == PROP_CONVERSION_FALLBACK_FRAMES)
      g_value_set_uint64 (value, stats.fallback_frames);
    else if (prop_id == PROP_CONVERSION_DROPPED_FRAMES)
      g_value_set_uint64 (value, stats.dropped_frames);
    else if (prop_id == PROP_CSC_FALLBACK_FRAMES)
      g_value_set_uint64 (value, stats.csc_fallback_frames);
    else
      g_value_set_uint64 (value, stats.layout_rejections);
    return;
  }

  g_mutex_lock (&self->lock);
  switch (prop_id) {
    case PROP_FIT:
      g_value_set_boolean (value, self->fit);
      break;
    case PROP_ASYNC_DEPTH:
      g_value_set_uint (value, self->async_depth);
      break;
    case PROP_INTERPOLATION:
      g_value_set_enum (value, self->interpolation);
      break;
    case PROP_ROTATION:
      g_value_set_enum (value, self->rotation);
      break;
    case PROP_HFLIP:
      g_value_set_boolean (value, self->hflip);
      break;
    case PROP_VFLIP:
      g_value_set_boolean (value, self->vflip);
      break;
    case PROP_CORE_MASK:
      g_value_set_flags (value, self->core_mask);
      break;
    case PROP_PRIORITY:
      g_value_set_int (value, self->priority);
      break;
    case PROP_CROP_X:
      g_value_set_uint (value, self->crop_x);
      break;
    case PROP_CROP_Y:
      g_value_set_uint (value, self->crop_y);
      break;
    case PROP_CROP_W:
      g_value_set_uint (value, self->crop_w);
      break;
    case PROP_CROP_H:
      g_value_set_uint (value, self->crop_h);
      break;
    default:
      g_mutex_unlock (&self->lock);
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      return;
  }
  g_mutex_unlock (&self->lock);
}

static GstStateChangeReturn
gst_rga_convert_change_state (GstElement * element,
    GstStateChange transition)
{
  GstRgaConvert *self = GST_RGA_CONVERT (element);
  GstMppRgaBackend *backend;

  if (transition == GST_STATE_CHANGE_NULL_TO_READY) {
    g_mutex_lock (&self->lock);
    backend = self->backend;
    g_mutex_unlock (&self->lock);
    if (!gst_mpp_rga_backend_init (backend)) {
      GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
          ("rgaconvert cannot enter READY: trial-verified RGA backend unavailable"),
          ("/dev/rga did not pass the driver-version probe"));
      return GST_STATE_CHANGE_FAILURE;
    }
  } else if (transition == GST_STATE_CHANGE_PAUSED_TO_READY) {
    gst_rga_convert_drain_pending (self, FALSE);
  } else if (transition == GST_STATE_CHANGE_READY_TO_NULL) {
    GstMppConversionStatsSnapshot stats;

    gst_rga_convert_drain_pending (self, FALSE);

    gst_mpp_conversion_stats_snapshot (gst_mpp_conversion_stats_get
        (G_OBJECT (self)), &stats);
    GST_DEBUG_OBJECT (self,
        "conversion summary: fallback=%" G_GUINT64_FORMAT " dropped=%"
        G_GUINT64_FORMAT " layout-rejections=%" G_GUINT64_FORMAT,
        stats.fallback_frames, stats.dropped_frames, stats.layout_rejections);
  }
  return GST_ELEMENT_CLASS (parent_class)->change_state (element, transition);
}

static void
gst_rga_convert_dispose (GObject * object)
{
  gst_rga_convert_stop (GST_BASE_TRANSFORM (object));
  G_OBJECT_CLASS (parent_class)->dispose (object);
}

static void
gst_rga_convert_finalize (GObject * object)
{
  GstRgaConvert *self = GST_RGA_CONVERT (object);

  gst_rga_convert_stop (GST_BASE_TRANSFORM (self));
  gst_clear_object (&self->allocator);
  g_mutex_clear (&self->lock);
  G_OBJECT_CLASS (parent_class)->finalize (object);
}

void
gst_rga_convert_set_backend_for_test (GstRgaConvert * self,
    GstMppRgaBackend * backend)
{
  g_return_if_fail (GST_IS_RGA_CONVERT (self));
  g_return_if_fail (backend != NULL);
  gst_rga_convert_stop (GST_BASE_TRANSFORM (self));
  g_mutex_lock (&self->lock);
  self->backend = backend;
  self->flushing = FALSE;
  g_mutex_unlock (&self->lock);
}

void
gst_rga_convert_set_allocator_for_test (GstRgaConvert * self,
    GstAllocator * allocator)
{
  g_return_if_fail (GST_IS_RGA_CONVERT (self));
  g_return_if_fail (allocator == NULL || GST_IS_DMABUF_ALLOCATOR (allocator));
  g_mutex_lock (&self->lock);
  gst_object_replace ((GstObject **) & self->allocator,
      (GstObject *) allocator);
  g_mutex_unlock (&self->lock);
}

static void
gst_rga_convert_init (GstRgaConvert * self)
{
  g_mutex_init (&self->lock);
  gst_video_info_init (&self->in_info);
  gst_video_info_init (&self->out_info);
  self->backend = gst_mpp_rga_backend_get_default ();
  self->rotation = GST_RGA_ROTATION_0;
  self->core_mask = GST_RGA_CORE_AUTO;
  self->async_depth = 0;
  self->handle_cache_enabled =
      g_strcmp0 (g_getenv ("GST_MPP_RGA_HANDLE_CACHE"), "1") == 0;
  g_queue_init (&self->imports);
  gst_mpp_conversion_stats_attach (G_OBJECT (self));
  gst_base_transform_set_in_place (GST_BASE_TRANSFORM (self), FALSE);
  gst_base_transform_set_passthrough (GST_BASE_TRANSFORM (self), FALSE);
  gst_base_transform_set_qos_enabled (GST_BASE_TRANSFORM (self), TRUE);
}

static void
gst_rga_convert_class_init (GstRgaConvertClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  GstBaseTransformClass *transform_class = GST_BASE_TRANSFORM_CLASS (klass);

  GST_DEBUG_CATEGORY_INIT (rga_convert_debug, "rgaconvert", 0,
      "Rockchip RGA video converter");
  gobject_class->set_property = GST_DEBUG_FUNCPTR
      (gst_rga_convert_set_property);
  gobject_class->get_property = GST_DEBUG_FUNCPTR
      (gst_rga_convert_get_property);
  gobject_class->finalize = GST_DEBUG_FUNCPTR (gst_rga_convert_finalize);
  gobject_class->dispose = GST_DEBUG_FUNCPTR (gst_rga_convert_dispose);
  element_class->change_state = GST_DEBUG_FUNCPTR
      (gst_rga_convert_change_state);

  g_object_class_install_property (gobject_class, PROP_FIT,
      g_param_spec_boolean ("fit", "Fit", "Preserve display aspect ratio "
          "inside a square-pixel NV12 or BGRA frame", FALSE,
          G_PARAM_READWRITE | GST_PARAM_MUTABLE_READY | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_INTERPOLATION,
      g_param_spec_enum ("interpolation", "Interpolation",
          "RGA scaling interpolation (older runtimes use the library default)",
          gst_rga_interpolation_get_type (), IM_INTERP_DEFAULT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_ASYNC_DEPTH,
      g_param_spec_uint ("async-depth", "Async depth",
          "Depth-1 IM_ASYNC pipelining: 0 submits synchronously, 1 holds one "
          "frame so the next is submitted while it completes, adding one "
          "frame of latency. Ignored when the librga runtime resolves no "
          "improcessOpt or when debug CPU staging is in use",
          0, GST_RGA_CONVERT_ASYNC_DEPTH_MAX, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (gobject_class, PROP_CSC_FALLBACK_FRAMES,
      g_param_spec_uint64 ("csc-fallback-frames", "CSC fallback frames",
          "Frames submitted with an unexpressible CSC using the library default",
          0, G_MAXUINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_ROTATION,
      g_param_spec_enum ("rotation", "Rotation",
          "Clockwise rotation applied by RGA", GST_TYPE_RGA_ROTATION,
          GST_RGA_ROTATION_0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_HFLIP,
      g_param_spec_boolean ("hflip", "Horizontal flip",
          "Flip the output horizontally", FALSE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_VFLIP,
      g_param_spec_boolean ("vflip", "Vertical flip",
          "Flip the output vertically", FALSE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_CORE_MASK,
      g_param_spec_flags ("core-mask", "Core mask",
          "RGA3_CORE0, RGA3_CORE1, RGA2, or AUTO scheduler selection",
          GST_TYPE_RGA_CORE_MASK, GST_RGA_CORE_AUTO,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_PRIORITY,
      g_param_spec_int ("priority", "Priority", "RGA task priority", 0, 6, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_CROP_X,
      g_param_spec_uint ("crop-x", "Crop X", "Input crop left edge", 0,
          G_MAXUINT, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_CROP_Y,
      g_param_spec_uint ("crop-y", "Crop Y", "Input crop top edge", 0,
          G_MAXUINT, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_CROP_W,
      g_param_spec_uint ("crop-w", "Crop width",
          "Input crop width (zero uses the remaining width)", 0, G_MAXUINT, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_CROP_H,
      g_param_spec_uint ("crop-h", "Crop height",
          "Input crop height (zero uses the remaining height)", 0, G_MAXUINT,
          0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class,
      PROP_CONVERSION_FALLBACK_FRAMES,
      g_param_spec_uint64 ("conversion-fallback-frames",
          "Conversion fallback frames",
          "Frames using the debug CPU-copy staging path", 0, G_MAXUINT64, 0,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class,
      PROP_CONVERSION_DROPPED_FRAMES,
      g_param_spec_uint64 ("conversion-dropped-frames",
          "Conversion dropped frames",
          "Frames dropped because no 2D converter was available", 0,
          G_MAXUINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_LAYOUT_REJECTIONS,
      g_param_spec_uint64 ("layout-rejections", "Layout rejections",
          "Frames rejected for an unsupported conversion layout", 0,
          G_MAXUINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  gst_element_class_set_static_metadata (element_class,
      "Rockchip RGA video converter", "Filter/Converter/Video/Hardware",
      "Scale, crop, convert, rotate, and flip DMA-BUF video with librga im2d",
      "CERALIVE <contact@ceralive.tv>");
  gst_element_class_add_static_pad_template (element_class, &sink_template);
  gst_element_class_add_static_pad_template (element_class, &src_template);

  transform_class->passthrough_on_same_caps = FALSE;
  transform_class->transform_caps = GST_DEBUG_FUNCPTR
      (gst_rga_convert_transform_caps);
  transform_class->fixate_caps = GST_DEBUG_FUNCPTR
      (gst_rga_convert_fixate_caps);
  transform_class->set_caps = GST_DEBUG_FUNCPTR (gst_rga_convert_set_caps);
  transform_class->get_unit_size = GST_DEBUG_FUNCPTR
      (gst_rga_convert_get_unit_size);
  transform_class->propose_allocation = GST_DEBUG_FUNCPTR
      (gst_rga_convert_propose_allocation);
  transform_class->decide_allocation = GST_DEBUG_FUNCPTR
      (gst_rga_convert_decide_allocation);
  transform_class->transform_meta = GST_DEBUG_FUNCPTR
      (gst_rga_convert_transform_meta);
  transform_class->transform = GST_DEBUG_FUNCPTR (gst_rga_convert_transform);
  transform_class->generate_output = GST_DEBUG_FUNCPTR
      (gst_rga_convert_generate_output);
  transform_class->sink_event = GST_DEBUG_FUNCPTR
      (gst_rga_convert_sink_event);
  transform_class->submit_input_buffer = GST_DEBUG_FUNCPTR
      (gst_rga_convert_submit_input_buffer);
  transform_class->start = GST_DEBUG_FUNCPTR (gst_rga_convert_start);
  transform_class->stop = GST_DEBUG_FUNCPTR (gst_rga_convert_stop);
  transform_class->query = GST_DEBUG_FUNCPTR (gst_rga_convert_query);
}
