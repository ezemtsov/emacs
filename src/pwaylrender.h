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

#ifndef WLRENDER_H
#define WLRENDER_H

#include <math.h>

/* This header separates the Wayland backend's renderer-neutral core
   (event loop, input, surfaces, selections, menus -- pwaylterm.c and
   friends) from the renderer that draws frame contents and presents
   them (currently Skia over EGL/GL -- pwaylskia.c).  The neutral core
   only manipulates the renderer through the state structs and
   functions declared here, so an alternative renderer (e.g. Cairo
   over wl_shm) can be added later without touching the core.

   Renderer selection is a compile-time choice, following the
   xterm.c/pgtkterm.c precedent for USE_CAIRO/USE_SKIA.  */

struct frame;
struct image;
struct window;
struct pwayl_display_info;
struct pwayl_frame_output;
struct wl_callback;
struct pwayl_presentation_feedback_record;

/* Whether V is a whole number of device pixels.  The single tolerance
   behind the backend's integral-scale and integral-translation
   decisions; keep such call sites on this predicate so they cannot
   drift apart.  */

static inline bool
pwayl_double_integral_p (double v)
{
  return fabs (v - round (v)) < 1e-6;
}

/* Damage tracking types.  Shared vocabulary of the seam: the neutral
   core accumulates damage, the renderer consumes it to repair and
   present buffers.  */

#define PWAYL_DAMAGE_REGION_MAX_RECTS 16
#define PWAYL_DAMAGE_HISTORY_SIZE 4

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

#include "skia/emacs_skia.h"

struct wl_egl_window;
struct pwayl_gpu_resource_cache;

/* Description of the render target a frame's Skia surface must match:
   device-pixel geometry plus the monitor attributes that determine
   subpixel text rendering.  */
struct pwayl_skia_render_target_desc
{
  int width, height;
  double scale;
  bool has_alpha;
  bool monitor_known;
  int pwayl_subpixel, pwayl_transform;
  emacs_skia_pixel_geometry_t pixel_geometry;
  bool pixel_geometry_known;
  bool lcd_text_safe;
};

/* Per-display renderer state, embedded in pwayl_display_info.  */
struct pwayl_skia_display
{
  /* EGL display shared by all frames on this connection.  */
  void *egl_dpy;
  void *egl_config;
  void *egl_share_context;
  bool egl_context_sharing_failed;
  bool egl_buffer_age;
  bool egl_surfaceless_context;
  bool egl_swap_buffers_with_damage_ext;
  bool egl_swap_buffers_with_damage_khr;
  emacs_skia_gl_context_t *share_context;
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
  void *egl_context;

  /* Skia rendering objects (names shared with the pgtk backend).  */
  emacs_skia_gl_context_t *gl_context;
  emacs_skia_surface_t *surface;
  emacs_skia_canvas_t *canvas;
  emacs_skia_paint_t *paint;
  emacs_skia_image_t *visible_bell_image;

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
  bool gl_state_dirty;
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

/* A cached GPU texture in the display-wide resource cache.  The cache
   itself is private to pwaylskia.c; entries are handed to the neutral
   image-drawing code, which reads the texture attributes below.  */
enum pwayl_gpu_resource_kind
  {
    PWAYL_GPU_RESOURCE_TEST_TEXTURE = 1,
    PWAYL_GPU_RESOURCE_IMAGE_TEXTURE = 2,
    PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE = 3
  };

struct pwayl_gpu_resource_cache_entry
{
  struct pwayl_gpu_resource_cache_entry *prev;
  struct pwayl_gpu_resource_cache_entry *next;
  struct pwayl_gpu_resource_cache_entry *hash_next;
  enum pwayl_gpu_resource_kind kind;
  uintmax_t key;
  uintmax_t source_key;
  size_t bytes;
  emacs_skia_backend_texture_t *backend_texture;
  unsigned int texture;
  unsigned int gl_format;
  int width;
  int height;
  bool has_alpha;
  bool smooth;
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
  struct pwayl_presentation_feedback_record *feedback;
  /* Whether the back-buffer repair blit may be limited to the
     buffer-age repair region (REPAIR_DAMAGE).  */
  bool use_damage_swap;
  /* Whether the swap may pass SWAP_DAMAGE rects to
     eglSwapBuffersWithDamage; independent of USE_DAMAGE_SWAP.  */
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
					     struct image *img,
					     bool has_alpha);
extern struct pwayl_gpu_resource_cache_entry *
pwayl_display_gpu_resource_cache_image_variant (struct frame *f,
					     struct image *img,
					     bool has_alpha);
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
extern bool pwayl_partial_present_enabled_p (void);
extern Lisp_Object pwayl_skia_export_frames (Lisp_Object frames,
					  Lisp_Object type);

/* Interface implemented by the neutral core (pwaylterm.c) for the
   renderer.  */

extern void pwayl_damage_history_clear (struct pwayl_frame_output *out);
extern void pwayl_note_full_damage (struct frame *f);
extern bool pwayl_logical_size_to_device_size (int logical_size, double scale,
					    int *device_size);
extern bool pwayl_logical_rect_to_device_rect (struct pwayl_frame_output *out,
					    struct pwayl_damage_rect *rect,
					    int x, int y,
					    int width, int height);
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
extern void pwayl_note_present_draw (struct pwayl_frame_output *out,
				  const struct pwayl_damage_region *damage);
extern void pwayl_note_device_damage_rect (struct frame *f,
					const struct pwayl_damage_rect *rect);
extern void pwayl_note_device_damage (struct frame *f, int x, int y,
				   int width, int height);
extern bool
pwayl_copy_surface_area_device_rects (struct pwayl_frame_output *out,
				   int src_x, int src_y,
				   int dst_x, int dst_y,
				   int width, int height,
				   struct pwayl_damage_rect *src_rect,
				   struct pwayl_damage_rect *dst_rect);

#ifdef PWAYL_SKIA_TEST_HOOKS
/* Seam crossings that exist only for the dev-only test hooks
   (pwaylterm-tests.inc / pwaylskia-tests.inc).  */

/* Implemented by pwaylskia.c / pwaylskia-tests.inc.  */
extern bool pwayl_skia_test_make_current (struct frame *f);
extern void pwayl_defsubr_pwaylskia_tests (void);

/* Implemented by pwaylterm.c / pwaylterm-tests.inc.  */
extern void pwayl_clear_frame_area (struct frame *f, int x, int y,
				 int width, int height);
extern void pwayl_update_window_begin (struct window *w);
extern void pwayl_update_window_end (struct window *w, bool cursor_on_p,
				  bool mouse_face_overwritten_p);
extern void pwayl_damage_region_bounds (struct pwayl_frame_output *out,
				     const struct pwayl_damage_region *region,
				     struct pwayl_damage_rect *bounds);
extern Lisp_Object pwayl_skia_test_rect (int x, int y, int width, int height);
extern void pwayl_skia_test_fill_rect (struct frame *f, unsigned long color,
				    int x, int y, int width, int height,
				    bool respect_alpha_background);
extern void pwayl_skia_test_present_surface (struct frame *f);
extern void pwayl_skia_test_flush_surface (struct frame *f);
#endif /* PWAYL_SKIA_TEST_HOOKS */

#endif /* USE_SKIA */

#endif /* WLRENDER_H */
