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
#include "core/SkPathEffect.h"
#include "core/SkPixmap.h"
#include "core/SkShader.h"
#include "core/SkStream.h"
#include "core/SkSurface.h"
#include "core/SkSurfaceProps.h"
#include "core/SkTileMode.h"
#include "core/SkTypeface.h"
#include "effects/SkDashPathEffect.h"
#include "encode/SkPngEncoder.h"

#include <fontconfig/fontconfig.h>
#include "ports/SkFontMgr_fontconfig.h"
#include "ports/SkFontScanner_FreeType.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>

extern "C" void xfree (void *);

#ifdef SK_PDF
# include "docs/SkPDFDocument.h"
#endif

#ifdef SK_SVG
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
#include <dlfcn.h>



/* Internal type wrappers.  */

/* Canvas wrapper must be defined before surface so it can be embedded.  */
struct skia_canvas
{
  SkCanvas *canvas; /* Borrowed pointer, owned by surface/document */
  void *owner;
};

struct skia_surface
{
  sk_sp<SkSurface> surface;
  sk_sp<GrDirectContext> context; /* Shared ownership for GPU surfaces */
  /* Per-surface canvas wrapper to avoid thread-safety issues with
     static variables.  The wrapper holds a borrowed pointer to the
     SkCanvas owned by the surface.  */
  skia_canvas canvas_wrapper;
};

struct skia_paint
{
  SkPaint paint;
};

template <typename T, int stack_count>
class skia_stack_array
{
public:
  explicit skia_stack_array (int count)
    : heap_ (count > stack_count ? new T[count] : nullptr),
      data_ (heap_ ? heap_.get () : stack_)
  {}

  T *get () { return data_; }
  const T *get () const { return data_; }
  T &operator[] (int i) { return data_[i]; }

private:
  T stack_[stack_count];
  std::unique_ptr<T[]> heap_;
  T *data_;
};

struct skia_font
{
  SkFont font;
  sk_sp<SkTypeface> typeface;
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
  bool abandoned = false;
};



/* Constants.  */

constexpr int GL_SURFACE_MSAA_SAMPLES = 0;
/* Skia needs stencil for clip mask operations.  */
constexpr int GL_SURFACE_STENCIL_BITS = 8;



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

  return new skia_surface_t {
    std::move (surface), std::move (context), { nullptr, nullptr }
  };
}

static skia_image_t *
make_image (sk_sp<SkImage> image)
{
  if (!image)
    return nullptr;

  return new skia_image_t { std::move (image) };
}



/* Global font manager.  */

/* Thread safety: Initialized lazily on first use from the main thread.
   Emacs display code runs single-threaded, so no synchronization is
   needed.  The Skia SkFontMgr is itself thread-safe once created.  */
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
#ifdef SK_PDF
  return true;
#else
  return false;
#endif
}

bool
skia_has_svg_support (void)
{
#ifdef SK_SVG
  return true;
#else
  return false;
#endif
}



/* GL Context.  */

static GrGLFuncPtr
get_gl_proc (void *ctx, const char *name)
{
  (void) ctx;

  /* Prefer the EGL loader, so that entry points come from the same
     client library as the backend's EGL context.  */
  GrGLFuncPtr proc = epoxy_eglGetProcAddress (name);
  if (proc)
    return proc;

  static void *gl_lib_handle = nullptr;
  if (!gl_lib_handle)
    {
      gl_lib_handle = dlopen ("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
      if (!gl_lib_handle)
	gl_lib_handle = dlopen ("libGL.so", RTLD_LAZY | RTLD_LOCAL);
      if (!gl_lib_handle)
	gl_lib_handle = dlopen ("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
      if (!gl_lib_handle)
	gl_lib_handle = dlopen ("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    }

  if (!gl_lib_handle)
    return nullptr;

  return reinterpret_cast<GrGLFuncPtr> (dlsym (gl_lib_handle, name));
}

skia_gl_context_t *
skia_gl_context_create_native (void)
{
  static sk_sp<const GrGLInterface> interface;

  if (!interface)
    interface = GrGLMakeAssembledInterface (nullptr, get_gl_proc);
  if (!interface)
    return nullptr;

  auto context = GrDirectContexts::MakeGL (interface);
  if (!context)
    return nullptr;

  return new skia_gl_context_t { context };
}

void
skia_gl_context_destroy (skia_gl_context_t *ctx)
{
  if (ctx)
    {
      if (ctx->context && !ctx->abandoned)
	ctx->context->releaseResourcesAndAbandonContext ();
      delete ctx;
    }
}

void
skia_gl_context_abandon (skia_gl_context_t *ctx)
{
  if (ctx && ctx->context && !ctx->abandoned)
    {
      ctx->context->abandonContext ();
      ctx->abandoned = true;
    }
}

void
skia_gl_context_reset (skia_gl_context_t *ctx)
{
  if (ctx && ctx->context && !ctx->abandoned)
    {
      /* Reset Skia's internal GL state tracking.  This is needed
	 after destroying a surface that was wrapped around a backend
	 render target, as Skia may have cached state related to that
	 target. resetContext() tells Skia to re-query GL state on
	 next use.  */
      ctx->context->resetContext ();
    }
}

void
skia_gl_context_purge_unlocked (skia_gl_context_t *ctx)
{
  if (ctx && ctx->context && !ctx->abandoned)
    ctx->context->purgeUnlockedResources
      (GrPurgeResourceOptions::kAllResources);
}

bool
skia_gl_context_get_diagnostics (
  skia_gl_context_t *ctx, void **direct_context, int *resource_count,
  size_t *resource_bytes, int *max_resources,
  size_t *max_resource_bytes, size_t *purgeable_bytes)
{
  if (direct_context)
    *direct_context = nullptr;
  if (resource_count)
    *resource_count = 0;
  if (resource_bytes)
    *resource_bytes = 0;
  if (max_resources)
    *max_resources = 0;
  if (max_resource_bytes)
    *max_resource_bytes = 0;
  if (purgeable_bytes)
    *purgeable_bytes = 0;

  if (!ctx || !ctx->context || ctx->abandoned)
    return false;

  if (direct_context)
    *direct_context = ctx->context.get ();
  ctx->context->getResourceCacheUsage (resource_count, resource_bytes);
  ctx->context->getResourceCacheLimits (max_resources, max_resource_bytes);
  if (purgeable_bytes)
    *purgeable_bytes = ctx->context->getResourceCachePurgeableBytes ();
  return true;
}



/* Surface.  */

skia_surface_t *
skia_surface_create_raster (int width, int height)
{
  SkImageInfo info = SkImageInfo::MakeN32Premul (width, height);
  return make_surface (SkSurfaces::Raster (info));
}

static SkPixelGeometry
to_sk_pixel_geometry (skia_pixel_geometry_t pixel_geometry)
{
  switch (pixel_geometry)
    {
    case SKIA_PIXEL_GEOMETRY_RGB_H:
      return kRGB_H_SkPixelGeometry;
    case SKIA_PIXEL_GEOMETRY_BGR_H:
      return kBGR_H_SkPixelGeometry;
    case SKIA_PIXEL_GEOMETRY_RGB_V:
      return kRGB_V_SkPixelGeometry;
    case SKIA_PIXEL_GEOMETRY_BGR_V:
      return kBGR_V_SkPixelGeometry;
    case SKIA_PIXEL_GEOMETRY_UNKNOWN:
    default:
      return kUnknown_SkPixelGeometry;
    }
}

skia_surface_t *
skia_surface_create_gl (skia_gl_context_t *ctx, int width,
			int height, unsigned int framebuffer_id,
			bool has_alpha,
			skia_pixel_geometry_t pixel_geometry)
{
  if (!ctx || !ctx->context)
    return nullptr;

  GrGLFramebufferInfo fbInfo;
  fbInfo.fFBOID = framebuffer_id;
  fbInfo.fFormat = has_alpha ? GL_RGBA8 : GL_RGB8;
  SkColorType color_type
    = has_alpha ? kRGBA_8888_SkColorType : kRGB_888x_SkColorType;

  /* Create backend render target with stencil buffer for clip mask
     operations.  */
  auto backendRT
    = GrBackendRenderTargets::MakeGL (width, height,
				      GL_SURFACE_MSAA_SAMPLES,
				      GL_SURFACE_STENCIL_BITS, fbInfo);
  /* Maximize glyph-mask contrast (font smoothing): with grayscale AA and
     light hinting, thin strokes otherwise read faint and blurry from a
     distance.  This darkens and sharpens them while keeping the smooth,
     non-grid-fitted letterforms.  */
  SkSurfaceProps surface_props (0, to_sk_pixel_geometry (pixel_geometry),
				1.0f, SkSurfaceProps ().textGamma ());

  auto surface = SkSurfaces::
    WrapBackendRenderTarget (ctx->context.get (), backendRT,
			     kBottomLeft_GrSurfaceOrigin,
			     color_type, SkColorSpace::MakeSRGB (),
			     &surface_props);
  /* Share ownership to prevent dangling pointer.  */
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
  if (!surface || !surface->surface)
    return nullptr;

  /* Use the per-surface canvas wrapper to avoid thread-safety issues.
     The canvas pointer is borrowed from the SkSurface.  */
  surface->canvas_wrapper.canvas = surface->surface->getCanvas ();
  return &surface->canvas_wrapper;
}

void
skia_surface_flush (skia_surface_t *surface)
{
  if (surface && surface->surface)
    {
      /* IMPORTANT: The caller must ensure the GL context is valid
	 and current before calling this function.  flushAndSubmit
	 calls GrGLGpu::onSubmitToGpu which calls glGetError,
	 triggering Mesa's glthread to drain pending commands.
	 If the EGL context was lost (e.g. during compositor
	 shutdown), those commands may reference stale/freed
	 buffers, causing a SIGSEGV in the driver.  Callers
	 should make sure the expected context is current
	 before calling this.  */
      if (surface->context)
	surface->context.get ()->flushAndSubmit (surface->surface.get (),
						GrSyncCpu::kNo);
    }
}

skia_image_t *
skia_surface_make_image_snapshot (skia_surface_t *surface,
				  const skia_irect_t *rect)
{
  if (!surface || !surface->surface)
    return nullptr;

  if (!rect)
    return make_image (surface->surface->makeImageSnapshot ());

  SkIRect sk_rect = SkIRect::MakeLTRB (rect->left, rect->top,
				       rect->right, rect->bottom);
  return make_image (surface->surface->makeImageSnapshot (sk_rect));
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



/* Canvas.  */

void
skia_canvas_save (skia_canvas_t *canvas)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->save ();
    }
}

void
skia_canvas_restore (skia_canvas_t *canvas)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->restore ();
    }
}

void
skia_canvas_clear (skia_canvas_t *canvas,
		   skia_color_t color)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->clear (static_cast<SkColor> (color));
    }
}

void
skia_canvas_clip_rect (skia_canvas_t *canvas,
		       const skia_rect_t *rect)
{
  if (canvas && canvas->canvas && rect)
    {
      canvas->canvas->clipRect (to_sk_rect (rect));
    }
}

void
skia_canvas_draw_rect (skia_canvas_t *canvas,
		       const skia_rect_t *rect,
		       skia_paint_t *paint)
{
  if (canvas && canvas->canvas && rect && paint)
    {
      canvas->canvas->drawRect (to_sk_rect (rect), paint->paint);
    }
}

/* Stack buffer size for transient glyph data - covers most common cases.  */
constexpr int GLYPH_STACK_BUFFER_SIZE = 64;

void
skia_canvas_draw_glyphs (skia_canvas_t *canvas, int count,
			 const skia_glyph_t *glyphs,
			 const skia_point_t *positions,
			 skia_point_t origin,
			 skia_font_t *font,
			 skia_paint_t *paint)
{
  if (!canvas || !canvas->canvas || !glyphs || !positions || !font
      || !paint || count <= 0)
    return;

  /* skia_point_t is layout-compatible with SkPoint, so the
     positions can be passed through without a per-glyph copy on this
     hot path.  */
  static_assert (sizeof (skia_point_t) == sizeof (SkPoint)
		 && offsetof (skia_point_t, x) == 0
		 && offsetof (skia_point_t, y) == sizeof (float),
		 "skia_point_t must match SkPoint layout");

  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<const SkPoint> pos_span (
    reinterpret_cast<const SkPoint *> (positions), count);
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
  if (!canvas || !canvas->canvas || !image || !image->image || !dst)
    {
      return;
    }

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
skia_canvas_draw_path (skia_canvas_t *canvas,
		       skia_path_t *path,
		       skia_paint_t *paint)
{
  /* snapshot(), not detach(): detach resets the builder to empty, which
     would silently turn the caller's path into a single-use object --
     a contract the C API does not (and should not) expose.  Paths are
     short-lived, so the copy is negligible.  */
  if (canvas && canvas->canvas && path && paint)
    canvas->canvas->drawPath (path->builder.snapshot (), paint->paint);
}

void
skia_canvas_clip_path (skia_canvas_t *canvas,
		       skia_path_t *path)
{
  if (canvas && canvas->canvas && path)
    canvas->canvas->clipPath (path->builder.snapshot ());
}



/* Paint.  */

skia_paint_t *
skia_paint_create (void)
{
  auto paint = new skia_paint_t;
  paint->paint.setAntiAlias (true);
  return paint;
}

void
skia_paint_destroy (skia_paint_t *paint)
{
  delete paint;
}

void
skia_paint_set_color (skia_paint_t *paint,
		      skia_color_t color)
{
  if (paint)
    {
      paint->paint.setColor (static_cast<SkColor> (color));
    }
}

void
skia_paint_set_blend_mode (skia_paint_t *paint,
			   skia_blend_mode_t mode)
{
  if (paint)
    {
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
}

void
skia_paint_set_stroke (skia_paint_t *paint, bool stroke)
{
  if (paint)
    {
      paint->paint.setStyle (stroke ? SkPaint::kStroke_Style
				    : SkPaint::kFill_Style);
    }
}

void
skia_paint_set_stroke_width (skia_paint_t *paint,
			     float width)
{
  if (paint)
    {
      paint->paint.setStrokeWidth (width);
    }
}

void
skia_paint_set_dash (skia_paint_t *paint,
		     const float *intervals, int count,
		     float phase)
{
  if (!paint)
    return;

  if (!intervals || count == 0)
    {
      paint->paint.setPathEffect (nullptr);
      return;
    }

  if (count < 2 || (count % 2) != 0)
    return;

  /* Skia requires SkScalar array with even count.
     Newer Skia versions use SkSpan instead of pointer+count.  */
  auto effect
    = SkDashPathEffect::Make (SkSpan<const float> (intervals, count),
			      phase);
  paint->paint.setPathEffect (effect);
}

void
skia_paint_set_image_shader (skia_paint_t *paint,
			     skia_image_t *image)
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
skia_font_render_params_init (
  skia_font_render_params_t *params)
{
  if (!params)
    return;

  params->antialiasing = true;
  params->subpixel_positioning = true;
  params->autohint = false;
  params->use_bitmaps = false;
  params->allow_subpixel_antialiasing = false;
  params->embolden = false;
  params->hinting = SKIA_FONT_HINTING_NORMAL;
  params->subpixel_rendering = SKIA_FONT_SUBPIXEL_RENDERING_NONE;
  params->matrix_xx = 1.0;
  params->matrix_xy = 0.0;
  params->matrix_yx = 0.0;
  params->matrix_yy = 1.0;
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

static skia_font_subpixel_rendering_t
skia_convert_fontconfig_rgba (int rgba)
{
  switch (rgba)
    {
    case FC_RGBA_RGB:
      return SKIA_FONT_SUBPIXEL_RENDERING_RGB;
    case FC_RGBA_BGR:
      return SKIA_FONT_SUBPIXEL_RENDERING_BGR;
    case FC_RGBA_VRGB:
      return SKIA_FONT_SUBPIXEL_RENDERING_VRGB;
    case FC_RGBA_VBGR:
      return SKIA_FONT_SUBPIXEL_RENDERING_VBGR;
    case FC_RGBA_NONE:
    case FC_RGBA_UNKNOWN:
    default:
      return SKIA_FONT_SUBPIXEL_RENDERING_NONE;
    }
}

void
skia_font_render_params_from_fc_pattern (
  FcPattern *pattern, skia_font_render_params_t *params)
{
  if (!params)
    return;

  skia_font_render_params_init (params);
  if (!pattern)
    return;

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

  /* Synthetic bold: cairo-ft and Xft honor FC_EMBOLDEN from the match
     (e.g. fonts.conf rules for families without a real bold face).  */
  if (FcPatternGetBool (pattern, FC_EMBOLDEN, 0, &bool_value)
      == FcResultMatch)
    params->embolden = bool_value != FcFalse;

  /* Glyph-space transform: fontconfig's standard synthetic-oblique
     rules supply a shear matrix here, which cairo-ft applies via the
     pattern.  */
  FcMatrix *matrix;
  if (FcPatternGetMatrix (pattern, FC_MATRIX, 0, &matrix)
      == FcResultMatch && matrix)
    {
      params->matrix_xx = matrix->xx;
      params->matrix_xy = matrix->xy;
      params->matrix_yx = matrix->yx;
      params->matrix_yy = matrix->yy;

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
	  params->matrix_xx /= fixup;
	  params->matrix_xy /= fixup;
	  params->matrix_yx /= fixup;
	  params->matrix_yy /= fixup;
	}
    }

  if (FcPatternGetInteger (pattern, FC_HINT_STYLE, 0, &int_value)
      == FcResultMatch)
    params->hinting = skia_convert_fontconfig_hint_style (int_value);

  if (FcPatternGetBool (pattern, FC_HINTING, 0, &bool_value)
      == FcResultMatch && bool_value == FcFalse)
    params->hinting = SKIA_FONT_HINTING_NONE;

  if (FcPatternGetInteger (pattern, FC_RGBA, 0, &int_value)
      == FcResultMatch)
    params->subpixel_rendering
      = skia_convert_fontconfig_rgba (int_value);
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
skia_font_apply_render_params (
  SkFont *font, const skia_font_render_params_t *params)
{
  skia_font_render_params_t default_params;

  if (!font)
    return;

  if (!params)
    {
      skia_font_render_params_init (&default_params);
      params = &default_params;
    }

  if (!params->antialiasing)
    font->setEdging (SkFont::Edging::kAlias);
  else if (params->allow_subpixel_antialiasing
	   && params->subpixel_rendering
	      != SKIA_FONT_SUBPIXEL_RENDERING_NONE)
    font->setEdging (SkFont::Edging::kSubpixelAntiAlias);
  else
    font->setEdging (SkFont::Edging::kAntiAlias);

  font->setSubpixel (params->antialiasing
		     && params->subpixel_positioning);
  font->setForceAutoHinting (params->autohint);
  font->setEmbeddedBitmaps (params->use_bitmaps);
  font->setHinting (skia_convert_font_hinting
		      (params->antialiasing
		       ? params->hinting
		       : SKIA_FONT_HINTING_FULL));
  font->setEmbolden (params->embolden);

  /* FC_MATRIX: SkFont exposes the x-scale and x-shear components,
     which cover fontconfig's synthetic oblique.  The matrix is given
     in FreeType's y-up glyph space while SkFont::setSkewX skews in
     Skia's y-down text space, so the shear sign flips (Skia's own
     synthetic italic uses a negative skew).  The unrepresentable yx
     and yy components (rotation, vertical shear/scale) are ignored.  */
  if (params->matrix_xx > 0)
    font->setScaleX ((float) params->matrix_xx);
  font->setSkewX ((float) -params->matrix_xy);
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

  /* SkTypeface is immutable and size-independent, but creating one
     parses the font file.  Fonts are reopened for every size/weight
     variant (and on text-scale changes), so cache typefaces by
     (file, face index) for the session.  The cache has no
     invalidation: a font file replaced on disk keeps serving the old
     face until the size cap below clears the cache wholesale, which
     also bounds it should a session touch an unusual number of
     faces.  Live skia_typeface_t objects each hold their own
     reference, so clearing never invalidates them.  */
  static constexpr size_t typeface_cache_max = 256;
  static std::map<std::pair<std::string, int>, sk_sp<SkTypeface>>
    typeface_cache;

  auto key = std::make_pair (
    std::string (reinterpret_cast<const char *> (file)), index);
  if (typeface_cache.size () >= typeface_cache_max
      && typeface_cache.find (key) == typeface_cache.end ())
    typeface_cache.clear ();
  auto &typeface = typeface_cache[key];
  if (!typeface)
    {
      sk_sp<SkFontMgr> fontMgr = get_font_mgr ();
      if (!fontMgr)
	{
	  typeface_cache.erase (key);
	  return nullptr;
	}

      typeface
	= fontMgr->makeFromFile (reinterpret_cast<const char *> (file),
				 index);
      if (!typeface)
	{
	  typeface_cache.erase (key);
	  return nullptr;
	}
    }

  return new skia_typeface_t { typeface };
}

skia_font_t *
skia_font_create_with_render_params (
  skia_typeface_t *typeface, float size,
  const skia_font_render_params_t *params)
{
  if (!typeface || !typeface->typeface)
    return nullptr;

  auto font = new skia_font_t {
    SkFont (typeface->typeface, size), typeface->typeface
  };
  skia_font_apply_render_params (&font->font, params);
  return font;
}

void
skia_font_destroy (skia_font_t *font)
{
  delete font;
}

void
skia_font_get_extents (skia_font_t *font,
		       skia_font_extents_t *extents)
{
  if (!font || !extents)
    return;

  SkFontMetrics sk_metrics;
  font->font.getMetrics (&sk_metrics);

  /* Cairo convention: ascent and descent are positive values.
     Skia convention: ascent is negative (distance up from baseline).
   */
  extents->ascent = -sk_metrics.fAscent;
  extents->descent = sk_metrics.fDescent;
  extents->height
    = -sk_metrics.fAscent + sk_metrics.fDescent + sk_metrics.fLeading;
  extents->max_x_advance = sk_metrics.fMaxCharWidth;
}

void
skia_font_get_glyph_extents (
  skia_font_t *font, const skia_glyph_t *glyphs,
  int count, skia_glyph_extents_t *extents)
{
  if (!font || !glyphs || !extents || count <= 0)
    return;

  skia_stack_array<SkRect, GLYPH_STACK_BUFFER_SIZE> bounds (count);
  skia_stack_array<SkScalar, GLYPH_STACK_BUFFER_SIZE> widths (count);

  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<SkScalar> width_span (widths.get (), count);
  SkSpan<SkRect> bounds_span (bounds.get (), count);

  font->font.getWidthsBounds (glyph_span, width_span, bounds_span,
			      nullptr);

  /* Convert to skia_glyph_extents_t format
     (compatible with Cairo's cairo_text_extents_t) */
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
skia_font_char_to_glyph (skia_font_t *font,
			 int32_t codepoint)
{
  if (!font)
    {
      return 0;
    }
  return font->font.unicharToGlyph (codepoint);
}



/* Image.  */

skia_image_t *
skia_image_create_from_bgra_pixels (int width, int height,
				    void *pixels,
				    size_t row_bytes,
				    bool has_alpha)
{
  /* BGRA is Cairo's native format on little-endian machines.
     Skia supports BGRA natively with kBGRA_8888_SkColorType. */
  SkColorType colorType = kBGRA_8888_SkColorType;
  SkAlphaType alphaType
    = has_alpha ? kPremul_SkAlphaType : kOpaque_SkAlphaType;
  SkImageInfo info
    = SkImageInfo::Make (width, height, colorType, alphaType);

  sk_sp<SkImage> image = SkImages::RasterFromPixmap (
    SkPixmap (info, pixels, row_bytes),
    [] (const void *, void *context) { xfree (context); }, pixels);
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
  if (!ctx || !ctx->context || ctx->abandoned || !image || !image->image)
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
  if (!ctx || !ctx->context || ctx->abandoned)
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

  skia_image_t *gpu = new skia_image_t;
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

bool
skia_image_gl_texture (skia_image_t *image, unsigned int *texture)
{
  GrBackendTexture backend_texture;
  GrGLTextureInfo texture_info;

  *texture = 0;
  if (!image || !image->image
      || !SkImages::GetBackendTextureFromImage (image->image.get (),
						&backend_texture, false)
      || !GrBackendTextures::GetGLTextureInfo (backend_texture,
					       &texture_info))
    return false;
  *texture = texture_info.fID;
  return true;
}

skia_image_t *
skia_image_create_from_bitmap (const unsigned char *data,
			       int width, int height,
			       int stride)
{
  if (!data || width <= 0 || height <= 0)
    return nullptr;

  int min_stride = (width - 1) / 8 + 1;

  if (stride <= 0)
    stride = min_stride;
  else if (stride < min_stride)
    return nullptr;

  if ((size_t) height > SIZE_MAX / (size_t) width)
    return nullptr;

  /* Convert XBM-style 1-bit packed data to 8-bit alpha.  Emacs bitmap
     data is LSB first with rows padded to STRIDE bytes.  */
  int a8_stride = width;
  size_t a8_size = (size_t) width * (size_t) height;
  std::unique_ptr<uint8_t[]> a8_data (new uint8_t[a8_size]);

  for (int y = 0; y < height; y++)
    {
      /* size_t row offsets: y*stride / y*width overflow int for large
	 bitmaps (the size guard above is in size_t space, not int).  */
      const unsigned char *src_row = data + (size_t) y * (size_t) stride;
      uint8_t *dst_row = a8_data.get () + (size_t) y * (size_t) a8_stride;

      for (int x = 0; x < width; x++)
	{
	  int byte_idx = x / 8;
	  int bit_idx = x % 8;
	  bool bit_set = (src_row[byte_idx] >> bit_idx) & 1;
	  dst_row[x] = bit_set ? 255 : 0;
	}
    }

  SkImageInfo info
    = SkImageInfo::Make (width, height, kAlpha_8_SkColorType,
			 kPremul_SkAlphaType);
  sk_sp<SkImage> image = SkImages::RasterFromPixmap (
    SkPixmap (info, a8_data.get (), a8_stride),
    [] (const void *, void *context) {
      delete[] static_cast<uint8_t *> (context);
    },
    a8_data.get ());
  if (image)
    a8_data.release ();
  return make_image (std::move (image));
}



/* Path.  */

skia_path_t *
skia_path_create (void)
{
  return new skia_path_t;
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
skia_path_arc_to (skia_path_t *path,
		  const skia_rect_t *oval,
		  float start_angle, float sweep_angle,
		  bool force_move_to)
{
  if (!path || !oval)
    return;

  path->builder.arcTo (to_sk_rect (oval), start_angle, sweep_angle,
		       force_move_to);
}

void
skia_path_add_rect (skia_path_t *path,
		    const skia_rect_t *rect)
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
    if (!write_fn_)
      return false;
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

struct skia_document
{
#ifdef SK_PDF
  sk_sp<SkDocument> document;
  std::unique_ptr<CallbackWStream> stream;
  SkCanvas *current_page; /* Borrowed from document */
  /* Per-document canvas wrapper for thread safety.  */
  skia_canvas canvas_wrapper;
#else
  int dummy;
#endif
};

/* Canvas wrapper for SVG that owns its stream.  */
struct skia_svg_canvas_data
{
  std::unique_ptr<CallbackWStream> stream;
  std::unique_ptr<SkCanvas> canvas;
  /* Per-SVG-canvas wrapper for thread safety.  */
  skia_canvas canvas_wrapper;
};

#ifdef SK_PDF
skia_document_t *
skia_document_create_pdf (skia_write_fn write_fn,
			  void *write_ctx)
{
  if (!write_fn)
    {
      return nullptr;
    }

  auto stream
    = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkPDF::Metadata metadata;
#ifdef SK_PDF_ALLOW_NO_JPEGS
  metadata.allowNoJpegs = true;
#endif

  auto document = SkPDF::MakeDocument (stream.get (), metadata);
  if (!document)
    return nullptr;

  return new skia_document_t {
    document, std::move (stream), nullptr, { nullptr, nullptr }
  };
}

skia_canvas_t *
skia_document_begin_page (skia_document_t *doc,
			  float width, float height)
{
  if (!doc || !doc->document)
    return nullptr;

  if (doc->current_page)
    {
      doc->document->endPage ();
      doc->current_page = nullptr;
    }

  doc->current_page
    = doc->document->beginPage (width, height, nullptr);
  if (!doc->current_page)
    return nullptr;

  /* Use the per-document canvas wrapper for thread safety.  */
  doc->canvas_wrapper.canvas = doc->current_page;
  return &doc->canvas_wrapper;
}

void
skia_document_end_page (skia_document_t *doc)
{
  if (doc && doc->document && doc->current_page)
    {
      doc->document->endPage ();
      doc->current_page = nullptr;
    }
}

void
skia_document_close (skia_document_t *doc)
{
  if (doc)
    {
      if (doc->document)
	{
	  if (doc->current_page)
	    doc->document->endPage ();
	  doc->document->close ();
	}
      delete doc;
    }
}
#else
/* Stub implementations when PDF support is not compiled in.  */
skia_document_t *
skia_document_create_pdf (skia_write_fn write_fn,
			  void *write_ctx)
{
  (void) write_fn;
  (void) write_ctx;
  return nullptr;
}

skia_canvas_t *
skia_document_begin_page (skia_document_t *doc,
			  float width, float height)
{
  (void) doc;
  (void) width;
  (void) height;
  return nullptr;
}

void
skia_document_end_page (skia_document_t *doc)
{
  (void) doc;
}

void
skia_document_close (skia_document_t *doc)
{
  (void) doc;
}
#endif

#ifdef SK_SVG
skia_canvas_t *
skia_svg_canvas_create (skia_write_fn write_fn,
			void *write_ctx, float width,
			float height)
{
  if (!write_fn)
    {
      return nullptr;
    }

  auto stream
    = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkRect bounds = SkRect::MakeWH (width, height);
  auto canvas = SkSVGCanvas::Make (bounds, stream.get ());
  if (!canvas)
    return nullptr;

  skia_svg_canvas_data *data =
    new skia_svg_canvas_data {
      std::move (stream), std::move (canvas),
      { nullptr, nullptr }
    };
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
skia_svg_canvas_create (skia_write_fn write_fn,
			void *write_ctx, float width,
			float height)
{
  (void) write_fn;
  (void) write_ctx;
  (void) width;
  (void) height;
  return nullptr;
}

void
skia_svg_canvas_finish (skia_canvas_t *canvas)
{
  (void) canvas;
}
#endif



/* PNG Export.  */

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

void
skia_canvas_draw_image_transformed (skia_canvas_t *canvas,
				    skia_image_t *image,
				    const double matrix[3][3],
				    float x, float y,
				    bool smooth,
				    skia_paint_t *paint)
{
  if (!canvas || !canvas->canvas || !image || !image->image)
    return;

  SkAutoCanvasRestore restore (canvas->canvas, true);
  canvas->canvas->translate (x, y);

  if (matrix)
    {
      SkMatrix display_to_image;
      display_to_image.setAll (matrix[0][0], matrix[1][0], matrix[2][0],
			       matrix[0][1], matrix[1][1], matrix[2][1],
			       matrix[0][2], matrix[1][2], matrix[2][2]);

      SkMatrix image_to_display;
      if (!display_to_image.invert (&image_to_display))
	return;
      canvas->canvas->concat (image_to_display);
    }

  SkSamplingOptions sampling = sampling_for (image->image.get (), smooth);

  canvas->canvas->drawImage (image->image.get (), 0, 0, sampling,
			     paint ? &paint->paint : nullptr);
}
