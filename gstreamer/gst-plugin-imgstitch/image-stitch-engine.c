/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "image-stitch-engine.h"

#include <string.h>

#include <gst/allocators/allocators.h>
#include <gst/allocators/gstqtiallocator.h>
#include <gst/video/video.h>

#include <image_stitching.h>
#include <mesh_fusion.h>

#define GST_CAT_DEFAULT gst_image_stitch_engine_initialize_debug_category()

/// Number of temporary frames: index 0 holds the mask, the rest hold the
/// downscaled buffers.
#define GST_IMAGE_STITCH_NUM_TMP_FRAMES (GST_IMAGE_STITCH_N_INPUTS + 1)

struct _GstImageStitchEngine
{
  /// Image stitching handle.
  ImageStitchHandle handle;

  /// Mesh structures produced by homography estimation.
  mesh_t mesh[GST_IMAGE_STITCH_N_INPUTS];

  /// TRUE once the homography has been estimated.
  gboolean calibrated;

  /// Seam cutting parameters.
  ImageStitchProcParam stitchparam;

  /// Frames owning the mask and downscaled buffers.
  GstVideoFrame tmpframes[GST_IMAGE_STITCH_NUM_TMP_FRAMES];

  /// Mask buffer used by blending.
  ImageStitchBuff mask;

  /// Downscaled buffers used by blending.
  ImageStitchBuff dc[GST_IMAGE_STITCH_N_INPUTS];
};

static GstDebugCategory *
gst_image_stitch_engine_initialize_debug_category (void)
{
  static gsize catgonce = 0;

  if (g_once_init_enter (&catgonce)) {
    gsize catdone = (gsize) _gst_debug_category_new ("image-stitch-engine", 0,
        "Image stitching engine");
    g_once_init_leave (&catgonce, catdone);
  }
  return (GstDebugCategory *) catgonce;
}

static guint
get_opt_uint (const GstStructure * settings, const gchar * opt, guint dval)
{
  guint result = 0;
  return gst_structure_get_uint (settings, opt, &result) ? result : dval;
}

static gdouble
get_opt_double (const GstStructure * settings, const gchar * opt, gdouble dval)
{
  gdouble result = 0.0;
  return gst_structure_get_double (settings, opt, &result) ? result : dval;
}

static gboolean
gst_video_frame_to_stitch_buffer (const GstVideoFrame * vframe,
    ImageStitchBuff * buffer)
{
  GstMemory *mem = NULL;
  gint stride = 0;

  mem = gst_buffer_peek_memory (vframe->buffer, 0);
  if (mem == NULL || !gst_is_fd_memory (mem)) {
    GST_ERROR ("Buffer does not have FD memory");
    return FALSE;
  }

  memset (buffer, 0, sizeof (*buffer));

  stride = GST_VIDEO_FRAME_PLANE_STRIDE (vframe, 0);

  buffer->type = IWARP_IMG_TYPE_NV12;
  buffer->width = GST_VIDEO_FRAME_WIDTH (vframe);
  buffer->height = GST_VIDEO_FRAME_HEIGHT (vframe);
  buffer->stride = stride;
  buffer->stride_in_bytes = stride;
  buffer->scanline = GST_VIDEO_FRAME_PLANE_OFFSET (vframe, 1) / stride;
  buffer->buf_size = gst_buffer_get_size (vframe->buffer);
  buffer->buf = GST_VIDEO_FRAME_PLANE_DATA (vframe, 0);
  buffer->fd = gst_fd_memory_get_fd (mem);
  buffer->cached_buf = 0;

  return TRUE;
}

static gboolean
gst_video_frame_alloc (GstVideoFrame * frame, GstAllocator * allocator,
    gint width, gint height)
{
  GstBuffer *buffer = NULL;
  GstVideoInfo info = {};

  gst_video_info_set_format (&info, GST_VIDEO_FORMAT_NV12, width, height);

  buffer = gst_buffer_new_allocate (allocator, info.size, NULL);
  if (buffer == NULL) {
    GST_ERROR ("Failed to allocate %" G_GSIZE_FORMAT " byte engine buffer",
        info.size);
    return FALSE;
  }

  if (!gst_video_frame_map (frame, &info, buffer, GST_MAP_READWRITE)) {
    GST_ERROR ("Failed to map engine buffer");
    gst_buffer_unref (buffer);
    return FALSE;
  }

  gst_buffer_unref (buffer);
  return TRUE;
}

GstImageStitchEngine *
gst_image_stitch_engine_new (const GstStructure * settings)
{
  GstImageStitchEngine *engine = NULL;
  ImageStitchInitParam init_param = { 0, };
  ImageStitchStatus status = IMAGE_STITCH_OK;
  GstAllocator *allocator = NULL;
  gboolean success = FALSE;
  guint width = 0, height = 0, max_features = 0, edge = 0;
  gdouble contrast = 0.0;

  g_return_val_if_fail (settings != NULL, NULL);

  width = get_opt_uint (settings, GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_WIDTH, 0);
  height = get_opt_uint (settings, GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_HEIGHT, 0);
  if (width == 0 || height == 0) {
    GST_ERROR ("Invalid dimensions %ux%u in engine settings", width, height);
    return NULL;
  }

  max_features = get_opt_uint (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_MAX_FEATURES, 0);

  contrast = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_CONTRAST_THRESHOLD, 0.0);

  edge = get_opt_uint (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_EDGE_THRESHOLD, 0);

  engine = g_slice_new0 (GstImageStitchEngine);
  gst_image_stitch_engine_configure (engine, settings);

  init_param.max_feature_points = (gint) max_features;
  init_param.contrast_threshold = contrast;
  init_param.edge_threshold = (gint) edge;

  GST_INFO ("Image stitching engine ready: %ux%u video, "
    "feature detection (max %u points, contrast %.3f, edge filter %u)",
    width, height, max_features, contrast, edge);

  status = image_stitching_init (&engine->handle, &init_param);
  if (status != IMAGE_STITCH_OK) {
    GST_ERROR ("Failed to initialize image stitching, status: %d", status);
    goto fail;
  }

  allocator = gst_qti_allocator_new (GST_FD_MEMORY_FLAG_KEEP_MAPPED |
      GST_FD_MEMORY_FLAG_DONT_CLOSE);
  if (allocator == NULL) {
    GST_ERROR ("Failed to create QTI allocator");
    goto fail;
  }

  // Downscaled buffers are 1/4 of the frame size in each dimension.
  success = gst_video_frame_alloc (&engine->tmpframes[0], allocator,
      width, height);
  success &= gst_video_frame_alloc (&engine->tmpframes[1], allocator,
      width / 4, height / 4);
  success &= gst_video_frame_alloc (&engine->tmpframes[2], allocator,
      width / 4, height / 4);

  gst_object_unref (allocator);

  if (!success)
    goto fail;

  success = gst_video_frame_to_stitch_buffer (&engine->tmpframes[0],
      &engine->mask);
  success &= gst_video_frame_to_stitch_buffer (&engine->tmpframes[1],
      &engine->dc[0]);
  success &= gst_video_frame_to_stitch_buffer (&engine->tmpframes[2],
      &engine->dc[1]);

  if (!success)
    goto fail;

  return engine;

fail:
  gst_image_stitch_engine_free (engine);
  return NULL;
}

void
gst_image_stitch_engine_free (GstImageStitchEngine * engine)
{
  guint idx = 0;

  if (engine == NULL)
    return;

  if (engine->handle != NULL) {
    ImageStitchStatus status = image_stitching_deinit (engine->handle);

    if (status != IMAGE_STITCH_OK)
      GST_ERROR ("Failed to deinitialize image stitching, status: %d", status);
  }

  for (idx = 0; idx < GST_IMAGE_STITCH_NUM_TMP_FRAMES; idx++) {
    if (engine->tmpframes[idx].buffer != NULL)
      gst_video_frame_unmap (&engine->tmpframes[idx]);
  }

  g_slice_free (GstImageStitchEngine, engine);
  GST_INFO ("Image stitching engine freed");
}

gboolean
gst_image_stitch_engine_configure (GstImageStitchEngine * engine,
    const GstStructure * settings)
{
  g_return_val_if_fail (engine != NULL, FALSE);
  g_return_val_if_fail (settings != NULL, FALSE);

  engine->stitchparam.color_difference_sensitivity = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_COLOR_DIFF_SENSITIVITY,
      engine->stitchparam.color_difference_sensitivity);
  engine->stitchparam.seam_smoothness_weight = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_SEAM_SMOOTHNESS_WEIGHT,
      engine->stitchparam.seam_smoothness_weight);
  engine->stitchparam.boundary_avoidance_weight = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_BOUNDARY_AVOIDANCE_WEIGHT,
      engine->stitchparam.boundary_avoidance_weight);
  engine->stitchparam.seam_cost_improvement_ratio = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_SEAM_COST_IMPROVEMENT_RATIO,
      engine->stitchparam.seam_cost_improvement_ratio);
  engine->stitchparam.max_mean_seam_shift_ratio = get_opt_double (settings,
      GST_IMAGE_STITCH_ENGINE_OPT_MAX_MEAN_SEAM_SHIFT_RATIO,
      engine->stitchparam.max_mean_seam_shift_ratio);

  return TRUE;
}

GstFlowReturn
gst_image_stitch_engine_execute (GstImageStitchEngine * engine,
    const GstVideoFrame inframes[GST_IMAGE_STITCH_N_INPUTS],
    GstVideoFrame * outframe)
{
  ImageStitchBuffBundle bundle = { 0, };
  ImageStitchBuff in_buf[GST_IMAGE_STITCH_N_INPUTS] = { 0, };
  ImageStitchBuff out_buf = { 0, };
  ImageStitchStatus status = IMAGE_STITCH_OK;
  guint idx = 0;

  g_return_val_if_fail (engine != NULL, GST_FLOW_ERROR);
  g_return_val_if_fail (inframes != NULL, GST_FLOW_ERROR);

  for (idx = 0; idx < GST_IMAGE_STITCH_N_INPUTS; idx++) {
    if (!gst_video_frame_to_stitch_buffer (&inframes[idx], &in_buf[idx]))
      return GST_FLOW_ERROR;
  }

  if (!engine->calibrated) {
    GST_INFO ("Running homography estimation");

    bundle.unwarped_input_buf_1 = &in_buf[0];
    bundle.unwarped_input_buf_2 = &in_buf[1];
    bundle.dbg_seam = 0;

    status = image_stitching_homography_estimation (engine->handle, &bundle,
        &engine->mesh[0], &engine->mesh[1]);
    if (status != IMAGE_STITCH_OK) {
      GST_ERROR ("Homography estimation failed, status: %d", status);
      return GST_FLOW_ERROR;
    }

    engine->calibrated = TRUE;
    GST_INFO ("Homography estimation completed");
    // Calibration pair, no output frame is written.
    return GST_AGGREGATOR_FLOW_NEED_DATA;
  }

  g_return_val_if_fail (outframe != NULL, GST_FLOW_ERROR);

  if (!gst_video_frame_to_stitch_buffer (outframe, &out_buf))
    return GST_FLOW_ERROR;

  bundle.warped_input_buf_1 = &in_buf[0];
  bundle.warped_input_buf_2 = &in_buf[1];
  bundle.output_buf = &out_buf;
  bundle.mask_buf = &engine->mask;
  bundle.warped_input_buf_dc_1 = &engine->dc[0];
  bundle.warped_input_buf_dc_2 = &engine->dc[1];
  bundle.dbg_seam = 0;

  status = image_stitching_blending (engine->handle, &bundle,
      &engine->mesh[0], &engine->mesh[1], &engine->stitchparam);
  if (status != IMAGE_STITCH_OK) {
    GST_ERROR ("Blending failed, status: %d", status);
    return GST_FLOW_ERROR;
  }

  GST_LOG ("Blending completed");
  return GST_FLOW_OK;
}
