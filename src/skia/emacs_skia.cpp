/* Minimal Skia C API implementation for Emacs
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
#include "emacs_skia.h"

#include <cstdio>

/* Debug logging for Skia failures.
   Define SKIA_DEBUG to enable verbose error messages to stderr.
   This is useful for diagnosing font loading, image decoding,
   or GL context creation failures.  */
#ifdef SKIA_DEBUG
#define SKIA_LOG_ERROR(fmt, ...) \
  fprintf (stderr, "Skia error: " fmt "\n", ##__VA_ARGS__)
#else
#define SKIA_LOG_ERROR(fmt, ...) ((void)0)
#endif

/* Skia C++ headers.  */
#include "core/SkCanvas.h"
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

/* Platform-specific font manager for Linux (fontconfig) */
#ifdef HAVE_FONTCONFIG
# include <fontconfig/fontconfig.h>
# include "ports/SkFontMgr_fontconfig.h"
# include "ports/SkFontScanner_FreeType.h"
#endif

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>

extern "C" void *xmalloc (size_t);
extern "C" void xfree (void *);

/* PDF and SVG support */
#ifdef SK_PDF
# include "docs/SkPDFDocument.h"
#endif

#ifdef SK_SVG
# include "svg/SkSVGCanvas.h"
#endif

#ifdef SK_GL
# include "gpu/ganesh/GrBackendSurface.h"
# include "gpu/ganesh/GrDirectContext.h"
# include "gpu/ganesh/SkImageGanesh.h"
# include "gpu/ganesh/SkSurfaceGanesh.h"
# include "gpu/ganesh/gl/GrGLAssembleInterface.h"
# include "gpu/ganesh/gl/GrGLBackendSurface.h"
# include "gpu/ganesh/gl/GrGLDirectContext.h"
# include "gpu/ganesh/gl/GrGLInterface.h"
/* Use epoxy for portable GL/EGL loading.  */
# include <epoxy/egl.h>
# include <epoxy/gl.h>
# include <dlfcn.h>
#endif

/* ============================================================
   Internal type wrappers
   ============================================================ */

/* Canvas wrapper must be defined before surface so it can be embedded.  */
struct emacs_skia_canvas
{
  SkCanvas *canvas; /* Borrowed pointer, owned by surface/document */
  void *owner;
};

struct emacs_skia_surface
{
  sk_sp<SkSurface> surface;
#ifdef SK_GL
  sk_sp<GrDirectContext> context; /* Shared ownership for GPU surfaces */
#endif
  /* Per-surface canvas wrapper to avoid thread-safety issues with
     static variables.  The wrapper holds a borrowed pointer to the
     SkCanvas owned by the surface.  */
  emacs_skia_canvas canvas_wrapper;
};

struct emacs_skia_paint
{
  SkPaint paint;
};

template <typename T, int stack_count>
class emacs_skia_stack_array
{
public:
  explicit emacs_skia_stack_array (int count)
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

struct emacs_skia_font
{
  SkFont font;
  sk_sp<SkTypeface> typeface;
};

struct emacs_skia_typeface
{
  sk_sp<SkTypeface> typeface;
};

struct emacs_skia_image
{
  sk_sp<SkImage> image;
  /* Lazily-created repeating shader for stipple fills; the tile mode
     and sampling are constant, so it can be reused across draws.  */
  sk_sp<SkShader> tiled_shader;
};

struct emacs_skia_path
{
  SkPathBuilder builder;
};

#ifdef SK_GL
/* A cached SkImage wrap of an external GL texture (see
   emacs_skia_canvas_draw_gl_texture_rect).  The attributes identify
   the wrapped texture so a stale entry is never reused.  */
struct emacs_skia_borrowed_texture
{
  sk_sp<SkImage> image;
  unsigned int gl_format;
  int width, height;
  bool has_alpha;
};

struct emacs_skia_gl_context
{
  sk_sp<GrDirectContext> context;
  bool abandoned = false;
  /* SkImage wraps of external GL textures drawn through
     emacs_skia_canvas_draw_gl_texture_rect, keyed by GL texture id.
     Wrapping allocates a Ganesh texture proxy and an SkImage per call;
     the wrapped textures are immutable, so the wrap is reused until
     the texture is deleted and the caller drops it with
     emacs_skia_gl_context_forget_gl_texture.  */
  std::map<unsigned int, emacs_skia_borrowed_texture> borrowed_textures;
};

struct emacs_skia_backend_texture
{
  GrBackendTexture texture;
  SkImages::BackendTextureReleaseProc release_proc;
};
#else
struct emacs_skia_gl_context
{
  int dummy;
};

struct emacs_skia_backend_texture
{
  int dummy;
};
#endif

/* ============================================================
   Constants
   ============================================================ */

/* GL surface configuration.  */
#ifdef SK_GL
/* Number of MSAA samples for GL surfaces.  0 = no multisampling.  */
constexpr int GL_SURFACE_MSAA_SAMPLES = 0;
/* Number of stencil buffer bits.  Skia needs stencil for clip mask
   operations.  8 bits is standard and widely supported.  */
constexpr int GL_SURFACE_STENCIL_BITS = 8;
#endif

/* ============================================================
   Helper functions
   ============================================================ */

static inline SkRect
to_sk_rect (const emacs_skia_rect_t *r)
{
  return SkRect::MakeLTRB (r->left, r->top, r->right, r->bottom);
}

#ifdef SK_GL
static emacs_skia_surface_t *
make_surface (sk_sp<SkSurface> surface,
	      sk_sp<GrDirectContext> context = nullptr)
#else
static emacs_skia_surface_t *
make_surface (sk_sp<SkSurface> surface)
#endif
{
  if (!surface)
    return nullptr;

#ifdef SK_GL
  return new emacs_skia_surface_t {
    std::move (surface), std::move (context), { nullptr, nullptr }
  };
#else
  return new emacs_skia_surface_t {
    std::move (surface), { nullptr, nullptr }
  };
#endif
}

static emacs_skia_image_t *
make_image (sk_sp<SkImage> image)
{
  if (!image)
    return nullptr;

  return new emacs_skia_image_t { std::move (image) };
}

/* ============================================================
   Global font manager
   ============================================================ */

/* Thread safety: Initialized lazily on first use from the main thread.
   Emacs display code runs single-threaded, so no synchronization is
   needed.  The Skia SkFontMgr is itself thread-safe once created.  */
static sk_sp<SkFontMgr> global_font_mgr;

static sk_sp<SkFontMgr>
get_font_mgr (void)
{
  if (!global_font_mgr)
    {
#ifdef HAVE_FONTCONFIG
      /* Use fontconfig-based font manager on Linux */
      global_font_mgr
	= SkFontMgr_New_FontConfig (nullptr,
				    SkFontScanner_Make_FreeType ());
#else
      /* Fallback to empty font manager (typeface creation will fail)
       */
      global_font_mgr = SkFontMgr::RefEmpty ();
#endif
    }
  return global_font_mgr;
}

/* ============================================================
   Capability Queries
   ============================================================ */

int
emacs_skia_milestone (void)
{
  return SK_MILESTONE;
}

bool
emacs_skia_has_pdf_support (void)
{
#ifdef SK_PDF
  return true;
#else
  return false;
#endif
}

bool
emacs_skia_has_svg_support (void)
{
#ifdef SK_SVG
  return true;
#else
  return false;
#endif
}

/* ============================================================
   GL Context
   ============================================================ */

/* Create GL context using the native GL interface.  This uses the
   GL context the backend has made current.  */

#ifdef SK_GL
static GrGLFuncPtr
get_gl_proc (void *ctx, const char *name)
{
  (void) ctx;

  /* Prefer the EGL loader, so that entry points come from the same
     client library as the backend's EGL context.  */
  auto proc
    = reinterpret_cast<GrGLFuncPtr> (epoxy_eglGetProcAddress (name));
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

#endif

emacs_skia_gl_context_t *
emacs_skia_gl_context_create_native (void)
{
#ifdef SK_GL
  static sk_sp<const GrGLInterface> interface;

  if (!interface)
    interface = GrGLMakeAssembledInterface (nullptr, get_gl_proc);

  if (!interface)
    {
      fprintf (stderr,
	       "Skia: Failed to create GL interface "
	       "(is GL context current?)\n");
      return nullptr;
    }

  auto context = GrDirectContexts::MakeGL (interface);
  if (!context)
    {
      fprintf (stderr,
	       "Skia: Failed to create GrDirectContext "
	       "(GL version may be too old)\n");
      return nullptr;
    }

  return new emacs_skia_gl_context_t { context };
#else
  return nullptr;
#endif
}

#ifdef SK_GL
void
emacs_skia_gl_context_destroy (emacs_skia_gl_context_t *ctx)
{
  if (ctx)
    {
      /* Release the cached texture wraps first so their proxies are
	 returned while the context is still live.  */
      ctx->borrowed_textures.clear ();
      if (ctx->context && !ctx->abandoned)
	ctx->context->releaseResourcesAndAbandonContext ();
      delete ctx;
    }
}

void
emacs_skia_gl_context_abandon (emacs_skia_gl_context_t *ctx)
{
  if (ctx && ctx->context && !ctx->abandoned)
    {
      ctx->context->abandonContext ();
      ctx->abandoned = true;
      /* Releasing the wraps after abandoning issues no GL commands.  */
      ctx->borrowed_textures.clear ();
    }
}

void
emacs_skia_gl_context_forget_gl_texture (emacs_skia_gl_context_t *ctx,
					 unsigned int texture)
{
  if (ctx)
    ctx->borrowed_textures.erase (texture);
}

void
emacs_skia_gl_context_reset (emacs_skia_gl_context_t *ctx)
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

bool
emacs_skia_gl_context_get_diagnostics (
  emacs_skia_gl_context_t *ctx, void **direct_context, int *resource_count,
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

#else
void
emacs_skia_gl_context_destroy (emacs_skia_gl_context_t *ctx)
{
  (void) ctx;
}

void
emacs_skia_gl_context_abandon (emacs_skia_gl_context_t *ctx)
{
  (void) ctx;
}

void
emacs_skia_gl_context_reset (emacs_skia_gl_context_t *ctx)
{
  (void) ctx;
}

void
emacs_skia_gl_context_forget_gl_texture (emacs_skia_gl_context_t *ctx,
					 unsigned int texture)
{
  (void) ctx;
  (void) texture;
}

bool
emacs_skia_gl_context_get_diagnostics (
  emacs_skia_gl_context_t *ctx, void **direct_context, int *resource_count,
  size_t *resource_bytes, int *max_resources,
  size_t *max_resource_bytes, size_t *purgeable_bytes)
{
  (void) ctx;
  if (direct_context)
    *direct_context = nullptr;
  (void) resource_count;
  (void) resource_bytes;
  (void) max_resources;
  (void) max_resource_bytes;
  (void) purgeable_bytes;
  return false;
}
#endif

/* ============================================================
   Surface
   ============================================================ */

emacs_skia_surface_t *
emacs_skia_surface_create_raster (int width, int height)
{
  SkImageInfo info = SkImageInfo::MakeN32Premul (width, height);
  return make_surface (SkSurfaces::Raster (info));
}

#ifdef SK_GL
static SkPixelGeometry
to_sk_pixel_geometry (emacs_skia_pixel_geometry_t pixel_geometry)
{
  switch (pixel_geometry)
    {
    case EMACS_SKIA_PIXEL_GEOMETRY_RGB_H:
      return kRGB_H_SkPixelGeometry;
    case EMACS_SKIA_PIXEL_GEOMETRY_BGR_H:
      return kBGR_H_SkPixelGeometry;
    case EMACS_SKIA_PIXEL_GEOMETRY_RGB_V:
      return kRGB_V_SkPixelGeometry;
    case EMACS_SKIA_PIXEL_GEOMETRY_BGR_V:
      return kBGR_V_SkPixelGeometry;
    case EMACS_SKIA_PIXEL_GEOMETRY_UNKNOWN:
    default:
      return kUnknown_SkPixelGeometry;
    }
}

emacs_skia_surface_t *
emacs_skia_surface_create_gl (emacs_skia_gl_context_t *ctx, int width,
			      int height, unsigned int framebuffer_id,
			      float scale, bool has_alpha,
			      emacs_skia_pixel_geometry_t pixel_geometry)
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
  /* Any non-unit scale (fractional scales below 1.0 included) must be
     baked into the canvas transform.  */
  if (surface && scale > 0.0f && scale != 1.0f)
    surface->getCanvas ()->scale (scale, scale);

  /* Share ownership to prevent dangling pointer.  */
  return make_surface (surface, ctx->context);
}
#else
emacs_skia_surface_t *
emacs_skia_surface_create_gl (emacs_skia_gl_context_t *ctx, int width,
			      int height, unsigned int framebuffer_id,
			      float scale, bool has_alpha,
			      emacs_skia_pixel_geometry_t pixel_geometry)
{
  (void) ctx;
  (void) width;
  (void) height;
  (void) framebuffer_id;
  (void) scale;
  (void) has_alpha;
  (void) pixel_geometry;
  return nullptr;
}
#endif

void
emacs_skia_surface_destroy (emacs_skia_surface_t *surface)
{
  delete surface;
}

emacs_skia_canvas_t *
emacs_skia_surface_get_canvas (emacs_skia_surface_t *surface)
{
  if (!surface || !surface->surface)
    return nullptr;

  /* Use the per-surface canvas wrapper to avoid thread-safety issues.
     The canvas pointer is borrowed from the SkSurface.  */
  surface->canvas_wrapper.canvas = surface->surface->getCanvas ();
  return &surface->canvas_wrapper;
}

void
emacs_skia_surface_flush (emacs_skia_surface_t *surface)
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
#ifdef SK_GL
      if (surface->context)
	surface->context.get ()->flushAndSubmit (surface->surface.get (),
						GrSyncCpu::kNo);
#endif
    }
}

emacs_skia_image_t *
emacs_skia_surface_make_image_snapshot (emacs_skia_surface_t *surface,
					const emacs_skia_irect_t *rect)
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
emacs_skia_surface_read_pixels (emacs_skia_surface_t *surface, int x, int y,
				int width, int height, void *pixels,
				size_t row_bytes)
{
  if (!surface || !surface->surface)
    return false;

  SkImageInfo info = SkImageInfo::Make (width, height, kBGRA_8888_SkColorType,
					kPremul_SkAlphaType);
  return surface->surface->readPixels (info, pixels, row_bytes, x, y);
}

/* ============================================================
   Canvas
   ============================================================ */

void
emacs_skia_canvas_save (emacs_skia_canvas_t *canvas)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->save ();
    }
}

void
emacs_skia_canvas_restore (emacs_skia_canvas_t *canvas)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->restore ();
    }
}

void
emacs_skia_canvas_clear (emacs_skia_canvas_t *canvas,
			 emacs_skia_color_t color)
{
  if (canvas && canvas->canvas)
    {
      canvas->canvas->clear (static_cast<SkColor> (color));
    }
}

void
emacs_skia_canvas_clip_rect (emacs_skia_canvas_t *canvas,
			     const emacs_skia_rect_t *rect)
{
  if (canvas && canvas->canvas && rect)
    {
      canvas->canvas->clipRect (to_sk_rect (rect));
    }
}

void
emacs_skia_canvas_draw_rect (emacs_skia_canvas_t *canvas,
			     const emacs_skia_rect_t *rect,
			     emacs_skia_paint_t *paint)
{
  if (canvas && canvas->canvas && rect && paint)
    {
      canvas->canvas->drawRect (to_sk_rect (rect), paint->paint);
    }
}

/* Stack buffer size for transient glyph data - covers most common cases.  */
constexpr int GLYPH_STACK_BUFFER_SIZE = 64;

void
emacs_skia_canvas_draw_glyphs (emacs_skia_canvas_t *canvas, int count,
			       const emacs_skia_glyph_t *glyphs,
			       const emacs_skia_point_t *positions,
			       emacs_skia_point_t origin,
			       emacs_skia_font_t *font,
			       emacs_skia_paint_t *paint)
{
  if (!canvas || !canvas->canvas || !glyphs || !positions || !font
      || !paint || count <= 0)
    return;

  /* emacs_skia_point_t is layout-compatible with SkPoint, so the
     positions can be passed through without a per-glyph copy on this
     hot path.  */
  static_assert (sizeof (emacs_skia_point_t) == sizeof (SkPoint)
		 && offsetof (emacs_skia_point_t, x) == 0
		 && offsetof (emacs_skia_point_t, y) == sizeof (float),
		 "emacs_skia_point_t must match SkPoint layout");

  /* New Skia API uses SkSpan instead of raw pointers.  */
  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<const SkPoint> pos_span (
    reinterpret_cast<const SkPoint *> (positions), count);
  canvas->canvas->drawGlyphs (glyph_span, pos_span,
			      SkPoint::Make (origin.x, origin.y), font->font,
			      paint->paint);
}

void
emacs_skia_canvas_draw_image_rect (emacs_skia_canvas_t *canvas,
				   emacs_skia_image_t *image,
				   const emacs_skia_rect_t *src,
				   const emacs_skia_rect_t *dst,
				   bool smooth,
				   emacs_skia_paint_t *paint)
{
  if (!canvas || !canvas->canvas || !image || !image->image || !dst)
    {
      return;
    }

  SkSamplingOptions sampling (smooth ? SkFilterMode::kLinear
				     : SkFilterMode::kNearest);
  SkRect sk_src = src ? to_sk_rect (src)
		      : SkRect::MakeWH (image->image->width (),
					image->image->height ());

  canvas->canvas->drawImageRect (image->image.get (), sk_src,
				 to_sk_rect (dst), sampling,
				 paint ? &paint->paint : nullptr,
				 SkCanvas::kStrict_SrcRectConstraint);
}

#ifdef SK_GL
static SkColorType
sk_color_type_for_gl_format (unsigned int gl_format)
{
  switch (gl_format)
    {
    case GL_RGB8:
      return kRGB_888x_SkColorType;
#ifdef GL_BGRA8
    case GL_BGRA8:
      return kBGRA_8888_SkColorType;
#endif
    case GL_RGBA8:
    default:
      return kRGBA_8888_SkColorType;
    }
}
#endif

void
emacs_skia_canvas_draw_gl_texture_rect (emacs_skia_canvas_t *canvas,
					emacs_skia_gl_context_t *ctx,
					unsigned int texture,
					unsigned int gl_format,
					int width, int height, bool has_alpha,
					const emacs_skia_rect_t *src,
					const emacs_skia_rect_t *dst,
					bool smooth,
					emacs_skia_paint_t *paint)
{
#ifdef SK_GL
  if (!canvas || !canvas->canvas || !ctx || !ctx->context
      || ctx->abandoned || !texture || width <= 0 || height <= 0 || !dst)
    return;

  unsigned int format = gl_format ? gl_format : GL_RGBA8;
  sk_sp<SkImage> image;

  /* Reuse the wrap created by an earlier draw of this texture; the
     per-call GrBackendTexture + BorrowTextureFrom path below allocates
     a Ganesh texture proxy and an SkImage per draw, which a GPU-cached
     image would otherwise pay on every redisplay.  */
  auto cached = ctx->borrowed_textures.find (texture);
  if (cached != ctx->borrowed_textures.end ()
      && cached->second.gl_format == format
      && cached->second.width == width
      && cached->second.height == height
      && cached->second.has_alpha == has_alpha)
    image = cached->second.image;
  else
    {
      GrGLTextureInfo texture_info;
      texture_info.fID = texture;
      texture_info.fTarget = GL_TEXTURE_2D;
      texture_info.fFormat = format;

      GrBackendTexture backend_texture
	= GrBackendTextures::MakeGL (width, height, skgpu::Mipmapped::kNo,
				     texture_info);
      if (!backend_texture.isValid ())
	return;

      image = SkImages::BorrowTextureFrom (
	ctx->context.get (), backend_texture, kTopLeft_GrSurfaceOrigin,
	sk_color_type_for_gl_format (texture_info.fFormat),
	has_alpha ? kPremul_SkAlphaType : kOpaque_SkAlphaType,
	nullptr);
      if (!image)
	return;

      ctx->borrowed_textures[texture]
	= emacs_skia_borrowed_texture { image, format, width, height,
					has_alpha };
    }

  SkSamplingOptions sampling (smooth ? SkFilterMode::kLinear
				     : SkFilterMode::kNearest);
  SkRect sk_src = src ? to_sk_rect (src)
		      : SkRect::MakeWH (image->width (), image->height ());
  canvas->canvas->drawImageRect (image.get (), sk_src, to_sk_rect (dst),
				 sampling, paint ? &paint->paint : nullptr,
				 SkCanvas::kStrict_SrcRectConstraint);
#else
  (void) canvas;
  (void) ctx;
  (void) texture;
  (void) gl_format;
  (void) width;
  (void) height;
  (void) has_alpha;
  (void) src;
  (void) dst;
  (void) smooth;
  (void) paint;
#endif
}

bool
emacs_skia_render_gl_texture_to_texture (emacs_skia_gl_context_t *ctx,
					 unsigned int src_texture,
					 unsigned int src_gl_format,
					 int src_width, int src_height,
					 bool src_has_alpha,
					 unsigned int dst_texture,
					 unsigned int dst_gl_format,
					 int dst_width, int dst_height,
					 bool smooth)
{
#ifdef SK_GL
  if (!ctx || !ctx->context || ctx->abandoned
      || !src_texture || src_width <= 0 || src_height <= 0
      || !dst_texture || dst_width <= 0 || dst_height <= 0)
    return false;

  GrGLTextureInfo src_texture_info;
  src_texture_info.fID = src_texture;
  src_texture_info.fTarget = GL_TEXTURE_2D;
  src_texture_info.fFormat = src_gl_format ? src_gl_format : GL_RGBA8;
  GrBackendTexture src_backend_texture
    = GrBackendTextures::MakeGL (src_width, src_height,
				 skgpu::Mipmapped::kNo,
				 src_texture_info);
  if (!src_backend_texture.isValid ())
    return false;

  sk_sp<SkImage> src_image = SkImages::BorrowTextureFrom (
    ctx->context.get (), src_backend_texture, kTopLeft_GrSurfaceOrigin,
    sk_color_type_for_gl_format (src_texture_info.fFormat),
    src_has_alpha ? kPremul_SkAlphaType : kOpaque_SkAlphaType,
    nullptr);
  if (!src_image)
    return false;

  GrGLTextureInfo dst_texture_info;
  dst_texture_info.fID = dst_texture;
  dst_texture_info.fTarget = GL_TEXTURE_2D;
  dst_texture_info.fFormat = dst_gl_format ? dst_gl_format : GL_RGBA8;
  GrBackendTexture dst_backend_texture
    = GrBackendTextures::MakeGL (dst_width, dst_height,
				 skgpu::Mipmapped::kNo,
				 dst_texture_info);
  if (!dst_backend_texture.isValid ())
    return false;

  sk_sp<SkSurface> dst_surface = SkSurfaces::WrapBackendTexture (
    ctx->context.get (), dst_backend_texture, kTopLeft_GrSurfaceOrigin,
    0, sk_color_type_for_gl_format (dst_texture_info.fFormat), nullptr,
    nullptr);
  if (!dst_surface)
    return false;

  SkSamplingOptions sampling (smooth ? SkFilterMode::kLinear
				     : SkFilterMode::kNearest);
  SkPaint paint;
  paint.setBlendMode (SkBlendMode::kSrc);
  dst_surface->getCanvas ()->drawImageRect (
    src_image.get (), SkRect::MakeWH (src_width, src_height),
    SkRect::MakeWH (dst_width, dst_height), sampling, &paint,
    SkCanvas::kStrict_SrcRectConstraint);
  ctx->context->flushAndSubmit (dst_surface.get (), GrSyncCpu::kNo);
  return true;
#else
  (void) ctx;
  (void) src_texture;
  (void) src_gl_format;
  (void) src_width;
  (void) src_height;
  (void) src_has_alpha;
  (void) dst_texture;
  (void) dst_gl_format;
  (void) dst_width;
  (void) dst_height;
  (void) smooth;
  return false;
#endif
}

void
emacs_skia_canvas_draw_path (emacs_skia_canvas_t *canvas,
			     emacs_skia_path_t *path,
			     emacs_skia_paint_t *paint)
{
  /* snapshot(), not detach(): detach resets the builder to empty, which
     would silently turn the caller's path into a single-use object --
     a contract the C API does not (and should not) expose.  Paths are
     short-lived, so the copy is negligible.  */
  if (canvas && canvas->canvas && path && paint)
    canvas->canvas->drawPath (path->builder.snapshot (), paint->paint);
}

void
emacs_skia_canvas_clip_path (emacs_skia_canvas_t *canvas,
			     emacs_skia_path_t *path)
{
  if (canvas && canvas->canvas && path)
    canvas->canvas->clipPath (path->builder.snapshot ());
}

/* ============================================================
   Paint
   ============================================================ */

emacs_skia_paint_t *
emacs_skia_paint_create (void)
{
  auto paint = new emacs_skia_paint_t;
  paint->paint.setAntiAlias (true);
  return paint;
}

void
emacs_skia_paint_destroy (emacs_skia_paint_t *paint)
{
  delete paint;
}

void
emacs_skia_paint_set_color (emacs_skia_paint_t *paint,
			    emacs_skia_color_t color)
{
  if (paint)
    {
      paint->paint.setColor (static_cast<SkColor> (color));
    }
}

void
emacs_skia_paint_set_blend_mode (emacs_skia_paint_t *paint,
				 emacs_skia_blend_mode_t mode)
{
  if (paint)
    {
      switch (mode)
	{
	case EMACS_SKIA_BLEND_SRC:
	  paint->paint.setBlendMode (SkBlendMode::kSrc);
	  break;
	case EMACS_SKIA_BLEND_DIFFERENCE:
	  paint->paint.setBlendMode (SkBlendMode::kDifference);
	  break;
	case EMACS_SKIA_BLEND_SRC_OVER:
	default:
	  paint->paint.setBlendMode (SkBlendMode::kSrcOver);
	  break;
	}
    }
}

void
emacs_skia_paint_set_stroke (emacs_skia_paint_t *paint, bool stroke)
{
  if (paint)
    {
      paint->paint.setStyle (stroke ? SkPaint::kStroke_Style
				    : SkPaint::kFill_Style);
    }
}

void
emacs_skia_paint_set_stroke_width (emacs_skia_paint_t *paint,
				   float width)
{
  if (paint)
    {
      paint->paint.setStrokeWidth (width);
    }
}

void
emacs_skia_paint_set_dash (emacs_skia_paint_t *paint,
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
emacs_skia_paint_set_image_shader (emacs_skia_paint_t *paint,
				   emacs_skia_image_t *image)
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

/* ============================================================
   Font and Typeface
   ============================================================ */

void
emacs_skia_font_render_params_init (
  emacs_skia_font_render_params_t *params)
{
  if (!params)
    return;

  params->antialiasing = true;
  params->subpixel_positioning = true;
  params->autohint = false;
  params->use_bitmaps = false;
  params->allow_subpixel_antialiasing = false;
  params->embolden = false;
  params->hinting = EMACS_SKIA_FONT_HINTING_NORMAL;
  params->subpixel_rendering = EMACS_SKIA_FONT_SUBPIXEL_RENDERING_NONE;
  params->matrix_xx = 1.0;
  params->matrix_xy = 0.0;
  params->matrix_yx = 0.0;
  params->matrix_yy = 1.0;
}

#ifdef HAVE_FONTCONFIG
static emacs_skia_font_hinting_t
emacs_skia_convert_fontconfig_hint_style (int hint_style)
{
  switch (hint_style)
    {
    case FC_HINT_SLIGHT:
      return EMACS_SKIA_FONT_HINTING_SLIGHT;
    case FC_HINT_MEDIUM:
      return EMACS_SKIA_FONT_HINTING_NORMAL;
    case FC_HINT_FULL:
      return EMACS_SKIA_FONT_HINTING_FULL;
    case FC_HINT_NONE:
    default:
      return EMACS_SKIA_FONT_HINTING_NONE;
    }
}

static emacs_skia_font_subpixel_rendering_t
emacs_skia_convert_fontconfig_rgba (int rgba)
{
  switch (rgba)
    {
    case FC_RGBA_RGB:
      return EMACS_SKIA_FONT_SUBPIXEL_RENDERING_RGB;
    case FC_RGBA_BGR:
      return EMACS_SKIA_FONT_SUBPIXEL_RENDERING_BGR;
    case FC_RGBA_VRGB:
      return EMACS_SKIA_FONT_SUBPIXEL_RENDERING_VRGB;
    case FC_RGBA_VBGR:
      return EMACS_SKIA_FONT_SUBPIXEL_RENDERING_VBGR;
    case FC_RGBA_NONE:
    case FC_RGBA_UNKNOWN:
    default:
      return EMACS_SKIA_FONT_SUBPIXEL_RENDERING_NONE;
    }
}

void
emacs_skia_font_render_params_from_fc_pattern (
  FcPattern *pattern, emacs_skia_font_render_params_t *params)
{
  if (!params)
    return;

  emacs_skia_font_render_params_init (params);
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
    params->hinting = emacs_skia_convert_fontconfig_hint_style (int_value);

  if (FcPatternGetBool (pattern, FC_HINTING, 0, &bool_value)
      == FcResultMatch && bool_value == FcFalse)
    params->hinting = EMACS_SKIA_FONT_HINTING_NONE;

  if (FcPatternGetInteger (pattern, FC_RGBA, 0, &int_value)
      == FcResultMatch)
    params->subpixel_rendering
      = emacs_skia_convert_fontconfig_rgba (int_value);
}
#endif

static SkFontHinting
emacs_skia_convert_font_hinting (emacs_skia_font_hinting_t hinting)
{
  switch (hinting)
    {
    case EMACS_SKIA_FONT_HINTING_NONE:
      return SkFontHinting::kNone;
    case EMACS_SKIA_FONT_HINTING_SLIGHT:
      return SkFontHinting::kSlight;
    case EMACS_SKIA_FONT_HINTING_NORMAL:
      return SkFontHinting::kNormal;
    case EMACS_SKIA_FONT_HINTING_FULL:
      return SkFontHinting::kFull;
    }

  return SkFontHinting::kNone;
}

static void
emacs_skia_font_apply_render_params (
  SkFont *font, const emacs_skia_font_render_params_t *params)
{
  emacs_skia_font_render_params_t default_params;

  if (!font)
    return;

  if (!params)
    {
      emacs_skia_font_render_params_init (&default_params);
      params = &default_params;
    }

  if (!params->antialiasing)
    font->setEdging (SkFont::Edging::kAlias);
  else if (params->allow_subpixel_antialiasing
	   && params->subpixel_rendering
	      != EMACS_SKIA_FONT_SUBPIXEL_RENDERING_NONE)
    font->setEdging (SkFont::Edging::kSubpixelAntiAlias);
  else
    font->setEdging (SkFont::Edging::kAntiAlias);

  font->setSubpixel (params->antialiasing
		     && params->subpixel_positioning);
  font->setForceAutoHinting (params->autohint);
  font->setEmbeddedBitmaps (params->use_bitmaps);
  font->setHinting (emacs_skia_convert_font_hinting
		      (params->antialiasing
		       ? params->hinting
		       : EMACS_SKIA_FONT_HINTING_FULL));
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
emacs_skia_typeface_destroy (emacs_skia_typeface_t *typeface)
{
  delete typeface;
}

#ifdef HAVE_FONTCONFIG
emacs_skia_typeface_t *
emacs_skia_typeface_create_from_fc_pattern (FcPattern *pattern)
{
  if (!pattern)
    {
      SKIA_LOG_ERROR ("typeface_create_from_fc_pattern: null pattern");
      return nullptr;
    }

  /* Extract the font file path and index from the pattern */
  FcChar8 *file = nullptr;
  int index = 0;

  if (FcPatternGetString (pattern, FC_FILE, 0, &file) != FcResultMatch
      || !file)
    {
      SKIA_LOG_ERROR ("typeface_create_from_fc_pattern: no file in pattern");
      return nullptr;
    }

  FcPatternGetInteger (pattern, FC_INDEX, 0, &index);

  /* SkTypeface is immutable and size-independent, but creating one
     parses the font file.  Fonts are reopened for every size/weight
     variant (and on text-scale changes), so cache typefaces by
     (file, face index) for the session.  The cache has no
     invalidation: a font file replaced on disk keeps serving the old
     face until the size cap below clears the cache wholesale, which
     also bounds it should a session touch an unusual number of
     faces.  Live emacs_skia_typeface_t objects each hold their own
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
	  SKIA_LOG_ERROR ("typeface_create_from_fc_pattern: no font manager");
	  typeface_cache.erase (key);
	  return nullptr;
	}

      /* Load the typeface from file with the specified face index */
      typeface
	= fontMgr->makeFromFile (reinterpret_cast<const char *> (file),
				 index);
      if (!typeface)
	{
	  SKIA_LOG_ERROR ("typeface_create_from_fc_pattern: "
			  "failed to load '%s' index %d",
			  file, index);
	  typeface_cache.erase (key);
	  return nullptr;
	}
    }

  return new emacs_skia_typeface_t { typeface };
}
#endif

emacs_skia_font_t *
emacs_skia_font_create_with_render_params (
  emacs_skia_typeface_t *typeface, float size,
  const emacs_skia_font_render_params_t *params)
{
  if (!typeface || !typeface->typeface)
    {
      SKIA_LOG_ERROR ("font_create: invalid typeface");
      return nullptr;
    }

  auto font = new emacs_skia_font_t {
    SkFont (typeface->typeface, size), typeface->typeface
  };
  emacs_skia_font_apply_render_params (&font->font, params);
  return font;
}

emacs_skia_font_t *
emacs_skia_font_create (emacs_skia_typeface_t *typeface, float size)
{
  emacs_skia_font_render_params_t params;

  emacs_skia_font_render_params_init (&params);
  return emacs_skia_font_create_with_render_params (typeface, size, &params);
}

void
emacs_skia_font_destroy (emacs_skia_font_t *font)
{
  delete font;
}

void
emacs_skia_font_get_extents (emacs_skia_font_t *font,
			     emacs_skia_font_extents_t *extents)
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
emacs_skia_font_get_glyph_extents (
  emacs_skia_font_t *font, const emacs_skia_glyph_t *glyphs,
  int count, emacs_skia_glyph_extents_t *extents)
{
  if (!font || !glyphs || !extents || count <= 0)
    return;

  emacs_skia_stack_array<SkRect, GLYPH_STACK_BUFFER_SIZE> bounds (count);
  emacs_skia_stack_array<SkScalar, GLYPH_STACK_BUFFER_SIZE> widths (count);

  SkSpan<const SkGlyphID> glyph_span (glyphs, count);
  SkSpan<SkScalar> width_span (widths.get (), count);
  SkSpan<SkRect> bounds_span (bounds.get (), count);

  font->font.getWidthsBounds (glyph_span, width_span, bounds_span,
			      nullptr);

  /* Convert to emacs_skia_glyph_extents_t format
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

emacs_skia_glyph_t
emacs_skia_font_char_to_glyph (emacs_skia_font_t *font,
			       int32_t codepoint)
{
  if (!font)
    {
      return 0;
    }
  return font->font.unicharToGlyph (codepoint);
}

/* ============================================================
   Image
   ============================================================ */

emacs_skia_image_t *
emacs_skia_image_create_from_bgra_pixels (int width, int height,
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

void
emacs_skia_image_destroy (emacs_skia_image_t *image)
{
  delete image;
}

size_t
emacs_skia_image_size_in_bytes (emacs_skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->imageInfo ().computeMinByteSize ();
}

int
emacs_skia_image_width (emacs_skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->width ();
}

int
emacs_skia_image_height (emacs_skia_image_t *image)
{
  if (!image || !image->image)
    return 0;

  return image->image->height ();
}

bool
emacs_skia_image_make_gl_texture (emacs_skia_gl_context_t *ctx,
				  emacs_skia_image_t *image,
				  emacs_skia_backend_texture_t **texture_ref,
				  unsigned int *texture,
				  unsigned int *gl_format)
{
  if (texture_ref)
    *texture_ref = nullptr;
  if (texture)
    *texture = 0;
  if (gl_format)
    *gl_format = 0;

#ifdef SK_GL
  if (!ctx || !ctx->context || ctx->abandoned || !image || !image->image
      || !texture_ref || !texture || !gl_format)
    return false;

  GrBackendTexture backend_texture;
  SkImages::BackendTextureReleaseProc release_proc;
  if (!SkImages::MakeBackendTextureFromImage (ctx->context.get (),
					      image->image, &backend_texture,
					      &release_proc))
    return false;

  GrGLTextureInfo texture_info;
  if (!GrBackendTextures::GetGLTextureInfo (backend_texture, &texture_info)
      || !texture_info.fID || !texture_info.fFormat)
    {
      if (release_proc)
	release_proc (backend_texture);
      else
	ctx->context->deleteBackendTexture (backend_texture);
      return false;
    }

  if (!release_proc)
    {
      ctx->context->deleteBackendTexture (backend_texture);
      return false;
    }

  emacs_skia_backend_texture_t *backend_texture_ref
    = new emacs_skia_backend_texture_t { backend_texture,
					 std::move (release_proc) };
  ctx->context->flushAndSubmit (GrSyncCpu::kNo);
  *texture_ref = backend_texture_ref;
  *texture = texture_info.fID;
  *gl_format = texture_info.fFormat;
  return true;
#else
  (void) ctx;
  (void) image;
  (void) texture_ref;
  return false;
#endif
}

void
emacs_skia_backend_texture_destroy (
  emacs_skia_backend_texture_t *backend_texture, bool release_texture)
{
  if (!backend_texture)
    return;

#ifdef SK_GL
  if (release_texture && backend_texture->release_proc)
    backend_texture->release_proc (backend_texture->texture);
#else
  (void) release_texture;
#endif
  delete backend_texture;
}

static unsigned char *
emacs_skia_image_to_rgba_pixels_with_alpha_type (emacs_skia_image_t *image,
						 int width, int height,
						 SkAlphaType alpha_type,
						 size_t *row_bytes)
{
  if (row_bytes)
    *row_bytes = 0;

  if (!image || !image->image || width <= 0 || height <= 0)
    return nullptr;

  size_t stride = (size_t) width * 4;
  if (stride / 4 != (size_t) width
      || (size_t) height > SIZE_MAX / stride)
    return nullptr;

  SkImageInfo info = SkImageInfo::Make (width, height,
					kRGBA_8888_SkColorType,
					alpha_type);
  unsigned char *pixels
    = static_cast<unsigned char *> (xmalloc (stride * (size_t) height));
  SkPixmap pixmap (info, pixels, stride);
  SkSamplingOptions sampling (SkFilterMode::kLinear);
  if (!image->image->scalePixels (pixmap, sampling))
    {
      xfree (pixels);
      return nullptr;
    }

  if (row_bytes)
    *row_bytes = stride;
  return pixels;
}

unsigned char *
emacs_skia_image_to_rgba_pixels (emacs_skia_image_t *image, int width,
				 int height, size_t *row_bytes)
{
  return emacs_skia_image_to_rgba_pixels_with_alpha_type
    (image, width, height, kUnpremul_SkAlphaType, row_bytes);
}

unsigned char *
emacs_skia_image_to_premultiplied_rgba_pixels (emacs_skia_image_t *image,
					       int width, int height,
					       size_t *row_bytes)
{
  return emacs_skia_image_to_rgba_pixels_with_alpha_type
    (image, width, height, kPremul_SkAlphaType, row_bytes);
}

emacs_skia_image_t *
emacs_skia_image_create_from_bitmap (const unsigned char *data,
				     int width, int height,
				     int stride)
{
  if (!data || width <= 0 || height <= 0)
    return nullptr;

  int min_stride = (width - 1) / 8 + 1;

  /* Calculate stride if not provided.  */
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

  /* Create A8 (alpha-only) image */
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

/* ============================================================
   Path
   ============================================================ */

emacs_skia_path_t *
emacs_skia_path_create (void)
{
  return new emacs_skia_path_t;
}

void
emacs_skia_path_destroy (emacs_skia_path_t *path)
{
  delete path;
}

void
emacs_skia_path_move_to (emacs_skia_path_t *path, float x, float y)
{
  if (path)
    path->builder.moveTo (x, y);
}

void
emacs_skia_path_line_to (emacs_skia_path_t *path, float x, float y)
{
  if (path)
    path->builder.lineTo (x, y);
}

void
emacs_skia_path_arc_to (emacs_skia_path_t *path,
			const emacs_skia_rect_t *oval,
			float start_angle, float sweep_angle,
			bool force_move_to)
{
  if (!path || !oval)
    return;

  path->builder.arcTo (to_sk_rect (oval), start_angle, sweep_angle,
		       force_move_to);
}

void
emacs_skia_path_add_rect (emacs_skia_path_t *path,
			  const emacs_skia_rect_t *rect)
{
  if (path && rect)
    path->builder.addRect (to_sk_rect (rect));
}

/* ============================================================
   Document Export (PDF/SVG)
   ============================================================ */

/* Custom SkWStream that writes to a callback function.  */
class CallbackWStream : public SkWStream
{
public:
  CallbackWStream (emacs_skia_write_fn fn, void *ctx)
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
  emacs_skia_write_fn write_fn_;
  void *ctx_;
  size_t bytes_written_;
};

struct emacs_skia_document
{
#ifdef SK_PDF
  sk_sp<SkDocument> document;
  std::unique_ptr<CallbackWStream> stream;
  SkCanvas *current_page; /* Borrowed from document */
  /* Per-document canvas wrapper for thread safety.  */
  emacs_skia_canvas canvas_wrapper;
#else
  int dummy;
#endif
};

/* Canvas wrapper for SVG that owns its stream.  */
struct emacs_skia_svg_canvas_data
{
  std::unique_ptr<CallbackWStream> stream;
  std::unique_ptr<SkCanvas> canvas;
  /* Per-SVG-canvas wrapper for thread safety.  */
  emacs_skia_canvas canvas_wrapper;
};

#ifdef SK_PDF
emacs_skia_document_t *
emacs_skia_document_create_pdf (emacs_skia_write_fn write_fn,
				void *write_ctx)
{
  if (!write_fn)
    {
      SKIA_LOG_ERROR ("document_create_pdf: write_fn is NULL");
      return nullptr;
    }

  auto stream
    = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkPDF::Metadata metadata;
#ifdef SK_PDF_ALLOW_NO_JPEGS
  metadata.allowNoJpegs = true;
#endif
  /* Could add metadata like title, creator, etc. here.  */

  auto document = SkPDF::MakeDocument (stream.get (), metadata);
  if (!document)
    return nullptr;

  return new emacs_skia_document_t {
    document, std::move (stream), nullptr, { nullptr, nullptr }
  };
}

emacs_skia_canvas_t *
emacs_skia_document_begin_page (emacs_skia_document_t *doc,
				float width, float height)
{
  if (!doc || !doc->document)
    return nullptr;

  /* End any existing page first.  */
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
emacs_skia_document_end_page (emacs_skia_document_t *doc)
{
  if (doc && doc->document && doc->current_page)
    {
      doc->document->endPage ();
      doc->current_page = nullptr;
    }
}

void
emacs_skia_document_close (emacs_skia_document_t *doc)
{
  if (doc)
    {
      if (doc->document)
	{
	  /* End any open page.  */
	  if (doc->current_page)
	    doc->document->endPage ();
	  doc->document->close ();
	}
      delete doc;
    }
}
#else
/* Stub implementations when PDF support is not compiled in.  */
emacs_skia_document_t *
emacs_skia_document_create_pdf (emacs_skia_write_fn write_fn,
				void *write_ctx)
{
  (void) write_fn;
  (void) write_ctx;
  return nullptr;
}

emacs_skia_canvas_t *
emacs_skia_document_begin_page (emacs_skia_document_t *doc,
				float width, float height)
{
  (void) doc;
  (void) width;
  (void) height;
  return nullptr;
}

void
emacs_skia_document_end_page (emacs_skia_document_t *doc)
{
  (void) doc;
}

void
emacs_skia_document_close (emacs_skia_document_t *doc)
{
  (void) doc;
}
#endif

#ifdef SK_SVG
emacs_skia_canvas_t *
emacs_skia_svg_canvas_create (emacs_skia_write_fn write_fn,
			      void *write_ctx, float width,
			      float height)
{
  if (!write_fn)
    {
      SKIA_LOG_ERROR ("svg_canvas_create: write_fn is NULL");
      return nullptr;
    }

  auto stream
    = std::make_unique<CallbackWStream> (write_fn, write_ctx);

  SkRect bounds = SkRect::MakeWH (width, height);
  auto canvas = SkSVGCanvas::Make (bounds, stream.get ());
  if (!canvas)
    return nullptr;

  emacs_skia_svg_canvas_data *data =
    new emacs_skia_svg_canvas_data {
      std::move (stream), std::move (canvas),
      { nullptr, nullptr }
    };
  emacs_skia_canvas_t *wrapper = &data->canvas_wrapper;

  wrapper->canvas = data->canvas.get ();
  wrapper->owner = data;
  return wrapper;
}

void
emacs_skia_svg_canvas_finish (emacs_skia_canvas_t *canvas)
{
  if (!canvas || !canvas->owner)
    return;

  auto *owner = static_cast<emacs_skia_svg_canvas_data *> (canvas->owner);
  canvas->canvas = nullptr;
  canvas->owner = nullptr;
  delete owner;
}
#else
/* Stub implementations when SVG support is not compiled in.  */
emacs_skia_canvas_t *
emacs_skia_svg_canvas_create (emacs_skia_write_fn write_fn,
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
emacs_skia_svg_canvas_finish (emacs_skia_canvas_t *canvas)
{
  (void) canvas;
}
#endif

/* ============================================================
   PNG Export
   ============================================================ */

/* Write surface to PNG using a callback function.
   Returns true on success, false on failure.  */
bool
emacs_skia_surface_write_to_png (emacs_skia_surface_t *surface,
				 emacs_skia_write_fn write_fn,
				 void *write_ctx)
{
  if (!surface || !surface->surface || !write_fn)
    return false;

  /* Create an image snapshot of the surface.  */
  sk_sp<SkImage> image = surface->surface->makeImageSnapshot ();
  if (!image)
    return false;

#ifdef SK_GL
  GrDirectContext *ctx = surface->context ? surface->context.get () : nullptr;
  sk_sp<SkData> data = SkPngEncoder::Encode (ctx, image.get (), {});
#else
  sk_sp<SkData> data = SkPngEncoder::Encode (nullptr, image.get (), {});
#endif
  if (!data)
    return false;

  size_t written = write_fn (write_ctx, data->data (), data->size ());
  return written == data->size ();
}

/* Draw an image with transformation applied.  */
void
emacs_skia_canvas_draw_image_transformed (emacs_skia_canvas_t *canvas,
					  emacs_skia_image_t *image,
					  const double matrix[3][3],
					  float x, float y,
					  bool smooth,
					  emacs_skia_paint_t *paint)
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

  SkSamplingOptions sampling (smooth ? SkFilterMode::kLinear
				     : SkFilterMode::kNearest);

  canvas->canvas->drawImage (image->image.get (), 0, 0, sampling,
			     paint ? &paint->paint : nullptr);
}
