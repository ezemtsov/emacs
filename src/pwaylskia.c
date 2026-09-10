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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "lisp.h"
#include "blockinput.h"
#include "frame.h"
#include "dispextern.h"
#include "window.h"
#include "coding.h"

#include "pwaylterm.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <wayland-egl.h>

/* This file implements the renderer side of the seam declared in
   pwaylrender.h: EGL display/context/window management, the persistent
   render framebuffer each frame draws into, the Skia surfaces bound to
   it, the display-wide GPU resource cache, GL copy/blit machinery, and
   frame export.  The renderer-neutral core (event loop, damage
   tracking, redisplay hooks) lives in pwaylterm.c and pwaylfns.c and calls
   into this file only through pwaylrender.h.  */

static void pwayl_destroy_render_target (struct pwayl_frame_output *);
static void pwayl_draw_cursor_overlay (struct frame *);

void
pwayl_mark_skia_gl_state_dirty (struct pwayl_frame_output *out)
{
  if (out)
    out->skia.gl_state_dirty = true;
}

static struct pwayl_monitor *
pwayl_skia_render_target_monitor (struct pwayl_frame_output *out)
{
  if (!out)
    return NULL;

  if (out->monitor)
    return out->monitor;

  if (out->display_info && out->display_info->n_monitors == 1)
    return out->display_info->monitors;

  return NULL;
}

static emacs_skia_pixel_geometry_t
pwayl_skia_pixel_geometry_from_output (int subpixel, int transform,
				       bool *known)
{
  *known = transform == WL_OUTPUT_TRANSFORM_NORMAL;
  if (!*known)
    return EMACS_SKIA_PIXEL_GEOMETRY_UNKNOWN;

  switch (subpixel)
    {
    case WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB:
      return EMACS_SKIA_PIXEL_GEOMETRY_RGB_H;
    case WL_OUTPUT_SUBPIXEL_HORIZONTAL_BGR:
      return EMACS_SKIA_PIXEL_GEOMETRY_BGR_H;
    case WL_OUTPUT_SUBPIXEL_VERTICAL_RGB:
      return EMACS_SKIA_PIXEL_GEOMETRY_RGB_V;
    case WL_OUTPUT_SUBPIXEL_VERTICAL_BGR:
      return EMACS_SKIA_PIXEL_GEOMETRY_BGR_V;
    case WL_OUTPUT_SUBPIXEL_NONE:
    case WL_OUTPUT_SUBPIXEL_UNKNOWN:
    default:
      *known = false;
      return EMACS_SKIA_PIXEL_GEOMETRY_UNKNOWN;
    }
}

static bool
pwayl_skia_scale_integral_p (double scale)
{
  return scale > 0.0 && pwayl_double_integral_p (scale);
}

static struct pwayl_skia_render_target_desc
pwayl_make_skia_render_target_desc (struct pwayl_frame_output *out,
				 int width, int height)
{
  struct pwayl_monitor *monitor;
  struct pwayl_skia_render_target_desc desc;
  bool pixel_geometry_known = false;

  eassume (out);
  monitor = pwayl_skia_render_target_monitor (out);
  desc.width = width;
  desc.height = height;
  desc.scale = out->scale > 0.0 ? out->scale : 1.0;
  desc.has_alpha = out->render_has_alpha;
  desc.monitor_known = monitor != NULL;
  desc.pwayl_subpixel
    = monitor ? monitor->subpixel : WL_OUTPUT_SUBPIXEL_UNKNOWN;
  desc.pwayl_transform
    = monitor ? monitor->transform : WL_OUTPUT_TRANSFORM_NORMAL;
  desc.pixel_geometry
    = pwayl_skia_pixel_geometry_from_output (desc.pwayl_subpixel,
					  desc.pwayl_transform,
					  &pixel_geometry_known);
  desc.pixel_geometry_known = pixel_geometry_known;
  desc.lcd_text_safe = (pixel_geometry_known
			&& !desc.has_alpha
			&& pwayl_skia_scale_integral_p (desc.scale));
  return desc;
}

static bool
pwayl_skia_render_target_desc_equal_p
  (const struct pwayl_skia_render_target_desc *a,
   const struct pwayl_skia_render_target_desc *b)
{
  return (a->width == b->width
	  && a->height == b->height
	  && a->scale == b->scale
	  && a->has_alpha == b->has_alpha
	  && a->monitor_known == b->monitor_known
	  && a->pwayl_subpixel == b->pwayl_subpixel
	  && a->pwayl_transform == b->pwayl_transform
	  && a->pixel_geometry == b->pixel_geometry
	  && a->pixel_geometry_known == b->pixel_geometry_known
	  && a->lcd_text_safe == b->lcd_text_safe);
}

static emacs_skia_surface_t *
pwayl_create_skia_surface_for_render_target (struct pwayl_frame_output *out,
					  int width, int height)
{
  struct pwayl_skia_render_target_desc desc;
  emacs_skia_surface_t *surface;

  if (!out || !out->skia.gl_context || !out->skia.render_fbo
      || width <= 0 || height <= 0)
    return NULL;

  desc = pwayl_make_skia_render_target_desc (out, width, height);
  surface = emacs_skia_surface_create_gl (out->skia.gl_context,
					  desc.width, desc.height,
					  out->skia.render_fbo,
					  (float) desc.scale,
					  desc.has_alpha,
					  desc.pixel_geometry);
  if (surface)
    out->skia.target_desc = desc;
  return surface;
}

bool
pwayl_recreate_skia_surface_for_render_target (struct pwayl_frame_output *out)
{
  struct pwayl_display_info *dpyinfo;
  emacs_skia_surface_t *old_surface, *new_surface;

  if (!out || !out->display_info || !out->skia.render_fbo
      || !out->skia.egl_surface || !out->skia.egl_context
      || !out->skia.gl_context
      || out->render_width <= 0 || out->render_height <= 0)
    return false;

  /* Crossing to an output with identical rendering properties (or a
     no-op geometry re-announce) needs no new surface; recreating one
     forces a full-frame redraw and a full-damage present.  */
  if (out->skia.surface)
    {
      struct pwayl_skia_render_target_desc desc
	= pwayl_make_skia_render_target_desc (out, out->render_width,
					      out->render_height);

      if (pwayl_skia_render_target_desc_equal_p (&desc,
						 &out->skia.target_desc))
	return true;
    }

  dpyinfo = out->display_info;
  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
		       out->skia.egl_surface, out->skia.egl_context))
    return false;

  old_surface = out->skia.surface;
  new_surface = pwayl_create_skia_surface_for_render_target (out,
							  out->render_width,
							  out->render_height);
  if (!new_surface)
    return false;

  out->skia.surface = new_surface;
  out->skia.canvas = emacs_skia_surface_get_canvas (new_surface);
  emacs_skia_gl_context_reset (out->skia.gl_context);
  pwayl_damage_history_clear (out);
  if (old_surface)
    emacs_skia_surface_destroy (old_surface);

  if (out->frame)
    {
      SET_FRAME_GARBAGED (out->frame);
      pwayl_note_full_damage (out->frame);
    }

  return true;
}

/* Query (once per display; needs a current GL context) the size limit
   for render buffers: the smaller of GL_MAX_TEXTURE_SIZE and
   GL_MAX_RENDERBUFFER_SIZE.  */
static void
pwayl_query_render_target_limits (struct pwayl_display_info *dpyinfo)
{
  GLint max_texture = 0, max_renderbuffer = 0;

  if (dpyinfo->skia.max_render_target_size > 0)
    return;

  glGetIntegerv (GL_MAX_TEXTURE_SIZE, &max_texture);
  glGetIntegerv (GL_MAX_RENDERBUFFER_SIZE, &max_renderbuffer);
  if (max_texture > 0 && max_renderbuffer > 0)
    dpyinfo->skia.max_render_target_size = min (max_texture,
						max_renderbuffer);
}

/* Clamp a device-pixel render buffer dimension to the GL limit, if
   known.  An oversized compositor configure (e.g. a stale multi-monitor
   layout) must yield a partially rendered frame, not a dead one.  */
static int
pwayl_clamp_render_target_size (struct pwayl_display_info *dpyinfo, int size)
{
  if (dpyinfo->skia.max_render_target_size > 0)
    size = min (size, dpyinfo->skia.max_render_target_size);
  return size;
}

/* Attachment sizes grow in steps so live resizes reuse the allocation
   (see render_tex_width in pwaylrender.h).  */
#define PWAYL_RENDER_TARGET_CAPACITY_STEP 256

static int
pwayl_render_target_capacity (struct pwayl_display_info *dpyinfo, int size)
{
  int step = PWAYL_RENDER_TARGET_CAPACITY_STEP;
  int capacity = size + (step - size % step) % step;

  return max (pwayl_clamp_render_target_size (dpyinfo, capacity), 1);
}

/* Create the persistent offscreen framebuffer that Skia renders into,
   sized WIDTH x HEIGHT device pixels (the attachments are allocated at
   grow-only capacity).  Returns its FBO id, or 0 on failure.  Must be
   called with OUT's GL context current, and WIDTH/HEIGHT must already
   be clamped to the render-target limit.  */
static unsigned int
pwayl_create_render_target (struct pwayl_frame_output *out, int width,
			    int height)
{
  struct pwayl_display_info *dpyinfo = out->display_info;
  GLenum format = out->render_has_alpha ? GL_RGBA : GL_RGB;
  int capacity_width, capacity_height;

  pwayl_query_render_target_limits (dpyinfo);
  capacity_width = max (pwayl_render_target_capacity (dpyinfo, width), width);
  capacity_height = max (pwayl_render_target_capacity (dpyinfo, height),
			 height);

  glGenTextures (1, &out->skia.render_color_tex);
  glBindTexture (GL_TEXTURE_2D, out->skia.render_color_tex);
  glTexImage2D (GL_TEXTURE_2D, 0,
		out->render_has_alpha ? GL_RGBA8 : GL_RGB8,
		capacity_width, capacity_height,
		0, format, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

  /* Skia clip masks need a stencil buffer (see GL_SURFACE_STENCIL_BITS in
     emacs_skia.cpp); a packed depth/stencil renderbuffer is the portable
     way to provide 8 stencil bits.  */
  glGenRenderbuffers (1, &out->skia.render_stencil_rb);
  glBindRenderbuffer (GL_RENDERBUFFER, out->skia.render_stencil_rb);
  glRenderbufferStorage (GL_RENDERBUFFER, GL_DEPTH24_STENCIL8,
			 capacity_width, capacity_height);

  glGenFramebuffers (1, &out->skia.render_fbo);
  glBindFramebuffer (GL_FRAMEBUFFER, out->skia.render_fbo);
  glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			  GL_TEXTURE_2D, out->skia.render_color_tex, 0);
  glFramebufferRenderbuffer (GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
			     GL_RENDERBUFFER, out->skia.render_stencil_rb);

  GLenum status = glCheckFramebufferStatus (GL_FRAMEBUFFER);
  if (status != GL_FRAMEBUFFER_COMPLETE)
    {
      fprintf (stderr, "Wayland: render framebuffer incomplete (0x%x)\n",
	       status);
      pwayl_destroy_render_target (out);
      return 0;
    }
  out->skia.render_tex_width = capacity_width;
  out->skia.render_tex_height = capacity_height;
  return out->skia.render_fbo;
}

bool
pwayl_update_frame_buffer_alpha (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo;
  unsigned int old_fbo, old_tex, old_rb;
  int old_tex_width, old_tex_height;
  bool old_has_alpha, new_has_alpha;
  emacs_skia_surface_t *old_surface, *new_surface;

  if (!out || !out->skia.render_fbo || !out->skia.egl_surface
      || !out->skia.gl_context)
    return true;

  new_has_alpha = pwayl_frame_needs_buffer_alpha (f);
  if (out->render_has_alpha == new_has_alpha)
    return true;

  dpyinfo = out->display_info;
  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
		       out->skia.egl_surface, out->skia.egl_context))
    return false;

  old_fbo = out->skia.render_fbo;
  old_tex = out->skia.render_color_tex;
  old_rb = out->skia.render_stencil_rb;
  old_tex_width = out->skia.render_tex_width;
  old_tex_height = out->skia.render_tex_height;
  old_has_alpha = out->render_has_alpha;
  old_surface = out->skia.surface;

  out->skia.render_fbo = out->skia.render_color_tex
    = out->skia.render_stencil_rb = 0;
  out->render_has_alpha = new_has_alpha;

  if (!pwayl_create_render_target (out, out->render_width, out->render_height))
    {
      out->skia.render_fbo = old_fbo;
      out->skia.render_color_tex = old_tex;
      out->skia.render_stencil_rb = old_rb;
      out->skia.render_tex_width = old_tex_width;
      out->skia.render_tex_height = old_tex_height;
      out->render_has_alpha = old_has_alpha;
      return false;
    }

  new_surface
    = pwayl_create_skia_surface_for_render_target (out, out->render_width,
						out->render_height);
  if (!new_surface)
    {
      pwayl_destroy_render_target (out);
      out->skia.render_fbo = old_fbo;
      out->skia.render_color_tex = old_tex;
      out->skia.render_stencil_rb = old_rb;
      out->skia.render_tex_width = old_tex_width;
      out->skia.render_tex_height = old_tex_height;
      out->render_has_alpha = old_has_alpha;
      out->skia.surface = old_surface;
      out->skia.canvas = old_surface
	? emacs_skia_surface_get_canvas (old_surface) : NULL;
      return false;
    }

  out->skia.surface = new_surface;
  out->skia.canvas = emacs_skia_surface_get_canvas (new_surface);
  emacs_skia_gl_context_reset (out->skia.gl_context);
  pwayl_invalidate_presented_state (out);
  pwayl_update_opaque_region (out, out->render_width, out->render_height);

  if (old_surface)
    emacs_skia_surface_destroy (old_surface);
  if (old_fbo)
    {
      glDeleteFramebuffers (1, &old_fbo);
      glDeleteTextures (1, &old_tex);
      glDeleteRenderbuffers (1, &old_rb);
    }

  SET_FRAME_GARBAGED (f);
  pwayl_note_full_damage (f);
  return true;
}

/* Tear down the persistent framebuffer (e.g. before a resize).  Must be
   called with OUT's GL context current.  */
static void
pwayl_destroy_render_target (struct pwayl_frame_output *out)
{
  if (out->skia.render_fbo)
    glDeleteFramebuffers (1, &out->skia.render_fbo);
  if (out->skia.render_color_tex)
    glDeleteTextures (1, &out->skia.render_color_tex);
  if (out->skia.render_stencil_rb)
    glDeleteRenderbuffers (1, &out->skia.render_stencil_rb);
  out->skia.render_fbo = out->skia.render_color_tex
    = out->skia.render_stencil_rb = 0;
  out->skia.render_tex_width = out->skia.render_tex_height = 0;
}

static void
pwayl_clear_gl_errors (void)
{
  while (glGetError () != GL_NO_ERROR)
    ;
}

static bool
pwayl_check_gl_error (const char *context)
{
  GLenum err = glGetError ();

  if (err == GL_NO_ERROR)
    return false;

  fprintf (stderr, "Wayland Skia GL error in %s: 0x%x\n", context, err);
  return true;
}

/* enum pwayl_gpu_resource_kind and struct pwayl_gpu_resource_cache_entry
   live in pwaylrender.h: cache entries are handed to the neutral
   image-drawing code.  The cache itself is private to this file.  */

#define PWAYL_GPU_RESOURCE_CACHE_DEFAULT_MAX_BYTES (64u * 1024u * 1024u)
#define PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE 1021

/* A GL texture evicted from the cache but not yet deleted.  Canvas
   draws borrow cache textures (emacs_skia_canvas_draw_gl_texture_rect)
   and the borrow lives until the recording is flushed, so eviction --
   which can happen mid-redisplay, inside cache insertion -- must not
   delete the GL object immediately.  Evicted textures are parked here
   and deleted after the next surface flush in the present path (or at
   cache teardown).  */
struct pwayl_gpu_resource_graveyard_entry
{
  struct pwayl_gpu_resource_graveyard_entry *next;
  emacs_skia_backend_texture_t *backend_texture;
  unsigned int texture;
};

struct pwayl_gpu_resource_cache
{
  struct pwayl_gpu_resource_cache_entry *head;
  struct pwayl_gpu_resource_cache_entry *tail;
  struct pwayl_gpu_resource_cache_entry
    *buckets[PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE];
  struct pwayl_gpu_resource_graveyard_entry *graveyard;
  size_t bytes;
  size_t max_bytes;
  ptrdiff_t count;
};

struct pwayl_egl_current_state
{
  EGLDisplay display;
  EGLSurface draw_surface;
  EGLSurface read_surface;
  EGLContext context;
};

static struct pwayl_egl_current_state
pwayl_egl_save_current (void)
{
  struct pwayl_egl_current_state state;

  state.display = eglGetCurrentDisplay ();
  state.draw_surface = eglGetCurrentSurface (EGL_DRAW);
  state.read_surface = eglGetCurrentSurface (EGL_READ);
  state.context = eglGetCurrentContext ();
  return state;
}

static bool
pwayl_egl_restore_current (struct pwayl_display_info *dpyinfo,
			const struct pwayl_egl_current_state *state)
{
  if (state->display != EGL_NO_DISPLAY)
    return eglMakeCurrent (state->display, state->draw_surface,
			   state->read_surface, state->context);

  if (dpyinfo && dpyinfo->skia.egl_dpy != EGL_NO_DISPLAY)
    return eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE,
			   EGL_NO_SURFACE, EGL_NO_CONTEXT);

  return true;
}

static bool
pwayl_make_display_share_context_current (struct pwayl_display_info *dpyinfo)
{
  return (dpyinfo
	  && dpyinfo->skia.egl_dpy != EGL_NO_DISPLAY
	  && dpyinfo->skia.egl_share_context != EGL_NO_CONTEXT
	  && dpyinfo->skia.egl_surfaceless_context
	  && eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE,
			     EGL_NO_SURFACE, dpyinfo->skia.egl_share_context));
}

static ptrdiff_t
pwayl_gpu_resource_cache_bucket_index (enum pwayl_gpu_resource_kind kind,
				    uintmax_t key)
{
  key ^= (uintmax_t) kind + (uintmax_t) 0x9e3779b97f4a7c15ULL
    + (key << 6) + (key >> 2);
  return key % PWAYL_GPU_RESOURCE_CACHE_BUCKETS_SIZE;
}

static void
pwayl_gpu_resource_cache_link_bucket
  (struct pwayl_gpu_resource_cache *cache,
   struct pwayl_gpu_resource_cache_entry *entry)
{
  ptrdiff_t bucket = pwayl_gpu_resource_cache_bucket_index (entry->kind,
							entry->key);

  entry->hash_next = cache->buckets[bucket];
  cache->buckets[bucket] = entry;
}

static void
pwayl_gpu_resource_cache_unlink_bucket
  (struct pwayl_gpu_resource_cache *cache,
   struct pwayl_gpu_resource_cache_entry *entry)
{
  ptrdiff_t bucket = pwayl_gpu_resource_cache_bucket_index (entry->kind,
							entry->key);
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
pwayl_gpu_resource_cache_link_head (struct pwayl_gpu_resource_cache *cache,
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
pwayl_gpu_resource_cache_free_entry (struct pwayl_gpu_resource_cache *cache,
				  struct pwayl_gpu_resource_cache_entry *entry,
				  bool delete_gl_texture)
{
  if (delete_gl_texture && (entry->backend_texture || entry->texture))
    {
      /* Defer the GL deletion to the graveyard (see its comment);
	 unflushed canvas draws may still borrow the texture.  */
      struct pwayl_gpu_resource_graveyard_entry *dead
	= xzalloc (sizeof *dead);

      dead->backend_texture = entry->backend_texture;
      /* Keep the GL texture id even for backend textures (whose
	 deletion goes through the release proc): the id is needed to
	 drop cached SkImage borrows of the texture before it dies.  */
      dead->texture = entry->texture;
      dead->next = cache->graveyard;
      cache->graveyard = dead;
    }
  else if (entry->backend_texture)
    emacs_skia_backend_texture_destroy (entry->backend_texture, false);
  xfree (entry);
}

/* Drop any SkImage wrap of GL texture TEXTURE cached in the drawing
   context of a frame on DPYINFO (emacs_skia_canvas_draw_gl_texture_rect
   reuses the wrap across draws).  Must run before the texture's GL
   deletion: a later texture reusing the id would alias the stale
   wrap.  */
static void
pwayl_forget_gl_texture_borrows (struct pwayl_display_info *dpyinfo,
			      unsigned int texture)
{
  Lisp_Object tail, frame;

  if (!texture)
    return;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *f = XFRAME (frame);

      if (FRAME_WAYLAND_P (f) && FRAME_DISPLAY_INFO (f) == dpyinfo
	  && FRAME_WL_OUTPUT (f) && FRAME_WL_OUTPUT (f)->skia.gl_context)
	emacs_skia_gl_context_forget_gl_texture
	  (FRAME_WL_OUTPUT (f)->skia.gl_context, texture);
    }
}

static void
pwayl_gpu_resource_graveyard_free (struct pwayl_display_info *dpyinfo,
				struct pwayl_gpu_resource_cache *cache,
				bool delete_gl_textures)
{
  /* With DELETE_GL_TEXTURES, a context in the display share group must
     be current.  */
  while (cache->graveyard)
    {
      struct pwayl_gpu_resource_graveyard_entry *dead = cache->graveyard;

      cache->graveyard = dead->next;
      if (delete_gl_textures)
	pwayl_forget_gl_texture_borrows (dpyinfo, dead->texture);
      if (dead->backend_texture)
	emacs_skia_backend_texture_destroy (dead->backend_texture,
					    delete_gl_textures);
      else if (delete_gl_textures && dead->texture)
	glDeleteTextures (1, &dead->texture);
      xfree (dead);
    }
}

/* Flush the Skia surface of every live frame on DPYINFO (except SKIP,
   which the caller has already flushed) that has recorded canvas draws
   since its last present.  Such recordings can still borrow GL
   textures parked in the graveyard -- SkImages::BorrowTextureFrom
   requires the texture to outlive the borrowing surface's flush -- and
   a frame whose present was deferred (pending compositor frame
   callback, blocked buffer flipping) holds them across presents of
   other frames.  Frames that have never been mapped cannot hold
   borrows: the GPU cache lookups decline until the first present (see
   pwayl_display_gpu_resource_cache_image_texture), and making their
   window surface current before the first swap can crash Mesa's buffer
   revalidation.  Returns false if some frame's recordings could not be
   flushed; the caller must then keep the parked textures alive.  */
static bool
pwayl_flush_frames_with_pending_recordings (struct pwayl_display_info *dpyinfo,
					 struct pwayl_frame_output *skip)
{
  Lisp_Object tail, frame;
  bool flushed_all = true;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *f = XFRAME (frame);
      struct pwayl_frame_output *out;

      if (!FRAME_WAYLAND_P (f) || FRAME_DISPLAY_INFO (f) != dpyinfo)
	continue;

      out = FRAME_WL_OUTPUT (f);
      if (!out || out == skip || !out->render_dirty || !out->skia.surface
	  || !out->skia.egl_surface || !out->skia.egl_context
	  || !(out->surface_mapped || out->surface_unmap_count > 0))
	continue;

      if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
			   out->skia.egl_surface, out->skia.egl_context))
	{
	  flushed_all = false;
	  continue;
	}

      emacs_skia_surface_flush (out->skia.surface);
    }

  return flushed_all;
}

/* Delete the GL objects parked in the graveyard, with the display share
   context current (the invariant all cache deletions maintain).
   PRESENTED, if non-NULL, is a frame whose surface the caller has just
   flushed.  Cheap when the graveyard is empty.  */
static void
pwayl_display_gpu_resource_cache_drain_graveyard
  (struct pwayl_display_info *dpyinfo, struct pwayl_frame_output *presented)
{
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_egl_current_state current;

  if (!dpyinfo || !dpyinfo->skia.gpu_resource_cache
      || !dpyinfo->skia.gpu_resource_cache->graveyard)
    return;

  cache = dpyinfo->skia.gpu_resource_cache;
  current = pwayl_egl_save_current ();

  /* Deferred presents leave other frames with recorded-but-unflushed
     draws that may borrow the parked textures; submit those first.  If
     any such frame cannot be flushed, keep the graveyard intact for a
     later drain instead of deleting textures a recording still
     references.  */
  if (!pwayl_flush_frames_with_pending_recordings (dpyinfo, presented))
    {
      pwayl_egl_restore_current (dpyinfo, &current);
      return;
    }

  if (!pwayl_make_display_share_context_current (dpyinfo))
    {
      /* A transient eglMakeCurrent failure (e.g. EGL_BAD_ALLOC under
	 GPU memory pressure) must not discard the parked texture ids:
	 keep the graveyard intact so a later drain can still delete
	 the GL objects.  Freeing without deletion is reserved for
	 display teardown.  */
      pwayl_egl_restore_current (dpyinfo, &current);
      return;
    }

  pwayl_gpu_resource_graveyard_free (dpyinfo, cache, true);
  pwayl_egl_restore_current (dpyinfo, &current);
}

static void
pwayl_gpu_resource_cache_remove (struct pwayl_gpu_resource_cache *cache,
			      struct pwayl_gpu_resource_cache_entry *entry,
			      bool delete_gl_texture)
{
  pwayl_gpu_resource_cache_unlink_bucket (cache, entry);
  pwayl_gpu_resource_cache_unlink (cache, entry);
  eassert (cache->bytes >= entry->bytes);
  cache->bytes -= entry->bytes;
  cache->count--;
  pwayl_gpu_resource_cache_free_entry (cache, entry, delete_gl_texture);
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_find (struct pwayl_gpu_resource_cache *cache,
			    enum pwayl_gpu_resource_kind kind, uintmax_t key)
{
  ptrdiff_t bucket = pwayl_gpu_resource_cache_bucket_index (kind, key);

  for (struct pwayl_gpu_resource_cache_entry *entry = cache->buckets[bucket];
       entry; entry = entry->hash_next)
    if (entry->kind == kind && entry->key == key)
      {
	pwayl_gpu_resource_cache_touch (cache, entry);
	return entry;
      }
  return NULL;
}

static uintmax_t
pwayl_gpu_resource_cache_variant_key (uintmax_t source_key, int width,
				   int height, bool smooth)
{
  uintmax_t key = source_key;

  key ^= (uintmax_t) width + (uintmax_t) 0x9e3779b97f4a7c15ULL
    + (key << 6) + (key >> 2);
  key ^= (uintmax_t) height + (uintmax_t) 0x9e3779b97f4a7c15ULL
    + (key << 6) + (key >> 2);
  key ^= (uintmax_t) smooth + (uintmax_t) 0x9e3779b97f4a7c15ULL
    + (key << 6) + (key >> 2);
  return key;
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_find_image_variant
  (struct pwayl_gpu_resource_cache *cache, uintmax_t source_key,
   int width, int height, bool smooth)
{
  uintmax_t key;
  ptrdiff_t bucket;

  if (!cache)
    return NULL;

  key = pwayl_gpu_resource_cache_variant_key (source_key, width, height,
					   smooth);
  bucket = pwayl_gpu_resource_cache_bucket_index
    (PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE, key);

  for (struct pwayl_gpu_resource_cache_entry *entry = cache->buckets[bucket];
       entry; entry = entry->hash_next)
    if (entry->kind == PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE
	&& entry->key == key
	&& entry->source_key == source_key
	&& entry->width == width
	&& entry->height == height
	&& entry->smooth == smooth)
      {
	pwayl_gpu_resource_cache_touch (cache, entry);
	return entry;
      }
  return NULL;
}

static void
pwayl_gpu_resource_cache_trim (struct pwayl_gpu_resource_cache *cache,
			    bool delete_gl_textures)
{
  while (cache->tail && cache->bytes > cache->max_bytes)
    pwayl_gpu_resource_cache_remove (cache, cache->tail, delete_gl_textures);
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_insert (struct pwayl_gpu_resource_cache *cache,
			      enum pwayl_gpu_resource_kind kind, uintmax_t key,
			      emacs_skia_backend_texture_t *backend_texture,
			      unsigned int texture, unsigned int gl_format,
			      int width, int height, bool has_alpha,
			      size_t bytes,
			      bool delete_gl_textures)
{
  struct pwayl_gpu_resource_cache_entry *entry;

  if (!cache || bytes > cache->max_bytes)
    {
      if (backend_texture)
	emacs_skia_backend_texture_destroy (backend_texture,
					    delete_gl_textures);
      else if (delete_gl_textures && texture)
	glDeleteTextures (1, &texture);
      return NULL;
    }

  entry = pwayl_gpu_resource_cache_find (cache, kind, key);
  if (entry)
    pwayl_gpu_resource_cache_remove (cache, entry, delete_gl_textures);

  entry = xzalloc (sizeof *entry);
  entry->kind = kind;
  entry->key = key;
  entry->backend_texture = backend_texture;
  entry->texture = texture;
  entry->gl_format = gl_format;
  entry->width = width;
  entry->height = height;
  entry->has_alpha = has_alpha;
  entry->bytes = bytes;

  pwayl_gpu_resource_cache_link_head (cache, entry);
  pwayl_gpu_resource_cache_link_bucket (cache, entry);
  cache->bytes += bytes;
  cache->count++;
  pwayl_gpu_resource_cache_trim (cache, delete_gl_textures);
  return pwayl_gpu_resource_cache_find (cache, kind, key);
}

static struct pwayl_gpu_resource_cache_entry *
pwayl_gpu_resource_cache_insert_image_variant
  (struct pwayl_gpu_resource_cache *cache, uintmax_t source_key,
   unsigned int texture, unsigned int gl_format, int width, int height,
   bool has_alpha, bool smooth, size_t bytes, bool delete_gl_textures)
{
  struct pwayl_gpu_resource_cache_entry *entry;
  uintmax_t key;

  if (!cache || bytes > cache->max_bytes)
    {
      if (delete_gl_textures && texture)
	glDeleteTextures (1, &texture);
      return NULL;
    }

  entry = pwayl_gpu_resource_cache_find_image_variant (cache, source_key,
						    width, height, smooth);
  if (entry)
    pwayl_gpu_resource_cache_remove (cache, entry, delete_gl_textures);

  key = pwayl_gpu_resource_cache_variant_key (source_key, width, height,
					   smooth);
  entry = xzalloc (sizeof *entry);
  entry->kind = PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE;
  entry->key = key;
  entry->source_key = source_key;
  entry->texture = texture;
  entry->gl_format = gl_format;
  entry->width = width;
  entry->height = height;
  entry->has_alpha = has_alpha;
  entry->smooth = smooth;
  entry->bytes = bytes;

  pwayl_gpu_resource_cache_link_head (cache, entry);
  pwayl_gpu_resource_cache_link_bucket (cache, entry);
  cache->bytes += bytes;
  cache->count++;
  pwayl_gpu_resource_cache_trim (cache, delete_gl_textures);
  return pwayl_gpu_resource_cache_find_image_variant (cache, source_key,
						  width, height, smooth);
}

static void
pwayl_gpu_resource_cache_remove_key (struct pwayl_gpu_resource_cache *cache,
				  enum pwayl_gpu_resource_kind kind,
				  uintmax_t key, bool delete_gl_texture)
{
  struct pwayl_gpu_resource_cache_entry *entry;

  if (!cache)
    return;

  entry = pwayl_gpu_resource_cache_find (cache, kind, key);
  if (entry)
    pwayl_gpu_resource_cache_remove (cache, entry, delete_gl_texture);
}

static void
pwayl_gpu_resource_cache_remove_image_variants
  (struct pwayl_gpu_resource_cache *cache, uintmax_t source_key,
   bool delete_gl_texture)
{
  struct pwayl_gpu_resource_cache_entry *next;

  if (!cache)
    return;

  for (struct pwayl_gpu_resource_cache_entry *entry = cache->head;
       entry; entry = next)
    {
      next = entry->next;
      if (entry->kind == PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE
	  && entry->source_key == source_key)
	pwayl_gpu_resource_cache_remove (cache, entry, delete_gl_texture);
    }
}

static void
pwayl_gpu_resource_cache_clear (struct pwayl_gpu_resource_cache *cache,
			     bool delete_gl_textures)
{
  while (cache && cache->head)
    pwayl_gpu_resource_cache_remove (cache, cache->head, delete_gl_textures);
}

static void
pwayl_display_gpu_resource_cache_init (struct pwayl_display_info *dpyinfo)
{
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_egl_current_state current;

  if (!dpyinfo || dpyinfo->skia.gpu_resource_cache
      || dpyinfo->skia.egl_share_context == EGL_NO_CONTEXT
      || !dpyinfo->skia.egl_surfaceless_context)
    return;

  current = pwayl_egl_save_current ();
  if (!pwayl_make_display_share_context_current (dpyinfo))
    {
      pwayl_egl_restore_current (dpyinfo, &current);
      return;
    }

  dpyinfo->skia.share_context = emacs_skia_gl_context_create_native ();
  pwayl_egl_restore_current (dpyinfo, &current);
  if (!dpyinfo->skia.share_context)
    return;

  cache = xzalloc (sizeof *cache);
  cache->max_bytes = PWAYL_GPU_RESOURCE_CACHE_DEFAULT_MAX_BYTES;
  dpyinfo->skia.gpu_resource_cache = cache;
}

static void
pwayl_display_gpu_resource_cache_destroy (struct pwayl_display_info *dpyinfo)
{
  struct pwayl_egl_current_state current;
  bool share_context_current;

  if (!dpyinfo || !dpyinfo->skia.gpu_resource_cache)
    return;

  current = pwayl_egl_save_current ();
  share_context_current = pwayl_make_display_share_context_current (dpyinfo);
  if (!share_context_current && dpyinfo->skia.share_context)
    emacs_skia_gl_context_abandon (dpyinfo->skia.share_context);
  pwayl_gpu_resource_cache_clear (dpyinfo->skia.gpu_resource_cache,
			       share_context_current);
  pwayl_gpu_resource_graveyard_free (dpyinfo, dpyinfo->skia.gpu_resource_cache,
				  share_context_current);
  if (dpyinfo->skia.share_context)
    {
      emacs_skia_gl_context_destroy (dpyinfo->skia.share_context);
      dpyinfo->skia.share_context = NULL;
    }
  if (share_context_current)
    pwayl_egl_restore_current (dpyinfo, &current);

  xfree (dpyinfo->skia.gpu_resource_cache);
  dpyinfo->skia.gpu_resource_cache = NULL;
}

/* Release every cached GPU resource (entries and graveyard) but keep
   the cache itself.  Used when EGL context sharing stops working: the
   cached textures live in a share group that new frame contexts can no
   longer join.  */
static void
pwayl_display_gpu_resource_cache_flush (struct pwayl_display_info *dpyinfo)
{
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_egl_current_state current;
  bool share_context_current;

  if (!dpyinfo || !dpyinfo->skia.gpu_resource_cache)
    return;

  cache = dpyinfo->skia.gpu_resource_cache;
  if (!cache->head && !cache->graveyard)
    return;

  current = pwayl_egl_save_current ();
  /* Only delete GL textures if every borrowing recording flushed, else a
     replay would hit a deleted texture (as drain_graveyard already does).  */
  bool flushed_all
    = pwayl_flush_frames_with_pending_recordings (dpyinfo, NULL);
  share_context_current = pwayl_make_display_share_context_current (dpyinfo);
  if (!share_context_current && dpyinfo->skia.share_context)
    emacs_skia_gl_context_abandon (dpyinfo->skia.share_context);
  /* On failure release the bookkeeping but leak the texture ids (bounded,
     one-time) rather than delete one a recording still borrows.  */
  bool delete_gl = share_context_current && flushed_all;
  pwayl_gpu_resource_cache_clear (cache, delete_gl);
  pwayl_gpu_resource_graveyard_free (dpyinfo, cache, delete_gl);
  /* The dirty-frame flush above may have re-bound another frame's
     context even when the share-context switch failed.  */
  pwayl_egl_restore_current (dpyinfo, &current);
}

static uintmax_t
pwayl_gpu_resource_image_key (struct image *image)
{
  return image ? image->skia_resource_key : 0;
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
  struct pwayl_egl_current_state current;
  bool share_context_current;
  uintmax_t key;

  if (!dpyinfo || !dpyinfo->skia.gpu_resource_cache || !image)
    return;

  key = pwayl_gpu_resource_image_key (image);
  current = pwayl_egl_save_current ();
  share_context_current = pwayl_make_display_share_context_current (dpyinfo);
  if (!share_context_current)
    {
      pwayl_egl_restore_current (dpyinfo, &current);
      return;
    }

  pwayl_gpu_resource_cache_remove_image_variants
    (dpyinfo->skia.gpu_resource_cache, key, true);
  pwayl_gpu_resource_cache_remove_key (dpyinfo->skia.gpu_resource_cache,
				    PWAYL_GPU_RESOURCE_IMAGE_TEXTURE, key,
				    true);
  pwayl_egl_restore_current (dpyinfo, &current);
}

struct pwayl_gpu_resource_cache_entry *
pwayl_display_gpu_resource_cache_image_texture (struct frame *f,
					     struct image *img,
					     bool has_alpha)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_gpu_resource_cache_entry *entry;
  struct pwayl_egl_current_state current;
  emacs_skia_image_t *source;
  emacs_skia_backend_texture_t *backend_texture = NULL;
  unsigned int texture = 0;
  unsigned int gl_format = 0;
  size_t bytes;
  uintmax_t key;
  int source_width;
  int source_height;

  if (!dpyinfo || !img || !img->skia_data
      || pwayl_skia_export_in_progress
      || dpyinfo->skia.egl_context_sharing_failed
      || !dpyinfo->skia.share_context)
    return NULL;

  cache = dpyinfo->skia.gpu_resource_cache;
  if (!cache)
    return NULL;

  source = (emacs_skia_image_t *) img->skia_data;
  source_width = emacs_skia_image_width (source);
  source_height = emacs_skia_image_height (source);
  if (source_width <= 0 || source_height <= 0)
    return NULL;

  key = pwayl_gpu_resource_image_key (img);
  entry = pwayl_gpu_resource_cache_find (cache,
					PWAYL_GPU_RESOURCE_IMAGE_TEXTURE, key);
  if (entry)
    return entry;

  /* Uploading switches to the display share context and back, and the
     rebind makes Mesa revalidate the window surface's buffers.  Before
     the first present has settled the buffer state via a swap, that
     revalidation can reallocate the buffers of a transient oversized
     initial configure against just-arrived dma-buf feedback, which
     crashes inside Mesa (NULL dereference in dri2_allocate_textures,
     observed with a whole-layout-wide initial configure).  Draw the
     image directly until the frame has presented once.  */
  if (!FRAME_WL_OUTPUT (f) || !FRAME_WL_OUTPUT (f)->surface_mapped)
    return NULL;

  if ((size_t) source_height > SIZE_MAX / (size_t) source_width / 4)
    return NULL;
  bytes = (size_t) source_width * (size_t) source_height * 4;
  if (bytes > cache->max_bytes)
    return NULL;

  current = pwayl_egl_save_current ();
  if (!pwayl_make_display_share_context_current (dpyinfo))
    {
      pwayl_egl_restore_current (dpyinfo, &current);
      return NULL;
    }

  pwayl_clear_gl_errors ();
  if (!emacs_skia_image_make_gl_texture (dpyinfo->skia.share_context, source,
					 &backend_texture, &texture,
					 &gl_format))
    goto out;

  if (pwayl_check_gl_error ("image GPU cache texture upload"))
    {
      emacs_skia_backend_texture_destroy (backend_texture, true);
      goto out;
    }

  entry = pwayl_gpu_resource_cache_insert (cache,
					  PWAYL_GPU_RESOURCE_IMAGE_TEXTURE,
					  key, backend_texture, texture,
					  gl_format, source_width,
					  source_height, has_alpha, bytes,
					  true);
 out:
  pwayl_egl_restore_current (dpyinfo, &current);
  return entry;
}

bool
pwayl_skia_transform_simple_scale_p (const double matrix[3][3])
{
  static const double epsilon = 1e-9;

  return (matrix
	  && matrix[0][0] > 0.0
	  && matrix[1][1] > 0.0
	  && fabs (matrix[0][1]) <= epsilon
	  && fabs (matrix[0][2]) <= epsilon
	  && fabs (matrix[1][0]) <= epsilon
	  && fabs (matrix[1][2]) <= epsilon
	  && fabs (matrix[2][0]) <= epsilon
	  && fabs (matrix[2][1]) <= epsilon
	  && fabs (matrix[2][2] - 1.0) <= epsilon);
}

struct pwayl_gpu_resource_cache_entry *
pwayl_display_gpu_resource_cache_image_variant (struct frame *f,
					     struct image *img,
					     bool has_alpha)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_gpu_resource_cache_entry *base;
  struct pwayl_gpu_resource_cache_entry *entry;
  uintmax_t source_key;
  double scale;
  int device_width;
  int device_height;
  size_t bytes;
  struct pwayl_egl_current_state current;
  unsigned int texture = 0;
  GLint previous_texture = 0;

  if (!dpyinfo || !out || !img || !img->skia_data
      || pwayl_skia_export_in_progress
      || dpyinfo->skia.egl_context_sharing_failed
      || !dpyinfo->skia.share_context
      || !pwayl_skia_transform_simple_scale_p (img->skia_transform))
    return NULL;

  cache = dpyinfo->skia.gpu_resource_cache;
  if (!cache)
    return NULL;

  source_key = pwayl_gpu_resource_image_key (img);
  scale = out->scale > 0.0 ? out->scale : 1.0;
  if (!pwayl_logical_size_to_device_size (img->width, scale, &device_width)
      || !pwayl_logical_size_to_device_size (img->height, scale,
					  &device_height))
    return NULL;

  entry = pwayl_gpu_resource_cache_find_image_variant
    (cache, source_key, device_width, device_height,
     img->skia_transform_smoothing);
  if (entry)
    return entry;

  base = pwayl_display_gpu_resource_cache_image_texture (f, img, has_alpha);
  if (!base)
    return NULL;

  if (base->width == device_width && base->height == device_height)
    return base;

  if ((size_t) device_height > SIZE_MAX / (size_t) device_width / 4)
    return NULL;
  bytes = (size_t) device_width * (size_t) device_height * 4;
  if (bytes > cache->max_bytes)
    return NULL;

  /* No share-context switch before the first present; see
     pwayl_display_gpu_resource_cache_image_texture.  */
  if (!out->surface_mapped)
    return base;

  current = pwayl_egl_save_current ();
  if (!pwayl_make_display_share_context_current (dpyinfo))
    {
      pwayl_egl_restore_current (dpyinfo, &current);
      return NULL;
    }

  pwayl_clear_gl_errors ();
  glGetIntegerv (GL_TEXTURE_BINDING_2D, &previous_texture);
  glGenTextures (1, &texture);
  glBindTexture (GL_TEXTURE_2D, texture);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA8, device_width, device_height,
		0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glBindTexture (GL_TEXTURE_2D, previous_texture);

  emacs_skia_gl_context_reset (dpyinfo->skia.share_context);

  if (pwayl_check_gl_error ("image GPU cache variant allocation"))
    {
      if (texture)
	glDeleteTextures (1, &texture);
      emacs_skia_gl_context_reset (dpyinfo->skia.share_context);
      goto out;
    }

  if (!emacs_skia_render_gl_texture_to_texture
      (dpyinfo->skia.share_context, base->texture, base->gl_format,
       base->width, base->height, base->has_alpha, texture, GL_RGBA8,
       device_width, device_height, img->skia_transform_smoothing))
    {
      glDeleteTextures (1, &texture);
      emacs_skia_gl_context_reset (dpyinfo->skia.share_context);
      goto out;
    }

  entry = pwayl_gpu_resource_cache_insert_image_variant
    (cache, source_key, texture, GL_RGBA8, device_width, device_height,
     has_alpha, img->skia_transform_smoothing, bytes, true);
  emacs_skia_gl_context_reset (dpyinfo->skia.share_context);
 out:
  pwayl_egl_restore_current (dpyinfo, &current);
  return entry;
}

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

void
pwayl_finish_copy_batch (struct pwayl_frame_output *out)
{
  if (!out || !out->skia.copy_batch_active)
    return;

  out->skia.copy_batch_active = false;
  out->skia.copy_batch_ready = false;
}

void
pwayl_begin_copy_batch (struct pwayl_frame_output *out)
{
  if (!out)
    return;

  pwayl_finish_copy_batch (out);
  out->skia.copy_batch_active = true;
}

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
      glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA8, alloc_width, alloc_height,
		    0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      if (pwayl_check_gl_error ("copy scratch texture allocation"))
	{
	  out->skia.copy_tex_width = 0;
	  out->skia.copy_tex_height = 0;
	  goto out;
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
    goto out;

  ok = true;

 out:
  glBindTexture (GL_TEXTURE_2D, old_texture);
  pwayl_restore_fbo_bindings (out, &saved_fbo);
  return ok;
}

static void
pwayl_destroy_alpha_blit (struct pwayl_frame_output *out)
{
  if (out->skia.alpha_blit_vbo)
    glDeleteBuffers (1, &out->skia.alpha_blit_vbo);
  if (out->skia.alpha_blit_vao)
    glDeleteVertexArrays (1, &out->skia.alpha_blit_vao);
  if (out->skia.alpha_blit_program)
    glDeleteProgram (out->skia.alpha_blit_program);
  out->skia.alpha_blit_program = out->skia.alpha_blit_vao
    = out->skia.alpha_blit_vbo = 0;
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
pwayl_ensure_alpha_blit (struct pwayl_frame_output *out)
{
  static const char *vertex_source =
    "#version 150\n"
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
  static const char *fragment_source =
    "#version 150\n"
    "uniform sampler2D u_texture;\n"
    "uniform float u_alpha;\n"
    "uniform vec2 u_tex_scale;\n"
    "in vec2 v_texcoord;\n"
    "out vec4 out_color;\n"
    "void main() {\n"
    "  vec4 color = texture(u_texture, v_texcoord * u_tex_scale);\n"
    "  out_color = vec4(color.rgb * u_alpha, color.a * u_alpha);\n"
    "}\n";
  static const GLfloat vertices[] = {
    -1.0f, -1.0f, 0.0f, 0.0f,
     1.0f, -1.0f, 1.0f, 0.0f,
    -1.0f,  1.0f, 0.0f, 1.0f,
     1.0f,  1.0f, 1.0f, 1.0f,
  };
  unsigned int vertex_shader, fragment_shader, program;
  GLint ok = GL_FALSE;

  if (out->skia.alpha_blit_program)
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

  glGenVertexArrays (1, &out->skia.alpha_blit_vao);
  glBindVertexArray (out->skia.alpha_blit_vao);
  glGenBuffers (1, &out->skia.alpha_blit_vbo);
  glBindBuffer (GL_ARRAY_BUFFER, out->skia.alpha_blit_vbo);
  glBufferData (GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);

  GLint position = glGetAttribLocation (program, "a_position");
  GLint texcoord = glGetAttribLocation (program, "a_texcoord");
  if (position < 0 || texcoord < 0)
    {
      pwayl_destroy_alpha_blit (out);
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

  /* Resolve the uniform locations once: glGetUniformLocation is a
     driver hash lookup and a synchronizing call under Mesa glthread,
     so per-present lookups are avoided.  The sampler always reads
     texture unit 0, so it can be set once here (the program binding
     is private to the blit).  */
  out->skia.alpha_blit_u_alpha = glGetUniformLocation (program, "u_alpha");
  out->skia.alpha_blit_u_tex_scale
    = glGetUniformLocation (program, "u_tex_scale");
  glUseProgram (program);
  glUniform1i (glGetUniformLocation (program, "u_texture"), 0);
  glUseProgram (0);

  out->skia.alpha_blit_program = program;
  return true;
}

static bool
pwayl_alpha_blit_framebuffer (struct frame *f, double alpha)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!pwayl_ensure_alpha_blit (out))
    return false;

  glBindFramebuffer (GL_READ_FRAMEBUFFER, 0);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, 0);
  glViewport (0, 0, out->render_width, out->render_height);
  glDisable (GL_SCISSOR_TEST);
  glDisable (GL_BLEND);
  glDisable (GL_DEPTH_TEST);
  glDisable (GL_STENCIL_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  glUseProgram (out->skia.alpha_blit_program);
  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, out->skia.render_color_tex);
  glUniform1f (out->skia.alpha_blit_u_alpha, (float) alpha);
  glUniform2f (out->skia.alpha_blit_u_tex_scale,
	       (out->skia.render_tex_width > 0
		? (float) out->render_width / out->skia.render_tex_width
		: 1.0f),
	       (out->skia.render_tex_height > 0
		? (float) out->render_height / out->skia.render_tex_height
		: 1.0f));
  glBindVertexArray (out->skia.alpha_blit_vao);
  glDrawArrays (GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray (0);
  glUseProgram (0);
  return true;
}

static bool
pwayl_can_present_with_damage (struct pwayl_display_info *dpyinfo)
{
  return (dpyinfo->skia.egl_buffer_age
	  && (dpyinfo->skia.egl_swap_buffers_with_damage_ext
	      || dpyinfo->skia.egl_swap_buffers_with_damage_khr));
}

bool
pwayl_partial_present_enabled_p (void)
{
  return pwayl_partial_present;
}

static bool
pwayl_back_buffer_repair_damage (struct frame *f,
			      const struct pwayl_damage_region *frame_damage,
			      struct pwayl_damage_region *repair_damage)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  EGLint age = 0;

  *repair_damage = *frame_damage;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->present_last_buffer_age = -1;
#endif
  /* A resize or surface recreation discarded the buffer-age history this
     path reads, and left the freshly allocated back buffers undefined;
     repair the whole buffer from the persistent FBO until the next
     present rebuilds the history.  */
  if (out->present_needs_full_damage)
    {
      pwayl_damage_region_set_full (repair_damage);
      return false;
    }
  /* Partial present is opt-in.  The persistent render FBO remains the
     source of truth either way; the default path favors robust full-buffer
     publication over EGL buffer-age/damage-swap edge cases.  */
  if (!pwayl_partial_present_enabled_p ())
    {
#ifdef PWAYL_SKIA_TEST_HOOKS
      out->present_last_buffer_age = -3;
#endif
      pwayl_damage_region_set_full (repair_damage);
      return false;
    }
  if (!pwayl_can_present_with_damage (dpyinfo)
      || pwayl_frame_alpha (f) < 1.0
      || pwayl_damage_region_is_full (frame_damage))
    {
      pwayl_damage_region_set_full (repair_damage);
      return false;
    }
  if (!eglQuerySurface (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
			EGL_BUFFER_AGE_EXT, &age))
    {
#ifdef PWAYL_SKIA_TEST_HOOKS
      out->present_last_buffer_age = -2;
#endif
      pwayl_damage_region_set_full (repair_damage);
      return false;
    }

#ifdef PWAYL_SKIA_TEST_HOOKS
  out->present_last_buffer_age = age;
#endif
  if (age <= 0 || age > PWAYL_DAMAGE_HISTORY_SIZE + 1)
    {
      pwayl_damage_region_set_full (repair_damage);
      return false;
    }

  for (int i = 0; i < age - 1; ++i)
    {
      if (!pwayl_damage_region_valid (&out->damage_history[i]))
	{
	  pwayl_damage_region_set_full (repair_damage);
	  return false;
	}

      pwayl_damage_region_add_region (out, repair_damage,
				   &out->damage_history[i]);
      if (pwayl_damage_region_is_full (repair_damage))
	return false;
    }

  return !pwayl_damage_region_is_full (repair_damage);
}

static void
pwayl_blit_damage_rect (struct pwayl_frame_output *out,
		     const struct pwayl_damage_rect *damage)
{
  int x1 = damage->x;
  int y1 = out->render_height - damage->y - damage->height;
  int x2 = damage->x + damage->width;
  int y2 = out->render_height - damage->y;

  glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render_fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, 0);
  glBlitFramebuffer (x1, y1, x2, y2, x1, y1, x2, y2,
		     GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

static void
pwayl_blit_damage_region (struct pwayl_frame_output *out,
		       const struct pwayl_damage_region *damage)
{
  if (damage->full)
    {
      struct pwayl_damage_rect full;
      pwayl_damage_rect_set_full (out, &full);
      pwayl_blit_damage_rect (out, &full);
      return;
    }

  for (int i = 0; i < damage->nrects; ++i)
    pwayl_blit_damage_rect (out, &damage->rects[i]);
}

static bool
pwayl_swap_buffers (struct pwayl_frame_output *out,
		 const struct pwayl_damage_region *damage, bool use_damage)
{
  EGLDisplay egl_dpy = out->display_info->skia.egl_dpy;

  if (use_damage)
    {
      EGLint rects[PWAYL_DAMAGE_REGION_MAX_RECTS * 4];

      eassert (!damage->full);
      eassert (damage->nrects > 0);
      for (int i = 0; i < damage->nrects; ++i)
	{
	  const struct pwayl_damage_rect *rect = &damage->rects[i];
	  rects[i * 4] = rect->x;
	  rects[i * 4 + 1] = out->render_height - rect->y - rect->height;
	  rects[i * 4 + 2] = rect->width;
	  rects[i * 4 + 3] = rect->height;
	}

      if (out->display_info->skia.egl_swap_buffers_with_damage_ext
	  && eglSwapBuffersWithDamageEXT (egl_dpy, out->skia.egl_surface,
					  rects, damage->nrects))
	return true;
      if (out->display_info->skia.egl_swap_buffers_with_damage_khr
	  && eglSwapBuffersWithDamageKHR (egl_dpy, out->skia.egl_surface,
					  rects, damage->nrects))
	return true;
      return false;
    }

  return eglSwapBuffers (egl_dpy, out->skia.egl_surface);
}

static bool
pwayl_egl_surface_size (struct pwayl_frame_output *out, EGLint *width,
		     EGLint *height)
{
  EGLDisplay egl_dpy;

  if (!out || !out->display_info || out->skia.egl_surface == EGL_NO_SURFACE)
    return false;

  egl_dpy = out->display_info->skia.egl_dpy;
  return (eglQuerySurface (egl_dpy, out->skia.egl_surface, EGL_WIDTH, width)
	  && eglQuerySurface (egl_dpy, out->skia.egl_surface, EGL_HEIGHT,
			      height));
}

static bool
pwayl_recreate_egl_surface_for_render_target (struct pwayl_frame_output *);

static bool
pwayl_ensure_egl_window_size (struct pwayl_frame_output *out)
{
  int attached_width = 0;
  int attached_height = 0;
  EGLint egl_width = 0;
  EGLint egl_height = 0;
  bool egl_size_known;

  if (!out || !out->skia.egl_window
      || out->render_width <= 0 || out->render_height <= 0)
    return true;

  /* The EGL window/surface size can only change through the backend's
     own resize and surface-recreation paths, which clear this flag;
     once validated, the wl_egl_window and eglQuerySurface round trips
     below are skipped on every subsequent present.  */
  if (out->skia.egl_size_valid)
    return true;

  wl_egl_window_get_attached_size (out->skia.egl_window, &attached_width,
				   &attached_height);
  egl_size_known = pwayl_egl_surface_size (out, &egl_width, &egl_height);
  if (attached_width == out->render_width
      && attached_height == out->render_height
      && egl_size_known
      && egl_width == out->render_width
      && egl_height == out->render_height)
    {
      out->skia.egl_size_valid = true;
      return true;
    }

  /* wl_egl_window_resize does not always update an already-created window
     EGLSurface before the next swap.  If the EGL drawable itself is stale,
     refresh the native window surface so this present posts a correctly
     sized buffer.  */
  if (!egl_size_known
      || egl_width != out->render_width
      || egl_height != out->render_height)
    {
      if (!pwayl_recreate_egl_surface_for_render_target (out))
	return false;
      out->skia.egl_size_valid = true;
      return true;
    }

  wl_egl_window_resize (out->skia.egl_window, out->render_width,
			out->render_height, 0, 0);
  pwayl_invalidate_presented_state (out);
  out->skia.egl_size_valid = true;
  return true;
}

static bool
pwayl_recreate_egl_surface_for_render_target (struct pwayl_frame_output *out)
{
  struct pwayl_display_info *dpyinfo;
  struct wl_egl_window *old_window;
  struct wl_egl_window *new_window = NULL;
  EGLSurface old_surface;
  EGLSurface new_surface = EGL_NO_SURFACE;

  if (!out || !out->display_info || !out->surface || !out->skia.egl_context
      || out->render_width <= 0 || out->render_height <= 0)
    return false;

  dpyinfo = out->display_info;
  old_window = out->skia.egl_window;
  old_surface = out->skia.egl_surface;

  /* Stage the replacement before publishing it, so allocation or EGL
     failures leave the previous drawable usable.  */
  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
		       EGL_NO_CONTEXT))
    return false;

  new_window = wl_egl_window_create (out->surface, out->render_width,
				     out->render_height);
  if (!new_window)
    goto fail;

  new_surface
    = eglCreateWindowSurface (dpyinfo->skia.egl_dpy, dpyinfo->skia.egl_config,
			      (EGLNativeWindowType) new_window, NULL);
  if (new_surface == EGL_NO_SURFACE)
    goto fail;

  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, new_surface, new_surface,
		       out->skia.egl_context))
    goto fail;

  out->skia.egl_window = new_window;
  out->skia.egl_surface = new_surface;
  out->skia.swap_interval_set = false;
  out->skia.egl_size_valid = false;
  new_window = NULL;
  new_surface = EGL_NO_SURFACE;

  if (old_surface != EGL_NO_SURFACE)
    eglDestroySurface (dpyinfo->skia.egl_dpy, old_surface);
  if (old_window)
    wl_egl_window_destroy (old_window);

  pwayl_update_opaque_region (out, out->render_width, out->render_height);
  pwayl_invalidate_presented_state (out);
  pwayl_mark_skia_gl_state_dirty (out);
  return true;

 fail:
  if (new_surface != EGL_NO_SURFACE)
    eglDestroySurface (dpyinfo->skia.egl_dpy, new_surface);
  if (new_window)
    wl_egl_window_destroy (new_window);
  if (old_surface != EGL_NO_SURFACE)
    eglMakeCurrent (dpyinfo->skia.egl_dpy, old_surface, old_surface,
		    out->skia.egl_context);
  return false;
}

void
pwayl_present_transaction_draw_back_buffer
  (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  /* Render any pending Skia ops into our persistent framebuffer.  A
     present whose only change is the cursor overlay has recorded no
     canvas ops since the previous flush (RENDER_DIRTY is not cleared
     until the transaction commits), so the flush -- a GL pipeline
     sync point via flushAndSubmit/glGetError even with an empty DAG --
     and the graveyard drain (no draws, no new evictions) are skipped.  */
  if (out->render_dirty)
    {
      emacs_skia_surface_flush (out->skia.surface);

      /* The draws just submitted were the last possible borrowers on
	 this frame of textures evicted from the GPU cache during this
	 redisplay; the drain flushes any other frames with pending
	 recordings before deleting the parked GL objects.  Skip it
	 before the first present: restoring a window-surface binding
	 after the share-context switch can crash Mesa's buffer
	 revalidation then (see
	 pwayl_display_gpu_resource_cache_image_texture).  */
      if (out->surface_mapped)
	pwayl_display_gpu_resource_cache_drain_graveyard (out->display_info,
						       out);
    }

  tx->use_damage_swap
    = pwayl_back_buffer_repair_damage (tx->frame, &tx->frame_damage,
				    &tx->repair_damage);

  /* Copy the persistent framebuffer to the window's (volatile) back
     buffer, then post.  This decouples Emacs's incremental redisplay from
     the swapchain, whose back buffer is undefined after each swap.  Skia
     leaves the scissor test enabled with the last glyph string's clip
     box; glBlitFramebuffer honours the scissor on the destination, so it
     must be disabled or only that box would be copied.  */
  glDisable (GL_SCISSOR_TEST);
  if (tx->alpha < 1.0 && pwayl_alpha_blit_framebuffer (tx->frame, tx->alpha))
    pwayl_damage_region_set_full (&tx->repair_damage);
  else
    pwayl_blit_damage_region (out, &tx->repair_damage);
  pwayl_note_present_draw (out, &tx->repair_damage);

  pwayl_draw_cursor_overlay (tx->frame);
}

bool
pwayl_present_transaction_swap (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  if (pwayl_swap_buffers (out, &tx->swap_damage, tx->use_swap_damage))
    {
      return true;
    }

  if (!tx->use_swap_damage)
    return false;

  pwayl_damage_region_set_full (&tx->repair_damage);
  pwayl_damage_region_set_full (&tx->swap_damage);
  glDisable (GL_SCISSOR_TEST);
  pwayl_blit_damage_region (out, &tx->repair_damage);
  pwayl_draw_cursor_overlay (tx->frame);
  bool swapped = pwayl_swap_buffers (out, &tx->swap_damage, false);
  return swapped;
}

/* Make F's EGL context current on its window surface and ensure the
   EGL window matches the frame's device-pixel render size.  The
   renderer half of pwayl_present_frame.  */
bool
pwayl_render_make_current_and_size (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  /* Skip the rebind when this context/surface pair is already current:
     Mesa takes the display lock and revalidates buffers even for a
     same-context eglMakeCurrent.  The eglGetCurrent* queries are
     client-side thread-local reads.  */
  if (eglGetCurrentContext () != out->skia.egl_context
      || eglGetCurrentSurface (EGL_DRAW) != out->skia.egl_surface
      || eglGetCurrentSurface (EGL_READ) != out->skia.egl_surface)
    {
      if (!eglMakeCurrent (out->display_info->skia.egl_dpy,
			   out->skia.egl_surface, out->skia.egl_surface,
			   out->skia.egl_context))
	{
	  return false;
	}
    }

  if (!pwayl_ensure_egl_window_size (out))
    return false;

  /* Present pacing belongs to the frame-callback logic in pwaylterm.c,
     not to EGL: with the default swap interval of 1, eglSwapBuffers
     blocks until the compositor consumes a buffer, which stalls
     redisplay whenever the compositor throttles an occluded surface.
     Apply the interval after the window sizing above, which may have
     recreated the EGL surface (a fresh surface reverts to interval 1
     and would block on its first swap).  */
  if (!out->skia.swap_interval_set)
    {
      eglSwapInterval (out->display_info->skia.egl_dpy, 0);
      out->skia.swap_interval_set = true;
    }

  return true;
}

void
pwayl_destroy_visible_bell_image (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out && out->skia.visible_bell_image)
    {
      emacs_skia_image_destroy (out->skia.visible_bell_image);
      out->skia.visible_bell_image = NULL;
    }
}

bool
pwayl_skia_make_current (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || !out->skia.egl_surface || !out->skia.egl_context
      || !out->skia.gl_context || !out->skia.surface || !out->skia.canvas)
    return false;

  if (!eglMakeCurrent (out->display_info->skia.egl_dpy, out->skia.egl_surface,
		       out->skia.egl_surface, out->skia.egl_context))
    return false;

  if (out->skia.gl_state_dirty)
    {
      emacs_skia_gl_context_reset (out->skia.gl_context);
      out->skia.gl_state_dirty = false;
    }

  if (!out->skia.paint)
    out->skia.paint = emacs_skia_paint_create ();

  return out->skia.paint != NULL;
}

bool
pwayl_draw_visible_bell_image (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  emacs_skia_rect_t dst;

  if (!out || !out->skia.visible_bell_image || !out->skia.canvas)
    return false;

  dst = (emacs_skia_rect_t) { 0, 0,
			      (float) FRAME_PIXEL_WIDTH (f),
			      (float) FRAME_PIXEL_HEIGHT (f) };
  emacs_skia_canvas_draw_image_rect (out->skia.canvas,
				     out->skia.visible_bell_image,
				     NULL, &dst, true, NULL);
  pwayl_note_full_damage (f);
  return true;
}

static void
pwayl_gl_clear_logical_rect (struct frame *f, unsigned long color,
			  int x, int y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_rect rect;
  int rx, ry, rw, rh;

  if (!out || !out->cursor_overlay_visible
      || !pwayl_intersect_rects (x, y, width, height,
			      out->cursor_overlay_clip_x,
			      out->cursor_overlay_clip_y,
			      out->cursor_overlay_clip_width,
			      out->cursor_overlay_clip_height,
			      &rx, &ry, &rw, &rh))
    return;

  if (!pwayl_logical_rect_to_device_rect (out, &rect, rx, ry, rw, rh))
    return;

  glScissor (rect.x, out->render_height - rect.y - rect.height,
	     rect.width, rect.height);
  GLfloat alpha = (GLfloat) pwayl_frame_alpha (f);
  glClearColor ((RED_FROM_ULONG (color) / 255.0f) * alpha,
		(GREEN_FROM_ULONG (color) / 255.0f) * alpha,
		(BLUE_FROM_ULONG (color) / 255.0f) * alpha, alpha);
  glClear (GL_COLOR_BUFFER_BIT);
}

static void
pwayl_draw_cursor_overlay (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || !out->cursor_overlay_visible)
    return;

  int x = out->cursor_overlay_x;
  int y = out->cursor_overlay_y;
  int width = out->cursor_overlay_width;
  int height = out->cursor_overlay_height;
  unsigned long color = out->cursor_overlay_color;

  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, 0);
  glDisable (GL_BLEND);
  glDisable (GL_DEPTH_TEST);
  glDisable (GL_STENCIL_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glEnable (GL_SCISSOR_TEST);

  switch (out->cursor_overlay_type)
    {
    case HOLLOW_BOX_CURSOR:
      pwayl_gl_clear_logical_rect (f, color, x, y, width, 1);
      if (height > 1)
	pwayl_gl_clear_logical_rect (f, color, x, y + height - 1, width, 1);
      pwayl_gl_clear_logical_rect (f, color, x, y, 1, height);
      if (width > 1)
	pwayl_gl_clear_logical_rect (f, color, x + width - 1, y, 1, height);
      break;

    case BAR_CURSOR:
    case HBAR_CURSOR:
      pwayl_gl_clear_logical_rect (f, color, x, y, width, height);
      break;

    default:
      break;
    }

  glDisable (GL_SCISSOR_TEST);
}

static void
pwayl_note_copy_area_path (struct pwayl_frame_output *out,
			const struct pwayl_damage_rect *dst_rect,
			bool gl_path, bool success)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  if (!out)
    return;

  if (success)
    {
      if (gl_path)
	out->copy_area_gl_count++;
      else
	out->copy_area_fallback_count++;

      if (dst_rect && dst_rect->valid)
	{
	  out->copy_area_last_x = dst_rect->x;
	  out->copy_area_last_y = dst_rect->y;
	  out->copy_area_last_width = dst_rect->width;
	  out->copy_area_last_height = dst_rect->height;
	}
    }
  else
    out->copy_area_failure_count++;
#else
  (void) out;
  (void) dst_rect;
  (void) gl_path;
  (void) success;
#endif
}

/* Record a clean copy decline: the per-edge device snapping refused the
   copy (mismatched sizes at a fractional scale, or a rect outside the
   render target), so the caller repaints instead.  Distinct from a copy
   failure, which is an unexpected GL/Skia error.  */
static void
pwayl_note_copy_area_declined (struct pwayl_frame_output *out)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  if (out)
    out->copy_area_declined_count++;
#else
  (void) out;
#endif
}

static bool
pwayl_copy_surface_area_gl (struct frame *f, int src_x, int src_y,
			 int dst_x, int dst_y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo;
  struct pwayl_fbo_bindings saved_fbo;
  struct pwayl_damage_rect src_rect, dst_rect;
  bool batched;
  bool ok = true;

  if (width <= 0 || height <= 0)
    return true;

  if (!out || !out->skia.surface || !out->skia.render_fbo
      || !out->skia.egl_surface || !out->skia.egl_context)
    return false;

  /* A false result means the copy must not happen (degenerate device
     size, or mismatched per-edge snapping at a fractional scale); the
     caller falls back to redrawing.  */
  if (!pwayl_copy_surface_area_device_rects (out, src_x, src_y, dst_x, dst_y,
					  width, height, &src_rect, &dst_rect))
    return false;

  if (src_rect.x < 0 || src_rect.y < 0
      || src_rect.x + src_rect.width > out->render_width
      || src_rect.y + src_rect.height > out->render_height
      || dst_rect.x < 0 || dst_rect.y < 0
      || dst_rect.x + dst_rect.width > out->render_width
      || dst_rect.y + dst_rect.height > out->render_height)
    return false;

  dpyinfo = out->display_info;
  batched = out->skia.copy_batch_active;
  if (!batched || !out->skia.copy_batch_ready)
    {
      if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
			   out->skia.egl_surface, out->skia.egl_context))
	return false;

      if (out->skia.gl_context && out->skia.gl_state_dirty)
	{
	  emacs_skia_gl_context_reset (out->skia.gl_context);
	  out->skia.gl_state_dirty = false;
	}

      /* Commit pending Skia draws before touching the render target
	 directly.  A window-update copy batch pays this once for all
	 scroll copies that happen before normal Skia drawing resumes.  */
      emacs_skia_surface_flush (out->skia.surface);

#ifdef PWAYL_SKIA_TEST_HOOKS
      out->copy_area_prepare_count++;
#endif
      if (batched)
	out->skia.copy_batch_ready = true;
    }

  if (!pwayl_ensure_copy_scratch_framebuffer (out, src_rect.width,
					   src_rect.height))
    {
      if (batched)
	pwayl_finish_copy_batch (out);
      return false;
    }

  pwayl_save_fbo_bindings (&saved_fbo);

  /* Skia may leave GL scissor enabled for its last canvas clip; raw
     framebuffer blits must copy the whole requested rectangle.  The FBO
     restore below marks Skia GL state dirty, so the next Skia draw will
     reset context state.  */
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDisable (GL_SCISSOR_TEST);

  pwayl_clear_gl_errors ();
  glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render_fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.copy_fbo);
  glBlitFramebuffer (src_rect.x,
		     out->render_height - src_rect.y - src_rect.height,
		     src_rect.x + src_rect.width,
		     out->render_height - src_rect.y,
		     0, 0, src_rect.width, src_rect.height,
		     GL_COLOR_BUFFER_BIT, GL_NEAREST);
  if (pwayl_check_gl_error ("copy source blit"))
    {
      ok = false;
      goto out;
    }

  glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.copy_fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.render_fbo);
  glBlitFramebuffer (0, 0, src_rect.width, src_rect.height,
		     dst_rect.x,
		     out->render_height - dst_rect.y - dst_rect.height,
		     dst_rect.x + dst_rect.width,
		     out->render_height - dst_rect.y,
		     GL_COLOR_BUFFER_BIT, GL_NEAREST);
  if (pwayl_check_gl_error ("copy destination blit"))
    ok = false;

 out:
  pwayl_restore_fbo_bindings (out, &saved_fbo);
  if (!ok && batched)
    pwayl_finish_copy_batch (out);
  if (ok)
    {
      pwayl_note_device_damage_rect (f, &dst_rect);
      pwayl_note_copy_area_path (out, &dst_rect, true, true);
    }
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
  return emacs_skia_surface_read_pixels (FRAME_SKIA_SURFACE (f), rect->x,
					 rect->y, rect->width, rect->height,
					 pixels, stride);
}

bool
pwayl_copy_surface_area (struct frame *f, int src_x, int src_y,
		      int dst_x, int dst_y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  emacs_skia_surface_t *surface = FRAME_SKIA_SURFACE (f);
  emacs_skia_canvas_t *canvas;

  if (pwayl_copy_surface_area_gl (f, src_x, src_y, dst_x, dst_y,
			       width, height))
    return true;

  if (!surface)
    {
      pwayl_note_copy_area_path (out, NULL, false, false);
      return false;
    }

  if (!out || !out->skia.egl_surface || !out->skia.egl_context
      || !eglMakeCurrent (out->display_info->skia.egl_dpy,
			  out->skia.egl_surface, out->skia.egl_surface,
			  out->skia.egl_context))
    {
      pwayl_note_copy_area_path (out, NULL, false, false);
      return false;
    }

  canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    {
      pwayl_note_copy_area_path (out, NULL, false, false);
      return false;
    }

  /* Commit pending draws so the snapshot reflects current pixels.  */
  emacs_skia_surface_flush (surface);

  /* The snapshot reads the surface's backing store in device pixels.
     Use the shared per-edge snapping (and its size-mismatch decline)
     so this path never produces the one-pixel seams the GL path
     refuses; also require the copy to stay within the render target.  */
  double scale = out->scale > 0.0 ? out->scale : 1.0;
  struct pwayl_damage_rect src_rect, dst_rect;
  bool copied = false;
  bool declined
    = !(pwayl_copy_surface_area_device_rects (out, src_x, src_y, dst_x, dst_y,
					   width, height, &src_rect, &dst_rect)
	&& src_rect.x >= 0 && src_rect.y >= 0
	&& src_rect.x + src_rect.width <= out->render_width
	&& src_rect.y + src_rect.height <= out->render_height
	&& dst_rect.x >= 0 && dst_rect.y >= 0
	&& dst_rect.x + dst_rect.width <= out->render_width
	&& dst_rect.y + dst_rect.height <= out->render_height);

  if (!declined)
    {
      int src_left = src_rect.x, src_top = src_rect.y;
      int src_right = src_rect.x + src_rect.width;
      int src_bottom = src_rect.y + src_rect.height;
      int dst_left = dst_rect.x, dst_top = dst_rect.y;
      int dst_right = dst_rect.x + dst_rect.width;
      int dst_bottom = dst_rect.y + dst_rect.height;
      emacs_skia_irect_t src_irect
	= { src_left, src_top, src_right, src_bottom };
      emacs_skia_image_t *snapshot
	= emacs_skia_surface_make_image_snapshot (surface, &src_irect);
      if (snapshot)
	{
	  emacs_skia_paint_t *paint = FRAME_SKIA_PAINT (f);

	  /* Full replacement, no blending or leftover dash/shader state.  */
	  emacs_skia_paint_set_image_shader (paint, NULL);
	  emacs_skia_paint_set_dash (paint, NULL, 0, 0.0f);
	  emacs_skia_paint_set_color (paint,
				      EMACS_SKIA_COLOR_RGB (255, 255, 255));
	  emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC);
	  emacs_skia_paint_set_stroke (paint, false);

	  emacs_skia_rect_t dst
	    = { dst_left / scale, dst_top / scale,
		dst_right / scale, dst_bottom / scale };
	  emacs_skia_canvas_draw_image_rect (canvas, snapshot, NULL, &dst,
					     false, paint);
	  emacs_skia_paint_set_blend_mode (paint,
					   EMACS_SKIA_BLEND_SRC_OVER);
	  emacs_skia_image_destroy (snapshot);
	  pwayl_note_device_damage (f, dst_left, dst_top,
				 dst_right - dst_left,
				 dst_bottom - dst_top);
	  pwayl_note_copy_area_path (out, &dst_rect, false, true);
	  copied = true;
	}
    }

  pwayl_end_skia_clip (f);
  if (!copied)
    {
      /* A snapping decline is a clean, intended outcome (the caller
	 repaints); only an actual snapshot/draw error is a failure.  */
      if (declined)
	pwayl_note_copy_area_declined (out);
      else
	pwayl_note_copy_area_path (out, NULL, false, false);
    }
  return copied;
}

static void
pwayl_clear_resize_target (struct frame *f, unsigned int fbo)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  unsigned long bg = FRAME_BACKGROUND_PIXEL (f);
  float alpha = out->render_has_alpha ? (float) f->alpha_background : 1.0f;

  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, fbo);
  glClearColor (((bg >> 16) & 0xff) / 255.0f,
		((bg >> 8) & 0xff) / 255.0f,
		(bg & 0xff) / 255.0f, alpha);
  glClear (GL_COLOR_BUFFER_BIT);
}

static void
pwayl_preserve_resize_contents (struct frame *f, unsigned int old_fbo,
			     int old_width, int old_height,
			     bool same_attachment,
			     unsigned int new_fbo,
			     int new_width, int new_height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  GLint saved_read_fbo = 0;
  GLint saved_draw_fbo = 0;
  GLboolean saved_scissor = GL_FALSE;
  GLboolean saved_color_mask[4];
  GLfloat saved_clear_color[4];
  int copy_width = min (old_width, new_width);
  int copy_height = min (old_height, new_height);
  bool staged = false;

  glGetIntegerv (GL_READ_FRAMEBUFFER_BINDING, &saved_read_fbo);
  glGetIntegerv (GL_DRAW_FRAMEBUFFER_BINDING, &saved_draw_fbo);
  saved_scissor = glIsEnabled (GL_SCISSOR_TEST);
  glGetBooleanv (GL_COLOR_WRITEMASK, saved_color_mask);
  glGetFloatv (GL_COLOR_CLEAR_VALUE, saved_clear_color);

  glDisable (GL_SCISSOR_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  /* When both framebuffers share the color attachment (grow-only
     resize), a direct blit would be a same-texture feedback loop;
     stage the preserved region through the copy scratch texture
     before clearing.  */
  if (same_attachment && old_fbo && copy_width > 0 && copy_height > 0
      && pwayl_ensure_copy_scratch_framebuffer (out, copy_width, copy_height))
    {
      glBindFramebuffer (GL_READ_FRAMEBUFFER, old_fbo);
      glBindFramebuffer (GL_DRAW_FRAMEBUFFER, out->skia.copy_fbo);
      glBlitFramebuffer (0, old_height - copy_height,
			 copy_width, old_height,
			 0, 0, copy_width, copy_height,
			 GL_COLOR_BUFFER_BIT, GL_NEAREST);
      staged = true;
    }

  glDisable (GL_SCISSOR_TEST);
  glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  pwayl_clear_resize_target (f, new_fbo);

  if (staged)
    {
      glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.copy_fbo);
      glBindFramebuffer (GL_DRAW_FRAMEBUFFER, new_fbo);
      glBlitFramebuffer (0, 0, copy_width, copy_height,
			 0, new_height - copy_height,
			 copy_width, new_height,
			 GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
  else if (!same_attachment && old_fbo && copy_width > 0 && copy_height > 0)
    {
      glBindFramebuffer (GL_READ_FRAMEBUFFER, old_fbo);
      glBindFramebuffer (GL_DRAW_FRAMEBUFFER, new_fbo);
      glBlitFramebuffer (0, old_height - copy_height,
			 copy_width, old_height,
			 0, new_height - copy_height,
			 copy_width, new_height,
			 GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

  glClearColor (saved_clear_color[0], saved_clear_color[1],
		saved_clear_color[2], saved_clear_color[3]);
  glColorMask (saved_color_mask[0], saved_color_mask[1],
	       saved_color_mask[2], saved_color_mask[3]);
  if (saved_scissor)
    glEnable (GL_SCISSOR_TEST);
  glBindFramebuffer (GL_READ_FRAMEBUFFER, saved_read_fbo);
  glBindFramebuffer (GL_DRAW_FRAMEBUFFER, saved_draw_fbo);
}

/* Resize the EGL window, persistent framebuffer and Skia surface of F to
   WIDTH x HEIGHT device pixels.  No-op if already that size.  */
bool
pwayl_resize_surface (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo;

  if (!out || !out->display_info || !out->skia.egl_surface
      || !out->skia.egl_context
      || width <= 0 || height <= 0)
    return false;

  dpyinfo = out->display_info;
  width = pwayl_clamp_render_target_size (dpyinfo, width);
  height = pwayl_clamp_render_target_size (dpyinfo, height);

  if (width == out->render_width && height == out->render_height)
    return true;

  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
		       out->skia.egl_surface, out->skia.egl_context))
    return false;

  /* Build the new framebuffer + Skia surface BEFORE tearing down the old
     ones.  If we deleted first, glGenFramebuffers would re-hand-out the
     just-freed id, and Skia's GrDirectContext still caches a render target
     for that id at the old size -- the collision left the new surface
     rendering black.  Keeping the old objects alive forces fresh ids.  */
  unsigned int old_fbo = out->skia.render_fbo;
  unsigned int old_tex = out->skia.render_color_tex;
  unsigned int old_rb = out->skia.render_stencil_rb;
  int old_tex_width = out->skia.render_tex_width;
  int old_tex_height = out->skia.render_tex_height;
  bool old_has_alpha = out->render_has_alpha;
  int old_width = out->render_width;
  int old_height = out->render_height;
  emacs_skia_surface_t *old_surface = out->skia.surface;
  bool new_has_alpha = pwayl_frame_needs_buffer_alpha (f);

  /* Grow-only fast path: when the new size still fits the allocated
     attachments (and the format is unchanged), reuse them and recreate
     only the FBO container -- under a fresh id, for the Skia reason
     above -- instead of reallocating the large texture/renderbuffer on
     every live-resize step.  */
  bool reuse = (old_fbo && old_tex && old_rb
		&& old_has_alpha == new_has_alpha
		&& width <= old_tex_width && height <= old_tex_height);

  wl_egl_window_resize (out->skia.egl_window, width, height, 0, 0);
  /* Revalidate the EGL drawable size at the next present, also when a
     failure below rolls the render target back to the old size.  */
  out->skia.egl_size_valid = false;
  out->render_has_alpha = new_has_alpha;
  pwayl_update_opaque_region (out, width, height);

  if (reuse)
    {
      unsigned int new_fbo = 0;

      glGenFramebuffers (1, &new_fbo);
      glBindFramebuffer (GL_FRAMEBUFFER, new_fbo);
      glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			      GL_TEXTURE_2D, old_tex, 0);
      glFramebufferRenderbuffer (GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
				 GL_RENDERBUFFER, old_rb);
      if (glCheckFramebufferStatus (GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
	  if (new_fbo)
	    glDeleteFramebuffers (1, &new_fbo);
	  reuse = false;
	}
      else
	out->skia.render_fbo = new_fbo;
    }

  if (!reuse)
    {
      /* Zero the fields so pwayl_create_render_target allocates fresh
	 ids.  */
      out->skia.render_fbo = out->skia.render_color_tex
	= out->skia.render_stencil_rb = 0;
      if (!pwayl_create_render_target (out, width, height))
	{
	  /* Roll back to the old objects on failure.  */
	  out->skia.render_fbo = old_fbo;
	  out->skia.render_color_tex = old_tex;
	  out->skia.render_stencil_rb = old_rb;
	  out->skia.render_tex_width = old_tex_width;
	  out->skia.render_tex_height = old_tex_height;
	  out->render_has_alpha = old_has_alpha;
	pwayl_update_opaque_region (out, out->render_width,
				    out->render_height);
	  return false;
	}
    }

  emacs_skia_surface_t *new_surface
    = pwayl_create_skia_surface_for_render_target (out, width, height);
  if (!new_surface)
    {
      if (reuse)
	glDeleteFramebuffers (1, &out->skia.render_fbo);
      else
	pwayl_destroy_render_target (out);
      out->skia.render_fbo = old_fbo;
      out->skia.render_color_tex = old_tex;
      out->skia.render_stencil_rb = old_rb;
      out->skia.render_tex_width = old_tex_width;
      out->skia.render_tex_height = old_tex_height;
      out->render_has_alpha = old_has_alpha;
      out->skia.surface = old_surface;
      out->skia.canvas = old_surface
	? emacs_skia_surface_get_canvas (old_surface) : NULL;
      pwayl_update_opaque_region (out, out->render_width, out->render_height);
      return false;
    }
  out->skia.surface = new_surface;
  out->skia.canvas = emacs_skia_surface_get_canvas (new_surface);
  pwayl_preserve_resize_contents (f, old_fbo, old_width, old_height, reuse,
			       out->skia.render_fbo, width, height);
  out->render_width = width;
  out->render_height = height;
  out->damage.full = true;
  out->damage.nrects = 0;
  out->render_dirty = true;
  out->cursor_overlay_visible = false;
  pwayl_invalidate_presented_state (out);
  emacs_skia_gl_context_reset (out->skia.gl_context);

  /* Now it is safe to release the old objects (in the reuse case only
     the old FBO container; the attachments live on).  */
  if (old_surface)
    emacs_skia_surface_destroy (old_surface);
  if (old_fbo)
    {
      glDeleteFramebuffers (1, &old_fbo);
      if (!reuse)
	{
	  glDeleteTextures (1, &old_tex);
	  glDeleteRenderbuffers (1, &old_rb);
	}
    }
  emacs_skia_gl_context_reset (out->skia.gl_context);
  return true;
}

static EGLContext
pwayl_create_frame_egl_context (struct pwayl_display_info *dpyinfo)
{
  EGLContext share_context
    = dpyinfo->skia.egl_context_sharing_failed ? EGL_NO_CONTEXT
      : dpyinfo->skia.egl_share_context;
  EGLContext context
    = eglCreateContext (dpyinfo->skia.egl_dpy, dpyinfo->skia.egl_config,
			share_context, NULL);

  if (context == EGL_NO_CONTEXT && share_context != EGL_NO_CONTEXT)
    {
      dpyinfo->skia.egl_context_sharing_failed = true;
      /* The cached GPU textures live in the share group this frame (and
	 all future ones) can no longer join; release them now instead
	 of stranding them until display teardown.  */
      pwayl_display_gpu_resource_cache_flush (dpyinfo);
      context = eglCreateContext (dpyinfo->skia.egl_dpy,
				  dpyinfo->skia.egl_config, EGL_NO_CONTEXT,
				  NULL);
    }

  return context;
}

/* Create the EGL window, EGL surface/context, persistent render
   framebuffer and Skia surface for F at WIDTH x HEIGHT device
   pixels.  The renderer half of pwayl_make_surface; the wl_surface/xdg
   wiring stays in pwaylfns.c.  */
bool
pwayl_render_create_frame_target (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  out->skia.egl_window = wl_egl_window_create (out->surface, width, height);
  if (!out->skia.egl_window)
    return false;

  out->render_has_alpha = pwayl_frame_needs_buffer_alpha (f);
  pwayl_update_opaque_region (out, width, height);
  out->skia.egl_surface
    = eglCreateWindowSurface (dpyinfo->skia.egl_dpy,
			      dpyinfo->skia.egl_config,
			      (EGLNativeWindowType) out->skia.egl_window,
			      NULL);
  if (out->skia.egl_surface == EGL_NO_SURFACE)
    return false;
  out->skia.egl_context = pwayl_create_frame_egl_context (dpyinfo);
  if (out->skia.egl_context == EGL_NO_CONTEXT)
    return false;
  if (!eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
		       out->skia.egl_surface, out->skia.egl_context))
    return false;

  out->skia.gl_context = emacs_skia_gl_context_create_native ();
  if (!out->skia.gl_context)
    return false;

  /* Now that a GL context is current the render-target size limit is
     known; clamp the buffer so an oversized compositor configure yields
     a usable (partially rendered) frame instead of a dead one.  */
  pwayl_query_render_target_limits (dpyinfo);
  if (width > pwayl_clamp_render_target_size (dpyinfo, width)
      || height > pwayl_clamp_render_target_size (dpyinfo, height))
    {
      width = pwayl_clamp_render_target_size (dpyinfo, width);
      height = pwayl_clamp_render_target_size (dpyinfo, height);
      wl_egl_window_resize (out->skia.egl_window, width, height, 0, 0);
    }

  /* Render into a persistent framebuffer we own, not the volatile window
     back buffer; pwayl_present_frame blits it to the window on each swap.  */
  out->render_width = width;
  out->render_height = height;
  if (!pwayl_create_render_target (out, width, height))
    return false;

  out->skia.surface = pwayl_create_skia_surface_for_render_target (out, width,
								height);
  if (!out->skia.surface)
    return false;
  out->skia.canvas = emacs_skia_surface_get_canvas (out->skia.surface);
  return true;
}

/* Tear down F's EGL/Skia rendering objects: contexts, surfaces, the
   EGL window and the persistent render framebuffer.  The renderer
   half of pwayl_destroy_window; the order of operations relative to the
   surrounding neutral teardown must be preserved.  */
void
pwayl_render_destroy_frame_target (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  bool have_current = (out->skia.egl_surface != EGL_NO_SURFACE
		       && out->skia.egl_context != EGL_NO_CONTEXT
		       && eglMakeCurrent (dpyinfo->skia.egl_dpy,
					  out->skia.egl_surface,
					  out->skia.egl_surface,
					  out->skia.egl_context));
  bool share_current = false;

  if (!have_current)
    {
      if (out->skia.gl_context)
	emacs_skia_gl_context_abandon (out->skia.gl_context);
      /* The frame context cannot be made current (e.g. its surface is
	 gone), but its shared objects -- textures, renderbuffers, the
	 alpha-blit program and buffer -- can still be deleted from the
	 display share context.  Container objects (FBOs, the VAO) are
	 per-context; their ids are silently ignored there and die with
	 the defunct context.  */
      share_current = pwayl_make_display_share_context_current (dpyinfo);
    }

  if (out->skia.surface)
    emacs_skia_surface_destroy (out->skia.surface);
  /* The canvas is owned by the surface just destroyed.  */
  out->skia.surface = NULL;
  out->skia.canvas = NULL;
  if (have_current || share_current)
    {
      pwayl_destroy_alpha_blit (out);
      pwayl_destroy_copy_scratch (out);
      pwayl_destroy_render_target (out);
    }
  if (out->skia.gl_context)
    emacs_skia_gl_context_destroy (out->skia.gl_context);
  out->skia.gl_context = NULL;
  if (out->skia.paint)
    emacs_skia_paint_destroy (out->skia.paint);
  out->skia.paint = NULL;
  if (have_current || share_current)
    eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
		    EGL_NO_CONTEXT);

  if (out->skia.egl_surface)
    eglDestroySurface (dpyinfo->skia.egl_dpy, out->skia.egl_surface);
  out->skia.egl_surface = EGL_NO_SURFACE;
  if (out->skia.egl_context)
    eglDestroyContext (dpyinfo->skia.egl_dpy, out->skia.egl_context);
  out->skia.egl_context = EGL_NO_CONTEXT;
  if (out->skia.egl_window)
    wl_egl_window_destroy (out->skia.egl_window);
  out->skia.egl_window = NULL;
}

struct pwayl_skia_input_block_state
{
  bool blocked;
};

static void
pwayl_skia_unblock_input_unwind (void *arg)
{
  struct pwayl_skia_input_block_state *state = arg;

  if (state->blocked)
    unblock_input ();
}

static void
pwayl_skia_block_input_with_unwind (struct pwayl_skia_input_block_state *state)
{
  state->blocked = false;
  record_unwind_protect_ptr (pwayl_skia_unblock_input_unwind, state);
  block_input ();
  state->blocked = true;
}

static void
pwayl_skia_unblock_input (struct pwayl_skia_input_block_state *state)
{
  state->blocked = false;
  unblock_input ();
}

static void
pwayl_skia_maybe_quit (struct pwayl_skia_input_block_state *state)
{
  pwayl_skia_unblock_input (state);
  maybe_quit ();
  block_input ();
  state->blocked = true;
}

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
      size_t need = acc->size + size;
      size_t new_cap = acc->cap ? acc->cap : 65536;

      if (need < acc->size)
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
  emacs_skia_document_close (doc);
}

static void
pwayl_skia_svg_canvas_finish_unwind (void *canvas)
{
  emacs_skia_svg_canvas_finish (canvas);
}

static void
pwayl_skia_surface_destroy_unwind (void *surface)
{
  emacs_skia_surface_destroy (surface);
}

struct pwayl_skia_export_canvas_state
{
  struct frame *f;
  emacs_skia_canvas_t *saved_canvas;
  double saved_scale;
  bool saved_export_in_progress;
  bool saved_gl_state_dirty;
  bool saved_render_dirty;
  struct pwayl_damage_region saved_damage;
  bool saved_cursor_overlay_visible;
  enum text_cursor_kinds saved_cursor_overlay_type;
  int saved_cursor_overlay_x, saved_cursor_overlay_y;
  int saved_cursor_overlay_width, saved_cursor_overlay_height;
  int saved_cursor_overlay_clip_x, saved_cursor_overlay_clip_y;
  int saved_cursor_overlay_clip_width, saved_cursor_overlay_clip_height;
  int saved_cursor_overlay_cursor_width;
  unsigned long saved_cursor_overlay_color;
};

static void
pwayl_skia_restore_export_canvas (void *arg)
{
  struct pwayl_skia_export_canvas_state *state = arg;
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (state->f);

  out->skia.canvas = state->saved_canvas;
  out->scale = state->saved_scale;
  pwayl_skia_export_in_progress = state->saved_export_in_progress;
  out->skia.gl_state_dirty = state->saved_gl_state_dirty;
  out->render_dirty = state->saved_render_dirty;
  out->damage = state->saved_damage;
  out->cursor_overlay_visible = state->saved_cursor_overlay_visible;
  out->cursor_overlay_type = state->saved_cursor_overlay_type;
  out->cursor_overlay_x = state->saved_cursor_overlay_x;
  out->cursor_overlay_y = state->saved_cursor_overlay_y;
  out->cursor_overlay_width = state->saved_cursor_overlay_width;
  out->cursor_overlay_height = state->saved_cursor_overlay_height;
  out->cursor_overlay_clip_x = state->saved_cursor_overlay_clip_x;
  out->cursor_overlay_clip_y = state->saved_cursor_overlay_clip_y;
  out->cursor_overlay_clip_width = state->saved_cursor_overlay_clip_width;
  out->cursor_overlay_clip_height = state->saved_cursor_overlay_clip_height;
  out->cursor_overlay_cursor_width = state->saved_cursor_overlay_cursor_width;
  out->cursor_overlay_color = state->saved_cursor_overlay_color;
}

static void
pwayl_skia_export_frame_to_canvas (struct frame *f,
				   emacs_skia_canvas_t *canvas, int width,
				   int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_skia_export_canvas_state state
    = { .f = f,
	.saved_canvas = out->skia.canvas,
	.saved_scale = out->scale,
	.saved_export_in_progress = pwayl_skia_export_in_progress,
	.saved_gl_state_dirty = out->skia.gl_state_dirty,
	.saved_render_dirty = out->render_dirty,
	.saved_damage = out->damage,
	.saved_cursor_overlay_visible = out->cursor_overlay_visible,
	.saved_cursor_overlay_type = out->cursor_overlay_type,
	.saved_cursor_overlay_x = out->cursor_overlay_x,
	.saved_cursor_overlay_y = out->cursor_overlay_y,
	.saved_cursor_overlay_width = out->cursor_overlay_width,
	.saved_cursor_overlay_height = out->cursor_overlay_height,
	.saved_cursor_overlay_clip_x = out->cursor_overlay_clip_x,
	.saved_cursor_overlay_clip_y = out->cursor_overlay_clip_y,
	.saved_cursor_overlay_clip_width = out->cursor_overlay_clip_width,
	.saved_cursor_overlay_clip_height = out->cursor_overlay_clip_height,
	.saved_cursor_overlay_cursor_width
	  = out->cursor_overlay_cursor_width,
	.saved_cursor_overlay_color = out->cursor_overlay_color };
  specpdl_ref count = SPECPDL_INDEX ();

  record_unwind_protect_ptr (pwayl_skia_restore_export_canvas, &state);
  out->skia.canvas = canvas;
  out->scale = 1.0;
  pwayl_skia_export_in_progress = true;
  out->skia.gl_state_dirty = false;
  emacs_skia_canvas_clear (canvas, EMACS_SKIA_COLOR_RGB (255, 255, 255));
  expose_frame (f, 0, 0, width, height);
  unbind_to (count, Qnil);
}

Lisp_Object
pwayl_skia_export_frames (Lisp_Object frames, Lisp_Object type)
{
  Lisp_Object pdf = intern_c_string ("pdf");
  struct frame *f;
  int width, height;
  struct pwayl_skia_export_accumulator acc = { .buf = NULL };
  bool is_pdf = NILP (type) || EQ (type, pdf);
  bool is_svg = EQ (type, Qsvg);
  bool is_png = EQ (type, Qpng);
  struct pwayl_skia_input_block_state input_block;
  specpdl_ref count = SPECPDL_INDEX ();
  Lisp_Object result;

  record_unwind_protect_ptr (pwayl_skia_free_export_accumulator, &acc);

  if (!is_pdf && !is_svg && !is_png)
    error ("Skia export supports pdf, svg, and png types");
  if (is_pdf && !emacs_skia_has_pdf_support ())
    error ("Skia PDF export is not available in this build");
  if (is_svg && !emacs_skia_has_svg_support ())
    error ("Skia SVG export is not available in this build");
  if ((is_svg || is_png) && !NILP (XCDR (frames)))
    error ("SVG and PNG export cannot handle multiple frames");

  redisplay_preserve_echo_area (31);

  f = XFRAME (XCAR (frames));
  frames = XCDR (frames);
  width = FRAME_PIXEL_WIDTH (f);
  height = FRAME_PIXEL_HEIGHT (f);

  pwayl_skia_block_input_with_unwind (&input_block);

  if (is_pdf)
    {
      specpdl_ref doc_count;
      emacs_skia_document_t *doc
	= emacs_skia_document_create_pdf (pwayl_skia_accumulate_data, &acc);
      if (!doc)
	error ("Failed to create PDF document");

      doc_count = SPECPDL_INDEX ();
      record_unwind_protect_ptr (pwayl_skia_document_close_unwind, doc);

      while (true)
	{
	  emacs_skia_canvas_t *canvas
	    = emacs_skia_document_begin_page (doc, width, height);
	  if (!canvas)
	    error ("Failed to begin PDF page");

	  pwayl_skia_export_frame_to_canvas (f, canvas, width, height);
	  emacs_skia_document_end_page (doc);

	  if (NILP (frames))
	    break;

	  f = XFRAME (XCAR (frames));
	  frames = XCDR (frames);
	  width = FRAME_PIXEL_WIDTH (f);
	  height = FRAME_PIXEL_HEIGHT (f);

	  pwayl_skia_maybe_quit (&input_block);
	}

      unbind_to (doc_count, Qnil);
    }
  else if (is_svg)
    {
      specpdl_ref canvas_count;
      emacs_skia_canvas_t *canvas
	= emacs_skia_svg_canvas_create (pwayl_skia_accumulate_data,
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
      emacs_skia_surface_t *surface
	= emacs_skia_surface_create_raster (width, height);
      if (!surface)
	error ("Failed to create PNG surface");

      surface_count = SPECPDL_INDEX ();
      record_unwind_protect_ptr (pwayl_skia_surface_destroy_unwind, surface);

      emacs_skia_canvas_t *canvas = emacs_skia_surface_get_canvas (surface);
      if (!canvas)
	error ("Failed to get PNG canvas");

      pwayl_skia_export_frame_to_canvas (f, canvas, width, height);
      emacs_skia_surface_flush (surface);
      if (!emacs_skia_surface_write_to_png (surface,
					    pwayl_skia_accumulate_data, &acc))
	error ("Failed to encode PNG");

      unbind_to (surface_count, Qnil);
    }

  pwayl_skia_unblock_input (&input_block);

  if (acc.oom)
    memory_full (0);
  result = make_unibyte_string ((const char *) acc.buf, acc.size);
  return unbind_to (count, result);
}

/* Select an EGL config with 8 stencil bits (Skia clip masks need it).  */
bool
pwayl_init_egl (struct pwayl_display_info *dpyinfo)
{
  EGLint major, minor, n;
  static const EGLint config_attribs[] = {
    EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
    EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
    EGL_RED_SIZE, 8,
    EGL_GREEN_SIZE, 8,
    EGL_BLUE_SIZE, 8,
    EGL_ALPHA_SIZE, 8,
    EGL_STENCIL_SIZE, 8,
    EGL_NONE
  };

  /* Use the legacy eglGetDisplay (EGL 1.0): epoxy only exposes
     eglGetPlatformDisplay when the client advertises EGL 1.5, which is
     not guaranteed.  Mesa accepts a wl_display * here for the Wayland
     platform.  */
  dpyinfo->skia.egl_dpy
    = eglGetDisplay ((EGLNativeDisplayType) dpyinfo->display);
  if (dpyinfo->skia.egl_dpy == EGL_NO_DISPLAY)
    return false;
  if (!eglInitialize (dpyinfo->skia.egl_dpy, &major, &minor))
    {
      dpyinfo->skia.egl_dpy = EGL_NO_DISPLAY;
      return false;
    }
  if (!eglBindAPI (EGL_OPENGL_API))
    goto fail;
  if (!eglChooseConfig (dpyinfo->skia.egl_dpy, config_attribs,
			&dpyinfo->skia.egl_config, 1, &n)
      || n < 1)
    goto fail;
  dpyinfo->skia.egl_buffer_age
    = (epoxy_has_egl_extension (dpyinfo->skia.egl_dpy, "EGL_EXT_buffer_age")
       || epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
				   "EGL_KHR_partial_update"));
  dpyinfo->skia.egl_surfaceless_context
    = epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
			       "EGL_KHR_surfaceless_context");
  dpyinfo->skia.egl_swap_buffers_with_damage_ext
    = epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
			       "EGL_EXT_swap_buffers_with_damage");
  dpyinfo->skia.egl_swap_buffers_with_damage_khr
    = epoxy_has_egl_extension (dpyinfo->skia.egl_dpy,
			       "EGL_KHR_swap_buffers_with_damage");
  dpyinfo->skia.egl_share_context
    = eglCreateContext (dpyinfo->skia.egl_dpy, dpyinfo->skia.egl_config,
			EGL_NO_CONTEXT, NULL);
  if (dpyinfo->skia.egl_share_context == EGL_NO_CONTEXT)
    dpyinfo->skia.egl_context_sharing_failed = true;
  pwayl_display_gpu_resource_cache_init (dpyinfo);
  return true;

 fail:
  eglTerminate (dpyinfo->skia.egl_dpy);
  dpyinfo->skia.egl_dpy = EGL_NO_DISPLAY;
  return false;
}

/* Release DPYINFO's EGL display, share context and GPU resource
   cache.  The renderer half of pwayl_delete_terminal.  */
void
pwayl_render_release_display (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->skia.egl_dpy != EGL_NO_DISPLAY)
    {
      if (eglGetCurrentDisplay () == dpyinfo->skia.egl_dpy)
	eglMakeCurrent (dpyinfo->skia.egl_dpy, EGL_NO_SURFACE,
			EGL_NO_SURFACE, EGL_NO_CONTEXT);
      pwayl_display_gpu_resource_cache_destroy (dpyinfo);
      if (dpyinfo->skia.egl_share_context != EGL_NO_CONTEXT)
	{
	  eglDestroyContext (dpyinfo->skia.egl_dpy,
			     dpyinfo->skia.egl_share_context);
	  dpyinfo->skia.egl_share_context = EGL_NO_CONTEXT;
	}
      eglTerminate (dpyinfo->skia.egl_dpy);
      dpyinfo->skia.egl_dpy = EGL_NO_DISPLAY;
    }
}

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylskia-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */
