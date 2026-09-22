/* Skia/EGL render engine for the native Wayland backend of GNU Emacs.
   Copyright (C) 2026 Free Software Foundation, Inc.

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

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "lisp.h"
#include "blockinput.h"
#include "frame.h"
#include "dispextern.h"

#include "pwaylterm.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <gbm.h>
#include <xf86drm.h>
#include <drm_fourcc.h>
#include "linux-dmabuf-v1-client-protocol.h"

/* This file implements the renderer side of the seam declared in
   pwaylrender.h: EGL display and context management, the persistent
   render framebuffer each frame draws into, the Skia surfaces bound to
   it, the display-wide GPU resource cache, GL copy/blit machinery, and
   frame export.  The renderer-neutral core (event loop, damage
   tracking, redisplay hooks) lives in pwaylterm.c and pwaylfns.c and calls
   into this file only through pwaylrender.h.  */

/* The format of a window buffer.  The opaque region of the surface
   tells the compositor when its alpha does not matter.  */
#define PWAYL_PRESENT_FOURCC DRM_FORMAT_ARGB8888

struct pwayl_present_buffer
{
  struct frame *frame;
  struct gbm_bo *bo;
  struct wl_buffer *wl_buffer;
  EGLImageKHR image;
  unsigned int fbo, tex;
  int width, height;
  /* The compositor holds it.  */
  bool busy;
};

static void pwayl_draw_cursor_overlay
  (const struct pwayl_present_transaction *);

/* Note that GL state of OUT's display was changed without Skia
   knowing.  Skia rereads it before it draws again.  */
void
pwayl_mark_skia_gl_state_dirty (struct pwayl_frame_output *out)
{
  if (out && out->display_info)
    out->display_info->skia.gl_state_dirty = true;
}

/* Make Skia reread the GL state of OUT's display if that was changed
   without Skia knowing.  */
void
pwayl_skia_sync_gl_state (struct pwayl_frame_output *out)
{
  struct pwayl_skia_display *skia = &out->display_info->skia;

  if (skia->gl_state_dirty)
    {
      skia_gl_context_reset (skia->gl_context);
      skia->gl_state_dirty = false;
    }
}

/* Return a new Skia surface that draws WIDTH x HEIGHT device pixels
   into TARGET on DPYINFO, with an alpha channel if HAS_ALPHA; NULL if
   that fails.  */
static skia_surface_t *
pwayl_create_skia_surface_for_render_target
  (struct pwayl_display_info *dpyinfo,
   const struct pwayl_render_target *target, bool has_alpha,
   int width, int height)
{
  if (!dpyinfo->skia.gl_context || !target->fbo || width <= 0 || height <= 0)
    return NULL;

  return skia_surface_create_gl (dpyinfo->skia.gl_context, width, height,
				 target->fbo, has_alpha);
}

/* Make DPYINFO's surfaceless context current.  Return false if that
   fails.  Skip eglMakeCurrent when it already is, since that call takes
   the driver's lock.  */
static bool
pwayl_make_display_context_current (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->skia.egl_dpy == EGL_NO_DISPLAY
      || dpyinfo->skia.egl_context == EGL_NO_CONTEXT)
    return false;
  if (eglGetCurrentDisplay () == dpyinfo->skia.egl_dpy
      && eglGetCurrentContext () == dpyinfo->skia.egl_context)
    return true;
  return eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE,
			 EGL_NO_SURFACE, dpyinfo->skia.egl_context);
}

/* Clamp a device-pixel render buffer dimension to the GL limit.  An
   oversized compositor configure (e.g. a stale multi-monitor layout)
   must yield a partially rendered frame, not a dead one.  */
static int
pwayl_clamp_render_target_size (struct pwayl_display_info *dpyinfo, int size)
{
  return min (size, dpyinfo->skia.max_render_target_size);
}

/* Attachment sizes grow in steps so live resizes reuse the allocation
   (see tex_width in pwaylrender.h).  */
#define PWAYL_RENDER_TARGET_CAPACITY_STEP 256

static int
pwayl_render_target_capacity (struct pwayl_display_info *dpyinfo, int size)
{
  int capacity = ROUNDUP (size, PWAYL_RENDER_TARGET_CAPACITY_STEP);

  return max (pwayl_clamp_render_target_size (dpyinfo, capacity), 1);
}

/* Delete the GL objects of TARGET.  Must be called with the GL
   context of its display current.  */
static void
pwayl_destroy_render_target (struct pwayl_render_target *target)
{
  if (target->fbo)
    glDeleteFramebuffers (1, &target->fbo);
  if (target->color_tex)
    glDeleteTextures (1, &target->color_tex);
  if (target->stencil_rb)
    glDeleteRenderbuffers (1, &target->stencil_rb);
  target->fbo = target->color_tex = target->stencil_rb = 0;
  target->tex_width = target->tex_height = 0;
}

/* Make TARGET a persistent offscreen framebuffer for Skia to render
   into, WIDTH x HEIGHT device pixels (the attachments are allocated at
   grow-only capacity), with an alpha channel if HAS_ALPHA.  Return
   false on failure.  Must be called with DPYINFO's GL context current,
   and WIDTH/HEIGHT must already be clamped to the render-target
   limit.  */
static bool
pwayl_create_render_target (struct pwayl_display_info *dpyinfo,
			    bool has_alpha, int width, int height,
			    struct pwayl_render_target *target)
{
  GLenum format = has_alpha ? GL_RGBA : GL_RGB;
  int capacity_width = pwayl_render_target_capacity (dpyinfo, width);
  int capacity_height = pwayl_render_target_capacity (dpyinfo, height);

  glGenTextures (1, &target->color_tex);
  glBindTexture (GL_TEXTURE_2D, target->color_tex);
  glTexImage2D (GL_TEXTURE_2D, 0, has_alpha ? GL_RGBA8 : GL_RGB8,
		capacity_width, capacity_height,
		0, format, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

  /* Skia clip masks need a stencil buffer (see GL_SURFACE_STENCIL_BITS in
     skia_support.cc); a packed depth/stencil renderbuffer is the portable
     way to provide 8 stencil bits.  */
  glGenRenderbuffers (1, &target->stencil_rb);
  glBindRenderbuffer (GL_RENDERBUFFER, target->stencil_rb);
  glRenderbufferStorage (GL_RENDERBUFFER, GL_DEPTH24_STENCIL8,
			 capacity_width, capacity_height);

  glGenFramebuffers (1, &target->fbo);
  glBindFramebuffer (GL_FRAMEBUFFER, target->fbo);
  glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			  GL_TEXTURE_2D, target->color_tex, 0);
  glFramebufferRenderbuffer (GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
			     GL_RENDERBUFFER, target->stencil_rb);

  if (glCheckFramebufferStatus (GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
      pwayl_destroy_render_target (target);
      return false;
    }
  target->tex_width = capacity_width;
  target->tex_height = capacity_height;
  return true;
}

/* Give F's render target an alpha channel, or drop it, to match what F
   now needs.  Return false if the new target could not be made; the old
   one is then kept.  */
bool
pwayl_update_frame_buffer_alpha (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo;
  struct pwayl_render_target old, target;
  bool new_has_alpha;
  skia_surface_t *old_surface, *new_surface;

  if (!out || !out->skia.render.fbo)
    return true;

  new_has_alpha = pwayl_frame_needs_buffer_alpha_p (f);
  if (out->render_has_alpha == new_has_alpha)
    return true;

  dpyinfo = out->display_info;
  if (!pwayl_make_display_context_current (dpyinfo))
    return false;
  pwayl_mark_skia_gl_state_dirty (out);

  if (!pwayl_create_render_target (dpyinfo, new_has_alpha, out->render_width,
				   out->render_height, &target))
    return false;

  new_surface
    = pwayl_create_skia_surface_for_render_target (dpyinfo, &target,
						   new_has_alpha,
						   out->render_width,
						   out->render_height);
  if (!new_surface)
    {
      pwayl_destroy_render_target (&target);
      return false;
    }

  old = out->skia.render;
  old_surface = out->skia.surface;
  out->skia.render = target;
  out->render_has_alpha = new_has_alpha;
  out->skia.surface = new_surface;
  out->skia.canvas = skia_surface_get_canvas (new_surface);
  skia_gl_context_reset (dpyinfo->skia.gl_context);
  pwayl_invalidate_presented_state (out);
  pwayl_update_surface_regions (out);

  if (old_surface)
    skia_surface_destroy (old_surface);
  pwayl_destroy_render_target (&old);

  SET_FRAME_GARBAGED (f);
  pwayl_note_full_damage (f);
  return true;
}

static void
pwayl_clear_gl_errors (void)
{
  while (glGetError () != GL_NO_ERROR)
    ;
}

static bool
pwayl_gl_error_p (void)
{
  return glGetError () != GL_NO_ERROR;
}

#define PWAYL_GPU_RESOURCE_CACHE_DEFAULT_MAX_BYTES (64u * 1024u * 1024u)
#define PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE 1021

struct pwayl_gpu_resource_cache
{
  struct pwayl_gpu_resource_cache_entry *head;
  struct pwayl_gpu_resource_cache_entry *tail;
  struct pwayl_gpu_resource_cache_entry
    *buckets[PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE];
  size_t bytes;
  size_t max_bytes;
};

static void
pwayl_gpu_resource_cache_link_bucket
  (struct pwayl_gpu_resource_cache *cache,
   struct pwayl_gpu_resource_cache_entry *entry)
{
  ptrdiff_t bucket = entry->key % PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE;

  entry->hash_next = cache->buckets[bucket];
  cache->buckets[bucket] = entry;
}

static void
pwayl_gpu_resource_cache_unlink_bucket
  (struct pwayl_gpu_resource_cache *cache,
   struct pwayl_gpu_resource_cache_entry *entry)
{
  ptrdiff_t bucket = entry->key % PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE;
  struct pwayl_gpu_resource_cache_entry **slot = &cache->buckets[bucket];

  while (*slot && *slot != entry)
    slot = &(*slot)->hash_next;

  if (*slot)
    {
      *slot = entry->hash_next;
      entry->hash_next = NULL;
    }
}

static void
pwayl_gpu_resource_cache_unlink (struct pwayl_gpu_resource_cache *cache,
				 struct pwayl_gpu_resource_cache_entry *entry)
{
  if (entry->prev)
    entry->prev->next = entry->next;
  else
    cache->head = entry->next;

  if (entry->next)
    entry->next->prev = entry->prev;
  else
    cache->tail = entry->prev;

  entry->prev = entry->next = NULL;
}

static void
pwayl_gpu_resource_cache_link_head
  (struct pwayl_gpu_resource_cache *cache,
   struct pwayl_gpu_resource_cache_entry *entry)
{
  entry->prev = NULL;
  entry->next = cache->head;
  if (cache->head)
    cache->head->prev = entry;
  else
    cache->tail = entry;
  cache->head = entry;
}

static void
pwayl_gpu_resource_cache_touch (struct pwayl_gpu_resource_cache *cache,
				struct pwayl_gpu_resource_cache_entry *entry)
{
  if (cache->head == entry)
    return;
  pwayl_gpu_resource_cache_unlink (cache, entry);
  pwayl_gpu_resource_cache_link_head (cache, entry);
}

static void
pwayl_gpu_resource_cache_free_entry
  (struct pwayl_gpu_resource_cache_entry *entry)
{
  if (entry->gpu_image)
    skia_image_destroy (entry->gpu_image);
  xfree (entry);
}

static void
pwayl_gpu_resource_cache_remove (struct pwayl_gpu_resource_cache *cache,
				 struct pwayl_gpu_resource_cache_entry *entry)
{
  pwayl_gpu_resource_cache_unlink_bucket (cache, entry);
  pwayl_gpu_resource_cache_unlink (cache, entry);
  eassert (cache->bytes >= entry->bytes);
  cache->bytes -= entry->bytes;
  pwayl_gpu_resource_cache_free_entry (entry);
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_find (struct pwayl_gpu_resource_cache *cache,
			       uintmax_t key)
{
  ptrdiff_t bucket = key % PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE;

  for (struct pwayl_gpu_resource_cache_entry *entry = cache->buckets[bucket];
       entry; entry = entry->hash_next)
    if (entry->key == key)
      {
	pwayl_gpu_resource_cache_touch (cache, entry);
	return entry;
      }
  return NULL;
}

static void
pwayl_gpu_resource_cache_trim (struct pwayl_gpu_resource_cache *cache)
{
  while (cache->tail && cache->bytes > cache->max_bytes)
    pwayl_gpu_resource_cache_remove (cache, cache->tail);
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_insert (struct pwayl_gpu_resource_cache *cache,
				 uintmax_t key, skia_image_t *gpu_image,
				 int width, int height, size_t bytes)
{
  struct pwayl_gpu_resource_cache_entry *entry;

  if (bytes > cache->max_bytes)
    {
      if (gpu_image)
	skia_image_destroy (gpu_image);
      return NULL;
    }

  entry = pwayl_gpu_resource_cache_find (cache, key);
  if (entry)
    pwayl_gpu_resource_cache_remove (cache, entry);

  entry = xzalloc (sizeof *entry);
  entry->key = key;
  entry->gpu_image = gpu_image;
  entry->width = width;
  entry->height = height;
  entry->bytes = bytes;

  pwayl_gpu_resource_cache_link_head (cache, entry);
  pwayl_gpu_resource_cache_link_bucket (cache, entry);
  cache->bytes += bytes;
  pwayl_gpu_resource_cache_trim (cache);
  return entry;
}

static void
pwayl_gpu_resource_cache_remove_key (struct pwayl_gpu_resource_cache *cache,
				     uintmax_t key)
{
  struct pwayl_gpu_resource_cache_entry *entry
    = pwayl_gpu_resource_cache_find (cache, key);

  if (entry)
    pwayl_gpu_resource_cache_remove (cache, entry);
}

static void
pwayl_gpu_resource_cache_clear (struct pwayl_gpu_resource_cache *cache)
{
  while (cache->head)
    pwayl_gpu_resource_cache_remove (cache, cache->head);
}

static void
pwayl_display_gpu_resource_cache_init (struct pwayl_display_info *dpyinfo)
{
  struct pwayl_gpu_resource_cache *cache;

  if (dpyinfo->skia.gpu_resource_cache)
    return;

  cache = xzalloc (sizeof *cache);
  cache->max_bytes = PWAYL_GPU_RESOURCE_CACHE_DEFAULT_MAX_BYTES;
  dpyinfo->skia.gpu_resource_cache = cache;
}

/* Destroy the cache and the display's Skia context.  */
static void
pwayl_display_gpu_resource_cache_destroy (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->skia.gpu_resource_cache && !dpyinfo->skia.gl_context)
    return;

  if (!pwayl_make_display_context_current (dpyinfo)
      && dpyinfo->skia.gl_context)
    skia_gl_context_abandon (dpyinfo->skia.gl_context);
  pwayl_gpu_resource_cache_clear (dpyinfo->skia.gpu_resource_cache);
  if (dpyinfo->skia.gl_context)
    {
      skia_gl_context_destroy (dpyinfo->skia.gl_context);
      dpyinfo->skia.gl_context = NULL;
    }

  xfree (dpyinfo->skia.gpu_resource_cache);
  dpyinfo->skia.gpu_resource_cache = NULL;
}

/* Whether pwayl_skia_export_frame_to_canvas is redrawing a frame into a
   CPU-backed export canvas.  GPU-cached textures cannot be drawn there
   (no, or the wrong, EGL context is current), so the image texture
   lookups below bail out and the drawing code takes the raster path.  */
static bool pwayl_skia_export_in_progress;

static void
pwayl_display_gpu_resource_cache_forget_image
  (struct pwayl_display_info *dpyinfo, struct image *image)
{
  if (!dpyinfo->skia.gpu_resource_cache
      || !pwayl_make_display_context_current (dpyinfo))
    return;

  pwayl_gpu_resource_cache_remove_key (dpyinfo->skia.gpu_resource_cache,
				       image->skia_resource_key);
}

/* Return the cache entry that holds IMG's pixels as a texture on F's
   display, uploading them if they are not there or IMG's canvas was
   refreshed.  Return NULL if IMG has to be drawn from its raster
   image.  */
struct pwayl_gpu_resource_cache_entry *
pwayl_display_gpu_resource_cache_image_texture (struct frame *f,
						struct image *img)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_gpu_resource_cache_entry *entry;
  skia_image_t *source;
  skia_image_t *gpu_image;
  uint32_t *canvas_pixels;
  size_t bytes;
  uintmax_t key;
  int source_width;
  int source_height;
  bool mipmapped;

  if (!img->skia_data
      || pwayl_skia_export_in_progress
      || !dpyinfo->skia.gl_context)
    return NULL;

  cache = dpyinfo->skia.gpu_resource_cache;
  if (!cache)
    return NULL;

  source = (skia_image_t *) img->skia_data;
  source_width = skia_image_width (source);
  source_height = skia_image_height (source);
  if (source_width <= 0 || source_height <= 0)
    return NULL;

  canvas_pixels = image_canvas_data (img);
  key = img->skia_resource_key;
  entry = pwayl_gpu_resource_cache_find (cache, key);
  if (entry && (!canvas_pixels || entry->refresh == img->refresh))
    return entry;

  /* Mipmaps only pay off for an image shown smaller than it is.  */
  mipmapped = img->width < source_width || img->height < source_height;
  if ((size_t) source_height > SIZE_MAX / (size_t) source_width / 4)
    return NULL;
  bytes = (size_t) source_width * (size_t) source_height * 4;
  if (mipmapped)
    bytes += bytes / 3;
  if (bytes > cache->max_bytes)
    return NULL;

  if (!pwayl_make_display_context_current (dpyinfo))
    return NULL;

  pwayl_clear_gl_errors ();
  if (entry)
    {
      /* The canvas was refreshed: write its pixels to the texture.  */
      if (skia_image_write_gpu_pixels (entry->gpu_image, canvas_pixels)
	  && !pwayl_gl_error_p ())
	{
	  entry->refresh = img->refresh;
	  return entry;
	}
      pwayl_gpu_resource_cache_remove (cache, entry);
      entry = NULL;
      pwayl_clear_gl_errors ();
    }

  gpu_image = (canvas_pixels
	       ? skia_image_make_gpu_writable (dpyinfo->skia.gl_context,
					       source_width, source_height,
					       canvas_pixels, mipmapped)
	       : skia_image_make_gpu (dpyinfo->skia.gl_context, source,
				      mipmapped));
  if (!gpu_image)
    return NULL;

  if (pwayl_gl_error_p ())
    {
      skia_image_destroy (gpu_image);
      return NULL;
    }

  entry = pwayl_gpu_resource_cache_insert (cache, key, gpu_image,
					   source_width, source_height, bytes);
  if (entry)
    entry->refresh = img->refresh;
  return entry;
}

/* How far an element of an image transform may be from an exact
   value and still count as it.  */
#define PWAYL_TRANSFORM_EPSILON 1e-9

/* Return true if MATRIX is the identity, so that an untransformed
   image can take the fast path.  */
bool
pwayl_skia_transform_identity_p (const double matrix[3][3])
{
  for (int row = 0; row < 3; row++)
    for (int col = 0; col < 3; col++)
      if (fabs (matrix[row][col] - (row == col)) > PWAYL_TRANSFORM_EPSILON)
	return false;

  return true;
}

/* Whether MATRIX only scales, by positive factors.  */
bool
pwayl_skia_transform_simple_scale_p (const double matrix[3][3])
{
  return (matrix[0][0] > 0.0
	  && matrix[1][1] > 0.0
	  && fabs (matrix[0][1]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[0][2]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[1][0]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[1][2]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[2][0]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[2][1]) <= PWAYL_TRANSFORM_EPSILON
	  && fabs (matrix[2][2] - 1.0) <= PWAYL_TRANSFORM_EPSILON);
}

/* Drop the texture cached for IMG on F's display, if any.  */
void
pwayl_clear_image_resources (struct frame *f, struct image *img)
{
  if (img && img->skia_data)
    pwayl_display_gpu_resource_cache_forget_image (FRAME_DISPLAY_INFO (f),
						   img);
}

static void
pwayl_destroy_copy_scratch (struct pwayl_frame_output *out)
{
  if (out->skia.copy_fbo)
    glDeleteFramebuffers (1, &out->skia.copy_fbo);
  if (out->skia.copy_tex)
    glDeleteTextures (1, &out->skia.copy_tex);
  out->skia.copy_fbo = out->skia.copy_tex = 0;
  out->skia.copy_tex_width = out->skia.copy_tex_height = 0;
}

struct pwayl_fbo_bindings
{
  GLint read;
  GLint draw;
};

static void
pwayl_save_fbo_bindings (struct pwayl_fbo_bindings *saved)
{
  glGetIntegerv (GL_READ_FRAMEBUFFER_BINDING, &saved->read);
  glGetIntegerv (GL_DRAW_FRAMEBUFFER_BINDING, &saved->draw);
}

static void
pwayl_restore_fbo_bindings (struct pwayl_frame_output *out,
			    const struct pwayl_fbo_bindings *saved)
{
  glBindFramebuffer (GL_READ_FRAMEBUFFER, saved->read);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, saved->draw);
  pwayl_mark_skia_gl_state_dirty (out);
}

/* Note that Skia may draw on OUT again, so that the next
   pwayl_copy_surface_area flushes its drawing first.  */
void
pwayl_invalidate_copy_flush (struct pwayl_frame_output *out)
{
  if (out)
    out->skia.copy_flushed = false;
}

/* Make OUT's scratch framebuffer for copies hold at least WIDTH x
   HEIGHT device pixels.  Return false if that fails.  */
static bool
pwayl_ensure_copy_scratch_framebuffer (struct pwayl_frame_output *out,
				       int width, int height)
{
  GLint old_texture;
  struct pwayl_fbo_bindings saved_fbo;
  int alloc_width, alloc_height;
  bool ok = false;

  if (width <= 0 || height <= 0)
    return false;

  if (out->skia.copy_fbo && out->skia.copy_tex
      && width <= out->skia.copy_tex_width
      && height <= out->skia.copy_tex_height)
    return true;

  glGetIntegerv (GL_TEXTURE_BINDING_2D, &old_texture);
  pwayl_save_fbo_bindings (&saved_fbo);

  if (!out->skia.copy_fbo)
    glGenFramebuffers (1, &out->skia.copy_fbo);
  if (!out->skia.copy_tex)
    {
      glGenTextures (1, &out->skia.copy_tex);
      out->skia.copy_tex_width = 0;
      out->skia.copy_tex_height = 0;
    }

  alloc_width = max (width, out->skia.copy_tex_width);
  alloc_height = max (height, out->skia.copy_tex_height);

  if (alloc_width != out->skia.copy_tex_width
      || alloc_height != out->skia.copy_tex_height)
    {
      glBindTexture (GL_TEXTURE_2D, out->skia.copy_tex);
      pwayl_clear_gl_errors ();
      glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA8, alloc_width, alloc_height,
		    0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      if (pwayl_gl_error_p ())
	{
	  out->skia.copy_tex_width = 0;
	  out->skia.copy_tex_height = 0;
	  goto done;
	}

      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      out->skia.copy_tex_width = alloc_width;
      out->skia.copy_tex_height = alloc_height;
    }

  glBindFramebuffer (GL_FRAMEBUFFER, out->skia.copy_fbo);
  glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			  GL_TEXTURE_2D, out->skia.copy_tex, 0);

  if (glCheckFramebufferStatus (GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    goto done;

  ok = true;

 done:
  glBindTexture (GL_TEXTURE_2D, old_texture);
  pwayl_restore_fbo_bindings (out, &saved_fbo);
  return ok;
}

static void
pwayl_destroy_alpha_blit (struct pwayl_skia_display *skia)
{
  if (skia->alpha_blit_vbo)
    glDeleteBuffers (1, &skia->alpha_blit_vbo);
  if (skia->alpha_blit_vao)
    glDeleteVertexArrays (1, &skia->alpha_blit_vao);
  if (skia->alpha_blit_program)
    glDeleteProgram (skia->alpha_blit_program);
  skia->alpha_blit_program = skia->alpha_blit_vao
    = skia->alpha_blit_vbo = 0;
}

static unsigned int
pwayl_compile_shader (GLenum type, const char *source)
{
  unsigned int shader = glCreateShader (type);
  GLint ok = GL_FALSE;

  glShaderSource (shader, 1, &source, NULL);
  glCompileShader (shader);
  glGetShaderiv (shader, GL_COMPILE_STATUS, &ok);
  if (!ok)
    {
      glDeleteShader (shader);
      return 0;
    }
  return shader;
}

static bool
pwayl_ensure_alpha_blit (struct pwayl_skia_display *skia)
{
  static char const vertex_source[]
    = "#version 150\n"
      "in vec2 a_position;\n"
      "in vec2 a_texcoord;\n"
      "out vec2 v_texcoord;\n"
      "void main() {\n"
      "  v_texcoord = a_texcoord;\n"
      "  gl_Position = vec4(a_position, 0.0, 1.0);\n"
      "}\n";
  /* u_tex_scale maps quad texcoords to the used sub-rectangle of the
     color texture: the attachment is allocated at grow-only capacity
     and the frame contents occupy only its lower-left render-sized
     region.  */
  static char const fragment_source[]
    = "#version 150\n"
      "uniform sampler2D u_texture;\n"
      "uniform float u_alpha;\n"
      "uniform vec2 u_tex_scale;\n"
      "in vec2 v_texcoord;\n"
      "out vec4 out_color;\n"
      "void main() {\n"
      "  vec4 color = texture(u_texture, v_texcoord * u_tex_scale);\n"
      "  out_color = vec4(color.rgb * u_alpha, color.a * u_alpha);\n"
      "}\n";
  /* The texture rows run bottom up, the window buffer's top down.  */
  static const GLfloat vertices[] = {
    -1.0f, -1.0f, 0.0f, 1.0f,
     1.0f, -1.0f, 1.0f, 1.0f,
    -1.0f,  1.0f, 0.0f, 0.0f,
     1.0f,  1.0f, 1.0f, 0.0f,
  };
  unsigned int vertex_shader, fragment_shader, program;
  GLint ok = GL_FALSE;

  if (skia->alpha_blit_program)
    return true;

  vertex_shader = pwayl_compile_shader (GL_VERTEX_SHADER, vertex_source);
  fragment_shader = pwayl_compile_shader (GL_FRAGMENT_SHADER, fragment_source);
  if (!vertex_shader || !fragment_shader)
    {
      if (vertex_shader)
	glDeleteShader (vertex_shader);
      if (fragment_shader)
	glDeleteShader (fragment_shader);
      return false;
    }

  program = glCreateProgram ();
  glAttachShader (program, vertex_shader);
  glAttachShader (program, fragment_shader);
  glLinkProgram (program);
  glDeleteShader (vertex_shader);
  glDeleteShader (fragment_shader);

  glGetProgramiv (program, GL_LINK_STATUS, &ok);
  if (!ok)
    {
      glDeleteProgram (program);
      return false;
    }

  glGenVertexArrays (1, &skia->alpha_blit_vao);
  glBindVertexArray (skia->alpha_blit_vao);
  glGenBuffers (1, &skia->alpha_blit_vbo);
  glBindBuffer (GL_ARRAY_BUFFER, skia->alpha_blit_vbo);
  glBufferData (GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);

  GLint position = glGetAttribLocation (program, "a_position");
  GLint texcoord = glGetAttribLocation (program, "a_texcoord");
  if (position < 0 || texcoord < 0)
    {
      pwayl_destroy_alpha_blit (skia);
      glDeleteProgram (program);
      return false;
    }
  glEnableVertexAttribArray (position);
  glVertexAttribPointer (position, 2, GL_FLOAT, GL_FALSE,
			 4 * sizeof (GLfloat), (void *) 0);
  glEnableVertexAttribArray (texcoord);
  glVertexAttribPointer (texcoord, 2, GL_FLOAT, GL_FALSE,
			 4 * sizeof (GLfloat),
			 (void *) (2 * sizeof (GLfloat)));
  glBindVertexArray (0);
  glBindBuffer (GL_ARRAY_BUFFER, 0);

  skia->alpha_blit_u_alpha = glGetUniformLocation (program, "u_alpha");
  skia->alpha_blit_u_tex_scale
    = glGetUniformLocation (program, "u_tex_scale");
  /* The sampler always reads texture unit 0.  */
  glUseProgram (program);
  glUniform1i (glGetUniformLocation (program, "u_texture"), 0);
  glUseProgram (0);

  skia->alpha_blit_program = program;
  return true;
}

/* Draw F's render target, scaled by the opacity ALPHA, to the window
   buffer being drawn.  Return false if the shader cannot be built.  */
static bool
pwayl_alpha_blit_framebuffer (struct frame *f, double alpha)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_skia_display *skia = &out->display_info->skia;

  if (!pwayl_ensure_alpha_blit (skia))
    return false;

  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.present_buffer->fbo);
  glViewport (0, 0, out->render_width, out->render_height);
  glDisable (GL_SCISSOR_TEST);
  glDisable (GL_BLEND);
  glDisable (GL_DEPTH_TEST);
  glDisable (GL_STENCIL_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  glUseProgram (skia->alpha_blit_program);
  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, out->skia.render.color_tex);
  /* A sampler object which Skia left bound overrides the texture's
     filters.  */
  if (epoxy_gl_version () >= 33
      || epoxy_has_gl_extension ("GL_ARB_sampler_objects"))
    glBindSampler (0, 0);
  glUniform1f (skia->alpha_blit_u_alpha, (float) alpha);
  glUniform2f (skia->alpha_blit_u_tex_scale,
	       (float) out->render_width / out->skia.render.tex_width,
	       (float) out->render_height / out->skia.render.tex_height);
  glBindVertexArray (skia->alpha_blit_vao);
  glDrawArrays (GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray (0);
  glUseProgram (0);
  return true;
}


/* Window buffers: dmabufs a frame allocates and hands to the compositor.
   The EGL Wayland platform would leave that to the driver, and NVIDIA
   does it inside EGL calls that block on the compositor.  */

/* Free BUFFER.  If the compositor still holds it, its storage lives on
   until the compositor lets go of it too.  */
static void
pwayl_free_present_buffer (struct pwayl_present_buffer *buffer)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (buffer->frame);

  if (buffer->wl_buffer)
    wl_buffer_destroy (buffer->wl_buffer);
  if (pwayl_make_display_context_current (dpyinfo))
    {
      glDeleteFramebuffers (1, &buffer->fbo);
      glDeleteTextures (1, &buffer->tex);
    }
  if (buffer->image != EGL_NO_IMAGE_KHR)
    eglDestroyImageKHR (dpyinfo->skia.egl_dpy, buffer->image);
  if (buffer->bo)
    gbm_bo_destroy (buffer->bo);
  xfree (buffer);
}

static void
pwayl_present_buffer_release (void *data, struct wl_buffer *wl_buffer)
{
  struct pwayl_present_buffer *buffer = data;

  buffer->busy = false;
  /* A present that found every buffer busy was deferred until now.  */
  pwayl_present_pending_frame (buffer->frame);
}

static const struct wl_buffer_listener pwayl_present_buffer_listener = {
  pwayl_present_buffer_release,
};

/* The most planes of a window buffer that are used.  */
enum { PWAYL_DMABUF_MAX_PLANES = 4 };

static struct pwayl_present_buffer *
pwayl_create_present_buffer (struct frame *f, int width, int height)
{
  static const EGLint plane_attribs[PWAYL_DMABUF_MAX_PLANES][5] = {
    { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT,
      EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
      EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT },
    { EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
      EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
      EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT },
    { EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT,
      EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
      EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT },
    { EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
      EGL_DMA_BUF_PLANE3_PITCH_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
      EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT },
  };
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_present_modifiers *mods = &dpyinfo->skia.present_modifiers;
  struct pwayl_present_buffer *buffer = xzalloc (sizeof *buffer);
  struct zwp_linux_buffer_params_v1 *params;
  struct pwayl_fbo_bindings saved;
  EGLint attribs[6 + (PWAYL_DMABUF_MAX_PLANES
		      * 2 * countof (plane_attribs[0])) + 1];
  int fds[PWAYL_DMABUF_MAX_PLANES];
  int n = 0, planes;
  uint64_t modifier;

  buffer->frame = f;
  buffer->image = EGL_NO_IMAGE_KHR;
  buffer->width = width;
  buffer->height = height;

  /* A modifier the compositor did not offer is a protocol error.  A
     compositor that only takes implicit ones gets the driver's choice.  */
  if (mods->n)
    buffer->bo
      = gbm_bo_create_with_modifiers2 (dpyinfo->skia.gbm, width, height,
				       PWAYL_PRESENT_FOURCC, mods->modifiers,
				       mods->n, GBM_BO_USE_RENDERING);
  else if (mods->implicit)
    buffer->bo = gbm_bo_create (dpyinfo->skia.gbm, width, height,
				PWAYL_PRESENT_FOURCC, GBM_BO_USE_RENDERING);
  if (!buffer->bo)
    goto fail;

  modifier = (mods->n
	      ? gbm_bo_get_modifier (buffer->bo) : DRM_FORMAT_MOD_INVALID);
  planes = min (gbm_bo_get_plane_count (buffer->bo), PWAYL_DMABUF_MAX_PLANES);
  params = zwp_linux_dmabuf_v1_create_params (dpyinfo->linux_dmabuf);
  attribs[n++] = EGL_WIDTH;
  attribs[n++] = width;
  attribs[n++] = EGL_HEIGHT;
  attribs[n++] = height;
  attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[n++] = PWAYL_PRESENT_FOURCC;
  for (int i = 0; i < planes; ++i)
    {
      uint32_t offset = gbm_bo_get_offset (buffer->bo, i);
      uint32_t stride = gbm_bo_get_stride_for_plane (buffer->bo, i);

      fds[i] = gbm_bo_get_fd_for_plane (buffer->bo, i);
      if (fds[i] < 0)
	{
	  planes = i;
	  break;
	}
      zwp_linux_buffer_params_v1_add (params, fds[i], i, offset, stride,
				      modifier >> 32, modifier & 0xffffffff);
      attribs[n++] = plane_attribs[i][0];
      attribs[n++] = fds[i];
      attribs[n++] = plane_attribs[i][1];
      attribs[n++] = offset;
      attribs[n++] = plane_attribs[i][2];
      attribs[n++] = stride;
      if (modifier != DRM_FORMAT_MOD_INVALID)
	{
	  attribs[n++] = plane_attribs[i][3];
	  attribs[n++] = modifier & 0xffffffff;
	  attribs[n++] = plane_attribs[i][4];
	  attribs[n++] = modifier >> 32;
	}
    }
  attribs[n] = EGL_NONE;

  /* PLANES is short of the buffer's when a plane had no descriptor.  */
  if (planes == gbm_bo_get_plane_count (buffer->bo))
    {
      buffer->wl_buffer
	= zwp_linux_buffer_params_v1_create_immed (params, width, height,
						   PWAYL_PRESENT_FOURCC, 0);
      wl_buffer_add_listener (buffer->wl_buffer,
			      &pwayl_present_buffer_listener, buffer);
      buffer->image = eglCreateImageKHR (dpyinfo->skia.egl_dpy,
					 EGL_NO_CONTEXT,
					 EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    }
  zwp_linux_buffer_params_v1_destroy (params);
  for (int i = 0; i < planes; ++i)
    emacs_close (fds[i]);
  if (buffer->image == EGL_NO_IMAGE_KHR)
    goto fail;

  pwayl_save_fbo_bindings (&saved);
  glGenTextures (1, &buffer->tex);
  glBindTexture (GL_TEXTURE_2D, buffer->tex);
  glEGLImageTargetTexture2DOES (GL_TEXTURE_2D, buffer->image);
  glGenFramebuffers (1, &buffer->fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, buffer->fbo);
  glFramebufferTexture2D (GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			  GL_TEXTURE_2D, buffer->tex, 0);
  bool complete = (glCheckFramebufferStatus (GL_DRAW_FRAMEBUFFER)
		   == GL_FRAMEBUFFER_COMPLETE);
  pwayl_restore_fbo_bindings (FRAME_PWAYL_OUTPUT (f), &saved);
  if (complete)
    return buffer;

 fail:
  pwayl_free_present_buffer (buffer);
  return NULL;
}

/* Free the window buffers of OUT.  */
void
pwayl_render_drop_present_buffers (struct pwayl_frame_output *out)
{
  for (int i = 0; i < PWAYL_PRESENT_BUFFERS; ++i)
    if (out->skia.present_buffers[i])
      {
	pwayl_free_present_buffer (out->skia.present_buffers[i]);
	out->skia.present_buffers[i] = NULL;
      }
  out->skia.present_buffer = NULL;
}

/* A window buffer of F's size the compositor does not hold, or NULL.  */
static struct pwayl_present_buffer *
pwayl_acquire_present_buffer (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_present_buffer **buffers = out->skia.present_buffers;

  for (int i = 0; i < PWAYL_PRESENT_BUFFERS; ++i)
    if (buffers[i] && (buffers[i]->width != out->render_width
		       || buffers[i]->height != out->render_height))
      {
	pwayl_render_drop_present_buffers (out);
	break;
      }

  for (int i = 0; i < PWAYL_PRESENT_BUFFERS; ++i)
    if (buffers[i] && !buffers[i]->busy)
      return buffers[i];

  for (int i = 0; i < PWAYL_PRESENT_BUFFERS; ++i)
    if (!buffers[i])
      return buffers[i] = pwayl_create_present_buffer (f, out->render_width,
						       out->render_height);
  /* The compositor holds them all, the next release presents.  */
  return NULL;
}

/* Copy OUT's render target to the window buffer being drawn.  */
static void
pwayl_blit_render_target (struct pwayl_frame_output *out)
{
  /* The window buffer's first row is its top one, GL's is the bottom.  */
  glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render.fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.present_buffer->fbo);
  glBlitFramebuffer (0, 0, out->render_width, out->render_height,
		     0, out->render_height, out->render_width, 0,
		     GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

/* Draw TX's frame into a window buffer.  Return false when the
   compositor holds them all.  */
bool
pwayl_present_transaction_draw_buffer (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  if (!pwayl_make_display_context_current (out->display_info))
    return false;

  /* A present that only moves the cursor overlay drew nothing.  Skia
     flushes before a new window buffer rebinds its texture.  */
  if (!pwayl_damage_region_empty_p (&out->damage))
    skia_surface_flush (out->skia.surface);

  out->skia.present_buffer = pwayl_acquire_present_buffer (tx->frame);
  if (!out->skia.present_buffer)
    return false;

  /* Skia leaves the scissor test on with its last clip box, which a blit
     honors on the destination.  */
  glDisable (GL_SCISSOR_TEST);
  bool blended = (tx->alpha < 1.0
		  && pwayl_alpha_blit_framebuffer (tx->frame, tx->alpha));
  if (!blended)
    pwayl_blit_render_target (out);

  pwayl_draw_cursor_overlay (tx);
  return true;
}

/* Hand the drawn window buffer to the compositor.  */
void
pwayl_present_transaction_commit_buffer (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;
  struct pwayl_present_buffer *buffer = out->skia.present_buffer;
  const struct pwayl_damage_region *damage = &tx->surface_damage;

  /* The compositor reads the buffer once the queued drawing has run.  */
  glFlush ();
  wl_surface_attach (out->surface, buffer->wl_buffer, 0, 0);
  if (damage->full)
    wl_surface_damage_buffer (out->surface, 0, 0, INT32_MAX, INT32_MAX);
  else
    for (int i = 0; i < damage->nrects; ++i)
      wl_surface_damage_buffer (out->surface, damage->rects[i].x,
				damage->rects[i].y, damage->rects[i].width,
				damage->rects[i].height);
  wl_surface_commit (out->surface);

  buffer->busy = true;
}

/* Make F's GL context current and ready for Skia drawing.  Return
   false if F has no Skia surface or the context cannot be made
   current.  */
bool
pwayl_skia_make_current (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->skia.surface || !out->skia.canvas)
    return false;

  if (!pwayl_make_display_context_current (out->display_info))
    return false;

  pwayl_skia_sync_gl_state (out);
  return true;
}

/* Set the GL clear color to COLOR at opacity ALPHA, premultiplied as
   the pixels of the render target and the window buffers are.  */
static void
pwayl_gl_set_clear_color (unsigned long color, float alpha)
{
  glClearColor (RED_FROM_ULONG (color) / 255.0f * alpha,
		GREEN_FROM_ULONG (color) / 255.0f * alpha,
		BLUE_FROM_ULONG (color) / 255.0f * alpha, alpha);
}

/* Fill with the GL clear color the part of the device pixel rectangle
   X, Y, WIDTH, HEIGHT that lies inside OUT's cursor overlay clip.  */
static void
pwayl_fill_cursor_overlay_rect (struct pwayl_frame_output *out,
				int x, int y, int width, int height)
{
  struct pwayl_damage_rect rect;
  XRectangle part = { x, y, width, height }, r;

  if (!pwayl_intersect_rects (&part, &out->cursor_overlay.clip, &r)
      || !pwayl_damage_rect_clip (out, &rect, r.x, r.y, r.width, r.height))
    return;

  glScissor (rect.x, rect.y, rect.width, rect.height);
  glClear (GL_COLOR_BUFFER_BIT);
}

/* Draw the cursor overlay of TX's frame onto the window buffer being
   drawn.  */
static void
pwayl_draw_cursor_overlay (const struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  if (!out->cursor_overlay.visible)
    return;

  int x = out->cursor_overlay.rect.x;
  int y = out->cursor_overlay.rect.y;
  int width = out->cursor_overlay.rect.width;
  int height = out->cursor_overlay.rect.height;

  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.present_buffer->fbo);
  glDisable (GL_BLEND);
  glDisable (GL_DEPTH_TEST);
  glDisable (GL_STENCIL_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glEnable (GL_SCISSOR_TEST);
  pwayl_gl_set_clear_color (out->cursor_overlay.color, tx->alpha);

  switch (out->cursor_overlay.type)
    {
    case HOLLOW_BOX_CURSOR:
      pwayl_fill_cursor_overlay_rect (out, x, y, width, 1);
      if (height > 1)
	pwayl_fill_cursor_overlay_rect (out, x, y + height - 1, width, 1);
      pwayl_fill_cursor_overlay_rect (out, x, y, 1, height);
      if (width > 1)
	pwayl_fill_cursor_overlay_rect (out, x + width - 1, y, 1, height);
      break;

    case BAR_CURSOR:
    case HBAR_CURSOR:
      pwayl_fill_cursor_overlay_rect (out, x, y, width, height);
      break;

    default:
      break;
    }

  glDisable (GL_SCISSOR_TEST);
}

/* Fill SRC_RECT and DST_RECT for copying WIDTH x HEIGHT device pixels
   from SRC to DST within OUT's render target; false when either lies
   outside it.  */
static bool
pwayl_copy_rects (struct pwayl_frame_output *out, int src_x, int src_y,
		  int dst_x, int dst_y, int width, int height,
		  struct pwayl_damage_rect *src_rect,
		  struct pwayl_damage_rect *dst_rect)
{
  if (width <= 0 || height <= 0
      || src_x < 0 || src_y < 0 || dst_x < 0 || dst_y < 0
      || src_x + width > out->render_width
      || src_y + height > out->render_height
      || dst_x + width > out->render_width
      || dst_y + height > out->render_height)
    return false;

  *src_rect = (struct pwayl_damage_rect) { .valid = true, .x = src_x,
					   .y = src_y, .width = width,
					   .height = height };
  *dst_rect = (struct pwayl_damage_rect) { .valid = true, .x = dst_x,
					   .y = dst_y, .width = width,
					   .height = height };
  return true;
}

/* GL rows count from the bottom.  Return the GL row of the bottom edge
   of the HEIGHT rows that start at device row Y of OUT's render
   target.  */
static int
pwayl_gl_row (struct pwayl_frame_output *out, int y, int height)
{
  return out->render_height - y - height;
}

/* Copy WIDTH x HEIGHT device pixels of F's contents from SRC_X, SRC_Y
   to DST_X, DST_Y in its persistent render target.  The pixels go
   through a scratch framebuffer, so the two areas may overlap.  Return
   false if the pixels could not be moved; the caller then redraws.  */
bool
pwayl_copy_surface_area (struct frame *f, int src_x, int src_y,
			 int dst_x, int dst_y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_fbo_bindings saved_fbo;
  struct pwayl_damage_rect src_rect, dst_rect;
  int src_gl_y, dst_gl_y;
  bool ok;

  if (!out || !out->skia.surface || !out->skia.render.fbo
      || !pwayl_copy_rects (out, src_x, src_y, dst_x, dst_y, width, height,
			    &src_rect, &dst_rect))
    return false;

  if (!out->skia.copy_flushed)
    {
      if (!pwayl_skia_make_current (f))
	return false;

      /* Commit pending Skia draws before touching the render target
	 directly.  A window update pays this once for all scroll
	 copies that happen before normal Skia drawing resumes.  */
      skia_surface_flush (out->skia.surface);
      out->skia.copy_flushed = true;
    }

  if (!pwayl_ensure_copy_scratch_framebuffer (out, src_rect.width,
					      src_rect.height))
    return false;

  pwayl_save_fbo_bindings (&saved_fbo);

  /* Skia may leave GL scissor enabled for its last canvas clip; raw
     framebuffer blits must copy the whole requested rectangle.  The FBO
     restore below marks Skia GL state dirty, so the next Skia draw will
     reset context state.  */
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDisable (GL_SCISSOR_TEST);

  src_gl_y = pwayl_gl_row (out, src_rect.y, src_rect.height);
  dst_gl_y = pwayl_gl_row (out, dst_rect.y, dst_rect.height);
  pwayl_clear_gl_errors ();
  glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render.fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.copy_fbo);
  glBlitFramebuffer (src_rect.x, src_gl_y,
		     src_rect.x + src_rect.width, src_gl_y + src_rect.height,
		     0, 0, src_rect.width, src_rect.height,
		     GL_COLOR_BUFFER_BIT, GL_NEAREST);
  ok = !pwayl_gl_error_p ();
  if (ok)
    {
      glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.copy_fbo);
      glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.render.fbo);
      glBlitFramebuffer (0, 0, src_rect.width, src_rect.height,
			 dst_rect.x, dst_gl_y,
			 dst_rect.x + dst_rect.width,
			 dst_gl_y + dst_rect.height,
			 GL_COLOR_BUFFER_BIT, GL_NEAREST);
      ok = !pwayl_gl_error_p ();
    }

  pwayl_restore_fbo_bindings (out, &saved_fbo);
  if (ok)
    pwayl_note_device_damage_rect (f, &dst_rect);
  return ok;
}

/* Read F's rendered pixels in the device rectangle RECT into PIXELS,
   premultiplied BGRA rows of STRIDE bytes; false if F's surface cannot
   be read.  */
bool
pwayl_read_frame_pixels (struct frame *f, const struct pwayl_damage_rect *rect,
			 void *pixels, ptrdiff_t stride)
{
  if (!pwayl_skia_make_current (f))
    return false;
  return skia_surface_read_pixels (FRAME_PWAYL_OUTPUT (f)->skia.surface,
				   rect->x, rect->y, rect->width,
				   rect->height, pixels, stride);
}

static void
pwayl_clear_resize_target (struct frame *f, unsigned int fbo)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  unsigned long bg = FRAME_BACKGROUND_PIXEL (f);
  float alpha = out->render_has_alpha ? (float) f->alpha_background : 1.0f;

  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, fbo);
  pwayl_gl_set_clear_color (bg, alpha);
  glClear (GL_COLOR_BUFFER_BIT);
}

/* Clear F's render target and copy to it the top left part of OLD,
   OLD_WIDTH x OLD_HEIGHT device pixels, that fits.  */
static void
pwayl_preserve_resize_contents (struct frame *f,
				const struct pwayl_render_target *old,
				int old_width, int old_height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_fbo_bindings saved_fbo;
  unsigned int new_fbo = out->skia.render.fbo;
  int copy_width = min (old_width, out->render_width);
  int copy_height = min (old_height, out->render_height);
  bool copy = old->fbo && copy_width > 0 && copy_height > 0;
  unsigned int src_fbo = old->fbo;
  int src_y = old_height - copy_height;

  pwayl_save_fbo_bindings (&saved_fbo);
  glDisable (GL_SCISSOR_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  /* When both framebuffers share the color attachment (grow-only
     resize), a direct blit would be a same-texture feedback loop;
     stage the preserved region through the copy scratch texture
     before clearing.  */
  if (copy && old->color_tex == out->skia.render.color_tex)
    {
      if (pwayl_ensure_copy_scratch_framebuffer (out, copy_width,
						 copy_height))
	{
	  glBindFramebuffer (GL_READ_FRAMEBUFFER, old->fbo);
	  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.copy_fbo);
	  glBlitFramebuffer (0, src_y, copy_width, old_height,
			     0, 0, copy_width, copy_height,
			     GL_COLOR_BUFFER_BIT, GL_NEAREST);
	  src_fbo = out->skia.copy_fbo;
	  src_y = 0;
	}
      else
	copy = false;
    }

  pwayl_clear_resize_target (f, new_fbo);

  if (copy)
    {
      glBindFramebuffer (GL_READ_FRAMEBUFFER, src_fbo);
      glBindFramebuffer (GL_DRAW_FRAMEBUFFER, new_fbo);
      glBlitFramebuffer (0, src_y, copy_width, src_y + copy_height,
			 0, out->render_height - copy_height,
			 copy_width, out->render_height,
			 GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

  pwayl_restore_fbo_bindings (out, &saved_fbo);
}

/* Resize the persistent framebuffer and Skia surface of F to WIDTH x
   HEIGHT device pixels.  No-op if already that size.  */
bool
pwayl_resize_surface (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo;
  skia_surface_t *new_surface;

  if (!out->skia.surface || width <= 0 || height <= 0)
    return false;

  dpyinfo = out->display_info;
  width = pwayl_clamp_render_target_size (dpyinfo, width);
  height = pwayl_clamp_render_target_size (dpyinfo, height);

  if (width == out->render_width && height == out->render_height)
    return true;

  if (!pwayl_make_display_context_current (dpyinfo))
    return false;
  pwayl_mark_skia_gl_state_dirty (out);

  /* Build the new framebuffer and Skia surface before deleting the old
     ones, so the new FBO gets a fresh id: Skia caches a render target
     per FBO id.  */
  struct pwayl_render_target old = out->skia.render, target;
  skia_surface_t *old_surface = out->skia.surface;
  int old_width = out->render_width;
  int old_height = out->render_height;
  bool new_has_alpha = pwayl_frame_needs_buffer_alpha_p (f);

  /* Grow-only fast path: when the new size still fits the allocated
     attachments (and the format is unchanged), reuse them and recreate
     only the FBO container -- under a fresh id, for the Skia reason
     above -- instead of reallocating the large texture/renderbuffer on
     every live-resize step.  */
  bool reuse = (old.fbo && old.color_tex && old.stencil_rb
		&& out->render_has_alpha == new_has_alpha
		&& width <= old.tex_width
		&& height <= old.tex_height);

  if (reuse)
    {
      target = old;
      glGenFramebuffers (1, &target.fbo);
      glBindFramebuffer (GL_FRAMEBUFFER, target.fbo);
      glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			      GL_TEXTURE_2D, target.color_tex, 0);
      glFramebufferRenderbuffer (GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
				 GL_RENDERBUFFER, target.stencil_rb);
      if (glCheckFramebufferStatus (GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
	  glDeleteFramebuffers (1, &target.fbo);
	  reuse = false;
	}
    }

  if (!reuse
      && !pwayl_create_render_target (dpyinfo, new_has_alpha, width, height,
				      &target))
    return false;

  new_surface
    = pwayl_create_skia_surface_for_render_target (dpyinfo, &target,
						   new_has_alpha,
						   width, height);
  if (!new_surface)
    {
      if (reuse)
	glDeleteFramebuffers (1, &target.fbo);
      else
	pwayl_destroy_render_target (&target);
      return false;
    }
  out->skia.render = target;
  out->render_has_alpha = new_has_alpha;
  out->skia.surface = new_surface;
  out->skia.canvas = skia_surface_get_canvas (new_surface);
  out->render_width = width;
  out->render_height = height;
  pwayl_preserve_resize_contents (f, &old, old_width, old_height);
  pwayl_note_full_damage (f);
  out->cursor_overlay.visible = false;
  pwayl_invalidate_presented_state (out);
  /* Destroying the old surface draws with Skia, after the blits above
     changed the GL state behind its back.  */
  skia_gl_context_reset (dpyinfo->skia.gl_context);

  /* Now it is safe to release the old objects (in the reuse case only
     the old FBO container; the attachments live on).  */
  if (old_surface)
    skia_surface_destroy (old_surface);
  if (reuse)
    glDeleteFramebuffers (1, &old.fbo);
  else
    pwayl_destroy_render_target (&old);
  /* Deleting a bound framebuffer unbinds it without Skia knowing.  */
  skia_gl_context_reset (dpyinfo->skia.gl_context);
  return true;
}

/* Create F's persistent render framebuffer, Skia surface and paint,
   WIDTH x HEIGHT device pixels.  Return false if that fails.  */
bool
pwayl_render_create_frame_target (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  if (dpyinfo->skia.egl_context == EGL_NO_CONTEXT)
    return false;

  out->render_has_alpha = pwayl_frame_needs_buffer_alpha_p (f);
  pwayl_update_surface_regions (out);
  if (!pwayl_make_display_context_current (dpyinfo))
    return false;
  pwayl_mark_skia_gl_state_dirty (out);

  if (!dpyinfo->skia.gl_context)
    dpyinfo->skia.gl_context = skia_gl_context_create_native ();
  if (!dpyinfo->skia.gl_context)
    return false;

  /* A frame with a canvas always has a paint.  */
  if (!out->skia.paint)
    out->skia.paint = skia_paint_create ();
  if (!out->skia.paint)
    return false;

  width = pwayl_clamp_render_target_size (dpyinfo, width);
  height = pwayl_clamp_render_target_size (dpyinfo, height);

  /* Render into a persistent framebuffer, which pwayl_present_frame
     blits to a window buffer.  */
  out->render_width = width;
  out->render_height = height;
  if (!pwayl_create_render_target (dpyinfo, out->render_has_alpha, width,
				   height, &out->skia.render))
    return false;

  out->skia.surface
    = pwayl_create_skia_surface_for_render_target (dpyinfo, &out->skia.render,
						   out->render_has_alpha,
						   width, height);
  if (!out->skia.surface)
    return false;
  out->skia.canvas = skia_surface_get_canvas (out->skia.surface);
  return true;
}

/* Destroy F's Skia surface, persistent render framebuffer and window
   buffers.  The surface goes first: flushing it needs the framebuffer.
   The EGL and Skia contexts are the display's and live on.  */
void
pwayl_render_destroy_frame_target (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  bool have_current = pwayl_make_display_context_current (dpyinfo);

  if (out->skia.surface)
    {
      if (have_current)
	skia_surface_flush (out->skia.surface);
      skia_surface_destroy (out->skia.surface);
    }
  /* The canvas is owned by the surface just destroyed.  */
  out->skia.surface = NULL;
  out->skia.canvas = NULL;
  if (have_current)
    {
      pwayl_destroy_copy_scratch (out);
      pwayl_destroy_render_target (&out->skia.render);
    }
  if (out->skia.paint)
    skia_paint_destroy (out->skia.paint);
  out->skia.paint = NULL;

  pwayl_render_drop_present_buffers (out);
}

enum { PWAYL_SKIA_EXPORT_INITIAL_CAPACITY = 65536 };

struct pwayl_skia_export_accumulator
{
  unsigned char *buf;
  size_t size;
  size_t cap;
  bool oom;
};

/* Skia write callback: accumulate into a bare-realloc buffer, never a Lisp
   allocator (a memory_full longjmp would skip Skia's C++ destructors).  */
static size_t
pwayl_skia_accumulate_data (void *ctx, const void *data, size_t size)
{
  struct pwayl_skia_export_accumulator *acc = ctx;

  if (acc->oom || size == 0)
    return 0;
  if (size > acc->cap - acc->size)
    {
      size_t need;
      size_t new_cap = (acc->cap ? acc->cap
			: PWAYL_SKIA_EXPORT_INITIAL_CAPACITY);

      if (ckd_add (&need, acc->size, size))
	goto fail;
      while (new_cap < need)
	{
	  if (new_cap > SIZE_MAX / 2)
	    {
	      new_cap = need;
	      break;
	    }
	  new_cap *= 2;
	}

      unsigned char *new_buf = realloc (acc->buf, new_cap);
      if (!new_buf)
	goto fail;
      acc->buf = new_buf;
      acc->cap = new_cap;
    }
  memcpy (acc->buf + acc->size, data, size);
  acc->size += size;
  return size;

 fail:
  acc->oom = true;
  return 0;
}

static void
pwayl_skia_free_export_accumulator (void *ctx)
{
  struct pwayl_skia_export_accumulator *acc = ctx;
  free (acc->buf);
  acc->buf = NULL;
}

static void
pwayl_skia_document_close_unwind (void *doc)
{
  skia_document_close (doc);
}

static void
pwayl_skia_svg_canvas_finish_unwind (void *canvas)
{
  skia_svg_canvas_finish (canvas);
}

static void
pwayl_skia_surface_destroy_unwind (void *surface)
{
  skia_surface_destroy (surface);
}

struct pwayl_skia_export_canvas_state
{
  struct frame *f;
  skia_canvas_t *saved_canvas;
  bool saved_export_in_progress;
  bool saved_gl_state_dirty;
  struct pwayl_damage_region saved_damage;
  struct pwayl_cursor_overlay saved_cursor_overlay;
};

static void
pwayl_skia_restore_export_canvas (void *arg)
{
  struct pwayl_skia_export_canvas_state *state = arg;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (state->f);

  out->skia.canvas = state->saved_canvas;
  pwayl_skia_export_in_progress = state->saved_export_in_progress;
  out->display_info->skia.gl_state_dirty = state->saved_gl_state_dirty;
  out->damage = state->saved_damage;
  out->cursor_overlay = state->saved_cursor_overlay;
}

static void
pwayl_skia_export_frame_to_canvas (struct frame *f,
				   skia_canvas_t *canvas, int width,
				   int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_skia_export_canvas_state state
    = { .f = f,
	.saved_canvas = out->skia.canvas,
	.saved_export_in_progress = pwayl_skia_export_in_progress,
	.saved_gl_state_dirty = out->display_info->skia.gl_state_dirty,
	.saved_damage = out->damage,
	.saved_cursor_overlay = out->cursor_overlay };
  specpdl_ref count = SPECPDL_INDEX ();

  record_unwind_protect_ptr (pwayl_skia_restore_export_canvas, &state);
  out->skia.canvas = canvas;
  pwayl_skia_export_in_progress = true;
  out->display_info->skia.gl_state_dirty = false;
  skia_canvas_clear (canvas, SKIA_COLOR_RGB (255, 255, 255));
  expose_frame (f, 0, 0, width, height);
  unbind_to (count, Qnil);
}

/* Draw FRAMES, a non-empty list of live frames, as a document of TYPE:
   nil or `pdf', `svg' or `png'.  Return it as a unibyte string.  */
Lisp_Object
pwayl_skia_export_frames (Lisp_Object frames, Lisp_Object type)
{
  struct frame *f;
  int width, height;
  struct pwayl_skia_export_accumulator acc = { .buf = NULL };
  bool is_pdf = NILP (type) || EQ (type, Qpdf);
  bool is_svg = EQ (type, Qsvg);
  bool is_png = EQ (type, Qpng);
  specpdl_ref count = SPECPDL_INDEX ();
  Lisp_Object result;

  record_unwind_protect_ptr (pwayl_skia_free_export_accumulator, &acc);

  if (!is_pdf && !is_svg && !is_png)
    error ("Skia export supports pdf, svg, and png types");
  if (is_pdf && !skia_has_pdf_support ())
    error ("Skia PDF export is not available in this build");
  if (is_svg && !skia_has_svg_support ())
    error ("Skia SVG export is not available in this build");
  if ((is_svg || is_png) && !NILP (XCDR (frames)))
    error ("SVG and PNG export cannot handle multiple frames");

  redisplay_preserve_echo_area (31);

  f = XFRAME (XCAR (frames));
  frames = XCDR (frames);
  width = FRAME_PIXEL_WIDTH (f);
  height = FRAME_PIXEL_HEIGHT (f);

  block_input ();

  if (is_pdf)
    {
      specpdl_ref doc_count;
      skia_document_t *doc
	= skia_document_create_pdf (pwayl_skia_accumulate_data, &acc);
      if (!doc)
	error ("Failed to create PDF document");

      doc_count = SPECPDL_INDEX ();
      record_unwind_protect_ptr (pwayl_skia_document_close_unwind, doc);

      while (true)
	{
	  skia_canvas_t *canvas
	    = skia_document_begin_page (doc, width, height);
	  if (!canvas)
	    error ("Failed to begin PDF page");

	  pwayl_skia_export_frame_to_canvas (f, canvas, width, height);
	  skia_document_end_page (doc);

	  if (NILP (frames))
	    break;

	  f = XFRAME (XCAR (frames));
	  frames = XCDR (frames);
	  width = FRAME_PIXEL_WIDTH (f);
	  height = FRAME_PIXEL_HEIGHT (f);

	  unblock_input ();
	  maybe_quit ();
	  block_input ();
	}

      unbind_to (doc_count, Qnil);
    }
  else if (is_svg)
    {
      specpdl_ref canvas_count;
      skia_canvas_t *canvas
	= skia_svg_canvas_create (pwayl_skia_accumulate_data,
				  &acc, width, height);
      if (!canvas)
	error ("Failed to create SVG canvas");

      canvas_count = SPECPDL_INDEX ();
      record_unwind_protect_ptr (pwayl_skia_svg_canvas_finish_unwind, canvas);
      pwayl_skia_export_frame_to_canvas (f, canvas, width, height);
      unbind_to (canvas_count, Qnil);
    }
  else if (is_png)
    {
      specpdl_ref surface_count;
      skia_surface_t *surface
	= skia_surface_create_raster (width, height);
      if (!surface)
	error ("Failed to create PNG surface");

      surface_count = SPECPDL_INDEX ();
      record_unwind_protect_ptr (pwayl_skia_surface_destroy_unwind, surface);

      skia_canvas_t *canvas = skia_surface_get_canvas (surface);
      if (!canvas)
	error ("Failed to get PNG canvas");

      pwayl_skia_export_frame_to_canvas (f, canvas, width, height);
      skia_surface_flush (surface);
      if (!skia_surface_write_to_png (surface,
				      pwayl_skia_accumulate_data, &acc))
	error ("Failed to encode PNG");

      unbind_to (surface_count, Qnil);
    }

  unblock_input ();

  if (acc.oom)
    memory_full (SIZE_MAX);
  result = make_unibyte_string ((const char *) acc.buf, acc.size);
  return unbind_to (count, result);
}

/* What the compositor's dmabuf feedback says about window buffers.  */
struct pwayl_dmabuf_feedback
{
  struct { uint32_t format, pad; uint64_t modifier; } *table;
  size_t table_size;
  dev_t main_device;
  /* The tranche being read: its device, and its modifiers of the
     window buffer format.  */
  dev_t tranche_device;
  struct pwayl_present_modifiers tranche;
  struct pwayl_display_info *dpyinfo;
  bool done;
};

/* Whether A and B are nodes of one DRM device.  */
static bool
pwayl_same_drm_device (dev_t a, dev_t b)
{
  drmDevice *device_a, *device_b;
  bool same = a == b;

  if (!same && drmGetDeviceFromDevId (a, 0, &device_a) == 0)
    {
      if (drmGetDeviceFromDevId (b, 0, &device_b) == 0)
	{
	  same = drmDevicesEqual (device_a, device_b);
	  drmFreeDevice (&device_b);
	}
      drmFreeDevice (&device_a);
    }
  return same;
}

static void
pwayl_add_modifier (struct pwayl_present_modifiers *mods, uint64_t modifier)
{
  for (int i = 0; i < mods->n; ++i)
    if (mods->modifiers[i] == modifier)
      return;
  mods->modifiers = xrealloc (mods->modifiers,
			      (mods->n + 1) * sizeof *mods->modifiers);
  mods->modifiers[mods->n++] = modifier;
}

static void
pwayl_dmabuf_feedback_done
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback)
{
  ((struct pwayl_dmabuf_feedback *) data)->done = true;
}

static void
pwayl_dmabuf_feedback_format_table
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback,
   int32_t fd, uint32_t size)
{
  struct pwayl_dmabuf_feedback *fb = data;
  void *table = mmap (NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);

  emacs_close (fd);
  if (table == MAP_FAILED)
    return;
  if (fb->table)
    munmap (fb->table, fb->table_size);
  fb->table = table;
  fb->table_size = size;
}

static void
pwayl_dmabuf_feedback_main_device
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback,
   struct wl_array *device)
{
  struct pwayl_dmabuf_feedback *fb = data;

  if (device->size == sizeof (dev_t))
    memcpy (&fb->main_device, device->data, sizeof (dev_t));
}

static void
pwayl_dmabuf_feedback_tranche_target_device
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback,
   struct wl_array *device)
{
  struct pwayl_dmabuf_feedback *fb = data;

  if (device->size == sizeof (dev_t))
    memcpy (&fb->tranche_device, device->data, sizeof (dev_t));
}

static void
pwayl_dmabuf_feedback_tranche_formats
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback,
   struct wl_array *indices)
{
  struct pwayl_dmabuf_feedback *fb = data;
  uint16_t *index;

  if (!fb->table)
    return;
  wl_array_for_each (index, indices)
    if ((*index + 1) * sizeof *fb->table <= fb->table_size
	&& fb->table[*index].format == PWAYL_PRESENT_FOURCC)
      pwayl_add_modifier (&fb->tranche, fb->table[*index].modifier);
}

/* Keep the tranche when its buffers are for the device frames draw on.  */
static void
pwayl_dmabuf_feedback_tranche_done
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback)
{
  struct pwayl_dmabuf_feedback *fb = data;
  bool keep = pwayl_same_drm_device (fb->tranche_device, fb->main_device);

  for (int i = 0; keep && i < fb->tranche.n; ++i)
    pwayl_add_modifier (&fb->dpyinfo->skia.present_modifiers,
			fb->tranche.modifiers[i]);
  fb->tranche.n = 0;
}

static void
pwayl_dmabuf_feedback_tranche_flags
  (void *data, struct zwp_linux_dmabuf_feedback_v1 *feedback,
   uint32_t flags)
{
}

static const struct zwp_linux_dmabuf_feedback_v1_listener
pwayl_dmabuf_feedback_listener = {
  pwayl_dmabuf_feedback_done,
  pwayl_dmabuf_feedback_format_table,
  pwayl_dmabuf_feedback_main_device,
  pwayl_dmabuf_feedback_tranche_done,
  pwayl_dmabuf_feedback_tranche_target_device,
  pwayl_dmabuf_feedback_tranche_formats,
  pwayl_dmabuf_feedback_tranche_flags,
};

/* Open the device the compositor wants window buffers on, and keep the
   modifiers it takes for them.  */
static bool
pwayl_open_present_device (struct pwayl_display_info *dpyinfo)
{
  struct pwayl_dmabuf_feedback fb = { .dpyinfo = dpyinfo };
  struct wl_event_queue *queue = wl_display_create_queue (dpyinfo->display);
  struct zwp_linux_dmabuf_v1 *dmabuf
    = wl_proxy_create_wrapper (dpyinfo->linux_dmabuf);
  struct zwp_linux_dmabuf_feedback_v1 *feedback;
  drmDevice *device;
  int fd = -1;

  /* A queue of its own keeps the roundtrip from dispatching the events
     of a display that is not set up yet.  */
  wl_proxy_set_queue ((struct wl_proxy *) dmabuf, queue);
  feedback = zwp_linux_dmabuf_v1_get_default_feedback (dmabuf);
  wl_proxy_wrapper_destroy (dmabuf);
  zwp_linux_dmabuf_feedback_v1_add_listener (feedback,
					     &pwayl_dmabuf_feedback_listener,
					     &fb);
  /* The compositor answers the request with the whole feedback.  */
  wl_display_roundtrip_queue (dpyinfo->display, queue);
  zwp_linux_dmabuf_feedback_v1_destroy (feedback);
  wl_event_queue_destroy (queue);
  if (fb.table)
    munmap (fb.table, fb.table_size);
  xfree (fb.tranche.modifiers);

  if (fb.done && drmGetDeviceFromDevId (fb.main_device, 0, &device) == 0)
    {
      int type = (device->available_nodes & (1 << DRM_NODE_RENDER)
		  ? DRM_NODE_RENDER : DRM_NODE_PRIMARY);

      fd = emacs_open (device->nodes[type], O_RDWR, 0);
      drmFreeDevice (&device);
    }
  if (fd >= 0)
    {
      dpyinfo->skia.gbm = gbm_create_device (fd);
      if (!dpyinfo->skia.gbm)
	emacs_close (fd);
    }
  return dpyinfo->skia.gbm != NULL;
}

/* Drop the window buffer modifiers the GL context cannot draw to, and
   note the implicit one, which stands for the driver's choice.  */
static void
pwayl_filter_present_modifiers (struct pwayl_display_info *dpyinfo)
{
  const char *extension = "EGL_EXT_image_dma_buf_import_modifiers";
  bool can_query = epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
					    extension);
  struct pwayl_present_modifiers *mods = &dpyinfo->skia.present_modifiers;
  /* The most modifiers of the window buffer format asked of the
     driver.  */
  enum { MAX_DRAWABLE_MODIFIERS = 256 };
  EGLuint64KHR drawable[MAX_DRAWABLE_MODIFIERS];
  EGLBoolean external_only[MAX_DRAWABLE_MODIFIERS];
  EGLint count = 0;
  int n = 0;

  if (!can_query
      || !eglQueryDmaBufModifiersEXT (dpyinfo->skia.egl_dpy,
				      PWAYL_PRESENT_FOURCC,
				      countof (drawable),
				      drawable, external_only, &count))
    count = 0;
  for (int i = 0; i < mods->n; ++i)
    {
      if (mods->modifiers[i] == DRM_FORMAT_MOD_INVALID)
	mods->implicit = true;
      for (int j = 0; j < count; ++j)
	if (drawable[j] == mods->modifiers[i] && !external_only[j])
	  {
	    mods->modifiers[n++] = mods->modifiers[i];
	    break;
	  }
    }
  mods->n = n;
}

static void
pwayl_close_present_device (struct pwayl_display_info *dpyinfo)
{
  xfree (dpyinfo->skia.present_modifiers.modifiers);
  memset (&dpyinfo->skia.present_modifiers, 0,
	  sizeof dpyinfo->skia.present_modifiers);
  if (dpyinfo->skia.gbm)
    {
      /* The device does not own its descriptor.  */
      int fd = gbm_device_get_fd (dpyinfo->skia.gbm);

      gbm_device_destroy (dpyinfo->skia.gbm);
      emacs_close (fd);
    }
  dpyinfo->skia.gbm = NULL;
}

/* Set up EGL for DPYINFO.  Return NULL, or why it cannot be done.  */
const char *
pwayl_init_egl (struct pwayl_display_info *dpyinfo)
{
  const char *failure
    = "Failed to initialize EGL on the device of the Wayland compositor";
  GLint max_texture = 0, max_renderbuffer = 0;

  /* The display is the device's: the EGL platform of the Wayland
     connection would own the window buffers.  */
  if (!pwayl_open_present_device (dpyinfo))
    {
      failure = "Cannot open the DRM device of the Wayland compositor";
      goto fail;
    }
  if (!epoxy_has_egl_extension (EGL_NO_DISPLAY, "EGL_EXT_platform_base")
      || !epoxy_has_egl_extension (EGL_NO_DISPLAY, "EGL_KHR_platform_gbm"))
    {
      failure = "EGL lacks the GBM platform";
      goto fail;
    }
  dpyinfo->skia.egl_dpy
    = eglGetPlatformDisplayEXT (EGL_PLATFORM_GBM_KHR, dpyinfo->skia.gbm,
				NULL);
  if (dpyinfo->skia.egl_dpy == EGL_NO_DISPLAY
      || !eglInitialize (dpyinfo->skia.egl_dpy, NULL, NULL)
      || !eglBindAPI (EGL_OPENGL_API))
    goto fail;
  /* Frames draw without a surface, into buffers imported as images.  */
  if (!epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
				"EGL_KHR_no_config_context")
      || !epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
				   "EGL_KHR_surfaceless_context")
      || !epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
				   "EGL_KHR_image_base")
      || !epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
				   "EGL_EXT_image_dma_buf_import"))
    {
      failure = ("EGL lacks configless or surfaceless contexts,"
		 " or dmabuf import");
      goto fail;
    }
  dpyinfo->skia.egl_context
    = eglCreateContext (dpyinfo->skia.egl_dpy, EGL_NO_CONFIG_KHR,
			EGL_NO_CONTEXT, NULL);
  if (dpyinfo->skia.egl_context == EGL_NO_CONTEXT)
    goto fail;
  /* Epoxy resolves extension calls against the current display, and
     aborts on one the display lacks.  */
  if (!pwayl_make_display_context_current (dpyinfo))
    goto fail;
  if (!epoxy_has_gl_extension ("GL_OES_EGL_image"))
    {
      failure = "OpenGL lacks GL_OES_EGL_image";
      goto fail;
    }
  glGetIntegerv (GL_MAX_TEXTURE_SIZE, &max_texture);
  glGetIntegerv (GL_MAX_RENDERBUFFER_SIZE, &max_renderbuffer);
  dpyinfo->skia.max_render_target_size = min (max_texture, max_renderbuffer);
  if (dpyinfo->skia.max_render_target_size <= 0)
    {
      failure = "OpenGL gives no size limit for render targets";
      goto fail;
    }
  pwayl_filter_present_modifiers (dpyinfo);
  if (!dpyinfo->skia.present_modifiers.n
      && !dpyinfo->skia.present_modifiers.implicit)
    {
      failure = "Wayland compositor and driver share no window buffer format";
      goto fail;
    }
  pwayl_display_gpu_resource_cache_init (dpyinfo);
  return NULL;

 fail:
  pwayl_render_release_display (dpyinfo);
  return failure;
}

/* Release DPYINFO's EGL display, context, GPU resource cache and
   device.  */
void
pwayl_render_release_display (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->skia.egl_dpy != EGL_NO_DISPLAY)
    {
      if (pwayl_make_display_context_current (dpyinfo))
	pwayl_destroy_alpha_blit (&dpyinfo->skia);
      pwayl_display_gpu_resource_cache_destroy (dpyinfo);
      if (eglGetCurrentDisplay () == dpyinfo->skia.egl_dpy)
	eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE,
			EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (dpyinfo->skia.egl_context != EGL_NO_CONTEXT)
	{
	  eglDestroyContext (dpyinfo->skia.egl_dpy,
			     dpyinfo->skia.egl_context);
	  dpyinfo->skia.egl_context = EGL_NO_CONTEXT;
	}
      eglTerminate (dpyinfo->skia.egl_dpy);
      dpyinfo->skia.egl_dpy = EGL_NO_DISPLAY;
    }
  pwayl_close_present_device (dpyinfo);
}
