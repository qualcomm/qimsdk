/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "imagestitch.h"

#include <gst/allocators/allocators.h>
#include <gst/allocators/gstqtiallocator.h>
#include <gst/video/video.h>
#include <gst/video/gstvideoaggregator.h>
#include <gst/video/gstimagepool.h>
#include <gst/utils/common-utils.h>


#define GST_CAT_DEFAULT gst_image_stitch_debug
GST_DEBUG_CATEGORY (gst_image_stitch_debug);

#define gst_image_stitch_parent_class parent_class
G_DEFINE_TYPE (GstImageStitch, gst_image_stitch, GST_TYPE_VIDEO_AGGREGATOR);

#define IMAGE_STITCH_VIDEO_CAPS \
    "video/x-raw, " \
    "format = (string) NV12"

#define DEFAULT_PROP_MIN_BUFFERS                2
#define DEFAULT_PROP_MAX_BUFFERS                10

#define DEFAULT_PROP_MAX_FEATURE_POINTS         2000
#define DEFAULT_PROP_CONTRAST_THRESHOLD         0.05f
#define DEFAULT_PROP_EDGE_THRESHOLD             5

#define DEFAULT_PROP_COLOR_DIFF_SENSITIVITY     0.15f
#define DEFAULT_PROP_SEAM_SMOOTHNESS_WEIGHT     0.00f
#define DEFAULT_PROP_BOUNDARY_AVOIDANCE_WEIGHT  0.25f
#define DEFAULT_PROP_SEAM_COST_IMPROVEMENT      0.80f
#define DEFAULT_PROP_MAX_MEAN_SEAM_SHIFT        0.20f

enum
{
  PROP_0,
  PROP_MAX_FEATURE_POINTS,
  PROP_CONTRAST_THRESHOLD,
  PROP_EDGE_THRESHOLD,
  PROP_COLOR_DIFF_SENSITIVITY,
  PROP_SEAM_SMOOTHNESS_WEIGHT,
  PROP_BOUNDARY_AVOIDANCE_WEIGHT,
  PROP_SEAM_COST_IMPROVEMENT_RATIO,
  PROP_MAX_MEAN_SEAM_SHIFT_RATIO,
};

static GstStaticPadTemplate gst_image_stitch_left_sink_template =
    GST_STATIC_PAD_TEMPLATE ("left",
    GST_PAD_SINK,
    GST_PAD_ALWAYS,
    GST_STATIC_CAPS (IMAGE_STITCH_VIDEO_CAPS)
    );

static GstStaticPadTemplate gst_image_stitch_right_sink_template =
    GST_STATIC_PAD_TEMPLATE ("right",
    GST_PAD_SINK,
    GST_PAD_ALWAYS,
    GST_STATIC_CAPS (IMAGE_STITCH_VIDEO_CAPS)
    );

static GstStaticPadTemplate gst_image_stitch_src_template =
    GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC,
    GST_PAD_ALWAYS,
    GST_STATIC_CAPS (IMAGE_STITCH_VIDEO_CAPS)
    );

static gboolean
gst_image_stitch_release_pool (GstImageStitch * stitch)
{
  gboolean success = TRUE;

  if (stitch->outpool == NULL)
    return TRUE;

  if (!gst_buffer_pool_set_active (stitch->outpool, FALSE)) {
    GST_ERROR_OBJECT (stitch, "Failed to deactivate output pool");
    success = FALSE;
  }

  g_clear_pointer (&stitch->outpool, gst_object_unref);
  return success;
}

static GstBufferPool *
gst_image_stitch_create_pool (GstImageStitch * stitch, GstCaps * caps,
    const GstVideoInfo * info)
{
  GstBufferPool *pool = NULL;
  GstStructure *config = NULL;
  GstAllocator *allocator = NULL;

  pool = gst_image_buffer_pool_new ();
  if (pool == NULL) {
    GST_ERROR_OBJECT (stitch, "Failed to create image pool");
    return NULL;
  }

  allocator = gst_qti_allocator_new (GST_FD_MEMORY_FLAG_KEEP_MAPPED);
  if (allocator == NULL) {
    GST_ERROR_OBJECT (stitch, "Failed to create QTI allocator");
    gst_object_unref (pool);
    return NULL;
  }

  config = gst_buffer_pool_get_config (pool);
  gst_buffer_pool_config_set_params (config, caps, info->size,
      DEFAULT_PROP_MIN_BUFFERS, DEFAULT_PROP_MAX_BUFFERS);
  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
  gst_buffer_pool_config_add_option (config,
      GST_IMAGE_BUFFER_POOL_OPTION_KEEP_MAPPED);
  gst_object_unref (allocator);

  if (!gst_buffer_pool_set_config (pool, config)) {
    GST_ERROR_OBJECT (stitch, "Failed to set output pool configuration");
    gst_object_unref (pool);
    return NULL;
  }

  if (!gst_buffer_pool_set_active (pool, TRUE)) {
    GST_ERROR_OBJECT (stitch, "Failed to activate output pool");
    gst_object_unref (pool);
    return NULL;
  }

  return pool;
}

static gboolean
gst_image_stitch_decide_allocation (GstAggregator * agg, GstQuery * query)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (agg);
  GstVideoInfo info;
  GstBufferPool *pool = NULL;
  GstCaps *caps = NULL;

  gst_query_parse_allocation (query, &caps, NULL);
  if (caps == NULL || !gst_video_info_from_caps (&info, caps)) {
    GST_ERROR_OBJECT (stitch, "Invalid allocation caps");
    return FALSE;
  }

  if (!gst_image_stitch_release_pool (stitch)) {
    GST_ERROR_OBJECT (stitch, "Failed to release previous output pool");
    return FALSE;
  }

  pool = gst_image_stitch_create_pool (stitch, caps, &info);
  if (pool == NULL) {
    GST_ERROR_OBJECT (stitch, "Failed to create output buffer pool.");
    return FALSE;
  }
  stitch->outpool = pool;

  gst_query_add_allocation_pool (query, pool, info.size,
      DEFAULT_PROP_MIN_BUFFERS, DEFAULT_PROP_MAX_BUFFERS);

  return TRUE;
}

static gboolean
gst_image_stitch_negotiated_src_caps (GstAggregator * agg, GstCaps * caps)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (agg);
  GstVideoInfo info;
  GstStructure *settings = NULL;

  if (!gst_video_info_from_caps (&info, caps)) {
    GST_ERROR_OBJECT (stitch, "Invalid output caps %" GST_PTR_FORMAT, caps);
    return FALSE;
  }

  g_clear_pointer (&stitch->engine, gst_image_stitch_engine_free);
  stitch->outinfo = info;

  settings = gst_structure_new ("image-stitch-engine",
      GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_WIDTH, G_TYPE_UINT,
      GST_VIDEO_INFO_WIDTH (&info),
      GST_IMAGE_STITCH_ENGINE_OPT_VIDEO_HEIGHT, G_TYPE_UINT,
      GST_VIDEO_INFO_HEIGHT (&info),
      GST_IMAGE_STITCH_ENGINE_OPT_MAX_FEATURES, G_TYPE_UINT,
      (guint) stitch->max_feature_points,
      GST_IMAGE_STITCH_ENGINE_OPT_CONTRAST_THRESHOLD, G_TYPE_DOUBLE,
      (gdouble) stitch->contrast_threshold,
      GST_IMAGE_STITCH_ENGINE_OPT_EDGE_THRESHOLD, G_TYPE_UINT,
      (guint) stitch->edge_threshold,
      GST_IMAGE_STITCH_ENGINE_OPT_COLOR_DIFF_SENSITIVITY, G_TYPE_DOUBLE,
      (gdouble) stitch->color_diff_sensitivity,
      GST_IMAGE_STITCH_ENGINE_OPT_SEAM_SMOOTHNESS_WEIGHT, G_TYPE_DOUBLE,
      (gdouble) stitch->seam_smoothness_weight,
      GST_IMAGE_STITCH_ENGINE_OPT_BOUNDARY_AVOIDANCE_WEIGHT, G_TYPE_DOUBLE,
      (gdouble) stitch->boundary_avoidance_weight,
      GST_IMAGE_STITCH_ENGINE_OPT_SEAM_COST_IMPROVEMENT_RATIO, G_TYPE_DOUBLE,
      (gdouble) stitch->seam_cost_improvement_ratio,
      GST_IMAGE_STITCH_ENGINE_OPT_MAX_MEAN_SEAM_SHIFT_RATIO, G_TYPE_DOUBLE,
      (gdouble) stitch->max_mean_seam_shift_ratio,
      NULL);

  stitch->engine = gst_image_stitch_engine_new (settings);
  gst_structure_free (settings);

  if (stitch->engine == NULL) {
    GST_ERROR_OBJECT (stitch, "Failed to create the image stitching engine.");
    return FALSE;
  }

  GST_DEBUG_OBJECT (stitch, "Stitching engine created, negotiated caps %"
      GST_PTR_FORMAT, caps);

  return GST_AGGREGATOR_CLASS (parent_class)->negotiated_src_caps (agg, caps);
}

static GstFlowReturn
gst_image_stitch_create_output_buffer (GstVideoAggregator * vagg,
    GstBuffer ** outbuffer)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (vagg);

  if (stitch->outpool == NULL) {
    GST_ERROR_OBJECT (stitch, "Allocation not decided; no output pool");
    return GST_FLOW_NOT_NEGOTIATED;
  }

  if (gst_buffer_pool_acquire_buffer (stitch->outpool, outbuffer, NULL) !=
      GST_FLOW_OK) {
    GST_ERROR_OBJECT (stitch, "Failed to acquire output buffer");
    return GST_FLOW_ERROR;
  }

  return GST_FLOW_OK;
}

static GstFlowReturn
gst_image_stitch_aggregate_frames (GstVideoAggregator * vagg,
    GstBuffer * outbuffer)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (vagg);
  GstVideoFrame inframes[GST_IMAGE_STITCH_N_INPUTS] = { 0, };
  GstVideoFrame outframe = { 0, };
  GstFlowReturn ret = GST_FLOW_OK;
  gboolean success = FALSE;
  GList *l = NULL;
  guint idx = 0;

  for (l = GST_ELEMENT (vagg)->sinkpads; l != NULL; l = l->next, idx++) {
    GstVideoAggregatorPad *sinkpad = GST_VIDEO_AGGREGATOR_PAD (l->data);
    GstBuffer *inbuf = gst_video_aggregator_pad_get_current_buffer (sinkpad);

    // An ended input has no partner left, so no more pairs can be made.
    if (gst_aggregator_pad_is_eos (GST_AGGREGATOR_PAD (sinkpad))) {
      ret = GST_FLOW_EOS;
      goto cleanup;
    }

    // No synchronized frame available on this pad, nothing to stitch.
    if (inbuf == NULL) {
      ret = GST_AGGREGATOR_FLOW_NEED_DATA;
      GST_DEBUG_OBJECT (stitch, "No current buffer on %s",
          GST_PAD_NAME (sinkpad));
      goto cleanup;
    }

    success = gst_video_frame_map (&inframes[idx], &sinkpad->info, inbuf,
        GST_MAP_READ | GST_VIDEO_FRAME_MAP_FLAG_NO_REF);

    if (!success) {
      GST_WARNING_OBJECT (stitch, "Failed to map input buffer %u.", idx);
      ret = GST_FLOW_ERROR;
      goto cleanup;
    }
  }

  success = gst_video_frame_map (&outframe, &stitch->outinfo, outbuffer,
      GST_MAP_WRITE | GST_VIDEO_FRAME_MAP_FLAG_NO_REF);

  if (!success) {
    GST_WARNING_OBJECT (stitch, "Failed to map output buffer.");
    ret = GST_FLOW_ERROR;
    goto cleanup;
  }

  ret = gst_image_stitch_engine_execute (stitch->engine, inframes, &outframe);

  gst_video_frame_unmap (&outframe);

  if (ret != GST_FLOW_OK && ret != GST_AGGREGATOR_FLOW_NEED_DATA)
    GST_ERROR_OBJECT (stitch, "Image stitching failed.");

cleanup:
  for (idx = 0; idx < GST_IMAGE_STITCH_N_INPUTS; idx++) {
    if (inframes[idx].buffer == NULL)
      continue;

    gst_video_frame_unmap (&inframes[idx]);
  }

  return ret;
}

static void
gst_image_stitch_set_property (GObject * object, guint prop_id,
    const GValue * value, GParamSpec * pspec)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (object);
  GstState state = GST_STATE (stitch);
  const gchar *propname = g_param_spec_get_name (pspec);

  if (!GST_PROPERTY_IS_MUTABLE_IN_CURRENT_STATE (pspec, state)) {
    GST_WARNING_OBJECT (stitch, "Property '%s' change not supported in %s "
        "state!", propname, gst_element_state_get_name (state));
    return;
  }

  switch (prop_id) {
    case PROP_MAX_FEATURE_POINTS:
      stitch->max_feature_points = g_value_get_int (value);
      break;
    case PROP_CONTRAST_THRESHOLD:
      stitch->contrast_threshold = g_value_get_float (value);
      break;
    case PROP_EDGE_THRESHOLD:
      stitch->edge_threshold = g_value_get_int (value);
      break;
    case PROP_COLOR_DIFF_SENSITIVITY:
      stitch->color_diff_sensitivity = g_value_get_float (value);
      break;
    case PROP_SEAM_SMOOTHNESS_WEIGHT:
      stitch->seam_smoothness_weight = g_value_get_float (value);
      break;
    case PROP_BOUNDARY_AVOIDANCE_WEIGHT:
      stitch->boundary_avoidance_weight = g_value_get_float (value);
      break;
    case PROP_SEAM_COST_IMPROVEMENT_RATIO:
      stitch->seam_cost_improvement_ratio = g_value_get_float (value);
      break;
    case PROP_MAX_MEAN_SEAM_SHIFT_RATIO:
      stitch->max_mean_seam_shift_ratio = g_value_get_float (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
  }
}

static void
gst_image_stitch_get_property (GObject * object, guint prop_id,
    GValue * value, GParamSpec * pspec)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (object);

  switch (prop_id) {
    case PROP_MAX_FEATURE_POINTS:
      g_value_set_int (value, stitch->max_feature_points);
      break;
    case PROP_CONTRAST_THRESHOLD:
      g_value_set_float (value, stitch->contrast_threshold);
      break;
    case PROP_EDGE_THRESHOLD:
      g_value_set_int (value, stitch->edge_threshold);
      break;
    case PROP_COLOR_DIFF_SENSITIVITY:
      g_value_set_float (value, stitch->color_diff_sensitivity);
      break;
    case PROP_SEAM_SMOOTHNESS_WEIGHT:
      g_value_set_float (value, stitch->seam_smoothness_weight);
      break;
    case PROP_BOUNDARY_AVOIDANCE_WEIGHT:
      g_value_set_float (value, stitch->boundary_avoidance_weight);
      break;
    case PROP_SEAM_COST_IMPROVEMENT_RATIO:
      g_value_set_float (value, stitch->seam_cost_improvement_ratio);
      break;
    case PROP_MAX_MEAN_SEAM_SHIFT_RATIO:
      g_value_set_float (value, stitch->max_mean_seam_shift_ratio);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
  }
}

static void
gst_image_stitch_finalize (GObject * object)
{
  GstImageStitch *stitch = GST_IMAGE_STITCH (object);

  if (!gst_image_stitch_release_pool (stitch))
    GST_WARNING_OBJECT (stitch, "Output pool was not released cleanly");

  gst_image_stitch_engine_free (stitch->engine);

  G_OBJECT_CLASS (parent_class)->finalize (object);
}

static void
gst_image_stitch_class_init (GstImageStitchClass * klass)
{
  GObjectClass *gobject = G_OBJECT_CLASS (klass);
  GstElementClass *element = GST_ELEMENT_CLASS (klass);
  GstAggregatorClass *aggregator = GST_AGGREGATOR_CLASS (klass);
  GstVideoAggregatorClass *vaggregator = GST_VIDEO_AGGREGATOR_CLASS (klass);

  gobject->set_property =
      GST_DEBUG_FUNCPTR (gst_image_stitch_set_property);
  gobject->get_property =
      GST_DEBUG_FUNCPTR (gst_image_stitch_get_property);
  gobject->finalize = GST_DEBUG_FUNCPTR (gst_image_stitch_finalize);

  g_object_class_install_property (gobject, PROP_MAX_FEATURE_POINTS,
      g_param_spec_int ("max-feature-points", "Max Feature Points",
          "Maximum number of SIFT keypoints to detect",
          1, 10000, DEFAULT_PROP_MAX_FEATURE_POINTS,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject, PROP_CONTRAST_THRESHOLD,
      g_param_spec_float ("contrast-threshold", "Contrast Threshold",
          "SIFT contrast cutoff threshold",
          0.0f, 1.0f, DEFAULT_PROP_CONTRAST_THRESHOLD,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject, PROP_EDGE_THRESHOLD,
      g_param_spec_int ("edge-threshold", "Edge Threshold",
          "SIFT edge filter threshold",
          1, 100, DEFAULT_PROP_EDGE_THRESHOLD,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject, PROP_COLOR_DIFF_SENSITIVITY,
      g_param_spec_float ("color-diff-sensitivity",
          "Color Difference Sensitivity",
          "Seam cutting color difference sensitivity",
          0.0f, 10.0f, DEFAULT_PROP_COLOR_DIFF_SENSITIVITY,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject, PROP_SEAM_SMOOTHNESS_WEIGHT,
      g_param_spec_float ("seam-smoothness-weight", "Seam Smoothness Weight",
          "Seam cutting smoothness weight",
          0.0f, 10.0f, DEFAULT_PROP_SEAM_SMOOTHNESS_WEIGHT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject, PROP_BOUNDARY_AVOIDANCE_WEIGHT,
      g_param_spec_float ("boundary-avoidance-weight",
          "Boundary Avoidance Weight",
          "Seam cutting boundary avoidance weight",
          0.0f, 10.0f, DEFAULT_PROP_BOUNDARY_AVOIDANCE_WEIGHT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject,
      PROP_SEAM_COST_IMPROVEMENT_RATIO,
      g_param_spec_float ("seam-cost-improvement-ratio",
          "Seam Cost Improvement Ratio",
          "Seam cutting cost improvement ratio",
          0.0f, 1.0f, DEFAULT_PROP_SEAM_COST_IMPROVEMENT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  g_object_class_install_property (gobject,
      PROP_MAX_MEAN_SEAM_SHIFT_RATIO,
      g_param_spec_float ("max-mean-seam-shift-ratio",
          "Max Mean Seam Shift Ratio",
          "Maximum mean seam shift ratio",
          0.0f, 1.0f, DEFAULT_PROP_MAX_MEAN_SEAM_SHIFT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY));

  gst_element_class_set_static_metadata (element,
      "Image stitcher",
      "Filter/Editor/Video/Compositor",
      "Stitch two video streams into one panoramic frame",
      "QTI");

  gst_element_class_add_static_pad_template_with_gtype (element,
      &gst_image_stitch_left_sink_template, GST_TYPE_VIDEO_AGGREGATOR_PAD);
  gst_element_class_add_static_pad_template_with_gtype (element,
      &gst_image_stitch_right_sink_template, GST_TYPE_VIDEO_AGGREGATOR_PAD);
  gst_element_class_add_static_pad_template (element,
      &gst_image_stitch_src_template);

  aggregator->decide_allocation =
      GST_DEBUG_FUNCPTR (gst_image_stitch_decide_allocation);

  aggregator->negotiated_src_caps =
      GST_DEBUG_FUNCPTR (gst_image_stitch_negotiated_src_caps);

  vaggregator->create_output_buffer =
      GST_DEBUG_FUNCPTR (gst_image_stitch_create_output_buffer);

  vaggregator->aggregate_frames =
      GST_DEBUG_FUNCPTR (gst_image_stitch_aggregate_frames);

  GST_DEBUG_CATEGORY_INIT (gst_image_stitch_debug, "qtiimgstitch", 0,
      "QTI Image Stitching");
}

static void
gst_image_stitch_init (GstImageStitch * stitch)
{
  GstPadTemplate *templ = NULL;
  GstPad *pad = NULL;

  // Both sink pads are always present; create them explicitly.
  templ = gst_static_pad_template_get (&gst_image_stitch_left_sink_template);
  pad = g_object_new (GST_TYPE_VIDEO_AGGREGATOR_PAD,
      "name", "left", "direction", GST_PAD_SINK, "template", templ, NULL);

  gst_object_unref (templ);
  gst_element_add_pad (GST_ELEMENT (stitch), pad);

  templ = gst_static_pad_template_get (&gst_image_stitch_right_sink_template);
  pad = g_object_new (GST_TYPE_VIDEO_AGGREGATOR_PAD,
      "name", "right", "direction", GST_PAD_SINK, "template", templ, NULL);

  gst_object_unref (templ);
  gst_element_add_pad (GST_ELEMENT (stitch), pad);

  stitch->engine = NULL;
  stitch->outpool = NULL;
  gst_video_info_init (&stitch->outinfo);

  stitch->max_feature_points = DEFAULT_PROP_MAX_FEATURE_POINTS;
  stitch->contrast_threshold = DEFAULT_PROP_CONTRAST_THRESHOLD;
  stitch->edge_threshold = DEFAULT_PROP_EDGE_THRESHOLD;
  stitch->color_diff_sensitivity = DEFAULT_PROP_COLOR_DIFF_SENSITIVITY;
  stitch->seam_smoothness_weight = DEFAULT_PROP_SEAM_SMOOTHNESS_WEIGHT;
  stitch->boundary_avoidance_weight = DEFAULT_PROP_BOUNDARY_AVOIDANCE_WEIGHT;
  stitch->seam_cost_improvement_ratio = DEFAULT_PROP_SEAM_COST_IMPROVEMENT;
  stitch->max_mean_seam_shift_ratio = DEFAULT_PROP_MAX_MEAN_SEAM_SHIFT;
}

static gboolean
plugin_init (GstPlugin * plugin)
{
  return gst_element_register (plugin, "qtiimgstitch", GST_RANK_NONE,
      GST_TYPE_IMAGE_STITCH);
}

GST_PLUGIN_DEFINE (
    GST_VERSION_MAJOR,
    GST_VERSION_MINOR,
    qtiimgstitch,
    "QTI Image Stitching Plugin",
    plugin_init,
    PACKAGE_VERSION,
    PACKAGE_LICENSE,
    PACKAGE,
    PACKAGE_ORIGIN
  )
