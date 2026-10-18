/* C interface to the Skia graphics library for GNU Emacs.
   Copyright (C) 2024-2026 Free Software Foundation, Inc.

This file is part of GNU Emacs.

GNU Emacs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

GNU Emacs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>. */

#ifndef SKIA_SUPPORT_H
#define SKIA_SUPPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

  /* Opaque types */
  typedef struct skia_surface skia_surface_t;
  typedef struct skia_canvas skia_canvas_t;
  typedef struct skia_paint skia_paint_t;
  typedef struct skia_font skia_font_t;
  typedef struct skia_typeface skia_typeface_t;
  typedef struct skia_image skia_image_t;
  typedef struct skia_gl_context skia_gl_context_t;

  /* Color representation: ARGB in native byte order */
  typedef uint32_t skia_color_t;

#define SKIA_COLOR(a, r, g, b)               \
  (((uint32_t) (a) << 24) | ((uint32_t) (r) << 16) \
   | ((uint32_t) (g) << 8) | (uint32_t) (b))

#define SKIA_COLOR_RGB(r, g, b) SKIA_COLOR (255, r, g, b)

  /* Rectangle */
  typedef struct
  {
    float left, top, right, bottom;
  } skia_rect_t;

  /* Integer rectangle */
  typedef struct
  {
    int32_t left, top, right, bottom;
  } skia_irect_t;

  /* Point */
  typedef struct
  {
    float x, y;
  } skia_point_t;

  /* Glyph ID */
  typedef uint16_t skia_glyph_t;

  /* Glyph extents (replacement for cairo_text_extents_t) */
  typedef struct
  {
    float x_bearing; /* Left side bearing */
    float
      y_bearing;  /* Top side bearing (negative = above baseline) */
    float width;  /* Glyph width */
    float height; /* Glyph height */
    float x_advance; /* Horizontal advance */
  } skia_glyph_extents_t;

  /* Font extents (replacement for cairo_font_extents_t) */
  typedef struct
  {
    float ascent;	 /* Distance from baseline to top */
    float descent;	 /* Distance from baseline to bottom */
    float height;	 /* Recommended line height */
    float max_x_advance; /* Maximum horizontal advance */
  } skia_font_extents_t;

  /* Blend modes */
  typedef enum
  {
    SKIA_BLEND_SRC,
    SKIA_BLEND_SRC_OVER,
    SKIA_BLEND_DIFFERENCE,
  } skia_blend_mode_t;

  /* Pixel geometry of a render target, used by Skia when deciding whether
     LCD/subpixel text rendering is valid.  UNKNOWN is the safe default when
     the compositor or output transform does not provide a trustworthy
     device-pixel subpixel order.  */
  typedef enum
  {
    SKIA_PIXEL_GEOMETRY_UNKNOWN,
    SKIA_PIXEL_GEOMETRY_RGB_H,
    SKIA_PIXEL_GEOMETRY_BGR_H,
    SKIA_PIXEL_GEOMETRY_RGB_V,
    SKIA_PIXEL_GEOMETRY_BGR_V,
  } skia_pixel_geometry_t;

  /* Opaque path type for complex shapes */
  typedef struct skia_path skia_path_t;

  /* ============================================================
     Capability Queries
     ============================================================ */

  /* Return the Skia milestone (release number) Emacs was built against.  */
  int skia_milestone (void);

  /* Query whether specific Skia features are available.
     These functions return true if the feature was compiled in.  */
  bool skia_has_pdf_support (void);
  bool skia_has_svg_support (void);

  /* ============================================================
     GL Context (for GPU-accelerated rendering)
     ============================================================ */

  /* Create a GL context using the native GL interface.  This uses
     the GL context the backend has made current.  */
  skia_gl_context_t *skia_gl_context_create_native (void);

  void skia_gl_context_destroy (skia_gl_context_t *ctx);

  /* Abandon a lost GL context without issuing GL commands. */
  void skia_gl_context_abandon (
    skia_gl_context_t *ctx);

  /* Reset the GL context state tracking.  Call this after destroying
     a GL surface to clear Skia's internal caches.  */
  void skia_gl_context_reset (skia_gl_context_t *ctx);

  /* Free every GPU resource CTX keeps only for reuse.  Consumed by the
     development pwayl-skia-test-* hooks.  */
  void skia_gl_context_purge_unlocked (skia_gl_context_t *ctx);

  /* Return Skia GPU context diagnostics.  Consumed by the development
     pwayl-skia-test-* hooks; keep in sync with that tooling.  */
  bool skia_gl_context_get_diagnostics (
    skia_gl_context_t *ctx, void **direct_context,
    int *resource_count, size_t *resource_bytes,
    int *max_resources, size_t *max_resource_bytes,
    size_t *purgeable_bytes);

  /* ============================================================
     Surface
     ============================================================ */

  /* Create a raster (CPU) surface */
  skia_surface_t *skia_surface_create_raster (int width,
					      int height);

  /* Create a GPU-backed surface using GL framebuffer */
  skia_surface_t *skia_surface_create_gl (
    skia_gl_context_t *ctx, int width, int height,
    unsigned int framebuffer_id, bool has_alpha,
    skia_pixel_geometry_t pixel_geometry);

  void skia_surface_destroy (skia_surface_t *surface);

  /* Get canvas from surface */
  skia_canvas_t *
  skia_surface_get_canvas (skia_surface_t *surface);

  /* Flush surface drawing */
  void skia_surface_flush (skia_surface_t *surface);

  /* Make an image snapshot from the surface.  If RECT is non-NULL,
     snapshot only that rectangle.  */
  skia_image_t *skia_surface_make_image_snapshot (
    skia_surface_t *surface, const skia_irect_t *rect);

  /* Read the WIDTH x HEIGHT pixels of SURFACE at X, Y into PIXELS as
     premultiplied BGRA rows of ROW_BYTES bytes.  */
  bool skia_surface_read_pixels (skia_surface_t *surface,
				 int x, int y, int width, int height,
				 void *pixels, size_t row_bytes);

  /* Write callback for PNG/document output.
     Returns number of bytes written, or 0 on error.  */
  typedef size_t (*skia_write_fn) (void *ctx, const void *data,
				   size_t size);

  /* Write surface to PNG using a callback function.
     Returns true on success, false on failure.  */
  bool skia_surface_write_to_png (skia_surface_t *surface,
				  skia_write_fn write_fn,
				  void *write_ctx);

  /* ============================================================
     Canvas (drawing context)
     ============================================================ */

  /* State save/restore */
  void skia_canvas_save (skia_canvas_t *canvas);
  void skia_canvas_restore (skia_canvas_t *canvas);

  /* Clear entire canvas */
  void skia_canvas_clear (skia_canvas_t *canvas,
			  skia_color_t color);

  /* Clipping */
  void skia_canvas_clip_rect (skia_canvas_t *canvas,
			      const skia_rect_t *rect);

  /* Drawing primitives */
  void skia_canvas_draw_rect (skia_canvas_t *canvas,
			      const skia_rect_t *rect,
			      skia_paint_t *paint);

  /* Draw glyphs at specified positions */
  void skia_canvas_draw_glyphs (
    skia_canvas_t *canvas, int count,
    const skia_glyph_t *glyphs,
    const skia_point_t *positions, skia_point_t origin,
    skia_font_t *font, skia_paint_t *paint);

  void skia_canvas_draw_image_rect (
    skia_canvas_t *canvas, skia_image_t *image,
    const skia_rect_t *src, const skia_rect_t *dst,
    bool smooth, skia_paint_t *paint);

  /* Draw image with transformation applied.  */
  void skia_canvas_draw_image_transformed (
    skia_canvas_t *canvas, skia_image_t *image,
    const double matrix[3][3], float x, float y, bool smooth,
    skia_paint_t *paint);

  /* Draw a path */
  void skia_canvas_draw_path (skia_canvas_t *canvas,
			      skia_path_t *path,
			      skia_paint_t *paint);

  /* ============================================================
     Path (for complex shapes)
     ============================================================ */

  skia_path_t *skia_path_create (void);
  void skia_path_destroy (skia_path_t *path);

  /* Path construction */
  void skia_path_move_to (skia_path_t *path, float x,
			  float y);
  void skia_path_line_to (skia_path_t *path, float x,
			  float y);

  /* Add an arc to the path
     oval: bounding rectangle of the ellipse
     start_angle: starting angle in degrees
     sweep_angle: arc extent in degrees */
  void skia_path_arc_to (skia_path_t *path,
			 const skia_rect_t *oval,
			 float start_angle, float sweep_angle,
			 bool force_move_to);

  /* Add a rectangle to the path */
  void skia_path_add_rect (skia_path_t *path,
			   const skia_rect_t *rect);

  /* Clip canvas to path */
  void skia_canvas_clip_path (skia_canvas_t *canvas,
			      skia_path_t *path);

  /* ============================================================
     Paint (style and color)
     ============================================================ */

  skia_paint_t *skia_paint_create (void);
  void skia_paint_destroy (skia_paint_t *paint);

  void skia_paint_set_color (skia_paint_t *paint,
			     skia_color_t color);
  void skia_paint_set_blend_mode (skia_paint_t *paint,
				  skia_blend_mode_t mode);

  /* Fill vs stroke */
  void skia_paint_set_stroke (skia_paint_t *paint,
			      bool stroke);
  void skia_paint_set_stroke_width (skia_paint_t *paint,
				    float width);

  /* Dash pattern for strokes.
     Pass NULL for INTERVALS to clear the dash pattern.  Otherwise,
     INTERVALS must have an even COUNT of on/off lengths.  */
  void skia_paint_set_dash (skia_paint_t *paint,
			    const float *intervals, int count,
			    float phase);

  /* ============================================================
     Font and Typeface
     ============================================================ */

  typedef enum skia_font_hinting
  {
    SKIA_FONT_HINTING_NONE,
    SKIA_FONT_HINTING_SLIGHT,
    SKIA_FONT_HINTING_NORMAL,
    SKIA_FONT_HINTING_FULL
  } skia_font_hinting_t;

  typedef enum skia_font_subpixel_rendering
  {
    SKIA_FONT_SUBPIXEL_RENDERING_NONE,
    SKIA_FONT_SUBPIXEL_RENDERING_RGB,
    SKIA_FONT_SUBPIXEL_RENDERING_BGR,
    SKIA_FONT_SUBPIXEL_RENDERING_VRGB,
    SKIA_FONT_SUBPIXEL_RENDERING_VBGR
  } skia_font_subpixel_rendering_t;

  typedef struct skia_font_render_params
  {
    bool antialiasing;
    bool subpixel_positioning;
    bool autohint;
    bool use_bitmaps;
    bool allow_subpixel_antialiasing;
    /* Synthetic bold (fontconfig FC_EMBOLDEN).  */
    bool embolden;
    skia_font_hinting_t hinting;
    skia_font_subpixel_rendering_t subpixel_rendering;
    /* 2x2 glyph-space transform (fontconfig FC_MATRIX), identity by
       default.  SkFont can express the x-scale and x-shear components
       (fontconfig's synthetic oblique); yx and yy are carried for
       completeness but not representable, so they are ignored.  */
    double matrix_xx, matrix_xy, matrix_yx, matrix_yy;
  } skia_font_render_params_t;

  struct _FcPattern;
  typedef struct _FcPattern FcPattern;

  /* Load a typeface from a fontconfig pattern
     (replacement for cairo_ft_font_face_create_for_pattern) */
  skia_typeface_t *
  skia_typeface_create_from_fc_pattern (FcPattern *pattern);

  void skia_font_render_params_from_fc_pattern (
    FcPattern *pattern, skia_font_render_params_t *params);

  void skia_typeface_destroy (skia_typeface_t *typeface);

  skia_font_t *
  skia_font_create_with_render_params (
    skia_typeface_t *typeface, float size,
    const skia_font_render_params_t *params);

  void skia_font_destroy (skia_font_t *font);

  /* Get font extents (replacement for cairo_scaled_font_extents) */
  void
  skia_font_get_extents (skia_font_t *font,
			 skia_font_extents_t *extents);

  /* Get glyph extents (replacement for
     cairo_scaled_font_glyph_extents) Returns extents for each glyph
     in the array. */
  void skia_font_get_glyph_extents (
    skia_font_t *font, const skia_glyph_t *glyphs,
    int count, skia_glyph_extents_t *extents);

  /* Convert single Unicode codepoint to glyph */
  skia_glyph_t
  skia_font_char_to_glyph (skia_font_t *font,
			   int32_t codepoint);

  /* ============================================================
     Image
     ============================================================ */

  /* Create an image from xmalloc-allocated BGRA pixel data
     (Cairo/native format).  This takes ownership of PIXELS, which on
     little-endian machines is BGRA when viewed as bytes.  */
  skia_image_t *skia_image_create_from_bgra_pixels (
    int width, int height, void *pixels, size_t row_bytes,
    bool has_alpha);

  /* Replace the pixels of the opaque raster IMAGE with a copy of the
     BGRA PIXELS of the same size.  The alpha values of PIXELS are
     ignored.  */
  bool skia_image_replace_bgra_pixels (skia_image_t *image,
				       const uint32_t *pixels);

  void skia_image_destroy (skia_image_t *image);

  size_t skia_image_size_in_bytes (skia_image_t *image);
  int skia_image_width (skia_image_t *image);
  int skia_image_height (skia_image_t *image);

  /* Upload IMAGE to CTX and return a GPU-backed copy owned by Skia,
     with mipmaps if MIPMAPPED.  Destroy it with skia_image_destroy
     while CTX's GL context is current, or after the context was
     abandoned.  */
  skia_image_t *skia_image_make_gpu (
    skia_gl_context_t *ctx, skia_image_t *image,
    bool mipmapped);

  /* Upload the WIDTH x HEIGHT BGRA PIXELS to CTX and return a GPU-backed
     image of them, with mipmaps if MIPMAPPED, whose pixels
     skia_image_write_gpu_pixels can replace.  Draw it with
     skia_canvas_draw_image_rect, which ignores the alpha values of
     PIXELS.  Destroy it like the result of skia_image_make_gpu.  */
  skia_image_t *skia_image_make_gpu_writable (
    skia_gl_context_t *ctx, int width, int height,
    const void *pixels, bool mipmapped);

  /* Replace the pixels of GPU, made by skia_image_make_gpu_writable,
     with the BGRA PIXELS of the same size, while its GL context is
     current.  */
  bool skia_image_write_gpu_pixels (skia_image_t *gpu,
				    const void *pixels);

  /* Store the GL texture name backing GPU image IMAGE in *TEXTURE.  */
  bool skia_image_gl_texture (skia_image_t *image,
			      unsigned int *texture);

  /* Create a 1-bit (A1 format) image from packed bitmap data.
     This is used for fringe bitmaps and stipple patterns.
     data: packed 1-bit data, LSB first, rows padded to byte boundary
     width, height: dimensions in pixels
     stride: bytes per row (0 = calculate from width) */
  skia_image_t *skia_image_create_from_bitmap (
    const unsigned char *data, int width, int height, int stride);

  /* Create a tiled shader/pattern from an image for stipple fills.
     Pass NULL for IMAGE to clear the shader.  */
  void skia_paint_set_image_shader (skia_paint_t *paint,
				    skia_image_t *image);

  /* ============================================================
     Document Export (PDF/SVG)
     ============================================================ */

  /* Opaque document type for multi-page PDF output */
  typedef struct skia_document skia_document_t;

  /* Create a PDF document that writes to a callback.  */
  skia_document_t *
  skia_document_create_pdf (skia_write_fn write_fn,
			    void *write_ctx);

  /* Begin a new page in the document.
     Returns a canvas to draw on.  */
  skia_canvas_t *
  skia_document_begin_page (skia_document_t *doc,
			    float width, float height);

  /* End the current page.  */
  void skia_document_end_page (skia_document_t *doc);

  /* Close and finalize the document.
     This must be called to complete the output.  */
  void skia_document_close (skia_document_t *doc);

  /* Create an SVG canvas that writes to a callback.
     SVG is a single-page format, so there's no document concept.
     The returned canvas should be destroyed with
     skia_svg_canvas_finish() when done.  */
  skia_canvas_t *
  skia_svg_canvas_create (skia_write_fn write_fn,
			  void *write_ctx, float width,
			  float height);

  /* Finish and close the SVG canvas.
     This writes the closing SVG tags and finalizes output.  */
  void skia_svg_canvas_finish (skia_canvas_t *canvas);

#ifdef __cplusplus
}
#endif

#endif /* SKIA_SUPPORT_H */
