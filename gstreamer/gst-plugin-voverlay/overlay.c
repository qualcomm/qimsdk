/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "overlay.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include <gst/allocators/gstqtiallocator.h>
#include <gst/video/video-utils.h>
#include <gst/ml/ml-module-utils.h>
#include <gst/utils/common-utils.h>
#include <cairo/cairo.h>
#include <cairo/cairo-ft.h>
#include <fontconfig/fontconfig.h>
#include <gst/video/gstimagepool.h>

GST_DEBUG_CATEGORY (gst_overlay_debug);
#define GST_CAT_DEFAULT gst_overlay_debug

#define gst_overlay_parent_class parent_class
G_DEFINE_TYPE (GstVOverlay, gst_overlay, GST_TYPE_BASE_TRANSFORM);

#define GST_OVERLAY_VIDEO_FORMATS \
  "{ NV12, NV21, YUY2, RGBA, BGRA, ARGB, ABGR, RGBx, BGRx, xRGB, xBGR, RGB, BGR, NV12_Q08C }"

#define DEFAULT_MIN_BUFFERS         1
#define DEFAULT_MAX_BUFFERS         0

#define MAX_LABEL_LENGTH            48
#define LABEL_FONTSIZE              40

// Monospaced font, its glyph advance matches the (length * fontsize * 3 / 5)
// label width estimation used for the overlay blit dimensions.
#define DEFAULT_FONT_FAMILY         "Liberation Mono"

enum
{
  PROP_0,
  PROP_BBOXES,
  PROP_TIMESTAMPS,
  PROP_STRINGS,
  PROP_PRIVACY_MASKS,
  PROP_STATIC_IMAGES,
};

static GstCaps *
gst_overlay_sink_caps (void)
{
  static GstCaps *caps = NULL;
  static gsize inited = 0;

  if (g_once_init_enter (&inited)) {
    caps = gst_caps_from_string (GST_VIDEO_CAPS_MAKE (GST_OVERLAY_VIDEO_FORMATS));

    if (gst_gbm_qcom_backend_is_supported ()) {
      GstCaps *tmplcaps = gst_caps_from_string (
          GST_VIDEO_CAPS_MAKE_WITH_FEATURES (GST_CAPS_FEATURE_MEMORY_GBM,
              GST_OVERLAY_VIDEO_FORMATS));

      caps = gst_caps_make_writable (caps);
      gst_caps_append (caps, tmplcaps);
    }

    g_once_init_leave (&inited, 1);
  }
  return caps;
}

static GstCaps *
gst_overlay_src_caps (void)
{
  static GstCaps *caps = NULL;
  static gsize inited = 0;

  if (g_once_init_enter (&inited)) {
    caps = gst_caps_from_string (GST_VIDEO_CAPS_MAKE (GST_OVERLAY_VIDEO_FORMATS));

    if (gst_gbm_qcom_backend_is_supported ()) {
      GstCaps *tmplcaps = gst_caps_from_string (
          GST_VIDEO_CAPS_MAKE_WITH_FEATURES (GST_CAPS_FEATURE_MEMORY_GBM,
              GST_OVERLAY_VIDEO_FORMATS));

      caps = gst_caps_make_writable (caps);
      gst_caps_append (caps, tmplcaps);
    }

    g_once_init_leave (&inited, 1);
  }
  return caps;
}

static GstPadTemplate *
gst_overlay_sink_template (void)
{
  return gst_pad_template_new ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
      gst_overlay_sink_caps ());
}

static GstPadTemplate *
gst_overlay_src_template (void)
{
  return gst_pad_template_new ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
      gst_overlay_src_caps ());
}

static inline void
gst_video_blits_release (GstVideoBlits * blits)
{
  guint idx = 0;

  for (idx = 0; idx < gst_video_blits_size (blits); idx++) {
    GstVideoBlit *vblit = gst_video_blits_entry (blits, idx);
    GstBuffer *buffer = vblit->buffer;

    // If refcount is >1 then blit object has been cached, do not free the data.
    if (buffer != NULL && (GST_MINI_OBJECT_REFCOUNT_VALUE (buffer) > 1))
      continue;

    if (buffer != NULL)
      gst_buffer_unref (buffer);
  }

  gst_video_blits_unref (blits);
}

static inline void
gst_recalculate_dimensions (guint * width, guint * height, gint num, gint denum,
    guint scale)
{
  if (num > denum) {
    *width = GST_ROUND_UP_128 (*width / scale);
    *height = gst_util_uint64_scale_int (*width, denum, num);
  } else if (num < denum) {
    *height = GST_ROUND_UP_4 (*height / scale);
    *width = GST_ROUND_UP_128 (gst_util_uint64_scale_int (*height, num, denum));
    *height = gst_util_uint64_scale_int (*width, denum, num);
  } else {
    *width = GST_ROUND_UP_128 (*width / scale);
    *height = GST_ROUND_UP_4 (*height / scale);
  }
}

static inline void
gst_video_keypoints_calculate_region (GArray * keypoints, GstVideoRectangle * region)
{
  GstVideoKeypoint *kp = NULL;
  guint idx = 0;

  region->x = region->y = G_MAXINT;
  region->w = region->h = 0;

  // Find the coordinates of the rectangle in which the keypoints fit.
  for (idx = 0; idx < keypoints->len; idx++) {
    kp = &(g_array_index (keypoints, GstVideoKeypoint, idx));

    region->x = MIN (region->x, kp->x);
    region->y = MIN (region->y, kp->y);
    region->w = MAX (region->w, kp->x);
    region->h = MAX (region->h, kp->y);
  }

  // Adjust keypoints region with small margins.
  region->x -= 2;
  region->y -= 2;
  region->w -= region->x - 2;
  region->h -= region->y - 2;
}

static cairo_font_face_t *
gst_cairo_get_font_face (void)
{
  static cairo_font_face_t *fontface = NULL;
  static gsize inited = 0;
  FcPattern *pattern = NULL, *match = NULL;
  FcChar8 *filename = NULL;
  FcResult result = FcResultNoMatch;

  if (!g_once_init_enter (&inited))
    return fontface;

  pattern = FcPatternBuild (NULL, FC_FAMILY, FcTypeString, DEFAULT_FONT_FAMILY,
      FC_WEIGHT, FcTypeInteger, FC_WEIGHT_BOLD, NULL);

  if (pattern == NULL) {
    GST_ERROR ("Failed to create font pattern for '%s'!", DEFAULT_FONT_FAMILY);
    goto cleanup;
  }

  FcConfigSubstitute (NULL, pattern, FcMatchPattern);
  FcDefaultSubstitute (pattern);

  match = FcFontMatch (NULL, pattern, &result);
  FcPatternDestroy (pattern);

  if (match == NULL) {
    GST_ERROR ("No font found for '%s'!", DEFAULT_FONT_FAMILY);
    goto cleanup;
  }

  FcPatternGetString (match, FC_FILE, 0, &filename);
  GST_INFO ("Using font '%s' for family '%s'", filename, DEFAULT_FONT_FAMILY);

  // Explicitly resolved FreeType font face, avoids the fallback to Cairo's
  // built-in user font which is not thread safe on scaled font creation.
  fontface = cairo_ft_font_face_create_for_pattern (match);
  FcPatternDestroy (match);

  if (cairo_font_face_status (fontface) != CAIRO_STATUS_SUCCESS) {
    GST_ERROR ("Failed to create font face for '%s'!", DEFAULT_FONT_FAMILY);
    cairo_font_face_destroy (fontface);
    fontface = NULL;
  }

cleanup:
  g_once_init_leave (&inited, 1);
  return fontface;
}

static inline gboolean
gst_cairo_draw_text (cairo_t * context, guint color, gdouble x, gdouble y,
    gchar * text, gdouble fontsize)
{
  // Set color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));

  // Set the starting position of the bounding box text.
  cairo_move_to (context, x, (y + (fontsize * 4.0F / 5.0F)));

  // Draw text.
  cairo_set_font_size (context, fontsize);
  cairo_show_text (context, text);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_line (cairo_t * context, guint color, gdouble x, gdouble y,
     gdouble dx, gdouble dy, gdouble linewidth)
{
  // Set color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));

  // Set rectangle lines width.
  cairo_set_line_width (context, linewidth);

  cairo_move_to (context, x, y);
  cairo_line_to (context, dx, dy);

  cairo_stroke (context);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_rectangle (cairo_t * context, guint color, gdouble x, gdouble y,
    gdouble width, gdouble height, gdouble linewidth, gboolean filled,
    gboolean inverse)
{
  // Set color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));

  // Set rectangle lines width.
  cairo_set_line_width (context, linewidth);

  // Set rectangle position and dimensions.
  cairo_rectangle (context, x, y, width, height);

  if (inverse) {
    cairo_surface_t* surface = cairo_get_target (context);
    gint surface_width = cairo_image_surface_get_width (surface);
    gint surface_height = cairo_image_surface_get_height (surface);

    cairo_rectangle (context, 0, 0, surface_width, surface_height);
    cairo_set_fill_rule (context, CAIRO_FILL_RULE_EVEN_ODD);
  }

  if (filled)
    cairo_fill (context);
  else
    cairo_stroke (context);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_circle (cairo_t * context, guint color, gdouble x, gdouble y,
    gdouble radius, gdouble linewidth, gboolean filled, gboolean inverse)
{
  // Set color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));

  // Set rectangle lines width.
  cairo_set_line_width (context, linewidth);

  // Set circle position and dimensions.
  cairo_arc (context, x, y, radius, 0, 2 * G_PI);

  if (inverse) {
    cairo_surface_t* surface = cairo_get_target (context);
    gint surface_width = cairo_image_surface_get_width (surface);
    gint surface_height = cairo_image_surface_get_height (surface);

    cairo_rectangle (context, 0, 0, surface_width, surface_height);
    cairo_set_fill_rule (context, CAIRO_FILL_RULE_EVEN_ODD);
  }

  if (filled)
    cairo_fill (context);
  else
    cairo_stroke (context);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_polygon (cairo_t * context, guint color,
    gdouble coords[GST_VIDEO_POLYGON_MAX_POINTS * 2], guint n_coords,
    gdouble linewidth, gboolean filled, gboolean inverse)
{
  guint idx = 0;

  // Set polygon lines width.
  cairo_set_line_width (context, linewidth);

  cairo_move_to (context, coords[0], coords[1]);

  for (idx = 2; idx < n_coords; idx += 2)
    cairo_line_to (context, coords[idx], coords[idx + 1]);

  cairo_close_path (context);

  // Set color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));

  if (inverse) {
    cairo_surface_t* surface = cairo_get_target (context);
    gint surface_width = cairo_image_surface_get_width (surface);
    gint surface_height = cairo_image_surface_get_height (surface);

    cairo_rectangle (context, 0, 0, surface_width, surface_height);
    cairo_set_fill_rule (context, CAIRO_FILL_RULE_EVEN_ODD);
  }

  if (filled) {
    cairo_stroke_preserve (context);
    cairo_fill (context);
  } else {
    cairo_stroke (context);
  }

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_arrow (cairo_t * context, guint color, gdouble x, gdouble y,
    gdouble dx, gdouble dy, gdouble linewidth)
{
  gdouble a = 0.0, b = 0.0, angle = 0.0;

  // Set rectangle lines width.
  cairo_set_line_width (context, linewidth);

  // Draw arrow head with 20 degrees angles and length of 4 pixels.
  angle = atan2 (dy, dx) + G_PI;
  cairo_move_to (context, x, y);

  a = x + (linewidth / 2) * cos (angle - G_PI / 2.0);
  b = y + (linewidth / 2) * sin (angle - G_PI / 2.0);
  cairo_line_to (context, a, b);

  a = x + dx + (linewidth / 2) * cos (angle - G_PI / 2.0) + 4 * cos (angle);
  b = y + dy + (linewidth / 2) * sin (angle - G_PI / 2.0) + 4 * sin (angle);
  cairo_line_to (context, a, b);

  a = x + dx + 4 * cos (angle - G_PI / 9.0);
  b = y + dy + 4 * sin (angle - G_PI / 9.0);
  cairo_line_to (context, a, b);

  cairo_line_to (context, x + dx, y + dy);

  a = x + dx + 4 * cos (angle + G_PI / 9.0);
  b = y + dy + 4 * sin (angle + G_PI / 9.0);
  cairo_line_to (context, a, b);

  a = x + dx + (linewidth / 2) * cos (angle + G_PI / 2.0) + 4 * cos (angle);
  b = y + dy + (linewidth / 2) * sin (angle + G_PI / 2.0) + 4 * sin (angle);
  cairo_line_to (context, a, b);

  a = x + (linewidth / 2) * cos (angle + G_PI / 2.0);
  b = y + (linewidth / 2) * sin (angle + G_PI / 2.0);
  cairo_line_to (context, a, b);

  cairo_close_path (context);

  // Set black border color.
  cairo_set_source_rgba (context, 0.0, 0.0, 0.0, 1.0);
  cairo_stroke_preserve (context);

  // Set infill color.
  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));
  cairo_fill (context);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static inline gboolean
gst_cairo_draw_setup (GstVideoBlit * blit, GstVideoFrame * frame,
    cairo_surface_t ** surface, cairo_t ** context)
{
  cairo_font_face_t *fontface = NULL;
  cairo_font_options_t *options = NULL;
  cairo_format_t format;
  gboolean success = FALSE;

  // The default font face may resolve to Cairo's built-in user font which is
  // not thread safe on scaled font creation, never draw without own font.
  if ((fontface = gst_cairo_get_font_face ()) == NULL) {
    GST_ERROR ("No font face available!");
    return FALSE;
  }

  success = gst_video_frame_map (frame, blit->info, blit->buffer,
        GST_MAP_READWRITE | GST_VIDEO_FRAME_MAP_FLAG_NO_REF);

  if (!success) {
    GST_ERROR ("Failed to map buffer!");
    return FALSE;
  }

  switch (GST_VIDEO_FRAME_FORMAT (frame)) {
    // Cairo stores BGRA, red and blue are given to it in reverse order.
    case GST_VIDEO_FORMAT_RGBA:
      format = CAIRO_FORMAT_ARGB32;
      break;
    case GST_VIDEO_FORMAT_BGRx:
      format = CAIRO_FORMAT_RGB24;
      break;
    case GST_VIDEO_FORMAT_BGR16:
      format = CAIRO_FORMAT_RGB16_565;
      break;
    default:
      GST_ERROR ("Unsupported format: %s!",
          gst_video_format_to_string (GST_VIDEO_FRAME_FORMAT (frame)));
      gst_video_frame_unmap (frame);
      return FALSE;
  }

  *surface = cairo_image_surface_create_for_data (
      GST_VIDEO_FRAME_PLANE_DATA (frame, 0), format,
      GST_VIDEO_FRAME_WIDTH (frame), GST_VIDEO_FRAME_HEIGHT (frame),
      GST_VIDEO_FRAME_PLANE_STRIDE (frame, 0));
  g_return_val_if_fail (*surface, FALSE);

  *context = cairo_create (*surface);
  g_return_val_if_fail (*context, FALSE);

  // Set font.
  cairo_set_font_face (*context, fontface);
  cairo_set_antialias (*context, CAIRO_ANTIALIAS_BEST);

  // Set font options, BEST maps to LCD subpixel glyphs for FreeType fonts.
  options = cairo_font_options_create ();
  cairo_font_options_set_antialias (options, CAIRO_ANTIALIAS_GRAY);

  cairo_set_font_options (*context, options);
  cairo_font_options_destroy (options);

  // Clear any leftovers from previous operations.
  cairo_set_operator (*context, CAIRO_OPERATOR_CLEAR);
  cairo_paint (*context);
  // Flush to ensure all writing to the surface has been done.
  cairo_surface_flush (*surface);

  // Set operator to draw over the source.
  cairo_set_operator (*context, CAIRO_OPERATOR_OVER);
  // Mark the surface dirty so Cairo clears its caches.
  cairo_surface_mark_dirty (*surface);

  return TRUE;
}

static inline void
gst_cairo_draw_cleanup (GstVideoFrame * frame, cairo_surface_t * surface,
    cairo_t * context)
{
  // Flush to ensure all writing to the surface has been done.
  cairo_surface_flush (surface);

  gst_video_frame_unmap (frame);

  cairo_destroy (context);
  cairo_surface_destroy (surface);
}

static inline void
gst_overlay_update_rectangle_dimensions (GstVOverlay * overlay,
    const GstVideoInfo * vinfo, GstVideoRectangle * rectangle)
{
  gint width = 0, height = 0, num = 0, denum = 0;

  // Calculate the aspect ratio of the rectangle.
  gst_util_fraction_multiply (rectangle->w, rectangle->h, 1, 1, &num, &denum);

  // Initial values for width and height used for adjustment.
  width = GST_VIDEO_INFO_WIDTH (vinfo);
  height = GST_VIDEO_INFO_HEIGHT (vinfo);

  // Adjust the rectangle width & height so it is within the buffer dimensions.
  if ((rectangle->w <= width) && (rectangle->h <= height)) {
    width = rectangle->w;
    height = rectangle->h;
  } else if ((rectangle->w > width) && (rectangle->h <= height)) {
    // Width is set to the width of the frame, adjust height with aspect ratio.
    height = gst_util_uint64_scale_int (width, denum, num);
  } else if ((rectangle->w <= width) && (rectangle->h > height)) {
    // Height is set to the height of the frame, adjust width with aspect ratio.
    width = gst_util_uint64_scale_int (height, num, denum);
  } else if ((rectangle->w > width) && (rectangle->h > height)) {
    if (num > denum)
      height = gst_util_uint64_scale_int (width, denum, num);
    else if (num < denum)
      width = gst_util_uint64_scale_int (height, num, denum);
  }

  GST_TRACE_OBJECT (overlay, "Adjusted dimensions %dx%d --> %dx%d",
      rectangle->w, rectangle->h, width, height);

  // Set the adjusted dimensions.
  rectangle->w = width;
  rectangle->h = height;

  return;
}

static GstBufferPool *
gst_overlay_create_pool (GstVOverlay * overlay, GstCaps * caps)
{
  GstBufferPool *pool = NULL;
  GstStructure *config = NULL;
  GstAllocator *allocator = NULL;
  GstVideoInfo info = {0,};
  GstVideoAlignment align = {0,};

  if (!gst_video_info_from_caps (&info, caps)) {
    GST_ERROR_OBJECT (overlay, "Invalid caps %" GST_PTR_FORMAT, caps);
    return NULL;
  }

  if ((pool = gst_image_buffer_pool_new ()) == NULL) {
    GST_ERROR_OBJECT (overlay, "Failed to create image pool!");
    return NULL;
  }

  if (gst_caps_has_feature (caps, GST_CAPS_FEATURE_MEMORY_GBM)) {
    allocator = gst_fd_allocator_new ();
    GST_INFO_OBJECT (overlay, "Buffer pool uses GBM memory");
  } else {
    allocator = gst_qti_allocator_new (GST_FD_MEMORY_FLAG_KEEP_MAPPED);
    GST_INFO_OBJECT (overlay, "Buffer pool uses DMA memory");
  }

  if (allocator == NULL) {
    GST_ERROR_OBJECT (overlay, "Failed to create allocator");
    gst_clear_object (&pool);
    return NULL;
  }

  config = gst_buffer_pool_get_config (pool);

  gst_buffer_pool_config_set_allocator (config, allocator, NULL);
  g_object_unref (allocator);

  gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
  gst_buffer_pool_config_add_option (config,
      GST_IMAGE_BUFFER_POOL_OPTION_KEEP_MAPPED);

  if (!gst_video_retrieve_gpu_alignment (&info, &align)) {
    GST_ERROR_OBJECT (overlay, "Failed to get alignment!");
    gst_clear_object (&pool);
    return NULL;
  }

  gst_buffer_pool_config_add_option (config,
      GST_BUFFER_POOL_OPTION_VIDEO_ALIGNMENT);
  gst_buffer_pool_config_set_video_alignment (config, &align);

  gst_buffer_pool_config_set_params (config, caps, info.size,
      DEFAULT_MIN_BUFFERS, DEFAULT_MAX_BUFFERS);

  if (!gst_buffer_pool_set_config (pool, config)) {
    GST_WARNING_OBJECT (overlay, "Failed to set pool configuration!");
    gst_clear_object (&pool);
  }

  return pool;
}

static gboolean
gst_overlay_handle_classification_entry (GstVOverlay * overlay,
    cairo_t * context, GstVideoBlit * blit, GstClassLabel * label)
{
  gchar text[MAX_LABEL_LENGTH] = { 0, };
  GstVideoRectangle source = {0}, *destination = NULL;
  gdouble x = 1.0, y = 1.0, fontsize = LABEL_FONTSIZE;
  guint length = 0, color = 0xFFFFFFFF;
  gboolean success = TRUE;

  if (GST_COLOR_ALPHA (label->color) == 0)
    return success;

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  destination->w = source.w;
  destination->h = source.h;

  length = g_snprintf (text, MAX_LABEL_LENGTH, "%s",
      g_quark_to_string (label->name));

  color = label->color;

  GST_TRACE_OBJECT (overlay, "Label: %s, Color: 0x%X, Position: [%.2f %.2f],"
      " Fontsize: %.2f", text, color, x, y, fontsize);

  cairo_set_source_rgba (context, GST_FLOAT_COLOR_BLUE (color),
      GST_FLOAT_COLOR_GREEN (color), GST_FLOAT_COLOR_RED (color),
      GST_FLOAT_COLOR_ALPHA (color));
  cairo_paint (context);

  // Choose the best contrasting color to the background.
  color = GST_COLOR_ALPHA (color);
  color += ((GST_COLOR_RED (label->color) > 0x7F) ? 0x00 : 0xFF) << 8;
  color += ((GST_COLOR_GREEN (label->color) > 0x7F) ? 0x00 : 0xFF) << 16;
  color += ((GST_COLOR_BLUE (label->color) > 0x7F) ? 0x00 : 0xFF) << 24;

  success = gst_cairo_draw_text (context, color, x, y, text, fontsize);

  // Update the source and destination with the actual text dimensions.
  destination->w = source.w = ceil (length * fontsize * 3.0F / 5.0F);

  // The default value is for 1080p resolution, scale up/down based on that.
  destination->w *= (GST_VIDEO_INFO_HEIGHT (overlay->vinfo) / 1080.0F);
  destination->h *= (GST_VIDEO_INFO_HEIGHT (overlay->vinfo) / 1080.0F);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  gst_video_quadrilateral_from_rectangle (&(blit->source), &source);
  return success;
}

static gboolean
gst_overlay_handle_landmarks_entry (GstVOverlay * overlay, cairo_t * context,
    GstVideoBlit * blit, GArray * keypoints, GArray * links,
    gdouble matrix[3][3])
{
  GstVideoRectangle source = {0}, *destination = NULL;
  gdouble x = 0.0, y = 0.0, dx = 0.0, dy = 0.0, scale = 0.0, linewidth = 0.0;
  guint idx = 0;
  gboolean success = TRUE;

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  // Set the most appropriate box line width based on frame and box dimensions.
  gst_util_fraction_to_double (destination->w, source.w, &scale);
  linewidth = (scale > 1.0F) ? (4.0F / scale) : 4.0F;

  for (idx = 0; idx < keypoints->len; idx++) {
    GstVideoKeypoint *kp = &(g_array_index (keypoints, GstVideoKeypoint, idx));
    GstVideoPoint point = {0, };

    if (GST_COLOR_ALPHA (kp->color) == 0)
      continue;

    point = (GstVideoPoint) {kp->x, kp->y};

    if (matrix != NULL)
      gst_video_point_affine_transform (&point, matrix);

    x = (point.x - destination->x) / scale;
    y = (point.y - destination->y) / scale;

    GST_TRACE_OBJECT (overlay, "Keypoint: %s, Position: [%.2f %.2f], "
        "Confidence: %.2f, Color: 0x%X", g_quark_to_string (kp->name), x, y,
        kp->confidence, kp->color);

    success &=
        gst_cairo_draw_circle (context, kp->color, x, y, 2.0, linewidth, TRUE, FALSE);
  }

  for (idx = 0; (links != NULL) && (idx < links->len); idx++) {
    GstVideoKeypointLink *link = NULL;
    GstVideoKeypoint *l_kp = NULL, *r_kp = NULL;
    GstVideoPoint l_point = {0, }, r_point = {0, };

    link = &(g_array_index (links, GstVideoKeypointLink, idx));
    l_kp = &(g_array_index (keypoints, GstVideoKeypoint, link->s_kp_idx));
    r_kp = &(g_array_index (keypoints, GstVideoKeypoint, link->d_kp_idx));

    if (GST_COLOR_ALPHA (l_kp->color) == 0)
      continue;

    l_point = (GstVideoPoint) {l_kp->x, l_kp->y};
    r_point = (GstVideoPoint) {r_kp->x, r_kp->y};

    if (matrix != NULL) {
      gst_video_point_affine_transform (&l_point, matrix);
      gst_video_point_affine_transform (&r_point, matrix);
    }

    x = (l_point.x - destination->x) / scale;
    y = (l_point.y - destination->y) / scale;

    dx = (r_point.x - destination->x) / scale;
    dy = (r_point.y - destination->y) / scale;

    GST_TRACE_OBJECT (overlay, "Link: %s [%.2f %.2f] <---> %s [%.2f %.2f]",
        g_quark_to_string (l_kp->name), x, y, g_quark_to_string (r_kp->name),
        dx, dy);

    success &= gst_cairo_draw_line (context, l_kp->color, x, y, dx, dy, linewidth);
  }

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  return success;
}

static gboolean
gst_overlay_handle_colormask_entry (GstVOverlay * overlay, cairo_t * context,
    GstVideoBlit * blit, GArray * colormask, guint n_columns, guint n_rows,
    const GstVideoRectangle * region, gdouble matrix[3][3])
{
  cairo_surface_t *surface = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  guint idx = 0;

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  // The colormask is stored as RGBA, while cairo's ARGB32 surface format.
  for (idx = 0; idx < colormask->len; idx++) {
    g_array_index (colormask, guint32, idx) =
        GST_COLOR_TO_ABGR (g_array_index (colormask, guint32, idx));
  }

  surface = cairo_image_surface_create_for_data ((guchar *) colormask->data,
      CAIRO_FORMAT_ARGB32, n_columns, n_rows, (n_columns * 4));

  g_return_val_if_fail (
      CAIRO_STATUS_SUCCESS == cairo_surface_status (surface), FALSE);

  cairo_save (context);

  if (matrix != NULL) {
    cairo_matrix_t cairomatrix;
    gdouble scale[3][3] = {0}, normalize[3][3] = {0}, intermediary[3][3] = {0};
    gdouble combined[3][3] = {0}, wscale = 0.0, hscale = 0.0;

    // Native mask pixel -> mask's own untransformed absolute placement.
    normalize[0][0] = (gdouble) region->w / n_columns;
    normalize[1][1] = (gdouble) region->h / n_rows;
    normalize[0][2] = region->x;
    normalize[1][2] = region->y;
    normalize[2][2] = 1;

    // Absolute (post-matrix) coordinates -> local canvas coordinates.
    gst_util_fraction_to_double (destination->w, source.w, &wscale);
    gst_util_fraction_to_double (destination->h, source.h, &hscale);

    scale[0][0] = 1.0 / wscale;
    scale[1][1] = 1.0 / hscale;
    scale[0][2] = - (destination->x / wscale);
    scale[1][2] = - (destination->y / hscale);
    scale[2][2] = 1;

    gst_matrix_multiply (&matrix[0][0], &normalize[0][0], 9, &intermediary[0][0]);
    gst_matrix_multiply (&scale[0][0], &intermediary[0][0], 9, &combined[0][0]);

    // Map the 3x3 affine array to a cairo_matrix_t and apply it.
    cairo_matrix_init (&cairomatrix,
        combined[0][0], combined[1][0], combined[0][1],
        combined[1][1], combined[0][2], combined[1][2]
    );

    cairo_transform (context, &cairomatrix);
  } else {
    // Place the mask directly into the local canvas, scaling its resolution to fit.
    cairo_scale (context, (gdouble) source.w / n_columns,
        (gdouble) source.h / n_rows);
  }

  cairo_set_source_surface (context, surface, 0, 0);
  cairo_pattern_set_filter (cairo_get_source (context), CAIRO_FILTER_BILINEAR);
  cairo_pattern_set_extend (cairo_get_source (context), CAIRO_EXTEND_NONE);
  cairo_paint (context);

  cairo_restore (context);
  cairo_surface_destroy (surface);

  GST_TRACE_OBJECT (overlay, "Mask [%u %u] Source/Destination: [%d %d %d %d] "
      "-> [%d %d %d %d]", n_columns, n_rows, source.x, source.y, source.w,
      source.h, destination->x, destination->y, destination->w, destination->h);

  return (cairo_status (context) == CAIRO_STATUS_SUCCESS) ? TRUE : FALSE;
}

static gboolean
gst_overlay_handle_optclflow_entry (GstVOverlay * overlay, cairo_t * context,
    GstVideoBlit * blit, GArray * mvectors, GArray * stats)
{
  GstCvMotionVector *mvector = NULL;
  GstCvOptclFlowStats *cvstats = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  guint num = 0, color = 0xFFFFFFFF;
  gdouble x = 0.0, y = 0.0, dx = 0.0, dy = 0.0, xscale = 0.0, yscale = 0.0;

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  gst_util_fraction_to_double (GST_VIDEO_INFO_WIDTH (overlay->vinfo),
      GST_VIDEO_INFO_WIDTH (blit->info), &xscale);
  gst_util_fraction_to_double (GST_VIDEO_INFO_HEIGHT (overlay->vinfo),
      GST_VIDEO_INFO_HEIGHT (blit->info), &yscale);

  // Read every 6th 4x16 motion vector paxel due arrows density.
  for (num = 0; num < mvectors->len; num += 6) {
    mvector = &g_array_index (mvectors, GstCvMotionVector, num);

    if ((mvector->dx == 0) && (mvector->dy == 0))
      continue;

    if ((stats != NULL) && (stats->len != 0))
      cvstats = &g_array_index (stats, GstCvOptclFlowStats, num);

    if ((cvstats != NULL) && (cvstats->sad == 0) && (cvstats->variance == 0))
      continue;

    x = (mvector->x / xscale) + mvector->dx;
    y = (mvector->y / yscale) + mvector->dy;

    dx = (-1.0F) * mvector->dx;
    dy = (-1.0F) * mvector->dy;

    gst_cairo_draw_arrow (context, color, x, y, dx, dy, 1.0);
  }

  return TRUE;
}

static gboolean
gst_overlay_handle_detection_entry (GstVOverlay * overlay, cairo_t * context,
    GstVideoBlit * blit, guint color, gdouble matrix[3][3])
{
  GstVideoRectangle source = {0}, region = {0}, *destination = NULL;
  GstVideoQuadrilateral corners = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
  gdouble xscale = 0.0, yscale = 0.0, scale = 0.0, linewidth = 0.0;
  gboolean success = TRUE;

  if (GST_COLOR_ALPHA (color) == 0)
    return success;

  // Corners (a, b, c, d) of the detection box in absolute frame coordinates.
  corners.a.x = corners.b.x = blit->destination.x;
  corners.c.x = corners.d.x = blit->destination.x + blit->destination.w;
  corners.a.y = corners.c.y = blit->destination.y;
  corners.b.y = corners.d.y = blit->destination.y + blit->destination.h;

  if (matrix != NULL) {
    gst_video_point_affine_transform (&(corners.a), matrix);
    gst_video_point_affine_transform (&(corners.b), matrix);
    gst_video_point_affine_transform (&(corners.c), matrix);
    gst_video_point_affine_transform (&(corners.d), matrix);
  }

  // Region of the (possibly transformed) corners in absolute coordinates.
  gst_video_quadrilateral_to_rectangle (&corners, &region);

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  source.w = destination->w = region.w;
  source.h = destination->h = region.h;

  // Adjust bbox dimensions so that it fits inside the overlay frame.
  gst_overlay_update_rectangle_dimensions (overlay, blit->info, &source);
  gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

  destination->x = region.x;
  destination->y = region.y;

  // Set the most appropriate box line width based on frame and box dimensions.
  gst_util_fraction_to_double (destination->w, source.w, &scale);
  linewidth = (scale > 1.0F) ? (4.0F / scale) : 4.0F;

  GST_TRACE_OBJECT (overlay, "Rectangle: [%d %d %d %d], Color: 0x%X",
      region.x, region.y, region.w, region.h, color);

  // Map the corners from absolute frame space into the local canvas space.
  xscale = (gdouble) source.w / (gdouble) region.w;
  yscale = (gdouble) source.h / (gdouble) region.h;

  corners.a.x = (corners.a.x - region.x) * xscale;
  corners.a.y = (corners.a.y - region.y) * yscale;
  corners.b.x = (corners.b.x - region.x) * xscale;
  corners.b.y = (corners.b.y - region.y) * yscale;
  corners.c.x = (corners.c.x - region.x) * xscale;
  corners.c.y = (corners.c.y - region.y) * yscale;
  corners.d.x = (corners.d.x - region.x) * xscale;
  corners.d.y = (corners.d.y - region.y) * yscale;

  // Draw the (possibly transformed) box as its 4 edges: a-c, c-d, d-b, b-a.
  success = gst_cairo_draw_line (context, color, corners.a.x, corners.a.y,
      corners.c.x, corners.c.y, linewidth);
  success &= gst_cairo_draw_line (context, color, corners.c.x, corners.c.y,
      corners.d.x, corners.d.y, linewidth);
  success &= gst_cairo_draw_line (context, color, corners.d.x, corners.d.y,
      corners.b.x, corners.b.y, linewidth);
  success &= gst_cairo_draw_line (context, color, corners.b.x, corners.b.y,
      corners.a.x, corners.a.y, linewidth);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  return success;
}

static gboolean
gst_overlay_handle_bbox_entry (GstVOverlay * overlay, GstVideoBlit * blit,
    GstOverlayBBox * bbox)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  GstVideoFrame frame = {0,};
  gdouble scale = 0.0, linewidth = 0.0;
  guint color = 0;
  gboolean success = FALSE;

  success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  destination = &(blit->destination);

  destination->x = bbox->destination.x;
  destination->y = bbox->destination.y;

  source.x = source.y = 0;

  source.w = destination->w = bbox->destination.w;
  source.h = destination->h = bbox->destination.h;

  color = bbox->color;

  // Adjust bbox dimensions so that it fits inside the overlay frame.
  gst_overlay_update_rectangle_dimensions (overlay, blit->info, &source);
  gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  // Set the most appropriate box line width based on frame and box dimensions.
  gst_util_fraction_to_double (destination->w, source.w, &scale);
  linewidth = (scale > 1.0F) ? (4.0F / scale) : 4.0F;

  GST_TRACE_OBJECT (overlay, "Rectangle: [%d %d %d %d], Color: 0x%X",
      source.x, source.y, source.w, source.h, color);

  success = gst_cairo_draw_rectangle (context, color, source.x, source.y,
      source.w, source.h, linewidth, FALSE, FALSE);

  gst_cairo_draw_cleanup (&frame, surface, context);

  return success;
}

static gboolean
gst_overlay_handle_timestamp_entry (GstVOverlay * overlay, GstVideoBlit * blit,
    GstOverlayTimestamp * timestamp)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  GstVideoFrame frame = {0,};
  gchar *text = NULL;
  gdouble fontsize = 0.0, n_chars = 0.0, scale = 0.0;
  guint color = 0;
  gboolean success = FALSE;

  success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  destination->x = timestamp->position.x;
  destination->y = timestamp->position.y;

  destination->w = GST_VIDEO_INFO_WIDTH (blit->info);
  destination->h = GST_VIDEO_INFO_HEIGHT (blit->info);

  fontsize = timestamp->fontsize;
  color = timestamp->color;

  switch (timestamp->type) {
    case GST_OVERLAY_TIMESTAMP_DATE_TIME:
    {
      GDateTime *datetime = g_date_time_new_now_local ();
      text = g_date_time_format (datetime, timestamp->format);
      g_date_time_unref (datetime);
      break;
    }
    case GST_OVERLAY_TIMESTAMP_PTS_DTS:
    {
      GstClockTime time = GST_BUFFER_DTS_IS_VALID (blit->buffer) ?
          GST_BUFFER_DTS (blit->buffer) : GST_BUFFER_PTS (blit->buffer);

      text = g_strdup_printf ("%" GST_TIME_FORMAT, GST_TIME_ARGS (time));
      break;
    }
    default:
      GST_ERROR_OBJECT (overlay, "Unknown timestamp type %d!", timestamp->type);
      return FALSE;
  }

  n_chars = strlen (text);

  // Limit the fontsize if it is not possible to put the text in the buffer.
  fontsize =
      MIN ((GST_VIDEO_INFO_WIDTH (blit->info) / n_chars) * 5.0 / 3.0, fontsize);

  if ((GST_VIDEO_INFO_HEIGHT (blit->info) / fontsize) < 1.0)
    fontsize = GST_VIDEO_INFO_HEIGHT (blit->info);

  // Calculate the scale factor, will be use to update destination rectangle.
  scale = timestamp->fontsize / fontsize;

  // Scale destination rectangle dimensions in order to match the set fontsize.
  destination->w *= (scale > 1.0) ? scale : 1;
  destination->h *= (scale > 1.0) ? scale : 1;

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  GST_TRACE_OBJECT (overlay, "String: '%s', Color: 0x%X, Position: [%d %d]",
      text, timestamp->color, timestamp->position.x, timestamp->position.y);

  success = gst_cairo_draw_text (context, color, 0.0, 0.0, text, fontsize);
  g_free (text);

  gst_cairo_draw_cleanup (&frame, surface, context);

  return success;
}

static gboolean
gst_overlay_handle_string_entry (GstVOverlay * overlay, GstVideoBlit * blit,
    GstOverlayString * string)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  GstVideoFrame frame = {0,};
  gchar *text = NULL;
  gdouble fontsize = 0.0, n_chars = 0.0, scale = 0.0;
  guint color = 0;
  gboolean success = FALSE;

  success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
  destination = &(blit->destination);

  destination->x = string->position.x;
  destination->y = string->position.y;

  destination->w = GST_VIDEO_INFO_WIDTH (blit->info);
  destination->h =  GST_VIDEO_INFO_HEIGHT (blit->info);

  fontsize = string->fontsize;
  color = string->color;

  text = string->contents;
  n_chars = strlen (text);

  // Limit the fontsize if it is not possible to put the text in the buffer.
  fontsize =
      MIN ((GST_VIDEO_INFO_WIDTH (blit->info) / n_chars) * 5.0 / 3.0, fontsize);

  if ((GST_VIDEO_INFO_HEIGHT (blit->info) / fontsize) < 1.0)
    fontsize =  GST_VIDEO_INFO_HEIGHT (blit->info);

  // Calculate the scale factor, will be use to update destination rectangle.
  scale = string->fontsize / fontsize;

  // Scale destination rectangle dimensions in order to match the set fontsize.
  destination->w *= (scale > 1.0) ? scale : 1;
  destination->h *= (scale > 1.0) ? scale : 1;

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  GST_TRACE_OBJECT (overlay, "String: '%s', Color: 0x%X, Position: [%d %d]",
      string->contents, string->color, string->position.x,
      string->position.y);

  success = gst_cairo_draw_text (context, color, 0.0, 0.0, text, fontsize);

  gst_cairo_draw_cleanup (&frame, surface, context);

  return success;
}

static gboolean
gst_overlay_handle_mask_entry (GstVOverlay * overlay, GstVideoBlit * blit,
    GstOverlayMask * mask)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  gdouble x = 0.0, y = 0.0, linewidth = 0.0, scale = 0.0;
  GstVideoFrame frame = {0,};
  guint color = 0;
  gboolean success = FALSE, infill = TRUE, inverse=FALSE;

  success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  destination = &(blit->destination);

  switch (mask->type) {
    case GST_OVERLAY_MASK_RECTANGLE:
      source.w = destination->w = mask->dims.rectangle.w;
      source.h = destination->h = mask->dims.rectangle.h;

      destination->x = mask->dims.rectangle.x;
      destination->y = mask->dims.rectangle.y;
      break;
    case GST_OVERLAY_MASK_CIRCLE:
      source.w = destination->w = mask->dims.circle.radius * 2;
      source.h = destination->h = mask->dims.circle.radius * 2;

      destination->x = mask->dims.circle.x - mask->dims.circle.radius;
      destination->y = mask->dims.circle.y - mask->dims.circle.radius;
      break;
    case GST_OVERLAY_MASK_POLYGON:
      source.w = destination->w = mask->dims.polygon.region.w;
      source.h = destination->h = mask->dims.polygon.region.h;

      destination->x = mask->dims.polygon.region.x;
      destination->y = mask->dims.polygon.region.y;
      break;
    default:
      GST_ERROR_OBJECT (overlay, "Unknown privacy mask type %d!", mask->type);
      return FALSE;
  }

  color = mask->color;
  infill = mask->infill;
  inverse = mask->inverse;

  if (inverse) {
    destination->x = destination->y = 0;
    destination->w = GST_VIDEO_INFO_WIDTH (overlay->vinfo);
    destination->h = GST_VIDEO_INFO_HEIGHT (overlay->vinfo);

    if (destination->w > destination->h)
      source.h = (source.w * destination->h) / destination->w;
    else if (destination->w < destination->h)
      source.w = (source.h * destination->w) / destination->h;
  }

  // Adjust mask source dimensions so that it fits inside the overlay frame.
  gst_overlay_update_rectangle_dimensions (overlay,  blit->info, &source);
  gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  // Set the most appropriate box line width based on frame and box dimensions.
  gst_util_fraction_to_double (destination->w, source.w, &scale);
  linewidth = (scale > 1.0F) ? (4.0F / scale) : 4.0F;

  if (GST_OVERLAY_MASK_RECTANGLE == mask->type) {
    gdouble width = 0.0, height = 0.0;

    if (inverse) {
      x = (mask->dims.rectangle.x - destination->x) / scale;
      y = (mask->dims.rectangle.y - destination->y) / scale;
      width = mask->dims.rectangle.w / scale;
      height = mask->dims.rectangle.h / scale;
    } else {
      width = source.w;
      height = source.h;
    }

    GST_TRACE_OBJECT (overlay, "Rectangle: [%.2f %.2f %.2f %.2f], Color: 0x%X",
        x, y, width, height, color);

    success = gst_cairo_draw_rectangle (context, color, x, y, width, height,
        linewidth, infill, inverse);
  } else if (GST_OVERLAY_MASK_CIRCLE == mask->type) {
    gdouble radius = 0.0;

    if (inverse) {
      x = (mask->dims.circle.x - destination->x) / scale;
      y = (mask->dims.circle.y - destination->y) / scale;
      radius = mask->dims.circle.radius / scale;
    } else {
      radius = source.w / 2.0;
      x = y = radius;
    }

    GST_TRACE_OBJECT (overlay, "Circle: [%.2f %.2f %.2f], Color: 0x%X", x, y,
        radius, color);

    success = gst_cairo_draw_circle (context, color, x, y, radius,
        linewidth, infill, inverse);
  } else if (GST_OVERLAY_MASK_POLYGON == mask->type) {
    gdouble coords[GST_VIDEO_POLYGON_MAX_POINTS * 2];
    guint idx = 0, num = 0, n_coords = 0;

    n_coords = mask->dims.polygon.n_points * 2;

    for (idx = 0; idx < mask->dims.polygon.n_points; idx++, num += 2) {
      coords[num] = (mask->dims.polygon.points[idx].x - destination->x) / scale;
      coords[num + 1] = (mask->dims.polygon.points[idx].y - destination->y) / scale;

      GST_TRACE_OBJECT (overlay, "Polygon: [%.2f %.2f], Color: 0x%X",
          coords[num], coords[num + 1], color);
    }

    success = gst_cairo_draw_polygon (context, color, coords, n_coords,
        linewidth, infill, inverse);
  }

  gst_cairo_draw_cleanup (&frame, surface, context);

  return success;
}

static gboolean
gst_overlay_handle_image_entry (GstVOverlay * overlay, GstVideoBlit * blit,
    GstOverlayImage * simage)
{
  GstVideoFrame vframe;
  GError *error = NULL;
  gchar *contents = NULL, *data = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  gsize length = 0;
  gint x = 0, y = 0, num = 0, id = 0;
  gboolean success = FALSE;

  if (!gst_video_frame_map (&vframe, blit->info, blit->buffer,
      GST_MAP_READWRITE | GST_VIDEO_FRAME_MAP_FLAG_NO_REF)) {
    GST_ERROR_OBJECT (overlay, "Failed to map buffer!");
    return FALSE;
  }

  source.w = simage->width;
  source.h = simage->height;

  blit->destination = simage->destination;
  destination = &(blit->destination);

  GST_TRACE_OBJECT (overlay, "Source/Destination Rectangles: [%d %d %d %d] -> "
      "[%d %d %d %d]", source.x, source.y, source.w, source.h,
      destination->x, destination->y, destination->w, destination->h);

  gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

  // Load static image file contents in case it was not already loaded.
  if ((simage->width <= 0) || (simage->height <= 0)) {
    GST_ERROR_OBJECT (overlay, "Invalid static image resolution %dx%d!",
        simage->width, simage->height);
    goto cleanup;
  } else if (simage->width > GST_VIDEO_FRAME_WIDTH (&vframe)) {
    GST_ERROR_OBJECT (overlay, "Static image width (%u) is greater than the "
        "frame width (%u)!", simage->width, GST_VIDEO_FRAME_WIDTH (&vframe));
    goto cleanup;
  } else if (simage->height > GST_VIDEO_FRAME_HEIGHT (&vframe)) {
    GST_ERROR_OBJECT (overlay, "Static image height (%u) is greater than the "
        "frame height (%u)!", simage->height, GST_VIDEO_FRAME_HEIGHT (&vframe));
    goto cleanup;
  }

  if (!g_file_test (simage->path, G_FILE_TEST_IS_REGULAR)) {
    GST_ERROR_OBJECT (overlay, "Static image path '%s' is not a regular file!",
        simage->path);
    goto cleanup;
  }

  if (!g_file_get_contents (simage->path, &contents, &length, &error)) {
    GST_WARNING_OBJECT (overlay, "Failed to load static image file '%s', "
        "error: %s!", simage->path, GST_STR_NULL (error->message));

    g_clear_error (&error);
    goto cleanup;
  }

  if (length < (gsize) simage->width * simage->height * 4) {
    GST_ERROR_OBJECT (overlay, "Static image file '%s' is too small for %dx%d!",
        simage->path, simage->width, simage->height);
    goto cleanup;
  }

  data = GST_VIDEO_FRAME_PLANE_DATA (&vframe, 0);

  // The file is BGRA and the overlay buffer RGBA.
  for (y = 0; y < simage->height; y++) {
    id = y * GST_VIDEO_FRAME_PLANE_STRIDE (&vframe, 0);

    for (x = 0; x < simage->width; x++, id += 4, num += 4) {
      data[id] = contents[num + 2];
      data[id + 1] = contents[num + 1];
      data[id + 2] = contents[num];
      data[id + 3] = contents[num + 3];
    }
  }

  success = TRUE;

cleanup:
  g_free (contents);
  gst_video_frame_unmap (&vframe);

  return success;
}

static gboolean
gst_overlay_video_blit_initialize (GstVOverlay * overlay, guint ovltype,
    GstVideoBlit * blit)
{
  GstBufferPool *pool = NULL;
  GstVideoInfo *info = NULL;
  GstBuffer *buffer = NULL;
  GstVideoMeta *vmeta = NULL;

  pool = overlay->ovlpools[ovltype];
  info = overlay->ovlinfos[ovltype];

  if (!gst_buffer_pool_is_active (pool) &&
      !gst_buffer_pool_set_active (pool, TRUE)) {
    GST_ERROR_OBJECT (overlay, "Failed to activate overlay buffer pool!");
    return FALSE;
  }

  if (gst_buffer_pool_acquire_buffer (pool, &buffer, NULL) != GST_FLOW_OK) {
    GST_ERROR_OBJECT (overlay, "Failed to acquire overlay buffer!");
    return FALSE;
  }

  blit->mask = (GST_VIDEO_CONVERTER_MASK_SOURCE | GST_VIDEO_CONVERTER_MASK_DESTINATION);
  vmeta = gst_buffer_get_video_meta (buffer);

  if (!gst_video_info_modify_with_meta (info, vmeta)) {
    GST_ERROR_OBJECT (overlay, "Failed to modify info with video meta");
    return FALSE;
  }

  blit->buffer = buffer;
  blit->info = info;
  blit->alpha = G_MAXUINT8;

  // Initialize the blit source rectangle.
  blit->source.a.x = blit->source.a.y = 0;
  blit->source.b.x = blit->source.c.y = 0;
  blit->source.c.x = blit->source.d.x = GST_VIDEO_INFO_WIDTH (blit->info);
  blit->source.b.y = blit->source.d.y = GST_VIDEO_INFO_HEIGHT (blit->info);

  // Initialize the blit destination rectangle.
  blit->destination.x = blit->destination.y = 0;
  blit->destination.w = GST_VIDEO_INFO_WIDTH (overlay->vinfo);
  blit->destination.h = GST_VIDEO_INFO_HEIGHT (overlay->vinfo);

  return TRUE;
}

static gboolean
gst_overlay_draw_detection_rectangle (GstVOverlay * overlay,
    GstVideoBlit * vblit, GstBuffer * outbuffer, const gint id,
    GstVideoRectangle * region, GstStructure * objparam)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstMeta *submeta = NULL;
  gpointer substate = NULL;
  GstStructure *xtraparams = NULL;
  GstVideoFrame frame = {0,};
  gdouble matrix[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  guint color = 0xFF0000FF;
  gboolean success = TRUE, haslndmrks = FALSE, correction = FALSE;

  success = gst_overlay_video_blit_initialize (overlay,
      GST_OVERLAY_TYPE_DETECTION, vblit);
  g_return_val_if_fail (success, FALSE);

  success = gst_cairo_draw_setup (vblit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  if (objparam != NULL) {
    const GValue *value = gst_structure_get_value (objparam, "xtraparams");

    if (value != NULL)
      xtraparams = GST_STRUCTURE (g_value_get_boxed (value));

    gst_structure_get_uint (objparam, "color", &color);
  }

  // Initialize the destination region to the ROI meta dimensions.
  vblit->destination = *region;

  // Check for affine matrix produced from postprocess module.
  correction =
      gst_structure_get_matrix (xtraparams, "rectangle-affine-matrix", matrix);

  success &= gst_overlay_handle_detection_entry (overlay, context, vblit,
      color, correction ? matrix : NULL);

  // Process all landmarks metas derived from this ROI in the same blit.
  while ((submeta = gst_buffer_iterate_meta_filtered (outbuffer, &substate,
              GST_VIDEO_LANDMARKS_META_API_TYPE)) != NULL) {
    GstVideoLandmarksMeta *lmkmeta = GST_VIDEO_LANDMARKS_META_CAST (submeta);

    if (lmkmeta->parent_id != id)
      continue;

    // Check for inverse matrix produced from preprocess.
    correction = gst_structure_get_matrix (
        lmkmeta->xtraparams, "inverse-affine-matrix", matrix);

    success &= gst_overlay_handle_landmarks_entry (overlay, context, vblit,
        lmkmeta->keypoints, lmkmeta->links, correction ? matrix : NULL);
    haslndmrks = TRUE;
  }

  substate = NULL;

  // Process all segmentation metas derived from this ROI in the same blit.
  while ((submeta = gst_buffer_iterate_meta_filtered (outbuffer, &substate,
              GST_VIDEO_SEGMENTATION_META_API_TYPE)) != NULL) {
    GstVideoSegmentationMeta *segmeta =
        GST_VIDEO_SEGMENTATION_META_CAST (submeta);

    if (segmeta->parent_id != id)
      continue;

    // Check for inverse matrix produced from preprocess.
    correction = gst_structure_get_matrix (
        segmeta->xtraparams, "inverse-affine-matrix", matrix);

    success &= gst_overlay_handle_colormask_entry (overlay, context, vblit,
        segmeta->colormask, segmeta->n_columns, segmeta->n_rows, region,
        correction ? matrix : NULL);
  }

  substate = NULL;

  // Process all video depth metas derived from this ROI in the same blit.
  while ((submeta = gst_buffer_iterate_meta_filtered (outbuffer, &substate,
              GST_VIDEO_DEPTH_META_API_TYPE)) != NULL) {
    GstVideoDepthMeta *depthmeta = GST_VIDEO_DEPTH_META_CAST (submeta);

    if (depthmeta->parent_id != id)
      continue;

    // Check for inverse matrix produced from preprocess.
    correction = gst_structure_get_matrix (
        depthmeta->xtraparams, "inverse-affine-matrix", matrix);

    success &= gst_overlay_handle_colormask_entry (overlay, context, vblit,
        depthmeta->colormask, depthmeta->n_columns, depthmeta->n_rows, region,
        correction ? matrix : NULL);
  }

  // Process any additional landmarks if present.
  if (!haslndmrks && (objparam != NULL) &&
      gst_structure_has_field (objparam, "landmarks")) {
    GArray *keypoints = NULL;

    // Check for inverse matrix produced from preprocess.
    correction =
        gst_structure_get_matrix (xtraparams, "inverse-affine-matrix", matrix);

    gst_structure_get (objparam, "landmarks", G_TYPE_ARRAY, &keypoints, NULL);

    success &= gst_overlay_handle_landmarks_entry (overlay, context, vblit,
        keypoints, NULL, correction ? matrix : NULL);

    g_array_unref (keypoints);
  }

  gst_cairo_draw_cleanup (&frame, surface, context);
  return success;
}

static gboolean
gst_overlay_draw_detection_label (GstVOverlay * overlay, GstVideoBlit * vblit,
    GstBuffer * outbuffer, const gint id, GQuark name, GstStructure * objparam)
{
  cairo_surface_t *surface = NULL;
  cairo_t *context = NULL;
  GstMeta *submeta = NULL;
  gpointer substate = NULL;
  GstVideoFrame frame = {0,};
  GstClassLabel label = { 0, };
  gboolean success = TRUE;

  success = gst_overlay_video_blit_initialize (overlay,
      GST_OVERLAY_TYPE_CLASSIFICATION, vblit);
  g_return_val_if_fail (success, FALSE);

  success = gst_cairo_draw_setup (vblit, &frame, &surface, &context);
  g_return_val_if_fail (success, FALSE);

  // Fetch the top label from classification derived from this ROI.
  while ((submeta = gst_buffer_iterate_meta_filtered (outbuffer,
              &substate, GST_VIDEO_CLASSIFICATION_META_API_TYPE)) != NULL) {
    GstVideoClassificationMeta *m = GST_VIDEO_CLASSIFICATION_META_CAST (submeta);
    GstClassLabel *classlabel = NULL;

    if (m->parent_id != id)
      continue;

    classlabel = &(g_array_index (m->labels, GstClassLabel, 0));

    if (GST_COLOR_ALPHA (classlabel->color) == 0)
      continue;

    success &= gst_overlay_handle_classification_entry (overlay, context,
        vblit, classlabel);

    goto cleanup;
  }

  label.name = name;

  if (objparam != NULL) {
    gst_structure_get_uint (objparam, "color", &(label.color));
    gst_structure_get_double (objparam, "confidence", &(label.confidence));
  } else {
    label.color = 0xFF0000FF;
    label.confidence = 100.0;
  }

  if (GST_COLOR_ALPHA (label.color) == 0)
    goto cleanup;

  success &=
      gst_overlay_handle_classification_entry (overlay, context, vblit, &label);

cleanup:
  gst_cairo_draw_cleanup (&frame, surface, context);
  return success;
}

static gboolean
gst_overlay_draw_detection_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstVideoBlit *vblit = NULL;
  GstStructure *objparam = NULL;
  GstMeta *meta = NULL;
  gpointer state = NULL;
  GstVideoRectangle region = {};
  gboolean success = TRUE;

  while ((meta = gst_buffer_iterate_meta_filtered (composition->buffer, &state,
              GST_VIDEO_REGION_OF_INTEREST_META_API_TYPE)) != NULL) {
    GstVideoRegionOfInterestMeta *roimeta = GST_VIDEO_ROI_META_CAST (meta);

    // Skip if ROI is a ImageRegion with actual data (populated by vsplit).
    if (roimeta->roi_type == g_quark_from_static_string ("ImageRegion"))
      continue;

    vblit = gst_video_blits_entry (composition->blits, *index);

    // Extract the structure containing ROI parameters.
    objparam = gst_video_region_of_interest_meta_get_param (roimeta,
        "ObjectDetection");

    // Snapshot the ROI as the untransformed region for any derived masks.
    region = (GstVideoRectangle){roimeta->x, roimeta->y, roimeta->w, roimeta->h};

    // First blit object is for the detection bounding box and derived metas.
    success &= gst_overlay_draw_detection_rectangle (overlay, vblit,
        composition->buffer, roimeta->id, &region, objparam);

    // Snapshot of possibly modified destination rectangle for the label blit.
    region = vblit->destination;

    // Get new video blit object for the bounding box label.
    vblit = gst_video_blits_entry (composition->blits, *index + 1);

    // Second blit object is for the detection label.
    success &= gst_overlay_draw_detection_label (overlay, vblit,
        composition->buffer, roimeta->id, roimeta->roi_type, objparam);

    // Update the destination X/Y of the auxiliary label blit.
    vblit->destination.x = region.x;
    vblit->destination.y = region.y;

    // Correct the destination of the auxiliary label blit.
    if ((vblit->destination.y -= vblit->destination.h) < 0)
      vblit->destination.y = region.y + region.h;

    if ((vblit->destination.x + vblit->destination.w) >
            GST_VIDEO_INFO_WIDTH (overlay->vinfo))
      vblit->destination.x = region.x + region.w - vblit->destination.w;

    // Increase the index with the number of populated blit objects.
    *index += 2;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_classification_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstBuffer *outbuffer = composition->buffer;
  GstVideoFrame frame = {0,};
  GstVideoClassificationMeta *classmeta = NULL;
  GstVideoBlit *blit = NULL;
  GstClassLabel *label = NULL;
  GstMeta *meta = NULL;
  gpointer state = NULL;
  guint num = 0, offset = 0;
  gboolean success = TRUE;

  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_VIDEO_CLASSIFICATION_META_API_TYPE)) != NULL) {
    cairo_surface_t *surface = NULL;
    cairo_t *context = NULL;

    classmeta = GST_VIDEO_CLASSIFICATION_META_CAST (meta);

    // Derived metas will be handled inside the detection entry function.
    if (gst_buffer_has_valid_parent_meta (outbuffer, classmeta->parent_id))
      continue;

    for (num = 0; num < classmeta->labels->len; num++) {
      label = &(g_array_index (classmeta->labels, GstClassLabel, num));
      blit = gst_video_blits_entry (composition->blits, *index + num);

      if (GST_COLOR_ALPHA (label->color) == 0)
        continue;

      success = gst_overlay_video_blit_initialize (overlay,
          GST_OVERLAY_TYPE_CLASSIFICATION, blit);
      g_return_val_if_fail (success, FALSE);

      // Set Y axis offset due to the multiple labels.
      blit->destination.y = offset;

      success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
      g_return_val_if_fail (success, FALSE);

      success &=
          gst_overlay_handle_classification_entry (overlay, context, blit, label);

      gst_cairo_draw_cleanup (&frame, surface, context);

      // Increase the Y axis offset for the next label blit.
      offset += blit->destination.h;
    }

    // Increase the index with the number of populated blit objects.
    *index += classmeta->labels->len;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_landmarks_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstBuffer *outbuffer = composition->buffer;
  GstVideoBlit *blit = NULL;
  GstVideoRectangle source = {0}, *destination = NULL;
  GstVideoFrame frame = {0,};
  GstMeta *meta = NULL;
  gpointer state = NULL;
  gboolean success = TRUE, correction = FALSE;

  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_VIDEO_LANDMARKS_META_API_TYPE)) != NULL) {
    GstVideoLandmarksMeta *lmkmeta = GST_VIDEO_LANDMARKS_META_CAST (meta);
    cairo_surface_t *surface = NULL;
    cairo_t *context = NULL;
    gdouble inverse[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};

    // Derived metas will be handled inside the detection entry function.
    if (gst_buffer_has_valid_parent_meta (outbuffer, lmkmeta->parent_id))
      continue;

    blit = gst_video_blits_entry (composition->blits, *index);

    success = gst_overlay_video_blit_initialize (overlay,
        GST_OVERLAY_TYPE_POSE_ESTIMATION, blit);
    g_return_val_if_fail (success, FALSE);

    gst_video_quadrilateral_to_rectangle (&(blit->source), &source);
    destination = &(blit->destination);

    // Find the coordinates of the rectangle in which the pose fits.
    gst_video_keypoints_calculate_region (lmkmeta->keypoints, destination);

    source.w = blit->destination.w;
    source.h = blit->destination.h;

    // Adjust pose rectangle so that it fits inside the overlay frame.
    gst_overlay_update_rectangle_dimensions (overlay, blit->info, &source);
    gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

    success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
    g_return_val_if_fail (success, FALSE);

    correction = gst_structure_get_matrix (
        lmkmeta->xtraparams, "inverse-affine-matrix", inverse);

    success &= gst_overlay_handle_landmarks_entry (overlay, context, blit,
        lmkmeta->keypoints, lmkmeta->links, correction ? inverse : NULL);
    gst_cairo_draw_cleanup (&frame, surface, context);

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_segmentation_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstBuffer *outbuffer = composition->buffer;
  GstVideoSegmentationMeta *segmeta = NULL;
  GstVideoBlit *blit = NULL;
  GstVideoRectangle source = {0};
  GstVideoFrame frame = {0,};
  GstMeta *meta = NULL;
  gpointer state = NULL;
  gdouble inverse[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  gboolean success = TRUE, correction = FALSE;

  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_VIDEO_SEGMENTATION_META_API_TYPE)) != NULL) {
    cairo_surface_t *surface = NULL;
    cairo_t *context = NULL;

    segmeta = GST_VIDEO_SEGMENTATION_META_CAST (meta);

    // Derived metas will be handled inside the detection entry function.
    if (gst_buffer_has_valid_parent_meta (outbuffer, segmeta->parent_id))
      continue;

    blit = gst_video_blits_entry (composition->blits, *index);

    success = gst_overlay_video_blit_initialize (overlay,
        GST_OVERLAY_TYPE_SEGMENTATION, blit);
    g_return_val_if_fail (success, FALSE);

    gst_video_quadrilateral_to_rectangle (&(blit->source), &source);

    source.w = segmeta->n_columns;
    source.h = segmeta->n_rows;

    // Adjust segmentation rectangle so that it fits inside the overlay frame.
    gst_overlay_update_rectangle_dimensions (overlay, blit->info, &source);
    gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

    success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
    g_return_val_if_fail (success, FALSE);

    // Check for inverse matrix produced from preprocess.
    correction = gst_structure_get_matrix (segmeta->xtraparams,
        "inverse-affine-matrix", inverse);

    success &= gst_overlay_handle_colormask_entry (overlay, context, blit,
        segmeta->colormask, segmeta->n_columns, segmeta->n_rows,
        &(blit->destination), correction ? inverse : NULL);
    gst_cairo_draw_cleanup (&frame, surface, context);

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_depthmap_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstBuffer *outbuffer = composition->buffer;
  GstVideoDepthMeta *depthmeta = NULL;
  GstVideoBlit *blit = NULL;
  GstVideoRectangle source = {0};
  GstVideoFrame frame = {0,};
  GstMeta *meta = NULL;
  gpointer state = NULL;
  gdouble inverse[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  gboolean success = TRUE, correction = FALSE;

  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_VIDEO_DEPTH_META_API_TYPE)) != NULL) {
    cairo_surface_t *surface = NULL;
    cairo_t *context = NULL;

    depthmeta = GST_VIDEO_DEPTH_META_CAST (meta);

    // Derived metas will be handled inside the detection entry function.
    if (gst_buffer_has_valid_parent_meta (outbuffer, depthmeta->parent_id))
      continue;

    blit = gst_video_blits_entry (composition->blits, *index);

    success = gst_overlay_video_blit_initialize (overlay,
        GST_OVERLAY_TYPE_DEPTH_MAP, blit);
    g_return_val_if_fail (success, FALSE);

    gst_video_quadrilateral_to_rectangle (&(blit->source), &source);

    source.w = depthmeta->n_columns;
    source.h = depthmeta->n_rows;

    // Adjust depth map rectangle so that it fits inside the overlay frame.
    gst_overlay_update_rectangle_dimensions (overlay, blit->info, &source);
    gst_video_quadrilateral_from_rectangle (&(blit->source), &source);

    success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
    g_return_val_if_fail (success, FALSE);

    // Check for inverse matrix produced from preprocess.
    correction = gst_structure_get_matrix (depthmeta->xtraparams,
        "inverse-affine-matrix", inverse);

    success &= gst_overlay_handle_colormask_entry (overlay, context, blit,
        depthmeta->colormask, depthmeta->n_columns, depthmeta->n_rows,
        &(blit->destination), correction ? inverse : NULL);
    gst_cairo_draw_cleanup (&frame, surface, context);

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_optclflow_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstBuffer *outbuffer = composition->buffer;
  GstVideoFrame frame = {0,};
  GstCvOptclFlowMeta *cvmeta = NULL;
  GstVideoBlit *blit = NULL;
  GstMeta *meta = NULL;
  gpointer state = NULL;
  gboolean success = TRUE;

  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_CV_OPTCLFLOW_META_API_TYPE)) != NULL) {
    cairo_surface_t *surface = NULL;
    cairo_t *context = NULL;

    cvmeta = GST_CV_OPTCLFLOW_META_CAST (meta);
    blit = gst_video_blits_entry (composition->blits, *index);

    success = gst_overlay_video_blit_initialize (overlay,
        GST_OVERLAY_TYPE_OPTCLFLOW, blit);
    g_return_val_if_fail (success, FALSE);

    success = gst_cairo_draw_setup (blit, &frame, &surface, &context);
    g_return_val_if_fail (success, FALSE);

    success &= gst_overlay_handle_optclflow_entry (overlay, context, blit,
        cvmeta->mvectors, cvmeta->stats);
    gst_cairo_draw_cleanup (&frame, surface, context);

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to process meta %u!", (*index));
    return FALSE;
  }

  return success;
}

static gboolean
gst_overlay_draw_bbox_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  guint num = 0;
  gboolean success = TRUE;

  for (num = 0; num < overlay->bboxes->len; num++) {
    GstOverlayBBox *bbox = &g_array_index (overlay->bboxes, GstOverlayBBox, num);

    // Skip this bounding box entry as it has been disabled or alpha is 0.
    if (!bbox->enable || GST_COLOR_ALPHA (bbox->color) == 0)
      continue;

    if (bbox->blit.buffer != NULL) {
      // Take the blit parameters from the cached object.
      (*gst_video_blits_entry (composition->blits, *index)) = bbox->blit;
    } else {
      GstVideoBlit *blit = gst_video_blits_entry (composition->blits, *index);
      guint ovltype = GST_OVERLAY_TYPE_BBOX;

      success = gst_overlay_video_blit_initialize (overlay, ovltype, blit);
      g_return_val_if_fail (success, FALSE);

      success = gst_overlay_handle_bbox_entry (overlay, blit, bbox);
      if (!success) {
        GST_ERROR_OBJECT (overlay, "Failed to process bounding box %u!", num);
        return FALSE;
      }

      // Save the blit parameters for this entry until something changes.
      bbox->blit = (*gst_video_blits_entry (composition->blits, *index));
      // Increase the buffer refcount, this will be used as indicator that
      // the blit object has been cached and its parameters won't be freed.
      gst_buffer_ref (bbox->blit.buffer);
    }

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  return TRUE;
}

static gboolean
gst_overlay_draw_timestamp_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  GstVideoBlit *blit = NULL;
  guint ovltype = GST_OVERLAY_TYPE_TIMESTAMP, num = 0;
  gboolean success = TRUE;

  for (num = 0; num < overlay->timestamps->len; num++) {
    GstOverlayTimestamp *timestamp =
        &g_array_index (overlay->timestamps, GstOverlayTimestamp, num);

    // Skip this timstamp entry as it has been disabled or alpha is 0.
    if (!timestamp->enable || GST_COLOR_ALPHA (timestamp->color) == 0)
      continue;

    blit = gst_video_blits_entry (composition->blits, *index);

    success = gst_overlay_video_blit_initialize (overlay, ovltype, blit);
    g_return_val_if_fail (success, FALSE);

    GST_BUFFER_DTS (blit->buffer) =
        GST_BUFFER_DTS (composition->buffer);
    GST_BUFFER_PTS (blit->buffer) =
        GST_BUFFER_PTS (composition->buffer);

    success = gst_overlay_handle_timestamp_entry (overlay, blit, timestamp);
    if (!success) {
      GST_ERROR_OBJECT (overlay, "Failed to process timestamp %u!", num);
      return FALSE;
    }

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  return TRUE;
}

static gboolean
gst_overlay_draw_string_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  guint num = 0;
  gboolean success = TRUE;

  for (num = 0; num < overlay->strings->len; num++) {
    GstOverlayString *string =
        &g_array_index (overlay->strings, GstOverlayString, num);

    // Skip this text entry as it has been disabled or alpha is 0.
    if (!string->enable || GST_COLOR_ALPHA (string->color) == 0)
      continue;

    if (string->blit.buffer != NULL) {
      // Take the blit parameters from the cached object.
      (*gst_video_blits_entry (composition->blits, *index)) = string->blit;
    } else {
      GstVideoBlit *blit = gst_video_blits_entry (composition->blits, *index);
      guint ovltype = GST_OVERLAY_TYPE_STRING;

      success = gst_overlay_video_blit_initialize (overlay, ovltype, blit);
      g_return_val_if_fail (success, FALSE);

      success = gst_overlay_handle_string_entry (overlay, blit, string);
      if (!success) {
        GST_ERROR_OBJECT (overlay, "Failed to process string %u!", num);
        return FALSE;
      }

      // Save the blit parameters for this entry until something changes.
      string->blit = (*gst_video_blits_entry (composition->blits, *index));
      // Increase the buffer refcount, this will be used as indicator that
      // the blit object has been cached and its parameters won't be freed.
      gst_buffer_ref (string->blit.buffer);
    }

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  return TRUE;
}

static gboolean
gst_overlay_draw_mask_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  guint num = 0;
  gboolean success = TRUE;

  for (num = 0; num < overlay->masks->len; num++) {
    GstOverlayMask *mask = &g_array_index (overlay->masks, GstOverlayMask, num);

    // Skip this privacy mask entry as it has been disabled or alpha is 0.
    if (!mask->enable || GST_COLOR_ALPHA (mask->color) == 0)
      continue;

    if (mask->blit.buffer != NULL) {
      // Take the blit parameters from the cached object.
      (*gst_video_blits_entry (composition->blits, *index)) = mask->blit;
    } else {
      GstVideoBlit *blit = gst_video_blits_entry (composition->blits, *index);
      guint ovltype = GST_OVERLAY_TYPE_MASK;

      success = gst_overlay_video_blit_initialize (overlay, ovltype, blit);
      g_return_val_if_fail (success, FALSE);

      success = gst_overlay_handle_mask_entry (overlay, blit, mask);
      if (!success) {
        GST_ERROR_OBJECT (overlay, "Failed to process privacy mask %u!", num);
        return FALSE;
      }

      // Save the blit parameters for this entry until something changes.
      mask->blit = (*gst_video_blits_entry (composition->blits, *index));
      // Increase the buffer refcount, this will be used as indicator that
      // the blit object has been cached and its parameters won't be freed.
      gst_buffer_ref (mask->blit.buffer);
    }

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  return TRUE;
}

static gboolean
gst_overlay_draw_static_image_entries (GstVOverlay * overlay,
    GstVideoComposition * composition, guint * index)
{
  guint num = 0;
  gboolean success = TRUE;

  for (num = 0; num < overlay->simages->len; num++) {
    GstOverlayImage *simage =
        &g_array_index (overlay->simages, GstOverlayImage, num);

    // Skip this static image entry as it has been disabled.
    if (!simage->enable)
      continue;

    if (simage->blit.buffer != NULL) {
      // Take the blit parameters from the cached object.
      (*gst_video_blits_entry (composition->blits, *index)) = simage->blit;
    } else {
      GstVideoBlit *blit = gst_video_blits_entry (composition->blits, *index);
      guint ovltype = GST_OVERLAY_TYPE_IMAGE;

      success = gst_overlay_video_blit_initialize (overlay, ovltype, blit);
      g_return_val_if_fail (success, FALSE);

      success = gst_overlay_handle_image_entry (overlay, blit, simage);
      if (!success) {
        GST_ERROR_OBJECT (overlay, "Failed to process static image %u!", num);
        return FALSE;
      }

      // Save the blit parameters for this entry until something changes.
      simage->blit = (*gst_video_blits_entry (composition->blits, *index));
      // Increase the buffer refcount, this will be used as indicator that
      // the blit object has been cached and its parameters won't be freed.
      gst_buffer_ref (simage->blit.buffer);
    }

    // Increase the index with the number of populated blit objects.
    *index += 1;
  }

  return TRUE;
}

static gboolean
gst_overlay_draw_ovelay_blits (GstVOverlay * overlay,
    GstVideoComposition * composition)
{
  GstBuffer *outbuffer = composition->buffer;
  GstMeta *meta = NULL;
  gpointer state = NULL;
  guint index = 0, n_blits = 0;
  gboolean success = TRUE;

  // Add the total number of meta entries that needs to be processed.
  // Allocate 2 blits for ROI meta, 1 for boundig box and 1 for label.
  n_blits = 2 * gst_buffer_get_n_meta (outbuffer,
      GST_VIDEO_REGION_OF_INTEREST_META_API_TYPE);
  n_blits += gst_buffer_get_n_meta (outbuffer,
      GST_VIDEO_LANDMARKS_META_API_TYPE);
  n_blits += gst_buffer_get_n_meta (outbuffer,
      GST_VIDEO_SEGMENTATION_META_API_TYPE);
  n_blits += gst_buffer_get_n_meta (outbuffer, GST_VIDEO_DEPTH_META_API_TYPE);
  n_blits += gst_buffer_get_n_meta (outbuffer, GST_CV_OPTCLFLOW_META_API_TYPE);

  // For classification the number of blits depend on the number of labels.
  while ((meta = gst_buffer_iterate_meta_filtered (outbuffer, &state,
              GST_VIDEO_CLASSIFICATION_META_API_TYPE)) != NULL)
    n_blits += GST_VIDEO_CLASSIFICATION_META_CAST (meta)->labels->len;

  GST_OVERLAY_LOCK (overlay);

  // Add the number of manually set bounding boxes.
  n_blits += overlay->bboxes->len;
  // Add the number of manually set timestamps.
  n_blits += overlay->timestamps->len;
  // Add the number of manually set strings.
  n_blits += overlay->strings->len;
  // Add the number of manually set privacy masks.
  n_blits += overlay->masks->len;
  // Add the number of manually set static images.
  n_blits += overlay->simages->len;

  // Allocate maximum possible blit structures for each of the entries.
  composition->blits = gst_video_blits_new_sized (n_blits);

  // Iterate over the buffer meta and process the supported entries.
  success = gst_overlay_draw_detection_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  success = gst_overlay_draw_landmarks_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  success = gst_overlay_draw_segmentation_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  success = gst_overlay_draw_depthmap_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  success = gst_overlay_draw_classification_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  success = gst_overlay_draw_optclflow_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Process manually set bounding boxes.
  success = gst_overlay_draw_bbox_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Process manually set timestamps.
  success = gst_overlay_draw_timestamp_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Process manually set strings.
  success = gst_overlay_draw_string_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Process manually set privacy masks.
  success = gst_overlay_draw_mask_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Process manually set static images.
  success = gst_overlay_draw_static_image_entries (overlay, composition, &index);
  if (!success)
    goto cleanup;

  // Resize the blits array as actual number is less then the maximum.
  gst_video_blits_resize (composition->blits, index);

cleanup:
  if (!success) {
    g_clear_pointer (&(composition->blits), gst_video_blits_release);

    gst_video_composition_unref (composition);
  }

  GST_OVERLAY_UNLOCK (overlay);
  return success;
}

static gboolean
gst_overlay_query (GstBaseTransform * base, GstPadDirection direction,
    GstQuery * query)
{
  GstVOverlay *overlay = GST_OVERLAY (base);
  GstPad *otherpad = NULL;

  otherpad = (direction == GST_PAD_SRC) ?
      GST_BASE_TRANSFORM_SINK_PAD (base) : GST_BASE_TRANSFORM_SRC_PAD (base);

  switch (GST_QUERY_TYPE (query)) {
    case GST_QUERY_LATENCY:
    {
      GstClockTime min = 0, max = 0, latency = 0;
      gboolean live = FALSE;

      // If query on peer pad failed break and call the base class function.
      if (!gst_pad_peer_query (otherpad, query))
        break;

      gst_query_parse_latency (query, &live, &min, &max);

      GST_DEBUG_OBJECT (overlay, "Peer latency : min %" GST_TIME_FORMAT
          " max %" GST_TIME_FORMAT, GST_TIME_ARGS (min),  GST_TIME_ARGS (max));

      GST_OBJECT_LOCK (overlay);
      latency = overlay->latency;
      GST_OBJECT_UNLOCK (overlay);

      GST_DEBUG_OBJECT (overlay, "Our latency: %" GST_TIME_FORMAT,
          GST_TIME_ARGS (latency));

      min += latency;
      max += (max != GST_CLOCK_TIME_NONE) ? latency : 0;

      GST_DEBUG_OBJECT (overlay, "Total latency : min %" GST_TIME_FORMAT
          " max %" GST_TIME_FORMAT, GST_TIME_ARGS (min), GST_TIME_ARGS (max));

      gst_query_set_latency (query, live, min, max);
      return TRUE;
    }
    default:
      break;
  }

  return GST_BASE_TRANSFORM_CLASS (parent_class)->query (base, direction, query);
}

static gboolean
gst_overlay_set_caps (GstBaseTransform * base, GstCaps * incaps,
    GstCaps * outcaps)
{
  GstVOverlay *overlay = GST_OVERLAY (base);
  GstVideoInfo info = { 0 };
  guint ovltype = 0, width = 0, height = 0;
  gint num = 1, denum = 1;

  if (!gst_caps_is_equal_fixed (incaps, outcaps)) {
    GST_ELEMENT_ERROR (overlay, CORE, NEGOTIATION, (NULL),
        ("Input and output caps are not equal!"));
    return FALSE;
  }

  if (!gst_video_info_from_caps (&info, incaps)) {
    GST_ERROR_OBJECT (overlay, "Failed to get video info from caps %"
        GST_PTR_FORMAT "!", incaps);
    return FALSE;
  }

  if (overlay->vinfo != NULL)
    gst_video_info_free (overlay->vinfo);

  overlay->vinfo = gst_video_info_copy (&info);

  if (!gst_util_fraction_multiply (info.width, info.height,
          info.par_n, info.par_d, &num, &denum))
    GST_WARNING_OBJECT (overlay, "Failed to calculate DAR!");

  // Initialize internal overlay buffer pools.
  for (ovltype = 0; ovltype < GST_OVERLAY_TYPE_MAX; ovltype++) {
    GstCaps *caps = NULL;

    width = GST_VIDEO_INFO_WIDTH (overlay->vinfo);
    height = GST_VIDEO_INFO_HEIGHT (overlay->vinfo);

    if ((ovltype == GST_OVERLAY_TYPE_BBOX) ||
        (ovltype == GST_OVERLAY_TYPE_DETECTION) ||
        (ovltype == GST_OVERLAY_TYPE_MASK) ||
        (ovltype == GST_OVERLAY_TYPE_POSE_ESTIMATION) ||
        (ovltype == GST_OVERLAY_TYPE_SEGMENTATION) ||
        (ovltype == GST_OVERLAY_TYPE_DEPTH_MAP)) {
      // Square resolution of atleast 256 is most optimal.
      width = height = GST_ROUND_UP_128 (MAX (MAX (width, height) / 8, 256));
    } else if (ovltype == GST_OVERLAY_TYPE_IMAGE) {
      // Square resolution 4 times smaller than the frame is most optimal.
      width = height = GST_ROUND_UP_128 (MAX (width, height) / 4);
    } else if ((ovltype == GST_OVERLAY_TYPE_STRING) ||
               (ovltype == GST_OVERLAY_TYPE_TIMESTAMP)) {
      // For custom text overlay resolution with aspect ratio 4:1 is optimal.
      width = GST_ROUND_UP_128 (MAX (width / 6, 256));
      height = GST_ROUND_UP_4 (width / 4);
    } else if (ovltype == GST_OVERLAY_TYPE_CLASSIFICATION) {
      // For classification overlay resolution based on max characters.
      width = GST_ROUND_UP_128 ((MAX_LABEL_LENGTH * LABEL_FONTSIZE * 3) / 5);
      height = GST_ROUND_UP_4 (LABEL_FONTSIZE);
    } else if (ovltype == GST_OVERLAY_TYPE_OPTCLFLOW) {
      // For optical flow a 4 times lower resolution seems to be optimal.
      gst_recalculate_dimensions (&width, &height, num, denum, 2);
    } else {
      GST_ERROR_OBJECT (overlay, "Unsupported overlay type %u!", ovltype);
      return FALSE;
    }

    caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "RGBA",
        "width", G_TYPE_INT, width, "height", G_TYPE_INT, height, NULL);

    if (overlay->ovlpools[ovltype] != NULL) {
      gst_buffer_pool_set_active (overlay->ovlpools[ovltype], FALSE);
      gst_object_unref (overlay->ovlpools[ovltype]);
    }

    overlay->ovlpools[ovltype] = gst_overlay_create_pool (overlay, caps);

    if (!gst_video_info_from_caps (&info, caps)) {
      GST_ERROR_OBJECT (overlay, "Failed to get video info from caps %"
          GST_PTR_FORMAT "!", caps);

      gst_caps_unref (caps);
      return FALSE;
    }

    if (overlay->ovlinfos[ovltype] != NULL)
      gst_video_info_free (overlay->ovlinfos[ovltype]);

    overlay->ovlinfos[ovltype] = gst_video_info_copy (&info);
    gst_caps_unref (caps);
  }

  gst_base_transform_set_passthrough (base, FALSE);
  gst_base_transform_set_in_place (base, TRUE);

  if (overlay->converter != NULL)
    gst_video_converter_engine_unref (overlay->converter);

  overlay->converter =
      gst_video_converter_engine_new (gst_video_converter_default_backend(), NULL);

  GST_DEBUG_OBJECT (overlay, "Input caps: %" GST_PTR_FORMAT, incaps);
  GST_DEBUG_OBJECT (overlay, "Output caps: %" GST_PTR_FORMAT, outcaps);

  return TRUE;
}

static GstFlowReturn
gst_overlay_prepare_output_buffer (GstBaseTransform * base,
    GstBuffer * inbuffer, GstBuffer ** outbuffer)
{
  GstVOverlay *overlay = GST_OVERLAY (base);

  if (!gst_buffer_is_writable (inbuffer))
    GST_TRACE_OBJECT (overlay, "Input buffer %p is not writable!", inbuffer);

  *outbuffer = inbuffer;
  return GST_FLOW_OK;
}

static GstFlowReturn
gst_overlay_transform_ip (GstBaseTransform * base, GstBuffer * buffer)
{
  GstVOverlay *overlay = GST_OVERLAY (base);
  GstVideoMeta *vmeta = NULL;
  GstVideoComposition *composition = NULL;
  GstClockTime time = GST_CLOCK_TIME_NONE;
  gboolean success = FALSE;

  // GAP buffer, nothing to do. Propagate buffer downstream.
  if (gst_buffer_get_size (buffer) == 0 &&
      GST_BUFFER_FLAG_IS_SET (buffer, GST_BUFFER_FLAG_GAP))
    return GST_FLOW_OK;

  time = gst_util_get_timestamp ();

  if (!gst_buffer_is_writable (buffer)) {
    GST_WARNING_OBJECT (overlay, "Buffer %p not writable, skipping!", buffer);
    return GST_FLOW_OK;
  }

  vmeta = gst_buffer_get_video_meta (buffer);
  success = gst_video_info_modify_with_meta (overlay->vinfo, vmeta);

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to modify info with video meta");
    return GST_FLOW_ERROR;
  }

  composition = gst_video_composition_new ();
  composition->buffer = buffer;
  composition->info = *(overlay->vinfo);

  // Extract metadata entries from the buffer and create overlay blit objects.
  if (!gst_overlay_draw_ovelay_blits (overlay, composition)) {
    GST_ERROR_OBJECT (overlay, "Failed to draw overlay frames!");
    return GST_FLOW_ERROR;
  }

  // Check if there is need for applying any overlay frames.
  if (composition->blits == NULL) {
    gst_video_composition_unref (composition);
    return GST_FLOW_OK;
  }

  success = gst_video_converter_engine_compose (overlay->converter,
      &composition, 1, NULL);

  g_clear_pointer (&(composition->blits), gst_video_blits_release);

  gst_video_composition_unref (composition);

  if (!success) {
    GST_ERROR_OBJECT (overlay, "Failed to apply overlays!");
    return GST_FLOW_ERROR;
  }

  time = GST_CLOCK_DIFF (time, gst_util_get_timestamp ());

  GST_LOG_OBJECT (overlay, "Performance time %" G_GINT64_FORMAT ".%03"
      G_GINT64_FORMAT " ms, HW utilization: CPU, GPU",
      GST_TIME_AS_MSECONDS (time), (GST_TIME_AS_USECONDS (time) % 1000));

  GST_OBJECT_LOCK (overlay);
  overlay->latency = (time > overlay->latency) ? time : overlay->latency;
  GST_OBJECT_UNLOCK (overlay);

  return GST_FLOW_OK;
}

static void
gst_overlay_set_property (GObject * object, guint prop_id,
    const GValue * value, GParamSpec * pspec)
{
  GstVOverlay *overlay = GST_OVERLAY (object);
  const gchar *string = NULL;
  GValue list = G_VALUE_INIT;

  g_value_init (&list, GST_TYPE_LIST);

  GST_OVERLAY_LOCK (overlay);

  switch (prop_id) {
    case PROP_BBOXES:
      string = g_value_get_string (value);

      if (g_file_test (string, G_FILE_TEST_IS_REGULAR) &&
          !gst_value_deserialize_file (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize bboxes file!");
        break;
      } else if (!gst_value_deserialize (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize bboxes string!");
        break;
      }

      if (!gst_extract_bboxes (&list, overlay->bboxes))
        GST_ERROR_OBJECT (overlay, "Failed to exract bboxes!");

      break;
    case PROP_TIMESTAMPS:
      string = g_value_get_string (value);

      if (g_file_test (string, G_FILE_TEST_IS_REGULAR) &&
          !gst_value_deserialize_file (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize timestamps file!");
        break;
      } else if (!gst_value_deserialize (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize timestamps string!");
        break;
      }

      if (!gst_extract_timestamps (&list, overlay->timestamps))
        GST_ERROR_OBJECT (overlay, "Failed to exract timestamps!");

      break;
    case PROP_STRINGS:
      string = g_value_get_string (value);

      if (g_file_test (string, G_FILE_TEST_IS_REGULAR) &&
          !gst_value_deserialize_file (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize strings file!");
        break;
      } else if (!gst_value_deserialize (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize strings string!");
        break;
      }

      if (!gst_extract_strings (&list, overlay->strings))
        GST_ERROR_OBJECT (overlay, "Failed to exract strings!");

      break;
    case PROP_PRIVACY_MASKS:
      string = g_value_get_string (value);

      if (g_file_test (string, G_FILE_TEST_IS_REGULAR) &&
          !gst_value_deserialize_file (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize privacy masks file!");
        break;
      } else if (!gst_value_deserialize (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize privacy masks string!");
        break;
      }

      if (!gst_extract_masks (&list, overlay->masks))
        GST_ERROR_OBJECT (overlay, "Failed to exract privacy masks!");

      break;
    case PROP_STATIC_IMAGES:
      string = g_value_get_string (value);

      if (g_file_test (string, G_FILE_TEST_IS_REGULAR) &&
          !gst_value_deserialize_file (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize static images file!");
        break;
      } else if (!gst_value_deserialize (&list, string)) {
        GST_ERROR_OBJECT (overlay, "Failed to deserialize static images string!");
        break;
      }

      if (!gst_extract_static_images (&list, overlay->simages))
        GST_ERROR_OBJECT (overlay, "Failed to exract static images!");

      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
  }

  GST_OVERLAY_UNLOCK (overlay);

  g_value_unset (&list);
}

static void
gst_overlay_get_property (GObject * object, guint prop_id,
    GValue * value, GParamSpec * pspec)
{
  GstVOverlay *overlay = GST_OVERLAY (object);
  gchar *string = NULL;

  GST_OVERLAY_LOCK (overlay);

  switch (prop_id) {
    case PROP_BBOXES:
      string = gst_serialize_bboxes (overlay->bboxes);
      g_value_take_string (value, string);
      break;
    case PROP_TIMESTAMPS:
      string = gst_serialize_strings (overlay->timestamps);
      g_value_take_string (value, string);
      break;
    case PROP_STRINGS:
      string = gst_serialize_strings (overlay->strings);
      g_value_take_string (value, string);
      break;
    case PROP_PRIVACY_MASKS:
      string = gst_serialize_masks (overlay->masks);
      g_value_take_string (value, string);
      break;
    case PROP_STATIC_IMAGES:
      string = gst_serialize_static_images (overlay->simages);
      g_value_take_string (value, string);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
  }

  GST_OVERLAY_UNLOCK (overlay);
}

static void
gst_overlay_finalize (GObject * object)
{
  GstVOverlay *overlay = GST_OVERLAY (object);
  guint idx = 0;

  if (overlay->timestamps != NULL)
    g_array_free (overlay->timestamps, TRUE);

  if (overlay->bboxes != NULL)
    g_array_free (overlay->bboxes, TRUE);

  if (overlay->strings != NULL)
    g_array_free (overlay->strings, TRUE);

  if (overlay->simages != NULL)
    g_array_free (overlay->simages, TRUE);

  if (overlay->masks != NULL)
    g_array_free (overlay->masks, TRUE);

  gst_video_converter_engine_unref (overlay->converter);

  for (idx = 0; idx < GST_OVERLAY_TYPE_MAX; idx++) {
    if (overlay->ovlpools[idx] != NULL)
      gst_object_unref (overlay->ovlpools[idx]);

    if (overlay->ovlinfos[idx] != NULL)
      gst_video_info_free (overlay->ovlinfos[idx]);
  }

  if (overlay->vinfo != NULL)
    gst_video_info_free (overlay->vinfo);

  g_mutex_clear (&(overlay)->lock);

  G_OBJECT_CLASS (parent_class)->finalize (G_OBJECT (overlay));
}

static void
gst_overlay_class_init (GstVOverlayClass * klass)
{
  GObjectClass *gobject       = G_OBJECT_CLASS (klass);
  GstElementClass *element    = GST_ELEMENT_CLASS (klass);
  GstBaseTransformClass *base = GST_BASE_TRANSFORM_CLASS (klass);

  GST_DEBUG_CATEGORY_INIT (gst_overlay_debug, "qtivoverlay", 0,
      "QTI video overlay plugin");

  gobject->set_property = GST_DEBUG_FUNCPTR (gst_overlay_set_property);
  gobject->get_property = GST_DEBUG_FUNCPTR (gst_overlay_get_property);
  gobject->finalize = GST_DEBUG_FUNCPTR (gst_overlay_finalize);

  g_object_class_install_property (gobject, PROP_BBOXES,
      g_param_spec_string ("bboxes", "BBoxes",
          "Manually set multiple custom bounding boxes in list of GstStructures "
          "with unique name and 3 parameters 'position', 'dimensions' and 'color'. "
          "The 'position' and 'dimensions' are mandatory if struct entry is new "
          "e.g. \"{(structure)\\\"Box1,position=<100,100>,dimensions=<640,480>;"
          "\\\", (structure)\\\"Box2,position=<1000,100>,dimensions=<300,300>,"
          "color=0xFF0000FF;\\\"}\"", NULL,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));
  g_object_class_install_property (gobject, PROP_TIMESTAMPS,
      g_param_spec_string ("timestamps", "Timestamps",
          "Manually set various timestamps as GstStructures with 'Date/Time' as"
          " keyword for displaying date and/or time with 4 optional parameters"
          " 'format', 'fontsize', 'position', and 'color'. And use 'PTS/DTS' "
          "as keyword dispalying buffer timestamp with 3 optional parameters "
          "'fontsize', 'position', and 'color' e.g. \"{(structure)\\\"Date/Time"
          ",format=\\\\\\\"%d/%m/%Y\\ %H:%M:%S\\\\\\\",fontsize=12,"
          "position=<0,0>,color=0xRRGGBBAA;\\\", (structure)\\\"PTS/DTS,"
          "fontsize=12,position=<0,0>,color=0xRRGGBBAA;\\\"}\"", NULL,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));
  g_object_class_install_property (gobject, PROP_STRINGS,
      g_param_spec_string ("strings", "Strings",
          "Manually set multiple custom strings in list of GstStructures with "
          "unique name and 4 parameters 'contents', 'fontsize', 'position', "
          "and 'color'. The 'contents' is mandatory if struct entry is new "
          "e.g. \"{(structure)\\\"Text1,contents=\\\\\\\"Example\\ 1\\\\\\\","
          "fontsize=12,position=<0,0>,color=0xRRGGBBAA;\\\"}\"", NULL,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));
  g_object_class_install_property (gobject, PROP_STATIC_IMAGES,
      g_param_spec_string ("images", "Images",
          "Manually set multiple custom BGRA images in list of GstStructures with "
          "unique name and 3 parameters 'path', 'resolution', 'destination'. "
          "All 3 are mandatory if struct entry is new e.g. \"{(structure)\\\""
          "Image1,path=/data/image1.bgra,resolution=<480,360>,destination="
          "<0,0,640,480>;\\\", (structure)\\\"Image2,path=/data/image2.bgra,"
          "resolution=<240,180>,destination=<100,100,480,360>;\\\"}\"", NULL,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));
  g_object_class_install_property (gobject, PROP_PRIVACY_MASKS,
      g_param_spec_string ("masks", "Masks",
          "Manually set multiple masks in list of GstStructures with unique "
          "name and 2 parameters 'color' and either 'circle=<X, Y, RADIUS>' or "
          "'rectangle=<X, Y, WIDTH, HEIGHT>'. Either circle or rectangle must "
          "be provided if struct entry is new e.g. \"{(structure)"
          "\\\"Mask1,color=0xRRGGBBAA,circle=<400,400,200>;\\\",(structure)"
          "\\\"Mask2,color=0xRRGGBBAA,rectangle=<0,0,20,10>;\\\",(structure)"
          "\\\"Mask3,color=0xRRGGBBAA,polygon=<<2,2>,<2,4>,<4,4>>;\\\"}\"", NULL,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));

  gst_element_class_set_static_metadata (element, "Video Overlay",
      "Filter/Effect", "Generic plugin to extract meta like ROI from image "
      "buffer and overlaying that data on top of that buffer", "QTI");

  gst_element_class_add_pad_template (element, gst_overlay_sink_template ());
  gst_element_class_add_pad_template (element, gst_overlay_src_template ());

  base->query = GST_DEBUG_FUNCPTR (gst_overlay_query);
  base->set_caps = GST_DEBUG_FUNCPTR (gst_overlay_set_caps);

  base->prepare_output_buffer =
      GST_DEBUG_FUNCPTR (gst_overlay_prepare_output_buffer);
  base->transform_ip = GST_DEBUG_FUNCPTR (gst_overlay_transform_ip);
}

static void
gst_overlay_init (GstVOverlay * overlay)
{
  guint idx = 0;

  g_mutex_init (&(overlay)->lock);

  overlay->latency = 0;
  overlay->vinfo = NULL;

  for (idx = 0; idx < GST_OVERLAY_TYPE_MAX; idx++) {
    overlay->ovlpools[idx] = NULL;
    overlay->ovlinfos[idx] = NULL;
  }

  overlay->converter = NULL;

  overlay->bboxes = g_array_new (FALSE, TRUE, sizeof (GstOverlayBBox));
  overlay->timestamps = g_array_new (FALSE, TRUE, sizeof (GstOverlayTimestamp));
  overlay->strings = g_array_new (FALSE, TRUE, sizeof (GstOverlayString));
  overlay->simages = g_array_new (FALSE, TRUE, sizeof (GstOverlayImage));
  overlay->masks = g_array_new (FALSE, TRUE, sizeof (GstOverlayMask));

  g_array_set_clear_func (overlay->timestamps,
      (GDestroyNotify) gst_overlay_timestamp_free);
  g_array_set_clear_func (overlay->strings,
      (GDestroyNotify) gst_overlay_string_free);
  g_array_set_clear_func (overlay->simages,
      (GDestroyNotify) gst_overlay_image_free);

  // Handle buffers with GAP flag internally.
  gst_base_transform_set_gap_aware (GST_BASE_TRANSFORM (overlay), TRUE);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
  return gst_element_register (plugin, "qtivoverlay", GST_RANK_NONE,
      GST_TYPE_OVERLAY);
}

GST_PLUGIN_DEFINE (
    GST_VERSION_MAJOR,
    GST_VERSION_MINOR,
    qtivoverlay,
    "QTI video overlay plugin",
    plugin_init,
    PACKAGE_VERSION,
    PACKAGE_LICENSE,
    PACKAGE_SUMMARY,
    PACKAGE_ORIGIN
)
