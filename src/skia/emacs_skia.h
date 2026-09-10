/* Minimal Skia C API for Emacs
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

#ifndef EMACS_SKIA_H
#define EMACS_SKIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

  /* Opaque types */
  typedef struct emacs_skia_surface emacs_skia_surface_t;
  typedef struct emacs_skia_canvas emacs_skia_canvas_t;
  typedef struct emacs_skia_paint emacs_skia_paint_t;
  typedef struct emacs_skia_font emacs_skia_font_t;
  typedef struct emacs_skia_typeface emacs_skia_typeface_t;
  typedef struct emacs_skia_image emacs_skia_image_t;
  typedef struct emacs_skia_gl_context emacs_skia_gl_context_t;
  typedef struct emacs_skia_backend_texture emacs_skia_backend_texture_t;

  /* Color representation: ARGB in native byte order */
  typedef uint32_t emacs_skia_color_t;

#define EMACS_SKIA_COLOR(a, r, g, b)               \
  (((uint32_t) (a) << 24) | ((uint32_t) (r) << 16) \
   | ((uint32_t) (g) << 8) | (uint32_t) (b))

#define EMACS_SKIA_COLOR_RGB(r, g, b) EMACS_SKIA_COLOR (255, r, g, b)

  /* Rectangle */
  typedef struct
  {
    float left, top, right, bottom;
  } emacs_skia_rect_t;

  /* Integer rectangle */
  typedef struct
  {
    int32_t left, top, right, bottom;
  } emacs_skia_irect_t;

  /* Point */
  typedef struct
  {
    float x, y;
  } emacs_skia_point_t;

  /* Glyph ID */
  typedef uint16_t emacs_skia_glyph_t;

  /* Glyph extents (replacement for cairo_text_extents_t) */
  typedef struct
  {
    float x_bearing; /* Left side bearing */
    float
      y_bearing;  /* Top side bearing (negative = above baseline) */
    float width;  /* Glyph width */
    float height; /* Glyph height */
    float x_advance; /* Horizontal advance */
  } emacs_skia_glyph_extents_t;

  /* Font extents (replacement for cairo_font_extents_t) */
  typedef struct
  {
    float ascent;	 /* Distance from baseline to top */
    float descent;	 /* Distance from baseline to bottom */
    float height;	 /* Recommended line height */
    float max_x_advance; /* Maximum horizontal advance */
  } emacs_skia_font_extents_t;

  /* Blend modes */
  typedef enum
  {
    EMACS_SKIA_BLEND_SRC,
    EMACS_SKIA_BLEND_SRC_OVER,
    EMACS_SKIA_BLEND_DIFFERENCE,
  } emacs_skia_blend_mode_t;

  /* Pixel geometry of a render target, used by Skia when deciding whether
     LCD/subpixel text rendering is valid.  UNKNOWN is the safe default when
     the compositor or output transform does not provide a trustworthy
     device-pixel subpixel order.  */
  typedef enum
  {
    EMACS_SKIA_PIXEL_GEOMETRY_UNKNOWN,
    EMACS_SKIA_PIXEL_GEOMETRY_RGB_H,
    EMACS_SKIA_PIXEL_GEOMETRY_BGR_H,
    EMACS_SKIA_PIXEL_GEOMETRY_RGB_V,
    EMACS_SKIA_PIXEL_GEOMETRY_BGR_V,
  } emacs_skia_pixel_geometry_t;

  /* Opaque path type for complex shapes */
  typedef struct emacs_skia_path emacs_skia_path_t;

  /* ============================================================
     Capability Queries
     ============================================================ */

  /* Return the Skia milestone (release number) Emacs was built against.  */
  int emacs_skia_milestone (void);

  /* Query whether specific Skia features are available.
     These functions return true if the feature was compiled in.  */
  bool emacs_skia_has_pdf_support (void);
  bool emacs_skia_has_svg_support (void);

  /* ============================================================
     GL Context (for GPU-accelerated rendering)
     ============================================================ */

  /* Create a GL context using the native GL interface.  This uses
     the GL context the backend has made current.  */
  emacs_skia_gl_context_t *emacs_skia_gl_context_create_native (void);

  void emacs_skia_gl_context_destroy (emacs_skia_gl_context_t *ctx);

  /* Abandon a lost GL context without issuing GL commands. */
  void emacs_skia_gl_context_abandon (
    emacs_skia_gl_context_t *ctx);

  /* Reset the GL context state tracking.  Call this after destroying
     a GL surface to clear Skia's internal caches.  */
  void emacs_skia_gl_context_reset (emacs_skia_gl_context_t *ctx);

  /* Drop the SkImage wrap of GL texture TEXTURE that
     emacs_skia_canvas_draw_gl_texture_rect caches in CTX.  Must be
     called before the texture's GL deletion; a later texture reusing
     the id would otherwise alias the stale wrap.  */
  void emacs_skia_gl_context_forget_gl_texture (
    emacs_skia_gl_context_t *ctx, unsigned int texture);

  /* Return Skia GPU context diagnostics.  Consumed by the development
     pwayl-skia-test-* hooks; keep in sync with that tooling.  */
  bool emacs_skia_gl_context_get_diagnostics (
    emacs_skia_gl_context_t *ctx, void **direct_context,
    int *resource_count, size_t *resource_bytes,
    int *max_resources, size_t *max_resource_bytes,
    size_t *purgeable_bytes);

  /* ============================================================
     Surface
     ============================================================ */

  /* Create a raster (CPU) surface */
  emacs_skia_surface_t *emacs_skia_surface_create_raster (int width,
							  int height);

  /* Create a GPU-backed surface using GL framebuffer */
  emacs_skia_surface_t *emacs_skia_surface_create_gl (
    emacs_skia_gl_context_t *ctx, int width, int height,
    unsigned int framebuffer_id, float scale, bool has_alpha,
    emacs_skia_pixel_geometry_t pixel_geometry);

  void emacs_skia_surface_destroy (emacs_skia_surface_t *surface);

  /* Get canvas from surface */
  emacs_skia_canvas_t *
  emacs_skia_surface_get_canvas (emacs_skia_surface_t *surface);

  /* Flush surface drawing */
  void emacs_skia_surface_flush (emacs_skia_surface_t *surface);

  /* Make an image snapshot from the surface.  If RECT is non-NULL,
     snapshot only that rectangle.  */
  emacs_skia_image_t *emacs_skia_surface_make_image_snapshot (
    emacs_skia_surface_t *surface, const emacs_skia_irect_t *rect);

  /* Read the WIDTH x HEIGHT pixels of SURFACE at X, Y into PIXELS as
     premultiplied BGRA rows of ROW_BYTES bytes.  */
  bool emacs_skia_surface_read_pixels (emacs_skia_surface_t *surface,
				       int x, int y, int width, int height,
				       void *pixels, size_t row_bytes);

  /* Write callback for PNG/document output.
     Returns number of bytes written, or 0 on error.  */
  typedef size_t (*emacs_skia_write_fn) (void *ctx, const void *data,
					 size_t size);

  /* Write surface to PNG using a callback function.
     Returns true on success, false on failure.  */
  bool emacs_skia_surface_write_to_png (emacs_skia_surface_t *surface,
					emacs_skia_write_fn write_fn,
					void *write_ctx);

  /* ============================================================
     Canvas (drawing context)
     ============================================================ */

  /* State save/restore */
  void emacs_skia_canvas_save (emacs_skia_canvas_t *canvas);
  void emacs_skia_canvas_restore (emacs_skia_canvas_t *canvas);

  /* Clear entire canvas */
  void emacs_skia_canvas_clear (emacs_skia_canvas_t *canvas,
				emacs_skia_color_t color);

  /* Clipping */
  void emacs_skia_canvas_clip_rect (emacs_skia_canvas_t *canvas,
				    const emacs_skia_rect_t *rect);

  /* Drawing primitives */
  void emacs_skia_canvas_draw_rect (emacs_skia_canvas_t *canvas,
				    const emacs_skia_rect_t *rect,
				    emacs_skia_paint_t *paint);

  /* Draw glyphs at specified positions */
  void emacs_skia_canvas_draw_glyphs (
    emacs_skia_canvas_t *canvas, int count,
    const emacs_skia_glyph_t *glyphs,
    const emacs_skia_point_t *positions, emacs_skia_point_t origin,
    emacs_skia_font_t *font, emacs_skia_paint_t *paint);

  void emacs_skia_canvas_draw_image_rect (
    emacs_skia_canvas_t *canvas, emacs_skia_image_t *image,
    const emacs_skia_rect_t *src, const emacs_skia_rect_t *dst,
    bool smooth, emacs_skia_paint_t *paint);

  /* Draw a GL texture by borrowing it into the Skia GL context.  The
     caller retains ownership of the GL texture, must keep it alive
     until the drawing surface's flush, and must call
     emacs_skia_gl_context_forget_gl_texture before deleting it (the
     borrow wrap is cached in CTX and reused across draws).  */
  void emacs_skia_canvas_draw_gl_texture_rect (
    emacs_skia_canvas_t *canvas, emacs_skia_gl_context_t *ctx,
    unsigned int texture, unsigned int gl_format, int width, int height,
    bool has_alpha, const emacs_skia_rect_t *src,
    const emacs_skia_rect_t *dst, bool smooth, emacs_skia_paint_t *paint);

  /* Render SRC_TEXTURE into DST_TEXTURE using the current Skia GL context.
     The caller retains ownership of both GL textures.  */
  bool emacs_skia_render_gl_texture_to_texture (
    emacs_skia_gl_context_t *ctx,
    unsigned int src_texture, unsigned int src_gl_format,
    int src_width, int src_height, bool src_has_alpha,
    unsigned int dst_texture, unsigned int dst_gl_format,
    int dst_width, int dst_height, bool smooth);

  /* Draw image with transformation applied.  */
  void emacs_skia_canvas_draw_image_transformed (
    emacs_skia_canvas_t *canvas, emacs_skia_image_t *image,
    const double matrix[3][3], float x, float y, bool smooth,
    emacs_skia_paint_t *paint);

  /* Draw a path */
  void emacs_skia_canvas_draw_path (emacs_skia_canvas_t *canvas,
				    emacs_skia_path_t *path,
				    emacs_skia_paint_t *paint);

  /* ============================================================
     Path (for complex shapes)
     ============================================================ */

  emacs_skia_path_t *emacs_skia_path_create (void);
  void emacs_skia_path_destroy (emacs_skia_path_t *path);

  /* Path construction */
  void emacs_skia_path_move_to (emacs_skia_path_t *path, float x,
				float y);
  void emacs_skia_path_line_to (emacs_skia_path_t *path, float x,
				float y);

  /* Add an arc to the path
     oval: bounding rectangle of the ellipse
     start_angle: starting angle in degrees
     sweep_angle: arc extent in degrees */
  void emacs_skia_path_arc_to (emacs_skia_path_t *path,
			       const emacs_skia_rect_t *oval,
			       float start_angle, float sweep_angle,
			       bool force_move_to);

  /* Add a rectangle to the path */
  void emacs_skia_path_add_rect (emacs_skia_path_t *path,
				 const emacs_skia_rect_t *rect);

  /* Clip canvas to path */
  void emacs_skia_canvas_clip_path (emacs_skia_canvas_t *canvas,
				    emacs_skia_path_t *path);

  /* ============================================================
     Paint (style and color)
     ============================================================ */

  emacs_skia_paint_t *emacs_skia_paint_create (void);
  void emacs_skia_paint_destroy (emacs_skia_paint_t *paint);

  void emacs_skia_paint_set_color (emacs_skia_paint_t *paint,
				   emacs_skia_color_t color);
  void emacs_skia_paint_set_blend_mode (emacs_skia_paint_t *paint,
					emacs_skia_blend_mode_t mode);

  /* Fill vs stroke */
  void emacs_skia_paint_set_stroke (emacs_skia_paint_t *paint,
				    bool stroke);
  void emacs_skia_paint_set_stroke_width (emacs_skia_paint_t *paint,
					  float width);

  /* Dash pattern for strokes.
     Pass NULL for INTERVALS to clear the dash pattern.  Otherwise,
     INTERVALS must have an even COUNT of on/off lengths.  */
  void emacs_skia_paint_set_dash (emacs_skia_paint_t *paint,
				  const float *intervals, int count,
				  float phase);

  /* ============================================================
     Font and Typeface
     ============================================================ */

  typedef enum emacs_skia_font_hinting
  {
    EMACS_SKIA_FONT_HINTING_NONE,
    EMACS_SKIA_FONT_HINTING_SLIGHT,
    EMACS_SKIA_FONT_HINTING_NORMAL,
    EMACS_SKIA_FONT_HINTING_FULL
  } emacs_skia_font_hinting_t;

  typedef enum emacs_skia_font_subpixel_rendering
  {
    EMACS_SKIA_FONT_SUBPIXEL_RENDERING_NONE,
    EMACS_SKIA_FONT_SUBPIXEL_RENDERING_RGB,
    EMACS_SKIA_FONT_SUBPIXEL_RENDERING_BGR,
    EMACS_SKIA_FONT_SUBPIXEL_RENDERING_VRGB,
    EMACS_SKIA_FONT_SUBPIXEL_RENDERING_VBGR
  } emacs_skia_font_subpixel_rendering_t;

  typedef struct emacs_skia_font_render_params
  {
    bool antialiasing;
    bool subpixel_positioning;
    bool autohint;
    bool use_bitmaps;
    bool allow_subpixel_antialiasing;
    /* Synthetic bold (fontconfig FC_EMBOLDEN).  */
    bool embolden;
    emacs_skia_font_hinting_t hinting;
    emacs_skia_font_subpixel_rendering_t subpixel_rendering;
    /* 2x2 glyph-space transform (fontconfig FC_MATRIX), identity by
       default.  SkFont can express the x-scale and x-shear components
       (fontconfig's synthetic oblique); yx and yy are carried for
       completeness but not representable, so they are ignored.  */
    double matrix_xx, matrix_xy, matrix_yx, matrix_yy;
  } emacs_skia_font_render_params_t;

  void emacs_skia_font_render_params_init (
    emacs_skia_font_render_params_t *params);

#ifdef HAVE_FONTCONFIG
  /* Forward declaration for FcPattern */
  struct _FcPattern;
  typedef struct _FcPattern FcPattern;

  /* Load a typeface from a fontconfig pattern
     (replacement for cairo_ft_font_face_create_for_pattern) */
  emacs_skia_typeface_t *
  emacs_skia_typeface_create_from_fc_pattern (FcPattern *pattern);

  void emacs_skia_font_render_params_from_fc_pattern (
    FcPattern *pattern, emacs_skia_font_render_params_t *params);
#endif

  void emacs_skia_typeface_destroy (emacs_skia_typeface_t *typeface);

  /* Create a font from a typeface at given size */
  emacs_skia_font_t *
  emacs_skia_font_create (emacs_skia_typeface_t *typeface,
			  float size);

  emacs_skia_font_t *
  emacs_skia_font_create_with_render_params (
    emacs_skia_typeface_t *typeface, float size,
    const emacs_skia_font_render_params_t *params);

  void emacs_skia_font_destroy (emacs_skia_font_t *font);

  /* Get font extents (replacement for cairo_scaled_font_extents) */
  void
  emacs_skia_font_get_extents (emacs_skia_font_t *font,
			       emacs_skia_font_extents_t *extents);

  /* Get glyph extents (replacement for
     cairo_scaled_font_glyph_extents) Returns extents for each glyph
     in the array. */
  void emacs_skia_font_get_glyph_extents (
    emacs_skia_font_t *font, const emacs_skia_glyph_t *glyphs,
    int count, emacs_skia_glyph_extents_t *extents);

  /* Convert single Unicode codepoint to glyph */
  emacs_skia_glyph_t
  emacs_skia_font_char_to_glyph (emacs_skia_font_t *font,
				 int32_t codepoint);

  /* ============================================================
     Image
     ============================================================ */

  /* Create an image from xmalloc-allocated BGRA pixel data
     (Cairo/native format).  This takes ownership of PIXELS, which on
     little-endian machines is BGRA when viewed as bytes.  */
  emacs_skia_image_t *emacs_skia_image_create_from_bgra_pixels (
    int width, int height, void *pixels, size_t row_bytes,
    bool has_alpha);

  void emacs_skia_image_destroy (emacs_skia_image_t *image);

  size_t emacs_skia_image_size_in_bytes (emacs_skia_image_t *image);
  int emacs_skia_image_width (emacs_skia_image_t *image);
  int emacs_skia_image_height (emacs_skia_image_t *image);

  /* Upload IMAGE to the current Skia GL context and return the owned
     backend texture plus its GL texture id and internal format.  The
     caller must destroy the backend texture while a compatible GL context
     is current.  */
  bool emacs_skia_image_make_gl_texture (
    emacs_skia_gl_context_t *ctx, emacs_skia_image_t *image,
    emacs_skia_backend_texture_t **backend_texture,
    unsigned int *texture, unsigned int *gl_format);

  void emacs_skia_backend_texture_destroy (
    emacs_skia_backend_texture_t *backend_texture, bool release_texture);

  /* Scale IMAGE into a newly allocated RGBA pixel buffer.  ROW_BYTES,
     if non-NULL, receives the returned buffer's row stride.  The
     caller must free the returned buffer with xfree.  */
  unsigned char *emacs_skia_image_to_rgba_pixels (
    emacs_skia_image_t *image, int width, int height, size_t *row_bytes);

  /* Scale IMAGE into a newly allocated premultiplied RGBA pixel buffer.
     ROW_BYTES, if non-NULL, receives the returned buffer's row stride.
     The caller must free the returned buffer with xfree.  */
  unsigned char *emacs_skia_image_to_premultiplied_rgba_pixels (
    emacs_skia_image_t *image, int width, int height, size_t *row_bytes);

  /* Create a 1-bit (A1 format) image from packed bitmap data.
     This is used for fringe bitmaps and stipple patterns.
     data: packed 1-bit data, LSB first, rows padded to byte boundary
     width, height: dimensions in pixels
     stride: bytes per row (0 = calculate from width) */
  emacs_skia_image_t *emacs_skia_image_create_from_bitmap (
    const unsigned char *data, int width, int height, int stride);

  /* Create a tiled shader/pattern from an image for stipple fills.
     Pass NULL for IMAGE to clear the shader.  */
  void emacs_skia_paint_set_image_shader (emacs_skia_paint_t *paint,
					  emacs_skia_image_t *image);

  /* ============================================================
     Document Export (PDF/SVG)
     ============================================================ */

  /* Opaque document type for multi-page PDF output */
  typedef struct emacs_skia_document emacs_skia_document_t;

  /* Create a PDF document that writes to a callback.  */
  emacs_skia_document_t *
  emacs_skia_document_create_pdf (emacs_skia_write_fn write_fn,
				  void *write_ctx);

  /* Begin a new page in the document.
     Returns a canvas to draw on.  */
  emacs_skia_canvas_t *
  emacs_skia_document_begin_page (emacs_skia_document_t *doc,
				  float width, float height);

  /* End the current page.  */
  void emacs_skia_document_end_page (emacs_skia_document_t *doc);

  /* Close and finalize the document.
     This must be called to complete the output.  */
  void emacs_skia_document_close (emacs_skia_document_t *doc);

  /* Create an SVG canvas that writes to a callback.
     SVG is a single-page format, so there's no document concept.
     The returned canvas should be destroyed with
     emacs_skia_svg_canvas_finish() when done.  */
  emacs_skia_canvas_t *
  emacs_skia_svg_canvas_create (emacs_skia_write_fn write_fn,
				void *write_ctx, float width,
				float height);

  /* Finish and close the SVG canvas.
     This writes the closing SVG tags and finalizes output.  */
  void emacs_skia_svg_canvas_finish (emacs_skia_canvas_t *canvas);

#ifdef __cplusplus
}
#endif

#endif /* EMACS_SKIA_H */
