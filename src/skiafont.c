/* skiafont.c -- FreeType font driver with Skia rendering.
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

/* Font driver that lists and matches fonts through Fontconfig (see
   ftfont.c), measures and draws glyphs with Skia, and keeps a FreeType
   face for shaping and underline metrics.  */

#include <config.h>

#ifdef USE_SKIA

# include <fontconfig/fontconfig.h>
# include <ft2build.h>
# include <math.h>
# include FT_FREETYPE_H

# include "lisp.h"
# include "blockinput.h"
# include "charset.h"
# include "composite.h"
# include "dispextern.h"
# include "font.h"
# include "ftfont.h"
# include "pdumper.h"
# include TERM_HEADER

/* We extend font_info to include Skia-specific data.  */
struct skia_font_info
{
  /* The base font_info from ftfont.  */
  struct font_info base;

  /* Skia font object (typeface + size).  */
  skia_font_t *skia_font;

  /* Glyph codes of BMP characters, in lazily filled blocks indexed by
     the high byte.  */
  unsigned int **glyphs;
};

# define METRICS_NCOLS_PER_ROW (128)
# define SKIAFONT_GLYPH_CACHE_BLOCKS 0x100
# define SKIAFONT_GLYPH_CACHE_BLOCK_SIZE 0x100

enum metrics_status
{
  METRICS_INVALID = -1, /* metrics entry is invalid */
};

# define METRICS_STATUS(metrics) \
   ((metrics)->ascent + (metrics)->descent)
# define METRICS_SET_STATUS(metrics, status) \
   ((metrics)->ascent = 0, (metrics)->descent = (status))

static int
skiafont_glyph_extents (struct font *font, unsigned glyph,
			struct font_metrics *metrics)
{
  struct skia_font_info *skiafont_info
    = (struct skia_font_info *) font;
  struct font_info *ftfont_info = &skiafont_info->base;
  int row, col;
  struct font_metrics *cache;

  row = glyph / METRICS_NCOLS_PER_ROW;
  col = glyph % METRICS_NCOLS_PER_ROW;
  if (row >= ftfont_info->metrics_nrows)
    {
      ftfont_info->metrics
	= xrealloc (ftfont_info->metrics,
		    sizeof (struct font_metrics *) * (row + 1));
      memset (ftfont_info->metrics + ftfont_info->metrics_nrows, 0,
	      (sizeof (struct font_metrics *)
	       * (row + 1 - ftfont_info->metrics_nrows)));
      ftfont_info->metrics_nrows = row + 1;
    }
  if (ftfont_info->metrics[row] == NULL)
    {
      struct font_metrics *new;
      int i;

      new = xmalloc (sizeof (struct font_metrics)
		     * METRICS_NCOLS_PER_ROW);
      for (i = 0; i < METRICS_NCOLS_PER_ROW; i++)
	METRICS_SET_STATUS (new + i, METRICS_INVALID);
      ftfont_info->metrics[row] = new;
    }
  cache = ftfont_info->metrics[row] + col;

  if (METRICS_STATUS (cache) == METRICS_INVALID)
    {
      skia_glyph_t skia_glyph = glyph;
      skia_glyph_extents_t extents;

      skia_font_get_glyph_extents (skiafont_info->skia_font,
				   &skia_glyph, 1,
				   &extents);
      cache->lbearing = floor (extents.x_bearing);
      cache->rbearing = ceil (extents.width + extents.x_bearing);
      cache->width = lround (extents.x_advance);
      /* Subtract a small number so that floating-point inaccuracy
	 does not round the ascent up (bug#44284).  */
      cache->ascent = ceil (-(double) extents.y_bearing - 1.0 / 256);
      cache->descent = ceil (extents.height + extents.y_bearing);
    }

  if (metrics)
    *metrics = *cache;

  return cache->width;
}

static Lisp_Object
skiafont_list (struct frame *f, Lisp_Object spec)
{
  return ftfont_list2 (f, spec, Qskia);
}

static Lisp_Object
skiafont_match (struct frame *f, Lisp_Object spec)
{
  return ftfont_match2 (f, spec, Qskia);
}

/* FreeType library used to open faces.  */
static FT_Library ft_library;

/* Size FT_FACE to SIZE pixels.  A bitmap-only face such as a CBDT
   color emoji font accepts only its fixed strikes, so select the
   nearest one.  */
static bool
skiafont_set_face_size (FT_Face ft_face, int size)
{
  if (FT_Set_Pixel_Sizes (ft_face, size, size) == 0)
    return true;
  if (FT_IS_SCALABLE (ft_face))
    return false;

  FT_Pos want = (FT_Pos) size << 6;
  int best = 0;
  for (int i = 1; i < ft_face->num_fixed_sizes; i++)
    if (eabs (ft_face->available_sizes[i].y_ppem - want)
	< eabs (ft_face->available_sizes[best].y_ppem - want))
      best = i;
  return FT_Select_Size (ft_face, best) == 0;
}

static void
skiafont_fc_pattern_destroy_unwind (void *pattern)
{
  FcPatternDestroy ((FcPattern *) pattern);
}

static void
skiafont_font_destroy_unwind (void *skia_font)
{
  skia_font_destroy (skia_font);
}

static void
skiafont_face_done_unwind (void *ft_face)
{
  FT_Done_Face (ft_face);
}

/* Set the width metrics of FONT from the printable ASCII glyphs of
   SKIA_FONT, or to FALLBACK if none of them has a width.  */
static void
skiafont_measure_ascii (struct font *font, skia_font_t *skia_font,
			int fallback)
{
  int n = 0;

  font->min_width = font->max_width = 0;
  font->average_width = font->space_width = 0;
  for (int c = 32; c < 127; c++)
    {
      skia_glyph_t glyph = skia_font_char_to_glyph (skia_font, c);
      int this_width = skiafont_glyph_extents (font, glyph, NULL);

      if (this_width > 0)
	{
	  if (!font->min_width || font->min_width > this_width)
	    font->min_width = this_width;
	  if (this_width > font->max_width)
	    font->max_width = this_width;
	  if (c == 32)
	    font->space_width = this_width;
	  font->average_width += this_width;
	  n++;
	}
    }
  if (n)
    font->average_width /= n;
  else
    font->min_width = font->max_width = font->average_width = fallback;
  if (!font->space_width)
    font->space_width = font->average_width;
}

static Lisp_Object
skiafont_open (struct frame *f, Lisp_Object entity, int pixel_size)
{
  FcResult result;
  Lisp_Object val, filename, font_object;
  FcPattern *pat, *match;
  struct skia_font_info *skiafont_info;
  struct font *font;
  double size = 0;
  int font_index = 0;
  FT_Face ft_face = NULL;
  skia_font_extents_t extents;
  skia_typeface_t *typeface;
  skia_font_t *skia_font = NULL;

  val = assq_no_quit (QCfont_entity, AREF (entity, FONT_EXTRA_INDEX));
  if (!CONSP (val))
    return Qnil;
  val = XCDR (val);
  filename = XCAR (val);
  size = XFIXNUM (AREF (entity, FONT_SIZE_INDEX));
  if (size == 0)
    size = pixel_size;

  block_input ();

  pat = ftfont_entity_pattern (entity, pixel_size);
  FcConfigSubstitute (NULL, pat, FcMatchPattern);
  FcDefaultSubstitute (pat);
  match = FcFontMatch (NULL, pat, &result);
  if (match)
    ftfont_fix_match (pat, match);
  FcPatternDestroy (pat);
  if (!match)
    {
      unblock_input ();
      return Qnil;
    }
  /* font_build_object and xzalloc can signal.  */
  specpdl_ref count = SPECPDL_INDEX ();
  record_unwind_protect_ptr (skiafont_fc_pattern_destroy_unwind, match);

  FcPatternGetInteger (match, FC_INDEX, 0, &font_index);

  /* Create Skia typeface and font, using fontconfig pattern to
     correctly handle font index for TTC (TrueType Collection) files.  */
  typeface = skia_typeface_create_from_fc_pattern (match);
  if (typeface)
    {
      skia_font_render_params_t render_params;

      skia_font_render_params_from_fc_pattern
	(match, &render_params);
      skia_font = skia_font_create (typeface, size, &render_params);
      skia_typeface_destroy (typeface);
    }

  /* Open the FreeType face for encoding, shaping and underline metrics.  */
  if (!skia_font
      || (!ft_library && FT_Init_FreeType (&ft_library) != 0)
      || FT_New_Face (ft_library, SSDATA (filename), font_index,
		      &ft_face) != 0
      || !skiafont_set_face_size (ft_face, size))
    {
      if (ft_face)
	FT_Done_Face (ft_face);
      if (skia_font)
	skia_font_destroy (skia_font);
      unbind_to (count, Qnil);
      unblock_input ();
      return Qnil;
    }
  specpdl_ref font_count = SPECPDL_INDEX ();
  record_unwind_protect_ptr (skiafont_font_destroy_unwind, skia_font);
  specpdl_ref face_count = SPECPDL_INDEX ();
  record_unwind_protect_ptr (skiafont_face_done_unwind, ft_face);

  /* The skiahb driver shares this open hook.  */
  font_object = font_build_object (VECSIZE (struct skia_font_info),
				   AREF (entity, FONT_TYPE_INDEX),
				   entity, size);
  skiafont_info
    = (struct skia_font_info *) XFONT_OBJECT (font_object);
  skiafont_info->glyphs = xzalloc (SKIAFONT_GLYPH_CACHE_BLOCKS
				   * sizeof *skiafont_info->glyphs);
  clear_unwind_protect (face_count);
  clear_unwind_protect (font_count);
  skiafont_info->skia_font = skia_font;

  font = &skiafont_info->base.font;
  font->pixel_size = size;
# ifdef HAVE_HARFBUZZ
  if (EQ (AREF (font_object, FONT_TYPE_INDEX), Qskiahb))
    font->driver = &skiahbfont_driver;
  else
# endif
    font->driver = &skiafont_driver;
  font->encoding_charset = -1;
  font->repertory_charset = -1;
  font->default_ascent = 0;
  font->vertical_centering = false;
  font->baseline_offset = 0;
  font->relative_compose = 0;

  skiafont_info->base.metrics = NULL;
  skiafont_info->base.metrics_nrows = 0;
  skiafont_info->base.bitmap_position_unit = 0;
  skiafont_info->base.ft_face = ft_face;
  skiafont_info->base.ft_size = ft_face->size;

  {
    FcMatrix *fc_matrix;
    skiafont_info->base.matrix.xx = 0;
    skiafont_info->base.matrix.yy = 0;
    skiafont_info->base.matrix.xy = 0;
    skiafont_info->base.matrix.yx = 0;
    if (FcPatternGetMatrix (match, FC_MATRIX, 0, &fc_matrix)
	== FcResultMatch)
      {
	skiafont_info->base.matrix.xx = 0x10000L * fc_matrix->xx;
	skiafont_info->base.matrix.yy = 0x10000L * fc_matrix->yy;
	skiafont_info->base.matrix.xy = 0x10000L * fc_matrix->xy;
	skiafont_info->base.matrix.yx = 0x10000L * fc_matrix->yx;
      }
  }

# ifdef HAVE_LIBOTF
  skiafont_info->base.maybe_otf = FT_IS_SFNT (ft_face);
  skiafont_info->base.otf = NULL;
# endif
# ifdef HAVE_HARFBUZZ
  skiafont_info->base.hb_font = NULL;
# endif

  ASET (font_object, FONT_FILE_INDEX, filename);

  skia_font_get_extents (skia_font, &extents);
  font->ascent = lround (extents.ascent);

  /* Handle :minspace property like ftcrfont_open does.  */
  val = assq_no_quit (QCminspace, AREF (entity, FONT_EXTRA_INDEX));
  if (!(CONSP (val) && NILP (XCDR (val))))
    {
      font->descent = lround (extents.descent);
      font->height = font->ascent + font->descent;
    }
  else
    {
      font->height = lround (extents.height);
      font->descent = font->height - font->ascent;
    }

  skiafont_measure_ascii (font, skia_font,
			  lround (extents.max_x_advance));

  font->underline_position = -1;
  font->underline_thickness = 1;
  if (FT_IS_SCALABLE (ft_face))
    {
      font->underline_position = -ft_face->underline_position
				 * size / ft_face->units_per_EM;
      font->underline_thickness = ft_face->underline_thickness
				  * size / ft_face->units_per_EM;
      if (font->underline_thickness > 2)
	font->underline_position -= font->underline_thickness / 2;
    }

  /* Compute bitmap_position_unit for bitmap fonts (Bug#73752).  */
  if (!ft_face->units_per_EM && ft_face->size->metrics.height > 0)
    skiafont_info->base.bitmap_position_unit
      = extents.height / ft_face->size->metrics.height;

  unbind_to (count, Qnil);
  unblock_input ();

  return font_object;
}

static void
skiafont_close (struct font *font)
{
  if (font_data_structures_may_be_ill_formed ())
    return;

  struct skia_font_info *skiafont_info
    = (struct skia_font_info *) font;
  int i;

  block_input ();

# ifdef HAVE_LIBOTF
  if (skiafont_info->base.otf)
    {
      OTF_close (skiafont_info->base.otf);
      skiafont_info->base.otf = NULL;
    }
# endif
# ifdef HAVE_HARFBUZZ
  if (skiafont_info->base.hb_font)
    {
      hb_font_destroy (skiafont_info->base.hb_font);
      skiafont_info->base.hb_font = NULL;
    }
# endif

  if (skiafont_info->skia_font)
    {
      skia_font_destroy (skiafont_info->skia_font);
      skiafont_info->skia_font = NULL;
    }

  if (skiafont_info->base.ft_face)
    {
      FT_Done_Face (skiafont_info->base.ft_face);
      skiafont_info->base.ft_face = NULL;
    }

  if (skiafont_info->base.metrics)
    {
      for (i = 0; i < skiafont_info->base.metrics_nrows; i++)
	if (skiafont_info->base.metrics[i])
	  xfree (skiafont_info->base.metrics[i]);
      xfree (skiafont_info->base.metrics);
      skiafont_info->base.metrics = NULL;
    }

  if (skiafont_info->glyphs)
    {
      for (i = 0; i < SKIAFONT_GLYPH_CACHE_BLOCKS; i++)
	xfree (skiafont_info->glyphs[i]);
      xfree (skiafont_info->glyphs);
      skiafont_info->glyphs = NULL;
    }

  unblock_input ();
}

static int
skiafont_has_char (Lisp_Object font, int c)
{
  if (FONT_ENTITY_P (font))
    return ftfont_has_char (font, c);

  struct charset *cs = NULL;

  if (EQ (AREF (font, FONT_ADSTYLE_INDEX), Qja)
      && charset_jisx0208 >= 0)
    cs = CHARSET_FROM_ID (charset_jisx0208);
  else if (EQ (AREF (font, FONT_ADSTYLE_INDEX), Qko)
	   && charset_ksc5601 >= 0)
    cs = CHARSET_FROM_ID (charset_ksc5601);
  if (cs)
    return (ENCODE_CHAR (cs, c) != CHARSET_INVALID_CODE (cs));

  return -1;
}

static unsigned
skiafont_char_to_glyph (struct skia_font_info *skiafont_info, int c)
{
  unsigned glyph = skia_font_char_to_glyph (skiafont_info->skia_font, c);

  return glyph ? glyph : FONT_INVALID_CODE;
}

static unsigned
skiafont_encode_char (struct font *font, int c)
{
  struct skia_font_info *skiafont_info
    = (struct skia_font_info *) font;

  /* FONT may have been closed.  */
  if (!skiafont_info->skia_font)
    return FONT_INVALID_CODE;
  if (c < 0 || c > 0xFFFF)
    return skiafont_char_to_glyph (skiafont_info, c);

  unsigned int block = (unsigned int) c >> 8;
  unsigned int low = (unsigned int) c & 0xFF;

  if (skiafont_info->glyphs[block] == NULL)
    {
      unsigned int *glyphs
	= xmalloc (SKIAFONT_GLYPH_CACHE_BLOCK_SIZE * sizeof *glyphs);
      int i;

      for (i = 0; i < SKIAFONT_GLYPH_CACHE_BLOCK_SIZE; i++)
	glyphs[i] = skiafont_char_to_glyph (skiafont_info,
					    (block << 8) | i);

      skiafont_info->glyphs[block] = glyphs;
    }

  return skiafont_info->glyphs[block][low];
}

static void
skiafont_text_extents (struct font *font, const unsigned int *code,
		       int nglyphs, struct font_metrics *metrics)
{
  int width, i;

  width = skiafont_glyph_extents (font, code[0], metrics);
  for (i = 1; i < nglyphs; i++)
    {
      struct font_metrics m;
      int w = skiafont_glyph_extents (font, code[i], metrics ? &m : NULL);

      if (metrics)
	{
	  if (width + m.lbearing < metrics->lbearing)
	    metrics->lbearing = width + m.lbearing;
	  if (width + m.rbearing > metrics->rbearing)
	    metrics->rbearing = width + m.rbearing;
	  if (m.ascent > metrics->ascent)
	    metrics->ascent = m.ascent;
	  if (m.descent > metrics->descent)
	    metrics->descent = m.descent;
	}
      width += w;
    }

  if (metrics)
    metrics->width = width;
}

static int
skiafont_draw (struct glyph_string *s, int from, int to, int x, int y,
	       bool with_background)
{
  struct frame *f = s->f;
  struct skia_font_info *skiafont_info
    = (struct skia_font_info *) s->font;
  int len = to - from;
  int i;

  block_input ();

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    {
      unblock_input ();
      return 0;
    }

  pwayl_set_glyph_string_clipping (s, canvas);

  skia_paint_t *paint = FRAME_SKIA_PAINT (f);

  if (with_background)
    {
      pwayl_set_paint_color (f, s->xgcv.background,
			     s->hl != DRAW_CURSOR);
      skia_rect_t rect
	= { x, y - FONT_BASE (s->font), x + s->width,
	    y - FONT_BASE (s->font) + FONT_HEIGHT (s->font) };
      skia_canvas_draw_rect (canvas, &rect, paint);
    }

  pwayl_set_paint_color (f, s->xgcv.foreground, false);

  skia_glyph_t *glyphs = alloca (sizeof (skia_glyph_t) * len);
  skia_point_t *positions = alloca (sizeof (skia_point_t) * len);

  float current_x = 0;
  for (i = 0; i < len; i++)
    {
      glyphs[i] = s->char2b[from + i];
      positions[i].x = current_x;
      positions[i].y = 0;
      if (s->padding_p)
	current_x += 1;
      else if (s->cmp == NULL && s->first_glyph->type == CHAR_GLYPH)
	current_x += s->first_glyph[from + i].pixel_width;
      else
	current_x += skiafont_glyph_extents (s->font, glyphs[i], NULL);
    }

  skia_point_t origin = { x, y };
  skia_canvas_draw_glyphs (canvas, len, glyphs, positions, origin,
			   skiafont_info->skia_font, paint);

  pwayl_end_skia_clip (f);
  unblock_input ();

  return len;
}

# ifdef HAVE_HARFBUZZ

static Lisp_Object
skiahbfont_list (struct frame *f, Lisp_Object spec)
{
  return ftfont_list2 (f, spec, Qskiahb);
}

static Lisp_Object
skiahbfont_match (struct frame *f, Lisp_Object spec)
{
  return ftfont_match2 (f, spec, Qskiahb);
}

static hb_font_t *
skiahbfont_begin_hb_font (struct font *font, double *position_unit)
{
  struct font_info *ftfont_info = (struct font_info *) font;

  /* FONT may have been closed.  */
  if (!ftfont_info->ft_face)
    return NULL;

  hb_font_t *hb_font = fthbfont_begin_hb_font (font, position_unit);

  if ((hb_version_atleast (5, 2, 0) || !hb_version_atleast (5, 0, 0))
      && ftfont_info->bitmap_position_unit)
    *position_unit = ftfont_info->bitmap_position_unit;

  return hb_font;
}

# endif /* HAVE_HARFBUZZ */

# if defined HAVE_M17N_FLT && defined HAVE_LIBOTF
static Lisp_Object
skiafont_shape (Lisp_Object lgstring, Lisp_Object direction)
{
  struct font *font = CHECK_FONT_GET_OBJECT (LGSTRING_FONT (lgstring));
  struct font_info *ftfont_info = (struct font_info *) font;

  if (ftfont_info->bitmap_position_unit)
    return make_fixnum (0);

  return ftfont_shape (lgstring, direction);
}
# endif

static void syms_of_skiafont_for_pdumper (void);

struct font_driver const skiafont_driver = {
  .type = LISPSYM_INITIALLY (Qskia),
  .get_cache = ftfont_get_cache,
  .list = skiafont_list,
  .match = skiafont_match,
  .list_family = ftfont_list_family,
  .open_font = skiafont_open,
  .close_font = skiafont_close,
  .has_char = skiafont_has_char,
  .encode_char = skiafont_encode_char,
  .text_extents = skiafont_text_extents,
  .draw = skiafont_draw,
  .get_bitmap = ftfont_get_bitmap,
  .anchor_point = ftfont_anchor_point,
# ifdef HAVE_LIBOTF
  .otf_capability = ftfont_otf_capability,
# endif
# if defined HAVE_M17N_FLT && defined HAVE_LIBOTF
  .shape = skiafont_shape,
# endif
# if defined HAVE_OTF_GET_VARIATION_GLYPHS \
   || defined HAVE_FT_FACE_GETCHARVARIANTINDEX
  .get_variation_glyphs = ftfont_variation_glyphs,
# endif
  .filter_properties = ftfont_filter_properties,
  .combining_capability = ftfont_combining_capability,
};

# ifdef HAVE_HARFBUZZ
struct font_driver skiahbfont_driver;
# endif

void
syms_of_skiafont (void)
{
  DEFSYM (Qskia, "skia");
# ifdef HAVE_HARFBUZZ
  DEFSYM (Qskiahb, "skiahb");
  Fput (Qskia, Qfont_driver_superseded_by, Qskiahb);
# endif
  pdumper_do_now_and_after_load (syms_of_skiafont_for_pdumper);

  Fprovide (Qskia, Qnil);

  DEFVAR_LISP ("skia-version-string", Vskia_version_string,
	       doc: /* Version info for Skia, as its milestone number.  */);
  Vskia_version_string = make_formatted_string ("%d", skia_milestone ());
}

static void
syms_of_skiafont_for_pdumper (void)
{
  register_font_driver (&skiafont_driver, NULL);
# ifdef HAVE_HARFBUZZ
  skiahbfont_driver = skiafont_driver;
  skiahbfont_driver.type = Qskiahb;
  skiahbfont_driver.list = skiahbfont_list;
  skiahbfont_driver.match = skiahbfont_match;
  skiahbfont_driver.otf_capability = hbfont_otf_capability;
  skiahbfont_driver.shape = hbfont_shape;
  skiahbfont_driver.combining_capability
    = hbfont_combining_capability;
  skiahbfont_driver.begin_hb_font = skiahbfont_begin_hb_font;
  register_font_driver (&skiahbfont_driver, NULL);
# endif
}

#endif /* USE_SKIA */
