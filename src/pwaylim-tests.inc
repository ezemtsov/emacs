/* Input method test hooks for the native Wayland + Skia backend.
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

/* Textually included by pwaylim.c under PWAYL_SKIA_TEST_HOOKS;
   make-docfile does not scan this file, hence the EXFUN declarations.  */

EXFUN (Fpwayl_text_input_test_state, 1);
EXFUN (Fpwayl_text_input_test_cursor_rectangle, 1);
EXFUN (Fpwayl_text_input_test_commit, 2);
EXFUN (Fpwayl_text_input_test_pending_target, 2);
EXFUN (Fpwayl_text_input_test_encode_surrounding_text, 3);

DEFUN ("pwayl-text-input-test-state", Fpwayl_text_input_test_state,
       Spwayl_text_input_test_state, 0, 1, 0,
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

DEFUN ("pwayl-text-input-test-cursor-rectangle",
       Fpwayl_text_input_test_cursor_rectangle,
       Spwayl_text_input_test_cursor_rectangle, 0, 1, 0,
       doc: /* Return the text-input cursor rectangle of FRAME.
Value is (X Y WIDTH HEIGHT) in frame pixels, or nil before FRAME's
selected window has drawn a cursor.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  int x, y, width, height;

  if (!pwayl_text_input_cursor_rectangle (f, &x, &y, &width, &height))
    return Qnil;
  return list4i (x, y, width, height);
}

DEFUN ("pwayl-text-input-test-commit", Fpwayl_text_input_test_commit,
       Spwayl_text_input_test_commit, 1, 2, 0,
       doc: /* Synthesize a Wayland text-input-v3 commit of STRING for FRAME.
Return the character events queued by the pending text-input handler.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object string, Lisp_Object frame)
{
  CHECK_STRING (string);
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);

  if (!FRAME_PWAYL_P (f))
    signal_error ("Not a Wayland frame", frame);

  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  Lisp_Object encoded = ENCODE_UTF_8 (string);
  int start = pwayl_test_evq_count ();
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
  for (int i = pwayl_test_evq_count () - 1; i >= start; i--)
    {
      union buffered_input_event *ev = pwayl_test_evq_at (i);

      if (ev->ie.kind == ASCII_KEYSTROKE_EVENT
	  || ev->ie.kind == MULTIBYTE_CHAR_KEYSTROKE_EVENT)
	events = Fcons (make_fixnum (ev->ie.code), events);
    }
  pwayl_evq_truncate (start);
  return events;
}

DEFUN ("pwayl-text-input-test-pending-target",
       Fpwayl_text_input_test_pending_target,
       Spwayl_text_input_test_pending_target, 1, 2, 0,
       doc: /* Synthesize a text-input commit, clear the focus and drain it.
Return a plist with queued character event codes and whether all queued
characters targeted FRAME.  This is only available in
PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object string, Lisp_Object frame)
{
  CHECK_STRING (string);
  struct frame *f = NILP (frame) ? SELECTED_FRAME ()
    : decode_window_system_frame (frame);

  if (!FRAME_PWAYL_P (f))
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
  int start = pwayl_test_evq_count ();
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
  for (int i = pwayl_test_evq_count () - 1; i >= start; i--)
    {
      union buffered_input_event *ev = pwayl_test_evq_at (i);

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
       Fpwayl_text_input_test_encode_surrounding_text,
       Spwayl_text_input_test_encode_surrounding_text, 3, 3, 0,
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

void
pwayl_defsubr_pwaylim_tests (void)
{
  defsubr (&Spwayl_text_input_test_state);
  defsubr (&Spwayl_text_input_test_cursor_rectangle);
  defsubr (&Spwayl_text_input_test_commit);
  defsubr (&Spwayl_text_input_test_pending_target);
#ifdef HAVE_TEXT_CONVERSION
  defsubr (&Spwayl_text_input_test_encode_surrounding_text);
#endif
}
