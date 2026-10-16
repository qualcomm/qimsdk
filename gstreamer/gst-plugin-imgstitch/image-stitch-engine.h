/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef __GST_QTI_IMAGE_STITCH_ENGINE_H__
#define __GST_QTI_IMAGE_STITCH_ENGINE_H__

#include <gst/gst.h>
#include <gst/base/base.h>
#include <gst/video/video.h>

G_BEGIN_DECLS

/// Number of input streams the engine stitches.
#define GST_IMAGE_STITCH_N_INPUTS 2

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_WIDTH:
 *
 * #G_TYPE_UINT, width of the input frames.
 * Creation option, required by gst_image_stitch_engine_new().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_WIDTH \
  "GstImageStitchEngine.video-width"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_HEIGHT:
 *
 * #G_TYPE_UINT, height of the input frames.
 * Creation option, required by gst_image_stitch_engine_new().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_HEIGHT \
  "GstImageStitchEngine.video-height"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_MAX_FEATURES:
 *
 * #G_TYPE_UINT, maximum number of SIFT keypoints.
 * Creation option, consumed by gst_image_stitch_engine_new().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_MAX_FEATURES \
  "GstImageStitchEngine.max-feature-points"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_CONTRAST_THRESHOLD:
 *
 * #G_TYPE_FLOAT, SIFT contrast cutoff threshold.
 * Creation option, consumed by gst_image_stitch_engine_new().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_CONTRAST_THRESHOLD \
  "GstImageStitchEngine.contrast-threshold"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_EDGE_THRESHOLD:
 *
 * #G_TYPE_UINT, SIFT edge filter threshold.
 * Creation option, consumed by gst_image_stitch_engine_new().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_EDGE_THRESHOLD \
  "GstImageStitchEngine.edge-threshold"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_COLOR_DIFF_SENSITIVITY:
 *
 * #G_TYPE_FLOAT, seam cutting colour difference sensitivity.
 * Configuration option, consumed by gst_image_stitch_engine_configure().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_COLOR_DIFF_SENSITIVITY \
  "GstImageStitchEngine.color-difference-sensitivity"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_SEAM_SMOOTHNESS_WEIGHT:
 *
 * #G_TYPE_FLOAT, seam cutting smoothness weight.
 * Configuration option, consumed by gst_image_stitch_engine_configure().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_SEAM_SMOOTHNESS_WEIGHT \
  "GstImageStitchEngine.seam-smoothness-weight"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_BOUNDARY_AVOIDANCE_WEIGHT:
 *
 * #G_TYPE_FLOAT, seam cutting boundary avoidance weight.
 * Configuration option, consumed by gst_image_stitch_engine_configure().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_BOUNDARY_AVOIDANCE_WEIGHT \
  "GstImageStitchEngine.boundary-avoidance-weight"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_SEAM_COST_IMPROVEMENT_RATIO:
 *
 * #G_TYPE_FLOAT, seam cost improvement ratio.
 * Configuration option, consumed by gst_image_stitch_engine_configure().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_SEAM_COST_IMPROVEMENT_RATIO \
  "GstImageStitchEngine.seam-cost-improvement-ratio"

/**
 * GST_IMAGE_STITCH_ENGINE_OPT_MAX_MEAN_SEAM_SHIFT_RATIO:
 *
 * #G_TYPE_FLOAT, maximum mean seam shift ratio.
 * Configuration option, consumed by gst_image_stitch_engine_configure().
 */
#define GST_IMAGE_STITCH_ENGINE_OPT_MAX_MEAN_SEAM_SHIFT_RATIO \
  "GstImageStitchEngine.max-mean-seam-shift-ratio"

typedef struct _GstImageStitchEngine GstImageStitchEngine;

G_GNUC_INTERNAL GstImageStitchEngine *
gst_image_stitch_engine_new (const GstStructure * settings);

G_GNUC_INTERNAL void
gst_image_stitch_engine_free (GstImageStitchEngine * engine);

G_GNUC_INTERNAL gboolean
gst_image_stitch_engine_configure (GstImageStitchEngine * engine,
    const GstStructure * settings);

G_GNUC_INTERNAL GstFlowReturn
gst_image_stitch_engine_execute (GstImageStitchEngine * engine,
    const GstVideoFrame inframes[GST_IMAGE_STITCH_N_INPUTS],
    GstVideoFrame * outframe);

G_END_DECLS

#endif // __GST_QTI_IMAGE_STITCH_ENGINE_H__
