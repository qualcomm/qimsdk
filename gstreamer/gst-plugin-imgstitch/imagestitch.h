/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef __GST_QTI_IMAGE_STITCH_H__
#define __GST_QTI_IMAGE_STITCH_H__

#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/gstvideoaggregator.h>

#include "image-stitch-engine.h"

G_BEGIN_DECLS

#define GST_TYPE_IMAGE_STITCH (gst_image_stitch_get_type())
#define GST_IMAGE_STITCH(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), GST_TYPE_IMAGE_STITCH, GstImageStitch))
#define GST_IMAGE_STITCH_CLASS(klass) \
  (G_TYPE_CHECK_CLASS_CAST((klass), GST_TYPE_IMAGE_STITCH, GstImageStitchClass))
#define GST_IS_IMAGE_STITCH(obj) \
  (G_TYPE_CHECK_INSTANCE_TYPE((obj), GST_TYPE_IMAGE_STITCH))
#define GST_IS_IMAGE_STITCH_CLASS(klass) \
  (G_TYPE_CHECK_CLASS_TYPE((klass), GST_TYPE_IMAGE_STITCH))
#define GST_IMAGE_STITCH_CAST(obj) ((GstImageStitch *)(obj))

typedef struct _GstImageStitch GstImageStitch;
typedef struct _GstImageStitchClass GstImageStitchClass;

struct _GstImageStitch
{
  /// Inherited parent structure.
  GstVideoAggregator parent;

  /// Stitching engine.
  GstImageStitchEngine *engine;

  /// Output buffer pool.
  GstBufferPool *outpool;

  /// Negotiated video info.
  GstVideoInfo outinfo;

  /// Properties.
  gint max_feature_points;
  gint edge_threshold;
  gfloat contrast_threshold;
  gfloat color_diff_sensitivity;
  gfloat seam_smoothness_weight;
  gfloat boundary_avoidance_weight;
  gfloat seam_cost_improvement_ratio;
  gfloat max_mean_seam_shift_ratio;
};

struct _GstImageStitchClass
{
  /// Inherited parent structure.
  GstVideoAggregatorClass parent;
};

GType gst_image_stitch_get_type (void);

G_END_DECLS

#endif // __GST_QTI_IMAGE_STITCH_H__
