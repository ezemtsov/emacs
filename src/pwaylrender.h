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
#ifdef PWAYL_SKIA_TEST_HOOKS
struct pwayl_presentation_feedback_record;
#endif

/* Damage tracking types.  Shared vocabulary of the seam: the neutral
   core accumulates damage, the renderer consumes it to repair and
   present buffers.  */

#define PWAYL_DAMAGE_REGION_MAX_RECTS 16
#define PWAYL_DAMAGE_HISTORY_SIZE 4
/* Window buffers a frame cycles through: a compositor can hold the one
   on screen, the next and the one just handed over.  */
#define PWAYL_PRESENT_BUFFERS 4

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

struct gbm_device;
struct pwayl_present_buffer;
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

/* The modifiers a window buffer of one format can have.  IMPLICIT means
   the compositor also takes a buffer of the driver's choice.  */
struct pwayl_present_modifiers
{
  uint64_t *modifiers;
  int n;
  bool implicit;
};

/* Per-display renderer state, embedded in pwayl_display_info.  */
struct pwayl_skia_display
{
  /* EGL display shared by all frames on this connection.  */
  void *egl_dpy;
  void *egl_context;
  /* The device the compositor wants window buffers on, and the modifiers
     both sides take for them, without alpha and with.  */
  struct gbm_device *gbm;
  struct pwayl_present_modifiers present_modifiers[2];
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
  /* The window's buffers, and the one the present in progress draws.  */
  struct pwayl_present_buffer *present_buffers[PWAYL_PRESENT_BUFFERS];
  struct pwayl_present_buffer *present_buffer;

  /* Skia rendering objects.  */
  skia_surface_t *surface;
  skia_canvas_t *canvas;
  skia_paint_t *paint;

  /* Persistent offscreen GL framebuffer that Skia renders into.  Emacs
     redisplay is incremental and assumes the previous frame's pixels
     survive, which a window buffer coming back from the compositor does
     not promise.  A present blits this framebuffer to a window buffer.
     GLuint, but typed as unsigned int to keep GL headers out of this
     file.  */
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
};

/* A cached GPU image in the display-wide resource cache.  The cache
   itself is private to pwaylskia.c; entries are handed to the neutral
   image-drawing code, which draws GPU_IMAGE.  */
enum pwayl_gpu_resource_kind
  {
    PWAYL_GPU_RESOURCE_TEST_TEXTURE = 1,
    PWAYL_GPU_RESOURCE_IMAGE_TEXTURE = 2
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
   damage and sequences the commit, the renderer draws the window buffer
   and hands it over.  FRAME_CALLBACK and FEEDBACK are owned by the
   neutral core -- the renderer must not touch them.  */
struct pwayl_present_transaction
{
  struct frame *frame;
  struct pwayl_frame_output *out;
  double alpha;
  struct pwayl_damage_region frame_damage;
  /* What changed on the surface since its last present.  */
  struct pwayl_damage_region surface_damage;
  struct wl_callback *frame_callback;
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_presentation_feedback_record *feedback;
#endif
};

/* Interface implemented by pwaylskia.c for the renderer-neutral core.  */

extern const char *pwayl_init_egl (struct pwayl_display_info *dpyinfo);
extern void pwayl_render_release_display (struct pwayl_display_info *dpyinfo);
extern bool pwayl_render_create_frame_target (struct frame *f,
					      int width, int height);
extern void pwayl_render_destroy_frame_target (struct frame *f);
extern void pwayl_render_drop_present_buffers (struct pwayl_frame_output *out);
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
extern bool
pwayl_present_transaction_draw_buffer (struct pwayl_present_transaction *tx);
extern void
pwayl_present_transaction_commit_buffer (struct pwayl_present_transaction *tx);
extern bool pwayl_skia_make_current (struct frame *f);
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
extern void pwayl_damage_history_clear (struct pwayl_frame_output *out);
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

#ifdef PWAYL_SKIA_TEST_HOOKS
/* Seam crossings that exist only for the dev-only test hooks
   (pwaylterm-tests.inc / pwaylskia-tests.inc).  */

/* Implemented by pwaylskia.c / pwaylskia-tests.inc.  */
extern bool pwayl_skia_test_make_current (struct frame *f);
extern void pwayl_skia_test_hold_present_buffers (struct frame *f, bool hold);
extern void pwayl_defsubr_pwaylskia_tests (void);

/* Implemented by pwaylterm.c / pwaylterm-tests.inc.  */
extern void pwayl_note_present_draw (struct pwayl_frame_output *out,
				  const struct pwayl_damage_region *damage);
union buffered_input_event;
extern union buffered_input_event *pwayl_test_evq_at (int index);
extern int pwayl_test_evq_count (void);
extern void pwayl_evq_truncate (int nr);

/* Implemented by pwaylim-tests.inc.  */
extern void pwayl_defsubr_pwaylim_tests (void);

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

#endif /* PWAYLRENDER_H */
