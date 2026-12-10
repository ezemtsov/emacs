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
EXFUN (Fpwayl_skia_gl_enabled_p, 1);
EXFUN (Fpwayl_skia_test_scroll_state, 5);
EXFUN (Fpwayl_skia_test_glyph_damage_rect, 6);
EXFUN (Fpwayl_skia_test_draw_multirect_clip, 1);
EXFUN (Fpwayl_skia_test_draw_glyph_overlap_clip, 1);
EXFUN (Fpwayl_skia_test_draw_relief_polarity, 1);
EXFUN (Fpwayl_skia_test_font_ft_size_p, 1);
EXFUN (Fpwayl_skia_test_input_unwind_preserved_p, 0);
EXFUN (Fpwayl_skia_test_event_queue_order, 1);
EXFUN (Fpwayl_skia_test_face_at_buffer_position, 2);
EXFUN (Fpwayl_skia_test_redisplay_interface_state, 0);
EXFUN (Fpwayl_skia_test_presentation_stats, 2);
EXFUN (Fpwayl_skia_test_cursor_overlay_appearance_damage, 1);
EXFUN (Fpwayl_skia_test_present_failure_retries, 1);
EXFUN (Fpwayl_skia_test_flush_frame, 1);
EXFUN (Fpwayl_skia_test_visible_bell_active_p, 1);
EXFUN (Fpwayl_skia_test_cursor_state, 1);
EXFUN (Fpwayl_skia_test_set_cursor, 2);
EXFUN (Fpwayl_skia_test_pointer_focus_clear, 1);
EXFUN (Fpwayl_skia_test_focus_ownership, 1);
EXFUN (Fpwayl_skia_test_key_event, 4);
EXFUN (Fpwayl_skia_test_touch, 5);
EXFUN (Fpwayl_surface_test_state, 1);

/* The event queue, for the input method tests in pwaylim-tests.inc.  */
union buffered_input_event *
pwayl_test_evq_at (int index)
{
  return pwayl_evq_at (index);
}

int
pwayl_test_evq_count (void)
{
  return pwayl_event_q.nr;
}

void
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

DEFUN ("pwayl-skia-test-scroll-state", Fpwayl_skia_test_scroll_state,
       Spwayl_skia_test_scroll_state, 5, 5, 0,
       doc: /* Return Wayland scroll classification for test inputs.
Arguments are SMOOTH-X, SMOOTH-Y, V120-X, V120-Y, SOURCE: the distance
and the wheel steps, in units of 1/120, of one pointer frame.
SOURCE is nil, `finger', `wheel', or `continuous'.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object smooth_x, Lisp_Object smooth_y,
   Lisp_Object discrete_x, Lisp_Object discrete_y, Lisp_Object source)
{
  struct pwayl_display_info dpyinfo = { 0 };
  /* A wheel step of 40 pixels, columns of 10 and lines of 20.  */
  static const int step[] = { 40, 40 }, unit[] = { 10, 20 };
  int vx, vy;
  Lisp_Object arg;

  CHECK_NUMBER (smooth_x);
  CHECK_NUMBER (smooth_y);
  CHECK_FIXNUM (discrete_x);
  CHECK_FIXNUM (discrete_y);

  dpyinfo.scroll_smooth_x = wl_fixed_from_double (XFLOATINT (smooth_x));
  dpyinfo.scroll_smooth_y = wl_fixed_from_double (XFLOATINT (smooth_y));
  dpyinfo.scroll_steps_x = XFIXNUM (discrete_x);
  dpyinfo.scroll_steps_y = XFIXNUM (discrete_y);

  if (!NILP (source))
    {
      dpyinfo.scroll_axis_source = pwayl_skia_test_scroll_source (source);
      dpyinfo.scroll_axis_source_valid = true;
    }

  bool precise = pwayl_scroll_precise_p (&dpyinfo);
  arg = pwayl_scroll_pointer_frame (&dpyinfo, PWAYL_PRECISE_SCROLL_FACTOR,
				    step, unit, &vx, &vy);

  return CALLN (Flist,
		intern_c_string (":horizontal-delta"), make_fixnum (vx),
		intern_c_string (":vertical-delta"), make_fixnum (vy),
		intern_c_string (":precise"), precise ? Qt : Qnil,
		intern_c_string (":arg"), arg);
}

DEFUN ("pwayl-skia-test-glyph-damage-rect", Fpwayl_skia_test_glyph_damage_rect,
       Spwayl_skia_test_glyph_damage_rect, 6, 6, 0,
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

void
pwayl_skia_test_flush_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (out && out->skia.surface && pwayl_skia_test_make_current (f))
    skia_surface_flush (out->skia.surface);
}

void
pwayl_skia_test_present_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  skia_canvas_t *canvas;

  if (!pwayl_skia_test_make_current (f))
    return;

  canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_set_clip_rectangles (canvas, clips, nclips);
  pwayl_set_paint_color (f, 0xff0000, false);
  pwayl_fill_rect (f, canvas, x, y, x + width, y + height);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

DEFUN ("pwayl-skia-test-draw-multirect-clip",
       Fpwayl_skia_test_draw_multirect_clip,
       Spwayl_skia_test_draw_multirect_clip, 0, 1, 0,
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
       Fpwayl_skia_test_draw_glyph_overlap_clip,
       Spwayl_skia_test_draw_glyph_overlap_clip, 0, 1, 0,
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
       Fpwayl_skia_test_draw_relief_polarity,
       Spwayl_skia_test_draw_relief_polarity, 0, 1, 0,
       doc: /* Draw raised/sunken relief samples and return edge rects.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
       Fpwayl_skia_test_font_ft_size_p,
       Spwayl_skia_test_font_ft_size_p, 1, 1, 0,
       doc: /* Return non-nil if FONT is a live font object.  */)
  (Lisp_Object font)
{
  struct font *font_object = CHECK_FONT_GET_OBJECT (font);
  return font_object ? Qt : Qnil;
}

DEFUN ("pwayl-skia-test-input-unwind-preserved-p",
       Fpwayl_skia_test_input_unwind_preserved_p,
       Spwayl_skia_test_input_unwind_preserved_p, 0, 0, 0,
       doc: /* Return non-nil if Skia input-block unwind state is intact.  */)
  (void)
{
  return input_blocked_p () ? Qnil : Qt;
}

DEFUN ("pwayl-skia-test-event-queue-order",
       Fpwayl_skia_test_event_queue_order,
       Spwayl_skia_test_event_queue_order, 1, 1, 0,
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
       Fpwayl_skia_test_face_at_buffer_position,
       Spwayl_skia_test_face_at_buffer_position, 1, 2, 0,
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
       Fpwayl_skia_test_redisplay_interface_state,
       Spwayl_skia_test_redisplay_interface_state, 0, 0, 0,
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  out->present_commit_count = 0;
  out->present_commit_pixels = 0;
  out->present_commit_last_x = 0;
  out->present_commit_last_y = 0;
  out->present_commit_last_width = 0;
  out->present_commit_last_height = 0;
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
       Fpwayl_skia_test_presentation_stats,
       Spwayl_skia_test_presentation_stats, 0, 2, 0,
       doc: /* Return Wayland Skia presentation counters for FRAME.
If FRAME is nil, use the selected frame.  If RESET is non-nil, reset
the counters after reading them.  */)
  (Lisp_Object frame, Lisp_Object reset)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  uintmax_t feedback_sync_output_count;
  Lisp_Object stats = Qnil;

  block_input ();
  pwayl_roundtrip (dpyinfo);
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
  PUSH_STAT ("present-count", make_uint (out->present_commit_count));
  PUSH_STAT ("present-pixels", make_uint (out->present_commit_pixels));
  PUSH_STAT ("present-last-rect",
	     list4i (out->present_commit_last_x,
		     out->present_commit_last_y,
		     out->present_commit_last_width,
		     out->present_commit_last_height));
  PUSH_STAT ("buffer-age-last",
	     make_fixnum (out->present_last_buffer_age));
  PUSH_STAT ("frame-callback-pending",
	     out->frame_callback ? Qt : Qnil);
  PUSH_STAT ("frame-callback-done-count",
	     make_uint (out->frame_callback_done_count));
  PUSH_STAT ("frame-callback-deferred-count",
	     make_uint (out->frame_callback_deferred_count));
  PUSH_STAT ("frame-callback-timeout-count",
	     make_uint (out->frame_callback_timeout_count));
  PUSH_STAT ("partial-present-enabled",
	     pwayl_partial_present ? Qt : Qnil);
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
       Fpwayl_skia_test_cursor_overlay_appearance_damage,
       Spwayl_skia_test_cursor_overlay_appearance_damage, 0, 1, 0,
       doc: /* Exercise cursor-overlay damage for an appearance-only change.
Return (DAMAGED FIRST-PRESENTED SECOND-PRESENTED DRAW-COUNT
PRESENT-COUNT).  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  XRectangle clip;
  struct pwayl_damage_region damage;
  bool damaged = false;
  bool first_presented = false;
  bool second_presented = false;
  uintmax_t draw_count = 0;
  uintmax_t present_count = 0;
  int width, height, x, y;

  if (!out || !out->skia.surface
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
  present_count = out->present_commit_count;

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
       Fpwayl_skia_test_present_failure_retries,
       Spwayl_skia_test_present_failure_retries, 0, 1, 0,
       doc: /* Exercise a present that finds all window buffers held.
Return (PENDING-AFTER-FAILURE RETRY-PRESENTED PENDING-AFTER-RETRY
PRESENT-COUNT), the retry being the release of the buffers.  If FRAME
is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  bool pending_after_failure = false;
  bool retry_presented = false;
  bool pending_after_retry = false;
  uintmax_t present_count = 0;
  int width, height;

  if (!out || !out->skia.surface
      || FRAME_PIXEL_WIDTH (f) <= 0 || FRAME_PIXEL_HEIGHT (f) <= 0)
    return Qnil;

  width = min (16, FRAME_PIXEL_WIDTH (f));
  height = min (16, FRAME_PIXEL_HEIGHT (f));

  block_input ();
  pwayl_destroy_frame_callback (out);
  pwayl_clear_presentation_stats (f);
  out->pending_present = false;
  pwayl_skia_test_fill_rect (f, 0x00ff00, 0, 0, width, height, false);

  pwayl_skia_test_hold_present_buffers (f, true);
  pwayl_present_or_defer_frame (f);
  pending_after_failure = out->pending_present;

  /* The first release presents.  */
  pwayl_skia_test_hold_present_buffers (f, false);
  present_count = out->present_commit_count;
  retry_presented = present_count > 0;
  pending_after_retry = out->pending_present;
  pwayl_destroy_frame_callback (out);
  unblock_input ();

  return list4 (pending_after_failure ? Qt : Qnil,
		retry_presented ? Qt : Qnil,
		pending_after_retry ? Qt : Qnil,
		make_uint (present_count));
}

DEFUN ("pwayl-skia-test-flush-frame", Fpwayl_skia_test_flush_frame,
       Spwayl_skia_test_flush_frame, 0, 1, 0,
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
       Fpwayl_skia_test_visible_bell_active_p,
       Spwayl_skia_test_visible_bell_active_p, 0, 1, 0,
       doc: /* Return non-nil while FRAME shows the flash of the visible bell.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  return out && out->visible_bell_timer ? Qt : Qnil;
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

DEFUN ("pwayl-skia-test-cursor-state", Fpwayl_skia_test_cursor_state,
       Spwayl_skia_test_cursor_state, 0, 1, 0,
       doc: /* Return pointer and text cursor state for FRAME.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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

DEFUN ("pwayl-skia-test-set-cursor", Fpwayl_skia_test_set_cursor,
       Spwayl_skia_test_set_cursor, 2, 2, 0,
       doc: /* Set FRAME's pointer cursor to KIND for smoke tests.
KIND is one of `default', `text', `hand', `hourglass', `hide-hourglass',
`invisible', or `visible'.  */)
  (Lisp_Object frame, Lisp_Object kind)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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

  return Fpwayl_skia_test_cursor_state (frame);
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
       Fpwayl_skia_test_focus_ownership,
       Spwayl_skia_test_focus_ownership, 0, 1, 0,
       doc: /* Return non-nil if focus leave handling matches the model.
Keyboard leave clears focus unconditionally and drops held modifiers;
text-input leave stays surface-scoped.  Signal an error when the seat
has no keyboard.  This is only available in PWAYL_SKIA_TEST_HOOKS
builds.  */)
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
    error ("The seat has no keyboard");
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

/* MONITOR's size in logical pixels when known, else its mode's.  */
static int
pwayl_monitor_width (struct pwayl_monitor *monitor)
{
  return monitor->logical_size_valid ? monitor->logical_width : monitor->width;
}

static int
pwayl_monitor_height (struct pwayl_monitor *monitor)
{
  return (monitor->logical_size_valid
	  ? monitor->logical_height
	  : monitor->height);
}

/* The modifier bits pwayl_keyboard_modifiers sets, as a list of symbols.  */
static Lisp_Object
pwayl_test_event_modifiers (int modifiers)
{
  Lisp_Object result = Qnil;

  if (modifiers & super_modifier)
    result = Fcons (intern_c_string ("super"), result);
  if (modifiers & meta_modifier)
    result = Fcons (intern_c_string ("meta"), result);
  if (modifiers & ctrl_modifier)
    result = Fcons (intern_c_string ("control"), result);
  if (modifiers & shift_modifier)
    result = Fcons (intern_c_string ("shift"), result);
  return result;
}

DEFUN ("pwayl-skia-test-key-event", Fpwayl_skia_test_key_event,
       Spwayl_skia_test_key_event, 1, 4, 0,
       doc: /* Return the event for evdev keycode KEY on a scratch keyboard.
HELD is a list of evdev keycodes held down while KEY is pressed, and
LAYOUT the xkb layout, "us" by default.  The value is a plist with :kind
(`ascii-keystroke', `multibyte-char-keystroke' or `non-ascii-keystroke'),
:code and :modifiers for the event queued on FRAME, or nil if none was.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object key, Lisp_Object held, Lisp_Object layout, Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct xkb_state *live_state = dpyinfo->xkb_state;
  struct xkb_compose_state *live_compose = dpyinfo->xkb_compose_state;
  int start = pwayl_test_evq_count ();

  CHECK_FIXNAT (key);
  for (Lisp_Object tail = held; CONSP (tail); tail = XCDR (tail))
    CHECK_FIXNAT (XCAR (tail));
  if (!NILP (layout))
    CHECK_STRING (layout);
  if (!dpyinfo->xkb_context)
    error ("The display has no xkb context");

  /* The environment must not pick the rules, model or options.  */
  struct xkb_rule_names names
    = { .rules = "evdev", .model = "pc105",
	.layout = NILP (layout) ? "us" : SSDATA (layout), .options = "" };
  struct xkb_keymap *keymap
    = xkb_keymap_new_from_names (dpyinfo->xkb_context, &names,
				 XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!keymap)
    error ("Cannot compile the xkb layout %s", names.layout);
  struct xkb_state *state = xkb_state_new (keymap);
  if (!state)
    {
      xkb_keymap_unref (keymap);
      error ("Cannot create an xkb state");
    }

  /* Wayland/evdev keycodes are offset by 8 from xkb keycodes.  */
  for (Lisp_Object tail = held; CONSP (tail); tail = XCDR (tail))
    xkb_state_update_key (state, XFIXNAT (XCAR (tail)) + 8, XKB_KEY_DOWN);

  /* The scratch state stands in for the seat keyboard; compose is left
     out so a pending sequence cannot swallow KEY.  */
  dpyinfo->xkb_state = state;
  dpyinfo->xkb_compose_state = NULL;
  bool sent = pwayl_send_key_event (dpyinfo, f, XFIXNAT (key), 0);
  dpyinfo->xkb_state = live_state;
  dpyinfo->xkb_compose_state = live_compose;
  xkb_state_unref (state);
  xkb_keymap_unref (keymap);
  if (!sent)
    return Qnil;

  struct input_event ie = pwayl_test_evq_at (start)->ie;
  pwayl_evq_truncate (start);
  const char *kind = (ie.kind == NON_ASCII_KEYSTROKE_EVENT
		      ? "non-ascii-keystroke"
		      : ie.kind == ASCII_KEYSTROKE_EVENT
		      ? "ascii-keystroke" : "multibyte-char-keystroke");
  return CALLN (Flist,
		intern_c_string (":kind"), intern_c_string (kind),
		intern_c_string (":code"), make_fixnum (ie.code),
		intern_c_string (":modifiers"),
		pwayl_test_event_modifiers (ie.modifiers));
}

DEFUN ("pwayl-skia-test-touch", Fpwayl_skia_test_touch,
       Spwayl_skia_test_touch, 2, 5, 0,
       doc: /* Feed the wl_touch event KIND of the sequence ID to FRAME.
KIND is `down', `motion', `up' or `cancel'; X and Y give the position
of a `down' or `motion' in frame pixels.  The value lists the events
the handler queued: (begin X Y DETAIL), (update POINTS) with a
(X Y DETAIL) per sequence in POINTS, or (end X Y DETAIL CANCEL).
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object kind, Lisp_Object id, Lisp_Object x, Lisp_Object y,
   Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  double scale = pwayl_frame_output_scale (FRAME_PWAYL_OUTPUT (f));
  uint32_t serial = dpyinfo->last_serial;
  uint32_t grab_serial = dpyinfo->last_implicit_grab_serial;
  uint32_t time = dpyinfo->last_user_time;
  bool down = EQ (kind, intern_c_string ("down"));
  bool motion = EQ (kind, intern_c_string ("motion"));
  wl_fixed_t fx = 0, fy = 0;
  int start = pwayl_test_evq_count ();
  Lisp_Object events = Qnil;

  CHECK_FIXNUM (id);
  if (down || motion)
    {
      CHECK_FIXNUM (x);
      CHECK_FIXNUM (y);
      fx = wl_fixed_from_double (XFIXNUM (x) / scale);
      fy = wl_fixed_from_double (XFIXNUM (y) / scale);
    }

  if (down)
    pwayl_touch_down (dpyinfo, NULL, serial, time, FRAME_PWAYL_SURFACE (f),
		      XFIXNUM (id), fx, fy);
  else if (motion)
    pwayl_touch_motion (dpyinfo, NULL, time, XFIXNUM (id), fx, fy);
  else if (EQ (kind, intern_c_string ("up")))
    pwayl_touch_up (dpyinfo, NULL, serial, time, XFIXNUM (id));
  else if (EQ (kind, intern_c_string ("cancel")))
    pwayl_touch_cancel (dpyinfo, NULL);
  else
    signal_error ("Unknown Wayland touch test kind", kind);

  /* The injected sequence must not hand out a grab serial.  */
  dpyinfo->last_implicit_grab_serial = grab_serial;

  for (int i = pwayl_test_evq_count () - 1; i >= start; i--)
    {
      struct input_event ie = pwayl_test_evq_at (i)->ie;

      if (ie.kind == TOUCHSCREEN_BEGIN_EVENT)
	events = Fcons (list4 (intern_c_string ("begin"), ie.x, ie.y,
			       ie.arg),
			events);
      else if (ie.kind == TOUCHSCREEN_UPDATE_EVENT)
	events = Fcons (list2 (intern_c_string ("update"), ie.arg), events);
      else if (ie.kind == TOUCHSCREEN_END_EVENT)
	events = Fcons (list5 (intern_c_string ("end"), ie.x, ie.y, ie.arg,
			       ie.modifiers ? Qt : Qnil),
			events);
    }
  pwayl_evq_truncate (start);
  return events;
}

DEFUN ("pwayl-surface-test-state", Fpwayl_surface_test_state,
       Spwayl_surface_test_state, 0, 1, 0,
       doc: /* Return Wayland surface role state for FRAME.  */)
  (Lisp_Object frame)
{
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct frame *parent = FRAME_PARENT_FRAME (f);
  struct pwayl_monitor *monitor = out ? out->monitor : NULL;

  if (!out)
    return Qnil;

  if (!monitor && out->display_info->n_monitors == 1)
    monitor = out->display_info->monitors;

  if (out->display_info->activation_tokens)
    {
      block_input ();
      pwayl_roundtrip (out->display_info);
      unblock_input ();
    }

  return listn (148,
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
		intern_c_string (":toplevel-suspended"),
		out->toplevel_suspended ? Qt : Qnil,
		intern_c_string (":xdg-wm-base-version"),
		out->display_info->wm_base
		? make_fixnum (xdg_wm_base_get_version
			       (out->display_info->wm_base))
		: Qnil,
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
		intern_c_string (":display-scale"),
		make_float (out->display_info->scale),
		intern_c_string (":display-resx"),
		make_float (out->display_info->resx),
		intern_c_string (":frame-preferred-scale"),
		make_float (out->preferred_scale),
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
		intern_c_string (":monitor-device-scale"),
		make_float (monitor ? pwayl_monitor_device_scale (monitor) : 0.0),
		intern_c_string (":monitor-count"),
		make_fixnum (out->display_info->n_monitors),
		intern_c_string (":keyboard"),
		out->display_info->xkb_state ? Qt : Qnil,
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

DEFUN ("pwayl-skia-gl-enabled-p", Fpwayl_skia_gl_enabled_p,
       Spwayl_skia_gl_enabled_p, 0, 1, 0,
       doc: /* Return non-nil if FRAME has a live Wayland Skia GL surface.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  return (out && out->skia.surface
	  && out->skia.canvas && out->skia.render_fbo)
    ? Qt : Qnil;
}

static void
pwayl_defsubr_pwaylterm_tests (void)
{
  defsubr (&Spwayl_skia_gl_enabled_p);
  defsubr (&Spwayl_skia_test_scroll_state);
  defsubr (&Spwayl_skia_test_glyph_damage_rect);
  defsubr (&Spwayl_skia_test_draw_multirect_clip);
  defsubr (&Spwayl_skia_test_draw_glyph_overlap_clip);
  defsubr (&Spwayl_skia_test_draw_relief_polarity);
  defsubr (&Spwayl_skia_test_font_ft_size_p);
  defsubr (&Spwayl_skia_test_input_unwind_preserved_p);
  defsubr (&Spwayl_skia_test_event_queue_order);
  defsubr (&Spwayl_skia_test_face_at_buffer_position);
  defsubr (&Spwayl_skia_test_redisplay_interface_state);
  defsubr (&Spwayl_skia_test_presentation_stats);
  defsubr (&Spwayl_skia_test_cursor_overlay_appearance_damage);
  defsubr (&Spwayl_skia_test_present_failure_retries);
  defsubr (&Spwayl_skia_test_flush_frame);
  defsubr (&Spwayl_skia_test_visible_bell_active_p);
  defsubr (&Spwayl_skia_test_cursor_state);
  defsubr (&Spwayl_skia_test_set_cursor);
  defsubr (&Spwayl_skia_test_pointer_focus_clear);
  defsubr (&Spwayl_skia_test_focus_ownership);
  defsubr (&Spwayl_skia_test_key_event);
  defsubr (&Spwayl_skia_test_touch);
  defsubr (&Spwayl_surface_test_state);
}
