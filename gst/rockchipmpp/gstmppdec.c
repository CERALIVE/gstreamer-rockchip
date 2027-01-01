/*
 * Copyright 2018 Rockchip Electronics Co., Ltd
 *     Author: Randy Li <randy.li@rock-chips.com>
 *
 * Copyright 2021 Rockchip Electronics Co., Ltd
 *     Author: Jeffy Chen <jeffy.chen@rock-chips.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public
 * License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 *
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "gstmppallocator.h"
#include "gstmppdec.h"

#if GST_CHECK_VERSION(1, 24, 0)
#include <gst/video/video-info-dma.h>
#endif

#define GST_CAT_DEFAULT mpp_dec_debug
GST_DEBUG_CATEGORY (GST_CAT_DEFAULT);

#define parent_class gst_mpp_dec_parent_class
typedef struct
{
  guint decoder_errors;
  guint discards;
  guint missing_buffers;
  guint unmatched_timestamps;
} GstMppDecPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE (GstMppDec, gst_mpp_dec,
    GST_TYPE_VIDEO_DECODER);

#define GST_MPP_DEC_GET_CLASS(obj) (G_TYPE_INSTANCE_GET_CLASS ((obj), \
    GST_TYPE_MPP_DEC, GstMppDecClass))

#define MPP_OUTPUT_TIMEOUT_MS 200       /* Block timeout for MPP output queue */
#define MPP_INPUT_TIMEOUT_MS 10 /* Block timeout for MPP input queue */

/* Safety cap on the GstVideoDecoder pending-frame list. Under normal
 * operation each decoded MPP output consumes exactly one pending input frame,
 * so the list stays small. If some inputs never get a matching output (orphans)
 * the list can still creep; past this bound we release the oldest so the
 * per-output gst_video_decoder_get_frames() walk cannot degrade to O(N^2). */
#define GST_MPP_DEC_MAX_PENDING_FRAMES 64

#define GST_MPP_DEC_NAL_LENGTH_DISABLED G_MAXUINT

#define MPP_TO_GST_PTS(pts) ((pts) * GST_MSECOND)

#define GST_MPP_DEC_TASK_STARTED(decoder) \
    (gst_pad_get_task_state ((decoder)->srcpad) == GST_TASK_STARTED)

#define GST_MPP_DEC_MUTEX(decoder) (&GST_MPP_DEC (decoder)->mutex)

#define GST_MPP_DEC_LOCK(decoder) \
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder); \
  g_mutex_lock (GST_MPP_DEC_MUTEX (decoder)); \
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);

#define GST_MPP_DEC_UNLOCK(decoder) \
  g_mutex_unlock (GST_MPP_DEC_MUTEX (decoder));

#define DEFAULT_PROP_ROTATION 0
#define DEFAULT_PROP_WIDTH 0    /* Original */
#define DEFAULT_PROP_HEIGHT 0   /* Original */

static gboolean DEFAULT_PROP_IGNORE_ERROR = TRUE;
static gboolean DEFAULT_PROP_FAST_MODE = TRUE;
static gboolean DEFAULT_PROP_DMA_FEATURE = FALSE;

enum
{
  PROP_0,
  PROP_ROTATION,
  PROP_WIDTH,
  PROP_HEIGHT,
  PROP_CROP_RECTANGLE,
  PROP_IGNORE_ERROR,
  PROP_FAST_MODE,
  PROP_DMA_FEATURE,
  PROP_CONVERSION_FALLBACK_FRAMES,
  PROP_CONVERSION_DROPPED_FRAMES,
  PROP_LAYOUT_REJECTIONS,
  PROP_CSC_FALLBACK_FRAMES,
  PROP_LAST,
};

static void
gst_mpp_dec_set_property (GObject * object,
    guint prop_id, const GValue * value, GParamSpec * pspec)
{
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (object);
  GstMppDec *self = GST_MPP_DEC (decoder);

  switch (prop_id) {
    case PROP_ROTATION:{
      if (self->input_state)
        GST_WARNING_OBJECT (decoder, "unable to change rotation");
      else
        self->rotation = g_value_get_enum (value);
      break;
    }

    case PROP_WIDTH:{
      if (self->input_state)
        GST_WARNING_OBJECT (decoder, "unable to change width");
      else
        self->width = g_value_get_uint (value);
      break;
    }
    case PROP_HEIGHT:{
      if (self->input_state)
        GST_WARNING_OBJECT (decoder, "unable to change height");
      else
        self->height = g_value_get_uint (value);
      break;
    }
    case PROP_CROP_RECTANGLE:{
      const GValue *v;
      gint rect[4], i;

      if (gst_value_array_get_size (value) != 4) {
        GST_WARNING_OBJECT (decoder, "too less values for crop-rectangle");
        break;
      }

      for (i = 0; i < 4; i++) {
        v = gst_value_array_get_value (value, i);
        if (!G_VALUE_HOLDS_INT (v)) {
          GST_WARNING_OBJECT (decoder, "crop-rectangle needs int values");
          break;
        }

        rect[i] = g_value_get_int (v);
      }

      self->crop_x = rect[0];
      self->crop_y = rect[1];
      self->crop_w = rect[2];
      self->crop_h = rect[3];

      break;
    }
    case PROP_IGNORE_ERROR:{
      if (self->input_state)
        GST_WARNING_OBJECT (decoder, "unable to change error mode");
      else
        self->ignore_error = g_value_get_boolean (value);
      break;
    }
    case PROP_FAST_MODE:{
      if (self->input_state)
        GST_WARNING_OBJECT (decoder, "unable to change fast mode");
      else
        self->fast_mode = g_value_get_boolean (value);
      break;
    }
    case PROP_DMA_FEATURE:{
      self->dma_feature = g_value_get_boolean (value);
      break;
    }
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
  }
}

static void
gst_mpp_dec_get_property (GObject * object,
    guint prop_id, GValue * value, GParamSpec * pspec)
{
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (object);
  GstMppDec *self = GST_MPP_DEC (decoder);

  switch (prop_id) {
    case PROP_ROTATION:
      g_value_set_enum (value, self->rotation);
      break;
    case PROP_WIDTH:
      g_value_set_uint (value, self->width);
      break;
    case PROP_HEIGHT:
      g_value_set_uint (value, self->height);
      break;
    case PROP_IGNORE_ERROR:
      g_value_set_boolean (value, self->ignore_error);
      break;
    case PROP_FAST_MODE:
      g_value_set_boolean (value, self->fast_mode);
      break;
    case PROP_DMA_FEATURE:
      g_value_set_boolean (value, self->dma_feature);
      break;
    case PROP_CONVERSION_FALLBACK_FRAMES:
    case PROP_CONVERSION_DROPPED_FRAMES:
    case PROP_CSC_FALLBACK_FRAMES:
    case PROP_LAYOUT_REJECTIONS:{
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
      break;
    }
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      return;
  }
}

static gboolean
gst_mpp_dec_sink_event (GstVideoDecoder * decoder, GstEvent * event)
{
  GstMppDec *self = GST_MPP_DEC (decoder);

  /* FLUSH_STOP is serialized behind the very packet we need to cancel. */
  if (GST_EVENT_TYPE (event) == GST_EVENT_FLUSH_START)
    g_atomic_int_inc (&self->reset_generation);
  return GST_VIDEO_DECODER_CLASS (parent_class)->sink_event (decoder, event);
}

/* The pad marks FLUSH_START before sink_event increments reset_generation.
 * Check it after taking the snapshot to catch a flush already in progress. */
gboolean
gst_mpp_dec_sink_flushing (GstVideoDecoder * decoder)
{
  GstPad *pad = GST_VIDEO_DECODER_SINK_PAD (decoder);
  gboolean flushing;

  GST_OBJECT_LOCK (pad);
  flushing = GST_PAD_IS_FLUSHING (pad);
  GST_OBJECT_UNLOCK (pad);
  return flushing;
}

/* Ends the output task on a hard MPP error, unless a flush or stop explains it.
 * The generation is the one read before the failed call. */
void
gst_mpp_dec_output_failed (GstVideoDecoder * decoder, gint generation,
    MPP_RET ret)
{
  GstMppDec *self = GST_MPP_DEC (decoder);

  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  if (generation == g_atomic_int_get (&self->reset_generation) &&
      !gst_mpp_dec_sink_flushing (decoder) &&
      (!g_atomic_int_get (&self->flushing) || self->draining)) {
    if (self->task_ret == GST_FLOW_OK && !self->drain_error_posted)
      GST_ELEMENT_ERROR (self, STREAM, DECODE,
          ("Failed to get decoder output"), ("MPP result %d", ret));
    self->task_ret = GST_FLOW_ERROR;
    gst_pad_pause_task (decoder->srcpad);
  }
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
}

static gboolean
gst_mpp_dec_stalled (GstMppDec * self, gint * previous, gint64 * since)
{
  gint64 now = g_get_monotonic_time ();
  gint current = g_atomic_int_get (&self->output_generation);

  /* Also notice a downstream push that began and ended between retries. */
  if ((current & 1) || current != *previous || !*since) {
    *previous = current;
    *since = now;
  }
  return now - *since >= 2 * G_USEC_PER_SEC;
}

gboolean
gst_mpp_dec_drain_stalled (GstMppDec * self)
{
  /* Accepting the EOS packet is not progress on the output side. */
  return gst_mpp_dec_stalled (self, &self->drain_output_generation,
      &self->drain_since);
}

/* Tells the application that the drain failed. Call it before MPP reset, which
 * may never return on a stuck decoder. After a flush, or once the output task
 * has ended by itself, there is no decoder failure to report. */
GstFlowReturn
gst_mpp_dec_drain_failed (GstVideoDecoder * decoder, const gchar * reason)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstFlowReturn result = GST_FLOW_OK;

  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  if (self->drain_generation != g_atomic_int_get (&self->reset_generation) ||
      gst_mpp_dec_sink_flushing (decoder)) {
    result = GST_FLOW_FLUSHING;
  } else if (self->task_ret == GST_FLOW_OK) {
    self->drain_error_posted = TRUE;
    GST_ELEMENT_ERROR (self, STREAM, DECODE,
        ("Decoder could not finish its remaining pictures"), ("%s", reason));
    result = GST_FLOW_ERROR;
  }
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  return result;
}

static GstFlowReturn
gst_mpp_dec_stop_task (GstVideoDecoder * decoder, gboolean drain)
{
  GstMppDecClass *klass = GST_MPP_DEC_GET_CLASS (decoder);
  GstFlowReturn shutdown_result = GST_FLOW_OK;
  GstMppDec *self = GST_MPP_DEC (decoder);

  if (!GST_MPP_DEC_TASK_STARTED (decoder))
    return shutdown_result;

  self->drain_generation = g_atomic_int_get (&self->reset_generation);
  self->drain_since = 0;
  if (drain && gst_mpp_dec_sink_flushing (decoder)) {
    drain = FALSE;
    shutdown_result = GST_FLOW_FLUSHING;
  }
  GST_DEBUG_OBJECT (decoder, "stopping decoding thread");

  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  if (klass->shutdown && klass->shutdown (decoder, drain, &shutdown_result)) {
    /* Flush may remove the marker without ever signalling this task. */
    GstTask *task = decoder->srcpad->task;
    gboolean stalled = FALSE;

    if (task) {
      GST_OBJECT_LOCK (task);
      while (GST_TASK_STATE (task) == GST_TASK_STARTED) {
        if (self->drain_generation !=
            g_atomic_int_get (&self->reset_generation)) {
          shutdown_result = GST_FLOW_FLUSHING;
          break;
        }
        stalled = gst_mpp_dec_drain_stalled (self);
        if (stalled)
          break;
        g_cond_wait_until (GST_TASK_GET_COND (task), GST_OBJECT_GET_LOCK (task),
            g_get_monotonic_time () + 10000);
      }
      GST_OBJECT_UNLOCK (task);
    }
    /* The output task takes the task lock inside the stream lock. */
    if (stalled)
      shutdown_result = gst_mpp_dec_drain_failed (decoder,
          "no output for two seconds");
  }

  gst_pad_stop_task (decoder->srcpad);
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  return shutdown_result;
}

static GstFlowReturn
gst_mpp_dec_flush_ready_frames (GstVideoDecoder * decoder, gboolean finish)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstFlowReturn result = GST_FLOW_OK;
  GstVideoCodecFrame *frame;

  if (!self->ready_frames)
    return result;

  while ((frame = g_queue_pop_head (self->ready_frames))) {
    if (finish) {
      GstFlowReturn finish_result =
          gst_video_decoder_finish_frame (decoder, frame);

      if (result == GST_FLOW_OK && finish_result != GST_FLOW_OK)
        result = finish_result;
    } else {
      gst_video_decoder_release_frame (decoder, frame);
    }
  }

  g_queue_free (self->ready_frames);
  self->ready_frames = NULL;
  return result;
}

static GstFlowReturn
gst_mpp_dec_reset (GstVideoDecoder * decoder, gboolean drain, gboolean final)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstFlowReturn shutdown_result;
  GstFlowReturn result;
  GstFlowReturn ready_result;
  GList *frames;
  GList *frame_list;

  if (!drain) {
    g_atomic_int_inc (&self->reset_generation);
    self->mpi->reset (self->mpp_ctx);
  }

  GST_MPP_DEC_LOCK (decoder);

  GST_DEBUG_OBJECT (self, "resetting");

  g_atomic_int_set (&self->flushing, TRUE);
  self->draining = drain;

  shutdown_result = gst_mpp_dec_stop_task (decoder, drain);
  if (GST_MPP_DEC_GET_CLASS (decoder)->retire_output)
    GST_MPP_DEC_GET_CLASS (decoder)->retire_output (decoder);

  result = self->task_ret == GST_FLOW_EOS ? GST_FLOW_OK : self->task_ret;
  if (shutdown_result != GST_FLOW_OK)
    result = shutdown_result;
  g_atomic_int_set (&self->flushing, final);
  self->draining = FALSE;

  if (self->mpp_frame) {
    mpp_frame_deinit (&self->mpp_frame);
    self->mpp_frame = NULL;
  }

  if (drain)
    self->mpi->reset (self->mpp_ctx);
  self->task_ret = GST_FLOW_OK;
  self->drain_error_posted = FALSE;
  self->decoded_frames = 0;

  ready_result = gst_mpp_dec_flush_ready_frames (decoder,
      drain && result != GST_FLOW_FLUSHING);
  if (result == GST_FLOW_OK && ready_result != GST_FLOW_OK)
    result = ready_result;

  /* Clear pending input frames */
  frames = gst_video_decoder_get_frames (decoder);
  frame_list = frames;
  for (; frames; frames = frames->next) {
    GstVideoCodecFrame *f = frames->data;
    gst_video_decoder_release_frame (decoder, f);
  }
  g_list_free (frame_list);

  GST_MPP_DEC_UNLOCK (decoder);
  return result;
}

static gboolean
gst_mpp_dec_start (GstVideoDecoder * decoder)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstMppDecPrivate *drops = gst_mpp_dec_get_instance_private (self);

  GST_DEBUG_OBJECT (self, "starting");

  memset (drops, 0, sizeof (*drops));
  gst_video_info_init (&self->info);

  if (mpp_create (&self->mpp_ctx, &self->mpi))
    return FALSE;

  self->interlace_mode = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;
  self->mpp_type = MPP_VIDEO_CodingUnused;
  self->seen_valid_pts = FALSE;
  self->convert = FALSE;
  self->mpp_frame = NULL;

  self->input_state = NULL;

  self->task_ret = GST_FLOW_OK;
  self->decoded_frames = 0;
  g_atomic_int_set (&self->flushing, FALSE);
  g_atomic_int_set (&self->reset_generation, 0);

  /* Prefer using MPP PTS */
  self->use_mpp_pts = TRUE;
  self->mpp_delta_pts = 0;
  self->nal_length_size = GST_MPP_DEC_NAL_LENGTH_DISABLED;

  g_mutex_init (&self->mutex);

  GST_DEBUG_OBJECT (self, "started");

  return TRUE;
}

static gboolean
gst_mpp_dec_clear_allocator (GstVideoDecoder * decoder)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  if (self->allocator) {
    if (self->mpi->control (self->mpp_ctx, MPP_DEC_SET_EXT_BUF_GROUP, NULL)) {
      GST_ERROR_OBJECT (self, "failed to detach decoder buffer group");
      return FALSE;
    }
    gst_mpp_allocator_set_cacheable (self->allocator, FALSE);
    gst_clear_object (&self->allocator);
  }
  return TRUE;
}

static gboolean
gst_mpp_dec_stop (GstVideoDecoder * decoder)
{
  GstMppDec *self = GST_MPP_DEC (decoder);

  GST_DEBUG_OBJECT (self, "stopping");

  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  gst_mpp_dec_reset (decoder, FALSE, TRUE);
  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);

  g_mutex_clear (&self->mutex);

  if (self->input_state) {
    gst_video_codec_state_unref (self->input_state);
    self->input_state = NULL;
  }

  gst_mpp_dec_clear_allocator (decoder);

  if (self->mpp_frame) {
    mpp_frame_deinit (&self->mpp_frame);
    self->mpp_frame = NULL;
  }

  mpp_destroy (self->mpp_ctx);
  /* A refused detach keeps the group alive until context destruction. */
  gst_clear_object (&self->allocator);

  if (self->last_frame) {
    gst_video_codec_frame_unref (self->last_frame);
    self->last_frame = NULL;
  }

  GST_DEBUG_OBJECT (self, "stopped");

  return TRUE;
}

static gboolean
gst_mpp_dec_flush (GstVideoDecoder * decoder)
{
  GST_DEBUG_OBJECT (decoder, "flushing");
  gst_mpp_dec_reset (decoder, FALSE, FALSE);
  return TRUE;
}

static GstFlowReturn
gst_mpp_dec_drain (GstVideoDecoder * decoder)
{
  GST_DEBUG_OBJECT (decoder, "draining");
  return gst_mpp_dec_reset (decoder, TRUE, FALSE);
}

static GstFlowReturn
gst_mpp_dec_finish (GstVideoDecoder * decoder)
{
  GstFlowReturn ret;

  GST_DEBUG_OBJECT (decoder, "finishing");
  ret = gst_mpp_dec_reset (decoder, TRUE, FALSE);

  /* No need to caching buffers after finished */
  if (!gst_mpp_dec_clear_allocator (decoder) && ret == GST_FLOW_OK)
    ret = GST_FLOW_ERROR;

  return ret;
}

static guint
gst_mpp_dec_codec_data_nal_length_size (GstMppDec * self,
    GstVideoCodecState * state)
{
  GstMapInfo map = GST_MAP_INFO_INIT;
  guint offset;
  guint length_size = GST_MPP_DEC_NAL_LENGTH_DISABLED;

  if (!state->codec_data)
    return length_size;

  offset = self->mpp_type == MPP_VIDEO_CodingAVC ? 4 : 21;
  if (!gst_buffer_map (state->codec_data, &map, GST_MAP_READ))
    return length_size;

  if (map.size > offset && map.data[0] == 1) {
    length_size = (map.data[offset] & 0x03) + 1;
    if (length_size == 3)
      length_size = GST_MPP_DEC_NAL_LENGTH_DISABLED;
  }

  gst_buffer_unmap (state->codec_data, &map);
  return length_size;
}

static void
gst_mpp_dec_configure_nal_format (GstMppDec * self, GstVideoCodecState * state)
{
  const GstStructure *structure = gst_caps_get_structure (state->caps, 0);
  const gchar *stream_format = gst_structure_get_string (structure,
      "stream-format");

  self->nal_length_size = GST_MPP_DEC_NAL_LENGTH_DISABLED;
  if (self->mpp_type != MPP_VIDEO_CodingAVC &&
      self->mpp_type != MPP_VIDEO_CodingHEVC)
    return;

  if (g_strcmp0 (stream_format, "byte-stream") == 0) {
    self->nal_length_size = 0;
  } else if ((self->mpp_type == MPP_VIDEO_CodingAVC &&
          (g_strcmp0 (stream_format, "avc") == 0 ||
              g_strcmp0 (stream_format, "avc3") == 0)) ||
      (self->mpp_type == MPP_VIDEO_CodingHEVC &&
          (g_strcmp0 (stream_format, "hvc1") == 0 ||
              g_strcmp0 (stream_format, "hev1") == 0))) {
    self->nal_length_size = gst_mpp_dec_codec_data_nal_length_size (self,
        state);
  }
}

static gboolean
gst_mpp_dec_nal_is_parameter_set (GstMppDec * self, const guint8 * data,
    gsize size)
{
  guint type;

  if (self->mpp_type == MPP_VIDEO_CodingAVC) {
    if (size < 2 || data[0] & 0x80)
      return FALSE;
    type = data[0] & 0x1f;
    return type == 7 || type == 8;
  }

  if (self->mpp_type == MPP_VIDEO_CodingHEVC) {
    if (size < 3 || data[0] & 0x80 || !(data[1] & 0x07))
      return FALSE;
    type = (data[0] >> 1) & 0x3f;
    return type >= 32 && type <= 34;
  }

  return FALSE;
}

static gboolean
gst_mpp_dec_find_start_code (const guint8 * data, gsize size, gsize from,
    gsize * prefix, gsize * nal)
{
  gsize i;

  for (i = from; i + 3 <= size; i++) {
    if (data[i] || data[i + 1])
      continue;
    if (data[i + 2] == 1) {
      *prefix = i;
      *nal = i + 3;
      return TRUE;
    }
    if (i + 4 <= size && !data[i + 2] && data[i + 3] == 1) {
      *prefix = i;
      *nal = i + 4;
      return TRUE;
    }
  }

  return FALSE;
}

static gboolean
gst_mpp_dec_annex_b_is_parameter_set_au (GstMppDec * self,
    const guint8 * data, gsize size)
{
  gsize prefix, nal_start, next_prefix, next_nal;
  gsize i;
  gboolean found = FALSE;

  if (!gst_mpp_dec_find_start_code (data, size, 0, &prefix, &nal_start))
    return FALSE;
  for (i = 0; i < prefix; i++) {
    if (data[i])
      return FALSE;
  }

  while (nal_start < size) {
    gboolean have_next = gst_mpp_dec_find_start_code (data, size, nal_start,
        &next_prefix, &next_nal);
    gsize nal_end = have_next ? next_prefix : size;

    while (nal_end > nal_start && !data[nal_end - 1])
      nal_end--;
    if (nal_end <= nal_start ||
        !gst_mpp_dec_nal_is_parameter_set (self, data + nal_start,
            nal_end - nal_start))
      return FALSE;

    found = TRUE;
    if (!have_next)
      break;
    if (next_nal >= size)
      return FALSE;
    nal_start = next_nal;
  }

  return found;
}

static gboolean
gst_mpp_dec_length_prefixed_is_parameter_set_au (GstMppDec * self,
    const guint8 * data, gsize size)
{
  guint length_size = self->nal_length_size;
  gsize offset = 0;
  gboolean found = FALSE;

  while (offset < size) {
    guint32 nal_size = 0;
    guint i;

    if (size - offset < length_size)
      return FALSE;
    for (i = 0; i < length_size; i++)
      nal_size = (nal_size << 8) | data[offset + i];
    offset += length_size;

    if (!nal_size || nal_size > size - offset ||
        !gst_mpp_dec_nal_is_parameter_set (self, data + offset, nal_size))
      return FALSE;
    found = TRUE;
    offset += nal_size;
  }

  return found;
}

static gboolean
gst_mpp_dec_is_parameter_set_au (GstMppDec * self, const guint8 * data,
    gsize size)
{
  if (!data || !size ||
      self->nal_length_size == GST_MPP_DEC_NAL_LENGTH_DISABLED)
    return FALSE;
  if (!self->nal_length_size)
    return gst_mpp_dec_annex_b_is_parameter_set_au (self, data, size);
  return gst_mpp_dec_length_prefixed_is_parameter_set_au (self, data, size);
}

static gboolean
gst_mpp_dec_set_format (GstVideoDecoder * decoder, GstVideoCodecState * state)
{
  GstMppDec *self = GST_MPP_DEC (decoder);

  GST_DEBUG_OBJECT (self, "setting format: %" GST_PTR_FORMAT, state->caps);

  /* The MPP m2vd's PTS is buggy */
  if (self->mpp_type == MPP_VIDEO_CodingMPEG2)
    self->use_mpp_pts = FALSE;

  if (self->input_state) {
    if (gst_caps_is_strictly_equal (self->input_state->caps, state->caps))
      return TRUE;

    if (gst_mpp_dec_reset (decoder, TRUE, FALSE) != GST_FLOW_OK)
      return FALSE;

    /* Clear cached buffers when format info changed */
    if (!gst_mpp_dec_clear_allocator (decoder))
      return FALSE;

    gst_video_codec_state_unref (self->input_state);
    self->input_state = NULL;
  } else {
    /* NOTE: MPP fast mode must be applied before mpp_init() */
    self->mpi->control (self->mpp_ctx, MPP_DEC_SET_PARSER_FAST_MODE,
        &self->fast_mode);

    if (mpp_init (self->mpp_ctx, MPP_CTX_DEC, self->mpp_type)) {
      GST_ERROR_OBJECT (self, "failed to init mpp ctx");
      return FALSE;
    }
  }

  if (self->ignore_error)
    self->mpi->control (self->mpp_ctx, MPP_DEC_SET_DISABLE_ERROR, NULL);

  gst_mpp_dec_configure_nal_format (self, state);
  self->input_state = gst_video_codec_state_ref (state);
  return TRUE;
}

/* The GStreamer parsers leave the range out of a label unless the stream also
 * names its matrix, transfer and primaries. MPP reads the range on its own. */
static void
gst_mpp_dec_fill_color_range (GstVideoInfo * info, MppFrame mframe)
{
  GstVideoColorimetry *color = &GST_VIDEO_INFO_COLORIMETRY (info);
  MppFrameColorRange range = mpp_frame_get_color_range (mframe);

  if (!GST_VIDEO_INFO_IS_YUV (info) ||
      color->range != GST_VIDEO_COLOR_RANGE_UNKNOWN)
    return;

  if (range == MPP_FRAME_RANGE_JPEG) {
    /* A label without a matrix is discarded downstream and read as limited
     * range, so name the matrix such a label already stands for. */
    if (color->matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN) {
      GstVideoInfo defaults;

      gst_video_info_set_format (&defaults, GST_VIDEO_INFO_FORMAT (info),
          GST_VIDEO_INFO_WIDTH (info), GST_VIDEO_INFO_HEIGHT (info));
      color->matrix = GST_VIDEO_INFO_COLORIMETRY (&defaults).matrix;
    }
    color->range = GST_VIDEO_COLOR_RANGE_0_255;
  } else if (range == MPP_FRAME_RANGE_MPEG &&
      color->matrix != GST_VIDEO_COLOR_MATRIX_UNKNOWN) {
    color->range = GST_VIDEO_COLOR_RANGE_16_235;
  }
}

/* MPP does not report a new range as an info change, and a converted picture
 * keeps its source's range. So compare the label this frame would get. */
static gboolean
gst_mpp_dec_color_range_changed (GstMppDec * self, MppFrame mframe)
{
  GstVideoInfo info = self->info;

  GST_VIDEO_INFO_COLORIMETRY (&info) =
      GST_VIDEO_INFO_COLORIMETRY (&self->input_state->info);
  gst_mpp_dec_fill_color_range (&info, mframe);
  return GST_VIDEO_INFO_COLORIMETRY (&info).range !=
      GST_VIDEO_INFO_COLORIMETRY (&self->info).range;
}

static gboolean
gst_mpp_dec_update_video_info (GstVideoDecoder * decoder, GstVideoFormat format,
    guint width, guint height, gint hstride, gint vstride, guint align,
    gboolean afbc, gboolean rfbc, MppFrame mframe)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoInfo *info = &self->info;
  GstVideoCodecState *output_state;

  g_return_val_if_fail (format != GST_VIDEO_FORMAT_UNKNOWN, FALSE);

  /* Sinks like kmssink require width and height align to 2 */
  output_state = gst_video_decoder_set_output_state (decoder, format,
      GST_ROUND_UP_2 (width), GST_ROUND_UP_2 (height), self->input_state);
  if (mframe)
    gst_mpp_dec_fill_color_range (&output_state->info, mframe);
  output_state->caps = gst_video_info_to_caps (&output_state->info);

  if (afbc) {
    if (!self->fbc) {
      GST_ERROR_OBJECT (self, "AFBC not supported");
      gst_video_codec_state_unref (output_state);
      return FALSE;
    }

    gst_caps_set_simple (output_state->caps,
        MPP_DEC_FEATURE_ARM_AFBC, G_TYPE_INT, afbc, NULL);

    GST_VIDEO_INFO_SET_AFBC (&output_state->info);
    GST_VIDEO_INFO_UNSET_RFBC (&output_state->info);
  } else if (rfbc) {
    if (!self->fbc) {
      GST_ERROR_OBJECT (self, "RFBC not supported");
      gst_video_codec_state_unref (output_state);
      return FALSE;
    }

    gst_caps_set_simple (output_state->caps,
        MPP_DEC_FEATURE_RFBC, G_TYPE_INT, rfbc, NULL);

    GST_VIDEO_INFO_SET_RFBC (&output_state->info);
    GST_VIDEO_INFO_UNSET_AFBC (&output_state->info);
  } else {
    GST_VIDEO_INFO_UNSET_AFBC (&output_state->info);
    GST_VIDEO_INFO_UNSET_RFBC (&output_state->info);
  }

  if (self->dma_feature) {
#if GST_CHECK_VERSION(1, 24, 0)
    GstVideoInfoDmaDrm drm_info;

    /* Offer both legacy DMABuf caps and DMA_DRM caps with a linear modifier,
     * then let the peer choose. Keep the existing output_state->info intact:
     * only its caps participate in this negotiation. If the peer is not ready
     * yet, retain the sysmem caps so a later RECONFIGURE can retry. */
    if (!afbc && !rfbc &&
        gst_video_info_dma_drm_from_video_info (&drm_info,
            &output_state->info, 0)) {
      GstCaps *drm_caps = gst_video_info_dma_drm_to_caps (&drm_info);

      if (drm_caps) {
        GstCaps *offer = gst_caps_copy (output_state->caps);
        GstCaps *peer_caps;

        gst_caps_set_features (offer, 0,
            gst_caps_features_new (GST_CAPS_FEATURE_MEMORY_DMABUF, NULL));
        gst_caps_append (offer, drm_caps);

        peer_caps = gst_pad_peer_query_caps (decoder->srcpad, offer);
        gst_caps_unref (offer);

        if (peer_caps && !gst_caps_is_empty (peer_caps) &&
            !gst_caps_is_any (peer_caps)) {
          GstCaps *chosen = gst_caps_fixate (peer_caps);

          if (gst_caps_features_contains (gst_caps_get_features (chosen, 0),
                  GST_CAPS_FEATURE_MEMORY_DMABUF)) {
            gst_caps_unref (output_state->caps);
            output_state->caps = chosen;
          } else {
            gst_caps_unref (chosen);
          }
        } else if (peer_caps) {
          gst_caps_unref (peer_caps);
        }
      }
    } else if (afbc || rfbc) {
      /* Private compression flags have no matching DRM modifier yet. */
      gst_caps_set_features (output_state->caps, 0,
          gst_caps_features_new (GST_CAPS_FEATURE_MEMORY_DMABUF, NULL));
    }
#else
    /*
     * GStreamer before 1.24 has no DMA_DRM caps API. Preserve the legacy
     * DMABuf negotiation used by the bookworm/GStreamer 1.22 build.
     */
    gst_caps_set_features (output_state->caps, 0,
        gst_caps_features_new (GST_CAPS_FEATURE_MEMORY_DMABUF, NULL));
#endif
  }

  *info = output_state->info;
  gst_video_codec_state_unref (output_state);

  if (!gst_video_decoder_negotiate (decoder))
    return FALSE;

  align = align ? : 2;

  hstride = hstride ? : GST_MPP_VIDEO_INFO_HSTRIDE (info);
  hstride = GST_ROUND_UP_N (hstride, align);

  vstride = vstride ? : GST_MPP_VIDEO_INFO_VSTRIDE (info);
  vstride = GST_ROUND_UP_N (vstride, align);

  return gst_mpp_video_info_align (info, hstride, vstride);
}

gboolean
gst_mpp_dec_update_simple_video_info (GstVideoDecoder * decoder,
    GstVideoFormat format, guint width, guint height, guint align)
{
  return gst_mpp_dec_update_video_info (decoder, format, width, height, 0, 0,
      align, FALSE, FALSE, NULL);
}

static GstVideoFormat
gst_mpp_dec_output_format (GstMppDec * self, GstVideoFormat format)
{
  /* Figure out output format */
  if (self->format != GST_VIDEO_FORMAT_UNKNOWN)
    /* Use specified format */
    format = self->format;
  if (format == GST_VIDEO_FORMAT_UNKNOWN)
    /* Fallback to NV12 */
    format = GST_VIDEO_FORMAT_NV12;

#ifdef HAVE_NV12_10LE40
  if (format == GST_VIDEO_FORMAT_NV12_10LE40 &&
      g_getenv ("GST_MPP_DEC_DISABLE_NV12_10"))
    format = GST_VIDEO_FORMAT_NV12;
#endif

#ifdef HAVE_NV16_10LE40
  if (format == GST_VIDEO_FORMAT_NV16_10LE40 &&
      g_getenv ("GST_MPP_DEC_DISABLE_NV16_10"))
    format = GST_VIDEO_FORMAT_NV12;
#endif

  return format;
}

void
gst_mpp_dec_fixup_video_info (GstVideoDecoder * decoder, GstVideoFormat format,
    gint width, gint height)
{
  GstMppDec *self = GST_MPP_DEC (decoder);

  if (self->rotation % 180)
    SWAP (width, height);

  gst_mpp_video_info_update_format (&self->info,
      gst_mpp_dec_output_format (self, format),
      self->width ? : width, self->height ? : height);
}

static gboolean
gst_mpp_dec_needs_conversion (GstMppDec * self, GstVideoFormat src,
    GstVideoFormat dst, gint width, gint height)
{
  return self->rotation || src != dst ||
      (self->width && self->width != width) ||
      (self->height && self->height != height) ||
      self->crop_x || self->crop_y ||
      (self->crop_w && (gint) self->crop_w != width) ||
      (self->crop_h && (gint) self->crop_h != height);
}

gboolean
gst_mpp_dec_can_use_fbc (GstMppDec * self)
{
  /* Only native decoder layouts can pass through. YUV400, for example,
   * has no Gst format here and would take the NV12 fallback. */
  static const struct
  {
    const gchar *chroma;
    guint depth;
    MppFrameFormat format;
  } layouts[] = {
    {"4:2:0", 8, MPP_FMT_YUV420SP},
    {"4:2:0", 10, MPP_FMT_YUV420SP_10BIT},
    {"4:2:2", 8, MPP_FMT_YUV422SP},
    {"4:2:2", 10, MPP_FMT_YUV422SP_10BIT},
    {"4:4:4", 8, MPP_FMT_YUV444SP},
    /* MPP's HEVC parser uses YUV444SP at both depths. */
    {"4:4:4", 10, MPP_FMT_YUV444SP},
  };
  static const gchar *const fields[] = {
    "bit-depth-luma", "bit-depth-chroma", "bit-depth"
  };
  GstStructure *caps = gst_caps_get_structure (self->input_state->caps, 0);
  const gchar *chroma = gst_structure_get_string (caps, "chroma-format");
  gboolean matched = FALSE;
  guint i, depth = 0;

  for (i = 0; i < G_N_ELEMENTS (fields); i++) {
    guint value;
    gint signed_value;

    if (!gst_structure_has_field (caps, fields[i]))
      continue;
    if (!gst_structure_get_uint (caps, fields[i], &value)) {
      if (!gst_structure_get_int (caps, fields[i], &signed_value))
        return FALSE;
      value = signed_value;
    }
    if (!value || (depth && depth != value))
      return FALSE;
    depth = value;
  }

  /* The control requests NV12. A fixed target needs positive evidence. */
  if (self->format != GST_VIDEO_FORMAT_UNKNOWN &&
      (depth != 8 || g_strcmp0 (chroma, "4:2:0")))
    return FALSE;

  /* With partial caps every possible native layout must pass the same
   * conversion check as an info change. Zero size allows for resizes. */
  for (i = 0; i < G_N_ELEMENTS (layouts); i++) {
    GstVideoFormat src;

    if ((chroma && strcmp (chroma, layouts[i].chroma)) ||
        (depth && depth != layouts[i].depth))
      continue;
    src = gst_mpp_mpp_format_to_gst_format (layouts[i].format);
    /* Missing headers alone don't imply an unlabeled input is 10-bit. */
    if (src == GST_VIDEO_FORMAT_UNKNOWN && !depth)
      continue;
    if (gst_mpp_dec_needs_conversion (self, src,
            gst_mpp_dec_output_format (self, src), 0, 0))
      return FALSE;
    matched = TRUE;
  }
  return matched;
}

static gboolean
gst_mpp_frame_is_fbc (MppFrame mframe)
{
  return !!MPP_FRAME_FMT_IS_FBC (mpp_frame_get_fmt (mframe));
}

static gboolean
gst_mpp_frame_is_rfbc (MppFrame mframe)
{
  if (gst_mpp_frame_is_fbc (mframe) && g_getenv ("GST_MPP_DEC_FBC_IS_RFBC"))
    return TRUE;

#ifdef MPP_FRAME_FMT_IS_RKFBC
  return !!MPP_FRAME_FMT_IS_RKFBC (mpp_frame_get_fmt (mframe));
#else
  (void) mframe;
  return FALSE;
#endif
}

static gboolean
gst_mpp_frame_is_afbc (MppFrame mframe)
{
  if (gst_mpp_frame_is_rfbc (mframe))
    return FALSE;

  return gst_mpp_frame_is_fbc (mframe);
}

static GstFlowReturn
gst_mpp_dec_apply_info_change (GstVideoDecoder * decoder, MppFrame mframe)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoFormat dst_format, src_format;
  GstVideoInfo *info = &self->info;
  MppFrameFormat mpp_format;
  gint width = mpp_frame_get_width (mframe);
  gint height = mpp_frame_get_height (mframe);
  gint hstride = mpp_frame_get_hor_stride (mframe);
  gint vstride = mpp_frame_get_ver_stride (mframe);
  gint offset_x = mpp_frame_get_offset_x (mframe);
  gint offset_y = mpp_frame_get_offset_y (mframe);
  gint dst_width, dst_height;
  gboolean afbc, rfbc;

  self->info_change_pending = FALSE;

  if (hstride % 2 || vstride % 2)
    return GST_FLOW_NOT_NEGOTIATED;

  afbc = gst_mpp_frame_is_afbc (mframe);
  rfbc = gst_mpp_frame_is_rfbc (mframe);
  mpp_format = mpp_frame_get_fmt (mframe);
  src_format = gst_mpp_mpp_format_to_gst_format (mpp_format);

  GST_INFO_OBJECT (self, "applying %s%s %dx%d (%dx%d)",
      gst_mpp_video_format_to_string (src_format),
      afbc ? "(AFBC)" : (rfbc ? "(RFBC)" : ""),
      width, height, hstride, vstride);

  /* Figure out final output info */
  gst_mpp_dec_fixup_video_info (decoder, src_format, width, height);
  dst_format = GST_VIDEO_INFO_FORMAT (info);
  dst_width = GST_VIDEO_INFO_WIDTH (info);
  dst_height = GST_VIDEO_INFO_HEIGHT (info);

  if (gst_mpp_dec_needs_conversion (self, src_format, dst_format, width,
          height)) {
    if (afbc || rfbc || offset_x || offset_y) {
      GST_ERROR_OBJECT (self, "unable to convert with FBC or offsets (%d, %d)",
          offset_x, offset_y);
      return GST_FLOW_NOT_NEGOTIATED;
    }

    /* Conversion required */
    GST_INFO_OBJECT (self, "convert from %s (%dx%d) to %s (%dx%d)",
        gst_mpp_video_format_to_string (src_format), width, height,
        gst_mpp_video_format_to_string (dst_format), dst_width, dst_height);

    self->convert = TRUE;

    hstride = 0;
    vstride = 0;
  } else {
    self->convert = FALSE;
  }

  if (afbc || rfbc) {
    /* HACK: Fake 64-aligned width for Mali DDK
     *
     * When importing AFBC dma-bufs, mali would re-calculate the row stride
     * from width by itself. But the row stride aligning algorithms are
     * different between MPP and Mali:
     *
     * MPP uses round_up_64(round_up_64(width) * bpp / 8)
     * Mali uses round_up_64(width * bpp / 8)
     *
     * We need Mali to use the same row stride as MPP, so we fake a 64-aligned
     * width here and crop to the real size later.
     */
    dst_width = GST_ROUND_UP_64 (dst_width);

    /* HACK: Fake hstride for Rockchip DRM driver
     *
     * When importing FBC dma-bufs, the Rockchip DRM driver would calculate
     * the pixel stride from pitch. But the pitch aligning algorithms are
     * different between MPP and the driver:
     *
     * MPP uses round_up_64(round_up_64(width) * bpp / 8)
     * Rockchip DRM driver expects (pixel_stride * bpp / 8)
     *
     * We need the driver to use the same pixel stride as MPP, so we
     * re-calculate a fake hstride from the pixel stride (i.e. the 64-aligned
     * fake width) here.
     *
     * NOTE: The hstride is not used by others for now.
     */
    hstride = 0;

    /* HACK: Fixup height and vstride with MPP's extra Y offsets
     *
     * The MPP might have extra rows for FBC dma-bufs, and those rows are not
     * counted in the height and vstride.
     */
    dst_height += offset_y;
    if (vstride < dst_height)
      vstride = dst_height;
  }

  if (!gst_mpp_dec_update_video_info (decoder, dst_format,
          dst_width, dst_height, hstride, vstride, 0, afbc, rfbc, mframe))
    return GST_FLOW_NOT_NEGOTIATED;

  return GST_FLOW_OK;
}

static GstVideoCodecFrame *
gst_mpp_dec_get_frame (GstVideoDecoder * decoder, GstClockTime pts)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoCodecFrame *frame;
  GList *frames, *l;
  gboolean is_first_frame = !self->decoded_frames;
  gint i;

  self->decoded_frames++;

  frames = gst_video_decoder_get_frames (decoder);
  if (!frames) {
    GST_DEBUG_OBJECT (self, "missing frame");
    return NULL;
  }

  /* A held picture is still pending until finish_frame(), but already has
   * its output. Remove only the snapshot reference, before either trimming
   * or matching can consume it again. It still counts towards the cap. */
  {
    guint n_pending = g_list_length (frames);

    if (self->ready_frames) {
      GList *next;

      for (l = frames; l; l = next) {
        GstVideoCodecFrame *f = l->data;

        next = l->next;
        if (f->output_buffer) {
          frames = g_list_delete_link (frames, l);
          gst_video_codec_frame_unref (f);
        }
      }
    }

    if (n_pending > GST_MPP_DEC_MAX_PENDING_FRAMES) {
      guint drop = n_pending - GST_MPP_DEC_MAX_PENDING_FRAMES;
      GST_WARNING_OBJECT (self, "pending frame list = %u; releasing %u oldest "
          "(pending cap)", n_pending, drop);
      while (frames && drop > 0) {
        GstVideoCodecFrame *f = frames->data;

        frames = g_list_delete_link (frames, frames);
        gst_video_decoder_release_frame (decoder, f);
        drop--;
      }
    }
    if (!frames)
      return NULL;
  }

  /* Choose PTS source when getting the first frame */
  if (is_first_frame) {
    /* Find the frame with earliest PTS (including invalid PTS) */
    for (frame = NULL, l = frames, i = 0; l != NULL; l = l->next, i++) {
      GstVideoCodecFrame *f = l->data;

      if (!GST_CLOCK_TIME_IS_VALID (f->pts)) {
        frame = f;
        break;
      }

      if (!frame || frame->pts > f->pts)
        frame = f;
    }

    if (self->use_mpp_pts) {
      if (!GST_CLOCK_TIME_IS_VALID (pts)) {
        GST_WARNING_OBJECT (self, "MPP is not able to generate pts");
        self->use_mpp_pts = FALSE;
      } else {
        if (GST_CLOCK_TIME_IS_VALID (frame->pts))
          self->mpp_delta_pts = frame->pts - MPP_TO_GST_PTS (pts);

        pts = GST_CLOCK_TIME_NONE;

        GST_DEBUG_OBJECT (self, "MPP delta pts=%" GST_TIME_FORMAT,
            GST_TIME_ARGS (self->mpp_delta_pts));
      }
    }

    if (self->use_mpp_pts)
      GST_DEBUG_OBJECT (self, "using MPP pts");
    else
      GST_DEBUG_OBJECT (self, "using original pts");

    GST_DEBUG_OBJECT (self, "using first frame (#%d)",
        frame->system_frame_number);
    goto out;
  }

  if (!pts)
    pts = GST_CLOCK_TIME_NONE;

  /* Fixup MPP PTS */
  if (self->use_mpp_pts && GST_CLOCK_TIME_IS_VALID (pts)) {
    pts = MPP_TO_GST_PTS (pts);

    /* Apply delta PTS for frame matching */
    pts += self->mpp_delta_pts;
  }

  GST_DEBUG_OBJECT (self, "receiving pts=%" GST_TIME_FORMAT,
      GST_TIME_ARGS (pts));

  if (!self->seen_valid_pts) {
    /* No frame with valid PTS, choose the oldest one */
    frame = frames->data;

    GST_DEBUG_OBJECT (self, "using oldest frame (#%d)",
        frame->system_frame_number);
    goto out;
  }

  if (GST_CLOCK_TIME_IS_VALID (pts)) {
    GstClockTime best = 5 * GST_MSECOND;

    for (frame = NULL, l = frames; l; l = l->next) {
      GstVideoCodecFrame *f = l->data;
      GstClockTime distance;

      if (!GST_CLOCK_TIME_IS_VALID (f->pts))
        continue;
      distance = f->pts > pts ? f->pts - pts : pts - f->pts;
      if (distance < best) {
        best = distance;
        frame = f;
      }
    }
    if (frame) {
      /* Another nearby input may still have its own picture. */
      for (l = frames; l; l = l->next) {
        GstVideoCodecFrame *f = l->data;

        if (f->pts < pts && pts - f->pts >= 5 * GST_MSECOND) {
          GST_WARNING_OBJECT (self, "discarding out-dated frame (#%d)",
              f->system_frame_number);
          gst_video_decoder_release_frame (decoder,
              gst_video_codec_frame_ref (f));
        }
      }
      goto out;
    }
  }

  /* MPP outputs frames in display order, so let's find the earliest one */
  for (frame = NULL, l = frames, i = 0; l != NULL; l = l->next, i++) {
    GstVideoCodecFrame *f = l->data;

    if (GST_CLOCK_TIME_IS_VALID (f->pts)) {
      /* Filter out future frames */
      if (GST_CLOCK_TIME_IS_VALID (pts) && f->pts > pts)
        continue;
    } else {
      /* Prefer frame with invalid PTS */
      if (!GST_CLOCK_TIME_IS_VALID (pts)) {
        frame = f;
        break;
      }

      if (self->interlace_mode == GST_VIDEO_INTERLACE_MODE_MIXED) {
        /* Consider frames with invalid PTS are decode-only when deinterlaced */

        /* Delay discarding frames for some broken videos */
        if (i >= 16) {
          GST_WARNING_OBJECT (self, "discarding decode-only frame (#%d)",
              f->system_frame_number);

          gst_video_codec_frame_ref (f);
          gst_video_decoder_release_frame (decoder, f);
          continue;
        }
      }
    }

    /* Find the frame with earliest PTS (including invalid PTS) */
    if (!frame || frame->pts > f->pts)
      frame = f;
  }

  if (frame)
    GST_DEBUG_OBJECT (self, "using guested frame (#%d)",
        frame->system_frame_number);

out:
  if (frame) {
    if (self->last_frame)
      gst_video_codec_frame_unref (self->last_frame);

    gst_video_codec_frame_ref (frame);
    self->last_frame = frame;
  } else {
    /* No PTS match. Consume the oldest pending frame instead of reusing
     * self->last_frame (already finished; not in the base pending list). The
     * old reuse consumed zero pending frames per output, so priv->frames never
     * drained and gst_video_decoder_get_frames() went O(N^2). Invariant: one
     * MPP output consumes one pending frame. frames is oldest-first (see the
     * seen_valid_pts branch above). */
    frame = frames->data;
    GST_DEBUG_OBJECT (self,
        "no PTS match; consuming oldest pending frame (#%d)",
        frame->system_frame_number);

    if (self->last_frame)
      gst_video_codec_frame_unref (self->last_frame);
    gst_video_codec_frame_ref (frame);
    self->last_frame = frame;
  }

  if (frame) {
    gst_video_codec_frame_ref (frame);

    /* Prefer using MPP PTS */
    if (self->use_mpp_pts)
      frame->pts = pts;
  }

  g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);
  return frame;
}

#ifdef HAVE_RGA
static GstMppRgaResult
gst_mpp_dec_rga_convert (GstVideoDecoder * decoder, MppFrame mframe,
    GstBuffer * buffer)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoInfo *info = &self->info;
  GstMemory *mem;
  GstMppRgaResult ret;
  GstMppRgaOperation operation = self->mpp_type == MPP_VIDEO_CodingMJPEG ?
      GST_MPP_RGA_OP_JPEG_CONVERT : GST_MPP_RGA_OP_DECODE_CONVERT;

  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);

  mem = gst_allocator_alloc (self->allocator, GST_VIDEO_INFO_SIZE (info), NULL);
  if (!mem) {
    GST_VIDEO_DECODER_STREAM_LOCK (decoder);
    return GST_MPP_RGA_LAYOUT_REJECTED;
  }

  // Crop
  GstVideoCropMeta *crop = gst_buffer_get_video_crop_meta (buffer);

  ret = gst_mpp_rga_convert_from_mpp_frame (mframe, mem, info, self->rotation,
      crop, operation, gst_mpp_conversion_stats_get (G_OBJECT (self)));
  if (ret != GST_MPP_RGA_SUCCESS) {
    GST_WARNING_OBJECT (self, "failed to convert");
    gst_memory_unref (mem);
  } else {
    gst_buffer_replace_all_memory (buffer, mem);
  }

  GST_VIDEO_DECODER_STREAM_LOCK (decoder);

  if (crop && ret == GST_MPP_RGA_SUCCESS) {
    // We've already cropped the frame with RGA, remove the crop meta
    gst_buffer_remove_meta (buffer, &crop->meta);
  }

  return ret;
}
#endif

static GstBuffer *
gst_mpp_dec_get_gst_buffer (GstVideoDecoder * decoder, MppFrame mframe)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoInfo *info = &self->info;
  GstBuffer *buffer;
  GstMemory *mem;
  MppBuffer mbuf;
  gint offset_x = mpp_frame_get_offset_x (mframe);
  gint offset_y = mpp_frame_get_offset_y (mframe);
  gint crop_x = self->crop_x;
  gint crop_y = self->crop_y;
  guint crop_w = self->crop_w;
  guint crop_h = self->crop_h;
  gboolean afbc = gst_mpp_frame_is_afbc (mframe);
  gboolean rfbc = gst_mpp_frame_is_rfbc (mframe);
  GstMppRgaResult rga_result = GST_MPP_RGA_UNAVAILABLE;
  GstMppRgaOperation operation = self->mpp_type == MPP_VIDEO_CodingMJPEG ?
      GST_MPP_RGA_OP_JPEG_CONVERT : GST_MPP_RGA_OP_DECODE_CONVERT;

  if (!self->allocator)
    return NULL;

  mbuf = mpp_frame_get_buffer (mframe);
  if (!mbuf)
    return NULL;

  /* Allocated from this MPP group in MPP */
  mpp_buffer_set_index (mbuf, gst_mpp_allocator_get_index (self->allocator));

  mem = gst_mpp_allocator_import_mppbuf (self->allocator, mbuf);
  if (!mem)
    return NULL;

  buffer = gst_buffer_new ();
  if (!buffer) {
    gst_memory_unref (mem);
    return NULL;
  }

  if (rfbc || afbc || offset_x || offset_y ||
      crop_x || crop_y || crop_w || crop_h) {
    GstVideoCropMeta *cmeta = gst_buffer_add_video_crop_meta (buffer);
    gint width = mpp_frame_get_width (mframe);
    gint height = mpp_frame_get_height (mframe);

    cmeta->x = CLAMP (crop_x, 0, width - 1);
    cmeta->y = CLAMP (crop_y, 0, height - 1);

    cmeta->width = width - cmeta->x;
    cmeta->height = height - cmeta->y;

    if (crop_w && crop_w < cmeta->width)
      cmeta->width = crop_w;

    if (crop_h && crop_h < cmeta->height)
      cmeta->height = crop_h;

    /* Apply MPP offsets */
    cmeta->x += offset_x;
    cmeta->y += offset_y;

    GST_DEBUG_OBJECT (self, "cropping <%d,%d,%d,%d> within <%d,%d,%d,%d>",
        cmeta->x, cmeta->y, cmeta->width, cmeta->height, offset_x, offset_y,
        GST_VIDEO_INFO_WIDTH (info), GST_VIDEO_INFO_HEIGHT (info));
  }

  gst_buffer_append_memory (buffer, mem);

  gst_buffer_add_video_meta_full (buffer, GST_VIDEO_FRAME_FLAG_NONE,
      GST_VIDEO_INFO_FORMAT (info),
      GST_VIDEO_INFO_WIDTH (info), GST_VIDEO_INFO_HEIGHT (info),
      GST_VIDEO_INFO_N_PLANES (info), info->offset, info->stride);

  if (!self->convert)
    return buffer;

#ifdef HAVE_RGA
  if (gst_mpp_use_rga ()) {
    if (!GST_VIDEO_INFO_IS_AFBC (info) && !GST_VIDEO_INFO_IS_RFBC (info) &&
        !offset_x && !offset_y &&
        (rga_result = gst_mpp_dec_rga_convert (decoder, mframe, buffer)) ==
        GST_MPP_RGA_SUCCESS)
      return buffer;
  }
#endif

  if (rga_result == GST_MPP_RGA_LAYOUT_REJECTED ||
      GST_VIDEO_INFO_IS_AFBC (info) || GST_VIDEO_INFO_IS_RFBC (info) ||
      offset_x || offset_y)
    gst_mpp_conversion_stats_layout_rejected (gst_mpp_conversion_stats_get
        (G_OBJECT (self)));
  gst_mpp_conversion_stats_dropped (gst_mpp_conversion_stats_get (G_OBJECT
          (self)));
  GST_ELEMENT_ERROR (self, CORE, NEGOTIATION,
      ("no 2D converter available for %s",
          gst_mpp_rga_operation_name (operation)), ("RGA result %d",
          rga_result));
  self->task_ret = GST_FLOW_NOT_NEGOTIATED;

  gst_buffer_unref (buffer);
  return NULL;
}

static void
gst_mpp_dec_update_interlace_mode (GstVideoDecoder * decoder,
    GstBuffer * buffer, guint mode)
{
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstVideoInterlaceMode interlace_mode;
  GstVideoCodecState *output_state;

  interlace_mode = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;

  switch (mode & MPP_FRAME_FLAG_FIELD_ORDER_MASK) {
    case MPP_FRAME_FLAG_BOT_FIRST:
      GST_BUFFER_FLAG_SET (buffer, GST_VIDEO_BUFFER_FLAG_INTERLACED);
      GST_BUFFER_FLAG_UNSET (buffer, GST_VIDEO_BUFFER_FLAG_TFF);
      interlace_mode = GST_VIDEO_INTERLACE_MODE_INTERLEAVED;
      break;
    case MPP_FRAME_FLAG_TOP_FIRST:
      GST_BUFFER_FLAG_SET (buffer, GST_VIDEO_BUFFER_FLAG_INTERLACED);
      GST_BUFFER_FLAG_SET (buffer, GST_VIDEO_BUFFER_FLAG_TFF);
      interlace_mode = GST_VIDEO_INTERLACE_MODE_INTERLEAVED;
      break;
    case MPP_FRAME_FLAG_DEINTERLACED:
      interlace_mode = GST_VIDEO_INTERLACE_MODE_MIXED;
      /* fall-through */
    default:
      GST_BUFFER_FLAG_UNSET (buffer, GST_VIDEO_BUFFER_FLAG_INTERLACED);
      GST_BUFFER_FLAG_UNSET (buffer, GST_VIDEO_BUFFER_FLAG_TFF);
      break;
  }

  if (self->interlace_mode != interlace_mode) {
    output_state = gst_video_decoder_get_output_state (decoder);
    if (output_state) {
      GstCaps *caps = gst_caps_copy (output_state->caps);
      gst_caps_set_simple (caps, "interlace-mode", G_TYPE_STRING,
          gst_video_interlace_mode_to_string (interlace_mode), NULL);
      gst_caps_replace (&output_state->caps, caps);
      gst_caps_unref (caps);

      GST_VIDEO_INFO_INTERLACE_MODE (&output_state->info) = interlace_mode;
      self->interlace_mode = interlace_mode;
      gst_video_codec_state_unref (output_state);
    }
  }
}

static void
gst_mpp_dec_count_drop (GstMppDec * self, const gchar * reason, guint * count)
{
  (*count)++;
  GST_DEBUG_OBJECT (self, "drop picture: %s (count=%u)", reason, *count);
}

static void
gst_mpp_dec_loop (GstVideoDecoder * decoder)
{
  GstMppDecClass *klass = GST_MPP_DEC_GET_CLASS (decoder);
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstMppDecPrivate *drops = gst_mpp_dec_get_instance_private (self);
  GstVideoCodecFrame *frame;
  GstBuffer *buffer;
  MppFrame mframe;
  int timeout, mode;

  timeout = g_atomic_int_get (&self->flushing) ?
      MPP_TIMEOUT_NON_BLOCK : MPP_OUTPUT_TIMEOUT_MS;

  mframe = klass->poll_mpp_frame (decoder, timeout);
  /* Likely due to timeout */
  if (!mframe)
    return;

  g_atomic_int_inc (&self->output_generation);
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);

  if (mpp_frame_get_info_change (mframe)) {
    if (self->mpi->control (self->mpp_ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL)) {
      self->task_ret = GST_FLOW_ERROR;
      GST_ELEMENT_ERROR (self, STREAM, DECODE,
          ("Failed to acknowledge decoder size change"), (NULL));
      goto out;
    }
    /* A held picture has the old size, and MPP may still read it for the next
     * one (VP9 predicts across sizes). So the new caps wait for that one. */
    if (self->ready_frames)
      self->info_change_pending = TRUE;
    else
      self->task_ret = gst_mpp_dec_apply_info_change (decoder, mframe);
    goto info_change;
  }

  /* EOS can be attached to the last displayable picture. */
  if (mpp_frame_get_eos (mframe) && !mpp_frame_get_buffer (mframe))
    goto out;

  frame = gst_mpp_dec_get_frame (decoder, mpp_frame_get_pts (mframe));
  if (!frame)
    goto no_frame;

  if (g_atomic_int_get (&self->flushing) && !self->draining)
    goto drop;

  if (!mpp_frame_get_buffer (mframe)) {
    gst_mpp_dec_count_drop (self, "missing buffer", &drops->missing_buffers);
    goto drop;
  }

  /* Newer MPP can leave both marks set despite MPP_DEC_SET_DISABLE_ERROR.
   * JPEG uses a separate task path and still rejects marked output. */
  if (!self->ignore_error || self->mpp_type == MPP_VIDEO_CodingMJPEG) {
    if (mpp_frame_get_errinfo (mframe)) {
      gst_mpp_dec_count_drop (self, "decoder error", &drops->decoder_errors);
      goto drop;
    }
    if (mpp_frame_get_discard (mframe)) {
      gst_mpp_dec_count_drop (self, "discard flag", &drops->discards);
      goto drop;
    }
  }

  if (self->info_change_pending || (!self->convert &&
          gst_mpp_frame_info_changed (self->mpp_frame, mframe))
      || gst_mpp_dec_color_range_changed (self, mframe)) {
    /* The new caps start with this frame, so the held one has to leave under
     * the old caps. That is safe now that MPP has returned a newer frame. */
    self->task_ret = gst_mpp_dec_flush_ready_frames (decoder, TRUE);
    if (self->task_ret == GST_FLOW_OK)
      self->task_ret = gst_mpp_dec_apply_info_change (decoder, mframe);
    if (self->task_ret != GST_FLOW_OK)
      goto error;
  }

  /* Get gst buffer (might be converted) */
  buffer = gst_mpp_dec_get_gst_buffer (decoder, mframe);
  if (!buffer)
    goto error;

  /* Truncate MPP's extra data */
  gst_buffer_resize (buffer, 0, GST_VIDEO_INFO_SIZE (&self->info));

  mode = mpp_frame_get_mode (mframe);
#ifdef MPP_FRAME_FLAG_IEP_DEI_MASK
  /* IEP deinterlaced */
  if (mode & MPP_FRAME_FLAG_IEP_DEI_MASK)
    mode = MPP_FRAME_FLAG_DEINTERLACED;
#endif

  gst_mpp_dec_update_interlace_mode (decoder, buffer, mode);

  gst_buffer_replace (&frame->output_buffer, buffer);
  gst_buffer_unref (buffer);

  GST_DEBUG_OBJECT (self, "finish frame ts=%" GST_TIME_FORMAT,
      GST_TIME_ARGS (frame->pts));

  /* It looks like the (RK3588) decoder references the most recently returned
     frame buffer when decoding the next frame, which means that we can't pass
     it downstream as a writeble buffer. A downstream element modifying it
     results in visual glitches when the decoder processes the following frame

     It's an open question how the decoder maintains its full decoded picture
     buffer, as it only seems to reference the last decoded buffer passed to
     the application, and not any of the older ones. This might even be some
     sort of race condition, if the encoder is making an internal reference
     copy, but returns the original buffer before making the copy

     We've considered a few options here:
     * we could force RGA conversions to be always on, so we always pass copies
     of the original buffer - but this has considerable overhead
     * we can pass our buffers as read-only, and implement a custom mem_copy
     for our buffers, which uses the RGA for an offloaded copy - but this
     would incur the same overhead if any of the downstream elements wants
     to make the buffer writeable
     * or we can delay our output by one frame, and safely allow the original
     buffer to be modified with no additional overhead

     If convert is used, then we're outputting a buffer copy, and there's no
     need to delay it
   */
  if (self->convert) {
    self->task_ret = gst_video_decoder_finish_frame (decoder, frame);
  } else {
    if (!self->ready_frames) {
      self->ready_frames = g_queue_new ();
      if (!self->ready_frames)
        goto error;
    }
    g_queue_push_tail (self->ready_frames, frame);

    /* The threshold can be adjusted if some configurations /
       variants keep more than one reference frame */
    if (g_queue_get_length (self->ready_frames) > 1) {
      GstVideoCodecFrame *output_frame = g_queue_pop_head (self->ready_frames);
      if (output_frame) {
        self->task_ret = gst_video_decoder_finish_frame (decoder, output_frame);
      }
    }
  }

out:
  if (mframe) {
    if (mpp_frame_get_eos (mframe)) {
      GST_INFO_OBJECT (self, "got eos");
      if (self->task_ret == GST_FLOW_OK)
        self->task_ret = gst_mpp_dec_flush_ready_frames (decoder,
            !g_atomic_int_get (&self->flushing) || self->draining);
      if (self->task_ret == GST_FLOW_OK)
        self->task_ret = GST_FLOW_EOS;
    }

    if (self->mpp_frame)
      mpp_frame_deinit (&self->mpp_frame);

    /* Save the last MPP frame for info change detection */
    mpp_frame_set_buffer (mframe, NULL);
    self->mpp_frame = mframe;
  }

  if (self->task_ret != GST_FLOW_OK) {
    GST_DEBUG_OBJECT (self, "leaving output thread: %s",
        gst_flow_get_name (self->task_ret));

    gst_pad_pause_task (decoder->srcpad);
  }

  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  g_atomic_int_inc (&self->output_generation);
  return;
info_change:
  GST_INFO_OBJECT (self, "video info changed");
  goto out;
no_frame:
  gst_mpp_dec_count_drop (self, "unmatched timestamp",
      &drops->unmatched_timestamps);
  goto out;
error:
  GST_WARNING_OBJECT (self, "can't process this frame");
  goto drop;
drop:
  GST_DEBUG_OBJECT (self, "drop frame");
  gst_video_decoder_release_frame (decoder, frame);
  goto out;
}

static GstFlowReturn
gst_mpp_dec_send_mpp_packet_unlocked (GstVideoDecoder * decoder, MppPacket mpkt,
    gint generation)
{
  GstMppDecClass *klass = GST_MPP_DEC_GET_CLASS (decoder);
  GstMppDec *self = GST_MPP_DEC (decoder);
  gint previous = 0;
  gint64 since = 0;

  while (1) {
    GstFlowReturn task_ret;

    GST_VIDEO_DECODER_STREAM_LOCK (decoder);
    task_ret = self->task_ret;
    GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);

    if (generation != g_atomic_int_get (&self->reset_generation))
      return GST_FLOW_FLUSHING;
    if (task_ret != GST_FLOW_OK)
      return task_ret;

    switch (klass->send_mpp_packet (decoder, mpkt, MPP_INPUT_TIMEOUT_MS)) {
      case MPP_OK:
        return GST_FLOW_OK;
      case MPP_ERR_BUFFER_FULL:
        /* fall-through */
      case MPP_ERR_TIMEOUT:
        if (generation != g_atomic_int_get (&self->reset_generation))
          return GST_FLOW_FLUSHING;
        if (gst_mpp_dec_stalled (self, &previous, &since)) {
          /* The source now ends the stream. Its drain must not report the
           * same stuck decoder again. */
          GST_VIDEO_DECODER_STREAM_LOCK (decoder);
          if (self->task_ret == GST_FLOW_OK) {
            self->task_ret = GST_FLOW_ERROR;
            GST_ELEMENT_ERROR (self, STREAM, DECODE,
                ("Decoder refused input for two seconds"), (NULL));
          }
          GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
          return GST_FLOW_ERROR;
        }
        g_usleep (1000);
        break;
      default:
        /* Unknown error */
        return GST_FLOW_ERROR;
    }
  }
}

static GstFlowReturn
gst_mpp_dec_handle_frame (GstVideoDecoder * decoder, GstVideoCodecFrame * frame)
{
  GstMppDecClass *klass = GST_MPP_DEC_GET_CLASS (decoder);
  GstMppDec *self = GST_MPP_DEC (decoder);
  GstMapInfo mapinfo = { 0, };
  GstBuffer *tmp;
  GstFlowReturn ret;
  MppPacket mpkt = NULL;
  gboolean packet_has_buffer = FALSE;
  gboolean parameter_set_only;
  gint generation = g_atomic_int_get (&self->reset_generation);

  GST_MPP_DEC_LOCK (decoder);

  GST_DEBUG_OBJECT (self, "handling frame %d", frame->system_frame_number);

  if (G_UNLIKELY (g_atomic_int_get (&self->flushing) ||
          gst_mpp_dec_sink_flushing (decoder)))
    goto flushing;

  if (!self->allocator) {
    MppBufferGroup group;

    self->allocator = gst_mpp_allocator_new ();
    if (!self->allocator)
      goto no_allocator;

    group = gst_mpp_allocator_get_mpp_group (self->allocator);
    self->mpi->control (self->mpp_ctx, MPP_DEC_SET_EXT_BUF_GROUP, group);
  }

  if (G_UNLIKELY (!GST_MPP_DEC_TASK_STARTED (decoder))) {
    if (self->task_ret != GST_FLOW_OK) {
      gst_video_decoder_release_frame (decoder, frame);
      GST_MPP_DEC_UNLOCK (decoder);
      return self->task_ret;
    }
    if (klass->startup && !klass->startup (decoder))
      goto not_negotiated;

    GST_DEBUG_OBJECT (self, "starting decoding thread");

    gst_pad_start_task (decoder->srcpad,
        (GstTaskFunction) gst_mpp_dec_loop, decoder, NULL);
  }

  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  gst_buffer_map (frame->input_buffer, &mapinfo, GST_MAP_READ);
  parameter_set_only = gst_mpp_dec_is_parameter_set_au (self, mapinfo.data,
      mapinfo.size);
  mpkt = klass->get_mpp_packet (decoder, &mapinfo);
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);
  if (!mpkt)
    goto no_packet;

  mpp_packet_set_pts (mpkt, self->use_mpp_pts ? -1 : (gint64) frame->pts);

  /* Buffered packets transfer to MPP on success and may be recycled before
   * send_mpp_packet() returns. Snapshot ownership while the packet is ours. */
  packet_has_buffer = (mpp_packet_get_buffer (mpkt) != NULL);

  if (GST_CLOCK_TIME_IS_VALID (frame->pts))
    self->seen_valid_pts = TRUE;

  GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  ret = gst_mpp_dec_send_mpp_packet_unlocked (decoder, mpkt, generation);
  GST_VIDEO_DECODER_STREAM_LOCK (decoder);

  if (G_UNLIKELY (ret == GST_FLOW_ERROR))
    goto send_error;
  else if (G_UNLIKELY (ret != GST_FLOW_OK))
    goto drop;

  if (packet_has_buffer)
    mpkt = NULL;
  else
    mpp_packet_deinit (&mpkt);

  if (parameter_set_only) {
    GST_DEBUG_OBJECT (self, "releasing parameter-set-only frame (#%d)",
        frame->system_frame_number);

    gst_buffer_unmap (frame->input_buffer, &mapinfo);
    gst_video_decoder_release_frame (decoder, frame);
    GST_MPP_DEC_UNLOCK (decoder);
    return self->task_ret;
  }

  gst_buffer_unmap (frame->input_buffer, &mapinfo);

  /* No need to keep input arround */
  tmp = frame->input_buffer;
  frame->input_buffer = gst_buffer_new ();
  gst_buffer_copy_into (frame->input_buffer, tmp,
      GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS |
      GST_BUFFER_COPY_META, 0, 0);
  gst_buffer_unref (tmp);

  gst_video_codec_frame_unref (frame);

  GST_MPP_DEC_UNLOCK (decoder);

  return self->task_ret;

flushing:
  GST_WARNING_OBJECT (self, "flushing");
  ret = GST_FLOW_FLUSHING;
  goto release;
no_allocator:
  GST_ERROR_OBJECT (self, "failed to create mpp allocator");
  ret = GST_FLOW_ERROR;
  goto drop;
not_negotiated:
  GST_ERROR_OBJECT (self, "not negotiated");
  ret = GST_FLOW_NOT_NEGOTIATED;
  goto drop;
no_packet:
  GST_ERROR_OBJECT (self, "failed to get packet");
  ret = GST_FLOW_ERROR;
  goto drop;
send_error:
  GST_ERROR_OBJECT (self, "failed to send packet");
  ret = GST_FLOW_ERROR;
  goto drop;
drop:
  GST_WARNING_OBJECT (self, "can't handle this frame");

  if (mpkt)
    mpp_packet_deinit (&mpkt);

  gst_buffer_unmap (frame->input_buffer, &mapinfo);
release:
  gst_video_decoder_release_frame (decoder, frame);

  GST_MPP_DEC_UNLOCK (decoder);

  return ret;
}

static GstStateChangeReturn
gst_mpp_dec_change_state (GstElement * element, GstStateChange transition)
{
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (element);
  GstMppDec *self = GST_MPP_DEC (element);

  if (transition == GST_STATE_CHANGE_READY_TO_NULL) {
    GstMppConversionStatsSnapshot stats;
    gst_mpp_conversion_stats_snapshot (gst_mpp_conversion_stats_get (G_OBJECT
            (self)), &stats);
    GST_DEBUG_OBJECT (self,
        "conversion summary: fallback=%" G_GUINT64_FORMAT " dropped=%"
        G_GUINT64_FORMAT " layout-rejections=%" G_GUINT64_FORMAT,
        stats.fallback_frames, stats.dropped_frames, stats.layout_rejections);
  }

  if (transition == GST_STATE_CHANGE_PAUSED_TO_READY) {
    GST_VIDEO_DECODER_STREAM_LOCK (decoder);
    gst_mpp_dec_reset (decoder, FALSE, TRUE);
    GST_VIDEO_DECODER_STREAM_UNLOCK (decoder);
  }

  return GST_ELEMENT_CLASS (parent_class)->change_state (element, transition);
}

static void
gst_mpp_dec_init (GstMppDec * self)
{
  GstVideoDecoder *decoder = GST_VIDEO_DECODER (self);

  self->ignore_error = DEFAULT_PROP_IGNORE_ERROR;
  self->fast_mode = DEFAULT_PROP_FAST_MODE;
  self->dma_feature = DEFAULT_PROP_DMA_FEATURE;
  gst_mpp_conversion_stats_attach (G_OBJECT (self));

  gst_video_decoder_set_packetized (decoder, TRUE);
}

#ifdef HAVE_RGA
#define GST_TYPE_MPP_DEC_ROTATION (gst_mpp_dec_rotation_get_type ())
static GType
gst_mpp_dec_rotation_get_type (void)
{
  static GType rotation = 0;

  if (!rotation) {
    static const GEnumValue rotations[] = {
      {0, "Rotate 0", "0"},
      {90, "Rotate 90", "90"},
      {180, "Rotate 180", "180"},
      {270, "Rotate 270", "270"},
      {0, NULL, NULL}
    };
    rotation = g_enum_register_static ("GstMppDecRotation", rotations);
  }
  return rotation;
}
#endif

static void
gst_mpp_dec_class_init (GstMppDecClass * klass)
{
  GstVideoDecoderClass *decoder_class = GST_VIDEO_DECODER_CLASS (klass);
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  const gchar *env;

  GST_DEBUG_CATEGORY_INIT (GST_CAT_DEFAULT, "mppdec", 0, "MPP decoder");

  decoder_class->start = GST_DEBUG_FUNCPTR (gst_mpp_dec_start);
  decoder_class->stop = GST_DEBUG_FUNCPTR (gst_mpp_dec_stop);
  decoder_class->flush = GST_DEBUG_FUNCPTR (gst_mpp_dec_flush);
  decoder_class->sink_event = GST_DEBUG_FUNCPTR (gst_mpp_dec_sink_event);
  decoder_class->drain = GST_DEBUG_FUNCPTR (gst_mpp_dec_drain);
  decoder_class->finish = GST_DEBUG_FUNCPTR (gst_mpp_dec_finish);
  decoder_class->set_format = GST_DEBUG_FUNCPTR (gst_mpp_dec_set_format);
  decoder_class->handle_frame = GST_DEBUG_FUNCPTR (gst_mpp_dec_handle_frame);

  gobject_class->set_property = GST_DEBUG_FUNCPTR (gst_mpp_dec_set_property);
  gobject_class->get_property = GST_DEBUG_FUNCPTR (gst_mpp_dec_get_property);
  g_object_class_install_property (gobject_class,
      PROP_CONVERSION_FALLBACK_FRAMES,
      g_param_spec_uint64 ("conversion-fallback-frames",
          "Conversion fallback frames",
          "Frames converted by the debug CPU-copy fallback", 0, G_MAXUINT64,
          0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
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
  g_object_class_install_property (gobject_class, PROP_CSC_FALLBACK_FRAMES,
      g_param_spec_uint64 ("csc-fallback-frames", "CSC fallback frames",
          "Frames submitted with an unexpressible CSC using the library default",
          0, G_MAXUINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

#ifdef HAVE_RGA
  if (!gst_mpp_use_rga ())
    goto no_rga;

  g_object_class_install_property (gobject_class, PROP_ROTATION,
      g_param_spec_enum ("rotation", "Rotation",
          "Rotation",
          GST_TYPE_MPP_DEC_ROTATION, DEFAULT_PROP_ROTATION,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (gobject_class, PROP_WIDTH,
      g_param_spec_uint ("width", "Width",
          "Width (0 = original)",
          0, G_MAXINT, DEFAULT_PROP_WIDTH,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (gobject_class, PROP_HEIGHT,
      g_param_spec_uint ("height", "Height",
          "Height (0 = original)",
          0, G_MAXINT, DEFAULT_PROP_HEIGHT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

no_rga:
#endif

  g_object_class_install_property (gobject_class, PROP_CROP_RECTANGLE,
      gst_param_spec_array ("crop-rectangle", "Crop Rectangle",
          "The crop rectangle ('<x, y, width, height>')",
          g_param_spec_int ("rect-value", "Rectangle Value",
              "One of x, y, width or height value.", 0, G_MAXINT, 0,
              G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS),
          G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS));

  env = g_getenv ("GST_MPP_DEC_DEFAULT_IGNORE_ERROR");
  if (env && !strcmp (env, "0"))
    DEFAULT_PROP_IGNORE_ERROR = FALSE;

  g_object_class_install_property (gobject_class, PROP_IGNORE_ERROR,
      g_param_spec_boolean ("ignore-error", "Ignore error",
          "Ignore MPP decode errors", DEFAULT_PROP_IGNORE_ERROR,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  env = g_getenv ("GST_MPP_DEC_DEFAULT_FAST_MODE");
  if (env && !strcmp (env, "0"))
    DEFAULT_PROP_FAST_MODE = FALSE;

  g_object_class_install_property (gobject_class, PROP_FAST_MODE,
      g_param_spec_boolean ("fast-mode", "Fast mode",
          "Enable MPP fast decode mode", DEFAULT_PROP_FAST_MODE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  env = g_getenv ("GST_MPP_DEC_DMA_FEATURE");
  if (env && !strcmp (env, "1"))
    DEFAULT_PROP_DMA_FEATURE = TRUE;

  g_object_class_install_property (gobject_class, PROP_DMA_FEATURE,
      g_param_spec_boolean ("dma-feature", "DMA feature",
          "Enable GST DMA feature", DEFAULT_PROP_DMA_FEATURE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  element_class->change_state = GST_DEBUG_FUNCPTR (gst_mpp_dec_change_state);
}
