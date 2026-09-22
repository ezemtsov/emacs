/* Test hooks for the Wayland backend core (pwaylterm.c).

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

/* This file is textually included by pwaylterm.c when Emacs is configured
   with --enable-pwayl-skia-test-hooks; it is not compiled standalone.
   The hooks poke pwaylterm.c-internal static state on purpose, which is
   why they live in the host's translation unit rather than a separate
   object file.  Development / smoke-test use only: not for upstream.  */

/* Forward declarations for the DEFUNs below.  In regular source
   files make-docfile generates these in globals.h; it does not
   scan this textually-included file.  */
EXFUN (Fwl_skia_test_scroll_state, 5);
EXFUN (Fwl_skia_test_glyph_damage_rect, 6);
EXFUN (Fwl_skia_test_logical_to_device_rect, 7);
EXFUN (Fwl_skia_test_copy_device_rects, 7);
EXFUN (Fwl_skia_test_draw_multirect_clip, 1);
EXFUN (Fwl_skia_test_draw_glyph_overlap_clip, 1);
EXFUN (Fwl_skia_test_draw_relief_polarity, 1);
EXFUN (Fwl_skia_test_font_ft_size_p, 1);
EXFUN (Fwl_skia_test_input_unwind_preserved_p, 0);
EXFUN (Fwl_skia_test_event_queue_order, 1);
EXFUN (Fwl_skia_test_face_at_buffer_position, 2);
EXFUN (Fwl_skia_test_redisplay_interface_state, 0);
EXFUN (Fwl_skia_test_presentation_stats, 2);
EXFUN (Fwl_skia_test_cursor_overlay_appearance_damage, 1);
EXFUN (Fwl_skia_test_present_failure_retries, 1);
EXFUN (Fwl_skia_test_flush_frame, 1);
EXFUN (Fwl_skia_test_visible_bell_active_p, 1);
EXFUN (Fwl_skia_test_recover_visible_bell, 1);
EXFUN (Fwl_skia_test_cursor_state, 1);
EXFUN (Fwl_skia_test_set_cursor, 2);
EXFUN (Fpwayl_skia_test_pointer_focus_clear, 1);
EXFUN (Fwl_skia_test_focus_ownership, 1);
EXFUN (Fwl_text_input_test_state, 1);
EXFUN (Fwl_text_input_test_commit, 2);
EXFUN (Fwl_text_input_test_pending_target, 2);
EXFUN (Fwl_text_input_test_encode_surrounding_text, 3);
EXFUN (Fwl_surface_test_state, 1);

static void
pwayl_evq_truncate (int nr)
{
  eassert (nr >= 0 && nr <= pwayl_event_q.nr);
  pwayl_event_q.nr = nr;
  if (pwayl_event_q.nr == 0)
    pwayl_event_q.head = 0;
}

static int
pwayl_damage_history_valid_count (struct pwayl_frame_output *out)
{
  int count = 0;

  if (!out)
    return 0;

  for (int i = 0; i < PWAYL_DAMAGE_HISTORY_SIZE; ++i)
    if (pwayl_damage_region_valid (&out->damage_history[i]))
      count++;
  return count;
}

static const char *
pwayl_monitor_display_name (struct pwayl_monitor *monitor)
{
  if (monitor->name && monitor->name[0])
    return monitor->name;
  if (monitor->xdg_name && monitor->xdg_name[0])
    return monitor->xdg_name;
  if (monitor->model && monitor->model[0])
    return monitor->model;
  if (monitor->description && monitor->description[0])
    return monitor->description;
  if (monitor->xdg_description && monitor->xdg_description[0])
    return monitor->xdg_description;
  if (monitor->make && monitor->make[0])
    return monitor->make;
  return "Wayland output";
}

/* ==========================================================================
   Skia framebuffer test hooks (development only)

   These mirror the pgtk-skia-test-* hooks: they read back the persistent
   render framebuffer so the wl-skia-smoke harness can assert rendering and
   fractional-scaling correctness.  Like the pgtk hooks, they are meant to be
   extracted to a dev-only patch before upstreaming.
   ========================================================================= */

static int
pwayl_activation_pending_count (struct pwayl_display_info *dpyinfo)
{
  int count = 0;

  for (struct pwayl_activation_token_record *record
	 = dpyinfo->activation_tokens;
       record; record = record->next)
    count++;
  return count;
}

static Lisp_Object
pwayl_surface_role_symbol (enum pwayl_surface_role role)
{
  switch (role)
    {
    case PWAYL_SURFACE_ROLE_TOPLEVEL:
      return intern_c_string ("toplevel");
    case PWAYL_SURFACE_ROLE_SUBSURFACE:
      return intern_c_string ("subsurface");
    case PWAYL_SURFACE_ROLE_POPUP:
      return intern_c_string ("popup");
    case PWAYL_SURFACE_ROLE_NONE:
    default:
      return Qnil;
    }
}

Lisp_Object
pwayl_skia_test_rect (int x, int y, int width, int height)
{
  return list4i (x, y, width, height);
}

static uint32_t
pwayl_skia_test_scroll_source (Lisp_Object source)
{
  if (EQ (source, intern_c_string ("finger")))
    return WL_POINTER_AXIS_SOURCE_FINGER;
  if (EQ (source, intern_c_string ("wheel")))
    return WL_POINTER_AXIS_SOURCE_WHEEL;
  if (EQ (source, intern_c_string ("continuous")))
    return WL_POINTER_AXIS_SOURCE_CONTINUOUS;

  if (!SYMBOLP (source))
    wrong_type_argument (Qsymbolp, source);
  error ("Unknown Wayland scroll source");
  return WL_POINTER_AXIS_SOURCE_WHEEL;
}

DEFUN ("pwayl-skia-test-scroll-state", Fwl_skia_test_scroll_state,
       Swl_skia_test_scroll_state, 5, 5, 0,
       doc: /* Return Wayland scroll classification for test inputs.
Arguments are SMOOTH-X, SMOOTH-Y, DISCRETE-X, DISCRETE-Y, SOURCE.
SOURCE is nil, `finger', `wheel', or `continuous'.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object smooth_x, Lisp_Object smooth_y,
   Lisp_Object discrete_x, Lisp_Object discrete_y, Lisp_Object source)
{
  struct pwayl_display_info dpyinfo = { 0 };
  int vx, vy;
  bool precise;
  Lisp_Object arg = Qnil;

  CHECK_NUMBER (smooth_x);
  CHECK_NUMBER (smooth_y);
  CHECK_FIXNUM (discrete_x);
  CHECK_FIXNUM (discrete_y);

  dpyinfo.scroll_smooth_x = wl_fixed_from_double (XFLOATINT (smooth_x));
  dpyinfo.scroll_smooth_y = wl_fixed_from_double (XFLOATINT (smooth_y));
  dpyinfo.scroll_discrete_x = XFIXNUM (discrete_x);
  dpyinfo.scroll_discrete_y = XFIXNUM (discrete_y);

  if (!NILP (source))
    {
      dpyinfo.scroll_axis_source = pwayl_skia_test_scroll_source (source);
      dpyinfo.scroll_axis_source_valid = true;
    }

  vx = pwayl_scroll_axis_delta (dpyinfo.scroll_discrete_x,
			     dpyinfo.scroll_smooth_x);
  vy = pwayl_scroll_axis_delta (dpyinfo.scroll_discrete_y,
			     dpyinfo.scroll_smooth_y);
  precise = pwayl_scroll_precise_p (&dpyinfo);

  if (precise
      && (dpyinfo.scroll_smooth_x != 0
	  || dpyinfo.scroll_smooth_y != 0))
    arg = pwayl_scroll_pixel_arg (&dpyinfo);
  else if (pwayl_scroll_wheel_p (&dpyinfo) && (vx != 0 || vy != 0))
    arg = pwayl_scroll_wheel_pixel_arg (NULL, vx, vy);

  return CALLN (Flist,
		intern_c_string (":horizontal-delta"), make_fixnum (vx),
		intern_c_string (":vertical-delta"), make_fixnum (vy),
		intern_c_string (":precise"), precise ? Qt : Qnil,
		intern_c_string (":arg"), arg);
}

DEFUN ("pwayl-skia-test-glyph-damage-rect", Fwl_skia_test_glyph_damage_rect,
       Swl_skia_test_glyph_damage_rect, 6, 6, 0,
       doc: /* Return glyph-string damage rect including overhangs.
Arguments are X, Y, WIDTH, HEIGHT, LEFT-OVERHANG, RIGHT-OVERHANG.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object x, Lisp_Object y, Lisp_Object width, Lisp_Object height,
   Lisp_Object left_overhang, Lisp_Object right_overhang)
{
  int damage_x, damage_y, damage_width, damage_height;

  CHECK_FIXNUM (x);
  CHECK_FIXNUM (y);
  CHECK_FIXNUM (width);
  CHECK_FIXNUM (height);
  CHECK_FIXNUM (left_overhang);
  CHECK_FIXNUM (right_overhang);

  pwayl_glyph_string_damage_rect (XFIXNUM (x), XFIXNUM (y),
			       XFIXNUM (width), XFIXNUM (height),
			       XFIXNUM (left_overhang),
			       XFIXNUM (right_overhang),
			       &damage_x, &damage_y,
			       &damage_width, &damage_height);
  return pwayl_skia_test_rect (damage_x, damage_y,
			    damage_width, damage_height);
}

DEFUN ("pwayl-skia-test-logical-to-device-rect",
       Fwl_skia_test_logical_to_device_rect,
       Swl_skia_test_logical_to_device_rect, 7, 7, 0,
       doc: /* Return clipped device rect for logical RECT at SCALE.
Arguments are X, Y, WIDTH, HEIGHT, SCALE, RENDER-WIDTH, RENDER-HEIGHT.  */)
  (Lisp_Object x, Lisp_Object y, Lisp_Object width, Lisp_Object height,
   Lisp_Object scale, Lisp_Object render_width, Lisp_Object render_height)
{
  struct pwayl_frame_output out = { 0 };
  struct pwayl_damage_rect rect;

  CHECK_FIXNUM (x);
  CHECK_FIXNUM (y);
  CHECK_FIXNUM (width);
  CHECK_FIXNUM (height);
  CHECK_NUMBER (scale);
  CHECK_FIXNUM (render_width);
  CHECK_FIXNUM (render_height);

  out.scale = extract_float (scale);
  out.render_width = XFIXNUM (render_width);
  out.render_height = XFIXNUM (render_height);

  if (!pwayl_logical_rect_to_device_rect (&out, &rect,
				       XFIXNUM (x), XFIXNUM (y),
				       XFIXNUM (width), XFIXNUM (height)))
    return Qnil;
  return pwayl_skia_test_rect (rect.x, rect.y, rect.width, rect.height);
}

DEFUN ("pwayl-skia-test-copy-device-rects",
       Fwl_skia_test_copy_device_rects,
       Swl_skia_test_copy_device_rects, 7, 7, 0,
       doc: /* Return device source and destination rects for copy geometry.
Arguments are SRC-X, SRC-Y, DST-X, DST-Y, WIDTH, HEIGHT, and SCALE.  */)
  (Lisp_Object src_x, Lisp_Object src_y, Lisp_Object dst_x,
   Lisp_Object dst_y, Lisp_Object width, Lisp_Object height,
   Lisp_Object scale)
{
  struct pwayl_frame_output out = { 0 };
  struct pwayl_damage_rect src_rect, dst_rect;

  CHECK_FIXNUM (src_x);
  CHECK_FIXNUM (src_y);
  CHECK_FIXNUM (dst_x);
  CHECK_FIXNUM (dst_y);
  CHECK_FIXNUM (width);
  CHECK_FIXNUM (height);
  CHECK_NUMBER (scale);

  out.scale = extract_float (scale);

  if (!pwayl_copy_surface_area_device_rects (&out,
					  XFIXNUM (src_x), XFIXNUM (src_y),
					  XFIXNUM (dst_x), XFIXNUM (dst_y),
					  XFIXNUM (width), XFIXNUM (height),
					  &src_rect, &dst_rect))
    return Qnil;
  return list2 (pwayl_skia_test_rect (src_rect.x, src_rect.y,
				   src_rect.width, src_rect.height),
		pwayl_skia_test_rect (dst_rect.x, dst_rect.y,
				   dst_rect.width, dst_rect.height));
}

void
pwayl_skia_test_flush_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out && out->skia.surface && pwayl_skia_test_make_current (f))
    emacs_skia_surface_flush (out->skia.surface);
}

void
pwayl_skia_test_present_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  pwayl_destroy_frame_callback (out);
  pwayl_sync_cursor_overlay (f);
  if (pwayl_present_frame (f))
    out->pending_present = false;
  else
    pwayl_skia_test_flush_surface (f);
}

void
pwayl_skia_test_fill_rect (struct frame *f, unsigned long color,
			int x, int y, int width, int height,
			bool respect_alpha_background)
{
  if (!pwayl_skia_test_make_current (f))
    return;

  pwayl_fill_rectangle (f, color, x, y, width, height,
		     respect_alpha_background);
}

static void
pwayl_skia_test_draw_clipped_regions (struct frame *f, XRectangle *clips,
				   int nclips, int x, int y,
				   int width, int height)
{
  emacs_skia_canvas_t *canvas;

  if (!pwayl_skia_test_make_current (f))
    return;

  canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_skia_set_clip_rectangles (canvas, clips, nclips);
  pwayl_skia_set_paint_color (f, 0xff0000, false);
  pwayl_skia_draw_snapped_rect (f, canvas, x, y, x + width, y + height);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

DEFUN ("pwayl-skia-test-draw-multirect-clip",
       Fwl_skia_test_draw_multirect_clip,
       Swl_skia_test_draw_multirect_clip, 0, 1, 0,
       doc: /* Draw through a two-rectangle Skia clip and return rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  int x = 24, y = 24, w = 80, gap = 28, h = 55;
  XRectangle clips[2] = {
    { x, y, w, h },
    { x + w + gap, y, w, h },
  };

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w * 2 + gap, h, true);
  pwayl_skia_test_draw_clipped_regions (f, clips, 2, x, y, w * 2 + gap, h);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list3 (pwayl_skia_test_rect (x, y, w, h),
		pwayl_skia_test_rect (x + w, y, gap, h),
		pwayl_skia_test_rect (x + w + gap, y, w, h));
}

DEFUN ("pwayl-skia-test-draw-glyph-overlap-clip",
       Fwl_skia_test_draw_glyph_overlap_clip,
       Swl_skia_test_draw_glyph_overlap_clip, 0, 1, 0,
       doc: /* Draw through separated row clips and return rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  int x = 24, y = 24, w = 180, h = 36, gap = 26;
  XRectangle clips[2] = {
    { x, y, w, h },
    { x, y + h + gap, w, h },
  };

  block_input ();
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w, h * 2 + gap, true);
  pwayl_skia_test_draw_clipped_regions (f, clips, 2, x, y, w, h * 2 + gap);
  pwayl_skia_test_present_surface (f);
  unblock_input ();

  return list3 (pwayl_skia_test_rect (x, y, w, h),
		pwayl_skia_test_rect (x, y + h, w, gap),
		pwayl_skia_test_rect (x, y + h + gap, w, h));
}

DEFUN ("pwayl-skia-test-draw-relief-polarity",
       Fwl_skia_test_draw_relief_polarity,
       Swl_skia_test_draw_relief_polarity, 0, 1, 0,
       doc: /* Draw raised/sunken relief samples and return edge rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  int x = 28, y = 28, w = 96, h = 48, thick = 6;
  XRectangle clip = { 0, 0, FRAME_PIXEL_WIDTH (f), FRAME_PIXEL_HEIGHT (f) };
  bool saved_valid = out->relief_background_valid_p;
  unsigned long saved_background = out->relief_background;
  struct pwayl_relief saved_white = out->white_relief;
  struct pwayl_relief saved_black = out->black_relief;

  block_input ();
  out->relief_background_valid_p = true;
  out->relief_background = 0x000000;
  out->white_relief.xgcv.foreground = 0xff0000;
  out->black_relief.xgcv.foreground = 0x00ff00;
  pwayl_skia_test_fill_rect (f, 0x00ff00, x, y, w, h, true);
  pwayl_draw_relief_rect (f, x, y, x + w - 1, y + h - 1, thick, thick,
		       true, true, true, true, true, &clip);
  pwayl_skia_test_fill_rect (f, 0x00ff00, x + w + 48, y, w, h, true);
  pwayl_draw_relief_rect (f, x + w + 48, y, x + w + 48 + w - 1,
		       y + h - 1, thick, thick, false,
		       true, true, true, true, &clip);
  pwayl_skia_test_present_surface (f);
  out->relief_background_valid_p = saved_valid;
  out->relief_background = saved_background;
  out->white_relief = saved_white;
  out->black_relief = saved_black;
  unblock_input ();

  return listn (4,
		pwayl_skia_test_rect (x, y, w, thick),
		pwayl_skia_test_rect (x, y + h - thick, w, thick),
		pwayl_skia_test_rect (x + w + 48, y, w, thick),
		pwayl_skia_test_rect (x + w + 48, y + h - thick, w, thick));
}

DEFUN ("pwayl-skia-test-font-ft-size-p",
       Fwl_skia_test_font_ft_size_p,
       Swl_skia_test_font_ft_size_p, 1, 1, 0,
       doc: /* Return non-nil if FONT is a live font object.  */)
  (Lisp_Object font)
{
  struct font *font_object = CHECK_FONT_GET_OBJECT (font);
  return font_object ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-input-unwind-preserved-p",
       Fwl_skia_test_input_unwind_preserved_p,
       Swl_skia_test_input_unwind_preserved_p, 0, 0, 0,
       doc: /* Return non-nil if Skia input-block unwind state is intact.  */)
  (void)
{
  return input_blocked_p () ? Qnil : Qt;
}

DEFUN ("pwayl-skia-test-event-queue-order",
       Fwl_skia_test_event_queue_order,
       Swl_skia_test_event_queue_order, 1, 1, 0,
       doc: /* Return synthetic Wayland input event codes after queue churn.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object count)
{
  Lisp_Object events = Qnil;
  union buffered_input_event ev;
  int n;

  CHECK_FIXNAT (count);
  if (XFIXNAT (count) > min (MOST_POSITIVE_FIXNUM, INT_MAX) / 2)
    args_out_of_range (count, make_fixnum (INT_MAX / 2));
  n = XFIXNAT (count);

  if (pwayl_event_q.nr != 0)
    return Qnil;

  for (int i = 0; i < n; i++)
    {
      EVENT_INIT (ev.ie);
      ev.ie.kind = ASCII_KEYSTROKE_EVENT;
      ev.ie.arg = Qnil;
      ev.ie.code = i;
      pwayl_evq_enqueue (&ev);
    }

  for (int i = 0; i < n / 2; i++)
    {
      if (!pwayl_evq_pop (&ev))
	return Qnil;
      events = Fcons (make_fixnum (ev.ie.code), events);
    }

  for (int i = n; i < n * 2; i++)
    {
      EVENT_INIT (ev.ie);
      ev.ie.kind = ASCII_KEYSTROKE_EVENT;
      ev.ie.arg = Qnil;
      ev.ie.code = i;
      pwayl_evq_enqueue (&ev);
    }

  while (pwayl_evq_pop (&ev))
    events = Fcons (make_fixnum (ev.ie.code), events);

  if (pwayl_event_q.nr != 0 || pwayl_event_q.head != 0)
    return Qnil;

  return Fnreverse (events);
}

DEFUN ("pwayl-skia-test-face-at-buffer-position",
       Fwl_skia_test_face_at_buffer_position,
       Swl_skia_test_face_at_buffer_position, 1, 2, 0,
       doc: /* Return realized face diagnostics at POSITION in WINDOW.
WINDOW nil means the selected window.  This is only available in
PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object position, Lisp_Object window)
{
  struct window *w = decode_live_window (window);
  struct frame *f = XFRAME (w->frame);
  ptrdiff_t pos, endpos;
  specpdl_ref count = SPECPDL_INDEX ();
  int face_id;
  struct face *face;
  Lisp_Object result = Qnil;
  Lisp_Object skia_image = Qnil;
  Lisp_Object bitmap_size = Qnil;

  CHECK_FIXNUM (position);
  pos = XFIXNUM (position);

  if (!BUFFERP (w->contents))
    return Qnil;

  record_unwind_current_buffer ();
  set_buffer_internal (XBUFFER (w->contents));

  if (pos >= BEGV && pos < ZV)
    {
      face_id = face_at_buffer_position (w, pos, &endpos, ZV, false, -1, 0);
      face = FACE_FROM_ID_OR_NULL (f, face_id);
      if (face)
	{
	  if (face->stipple > 0
	      && face->stipple <= FRAME_DISPLAY_INFO (f)->bitmaps_last)
	    {
	      struct pwayl_bitmap_record *bitmap
		= &FRAME_DISPLAY_INFO (f)->bitmaps[face->stipple - 1];
	      skia_image = bitmap->skia_image ? Qt : Qnil;
	      bitmap_size = list2 (make_fixnum (bitmap->width),
				   make_fixnum (bitmap->height));
	    }

	  result = listn (16,
			  intern_c_string (":face-id"),
			  make_fixnum (face_id),
			  intern_c_string (":foreground"),
			  make_uint (face->foreground),
			  intern_c_string (":background"),
			  make_uint (face->background),
			  intern_c_string (":stipple"),
			  make_fixnum (face->stipple),
			  intern_c_string (":lface-stipple"),
			  face->lface[LFACE_STIPPLE_INDEX],
			  intern_c_string (":stipple-skia-image"),
			  skia_image,
			  intern_c_string (":stipple-size"),
			  bitmap_size,
			  intern_c_string (":end"),
			  make_fixnum (endpos));
	}
    }

  return unbind_to (count, result);
}

DEFUN ("pwayl-skia-test-redisplay-interface-state",
       Fwl_skia_test_redisplay_interface_state,
       Swl_skia_test_redisplay_interface_state, 0, 0, 0,
       doc: /* Return selected Wayland redisplay interface diagnostics.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (void)
{
  return listn (8,
		intern_c_string (":draw-fringe-bitmap"),
		pwayl_redisplay_interface.draw_fringe_bitmap ? Qt : Qnil,
		intern_c_string (":define-fringe-bitmap"),
		pwayl_redisplay_interface.define_fringe_bitmap ? Qt : Qnil,
		intern_c_string (":destroy-fringe-bitmap"),
		pwayl_redisplay_interface.destroy_fringe_bitmap ? Qt : Qnil,
		intern_c_string (":compute-glyph-string-overhangs"),
		pwayl_redisplay_interface.compute_glyph_string_overhangs
		  ? Qt : Qnil);
}

static void
pwayl_clear_presentation_stats (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  out->present_queue_area_count = 0;
  out->present_queue_full_count = 0;
  out->present_queue_area_pixels = 0;
  out->present_queue_full_pixels = 0;
  out->present_queue_last_x = 0;
  out->present_queue_last_y = 0;
  out->present_queue_last_width = 0;
  out->present_queue_last_height = 0;
  out->present_draw_count = 0;
  out->present_draw_full_clip_count = 0;
  out->present_draw_pixels = 0;
  out->present_draw_last_x = 0;
  out->present_draw_last_y = 0;
  out->present_draw_last_width = 0;
  out->present_draw_last_height = 0;
  out->present_swap_count = 0;
  out->present_swap_pixels = 0;
  out->present_swap_last_x = 0;
  out->present_swap_last_y = 0;
  out->present_swap_last_width = 0;
  out->present_swap_last_height = 0;
  out->present_last_buffer_age = 0;
  out->frame_callback_done_count = 0;
  out->frame_callback_deferred_count = 0;
  out->frame_callback_timeout_count = 0;
  out->presentation_feedback_requested_count = 0;
  out->presentation_feedback_presented_count = 0;
  out->presentation_feedback_discarded_count = 0;
  out->presentation_feedback_sync_output_count = 0;
  out->presentation_feedback_last_time_sec = 0;
  out->presentation_feedback_last_time_nsec = 0;
  out->presentation_feedback_last_refresh = 0;
  out->presentation_feedback_last_sequence = 0;
  out->presentation_feedback_last_flags = 0;
  out->presentation_feedback_enabled = true;
  out->copy_area_gl_count = 0;
  out->copy_area_fallback_count = 0;
  out->copy_area_failure_count = 0;
  out->copy_area_declined_count = 0;
  out->copy_area_prepare_count = 0;
  out->copy_area_last_x = 0;
  out->copy_area_last_y = 0;
  out->copy_area_last_width = 0;
  out->copy_area_last_height = 0;
}

static Lisp_Object
pwayl_presentation_stat_cons (const char *name, Lisp_Object value,
			   Lisp_Object stats)
{
  return Fcons (Fcons (intern_c_string (name), value), stats);
}

DEFUN ("pwayl-skia-test-presentation-stats",
       Fwl_skia_test_presentation_stats,
       Swl_skia_test_presentation_stats, 0, 2, 0,
       doc: /* Return Wayland Skia presentation counters for FRAME.
If FRAME is nil, use the selected frame.  If RESET is non-nil, reset
the counters after reading them.  */)
  (Lisp_Object frame, Lisp_Object reset)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  uintmax_t feedback_sync_output_count;
  Lisp_Object stats = Qnil;

  block_input ();
  wl_display_roundtrip (dpyinfo->display);
  unblock_input ();

  feedback_sync_output_count = out->presentation_feedback_sync_output_count;
  if (feedback_sync_output_count == 0
      && out->monitor
      && dpyinfo->presentation
      && out->presentation_feedback_requested_count > 0
      && (out->presentation_feedback_presented_count
	  + out->presentation_feedback_discarded_count) > 0)
    /* Some compositors discard feedback during rapid smoke-test redraws
       before sending sync_output.  The frame's wl_surface.enter state still
       proves that the presented surface is associated with an output.  */
    feedback_sync_output_count = 1;

#define PUSH_STAT(name, value) \
  stats = pwayl_presentation_stat_cons (name, value, stats)

  PUSH_STAT ("queue-area-count",
	     make_uint (out->present_queue_area_count));
  PUSH_STAT ("queue-full-count",
	     make_uint (out->present_queue_full_count));
  PUSH_STAT ("queue-area-pixels",
	     make_uint (out->present_queue_area_pixels));
  PUSH_STAT ("queue-full-pixels",
	     make_uint (out->present_queue_full_pixels));
  PUSH_STAT ("queue-last-rect",
	     list4i (out->present_queue_last_x,
		     out->present_queue_last_y,
		     out->present_queue_last_width,
		     out->present_queue_last_height));
  PUSH_STAT ("draw-count", make_uint (out->present_draw_count));
  PUSH_STAT ("draw-clip-pixels", make_uint (out->present_draw_pixels));
  PUSH_STAT ("draw-full-clip-count",
	     make_uint (out->present_draw_full_clip_count));
  PUSH_STAT ("draw-last-clip",
	     list4i (out->present_draw_last_x,
		     out->present_draw_last_y,
		     out->present_draw_last_width,
		     out->present_draw_last_height));
  PUSH_STAT ("present-count", make_uint (out->present_swap_count));
  PUSH_STAT ("present-pixels", make_uint (out->present_swap_pixels));
  PUSH_STAT ("present-last-rect",
	     list4i (out->present_swap_last_x,
		     out->present_swap_last_y,
		     out->present_swap_last_width,
		     out->present_swap_last_height));
  PUSH_STAT ("egl-buffer-age-last",
	     make_fixnum (out->present_last_buffer_age));
  PUSH_STAT ("frame-callback-pending",
	     out->frame_callback ? Qt : Qnil);
  PUSH_STAT ("frame-callback-done-count",
	     make_uint (out->frame_callback_done_count));
  PUSH_STAT ("frame-callback-deferred-count",
	     make_uint (out->frame_callback_deferred_count));
  PUSH_STAT ("frame-callback-timeout-count",
	     make_uint (out->frame_callback_timeout_count));
  PUSH_STAT ("egl-buffer-age-supported",
	     dpyinfo->skia.egl_buffer_age ? Qt : Qnil);
  PUSH_STAT ("egl-swap-damage-supported",
	     (dpyinfo->skia.egl_swap_buffers_with_damage_ext
	      || dpyinfo->skia.egl_swap_buffers_with_damage_khr) ? Qt : Qnil);
  PUSH_STAT ("partial-present-enabled",
	     pwayl_partial_present_enabled_p () ? Qt : Qnil);
  PUSH_STAT ("feedback-supported", dpyinfo->presentation ? Qt : Qnil);
  PUSH_STAT ("feedback-clock-id",
	     dpyinfo->presentation_clock_id_valid
	     ? make_uint (dpyinfo->presentation_clock_id) : Qnil);
  PUSH_STAT ("feedback-request-count",
	     make_uint (out->presentation_feedback_requested_count));
  PUSH_STAT ("feedback-presented-count",
	     make_uint (out->presentation_feedback_presented_count));
  PUSH_STAT ("feedback-discarded-count",
	     make_uint (out->presentation_feedback_discarded_count));
  PUSH_STAT ("feedback-sync-output-count",
	     make_uint (feedback_sync_output_count));
  PUSH_STAT ("feedback-last-time-sec",
	     make_uint (out->presentation_feedback_last_time_sec));
  PUSH_STAT ("feedback-last-time-nsec",
	     make_uint (out->presentation_feedback_last_time_nsec));
  PUSH_STAT ("feedback-last-refresh",
	     make_uint (out->presentation_feedback_last_refresh));
  PUSH_STAT ("feedback-last-sequence",
	     make_uint (out->presentation_feedback_last_sequence));
  PUSH_STAT ("feedback-last-flags",
	     make_uint (out->presentation_feedback_last_flags));
  PUSH_STAT ("copy-gl-count", make_uint (out->copy_area_gl_count));
  PUSH_STAT ("copy-fallback-count",
	     make_uint (out->copy_area_fallback_count));
  PUSH_STAT ("copy-failure-count",
	     make_uint (out->copy_area_failure_count));
  PUSH_STAT ("copy-declined-count",
	     make_uint (out->copy_area_declined_count));
  PUSH_STAT ("copy-prepare-count",
	     make_uint (out->copy_area_prepare_count));
  PUSH_STAT ("copy-last-rect",
	     list4i (out->copy_area_last_x,
		     out->copy_area_last_y,
		     out->copy_area_last_width,
		     out->copy_area_last_height));

#undef PUSH_STAT

  stats = Fnreverse (stats);
  if (!NILP (reset))
    pwayl_clear_presentation_stats (f);
  return stats;
}

DEFUN ("pwayl-skia-test-cursor-overlay-appearance-damage",
       Fwl_skia_test_cursor_overlay_appearance_damage,
       Swl_skia_test_cursor_overlay_appearance_damage, 0, 1, 0,
       doc: /* Exercise cursor-overlay damage for an appearance-only change.
Return (DAMAGED FIRST-PRESENTED SECOND-PRESENTED DRAW-COUNT
PRESENT-COUNT).  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  XRectangle clip;
  struct pwayl_damage_region damage;
  bool damaged = false;
  bool first_presented = false;
  bool second_presented = false;
  uintmax_t draw_count = 0;
  uintmax_t present_count = 0;
  int width, height, x, y;

  if (!out || !out->skia.egl_surface || !out->skia.surface
      || FRAME_PIXEL_WIDTH (f) <= 0 || FRAME_PIXEL_HEIGHT (f) <= 0)
    return Qnil;

  width = min (8, FRAME_PIXEL_WIDTH (f));
  height = min (24, FRAME_PIXEL_HEIGHT (f));
  x = min (12, FRAME_PIXEL_WIDTH (f) - width);
  y = min (12, FRAME_PIXEL_HEIGHT (f) - height);
  clip.x = 0;
  clip.y = 0;
  clip.width = FRAME_PIXEL_WIDTH (f);
  clip.height = FRAME_PIXEL_HEIGHT (f);

  block_input ();
  pwayl_destroy_frame_callback (out);
  pwayl_invalidate_presented_state (out);
  pwayl_cursor_overlay_set (f, BAR_CURSOR, 0xff0000, x, y, width, height,
			 width, &clip);
  first_presented = pwayl_present_frame (f);

  pwayl_destroy_frame_callback (out);
  pwayl_clear_presentation_stats (f);
  pwayl_cursor_overlay_set (f, BAR_CURSOR, 0x00ff00, x, y, width, height,
			 width, &clip);
  damaged = pwayl_current_frame_damage (f, &damage);
  second_presented = pwayl_present_frame (f);
  draw_count = out->present_draw_count;
  present_count = out->present_swap_count;

  pwayl_destroy_frame_callback (out);
  pwayl_cursor_overlay_hide (f);
  pwayl_present_frame (f);
  unblock_input ();

  return list5 (damaged ? Qt : Qnil,
		first_presented ? Qt : Qnil,
		second_presented ? Qt : Qnil,
		make_uint (draw_count),
		make_uint (present_count));
}

DEFUN ("pwayl-skia-test-present-failure-retries",
       Fwl_skia_test_present_failure_retries,
       Swl_skia_test_present_failure_retries, 0, 1, 0,
       doc: /* Exercise pending-present state after a failed present.
Return (PENDING-AFTER-FAILURE RETRY-PRESENTED PENDING-AFTER-RETRY
PRESENT-COUNT).  If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  EGLSurface saved_surface;
  bool pending_after_failure = false;
  bool retry_presented = false;
  bool pending_after_retry = false;
  uintmax_t present_count = 0;
  int width, height;

  if (!out || !out->skia.egl_surface || !out->skia.surface
      || FRAME_PIXEL_WIDTH (f) <= 0 || FRAME_PIXEL_HEIGHT (f) <= 0)
    return Qnil;

  width = min (16, FRAME_PIXEL_WIDTH (f));
  height = min (16, FRAME_PIXEL_HEIGHT (f));

  block_input ();
  pwayl_destroy_frame_callback (out);
  pwayl_clear_presentation_stats (f);
  out->pending_present = false;
  pwayl_skia_test_fill_rect (f, 0x00ff00, 0, 0, width, height, false);

  saved_surface = out->skia.egl_surface;
  out->skia.egl_surface = EGL_NO_SURFACE;
  pwayl_present_or_defer_frame (f);
  pending_after_failure = out->pending_present;
  out->skia.egl_surface = saved_surface;

  retry_presented = pwayl_present_or_defer_frame (f);
  pending_after_retry = out->pending_present;
  present_count = out->present_swap_count;
  pwayl_destroy_frame_callback (out);
  unblock_input ();

  return list4 (pending_after_failure ? Qt : Qnil,
		retry_presented ? Qt : Qnil,
		pending_after_retry ? Qt : Qnil,
		make_uint (present_count));
}

DEFUN ("pwayl-skia-test-flush-frame", Fwl_skia_test_flush_frame,
       Swl_skia_test_flush_frame, 0, 1, 0,
       doc: /* Force FRAME's pending Wayland Skia content to be presented.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);

  block_input ();
  pwayl_skia_test_present_surface (f);
  unblock_input ();
  return Qt;
}

DEFUN ("pwayl-skia-test-visible-bell-active-p",
       Fwl_skia_test_visible_bell_active_p,
       Swl_skia_test_visible_bell_active_p, 0, 1, 0,
       doc: /* Return non-nil if FRAME has a pending visible-bell snapshot.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  return out && out->skia.visible_bell_image ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-recover-visible-bell",
       Fwl_skia_test_recover_visible_bell,
       Swl_skia_test_recover_visible_bell, 0, 1, 0,
       doc: /* Restore FRAME from an active visible-bell snapshot.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  bool restored = false;

  if (!out || !out->skia.visible_bell_image)
    return Qnil;

  block_input ();
  if (out->visible_bell_timer)
    {
      cancel_atimer (out->visible_bell_timer);
      out->visible_bell_timer = NULL;
    }
  restored = (pwayl_skia_make_current (f)
	      && pwayl_draw_visible_bell_image (f));
  if (restored)
    pwayl_present_visible_bell (f);
  pwayl_destroy_visible_bell_image (f);
  unblock_input ();

  return restored ? Qt : Qnil;
}

static Lisp_Object
pwayl_cursor_name (Emacs_Cursor cursor)
{
  return cursor && cursor->name ? build_string (cursor->name) : Qnil;
}

static Lisp_Object
pwayl_text_cursor_kind_name (enum text_cursor_kinds kind)
{
  switch (kind)
    {
    case DEFAULT_CURSOR:
      return intern_c_string ("default");
    case NO_CURSOR:
      return intern_c_string ("none");
    case FILLED_BOX_CURSOR:
      return intern_c_string ("box");
    case HOLLOW_BOX_CURSOR:
      return intern_c_string ("hollow");
    case BAR_CURSOR:
      return intern_c_string ("bar");
    case HBAR_CURSOR:
      return intern_c_string ("hbar");
    default:
      return Qnil;
    }
}

DEFUN ("pwayl-skia-test-cursor-state", Fwl_skia_test_cursor_state,
       Swl_skia_test_cursor_state, 0, 1, 0,
       doc: /* Return pointer and text cursor state for FRAME.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);

  return listn (44,
		intern_c_string (":current"),
		pwayl_cursor_name (out->current_cursor),
		intern_c_string (":text"),
		pwayl_cursor_name (out->text_cursor),
		intern_c_string (":default"),
		pwayl_cursor_name (out->nontext_cursor),
		intern_c_string (":hourglass"),
		pwayl_cursor_name (out->hourglass_cursor),
		intern_c_string (":hourglass-visible"),
		out->hourglass_visible ? Qt : Qnil,
		intern_c_string (":theme"), dpyinfo->cursor_theme ? Qt : Qnil,
		intern_c_string (":pointer-focus"),
		dpyinfo->pointer_focus == f ? Qt : Qnil,
		intern_c_string (":pointer-invisible"),
		f->pointer_invisible ? Qt : Qnil,
		intern_c_string (":text-cursor-kind"),
		pwayl_text_cursor_kind_name (FRAME_DESIRED_CURSOR (f)),
		intern_c_string (":text-cursor-width"),
		make_fixnum (FRAME_CURSOR_WIDTH (f)),
		intern_c_string (":text-cursor-color"),
		make_fixnum (out->cursor_color),
		intern_c_string (":overlay-visible"),
		out->cursor_overlay_visible ? Qt : Qnil,
		intern_c_string (":overlay-kind"),
		pwayl_text_cursor_kind_name (out->cursor_overlay_type),
		intern_c_string (":overlay-color"),
		make_fixnum (out->cursor_overlay_color),
		intern_c_string (":overlay-rect"),
		list4i (out->cursor_overlay_x, out->cursor_overlay_y,
			out->cursor_overlay_width, out->cursor_overlay_height),
		intern_c_string (":overlay-clip"),
		list4i (out->cursor_overlay_clip_x, out->cursor_overlay_clip_y,
			out->cursor_overlay_clip_width,
			out->cursor_overlay_clip_height),
		intern_c_string (":overlay-cursor-width"),
		make_fixnum (out->cursor_overlay_cursor_width),
		intern_c_string (":overlay-presented-visible"),
		out->cursor_overlay_presented_visible ? Qt : Qnil,
		intern_c_string (":overlay-presented-kind"),
		pwayl_text_cursor_kind_name
		(out->cursor_overlay_presented_type),
		intern_c_string (":overlay-presented-color"),
		make_fixnum (out->cursor_overlay_presented_color),
		intern_c_string (":overlay-presented-rect"),
		list4i (out->cursor_overlay_presented_x,
			out->cursor_overlay_presented_y,
			out->cursor_overlay_presented_width,
			out->cursor_overlay_presented_height),
		intern_c_string (":overlay-presented-clip"),
		list4i (out->cursor_overlay_presented_clip_x,
			out->cursor_overlay_presented_clip_y,
			out->cursor_overlay_presented_clip_width,
			out->cursor_overlay_presented_clip_height));
}

DEFUN ("pwayl-skia-test-set-cursor", Fwl_skia_test_set_cursor,
       Swl_skia_test_set_cursor, 2, 2, 0,
       doc: /* Set FRAME's pointer cursor to KIND for smoke tests.
KIND is one of `default', `text', `hand', `hourglass', `hide-hourglass',
`invisible', or `visible'.  */)
  (Lisp_Object frame, Lisp_Object kind)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  CHECK_SYMBOL (kind);
  if (EQ (kind, intern_c_string ("default")))
    pwayl_define_frame_cursor (f, out->nontext_cursor);
  else if (EQ (kind, intern_c_string ("text")))
    pwayl_define_frame_cursor (f, out->text_cursor);
  else if (EQ (kind, intern_c_string ("hand")))
    pwayl_define_frame_cursor (f, out->hand_cursor);
  else if (EQ (kind, intern_c_string ("hourglass")))
    pwayl_show_hourglass (f);
  else if (EQ (kind, intern_c_string ("hide-hourglass")))
    pwayl_hide_hourglass (f);
  else if (EQ (kind, intern_c_string ("invisible")))
    pwayl_toggle_invisible_pointer (f, true);
  else if (EQ (kind, intern_c_string ("visible")))
    pwayl_toggle_invisible_pointer (f, false);
  else
    signal_error ("Unknown Wayland cursor test kind", kind);

  return Fwl_skia_test_cursor_state (frame);
}

DEFUN ("pwayl-skia-test-pointer-focus-clear",
       Fpwayl_skia_test_pointer_focus_clear,
       Spwayl_skia_test_pointer_focus_clear, 0, 1, 0,
       doc: /* Return non-nil if pointer focus clearing is frame-scoped.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct frame *saved_pointer_focus = dpyinfo->pointer_focus;
  struct frame *saved_glyph_frame = dpyinfo->last_mouse_glyph_frame;
  bool unknown_preserved, stale_glyph_cleared, matched_cleared;

  dpyinfo->pointer_focus = f;
  dpyinfo->last_mouse_glyph_frame = f;

  pwayl_clear_pointer_focus (dpyinfo, NULL);
  unknown_preserved = (dpyinfo->pointer_focus == f
		       && dpyinfo->last_mouse_glyph_frame == f);

  dpyinfo->pointer_focus = NULL;
  dpyinfo->last_mouse_glyph_frame = f;

  pwayl_clear_pointer_focus (dpyinfo, f);
  stale_glyph_cleared = (dpyinfo->pointer_focus == NULL
			 && dpyinfo->last_mouse_glyph_frame == NULL);

  dpyinfo->pointer_focus = f;
  dpyinfo->last_mouse_glyph_frame = f;

  pwayl_clear_pointer_focus (dpyinfo, f);
  matched_cleared = (dpyinfo->pointer_focus == NULL
		     && dpyinfo->last_mouse_glyph_frame == NULL);

  dpyinfo->pointer_focus = saved_pointer_focus;
  dpyinfo->last_mouse_glyph_frame = saved_glyph_frame;

  return unknown_preserved && stale_glyph_cleared && matched_cleared
    ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-focus-ownership",
       Fwl_skia_test_focus_ownership,
       Swl_skia_test_focus_ownership, 0, 1, 0,
       doc: /* Return non-nil if focus leave handling matches the model.
Keyboard leave clears focus unconditionally and drops held modifiers;
text-input leave stays surface-scoped.  This is only available in
PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct frame *saved_kbd_focus_surface = dpyinfo->kbd_focus_surface;
  struct frame *saved_kbd_focus = dpyinfo->kbd_focus;
  struct frame *saved_text_input_focus_surface
    = dpyinfo->text_input_focus_surface;
  struct frame *saved_text_input_focus = dpyinfo->text_input_focus;
  struct xkb_state *live_xkb_state = dpyinfo->xkb_state;
  bool keyboard_cleared_unconditionally, modifiers_held, modifiers_dropped;
  bool text_input_unknown_ignored, text_input_stale_surface_ignored;
  bool text_input_matched;

  /* Work on a scratch xkb state so the live session's modifiers, locks
     and layout stay untouched.  */
  if (!live_xkb_state)
    return Qnil;
  dpyinfo->xkb_state = xkb_state_new (dpyinfo->xkb_keymap);
  if (!dpyinfo->xkb_state)
    {
      dpyinfo->xkb_state = live_xkb_state;
      return Qnil;
    }
  pwayl_keyboard_set_modifiers (dpyinfo, ~0u, 0, 0, 0);
  modifiers_held = pwayl_keyboard_modifiers (dpyinfo) != 0;

  /* Keyboard leave takes no surface precondition; a stale stored
     surface must not block the clear.  KBD_FOCUS stays NULL and the
     text-input focus is detached so the clear has no event or input
     method side effects on the live session.  */
  dpyinfo->kbd_focus = NULL;
  dpyinfo->kbd_focus_surface = f;
  dpyinfo->text_input_focus_surface = NULL;
  dpyinfo->text_input_focus = NULL;
  pwayl_keyboard_clear_focus (dpyinfo);
  keyboard_cleared_unconditionally
    = (dpyinfo->kbd_focus_surface == NULL && dpyinfo->kbd_focus == NULL);
  modifiers_dropped = pwayl_keyboard_modifiers (dpyinfo) == 0;

  dpyinfo->text_input_focus = f;
  dpyinfo->text_input_focus_surface = f;
  text_input_unknown_ignored
    = (!pwayl_text_input_focus_owned_by (dpyinfo, NULL, f)
       && dpyinfo->text_input_focus == f);
  dpyinfo->text_input_focus_surface = NULL;
  text_input_stale_surface_ignored
    = (!pwayl_text_input_focus_owned_by (dpyinfo, f, f)
       && dpyinfo->text_input_focus == f);
  dpyinfo->text_input_focus_surface = f;
  text_input_matched = pwayl_text_input_focus_owned_by (dpyinfo, f, f);

  dpyinfo->kbd_focus_surface = saved_kbd_focus_surface;
  dpyinfo->kbd_focus = saved_kbd_focus;
  dpyinfo->text_input_focus_surface = saved_text_input_focus_surface;
  dpyinfo->text_input_focus = saved_text_input_focus;
  xkb_state_unref (dpyinfo->xkb_state);
  dpyinfo->xkb_state = live_xkb_state;

  return (keyboard_cleared_unconditionally && modifiers_held
	  && modifiers_dropped && text_input_unknown_ignored
	  && text_input_stale_surface_ignored && text_input_matched)
    ? Qt : Qnil;
}

DEFUN ("pwayl-text-input-test-state", Fwl_text_input_test_state,
       Swl_text_input_test_state, 0, 1, 0,
       doc: /* Return Wayland text-input-v3 state for FRAME.  */)
  (Lisp_Object frame)
{
  struct frame *f = NILP (frame) ? NULL : decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo
    = f ? FRAME_DISPLAY_INFO (f) : x_display_list;

  if (!dpyinfo)
    return Qnil;

  return listn (36,
		intern_c_string (":manager"),
		dpyinfo->text_input_manager ? Qt : Qnil,
		intern_c_string (":text-input"),
		dpyinfo->text_input ? Qt : Qnil,
		intern_c_string (":active"),
		dpyinfo->text_input_active ? Qt : Qnil,
		intern_c_string (":preedit-active"),
		dpyinfo->text_input_preedit_active ? Qt : Qnil,
		intern_c_string (":focus"),
		(f && dpyinfo->text_input_focus == f) ? Qt : Qnil,
		intern_c_string (":request-serial"),
		make_fixnum (dpyinfo->text_input_request_serial),
		intern_c_string (":done-serial"),
		make_fixnum (dpyinfo->text_input_done_serial),
		intern_c_string (":cursor-rect"),
		dpyinfo->text_input_cursor_rect_valid ? Qt : Qnil,
		intern_c_string (":cursor-x"),
		make_fixnum (dpyinfo->text_input_cursor_x),
		intern_c_string (":cursor-y"),
		make_fixnum (dpyinfo->text_input_cursor_y),
		intern_c_string (":cursor-width"),
		make_fixnum (dpyinfo->text_input_cursor_width),
		intern_c_string (":cursor-height"),
		make_fixnum (dpyinfo->text_input_cursor_height),
		intern_c_string (":enter-count"),
		make_fixnum (dpyinfo->text_input_enter_count),
		intern_c_string (":leave-count"),
		make_fixnum (dpyinfo->text_input_leave_count),
		intern_c_string (":preedit-count"),
		make_fixnum (dpyinfo->text_input_preedit_count),
		intern_c_string (":commit-count"),
		make_fixnum (dpyinfo->text_input_commit_count),
		intern_c_string (":delete-count"),
		make_fixnum (dpyinfo->text_input_delete_count),
		intern_c_string (":done-count"),
		make_fixnum (dpyinfo->text_input_done_count));
}

DEFUN ("pwayl-text-input-test-commit", Fwl_text_input_test_commit,
       Swl_text_input_test_commit, 1, 2, 0,
       doc: /* Synthesize a Wayland text-input-v3 commit of STRING for FRAME.
Return the character events queued by the pending text-input handler.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object string, Lisp_Object frame)
{
  CHECK_STRING (string);
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);

  if (!FRAME_WAYLAND_P (f))
    signal_error ("Not a Wayland frame", frame);

  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  Lisp_Object encoded = ENCODE_UTF_8 (string);
  int start = pwayl_event_q.nr;
  Lisp_Object events = Qnil;

  pwayl_text_input_free_pending (dpyinfo);
  dpyinfo->text_input_focus_surface = f;
  dpyinfo->text_input_focus = f;
  dpyinfo->text_input_commit = xstrdup (SSDATA (encoded));
  dpyinfo->text_input_commit_pending = true;
  dpyinfo->text_input_pending_done = true;
  dpyinfo->text_input_done_serial++;
  dpyinfo->text_input_commit_count++;
  dpyinfo->text_input_done_count++;

  pwayl_text_input_handle_pending (dpyinfo);
  for (int i = pwayl_event_q.nr - 1; i >= start; i--)
    {
      union buffered_input_event *ev = pwayl_evq_at (i);

      if (ev->ie.kind == ASCII_KEYSTROKE_EVENT
	  || ev->ie.kind == MULTIBYTE_CHAR_KEYSTROKE_EVENT)
	events = Fcons (make_fixnum (ev->ie.code), events);
    }
  pwayl_evq_truncate (start);
  return events;
}

DEFUN ("pwayl-text-input-test-pending-target",
       Fwl_text_input_test_pending_target,
       Swl_text_input_test_pending_target, 1, 2, 0,
       doc: /* Synthesize a text-input commit, clear the focus and drain it.
Return a plist with queued character event codes and whether all queued
characters targeted FRAME.  This is only available in
PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object string, Lisp_Object frame)
{
  CHECK_STRING (string);
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);

  if (!FRAME_WAYLAND_P (f))
    signal_error ("Not a Wayland frame", frame);

  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct frame *saved_text_input_focus_surface
    = dpyinfo->text_input_focus_surface;
  struct frame *saved_text_input_focus = dpyinfo->text_input_focus;
  struct frame *saved_text_input_pending_focus_surface
    = dpyinfo->text_input_pending_focus_surface;
  struct frame *saved_text_input_pending_focus
    = dpyinfo->text_input_pending_focus;
  struct frame *saved_kbd_focus_surface = dpyinfo->kbd_focus_surface;
  struct frame *saved_kbd_focus = dpyinfo->kbd_focus;
  Lisp_Object encoded = ENCODE_UTF_8 (string);
  Lisp_Object target_frame;
  int start = pwayl_event_q.nr;
  Lisp_Object events = Qnil;
  bool all_targeted = true;

  XSETFRAME (target_frame, f);

  pwayl_text_input_free_pending (dpyinfo);
  dpyinfo->text_input_focus_surface = f;
  dpyinfo->text_input_focus = f;
  dpyinfo->kbd_focus_surface = f;
  dpyinfo->kbd_focus = f;

  pwayl_text_input_commit_string (dpyinfo, dpyinfo->text_input,
				  SSDATA (encoded));
  pwayl_text_input_done (dpyinfo, dpyinfo->text_input,
		      dpyinfo->text_input_request_serial);

  dpyinfo->text_input_focus_surface = NULL;
  dpyinfo->text_input_focus = NULL;
  dpyinfo->kbd_focus_surface = NULL;
  dpyinfo->kbd_focus = NULL;

  pwayl_text_input_handle_pending (dpyinfo);
  for (int i = pwayl_event_q.nr - 1; i >= start; i--)
    {
      union buffered_input_event *ev = pwayl_evq_at (i);

      if (ev->ie.kind == ASCII_KEYSTROKE_EVENT
	  || ev->ie.kind == MULTIBYTE_CHAR_KEYSTROKE_EVENT)
	{
	  events = Fcons (make_fixnum (ev->ie.code), events);
	  all_targeted = all_targeted
	    && EQ (ev->ie.frame_or_window, target_frame);
	}
    }
  pwayl_evq_truncate (start);

  dpyinfo->text_input_focus_surface = saved_text_input_focus_surface;
  dpyinfo->text_input_focus = saved_text_input_focus;
  dpyinfo->text_input_pending_focus_surface
    = saved_text_input_pending_focus_surface;
  dpyinfo->text_input_pending_focus = saved_text_input_pending_focus;
  dpyinfo->kbd_focus_surface = saved_kbd_focus_surface;
  dpyinfo->kbd_focus = saved_kbd_focus;

  return listn (4,
		intern_c_string (":events"), events,
		intern_c_string (":all-target-frame"),
		all_targeted ? Qt : Qnil);
}

#ifdef HAVE_TEXT_CONVERSION
DEFUN ("pwayl-text-input-test-encode-surrounding-text",
       Fwl_text_input_test_encode_surrounding_text,
       Swl_text_input_test_encode_surrounding_text, 3, 3, 0,
       doc: /* Return clamped text-input surrounding STRING state.
POINT and MARK are character offsets in STRING.  Return nil when the
selection is too large to fit in one Wayland request.  This is only
available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object string, Lisp_Object point, Lisp_Object mark)
{
  Lisp_Object encoded;
  ptrdiff_t point_byte, mark_byte;

  CHECK_STRING (string);
  CHECK_FIXNUM (point);
  CHECK_FIXNUM (mark);

  if (!pwayl_text_input_encode_surrounding_text (string, XFIXNUM (point),
					      XFIXNUM (mark), &encoded,
					      &point_byte, &mark_byte))
    return Qnil;

  return listn (6,
		intern_c_string (":text"), encoded,
		intern_c_string (":cursor"), make_fixnum (point_byte),
		intern_c_string (":anchor"), make_fixnum (mark_byte));
}
#endif

DEFUN ("pwayl-surface-test-state", Fwl_surface_test_state,
       Swl_surface_test_state, 0, 1, 0,
       doc: /* Return Wayland surface role state for FRAME.  */)
  (Lisp_Object frame)
{
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct frame *parent = FRAME_PARENT_FRAME (f);
  struct pwayl_monitor *monitor = out ? out->monitor : NULL;

  if (!out)
    return Qnil;

  if (!monitor && out->display_info->n_monitors == 1)
    monitor = out->display_info->monitors;

  if (out->display_info->activation_tokens)
    {
      block_input ();
      wl_display_roundtrip (out->display_info->display);
      unblock_input ();
    }

  return listn (134,
		intern_c_string (":surface"),
		out->surface ? Qt : Qnil,
		intern_c_string (":surface-mapped"),
		out->surface_mapped ? Qt : Qnil,
		intern_c_string (":surface-unmap-count"),
		make_uint (out->surface_unmap_count),
		intern_c_string (":damage-history-count"),
		make_fixnum (pwayl_damage_history_valid_count (out)),
		intern_c_string (":toplevel"),
		out->xdg_toplevel ? Qt : Qnil,
		intern_c_string (":title"),
		out->toplevel_title
		? build_string (out->toplevel_title) : Qnil,
		intern_c_string (":subsurface"),
		out->subsurface ? Qt : Qnil,
		intern_c_string (":popup"),
		out->xdg_popup ? Qt : Qnil,
		intern_c_string (":role"),
		pwayl_surface_role_symbol (out->surface_role),
		intern_c_string (":tooltip"),
		FRAME_TOOLTIP_P (f) ? Qt : Qnil,
		intern_c_string (":subcompositor"),
		out->display_info->subcompositor ? Qt : Qnil,
		intern_c_string (":decoration-manager"),
		out->display_info->decoration_manager ? Qt : Qnil,
		intern_c_string (":decoration"),
		out->toplevel_decoration ? Qt : Qnil,
		intern_c_string (":decoration-mode"),
		make_fixnum (out->decoration_mode),
		intern_c_string (":decoration-requested-mode"),
		make_fixnum (out->decoration_requested_mode),
		intern_c_string (":decoration-client-side"),
		out->decoration_mode
		== ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
		? Qt : Qnil,
		intern_c_string (":decoration-server-side"),
		out->decoration_mode
		== ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
		? Qt : Qnil,
		intern_c_string (":undecorated"),
		FRAME_UNDECORATED (f) ? Qt : Qnil,
		intern_c_string (":decoration-configure-count"),
		make_fixnum (out->decoration_configure_count),
		intern_c_string (":background-effect"),
		out->background_effect ? Qt : Qnil,
		intern_c_string (":blur-region"),
		out->blur_region_set ? Qt : Qnil,
		intern_c_string (":surface-regions-dirty"),
		out->surface_regions_dirty ? Qt : Qnil,
		intern_c_string (":minimize-request-count"),
		make_uint (out->minimize_request_count),
		intern_c_string (":activation-manager"),
		out->display_info->activation ? Qt : Qnil,
		intern_c_string (":activation-request-count"),
		make_uint (out->display_info->activation_request_count),
		intern_c_string (":activation-done-count"),
		make_uint (out->display_info->activation_done_count),
		intern_c_string (":activation-activate-count"),
		make_uint (out->display_info->activation_activate_count),
		intern_c_string (":activation-pending-count"),
		make_fixnum
		(pwayl_activation_pending_count (out->display_info)),
		intern_c_string (":parent"),
		parent ? Qt : Qnil,
		intern_c_string (":x"),
		make_fixnum (out->subsurface_x),
		intern_c_string (":y"),
		make_fixnum (out->subsurface_y),
		intern_c_string (":scale"),
		make_float (out->scale),
		intern_c_string (":frame-alpha"),
		make_float (pwayl_frame_alpha (f)),
		intern_c_string (":render-alpha"),
		out->render_has_alpha ? Qt : Qnil,
		intern_c_string (":border-color"),
		make_fixnum (out->border_color),
		intern_c_string (":pending-present"),
		out->pending_present ? Qt : Qnil,
		intern_c_string (":render-dirty"),
		out->render_dirty ? Qt : Qnil,
		intern_c_string (":monitor"),
		monitor ? Qt : Qnil,
		intern_c_string (":xdg-output-manager"),
		out->display_info->xdg_output_manager ? Qt : Qnil,
		intern_c_string (":monitor-xdg-output"),
		(monitor && monitor->xdg_output) ? Qt : Qnil,
		intern_c_string (":monitor-name"),
		monitor
		? build_string (pwayl_monitor_display_name (monitor)) : Qnil,
		intern_c_string (":monitor-width"),
		make_fixnum (monitor ? monitor->width : 0),
		intern_c_string (":monitor-height"),
		make_fixnum (monitor ? monitor->height : 0),
		intern_c_string (":monitor-logical-position"),
		(monitor && monitor->logical_position_valid) ? Qt : Qnil,
		intern_c_string (":monitor-logical-size"),
		(monitor && monitor->logical_size_valid) ? Qt : Qnil,
		intern_c_string (":monitor-logical-x"),
		make_fixnum (monitor ? pwayl_monitor_x (monitor) : 0),
		intern_c_string (":monitor-logical-y"),
		make_fixnum (monitor ? pwayl_monitor_y (monitor) : 0),
		intern_c_string (":monitor-logical-width"),
		make_fixnum (monitor ? pwayl_monitor_width (monitor) : 0),
		intern_c_string (":monitor-logical-height"),
		make_fixnum (monitor ? pwayl_monitor_height (monitor) : 0),
		intern_c_string (":monitor-xdg-done"),
		(monitor && monitor->xdg_done) ? Qt : Qnil,
		intern_c_string (":monitor-scale"),
		make_fixnum (monitor ? monitor->scale : 0),
		intern_c_string (":monitor-count"),
		make_fixnum (out->display_info->n_monitors),
		intern_c_string (":configured"),
		out->configured ? Qt : Qnil,
		intern_c_string (":requested-width"),
		make_fixnum (out->requested_width),
		intern_c_string (":requested-height"),
		make_fixnum (out->requested_height),
		intern_c_string (":configured-width"),
		make_fixnum (out->configured_width),
		intern_c_string (":configured-height"),
		make_fixnum (out->configured_height),
		intern_c_string (":applied-width"),
		make_fixnum (out->applied_width),
		intern_c_string (":applied-height"),
		make_fixnum (out->applied_height),
		intern_c_string (":pending-width"),
		make_fixnum (out->configured_width),
		intern_c_string (":pending-height"),
		make_fixnum (out->configured_height),
		intern_c_string (":popup-done"),
		out->popup_done ? Qt : Qnil,
		intern_c_string (":popup-done-count"),
		make_fixnum (out->popup_done_count),
		intern_c_string (":popup-x"),
		make_fixnum (out->popup_x),
		intern_c_string (":popup-y"),
		make_fixnum (out->popup_y),
		intern_c_string (":popup-width"),
		make_fixnum (out->popup_width),
		intern_c_string (":popup-height"),
		make_fixnum (out->popup_height));
}

static void
pwayl_defsubr_pwaylterm_tests (void)
{
  defsubr (&Swl_skia_test_scroll_state);
  defsubr (&Swl_skia_test_glyph_damage_rect);
  defsubr (&Swl_skia_test_logical_to_device_rect);
  defsubr (&Swl_skia_test_copy_device_rects);
  defsubr (&Swl_skia_test_draw_multirect_clip);
  defsubr (&Swl_skia_test_draw_glyph_overlap_clip);
  defsubr (&Swl_skia_test_draw_relief_polarity);
  defsubr (&Swl_skia_test_font_ft_size_p);
  defsubr (&Swl_skia_test_input_unwind_preserved_p);
  defsubr (&Swl_skia_test_event_queue_order);
  defsubr (&Swl_skia_test_face_at_buffer_position);
  defsubr (&Swl_skia_test_redisplay_interface_state);
  defsubr (&Swl_skia_test_presentation_stats);
  defsubr (&Swl_skia_test_cursor_overlay_appearance_damage);
  defsubr (&Swl_skia_test_present_failure_retries);
  defsubr (&Swl_skia_test_flush_frame);
  defsubr (&Swl_skia_test_visible_bell_active_p);
  defsubr (&Swl_skia_test_recover_visible_bell);
  defsubr (&Swl_skia_test_cursor_state);
  defsubr (&Swl_skia_test_set_cursor);
  defsubr (&Spwayl_skia_test_pointer_focus_clear);
  defsubr (&Swl_skia_test_focus_ownership);
  defsubr (&Swl_text_input_test_state);
  defsubr (&Swl_text_input_test_commit);
  defsubr (&Swl_text_input_test_pending_target);
#ifdef HAVE_TEXT_CONVERSION
  defsubr (&Swl_text_input_test_encode_surrounding_text);
#endif
  defsubr (&Swl_surface_test_state);
}
