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

#include <config.h>
#include "skia_support.h"

#include "core/SkCanvas.h"
#include "core/SkColorFilter.h"
#include "core/SkColorSpace.h"
#include "core/SkData.h"
#include "core/SkFont.h"
#include "core/SkFontMetrics.h"
#include "core/SkFontMgr.h"
#include "core/SkImage.h"
#include "core/SkMilestone.h"
#include "core/SkPaint.h"
#include "core/SkPath.h"
#include "core/SkPathBuilder.h"
#include "core/SkPixmap.h"
#include "core/SkShader.h"
#include "core/SkStream.h"
#include "core/SkSurface.h"
#include "core/SkSurfaceProps.h"
#include "core/SkTileMode.h"
#include "core/SkTypeface.h"
#include "encode/SkPngEncoder.h"

#include <fontconfig/fontconfig.h>
#include "ports/SkFontMgr_fontconfig.h"
#include "ports/SkFontScanner_FreeType.h"

#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <utility>

#ifdef HAVE_SKIA_PDF
# include "docs/SkPDFDocument.h"
#endif

#ifdef HAVE_SKIA_SVG
# include "svg/SkSVGCanvas.h"
#endif

#include "gpu/ganesh/GrBackendSurface.h"
#include "gpu/ganesh/GrDirectContext.h"
#include "gpu/ganesh/SkImageGanesh.h"
#include "gpu/ganesh/SkSurfaceGanesh.h"
#include "gpu/ganesh/gl/GrGLAssembleInterface.h"
#include "gpu/ganesh/gl/GrGLBackendSurface.h"
#include "gpu/ganesh/gl/GrGLDirectContext.h"
#include "gpu/ganesh/gl/GrGLInterface.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>

/* Declared in lisp.h, which C++ cannot include.  */
extern "C" void xfree (void *);
extern "C" void *xnmalloc (ptrdiff_t, ptrdiff_t);



/* Internal type wrappers.  */

struct skia_canvas
{
  SkCanvas *canvas; /* Borrowed from the surface or document.  */
  /* The SVG canvas data that owns this wrapper, else null.  */
  void *owner;
};

struct skia_surface
{
  sk_sp<SkSurface> surface;
  /* Keeps the context alive for a GPU surface.  */
  sk_sp<GrDirectContext> context;
  /* The canvas handed to callers; it lives as long as this object.  */
  skia_canvas canvas_wrapper;
};

struct skia_paint
{
  SkPaint paint;
};

struct skia_font
{
  SkFont font;
};

struct skia_typeface
{
  sk_sp<SkTypeface> typeface;
};

struct skia_image
{
  sk_sp<SkImage> image;
  /* The surface a writable GPU image is a temporary image of.  Its
     alpha values are undefined.  */
  sk_sp<SkSurface> surface;
  /* Lazily-created repeating shader for stipple fills; the tile mode
     and sampling are constant, so it can be reused across draws.  */
  sk_sp<SkShader> tiled_shader;
};

struct skia_path
{
  SkPathBuilder builder;
};

struct skia_gl_context
{
  sk_sp<GrDirectContext> context;
};



/* Constants.  */

constexpr int GL_SURFACE_MSAA_SAMPLES = 0;
/* Skia needs stencil for clip mask operations.  */
constexpr int GL_SURFACE_STENCIL_BITS = 8;
/* Maximum text contrast; Skia's default leaves thin strokes faint.  */
constexpr float GL_SURFACE_TEXT_CONTRAST = 1.0f;



/* Helper functions.  */

static inline SkRect
to_sk_rect (const skia_rect_t *r)
{
  return SkRect::MakeLTRB (r->left, r->top, r->right, r->bottom);
}

static skia_surface_t *
make_surface (sk_sp<SkSurface> surface,
	      sk_sp<GrDirectContext> context = nullptr)
{
  if (!surface)
    return nullptr;

  auto s = new (std::nothrow) skia_surface_t { std::move (surface),
						std::move (context), {} };
  if (!s)
    return nullptr;
  s->canvas_wrapper.canvas = s->surface->getCanvas ();
  return s;
}

static skia_image_t *
make_image (sk_sp<SkImage> image)
{
  if (!image)
    return nullptr;

  return new (std::nothrow) skia_image_t { std::move (image) };
}



/* Global font manager.  */

/* Created on first use.  */
static sk_sp<SkFontMgr> global_font_mgr;

static sk_sp<SkFontMgr>
get_font_mgr (void)
{
  if (!global_font_mgr)
    global_font_mgr
      = SkFontMgr_New_FontConfig (nullptr, SkFontScanner_Make_FreeType ());
  return global_font_mgr;
}



/* Capability Queries.  */

int
skia_milestone (void)
{
  return SK_MILESTONE;
}

bool
skia_has_pdf_support (void)
{
#ifdef HAVE_SKIA_PDF
  return true;
#else
  return false;
#endif
}

bool
skia_has_svg_support (void)
{
#ifdef HAVE_SKIA_SVG
  return true;
#else
  return false;
#endif
}



/* GL Context.  */

static GrGLFuncPtr
get_gl_proc (void *, const char *name)
{
  return epoxy_eglGetProcAddress (name);
}

skia_gl_context_t *
skia_gl_context_create_native (void)
{
  auto interface = GrGLMakeAssembledInterface (nullptr, get_gl_proc);
  if (!interface)
    return nullptr;

  auto context = GrDirectContexts::MakeGL (interface);
  if (!context)
    return nullptr;

  return new (std::nothrow) skia_gl_context_t { context };
}

void
skia_gl_context_destroy (skia_gl_context_t *ctx)
{
  if (ctx)
    {
      if (ctx->context && !ctx->context->abandoned ())
	ctx->context->releaseResourcesAndAbandonContext ();
      delete ctx;
    }
}

void
skia_gl_context_abandon (skia_gl_context_t *ctx)
{
  if (ctx && ctx->context)
    ctx->context->abandonContext ();
}

void
skia_gl_context_reset (skia_gl_context_t *ctx)
{
  if (ctx && ctx->context && !ctx->context->abandoned ())
    ctx->context->resetContext ();
}



/* Surface.  */

skia_surface_t *
skia_surface_create_raster (int width, int height)
{
  SkImageInfo info = SkImageInfo::MakeN32Premul (width, height);
  return make_surface (SkSurfaces::Raster (info));
}

skia_surface_t *
skia_surface_create_gl (skia_gl_context_t *ctx, int width,
			int height, unsigned int framebuffer_id,
			bool has_alpha)
{
  if (!ctx || !ctx->context)
    return nullptr;

  GrGLFramebufferInfo fb_info;
  fb_info.fFBOID = framebuffer_id;
  fb_info.fFormat = has_alpha ? GL_RGBA8 : GL_RGB8;
  SkColorType color_type
    = has_alpha ? kRGBA_8888_SkColorType : kRGB_888x_SkColorType;

  auto backend_rt
    = GrBackendRenderTargets::MakeGL (width, height,
				      GL_SURFACE_MSAA_SAMPLES,
				      GL_SURFACE_STENCIL_BITS, fb_info);
  SkSurfaceProps surface_props (0, kUnknown_SkPixelGeometry,
				GL_SURFACE_TEXT_CONTRAST,
				SkSurfaceProps ().textGamma ());

  auto surface = SkSurfaces::
    WrapBackendRenderTarget (ctx->context.get (), backend_rt,
			     kBottomLeft_GrSurfaceOrigin,
			     color_type, SkColorSpace::MakeSRGB (),
			     &surface_props);
  return make_surface (surface, ctx->context);
}

void
skia_surface_destroy (skia_surface_t *surface)
{
  delete surface;
}

skia_canvas_t *
skia_surface_get_canvas (skia_surface_t *surface)
{
  return surface ? &surface->canvas_wrapper : nullptr;
}

void
skia_surface_flush (skia_surface_t *surface)
{
  if (surface && surface->context)
    surface->context->flushAndSubmit (surface->surface.get (),
				      GrSyncCpu::kNo);
}

bool
skia_surface_read_pixels (skia_surface_t *surface, int x, int y,
			  int width, int height, void *pixels,
			  size_t row_bytes)
{
  if (!surface || !surface->surface)
    return false;

  SkImageInfo info = SkImageInfo::Make (width, height, kBGRA_8888_SkColorType,
					kPremul_SkAlphaType);
  return surface->surface->readPixels (info, pixels, row_bytes, x, y);
}

bool
skia_surface_write_to_png (skia_surface_t *surface,
			   skia_write_fn write_fn,
			   void *write_ctx)
{
  if (!surface || !surface->surface || !write_fn)
    return false;

  sk_sp<SkImage> image = surface->surface->makeImageSnapshot ();
  if (!image)
    return false;

  GrDirectContext *ctx = surface->context ? surface->context.get () : nullptr;
  sk_sp<SkData> data = SkPngEncoder::Encode (ctx, image.get (), {});
  if (!data)
    return false;

  size_t written = write_fn (write_ctx, data->data (), data->size ());
  return written == data->size ();
}



/* Canvas.  */

void
skia_canvas_save (skia_canvas_t *canvas)
{
  if (canvas)
    canvas->canvas->save ();
}

void
skia_canvas_restore (skia_canvas_t *canvas)
{
  if (canvas)
    canvas->canvas->restore ();
}

void
skia_canvas_clear (skia_canvas_t *canvas, skia_color_t color)
{
  if (canvas)
    canvas->canvas->clear (static_cast<SkColor> (color));
}

void
skia_canvas_clip_rect (skia_canvas_t *canvas, const skia_rect_t *rect)
{
  if (canvas && rect)
    canvas->canvas->clipRect (to_sk_rect (rect));
}

void
skia_canvas_draw_rect (skia_canvas_t *canvas, const skia_rect_t *rect,
		       skia_paint_t *paint)
{
  if (canvas && rect && paint)
    canvas->canvas->drawRect (to_sk_rect (rect), paint->paint);
}

void
skia_canvas_draw_glyphs (skia_canvas_t *canvas, int count,
			 const skia_glyph_t *glyphs,
			 const skia_point_t *positions,
			 skia_point_t origin,
			 skia_font_t *font,
			 skia_paint_t *paint)
{
  if (!canvas || !glyphs || !positions || !font || !paint || count <= 0)
    return;

  /* skia_point_t is layout-compatible with SkPoint, so the
     positions can be passed through without a per-glyph copy on this
     hot path.  */
  static_assert (sizeof (skia_point_t) == sizeof (SkPoint)
		 && offsetof (skia_point_t, x) == 0
		 && offsetof (skia_point_t, y) == sizeof (float),
		 "skia_point_t must match SkPoint layout");

  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<const SkPoint>
    pos_span (reinterpret_cast<const SkPoint *> (positions), count);
  canvas->canvas->drawGlyphs (glyph_span, pos_span,
			      SkPoint::Make (origin.x, origin.y), font->font,
			      paint->paint);
}

/* Sampling for drawing IMAGE: nearest when not SMOOTH, else linear,
   through the mip chain when the image has one.  */
static SkSamplingOptions
sampling_for (const SkImage *image, bool smooth)
{
  if (!smooth)
    return SkSamplingOptions (SkFilterMode::kNearest);
  if (image->hasMipmaps ())
    return SkSamplingOptions (SkFilterMode::kLinear, SkMipmapMode::kLinear);
  return SkSamplingOptions (SkFilterMode::kLinear);
}

void
skia_canvas_draw_image_rect (skia_canvas_t *canvas,
			     skia_image_t *image,
			     const skia_rect_t *src,
			     const skia_rect_t *dst,
			     bool smooth,
			     skia_paint_t *paint)
{
  if (!canvas || !image || !image->image || !dst)
    return;

  SkSamplingOptions sampling = sampling_for (image->image.get (), smooth);
  SkRect sk_src = src ? to_sk_rect (src)
		      : SkRect::MakeWH (image->image->width (),
					image->image->height ());
  const SkPaint *sk_paint = paint ? &paint->paint : nullptr;
  SkPaint opaque_paint;

  if (image->surface)
    {
      /* Draw a writable GPU image as opaque: adding opaque black
	 saturates alpha and leaves the colors alone.  */
      static sk_sp<SkColorFilter> filter
	= SkColorFilters::Blend (SK_ColorBLACK, SkBlendMode::kPlus);

      if (sk_paint)
	opaque_paint = *sk_paint;
      opaque_paint.setColorFilter (filter);
      sk_paint = &opaque_paint;
    }

  canvas->canvas->drawImageRect (image->image.get (), sk_src,
				 to_sk_rect (dst), sampling, sk_paint,
				 SkCanvas::kStrict_SrcRectConstraint);
}

void
skia_canvas_draw_image_transformed (skia_canvas_t *canvas,
				    skia_image_t *image,
				    const double matrix[3][3],
				    float x, float y,
				    bool smooth,
				    skia_paint_t *paint)
{
  if (!canvas || !image || !image->image)
    return;

  SkAutoCanvasRestore restore (canvas->canvas, true);
  canvas->canvas->translate (x, y);

  SkMatrix display_to_image;
  display_to_image.setAll (matrix[0][0], matrix[1][0], matrix[2][0],
			   matrix[0][1], matrix[1][1], matrix[2][1],
			   matrix[0][2], matrix[1][2], matrix[2][2]);

  SkMatrix image_to_display;
  if (!display_to_image.invert (&image_to_display))
    return;
  canvas->canvas->concat (image_to_display);

  SkSamplingOptions sampling = sampling_for (image->image.get (), smooth);

  canvas->canvas->drawImage (image->image.get (), 0, 0, sampling,
			     paint ? &paint->paint : nullptr);
}

void
skia_canvas_draw_path (skia_canvas_t *canvas, skia_path_t *path,
		       skia_paint_t *paint)
{
  /* Snapshot, since detaching would empty PATH.  */
  if (canvas && path && paint)
    canvas->canvas->drawPath (path->builder.snapshot (), paint->paint);
}

void
skia_canvas_clip_path (skia_canvas_t *canvas, skia_path_t *path)
{
  if (canvas && path)
    canvas->canvas->clipPath (path->builder.snapshot ());
}



/* Paint.  */

skia_paint_t *
skia_paint_create (void)
{
  auto paint = new (std::nothrow) skia_paint_t;
  if (paint)
    paint->paint.setAntiAlias (true);
  return paint;
}

void
skia_paint_destroy (skia_paint_t *paint)
{
  delete paint;
}

void
skia_paint_set_color (skia_paint_t *paint, skia_color_t color)
{
  if (paint)
    paint->paint.setColor (static_cast<SkColor> (color));
}

void
skia_paint_set_blend_mode (skia_paint_t *paint, skia_blend_mode_t mode)
{
  if (paint)
    switch (mode)
      {
      case SKIA_BLEND_SRC:
	paint->paint.setBlendMode (SkBlendMode::kSrc);
	break;
      case SKIA_BLEND_DIFFERENCE:
	paint->paint.setBlendMode (SkBlendMode::kDifference);
	break;
      case SKIA_BLEND_SRC_OVER:
      default:
	paint->paint.setBlendMode (SkBlendMode::kSrcOver);
	break;
      }
}

void
skia_paint_set_stroke (skia_paint_t *paint, bool stroke)
{
  if (paint)
    paint->paint.setStyle (stroke ? SkPaint::kStroke_Style
				  : SkPaint::kFill_Style);
}

void
skia_paint_set_stroke_width (skia_paint_t *paint, float width)
{
  if (paint)
    paint->paint.setStrokeWidth (width);
}

void
skia_paint_set_image_shader (skia_paint_t *paint, skia_image_t *image)
{
  if (!paint)
    return;

  if (!image || !image->image)
    {
      paint->paint.setShader (nullptr);
      return;
    }

  /* Create the tiled shader once per image; stipple fills reuse it on
     every draw.  */
  if (!image->tiled_shader)
    {
      SkSamplingOptions sampling (SkFilterMode::kNearest);
      image->tiled_shader
	= image->image->makeShader (SkTileMode::kRepeat,
				    SkTileMode::kRepeat, sampling);
    }
  paint->paint.setShader (image->tiled_shader);
}



/* Font and Typeface.  */

static void
skia_font_render_params_init (skia_font_render_params_t *params)
{
  params->antialiasing = true;
  params->autohint = false;
  params->use_bitmaps = false;
  params->embolden = false;
  params->hinting = SKIA_FONT_HINTING_NORMAL;
  params->scale_x = 1.0;
  params->skew_x = 0.0;
}

static skia_font_hinting_t
skia_convert_fontconfig_hint_style (int hint_style)
{
  switch (hint_style)
    {
    case FC_HINT_SLIGHT:
      return SKIA_FONT_HINTING_SLIGHT;
    case FC_HINT_MEDIUM:
      return SKIA_FONT_HINTING_NORMAL;
    case FC_HINT_FULL:
      return SKIA_FONT_HINTING_FULL;
    case FC_HINT_NONE:
    default:
      return SKIA_FONT_HINTING_NONE;
    }
}

void
skia_font_render_params_from_fc_pattern (FcPattern *pattern,
					 skia_font_render_params_t *params)
{
  skia_font_render_params_init (params);

  FcBool bool_value;
  int int_value;

  if (FcPatternGetBool (pattern, FC_ANTIALIAS, 0, &bool_value)
      == FcResultMatch)
    params->antialiasing = bool_value != FcFalse;

  if (FcPatternGetBool (pattern, FC_AUTOHINT, 0, &bool_value)
      == FcResultMatch)
    params->autohint = bool_value != FcFalse;

  if (FcPatternGetBool (pattern, FC_EMBEDDED_BITMAP, 0, &bool_value)
      == FcResultMatch)
    params->use_bitmaps = bool_value != FcFalse;

  /* Synthetic bold requested by the matched pattern.  */
  if (FcPatternGetBool (pattern, FC_EMBOLDEN, 0, &bool_value)
      == FcResultMatch)
    params->embolden = bool_value != FcFalse;

  /* Glyph-space transform, e.g. fontconfig's synthetic oblique.  */
  FcMatrix *matrix;
  if (FcPatternGetMatrix (pattern, FC_MATRIX, 0, &matrix)
      == FcResultMatch && matrix)
    {
      /* The matrix is in FreeType's Y-up glyph space and Skia skews in
	 Y-down text space, so the shear changes sign.  */
      params->scale_x = matrix->xx;
      params->skew_x = -matrix->xy;

#ifndef FC_PIXEL_SIZE_FIXUP_FACTOR
      /* Fontconfig defines this object only internally (fcobjs.h); the
	 prepared pattern still carries it under this property name.  */
# define FC_PIXEL_SIZE_FIXUP_FACTOR "pixelsizefixupfactor"
#endif
      /* FcFontRenderPrepare prepares fonts whose glyphs only exist as
	 bitmap strikes (e.g. CBDT color emoji) by rewriting
	 FC_PIXEL_SIZE to the strike size and folding the
	 strike-to-requested scale into FC_MATRIX, recording that scale
	 in FC_PIXEL_SIZE_FIXUP_FACTOR.  That rewrite targets consumers
	 that load the face at the pattern's pixel size (Xft); the
	 SkFont is created at the requested logical size and Skia
	 scales the strike itself, so divide the fixup back out and
	 keep only user-configured matrices and synthetic oblique.  */
      double fixup;
      if (FcPatternGetDouble (pattern, FC_PIXEL_SIZE_FIXUP_FACTOR, 0,
			      &fixup)
	  == FcResultMatch && fixup > 0)
	{
	  params->scale_x /= fixup;
	  params->skew_x /= fixup;
	}
    }

  if (FcPatternGetInteger (pattern, FC_HINT_STYLE, 0, &int_value)
      == FcResultMatch)
    params->hinting = skia_convert_fontconfig_hint_style (int_value);

  if (FcPatternGetBool (pattern, FC_HINTING, 0, &bool_value)
      == FcResultMatch && bool_value == FcFalse)
    params->hinting = SKIA_FONT_HINTING_NONE;
}

static SkFontHinting
skia_convert_font_hinting (skia_font_hinting_t hinting)
{
  switch (hinting)
    {
    case SKIA_FONT_HINTING_NONE:
      return SkFontHinting::kNone;
    case SKIA_FONT_HINTING_SLIGHT:
      return SkFontHinting::kSlight;
    case SKIA_FONT_HINTING_NORMAL:
      return SkFontHinting::kNormal;
    case SKIA_FONT_HINTING_FULL:
      return SkFontHinting::kFull;
    }

  return SkFontHinting::kNone;
}

static void
skia_font_apply_render_params (SkFont *font,
			       const skia_font_render_params_t *params)
{
  /* Grayscale only: the font object is shared across targets.  */
  font->setEdging (params->antialiasing
		   ? SkFont::Edging::kAntiAlias
		   : SkFont::Edging::kAlias);
  font->setSubpixel (params->antialiasing);
  font->setForceAutoHinting (params->autohint);
  font->setEmbeddedBitmaps (params->use_bitmaps);
  font->setHinting (skia_convert_font_hinting
		      (params->antialiasing
		       ? params->hinting
		       : SKIA_FONT_HINTING_FULL));
  font->setEmbolden (params->embolden);

  if (params->scale_x > 0)
    font->setScaleX ((float) params->scale_x);
  font->setSkewX ((float) params->skew_x);
}

void
skia_typeface_destroy (skia_typeface_t *typeface)
{
  delete typeface;
}

skia_typeface_t *
skia_typeface_create_from_fc_pattern (FcPattern *pattern)
{
  if (!pattern)
    return nullptr;

  FcChar8 *file = nullptr;
  int index = 0;

  if (FcPatternGetString (pattern, FC_FILE, 0, &file) != FcResultMatch
      || !file)
    return nullptr;

  FcPatternGetInteger (pattern, FC_INDEX, 0, &index);

  /* Creating an SkTypeface parses the font file, so cache them by
     file and face index.  There is no invalidation: the cache is
     cleared when full, and handles keep their own reference.  */
  static constexpr size_t typeface_cache_max = 256;
  static std::map<std::pair<std::string, int>, sk_sp<SkTypeface>>
    typeface_cache;

  auto key
    = std::make_pair (std::string (reinterpret_cast<const char *> (file)),
		      index);
  auto it = typeface_cache.find (key);
  if (it == typeface_cache.end ())
    {
      sk_sp<SkTypeface> typeface
	= get_font_mgr ()->makeFromFile (key.first.c_str (), index);
      if (!typeface)
	return nullptr;
      if (typeface_cache.size () >= typeface_cache_max)
	typeface_cache.clear ();
      it = typeface_cache.emplace (key, std::move (typeface)).first;
    }

  return new (std::nothrow) skia_typeface_t { it->second };
}

skia_font_t *
skia_font_create (skia_typeface_t *typeface, float size,
		  const skia_font_render_params_t *params)
{
  if (!typeface || !typeface->typeface)
    return nullptr;

  auto font
    = new (std::nothrow) skia_font_t { SkFont (typeface->typeface, size) };
  if (font)
    skia_font_apply_render_params (&font->font, params);
  return font;
}

void
skia_font_destroy (skia_font_t *font)
{
  delete font;
}

void
skia_font_get_extents (skia_font_t *font, skia_font_extents_t *extents)
{
  if (!font || !extents)
    return;

  SkFontMetrics sk_metrics;
  font->font.getMetrics (&sk_metrics);

  /* Skia's ascent is negative; ours is positive.  */
  extents->ascent = -sk_metrics.fAscent;
  extents->descent = sk_metrics.fDescent;
  extents->height
    = -sk_metrics.fAscent + sk_metrics.fDescent + sk_metrics.fLeading;
  extents->max_x_advance = sk_metrics.fMaxCharWidth;
}

/* An array of COUNT elements of T, on the stack when COUNT is at most
   STACK_COUNT.  Its get returns null if there is no memory.  */
template <typename T, int stack_count>
class skia_stack_array
{
public:
  explicit skia_stack_array (int count)
    : heap_ (count > stack_count ? new (std::nothrow) T[count] : nullptr),
      data_ (count > stack_count ? heap_.get () : stack_)
  {}

  T *get () { return data_; }
  T &operator[] (int i) { return data_[i]; }

private:
  T stack_[stack_count];
  std::unique_ptr<T[]> heap_;
  T *data_;
};

constexpr int GLYPH_STACK_BUFFER_SIZE = 64;

void
skia_font_get_glyph_extents (skia_font_t *font, const skia_glyph_t *glyphs,
			     int count, skia_glyph_extents_t *extents)
{
  if (!font || !glyphs || !extents || count <= 0)
    return;

  skia_stack_array<SkRect, GLYPH_STACK_BUFFER_SIZE> bounds (count);
  skia_stack_array<SkScalar, GLYPH_STACK_BUFFER_SIZE> widths (count);
  if (!bounds.get () || !widths.get ())
    {
      std::memset (extents, 0, count * sizeof *extents);
      return;
    }

  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<SkScalar> width_span (widths.get (), count);
  SkSpan<SkRect> bounds_span (bounds.get (), count);

  font->font.getWidthsBounds (glyph_span, width_span, bounds_span,
			      nullptr);

  for (int i = 0; i < count; i++)
    {
      extents[i].x_bearing = bounds[i].left ();
      extents[i].y_bearing = bounds[i].top ();
      extents[i].width = bounds[i].width ();
      extents[i].height = bounds[i].height ();
      extents[i].x_advance = widths[i];
    }
}

skia_glyph_t
skia_font_char_to_glyph (skia_font_t *font, int32_t codepoint)
{
  if (!font)
    return 0;
  return font->font.unicharToGlyph (codepoint);
}



/* Image.  */

skia_image_t *
skia_image_create_from_bgra_pixels (int width, int height, void *pixels,
				    size_t row_bytes, bool has_alpha)
{
  SkColorType color_type = kBGRA_8888_SkColorType;
  SkAlphaType alpha_type
    = has_alpha ? kPremul_SkAlphaType : kOpaque_SkAlphaType;
  SkImageInfo info
    = SkImageInfo::Make (width, height, color_type, alpha_type);

  sk_sp<SkImage> image
    = SkImages::RasterFromPixmap (SkPixmap (info, pixels, row_bytes),
				  [] (const void *, void *context)
				  { xfree (context); },
				  pixels);
  if (!image)
    xfree (pixels);
  return make_image (std::move (image));
}

bool
skia_image_replace_bgra_pixels (skia_image_t *image, const uint32_t *pixels)
{
  if (!image || !image->image)
    return false;

  SkImageInfo info = image->image->imageInfo ();
  size_t count = (size_t) info.width () * info.height ();
  sk_sp<SkData> data = SkData::MakeUninitialized (4 * count);
  uint32_t *dst = (uint32_t *) data->writable_data ();

  for (size_t i = 0; i < count; i++)
    dst[i] = pixels[i] | 0xFF000000;

  /* Skia keys what it caches of an image on the image, so make a new
     one.  */
  sk_sp<SkImage> replaced
    = SkImages::RasterFromData (info, std::move (data), info.minRowBytes ());
  if (!replaced)
    return false;
  image->image = std::move (replaced);
  image->tiled_shader.reset ();
  return true;
}

void
skia_image_destroy (skia_image_t *image)
{
  delete image;
}

size_t
skia_image_size_in_bytes (skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->imageInfo ().computeMinByteSize ();
}

int
skia_image_width (skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->width ();
}

int
skia_image_height (skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->height ();
}

skia_image_t *
skia_image_make_gpu (skia_gl_context_t *ctx,
		     skia_image_t *image, bool mipmapped)
{
  if (!ctx || !ctx->context || ctx->context->abandoned ()
      || !image || !image->image)
    return nullptr;

  sk_sp<SkImage> gpu
    = SkImages::TextureFromImage (ctx->context.get (), image->image.get (),
				  (mipmapped ? skgpu::Mipmapped::kYes
				   : skgpu::Mipmapped::kNo),
				  skgpu::Budgeted::kNo);
  if (!gpu || !gpu->isTextureBacked ())
    return nullptr;
  return make_image (std::move (gpu));
}

skia_image_t *
skia_image_make_gpu_writable (skia_gl_context_t *ctx, int width, int height,
			      const void *pixels, bool mipmapped)
{
  if (!ctx || !ctx->context || ctx->context->abandoned ())
    return nullptr;

  SkImageInfo info
    = SkImageInfo::Make (width, height, kBGRA_8888_SkColorType,
			 kOpaque_SkAlphaType);
  sk_sp<SkSurface> surface
    = SkSurfaces::RenderTarget (ctx->context.get (), skgpu::Budgeted::kNo,
				info, 0, kTopLeft_GrSurfaceOrigin, nullptr,
				mipmapped);
  if (!surface)
    return nullptr;

  skia_image_t *gpu = new (std::nothrow) skia_image_t;
  if (!gpu)
    return nullptr;
  gpu->surface = std::move (surface);
  if (!skia_image_write_gpu_pixels (gpu, pixels))
    {
      delete gpu;
      return nullptr;
    }
  return gpu;
}

bool
skia_image_write_gpu_pixels (skia_image_t *gpu, const void *pixels)
{
  if (!gpu || !gpu->surface)
    return false;

  /* Release the temporary image first, or writing to the surface
     would copy the texture.  */
  gpu->image.reset ();
  SkImageInfo info = gpu->surface->imageInfo ();
  gpu->surface->writePixels (SkPixmap (info, pixels, info.minRowBytes ()),
			     0, 0);
  gpu->image = gpu->surface->makeTemporaryImage ();
  return gpu->image != nullptr;
}

skia_image_t *
skia_image_create_from_bitmap (const unsigned char *data, int width,
			       int height, int stride)
{
  if (!data || width <= 0 || height <= 0)
    return nullptr;

  int min_stride = (width - 1) / 8 + 1;

  if (stride < min_stride)
    return nullptr;

  /* Convert XBM-style 1-bit packed data to 8-bit alpha.  Emacs bitmap
     data is LSB first with rows padded to STRIDE bytes.  */
  uint8_t *a8_data = (uint8_t *) xnmalloc (height, width);

  for (int y = 0; y < height; y++)
    {
      const unsigned char *src_row = data + (size_t) y * (size_t) stride;
      uint8_t *dst_row = a8_data + (size_t) y * (size_t) width;

      for (int x = 0; x < width; x++)
	dst_row[x] = (src_row[x / 8] >> (x % 8)) & 1 ? 255 : 0;
    }

  SkImageInfo info
    = SkImageInfo::Make (width, height, kAlpha_8_SkColorType,
			 kPremul_SkAlphaType);
  sk_sp<SkImage> image
    = SkImages::RasterFromPixmap (SkPixmap (info, a8_data, width),
				  [] (const void *, void *context)
				  { xfree (context); },
				  a8_data);
  if (!image)
    xfree (a8_data);
  return make_image (std::move (image));
}



/* Path.  */

skia_path_t *
skia_path_create (void)
{
  return new (std::nothrow) skia_path_t;
}

void
skia_path_destroy (skia_path_t *path)
{
  delete path;
}

void
skia_path_move_to (skia_path_t *path, float x, float y)
{
  if (path)
    path->builder.moveTo (x, y);
}

void
skia_path_line_to (skia_path_t *path, float x, float y)
{
  if (path)
    path->builder.lineTo (x, y);
}

void
skia_path_arc_to (skia_path_t *path, const skia_rect_t *oval,
		  float start_angle, float sweep_angle, bool force_move_to)
{
  if (!path || !oval)
    return;

  path->builder.arcTo (to_sk_rect (oval), start_angle, sweep_angle,
		       force_move_to);
}

void
skia_path_add_rect (skia_path_t *path, const skia_rect_t *rect)
{
  if (path && rect)
    path->builder.addRect (to_sk_rect (rect));
}



/* Document Export (PDF/SVG).  */

/* Custom SkWStream that writes to a callback function.  */
class CallbackWStream : public SkWStream
{
public:
  CallbackWStream (skia_write_fn fn, void *ctx)
      : write_fn_ (fn), ctx_ (ctx), bytes_written_ (0)
  {
  }

  bool write (const void *buffer, size_t size) override
  {
    size_t written = write_fn_ (ctx_, buffer, size);
    bytes_written_ += written;
    return written == size;
  }

  void flush () override
  {
    /* Callback stream doesn't buffer, so nothing to flush.  */
  }

  size_t bytesWritten () const override { return bytes_written_; }

private:
  skia_write_fn write_fn_;
  void *ctx_;
  size_t bytes_written_;
};

#ifdef HAVE_SKIA_PDF
struct skia_document
{
  sk_sp<SkDocument> document;
  std::unique_ptr<CallbackWStream> stream;
  /* The canvas handed to callers; it lives as long as this object.  */
  skia_canvas canvas_wrapper;
};

skia_document_t *
skia_document_create_pdf (skia_write_fn write_fn, void *write_ctx)
{
  if (!write_fn)
    return nullptr;

  auto stream = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkPDF::Metadata metadata;
#ifdef HAVE_SKIA_PDF_ALLOW_NO_JPEGS
  metadata.allowNoJpegs = true;
#endif

  auto document = SkPDF::MakeDocument (stream.get (), metadata);
  if (!document)
    return nullptr;

  return new (std::nothrow) skia_document_t { document, std::move (stream),
					      { nullptr, nullptr } };
}

skia_canvas_t *
skia_document_begin_page (skia_document_t *doc, float width, float height)
{
  if (!doc || !doc->document)
    return nullptr;

  skia_document_end_page (doc);
  doc->canvas_wrapper.canvas
    = doc->document->beginPage (width, height, nullptr);
  if (!doc->canvas_wrapper.canvas)
    return nullptr;

  return &doc->canvas_wrapper;
}

void
skia_document_end_page (skia_document_t *doc)
{
  if (doc && doc->document && doc->canvas_wrapper.canvas)
    {
      doc->document->endPage ();
      doc->canvas_wrapper.canvas = nullptr;
    }
}

void
skia_document_close (skia_document_t *doc)
{
  if (doc)
    {
      if (doc->document)
	{
	  skia_document_end_page (doc);
	  doc->document->close ();
	}
      delete doc;
    }
}
#else
/* Stub implementations when PDF support is not compiled in.  */
skia_document_t *
skia_document_create_pdf (skia_write_fn write_fn, void *write_ctx)
{
  return nullptr;
}

skia_canvas_t *
skia_document_begin_page (skia_document_t *doc, float width, float height)
{
  return nullptr;
}

void
skia_document_end_page (skia_document_t *doc)
{
}

void
skia_document_close (skia_document_t *doc)
{
}
#endif

#ifdef HAVE_SKIA_SVG
/* Canvas wrapper for SVG that owns its stream.  */
struct skia_svg_canvas_data
{
  std::unique_ptr<CallbackWStream> stream;
  std::unique_ptr<SkCanvas> canvas;
  /* The canvas handed to callers; it lives as long as this object.  */
  skia_canvas canvas_wrapper;
};

skia_canvas_t *
skia_svg_canvas_create (skia_write_fn write_fn, void *write_ctx,
			float width, float height)
{
  if (!write_fn)
    return nullptr;

  auto stream = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkRect bounds = SkRect::MakeWH (width, height);
  auto canvas = SkSVGCanvas::Make (bounds, stream.get ());
  if (!canvas)
    return nullptr;

  skia_svg_canvas_data *data
    = new (std::nothrow) skia_svg_canvas_data { std::move (stream),
						std::move (canvas),
						{ nullptr, nullptr } };
  if (!data)
    return nullptr;
  skia_canvas_t *wrapper = &data->canvas_wrapper;

  wrapper->canvas = data->canvas.get ();
  wrapper->owner = data;
  return wrapper;
}

void
skia_svg_canvas_finish (skia_canvas_t *canvas)
{
  if (!canvas || !canvas->owner)
    return;

  auto *owner = static_cast<skia_svg_canvas_data *> (canvas->owner);
  canvas->canvas = nullptr;
  canvas->owner = nullptr;
  delete owner;
}
#else
/* Stub implementations when SVG support is not compiled in.  */
skia_canvas_t *
skia_svg_canvas_create (skia_write_fn write_fn, void *write_ctx,
			float width, float height)
{
  return nullptr;
}

void
skia_svg_canvas_finish (skia_canvas_t *canvas)
{
}
#endif
