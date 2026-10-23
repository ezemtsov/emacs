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
EXFUN (Fpwayl_skia_test_gpu_resource_cache_state, 1);
EXFUN (Fpwayl_skia_test_image_resource_keys, 3);
EXFUN (Fpwayl_skia_test_gpu_resource_cache_probe, 2);
EXFUN (Fpwayl_skia_test_image_texture_liveness, 2);
EXFUN (Fpwayl_skia_test_framebuffer_size, 1);
EXFUN (Fpwayl_skia_test_present_buffer_size, 1);
EXFUN (Fpwayl_skia_test_render_target_state, 1);
EXFUN (Fpwayl_skia_test_framebuffer_color_counts, 2);
EXFUN (Fpwayl_skia_test_pixel_at, 3);
EXFUN (Fpwayl_skia_test_dump_png, 2);
EXFUN (Fpwayl_skia_test_context_state, 2);
EXFUN (Fpwayl_skia_test_force_surface_update, 1);
EXFUN (Fpwayl_skia_test_clear_area, 1);
EXFUN (Fpwayl_skia_test_copy_bits_gl_error_return, 1);
EXFUN (Fpwayl_skia_test_copy_bits_snapshot_fallback, 1);
EXFUN (Fpwayl_skia_test_copy_bits_horizontal_overlap, 1);
EXFUN (Fpwayl_skia_test_copy_bits_damage, 1);
EXFUN (Fpwayl_skia_test_copy_bits_batched, 1);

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_damage_rect bounds;

  if (!out || !pwayl_damage_region_valid (&out->damage))
    return Qnil;

  if (out->damage.full)
    return pwayl_skia_test_rect (0, 0, FRAME_PIXEL_WIDTH (f),
			      FRAME_PIXEL_HEIGHT (f));

  pwayl_damage_region_bounds (out, &out->damage, &bounds);
  if (!bounds.valid)
    return Qnil;

  return pwayl_skia_test_rect (bounds.x, bounds.y, bounds.width,
			       bounds.height);
}

/* Make F's EGL context current for direct GL readback.  */
bool
pwayl_skia_test_make_current (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;

  return out->skia.surface && pwayl_make_display_context_current (dpyinfo);
}

/* With HOLD, mark all of F's window buffers as held by the compositor.
   Without, release those the call with HOLD marked.  */
void
pwayl_skia_test_hold_present_buffers (struct frame *f, bool hold)
{
  static bool marked[PWAYL_PRESENT_BUFFERS];
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_present_buffer **buffers = out->skia.present_buffers;

  for (int i = 0; i < PWAYL_PRESENT_BUFFERS; ++i)
    if (hold)
      {
	if (!buffers[i])
	  buffers[i] = pwayl_create_present_buffer (f, out->render_width,
						    out->render_height,
						    out->render_has_alpha);
	marked[i] = buffers[i] && !buffers[i]->busy;
	if (marked[i])
	  buffers[i]->busy = true;
      }
    else if (marked[i] && buffers[i])
      {
	marked[i] = false;
	pwayl_present_buffer_release (buffers[i], NULL);
      }
}

static bool
pwayl_skia_test_gpu_resource_cache_lru_ok (void)
{
  struct pwayl_gpu_resource_cache cache;
  bool ok;

  memset (&cache, 0, sizeof cache);
  cache.max_bytes = 64;

  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				1, NULL, 0, 0, 32);
  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				2, NULL, 0, 0, 32);
  pwayl_gpu_resource_cache_find (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE, 1);
  pwayl_gpu_resource_cache_insert (&cache, PWAYL_GPU_RESOURCE_TEST_TEXTURE,
				3, NULL, 0, 0, 32);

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
					     4, NULL, 0, 0, 128));
  pwayl_gpu_resource_cache_clear (&cache);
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
       Fpwayl_skia_test_gpu_resource_cache_state,
       Spwayl_skia_test_gpu_resource_cache_state, 0, 1, 0,
       doc: /* Return Wayland display GPU resource-cache diagnostics.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_gpu_resource_cache *cache
    = dpyinfo ? dpyinfo->skia.gpu_resource_cache : NULL;

  return listn (20,
		intern_c_string (":enabled"), cache ? Qt : Qnil,
		intern_c_string (":surfaceless"),
		dpyinfo ? Qt : Qnil,
		intern_c_string (":egl-context"),
		(dpyinfo && dpyinfo->skia.egl_context != EGL_NO_CONTEXT)
		? Qt : Qnil,
		intern_c_string (":skia-context"),
		(dpyinfo && dpyinfo->skia.gl_context) ? Qt : Qnil,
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
		intern_c_string (":lru-ok"),
		pwayl_skia_test_gpu_resource_cache_lru_ok () ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-image-resource-keys",
       Fpwayl_skia_test_image_resource_keys,
       Spwayl_skia_test_image_resource_keys, 3, 3, 0,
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
       Fpwayl_skia_test_gpu_resource_cache_probe,
       Spwayl_skia_test_gpu_resource_cache_probe, 2, 2, 0,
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
  block_input ();
  if (cache && pwayl_make_display_context_current (dpyinfo))
    {
      skia_image_t *raster
	= skia_image_create_from_bgra_pixels
	    (width, height, xzalloc ((size_t) width * height * 4),
	     (size_t) width * 4, true);
      skia_image_t *gpu_image
	= (raster
	   ? skia_image_make_gpu (dpyinfo->skia.gl_context, raster,
				  false)
	   : NULL);

      if (raster)
	skia_image_destroy (raster);
      if (gpu_image)
	entry = pwayl_gpu_resource_cache_insert (cache,
					      PWAYL_GPU_RESOURCE_TEST_TEXTURE,
					      1, gpu_image, width, height,
					      bytes);
      if (entry)
	inserted = skia_image_gl_texture (entry->gpu_image, &texture);
    }

  if (inserted)
    {
      visible_a = pwayl_skia_test_gpu_cache_texture_visible_p (fa, texture,
							    width, height);
      visible_b = pwayl_skia_test_gpu_cache_texture_visible_p (fb, texture,
							    width, height);
    }
  unblock_input ();

  return listn (18,
		intern_c_string (":enabled"), cache ? Qt : Qnil,
		intern_c_string (":surfaceless"),
		Qt,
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

DEFUN ("pwayl-skia-test-image-texture-liveness",
       Fpwayl_skia_test_image_texture_liveness,
       Spwayl_skia_test_image_texture_liveness, 1, 2, 0,
       doc: /* Upload SPEC to FRAME's GPU image cache and evict it again.
Return a plist describing what happened to the GL texture: `:texture' is
its GL name, `:gpu-image' non-nil when the cache entry held a GPU image,
`:evicted' when the entry left the cache, `:alive' the result of
glIsTexture after Skia purged its unreferenced resources, and `:control'
glIsTexture of texture name 0, which is always nil.  FRAME's image cache
is cleared first.  Return nil if the cache is disabled or the texture
could not be uploaded.  This is only available in PWAYL_SKIA_TEST_HOOKS
builds.  */)
  (Lisp_Object spec, Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_gpu_resource_cache *cache
    = dpyinfo ? dpyinfo->skia.gpu_resource_cache : NULL;
  struct pwayl_gpu_resource_cache_entry *entry;
  struct image *img;
  ptrdiff_t id;
  uintmax_t key;
  unsigned int texture = 0;
  bool gpu_image, evicted;
  bool alive = false, control = false;

  if (!valid_image_p (spec))
    error ("Invalid image specification");
  if (!cache)
    return Qnil;

  clear_image_cache (f, Qt);
  id = lookup_image (f, spec, -1);
  img = IMAGE_FROM_ID (f, id);
  prepare_image_for_display (f, img);
  key = pwayl_gpu_resource_image_key (img);
  entry = pwayl_display_gpu_resource_cache_image_texture (f, img);
  if (!entry)
    return Qnil;
  gpu_image = (entry->gpu_image
	       && skia_image_gl_texture (entry->gpu_image, &texture));

  pwayl_display_gpu_resource_cache_forget_image (dpyinfo, img);
  evicted = !pwayl_gpu_resource_cache_find (cache,
					    PWAYL_GPU_RESOURCE_IMAGE_TEXTURE,
					    key);

  block_input ();
  if (pwayl_make_display_context_current (dpyinfo))
    {
      skia_gl_context_purge_unlocked (dpyinfo->skia.gl_context);
      alive = glIsTexture (texture);
      control = glIsTexture (0);
    }
  unblock_input ();

  return listn (10,
		intern_c_string (":texture"), make_uint (texture),
		intern_c_string (":gpu-image"), gpu_image ? Qt : Qnil,
		intern_c_string (":evicted"), evicted ? Qt : Qnil,
		intern_c_string (":alive"), alive ? Qt : Qnil,
		intern_c_string (":control"), control ? Qt : Qnil);
}

DEFUN ("pwayl-skia-test-framebuffer-size", Fpwayl_skia_test_framebuffer_size,
       Spwayl_skia_test_framebuffer_size, 0, 1, 0,
       doc: /* Return Skia GL framebuffer size diagnostics for FRAME.
The value is a list (RENDER-WIDTH RENDER-HEIGHT TEXTURE-WIDTH TEXTURE-HEIGHT
FRAME-WIDTH FRAME-HEIGHT SCALE).  Sizes are device pixels; SCALE is the
scale FRAME is laid out at, as a float.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  return listn (7,
		make_fixnum (out->render_width),
		make_fixnum (out->render_height),
		make_fixnum (out->skia.render_tex_width),
		make_fixnum (out->skia.render_tex_height),
		make_fixnum (FRAME_PIXEL_WIDTH (f)),
		make_fixnum (FRAME_PIXEL_HEIGHT (f)),
		make_float (out->scale));
}

DEFUN ("pwayl-skia-test-present-buffer-size",
       Fpwayl_skia_test_present_buffer_size,
       Spwayl_skia_test_present_buffer_size, 0, 1, 0,
       doc: /* Return the size of the window buffer FRAME showed last.
The value is (WIDTH HEIGHT RENDER-WIDTH RENDER-HEIGHT).  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  int width = 0, height = 0;

  for (int i = 0; out && i < PWAYL_PRESENT_BUFFERS; ++i)
    if (out->skia.present_buffers[i] && out->skia.present_buffers[i]->age == 1)
      {
	width = out->skia.present_buffers[i]->width;
	height = out->skia.present_buffers[i]->height;
      }
  if (!width)
    return Qnil;

  return list4i (width, height, out->render_width, out->render_height);
}

static Lisp_Object
pwayl_skia_test_pixel_geometry (skia_pixel_geometry_t pixel_geometry)
{
  switch (pixel_geometry)
    {
    case SKIA_PIXEL_GEOMETRY_RGB_H:
      return intern_c_string ("rgb-horizontal");
    case SKIA_PIXEL_GEOMETRY_BGR_H:
      return intern_c_string ("bgr-horizontal");
    case SKIA_PIXEL_GEOMETRY_RGB_V:
      return intern_c_string ("rgb-vertical");
    case SKIA_PIXEL_GEOMETRY_BGR_V:
      return intern_c_string ("bgr-vertical");
    case SKIA_PIXEL_GEOMETRY_UNKNOWN:
    default:
      return intern_c_string ("unknown");
    }
}

DEFUN ("pwayl-skia-test-render-target-state",
       Fpwayl_skia_test_render_target_state,
       Spwayl_skia_test_render_target_state, 0, 1, 0,
       doc: /* Return Skia render-target descriptor diagnostics for FRAME.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
		make_float (out->scale),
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
       Fpwayl_skia_test_framebuffer_color_counts,
       Spwayl_skia_test_framebuffer_color_counts, 0, 2, 0,
       doc: /* Return red/green pixel counts from FRAME's render framebuffer.
Optional RECT is (X Y WIDTH HEIGHT) in logical pixels, defaulting to the
whole frame.  Value is (RENDER-WIDTH RENDER-HEIGHT RED-COUNT GREEN-COUNT
TRANSLUCENT-GREEN-COUNT BOUNDS), where BOUNDS is (MIN-X MIN-Y MAX-X MAX-Y) of
the red pixels in device coordinates, or nil.  */)
  (Lisp_Object frame, Lisp_Object rect)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  int render_width = out->render_width;
  int render_height = out->render_height;
  int rect_x = 0, rect_y = 0;
  int rect_width = FRAME_PIXEL_WIDTH (f);
  int rect_height = FRAME_PIXEL_HEIGHT (f);

  if (!NILP (rect)
      && (!pwayl_skia_test_decode_rect (rect, &rect_x, &rect_y,
				     &rect_width, &rect_height)
	  || rect_width <= 0 || rect_height <= 0))
    return Qnil;

  if (!out->skia.render_fbo || render_width <= 0 || render_height <= 0)
    return Qnil;

  /* Frame pixels are device pixels (GL is bottom-up).  */
  int x0 = max (0, rect_x);
  int x1 = min (render_width, rect_x + rect_width);
  int y0 = max (0, render_height - (rect_y + rect_height));
  int y1 = min (render_height, render_height - rect_y);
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
      skia_surface_flush (out->skia.surface);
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

DEFUN ("pwayl-skia-test-pixel-at", Fpwayl_skia_test_pixel_at,
       Spwayl_skia_test_pixel_at, 3, 3, 0,
       doc: /* Return (R G B A) of FRAME's render framebuffer at frame
pixel X, Y.  */)
  (Lisp_Object frame, Lisp_Object x, Lisp_Object y)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  CHECK_FIXNUM (x);
  CHECK_FIXNUM (y);
  int dx = XFIXNUM (x);
  int dy = out->render_height - 1 - XFIXNUM (y);

  if (!out->skia.render_fbo || dx < 0 || dy < 0
      || dx >= out->render_width || dy >= out->render_height)
    return Qnil;

  unsigned char px[4] = { 0, 0, 0, 0 };
  Lisp_Object result = Qnil;
  block_input ();
  if (pwayl_skia_test_make_current (f))
    {
      GLint old_fbo = 0;
      skia_surface_flush (out->skia.surface);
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

DEFUN ("pwayl-skia-test-dump-png", Fpwayl_skia_test_dump_png,
       Spwayl_skia_test_dump_png, 1, 2, 0,
       doc: /* Write FRAME's render surface to PATH as a PNG.
Return t on success.  */)
  (Lisp_Object path, Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  CHECK_STRING (path);

  if (!out->skia.surface)
    return Qnil;

  Lisp_Object result = Qnil;
  block_input ();
  if (pwayl_skia_test_make_current (f))
    {
      skia_surface_flush (out->skia.surface);
      FILE *fp = fopen (SSDATA (ENCODE_FILE (path)), "wb");
      if (fp)
	{
	  if (skia_surface_write_to_png (out->skia.surface,
					 pwayl_skia_test_png_write, fp))
	    result = Qt;
	  fclose (fp);
	}
    }
  unblock_input ();
  return result;
}

DEFUN ("pwayl-skia-test-context-state",
       Fpwayl_skia_test_context_state,
       Spwayl_skia_test_context_state, 1, 2, 0,
       doc: /* Return Wayland Skia/EGL context diagnostics for FRAME.  */)
  (Lisp_Object frame, Lisp_Object ensure_current)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  if (out->display_info->skia.gl_context)
    skia_gl_context_get_diagnostics (out->display_info->skia.gl_context,
				     &direct_context,
				     &resource_count,
				     &resource_bytes,
				     &max_resources,
				     &max_resource_bytes,
				     &purgeable_bytes);

  state = listn (9,
		 pwayl_skia_test_pointer (out->display_info->skia.egl_context),
		 pwayl_skia_test_pointer (out->display_info->skia.gl_context),
		 current == out->display_info->skia.egl_context ? Qt : Qnil,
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

DEFUN ("pwayl-skia-test-force-surface-update",
       Fpwayl_skia_test_force_surface_update,
       Spwayl_skia_test_force_surface_update, 0, 1, 0,
       doc: /* Force FRAME through Skia render-target replacement.
Return non-nil if the replacement path completed.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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

DEFUN ("pwayl-skia-test-clear-area", Fpwayl_skia_test_clear_area,
       Spwayl_skia_test_clear_area, 0, 1, 0,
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
  FRAME_RIF (f)->clear_frame_area (f, x + side, y, side, h);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list3 (pwayl_skia_test_rect (x, y, side, h),
		pwayl_skia_test_rect (x + side, y, side, h),
		pwayl_skia_test_rect (x + 2 * side, y, w - 2 * side, h));
}

DEFUN ("pwayl-skia-test-copy-bits-gl-error-return",
       Fpwayl_skia_test_copy_bits_gl_error_return,
       Spwayl_skia_test_copy_bits_gl_error_return, 0, 1, 0,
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
       Fpwayl_skia_test_copy_bits_snapshot_fallback,
       Spwayl_skia_test_copy_bits_snapshot_fallback, 0, 1, 0,
       doc: /* Exercise Wayland snapshot copy and return destination rect.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
       Fpwayl_skia_test_copy_bits_horizontal_overlap,
       Spwayl_skia_test_copy_bits_horizontal_overlap, 0, 1, 0,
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
       Fpwayl_skia_test_copy_bits_damage,
       Spwayl_skia_test_copy_bits_damage, 0, 1, 0,
       doc: /* Exercise snapshot-copy damage tracking and return
diagnostics.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
       Fpwayl_skia_test_copy_bits_batched,
       Spwayl_skia_test_copy_bits_batched, 0, 1, 0,
       doc: /* Exercise two copy requests in one Wayland copy batch.
Return the two destination rectangles.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  FRAME_RIF (f)->update_window_begin_hook (root);
  pwayl_copy_surface_area (f, x, y, dst_x, y, w, h);
  pwayl_copy_surface_area (f, x, y2, dst_x, y2, w, h);
  FRAME_RIF (f)->update_window_end_hook (root, false, false);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list2 (pwayl_skia_test_rect (dst_x, y, w, h),
		pwayl_skia_test_rect (dst_x, y2, w, h));
}

void
pwayl_defsubr_pwaylskia_tests (void)
{
  defsubr (&Spwayl_skia_test_framebuffer_size);
  defsubr (&Spwayl_skia_test_present_buffer_size);
  defsubr (&Spwayl_skia_test_render_target_state);
  defsubr (&Spwayl_skia_test_framebuffer_color_counts);
  defsubr (&Spwayl_skia_test_pixel_at);
  defsubr (&Spwayl_skia_test_dump_png);
  defsubr (&Spwayl_skia_test_gpu_resource_cache_state);
  defsubr (&Spwayl_skia_test_image_resource_keys);
  defsubr (&Spwayl_skia_test_gpu_resource_cache_probe);
  defsubr (&Spwayl_skia_test_image_texture_liveness);
  defsubr (&Spwayl_skia_test_context_state);
  defsubr (&Spwayl_skia_test_force_surface_update);
  defsubr (&Spwayl_skia_test_clear_area);
  defsubr (&Spwayl_skia_test_copy_bits_gl_error_return);
  defsubr (&Spwayl_skia_test_copy_bits_snapshot_fallback);
  defsubr (&Spwayl_skia_test_copy_bits_horizontal_overlap);
  defsubr (&Spwayl_skia_test_copy_bits_damage);
  defsubr (&Spwayl_skia_test_copy_bits_batched);
}
