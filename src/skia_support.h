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
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.  */

#ifndef SKIA_SUPPORT_H
#define SKIA_SUPPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fontconfig/fontconfig.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* Opaque types.  */
typedef struct skia_surface skia_surface_t;
typedef struct skia_canvas skia_canvas_t;
typedef struct skia_paint skia_paint_t;
typedef struct skia_font skia_font_t;
typedef struct skia_typeface skia_typeface_t;
typedef struct skia_image skia_image_t;
typedef struct skia_gl_context skia_gl_context_t;
typedef struct skia_path skia_path_t;
typedef struct skia_document skia_document_t;

/* A color: ARGB in native byte order.  */
typedef uint32_t skia_color_t;

#define SKIA_COLOR(a, r, g, b)				\
  (((uint32_t) (a) << 24) | ((uint32_t) (r) << 16)	\
   | ((uint32_t) (g) << 8) | (uint32_t) (b))

#define SKIA_COLOR_RGB(r, g, b) SKIA_COLOR (255, r, g, b)

typedef struct
{
  float left, top, right, bottom;
} skia_rect_t;

typedef struct
{
  float x, y;
} skia_point_t;

typedef uint16_t skia_glyph_t;

/* Glyph extents relative to the origin, Y growing downward.  */
typedef struct
{
  float x_bearing;
  /* Negative above the baseline.  */
  float y_bearing;
  float width;
  float height;
  float x_advance;
} skia_glyph_extents_t;

/* Font extents.  The ascent and descent are positive.  */
typedef struct
{
  float ascent;
  float descent;
  /* The recommended line height.  */
  float height;
  float max_x_advance;
} skia_font_extents_t;

typedef enum
{
  SKIA_BLEND_SRC,
  SKIA_BLEND_SRC_OVER,
  SKIA_BLEND_DIFFERENCE,
} skia_blend_mode_t;

/* Write callback for PNG and document output.  Return the number of
   bytes written, or 0 on error.  */
typedef size_t (*skia_write_fn) (void *ctx, const void *data, size_t size);



/* Capability Queries.  */

/* Return the Skia milestone (release number) Emacs was built against.  */
extern int skia_milestone (void);

/* Return true if the feature was compiled in.  */
extern bool skia_has_pdf_support (void);
extern bool skia_has_svg_support (void);



/* GL Context.  */

/* Return a new Skia context for the GL context the backend has made
   current, or NULL on failure.  Free it with
   skia_gl_context_destroy.  */
extern skia_gl_context_t *skia_gl_context_create_native (void);

/* Free CTX, which may be NULL.  Unless CTX was abandoned, its GL
   context must be current.  */
extern void skia_gl_context_destroy (skia_gl_context_t *ctx);

/* Abandon the lost GL context of CTX without issuing GL commands.  */
extern void skia_gl_context_abandon (skia_gl_context_t *ctx);

/* Make CTX forget the GL state it tracks.  Call this after changing
   GL state outside Skia.  */
extern void skia_gl_context_reset (skia_gl_context_t *ctx);



/* Surface.  */

/* Return a new raster (CPU) surface of WIDTH x HEIGHT pixels, or NULL
   on failure.  Free it with skia_surface_destroy.  */
extern skia_surface_t *skia_surface_create_raster (int width, int height);

/* Return a new surface of WIDTH x HEIGHT pixels that draws to the GL
   framebuffer FRAMEBUFFER_ID through CTX, or NULL on failure.  Free it
   with skia_surface_destroy.  */
extern skia_surface_t *
skia_surface_create_gl (skia_gl_context_t *ctx, int width, int height,
			unsigned int framebuffer_id, bool has_alpha);

/* Free SURFACE, which may be NULL, and its canvas.  */
extern void skia_surface_destroy (skia_surface_t *surface);

/* Return the canvas of SURFACE.  SURFACE owns it; it is valid until
   skia_surface_destroy.  */
extern skia_canvas_t *skia_surface_get_canvas (skia_surface_t *surface);

/* Flush the pending drawing of the GPU surface SURFACE.  */
extern void skia_surface_flush (skia_surface_t *surface);

/* Read the WIDTH x HEIGHT pixels of SURFACE at X, Y into PIXELS as
   premultiplied BGRA rows of ROW_BYTES bytes.  */
extern bool skia_surface_read_pixels (skia_surface_t *surface,
				      int x, int y, int width, int height,
				      void *pixels, size_t row_bytes);

/* Write SURFACE as PNG through WRITE_FN, which is called with
   WRITE_CTX.  Return true on success.  */
extern bool skia_surface_write_to_png (skia_surface_t *surface,
				       skia_write_fn write_fn,
				       void *write_ctx);



/* Canvas.  */

/* Save and restore the clip and transform of CANVAS.  */
extern void skia_canvas_save (skia_canvas_t *canvas);
extern void skia_canvas_restore (skia_canvas_t *canvas);

/* Fill the whole of CANVAS with COLOR.  */
extern void skia_canvas_clear (skia_canvas_t *canvas, skia_color_t color);

/* Intersect the clip of CANVAS with RECT.  */
extern void skia_canvas_clip_rect (skia_canvas_t *canvas,
				   const skia_rect_t *rect);

/* Intersect the clip of CANVAS with PATH.  */
extern void skia_canvas_clip_path (skia_canvas_t *canvas, skia_path_t *path);

/* Draw RECT on CANVAS with PAINT.  */
extern void skia_canvas_draw_rect (skia_canvas_t *canvas,
				   const skia_rect_t *rect,
				   skia_paint_t *paint);

/* Draw the COUNT GLYPHS of FONT on CANVAS with PAINT, each at its
   element of POSITIONS relative to ORIGIN.  */
extern void skia_canvas_draw_glyphs (skia_canvas_t *canvas, int count,
				     const skia_glyph_t *glyphs,
				     const skia_point_t *positions,
				     skia_point_t origin,
				     skia_font_t *font, skia_paint_t *paint);

/* Draw the rectangle SRC of IMAGE scaled to DST on CANVAS, with linear
   filtering if SMOOTH.  SRC may be NULL, which means the whole image,
   and PAINT may be NULL.  */
extern void skia_canvas_draw_image_rect (skia_canvas_t *canvas,
					 skia_image_t *image,
					 const skia_rect_t *src,
					 const skia_rect_t *dst,
					 bool smooth, skia_paint_t *paint);

/* Draw IMAGE at X, Y on CANVAS, transformed by the inverse of MATRIX,
   which maps display to image coordinates.  PAINT may be NULL.  */
extern void skia_canvas_draw_image_transformed (skia_canvas_t *canvas,
						skia_image_t *image,
						const double matrix[3][3],
						float x, float y,
						bool smooth,
						skia_paint_t *paint);

/* Draw PATH on CANVAS with PAINT.  */
extern void skia_canvas_draw_path (skia_canvas_t *canvas, skia_path_t *path,
				   skia_paint_t *paint);



/* Paint.  */

/* Return a new antialiasing paint, or NULL on failure.  Free it with
   skia_paint_destroy.  */
extern skia_paint_t *skia_paint_create (void);
extern void skia_paint_destroy (skia_paint_t *paint);

extern void skia_paint_set_color (skia_paint_t *paint, skia_color_t color);
extern void skia_paint_set_blend_mode (skia_paint_t *paint,
				       skia_blend_mode_t mode);

/* Make PAINT stroke if STROKE, else fill.  */
extern void skia_paint_set_stroke (skia_paint_t *paint, bool stroke);
extern void skia_paint_set_stroke_width (skia_paint_t *paint, float width);

/* Make PAINT fill with IMAGE tiled, for stipples.  Pass NULL for IMAGE
   to clear the shader.  */
extern void skia_paint_set_image_shader (skia_paint_t *paint,
					 skia_image_t *image);



/* Font and Typeface.  */

typedef enum skia_font_hinting
{
  SKIA_FONT_HINTING_NONE,
  SKIA_FONT_HINTING_SLIGHT,
  SKIA_FONT_HINTING_NORMAL,
  SKIA_FONT_HINTING_FULL
} skia_font_hinting_t;

typedef struct skia_font_render_params
{
  bool antialiasing;
  bool autohint;
  bool use_bitmaps;
  /* Synthetic bold (fontconfig FC_EMBOLDEN).  */
  bool embolden;
  skia_font_hinting_t hinting;
  /* The horizontal scale and shear for SkFont, from fontconfig's
     FC_MATRIX: xx, and xy negated for Skia's Y-down text space; 1 and
     0 by default.  */
  double scale_x, skew_x;
} skia_font_render_params_t;

/* Return the typeface of the font file PATTERN names, or NULL on
   failure.  Free it with skia_typeface_destroy.  */
extern skia_typeface_t *
skia_typeface_create_from_fc_pattern (FcPattern *pattern);

/* Set PARAMS from the rendering properties of PATTERN.  */
extern void
skia_font_render_params_from_fc_pattern (FcPattern *pattern,
					 skia_font_render_params_t *params);

/* Free TYPEFACE, which may be NULL.  Fonts created from it remain
   valid.  */
extern void skia_typeface_destroy (skia_typeface_t *typeface);

/* Return a font of TYPEFACE at SIZE pixels rendered according to
   PARAMS, or NULL on failure.  Free it with skia_font_destroy.  */
extern skia_font_t *skia_font_create (skia_typeface_t *typeface, float size,
				      const skia_font_render_params_t *params);

extern void skia_font_destroy (skia_font_t *font);

/* Store the extents of FONT in EXTENTS.  */
extern void skia_font_get_extents (skia_font_t *font,
				   skia_font_extents_t *extents);

/* Store the extents of each of the COUNT GLYPHS of FONT in
   EXTENTS.  */
extern void skia_font_get_glyph_extents (skia_font_t *font,
					 const skia_glyph_t *glyphs,
					 int count,
					 skia_glyph_extents_t *extents);

/* Return the glyph of FONT for the character CODEPOINT, or 0 if it
   has none.  */
extern skia_glyph_t skia_font_char_to_glyph (skia_font_t *font,
					     int32_t codepoint);



/* Image.  */

/* Return an image of the WIDTH x HEIGHT xmalloc-allocated PIXELS, in
   rows of ROW_BYTES bytes, or NULL on failure.  This takes ownership
   of PIXELS, which on little-endian machines is BGRA when viewed as
   bytes.  Free the image with skia_image_destroy.  */
extern skia_image_t *skia_image_create_from_bgra_pixels (int width,
							 int height,
							 void *pixels,
							 size_t row_bytes,
							 bool has_alpha);

/* Replace the pixels of the opaque raster IMAGE with a copy of the
   BGRA PIXELS of the same size.  The alpha values of PIXELS are
   ignored.  */
extern bool skia_image_replace_bgra_pixels (skia_image_t *image,
					    const uint32_t *pixels);

/* Free IMAGE, which may be NULL.  */
extern void skia_image_destroy (skia_image_t *image);

/* Return the size of the pixels of IMAGE in bytes, and its dimensions
   in pixels; 0 if IMAGE is NULL.  */
extern size_t skia_image_size_in_bytes (skia_image_t *image);
extern int skia_image_width (skia_image_t *image);
extern int skia_image_height (skia_image_t *image);

/* Upload IMAGE to CTX and return a GPU-backed copy owned by Skia,
   with mipmaps if MIPMAPPED.  Destroy it with skia_image_destroy
   while CTX's GL context is current, or after the context was
   abandoned.  */
extern skia_image_t *skia_image_make_gpu (skia_gl_context_t *ctx,
					  skia_image_t *image,
					  bool mipmapped);

/* Upload the WIDTH x HEIGHT BGRA PIXELS to CTX and return a GPU-backed
   image of them, with mipmaps if MIPMAPPED, whose pixels
   skia_image_write_gpu_pixels can replace.  Draw it with
   skia_canvas_draw_image_rect, which ignores the alpha values of
   PIXELS.  Destroy it like the result of skia_image_make_gpu.  */
extern skia_image_t *skia_image_make_gpu_writable (skia_gl_context_t *ctx,
						   int width, int height,
						   const void *pixels,
						   bool mipmapped);

/* Replace the pixels of GPU, made by skia_image_make_gpu_writable,
   with the BGRA PIXELS of the same size, while its GL context is
   current.  */
extern bool skia_image_write_gpu_pixels (skia_image_t *gpu,
					 const void *pixels);

/* Return an alpha image of the WIDTH x HEIGHT 1-bit bitmap DATA, or
   NULL on failure.  DATA is packed LSB first in rows of STRIDE bytes.
   This is used for fringe bitmaps and stipple patterns.  Free the
   image with skia_image_destroy.  */
extern skia_image_t *skia_image_create_from_bitmap (const unsigned char *data,
						    int width, int height,
						    int stride);



/* Path.  */

/* Return a new empty path, or NULL on failure.  Free it with
   skia_path_destroy.  */
extern skia_path_t *skia_path_create (void);
extern void skia_path_destroy (skia_path_t *path);

extern void skia_path_move_to (skia_path_t *path, float x, float y);
extern void skia_path_line_to (skia_path_t *path, float x, float y);

/* Add to PATH an arc of the ellipse bounded by OVAL, from START_ANGLE
   and extending SWEEP_ANGLE, both in degrees.  */
extern void skia_path_arc_to (skia_path_t *path, const skia_rect_t *oval,
			      float start_angle, float sweep_angle,
			      bool force_move_to);

/* Add RECT to PATH.  */
extern void skia_path_add_rect (skia_path_t *path, const skia_rect_t *rect);



/* Document Export (PDF/SVG).  */

/* Return a new PDF document that writes through WRITE_FN, which is
   called with WRITE_CTX, or NULL on failure.  WRITE_CTX must outlive
   the document.  Finish it with skia_document_close.  */
extern skia_document_t *skia_document_create_pdf (skia_write_fn write_fn,
						  void *write_ctx);

/* End the current page of DOC, if any, and begin a new one of WIDTH x
   HEIGHT points.  Return a canvas to draw on, or NULL on failure.
   The canvas belongs to DOC and is valid until the page ends.  */
extern skia_canvas_t *skia_document_begin_page (skia_document_t *doc,
						float width, float height);

/* End the current page of DOC.  */
extern void skia_document_end_page (skia_document_t *doc);

/* Write the rest of DOC and free it.  This must be called to complete
   the output.  */
extern void skia_document_close (skia_document_t *doc);

/* Return a new WIDTH x HEIGHT canvas that writes SVG through WRITE_FN,
   which is called with WRITE_CTX, or NULL on failure.  WRITE_CTX must
   outlive the canvas.  Finish it with skia_svg_canvas_finish.  */
extern skia_canvas_t *skia_svg_canvas_create (skia_write_fn write_fn,
					      void *write_ctx,
					      float width, float height);

/* Write the closing SVG tags of CANVAS, made by
   skia_svg_canvas_create, and free it.  */
extern void skia_svg_canvas_finish (skia_canvas_t *canvas);

#ifdef __cplusplus
}
#endif

#endif /* SKIA_SUPPORT_H */
