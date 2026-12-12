/* Renderer seam for the native Wayland window-system backend.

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

#ifndef PWAYLRENDER_H
#define PWAYLRENDER_H

#include <math.h>

/* This header separates the Wayland backend's renderer-neutral core
   (event loop, input, surfaces, selections, menus -- pwaylterm.c and
   friends) from the renderer that draws frame contents and presents
   them (currently Skia over EGL/GL -- pwaylskia.c).  The neutral core
   only manipulates the renderer through the state structs and
   functions declared here.  The renderer is chosen at compile time.  */

struct frame;
struct image;
struct window;
struct pwayl_display_info;
struct pwayl_frame_output;
struct wl_callback;

/* Damage tracking types.  Shared vocabulary of the seam: the neutral
   core accumulates damage, the renderer consumes it to repair and
   present buffers.  */

#define PWAYL_DAMAGE_REGION_MAX_RECTS 16

struct pwayl_damage_rect
{
  bool valid;
  int x, y, width, height;
};

struct pwayl_damage_region
{
  bool full;
  int nrects;
  struct pwayl_damage_rect rects[PWAYL_DAMAGE_REGION_MAX_RECTS];
};

#ifdef USE_SKIA

#include "skia_support.h"

struct wl_egl_window;
struct pwayl_gpu_resource_cache;

/* Description of the render target a frame's Skia surface must match:
   device-pixel geometry plus the monitor attributes that determine
   subpixel text rendering.  */
struct pwayl_skia_render_target_desc
{
  int width, height;
  bool has_alpha;
  bool monitor_known;
  int pwayl_subpixel, pwayl_transform;
  skia_pixel_geometry_t pixel_geometry;
  bool pixel_geometry_known;
  bool lcd_text_safe;
};

/* Per-display renderer state, embedded in pwayl_display_info.  */
struct pwayl_skia_display
{
  /* EGL display shared by all frames on this connection.  */
  void *egl_dpy;
  void *egl_config;
  void *egl_context;
  bool egl_surfaceless_context;
  bool egl_swap_buffers_with_damage_ext;
  bool egl_swap_buffers_with_damage_khr;
  skia_gl_context_t *gl_context;
  bool gl_state_dirty;
  struct pwayl_gpu_resource_cache *gpu_resource_cache;
  /* min (GL_MAX_TEXTURE_SIZE, GL_MAX_RENDERBUFFER_SIZE), queried once
     with a GL context current; 0 until known.  Render buffers are
     clamped to it so an oversized compositor configure (e.g. a stale
     multi-monitor layout) yields a partially rendered frame instead of
     an incomplete framebuffer.  */
  int max_render_target_size;
};

/* Per-frame renderer state, embedded in pwayl_frame_output.  */
struct pwayl_skia_frame
{
  struct wl_egl_window *egl_window;
  void *egl_surface;

  /* Skia rendering objects.  */
  skia_surface_t *surface;
  skia_canvas_t *canvas;
  skia_paint_t *paint;
  skia_image_t *visible_bell_image;

  /* Persistent offscreen GL framebuffer that Skia renders into.  Emacs
     redisplay is incremental and assumes the previous frame's pixels
     survive, but a wayland-egl swapchain leaves the window's back
     buffer undefined after each eglSwapBuffers (EGL_BUFFER_PRESERVED
     is not portable).  So we keep our own framebuffer and blit it to
     the window (FBO 0) on present.  GLuint, but typed as unsigned int
     to keep GL headers out of this file.  */
  unsigned int render_fbo;
  unsigned int render_color_tex;
  unsigned int render_stencil_rb;
  /* Allocated (grow-only) size of RENDER_COLOR_TEX/RENDER_STENCIL_RB in
     device pixels; at least the frame's render size.  The Skia surface
     wraps RENDER_FBO at the exact render size, so with the bottom-left
     GL origin the frame contents always occupy GL rows
     [0, render_height) regardless of the attachment height.  */
  int render_tex_width, render_tex_height;
  unsigned int copy_fbo;
  unsigned int copy_tex;
  int copy_tex_width, copy_tex_height;
  bool copy_batch_active;
  bool copy_batch_ready;
  unsigned int alpha_blit_program;
  unsigned int alpha_blit_vao;
  unsigned int alpha_blit_vbo;
  /* Uniform locations of ALPHA_BLIT_PROGRAM, resolved once at link
     time (glGetUniformLocation is a synchronizing driver call under
     Mesa glthread).  GLint, typed int to keep GL headers out.  */
  int alpha_blit_u_alpha;
  int alpha_blit_u_tex_scale;

  struct pwayl_skia_render_target_desc target_desc;
  /* Whether eglSwapInterval 0 has been applied to the current EGL
     surface (present pacing is done with frame callbacks; swaps must
     never block).  */
  bool swap_interval_set;
  /* Whether the EGL window and EGL surface sizes have been verified to
     match the render size, so presents can skip the wl_egl_window and
     eglQuerySurface round trips.  Cleared by the resize and
     surface-recreation paths.  */
  bool egl_size_valid;
};

/* A cached GPU image in the display-wide resource cache.  The cache
   itself is private to pwaylskia.c; entries are handed to the neutral
   image-drawing code, which draws GPU_IMAGE.  */
enum pwayl_gpu_resource_kind
  {
    PWAYL_GPU_RESOURCE_IMAGE_TEXTURE = 1
  };

struct pwayl_gpu_resource_cache_entry
{
  struct pwayl_gpu_resource_cache_entry *prev;
  struct pwayl_gpu_resource_cache_entry *next;
  struct pwayl_gpu_resource_cache_entry *hash_next;
  enum pwayl_gpu_resource_kind kind;
  uintmax_t key;
  size_t bytes;
  skia_image_t *gpu_image;
  int width;
  int height;
  /* The refresh counter value of the image GPU_IMAGE shows.  */
  uint32_t refresh;
};

/* One present in flight: the neutral core (pwayl_present_frame) collects
   damage and sequences commit/rollback; the renderer draws the back
   buffer and swaps.  FRAME_CALLBACK and FEEDBACK are owned by the
   neutral core -- the renderer must not touch them.  */
struct pwayl_present_transaction
{
  struct frame *frame;
  struct pwayl_frame_output *out;
  double alpha;
  struct pwayl_damage_region frame_damage;
  struct pwayl_damage_region repair_damage;
  struct pwayl_damage_region swap_damage;
  struct wl_callback *frame_callback;
  /* Whether the swap may pass SWAP_DAMAGE rects to
     eglSwapBuffersWithDamage.  */
  bool use_swap_damage;
};

/* Interface implemented by pwaylskia.c for the renderer-neutral core.  */

extern bool pwayl_init_egl (struct pwayl_display_info *dpyinfo);
extern void pwayl_render_release_display (struct pwayl_display_info *dpyinfo);
extern bool pwayl_render_create_frame_target (struct frame *f,
					      int width, int height);
extern void pwayl_render_destroy_frame_target (struct frame *f);
extern bool pwayl_render_make_current_and_size (struct frame *f);
extern bool pwayl_resize_surface (struct frame *f, int width, int height);
extern bool
pwayl_recreate_skia_surface_for_render_target (struct pwayl_frame_output *out);
extern bool pwayl_update_frame_buffer_alpha (struct frame *f);
extern void pwayl_mark_skia_gl_state_dirty (struct pwayl_frame_output *out);
extern void pwayl_clear_image_resources (struct frame *f, struct image *img);
extern struct pwayl_gpu_resource_cache_entry *
pwayl_display_gpu_resource_cache_image_texture (struct frame *f,
						struct image *img);
extern bool pwayl_skia_transform_simple_scale_p (const double matrix[3][3]);
extern void pwayl_begin_copy_batch (struct pwayl_frame_output *out);
extern void pwayl_finish_copy_batch (struct pwayl_frame_output *out);
extern void
pwayl_present_transaction_draw_back_buffer
  (struct pwayl_present_transaction *tx);
extern bool
pwayl_present_transaction_swap (struct pwayl_present_transaction *tx);
extern void pwayl_destroy_visible_bell_image (struct frame *f);
extern bool pwayl_skia_make_current (struct frame *f);
extern bool pwayl_draw_visible_bell_image (struct frame *f);
extern bool pwayl_read_frame_pixels (struct frame *f,
				     const struct pwayl_damage_rect *rect,
				     void *pixels, ptrdiff_t stride);
extern bool pwayl_copy_surface_area (struct frame *f, int src_x, int src_y,
				     int dst_x, int dst_y,
				     int width, int height);
extern Lisp_Object pwayl_skia_export_frames (Lisp_Object frames,
					     Lisp_Object type);

/* Interface implemented by the neutral core (pwaylterm.c) for the
   renderer.  */

extern void pwayl_present_pending_frame (struct frame *f);
extern void pwayl_note_full_damage (struct frame *f);
extern bool pwayl_damage_rect_clip (struct pwayl_frame_output *out,
				    struct pwayl_damage_rect *rect,
				    int x, int y, int width, int height);
extern bool pwayl_intersect_rects (int ax, int ay, int aw, int ah,
				   int bx, int by, int bw, int bh,
				   int *rx, int *ry, int *rw, int *rh);
extern bool
pwayl_damage_region_valid (const struct pwayl_damage_region *region);
extern void pwayl_damage_region_clear (struct pwayl_damage_region *region);
extern bool
pwayl_damage_region_is_full (const struct pwayl_damage_region *region);
extern void pwayl_damage_region_set_full (struct pwayl_damage_region *region);
extern void pwayl_damage_rect_set_full (struct pwayl_frame_output *out,
					struct pwayl_damage_rect *rect);
extern bool
pwayl_damage_region_add_region (struct pwayl_frame_output *out,
				struct pwayl_damage_region *region,
				const struct pwayl_damage_region *other);
extern void
pwayl_note_device_damage_rect (struct frame *f,
			       const struct pwayl_damage_rect *rect);
extern void pwayl_note_damage (struct frame *f, int x, int y,
			       int width, int height);

#endif /* USE_SKIA */

#endif /* PWAYLRENDER_H */
