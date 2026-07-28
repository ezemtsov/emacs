/* Test hooks for the Wayland Skia/EGL render engine (pwaylskia.c).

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

/* This file is textually included by pwaylskia.c when Emacs is configured
   with --enable-pwayl-skia-test-hooks; it is not compiled standalone.
   The hooks poke pwaylskia.c-internal static state on purpose, which is
   why they live in the host's translation unit rather than a separate
   object file.  Development / smoke-test use only: not for upstream.  */

/* Forward declarations for the DEFUNs below.  In regular source
   files make-docfile generates these in globals.h; it does not
   scan this textually-included file.  */
EXFUN (Fwl_skia_test_gpu_resource_cache_state, 1);
EXFUN (Fwl_skia_test_image_resource_keys, 3);
EXFUN (Fwl_skia_test_gpu_resource_cache_probe, 2);
EXFUN (Fwl_skia_test_framebuffer_size, 1);
EXFUN (Fwl_skia_test_egl_surface_size, 1);
EXFUN (Fwl_skia_test_render_target_state, 1);
EXFUN (Fwl_skia_test_framebuffer_color_counts, 2);
EXFUN (Fwl_skia_test_pixel_at, 3);
EXFUN (Fwl_skia_test_dump_png, 2);
EXFUN (Fwl_skia_test_context_state, 2);
EXFUN (Fwl_skia_test_texture_shared_p, 2);
EXFUN (Fwl_skia_test_context_sharing_enabled_p, 1);
EXFUN (Fwl_skia_test_force_surface_update, 1);
EXFUN (Fwl_skia_test_clear_area, 1);
EXFUN (Fwl_skia_test_copy_bits_gl_error_return, 1);
EXFUN (Fwl_skia_test_copy_bits_snapshot_fallback, 1);
EXFUN (Fwl_skia_test_copy_bits_horizontal_overlap, 1);
EXFUN (Fwl_skia_test_copy_bits_damage, 1);
EXFUN (Fwl_skia_test_copy_bits_batched, 1);

static ptrdiff_t
pwayl_gpu_resource_cache_count_kind (struct pwayl_gpu_resource_cache *cache,
				  enum pwayl_gpu_resource_kind kind)
{
  ptrdiff_t count = 0;

  if (!cache)
    return 0;

  for (struct pwayl_gpu_resource_cache_entry *entry = cache->head;
       entry; entry = entry->next)
    if (entry->kind == kind)
      count++;
  return count;
}

static Lisp_Object
pwayl_skia_test_pointer (const void *ptr)
{
  char buffer[32];

  if (!ptr)
    return Qnil;
  sprintf (buffer, "%p", ptr);
  return build_string (buffer);
}

static bool
pwayl_skia_test_decode_rect (Lisp_Object rect, int *x, int *y,
			  int *width, int *height)
{
  Lisp_Object r = rect;
  int v[4];

  for (int i = 0; i < 4; i++)
    {
      if (!CONSP (r) || !FIXNUMP (XCAR (r)))
	return false;
      v[i] = XFIXNUM (XCAR (r));
      r = XCDR (r);
    }

  *x = v[0];
  *y = v[1];
  *width = v[2];
  *height = v[3];
  return true;
}

static Lisp_Object
pwayl_skia_test_damage_rect (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_rect bounds;
  double scale;
  int left, top, right, bottom;

  if (!out || !pwayl_damage_region_valid (&out->damage))
    return Qnil;

  if (out->damage.full)
    return pwayl_skia_test_rect (0, 0, FRAME_PIXEL_WIDTH (f),
			      FRAME_PIXEL_HEIGHT (f));

  pwayl_damage_region_bounds (out, &out->damage, &bounds);
  if (!bounds.valid)
    return Qnil;

  scale = out->scale > 0.0 ? out->scale : 1.0;
  left = (int) floor (bounds.x / scale);
  top = (int) floor (bounds.y / scale);
  right = (int) ceil ((bounds.x + bounds.width) / scale);
  bottom = (int) ceil ((bounds.y + bounds.height) / scale);
  return pwayl_skia_test_rect (left, top, right - left, bottom - top);
}

/* Make F's EGL context current for direct GL readback.  */
bool
pwayl_skia_test_make_current (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  if (!out->skia.egl_surface || !out->skia.egl_context)
    return false;
  return eglMakeCurrent (dpyinfo->skia.egl_dpy, out->skia.egl_surface,
			 out->skia.egl_surface, out->skia.egl_context);
}

static bool
pwayl_skia_test_gpu_resource_cache_lru_ok (void)
{
  struct pwayl_gpu_resource_cache cache;
  bool ok;

  memset (&cache, 0, sizeof cache);
  cache.max_bytes = 64;

  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				1, NULL, 0, 0, 0, 0, false, 32, false);
  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				2, NULL, 0, 0, 0, 0, false, 32, false);
  pwayl_gpu_resource_cache_find (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE, 1);
  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				3, NULL, 0, 0, 0, 0, false, 32, false);

  ok = (cache.bytes == 64
	&& cache.count == 2
	&& pwayl_gpu_resource_cache_find (&cache,
					  PWAYL_GPU_RESOURCE_TEST_TEXTURE, 1)
	&& pwayl_gpu_resource_cache_find (&cache,
					  PWAYL_GPU_RESOURCE_TEST_TEXTURE, 3)
	&& !pwayl_gpu_resource_cache_find (&cache,
					   PWAYL_GPU_RESOURCE_TEST_TEXTURE, 2)
	&& !pwayl_gpu_resource_cache_insert (&cache,
					     PWAYL_GPU_RESOURCE_TEST_TEXTURE,
					     4, NULL, 0, 0, 0, 0, false, 128,
					     false));
  pwayl_gpu_resource_cache_clear (&cache, false);
  return ok;
}

static bool
pwayl_skia_test_gpu_cache_texture_visible_p (struct frame *f,
					  unsigned int texture,
					  int width, int height)
{
  GLint previous_texture = 0;
  GLint texture_width = 0;
  GLint texture_height = 0;
  bool visible = false;

  if (!pwayl_skia_test_make_current (f) || !glIsTexture (texture))
    return false;

  glGetIntegerv (GL_TEXTURE_BINDING_2D, &previous_texture);
  glBindTexture (GL_TEXTURE_2D, texture);
  glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH,
			    &texture_width);
  glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT,
			    &texture_height);
  glBindTexture (GL_TEXTURE_2D, previous_texture);

  visible = (texture_width == width && texture_height == height);
  return visible;
}

DEFUN ("pwayl-skia-test-gpu-resource-cache-state",
       Fwl_skia_test_gpu_resource_cache_state,
       Swl_skia_test_gpu_resource_cache_state, 0, 1, 0,
       doc: /* Return Wayland display GPU resource-cache diagnostics.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_gpu_resource_cache *cache
    = dpyinfo ? dpyinfo->skia.gpu_resource_cache : NULL;
  ptrdiff_t graveyard_entries = 0;

  if (cache)
    for (struct pwayl_gpu_resource_graveyard_entry *dead = cache->graveyard;
	 dead; dead = dead->next)
      graveyard_entries++;

  return listn (24,
		intern_c_string (":enabled"), cache ? Qt : Qnil,
		intern_c_string (":surfaceless"),
		(dpyinfo && dpyinfo->skia.egl_surfaceless_context) ? Qt : Qnil,
		intern_c_string (":share-context"),
		(dpyinfo && dpyinfo->skia.egl_share_context != EGL_NO_CONTEXT
		 && !dpyinfo->skia.egl_context_sharing_failed) ? Qt : Qnil,
		intern_c_string (":skia-share-context"),
		(dpyinfo && dpyinfo->skia.share_context) ? Qt : Qnil,
		intern_c_string (":bytes"),
		cache ? make_uint (cache->bytes) : make_fixnum (0),
		intern_c_string (":max-bytes"),
		cache ? make_uint (cache->max_bytes) : make_fixnum (0),
		intern_c_string (":count"),
		cache ? make_fixnum (cache->count) : make_fixnum (0),
		intern_c_string (":test-textures"),
		make_fixnum (pwayl_gpu_resource_cache_count_kind
			     (cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE)),
		intern_c_string (":image-textures"),
		make_fixnum (pwayl_gpu_resource_cache_count_kind
			     (cache, PWAYL_GPU_RESOURCE_IMAGE_TEXTURE)),
		intern_c_string (":image-variants"),
		make_fixnum (pwayl_gpu_resource_cache_count_kind
			     (cache,
			      PWAYL_GPU_RESOURCE_IMAGE_VARIANT_TEXTURE)),
		intern_c_string (":graveyard-entries"),
		make_fixnum (graveyard_entries),
		intern_c_string (":lru-ok"),
		pwayl_skia_test_gpu_resource_cache_lru_ok () ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-image-resource-keys",
       Fwl_skia_test_image_resource_keys,
       Swl_skia_test_image_resource_keys, 3, 3, 0,
       doc: /* Return Skia image resource-key diagnostics for two specs.
This clears FRAME's image cache before each lookup so tests can prove
that logical Skia image resource keys are distinct even when cache slots
are reused.  This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame, Lisp_Object first_spec, Lisp_Object second_spec)
{
  struct frame *f = decode_window_system_frame (frame);
  struct image *first, *second;
  ptrdiff_t first_id, second_id;
  uintmax_t first_key, second_key;

  if (!valid_image_p (first_spec) || !valid_image_p (second_spec))
    error ("Invalid image specification");

  clear_image_cache (f, Qt);
  first_id = lookup_image (f, first_spec, -1);
  first = IMAGE_FROM_ID (f, first_id);
  first_key = pwayl_gpu_resource_image_key (first);

  clear_image_cache (f, Qt);
  second_id = lookup_image (f, second_spec, -1);
  second = IMAGE_FROM_ID (f, second_id);
  second_key = pwayl_gpu_resource_image_key (second);

  return listn (12,
		intern_c_string (":first-id"), make_int (first_id),
		intern_c_string (":second-id"), make_int (second_id),
		intern_c_string (":first-key"), make_uint (first_key),
		intern_c_string (":second-key"), make_uint (second_key),
		intern_c_string (":id-reused"),
		first_id == second_id ? Qt : Qnil,
		intern_c_string (":keys-distinct"),
		first_key != second_key ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-gpu-resource-cache-probe",
       Fwl_skia_test_gpu_resource_cache_probe,
       Swl_skia_test_gpu_resource_cache_probe, 2, 2, 0,
       doc: /* Insert a display-cache texture and probe it from two frames.
Return cache and sharing diagnostics.  This is only available in
PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame_a, Lisp_Object frame_b)
{
  struct frame *fa = decode_window_system_frame (frame_a);
  struct frame *fb = decode_window_system_frame (frame_b);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (fa);
  struct pwayl_gpu_resource_cache *cache;
  struct pwayl_gpu_resource_cache_entry *entry = NULL;
  struct pwayl_egl_current_state current;
  GLint previous_texture = 0;
  unsigned int texture = 0;
  bool inserted = false;
  bool visible_a = false;
  bool visible_b = false;
  const int width = 17;
  const int height = 19;
  const size_t bytes = (size_t) width * (size_t) height * 4;

  if (!dpyinfo || dpyinfo != FRAME_DISPLAY_INFO (fb))
    error ("Frames must be on the same Wayland display");

  cache = dpyinfo->skia.gpu_resource_cache;
  current = pwayl_egl_save_current ();
  block_input ();
  if (cache && pwayl_make_display_share_context_current (dpyinfo))
    {
      pwayl_clear_gl_errors ();
      glGetIntegerv (GL_TEXTURE_BINDING_2D, &previous_texture);
      glGenTextures (1, &texture);
      glBindTexture (GL_TEXTURE_2D, texture);
      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
		    GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glBindTexture (GL_TEXTURE_2D, previous_texture);
      if (!pwayl_check_gl_error ("display GPU cache test texture"))
	entry = pwayl_gpu_resource_cache_insert (cache,
					      PWAYL_GPU_RESOURCE_TEST_TEXTURE,
					      1, NULL, texture, GL_RGBA8,
					      width, height, true, bytes,
					      true);
      else if (texture)
	glDeleteTextures (1, &texture);

      if (entry)
	{
	  texture = entry->texture;
	  inserted = true;
	}
    }

  if (inserted)
    {
      visible_a = pwayl_skia_test_gpu_cache_texture_visible_p (fa, texture,
							    width, height);
      visible_b = pwayl_skia_test_gpu_cache_texture_visible_p (fb, texture,
							    width, height);
    }
  pwayl_egl_restore_current (dpyinfo, &current);
  unblock_input ();

  return listn (18,
		intern_c_string (":enabled"), cache ? Qt : Qnil,
		intern_c_string (":surfaceless"),
		dpyinfo->skia.egl_surfaceless_context ? Qt : Qnil,
		intern_c_string (":inserted"), inserted ? Qt : Qnil,
		intern_c_string (":visible-in-a"), visible_a ? Qt : Qnil,
		intern_c_string (":visible-in-b"), visible_b ? Qt : Qnil,
		intern_c_string (":texture"),
		inserted ? make_uint (texture) : Qnil,
		intern_c_string (":bytes"),
		cache ? make_uint (cache->bytes) : make_fixnum (0),
		intern_c_string (":count"),
		cache ? make_fixnum (cache->count) : make_fixnum (0),
		intern_c_string (":lru-ok"),
		pwayl_skia_test_gpu_resource_cache_lru_ok () ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-framebuffer-size", Fwl_skia_test_framebuffer_size,
       Swl_skia_test_framebuffer_size, 0, 1, 0,
       doc: /* Return Skia GL framebuffer size diagnostics for FRAME.
The value is a list (RENDER-WIDTH RENDER-HEIGHT TEXTURE-WIDTH TEXTURE-HEIGHT
LOGICAL-WIDTH LOGICAL-HEIGHT SCALE).  Sizes are device/logical pixels; SCALE
is the fractional output scale as a float.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  return listn (7,
		make_fixnum (out->render_width),
		make_fixnum (out->render_height),
		make_fixnum (out->skia.render_tex_width),
		make_fixnum (out->skia.render_tex_height),
		make_fixnum (FRAME_PIXEL_WIDTH (f)),
		make_fixnum (FRAME_PIXEL_HEIGHT (f)),
		make_float (out->scale));
}

DEFUN ("pwayl-skia-test-egl-surface-size", Fwl_skia_test_egl_surface_size,
       Swl_skia_test_egl_surface_size, 0, 1, 0,
       doc: /* Return EGL window-surface size diagnostics for FRAME.
The value is (EGL-WIDTH EGL-HEIGHT RENDER-WIDTH RENDER-HEIGHT).  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  EGLint width = 0, height = 0;
  bool ok;

  block_input ();
  ok = pwayl_egl_surface_size (out, &width, &height);
  unblock_input ();

  if (!ok)
    return Qnil;

  return list4i (width, height, out->render_width, out->render_height);
}

static Lisp_Object
pwayl_skia_test_pixel_geometry (emacs_skia_pixel_geometry_t pixel_geometry)
{
  switch (pixel_geometry)
    {
    case EMACS_SKIA_PIXEL_GEOMETRY_RGB_H:
      return intern_c_string ("rgb-horizontal");
    case EMACS_SKIA_PIXEL_GEOMETRY_BGR_H:
      return intern_c_string ("bgr-horizontal");
    case EMACS_SKIA_PIXEL_GEOMETRY_RGB_V:
      return intern_c_string ("rgb-vertical");
    case EMACS_SKIA_PIXEL_GEOMETRY_BGR_V:
      return intern_c_string ("bgr-vertical");
    case EMACS_SKIA_PIXEL_GEOMETRY_UNKNOWN:
    default:
      return intern_c_string ("unknown");
    }
}

DEFUN ("pwayl-skia-test-render-target-state",
       Fwl_skia_test_render_target_state,
       Swl_skia_test_render_target_state, 0, 1, 0,
       doc: /* Return Skia render-target descriptor diagnostics for FRAME.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_skia_render_target_desc *desc;

  if (!out || !out->skia.render_fbo || !out->skia.surface)
    return Qnil;

  desc = &out->skia.target_desc;
  return listn (20,
		intern_c_string (":width"),
		make_fixnum (desc->width),
		intern_c_string (":height"),
		make_fixnum (desc->height),
		intern_c_string (":scale"),
		make_float (desc->scale),
		intern_c_string (":has-alpha"),
		desc->has_alpha ? Qt : Qnil,
		intern_c_string (":monitor-known"),
		desc->monitor_known ? Qt : Qnil,
		intern_c_string (":pwayl-subpixel"),
		make_fixnum (desc->pwayl_subpixel),
		intern_c_string (":pwayl-transform"),
		make_fixnum (desc->pwayl_transform),
		intern_c_string (":pixel-geometry"),
		pwayl_skia_test_pixel_geometry (desc->pixel_geometry),
		intern_c_string (":pixel-geometry-known"),
		desc->pixel_geometry_known ? Qt : Qnil,
		intern_c_string (":lcd-text-safe"),
		desc->lcd_text_safe ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-framebuffer-color-counts",
       Fwl_skia_test_framebuffer_color_counts,
       Swl_skia_test_framebuffer_color_counts, 0, 2, 0,
       doc: /* Return red/green pixel counts from FRAME's render framebuffer.
Optional RECT is (X Y WIDTH HEIGHT) in logical pixels, defaulting to the
whole frame.  Value is (RENDER-WIDTH RENDER-HEIGHT RED-COUNT GREEN-COUNT
TRANSLUCENT-GREEN-COUNT BOUNDS), where BOUNDS is (MIN-X MIN-Y MAX-X MAX-Y) of
the red pixels in device coordinates, or nil.  */)
  (Lisp_Object frame, Lisp_Object rect)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  double scale = out->scale;
  int render_width = out->render_width;
  int render_height = out->render_height;
  int logical_x = 0, logical_y = 0;
  int logical_width = FRAME_PIXEL_WIDTH (f);
  int logical_height = FRAME_PIXEL_HEIGHT (f);

  if (!NILP (rect)
      && (!pwayl_skia_test_decode_rect (rect, &logical_x, &logical_y,
				     &logical_width, &logical_height)
	  || logical_width <= 0 || logical_height <= 0))
    return Qnil;

  if (!out->skia.render_fbo || render_width <= 0 || render_height <= 0)
    return Qnil;

  /* Map the logical rect to device pixels (GL is bottom-up).  */
  int x0 = max (0, (int) (logical_x * scale + 0.5));
  int x1 = min (render_width,
		(int) ((logical_x + logical_width) * scale + 0.5));
  int y0 = max (0, render_height
		- (int) ((logical_y + logical_height) * scale + 0.5));
  int y1 = min (render_height,
		render_height - (int) (logical_y * scale + 0.5));
  int read_width = x1 - x0;
  int read_height = y1 - y0;
  if (read_width <= 0 || read_height <= 0)
    return listn (6, make_fixnum (render_width), make_fixnum (render_height),
		  make_fixnum (0), make_fixnum (0), make_fixnum (0), Qnil);

  unsigned char *pixels = xmalloc ((size_t) read_width * read_height * 4);
  int red = 0, green = 0, translucent_green = 0;
  int rminx = INT_MAX, rminy = INT_MAX, rmaxx = -1, rmaxy = -1;
  Lisp_Object result = Qnil;

  block_input ();
  if (pwayl_skia_test_make_current (f))
    {
      GLint old_fbo = 0, old_align = 0;
      emacs_skia_surface_flush (out->skia.surface);
      glGetIntegerv (GL_READ_FRAMEBUFFER_BINDING, &old_fbo);
      glGetIntegerv (GL_PACK_ALIGNMENT, &old_align);
      glPixelStorei (GL_PACK_ALIGNMENT, 1);
      glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render_fbo);
      glReadPixels (x0, y0, read_width, read_height, GL_RGBA,
		    GL_UNSIGNED_BYTE, pixels);
      glPixelStorei (GL_PACK_ALIGNMENT, old_align);
      glBindFramebuffer (GL_READ_FRAMEBUFFER, old_fbo);

      if (glGetError () == GL_NO_ERROR)
	{
	  for (int yy = 0; yy < read_height; yy++)
	    for (int xx = 0; xx < read_width; xx++)
	      {
		unsigned char *p = pixels + ((yy * read_width + xx) * 4);
		int rr = p[0], gg = p[1], bb = p[2], aa = p[3];
		if (rr > 200 && gg < 100 && bb < 100)
		  {
		    int dx = x0 + xx, dy = y0 + yy;
		    red++;
		    rminx = min (rminx, dx);
		    rminy = min (rminy, dy);
		    rmaxx = max (rmaxx, dx);
		    rmaxy = max (rmaxy, dy);
		  }
		if (gg > 120 && rr < 120 && bb < 120)
		  {
		    green++;
		    if (aa > 0 && aa < 250)
		      translucent_green++;
		  }
	      }
	  Lisp_Object bounds
	    = red > 0 ? list4i (rminx, rminy, rmaxx, rmaxy) : Qnil;
	  result = listn (6, make_fixnum (render_width),
			  make_fixnum (render_height), make_fixnum (red),
			  make_fixnum (green), make_fixnum (translucent_green),
			  bounds);
	}
    }
  unblock_input ();
  xfree (pixels);
  return result;
}

DEFUN ("pwayl-skia-test-pixel-at", Fwl_skia_test_pixel_at,
       Swl_skia_test_pixel_at, 3, 3, 0,
       doc: /* Return (R G B A) of FRAME's render framebuffer at logical
X, Y.  */)
  (Lisp_Object frame, Lisp_Object x, Lisp_Object y)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  CHECK_FIXNUM (x);
  CHECK_FIXNUM (y);
  double scale = out->scale;
  int dx = (int) (XFIXNUM (x) * scale + 0.5);
  int dy = out->render_height - 1 - (int) (XFIXNUM (y) * scale + 0.5);

  if (!out->skia.render_fbo || dx < 0 || dy < 0
      || dx >= out->render_width || dy >= out->render_height)
    return Qnil;

  unsigned char px[4] = { 0, 0, 0, 0 };
  Lisp_Object result = Qnil;
  block_input ();
  if (pwayl_skia_test_make_current (f))
    {
      GLint old_fbo = 0;
      emacs_skia_surface_flush (out->skia.surface);
      glGetIntegerv (GL_READ_FRAMEBUFFER_BINDING, &old_fbo);
      glPixelStorei (GL_PACK_ALIGNMENT, 1);
      glBindFramebuffer (GL_READ_FRAMEBUFFER, out->skia.render_fbo);
      glReadPixels (dx, dy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      glBindFramebuffer (GL_READ_FRAMEBUFFER, old_fbo);
      if (glGetError () == GL_NO_ERROR)
	result = list4i (px[0], px[1], px[2], px[3]);
    }
  unblock_input ();
  return result;
}

static size_t
pwayl_skia_test_png_write (void *ctx, const void *data, size_t size)
{
  return fwrite (data, 1, size, (FILE *) ctx);
}

DEFUN ("pwayl-skia-test-dump-png", Fwl_skia_test_dump_png,
       Swl_skia_test_dump_png, 1, 2, 0,
       doc: /* Write FRAME's render surface to PATH as a PNG.
Return t on success.  */)
  (Lisp_Object path, Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  CHECK_STRING (path);

  if (!out->skia.surface)
    return Qnil;

  Lisp_Object result = Qnil;
  block_input ();
  if (pwayl_skia_test_make_current (f))
    {
      emacs_skia_surface_flush (out->skia.surface);
      FILE *fp = fopen (SSDATA (ENCODE_FILE (path)), "wb");
      if (fp)
	{
	  if (emacs_skia_surface_write_to_png (out->skia.surface,
					       pwayl_skia_test_png_write, fp))
	    result = Qt;
	  fclose (fp);
	}
    }
  unblock_input ();
  return result;
}

DEFUN ("pwayl-skia-test-context-state",
       Fwl_skia_test_context_state,
       Swl_skia_test_context_state, 1, 2, 0,
       doc: /* Return Wayland Skia/EGL context diagnostics for FRAME.  */)
  (Lisp_Object frame, Lisp_Object ensure_current)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  EGLContext current;
  void *direct_context = NULL;
  int resource_count = 0;
  size_t resource_bytes = 0;
  int max_resources = 0;
  size_t max_resource_bytes = 0;
  size_t purgeable_bytes = 0;
  Lisp_Object state;

  block_input ();
  if (!NILP (ensure_current))
    pwayl_skia_test_make_current (f);

  current = eglGetCurrentContext ();
  if (out->skia.gl_context)
    emacs_skia_gl_context_get_diagnostics (out->skia.gl_context,
					   &direct_context,
					   &resource_count,
					   &resource_bytes,
					   &max_resources,
					   &max_resource_bytes,
					   &purgeable_bytes);

  state = listn (9,
		 pwayl_skia_test_pointer (out->skia.egl_context),
		 pwayl_skia_test_pointer (out->skia.gl_context),
		 current == out->skia.egl_context ? Qt : Qnil,
		 pwayl_skia_test_pointer (direct_context),
		 make_uint (resource_count),
		 make_uint (resource_bytes),
		 out->skia.render_fbo
		 ? make_uint (out->skia.render_fbo) : Qnil,
		 out->skia.render_color_tex
		   ? make_uint (out->skia.render_color_tex) : Qnil,
		 Qnil);
  unblock_input ();
  return state;
}

DEFUN ("pwayl-skia-test-texture-shared-p",
       Fwl_skia_test_texture_shared_p,
       Swl_skia_test_texture_shared_p, 2, 2, 0,
       doc: /* Return non-nil if FRAME-A can see FRAME-B's render texture.  */)
  (Lisp_Object frame_a, Lisp_Object frame_b)
{
  struct frame *fa = decode_window_system_frame (frame_a);
  struct frame *fb = decode_window_system_frame (frame_b);
  struct pwayl_frame_output *out_b = FRAME_WL_OUTPUT (fb);
  GLint previous_texture = 0;
  GLint texture_width = 0;
  GLint texture_height = 0;
  bool shared = false;

  if (!out_b || !out_b->skia.render_color_tex
      || out_b->skia.render_tex_width <= 0
      || out_b->skia.render_tex_height <= 0)
    return Qnil;

  block_input ();
  if (pwayl_skia_test_make_current (fa)
      && glIsTexture (out_b->skia.render_color_tex))
    {
      glGetIntegerv (GL_TEXTURE_BINDING_2D, &previous_texture);
      glBindTexture (GL_TEXTURE_2D, out_b->skia.render_color_tex);
      glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH,
				&texture_width);
      glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT,
				&texture_height);
      glBindTexture (GL_TEXTURE_2D, previous_texture);
      /* The color attachment is allocated at grow-only capacity
	 (render_tex_width/height), not at the live render size, so the
	 level-0 dimensions must match the recorded capacity.  */
      shared = (texture_width == out_b->skia.render_tex_width
		&& texture_height == out_b->skia.render_tex_height);
    }
  unblock_input ();
  return shared ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-context-sharing-enabled-p",
       Fwl_skia_test_context_sharing_enabled_p,
       Swl_skia_test_context_sharing_enabled_p, 1, 1, 0,
       doc: /* Return non-nil if FRAME's display has an EGL share context.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);

  return (dpyinfo
	  && dpyinfo->skia.egl_share_context != EGL_NO_CONTEXT
	  && !dpyinfo->skia.egl_context_sharing_failed) ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-force-surface-update",
       Fwl_skia_test_force_surface_update,
       Swl_skia_test_force_surface_update, 0, 1, 0,
       doc: /* Force FRAME through Skia render-target replacement.
Return non-nil if the replacement path completed.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  double saved_alpha = f->alpha_background;
  bool ok;

  if (!out || !out->skia.surface || !out->skia.render_fbo)
    return Qnil;

  block_input ();
  f->alpha_background = saved_alpha < 1.0 ? 1.0 : 0.5;
  ok = pwayl_update_frame_buffer_alpha (f);
  f->alpha_background = saved_alpha;
  ok = ok && pwayl_update_frame_buffer_alpha (f);
  unblock_input ();

  return ok ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-clear-area", Fwl_skia_test_clear_area,
       Swl_skia_test_clear_area, 0, 1, 0,
       doc: /* Exercise Wayland clear-area drawing and return checked
rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  int x = 24;
  int y = 24;
  int w = min (240, max (120, FRAME_PIXEL_WIDTH (f) / 2));
  int h = min (90, max (45, FRAME_PIXEL_HEIGHT (f) / 3));
  int side = w / 3;

  if (FRAME_PIXEL_WIDTH (f) < x + w)
    x = max (0, FRAME_PIXEL_WIDTH (f) - w);
  if (FRAME_PIXEL_HEIGHT (f) < y + h)
    y = max (0, FRAME_PIXEL_HEIGHT (f) - h);

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w, h, true);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y, side, h, false);
  pwayl_skia_test_fill_rect (f, 0xff0000, x + 2 * side, y,
			  w - 2 * side, h, false);
  pwayl_clear_frame_area (f, x + side, y, side, h);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list3 (pwayl_skia_test_rect (x, y, side, h),
		pwayl_skia_test_rect (x + side, y, side, h),
		pwayl_skia_test_rect (x + 2 * side, y, w - 2 * side, h));
}

DEFUN ("pwayl-skia-test-copy-bits-gl-error-return",
       Fwl_skia_test_copy_bits_gl_error_return,
       Swl_skia_test_copy_bits_gl_error_return, 0, 1, 0,
       doc: /* Exercise an invalid copy-area request and return non-nil.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);

  block_input ();
  pwayl_copy_surface_area (f, 10, 10, 20, 20, 0, 0);
  unblock_input ();
  return Qt;
}

DEFUN ("pwayl-skia-test-copy-bits-snapshot-fallback",
       Fwl_skia_test_copy_bits_snapshot_fallback,
       Swl_skia_test_copy_bits_snapshot_fallback, 0, 1, 0,
       doc: /* Exercise Wayland snapshot copy and return destination rect.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  int x = 32, y = 32, w = 80, h = 50;
  /* 120 logical pixels are a whole number of device pixels at any
     wp-fractional-scale-v1 scale (all are multiples of 1/120), so the
     copy is never declined for a fractional translation.  */
  int dst_x = x + 120;
  unsigned int saved_render_fbo;

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, 220, h, true);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y, w, h, false);
  saved_render_fbo = out->skia.render_fbo;
  out->skia.render_fbo = 0;
  eglMakeCurrent (out->display_info->skia.egl_dpy, EGL_NO_SURFACE,
		  EGL_NO_SURFACE, EGL_NO_CONTEXT);
  pwayl_copy_surface_area (f, x, y, dst_x, y, w, h);
  out->skia.render_fbo = saved_render_fbo;
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return pwayl_skia_test_rect (dst_x, y, w, h);
}

DEFUN ("pwayl-skia-test-copy-bits-horizontal-overlap",
       Fwl_skia_test_copy_bits_horizontal_overlap,
       Swl_skia_test_copy_bits_horizontal_overlap, 0, 1, 0,
       doc: /* Exercise overlapping horizontal snapshot copy and return
rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  int x = 32, y = 32, w = 100, h = 50;
  int dst_x = x + 40;

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w + 90, h, true);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y, w, h, false);
  pwayl_copy_surface_area (f, x, y, dst_x, y, w, h);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list2 (pwayl_skia_test_rect (dst_x, y, w, h),
		pwayl_skia_test_rect (x + w + 45, y, 35, h));
}

DEFUN ("pwayl-skia-test-copy-bits-damage",
       Fwl_skia_test_copy_bits_damage,
       Swl_skia_test_copy_bits_damage, 0, 1, 0,
       doc: /* Exercise snapshot-copy damage tracking and return
diagnostics.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  int x = 32, y = 96, w = 100, h = 50;
  int dst_x = x + 120;
  Lisp_Object dst_rect, damage_rect;

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w + 160, h, true);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y, w, h, false);
  pwayl_skia_test_present_surface (f);
  pwayl_damage_region_clear (&out->damage);
  out->render_dirty = false;
  pwayl_copy_surface_area (f, x, y, dst_x, y, w, h);
  pwayl_skia_test_flush_surface (f);
  dst_rect = pwayl_skia_test_rect (dst_x, y, w, h);
  damage_rect = pwayl_skia_test_damage_rect (f);
  unblock_input ();

  return list4 (dst_rect, damage_rect,
		pwayl_damage_region_valid (&out->damage) ? Qt : Qnil,
		out->damage.full ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-copy-bits-batched",
       Fwl_skia_test_copy_bits_batched,
       Swl_skia_test_copy_bits_batched, 0, 1, 0,
       doc: /* Exercise two copy requests in one Wayland copy batch.
Return the two destination rectangles.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct window *root;
  int x = 16, y = 16, w = 48, h = 32, gap = 12;
  int dst_x = x + w + gap;
  int y2 = y + h + gap;

  if (!out || !WINDOWP (FRAME_ROOT_WINDOW (f))
      || FRAME_PIXEL_WIDTH (f) < dst_x + w + 16
      || FRAME_PIXEL_HEIGHT (f) < y2 + h + 16)
    return Qnil;

  root = XWINDOW (FRAME_ROOT_WINDOW (f));

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w * 2 + gap, h * 2 + gap,
			  true);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y, w, h, false);
  pwayl_skia_test_fill_rect (f, 0xff0000, x, y2, w, h, false);
  pwayl_update_window_begin (root);
  pwayl_copy_surface_area (f, x, y, dst_x, y, w, h);
  pwayl_copy_surface_area (f, x, y2, dst_x, y2, w, h);
  pwayl_update_window_end (root, false, false);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list2 (pwayl_skia_test_rect (dst_x, y, w, h),
		pwayl_skia_test_rect (dst_x, y2, w, h));
}

void
pwayl_defsubr_pwaylskia_tests (void)
{
  defsubr (&Swl_skia_test_framebuffer_size);
  defsubr (&Swl_skia_test_egl_surface_size);
  defsubr (&Swl_skia_test_render_target_state);
  defsubr (&Swl_skia_test_framebuffer_color_counts);
  defsubr (&Swl_skia_test_pixel_at);
  defsubr (&Swl_skia_test_dump_png);
  defsubr (&Swl_skia_test_gpu_resource_cache_state);
  defsubr (&Swl_skia_test_image_resource_keys);
  defsubr (&Swl_skia_test_gpu_resource_cache_probe);
  defsubr (&Swl_skia_test_context_state);
  defsubr (&Swl_skia_test_texture_shared_p);
  defsubr (&Swl_skia_test_context_sharing_enabled_p);
  defsubr (&Swl_skia_test_force_surface_update);
  defsubr (&Swl_skia_test_clear_area);
  defsubr (&Swl_skia_test_copy_bits_gl_error_return);
  defsubr (&Swl_skia_test_copy_bits_snapshot_fallback);
  defsubr (&Swl_skia_test_copy_bits_horizontal_overlap);
  defsubr (&Swl_skia_test_copy_bits_damage);
  defsubr (&Swl_skia_test_copy_bits_batched);
}
