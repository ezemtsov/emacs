/* Input method support for the native Wayland backend.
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

#include "lisp.h"
#include "blockinput.h"
#include "frame.h"
#include "window.h"
#include "buffer.h"
#include "keyboard.h"
#include "coding.h"
#include "character.h"
#include "textconv.h"
#include "pwaylterm.h"

#include "text-input-unstable-v3-client-protocol.h"

static void
pwayl_text_input_free_pending (struct pwayl_display_info *dpyinfo)
{
  xfree (dpyinfo->text_input_preedit);
  dpyinfo->text_input_preedit = NULL;
  xfree (dpyinfo->text_input_commit);
  dpyinfo->text_input_commit = NULL;
  dpyinfo->text_input_preedit_pending = false;
  dpyinfo->text_input_commit_pending = false;
  dpyinfo->text_input_delete_before = 0;
  dpyinfo->text_input_delete_after = 0;
  dpyinfo->text_input_pending_done = false;
  dpyinfo->text_input_pending_focus_surface = NULL;
  dpyinfo->text_input_pending_focus = NULL;
}

static void
pwayl_text_input_note_pending_target (struct pwayl_display_info *dpyinfo,
				      struct frame *surface_frame,
				      struct frame *focus)
{
  if (dpyinfo->text_input_pending_focus)
    return;

  if (!surface_frame || !FRAME_LIVE_P (surface_frame)
      || !focus || !FRAME_LIVE_P (focus))
    return;

  dpyinfo->text_input_pending_focus = focus;
  dpyinfo->text_input_pending_focus_surface = surface_frame;
}

static void
pwayl_text_input_note_current_pending_target
  (struct pwayl_display_info *dpyinfo)
{
  pwayl_text_input_note_pending_target (dpyinfo,
				     dpyinfo->text_input_focus_surface,
				     dpyinfo->text_input_focus);
}

static void
pwayl_text_input_commit_state (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->text_input)
    return;

  zwp_text_input_v3_commit (dpyinfo->text_input);
  dpyinfo->text_input_request_serial++;
  pwayl_display_info_flush (dpyinfo);
}

static void
pwayl_text_input_disable (struct pwayl_display_info *dpyinfo)
{
  /* The next enable starts a fresh protocol state.  */
  dpyinfo->text_input_cursor_rect_valid = false;
  dpyinfo->text_input_surrounding_valid = false;
  if (!dpyinfo->text_input || !dpyinfo->text_input_active)
    return;

  zwp_text_input_v3_disable (dpyinfo->text_input);
  pwayl_text_input_commit_state (dpyinfo);
  dpyinfo->text_input_active = false;
}

/* The text cursor of F's selected window in frame pixels, as the
   rectangle an input method should keep its popup clear of.  The
   cursor keeps its last drawn position while it blinks off.  Value is
   false until the window has drawn a cursor.  */

static bool
pwayl_text_input_cursor_rectangle (struct frame *f, int *x, int *y,
				   int *width, int *height)
{
  struct window *w;
  struct glyph_row *row;
  struct glyph *glyph;
  int wd;

  if (!WINDOWP (f->selected_window))
    return false;

  w = XWINDOW (f->selected_window);
  if (w->pseudo_window_p || !w->current_matrix
      || w->phys_cursor.vpos < 0
      || w->phys_cursor.vpos >= w->current_matrix->nrows)
    return false;

  row = MATRIX_ROW (w->current_matrix, w->phys_cursor.vpos);
  if (!row->enabled_p)
    return false;

  /* The glyph under the cursor, not the drawn cursor width, which a
     blinked-off NO_CURSOR sets to zero and a bar narrows.  */
  glyph = get_phys_cursor_glyph (w);
  wd = glyph ? glyph->pixel_width : FRAME_COLUMN_WIDTH (f);
  if (glyph && glyph->type == STRETCH_GLYPH && !x_stretch_cursor_p)
    wd = min (FRAME_COLUMN_WIDTH (f), wd);

  *x = WINDOW_TEXT_TO_FRAME_PIXEL_X (w, max (0, w->phys_cursor.x));
  *y = WINDOW_TO_FRAME_PIXEL_Y (w, w->phys_cursor.y);
  *width = max (1, wd);
  *height = max (1, w->phys_cursor_height);
  return true;
}

/* Queue F's cursor rectangle unless it is the one last sent.  Value
   is true if a request was queued.  */
static bool
pwayl_text_input_set_cursor_rectangle (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;
  struct pwayl_frame_output *out;
  int x = 0, y = 0, width = 1, height = 1;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f))
    return false;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  out = FRAME_PWAYL_OUTPUT (f);
  if (!dpyinfo->text_input || !dpyinfo->text_input_active
      || dpyinfo->text_input_focus != f)
    return false;

  if (!pwayl_text_input_cursor_rectangle (f, &x, &y, &width, &height))
    {
      /* The selected window has not drawn a cursor yet (a fresh split,
	 the minibuffer just entered); the next redisplay sends it.
	 Keep the last rectangle meanwhile, re-sent across an enable.  */
      if (dpyinfo->text_input_cursor_rect_valid
	  || dpyinfo->text_input_cursor_width <= 0)
	return false;
      x = dpyinfo->text_input_cursor_x;
      y = dpyinfo->text_input_cursor_y;
      width = dpyinfo->text_input_cursor_width;
      height = dpyinfo->text_input_cursor_height;
    }

  if (dpyinfo->text_input_cursor_rect_valid
      && dpyinfo->text_input_cursor_x == x
      && dpyinfo->text_input_cursor_y == y
      && dpyinfo->text_input_cursor_width == width
      && dpyinfo->text_input_cursor_height == height)
    return false;

  dpyinfo->text_input_cursor_rect_valid = true;
  dpyinfo->text_input_cursor_x = x;
  dpyinfo->text_input_cursor_y = y;
  dpyinfo->text_input_cursor_width = width;
  dpyinfo->text_input_cursor_height = height;

  zwp_text_input_v3_set_cursor_rectangle (dpyinfo->text_input,
					  pwayl_logical_coord (out, x),
					  pwayl_logical_coord (out, y),
					  pwayl_logical_size (out, width),
					  pwayl_logical_size (out, height));
  return true;
}

void
pwayl_text_input_update_cursor_rectangle (struct frame *f)
{
  if (pwayl_text_input_set_cursor_rectangle (f))
    pwayl_text_input_commit_state (FRAME_DISPLAY_INFO (f));
}

enum
  {
    /* zwp_text_input_v3.set_surrounding_text specifies a stricter cap than
       the core Wayland wire limit.  The request also carries cursor and
       anchor int32 arguments outside the string payload.  */
    PWAYL_TEXT_INPUT_SURROUNDING_PROTOCOL_MAX_BYTES = 4000,
    PWAYL_TEXT_INPUT_SURROUNDING_EXTRA_BYTES = 8,
    /* Characters of context sent on each side of point.  */
    PWAYL_TEXT_INPUT_SURROUNDING_CHARS = 400
  };

static ptrdiff_t
pwayl_text_input_utf8_prefix_bytes (Lisp_Object string, ptrdiff_t chars)
{
  Lisp_Object prefix, encoded;

  chars = min (max (chars, 0), SCHARS (string));
  if (chars == 0)
    return 0;

  if (SCHARS (string) == SBYTES (string))
    return chars;

  prefix = Fsubstring_no_properties (string, make_fixnum (0),
				     make_fixnum (chars));
  encoded = Fencode_coding_string (prefix, Qutf_8, Qt, Qnil);
  return SBYTES (encoded);
}

static ptrdiff_t
pwayl_text_input_utf8_span_bytes (Lisp_Object string, ptrdiff_t from,
				  ptrdiff_t to)
{
  Lisp_Object slice, encoded;

  if (to <= from)
    return 0;

  if (SCHARS (string) == SBYTES (string))
    return to - from;

  slice = Fsubstring_no_properties (string, make_fixnum (from),
				    make_fixnum (to));
  encoded = Fencode_coding_string (slice, Qutf_8, Qt, Qnil);
  return SBYTES (encoded);
}

static ptrdiff_t
pwayl_text_input_utf8_bytes_to_chars (Lisp_Object string, ptrdiff_t cursor,
				      uint32_t byte_count, bool before)
{
  ptrdiff_t limit = before ? cursor : SCHARS (string) - cursor;
  ptrdiff_t chars = 0;
  ptrdiff_t bytes = 0;

  while (chars < limit && bytes < byte_count)
    {
      ptrdiff_t from = before ? cursor - chars - 1 : cursor + chars;
      ptrdiff_t to = before ? cursor - chars : cursor + chars + 1;
      ptrdiff_t char_bytes
	= pwayl_text_input_utf8_span_bytes (string, from, to);

      if (char_bytes <= 0 || bytes + char_bytes > byte_count)
	break;

      bytes += char_bytes;
      chars++;
    }

  return chars;
}

static ptrdiff_t
pwayl_text_input_surrounding_max_bytes (void)
{
  return min ((ptrdiff_t) PWAYL_TEXT_INPUT_SURROUNDING_PROTOCOL_MAX_BYTES,
	      pwayl_request_string_max_bytes
		(PWAYL_TEXT_INPUT_SURROUNDING_EXTRA_BYTES));
}

static bool
pwayl_text_input_encode_surrounding_text (Lisp_Object string,
					  ptrdiff_t point, ptrdiff_t mark,
					  Lisp_Object *encoded_return,
					  ptrdiff_t *point_byte_return,
					  ptrdiff_t *mark_byte_return)
{
  Lisp_Object encoded;
  ptrdiff_t max_bytes = pwayl_text_input_surrounding_max_bytes ();
  ptrdiff_t chars = SCHARS (string);

  point = min (max (point, 0), chars);
  mark = min (max (mark, 0), chars);

  /* Pure-ASCII text (the common case) is already valid UTF-8; skip
     the coding-system machinery, as the byte-offset helpers do.  */
  encoded = (SCHARS (string) == SBYTES (string)
	     ? string
	     : Fencode_coding_string (string, Qutf_8, Qt, Qnil));
  if (memchr (SSDATA (encoded), '\0', SBYTES (encoded)))
    return false;

  if (SBYTES (encoded) <= max_bytes)
    {
      *encoded_return = encoded;
      *point_byte_return = pwayl_text_input_utf8_prefix_bytes (string, point);
      *mark_byte_return = pwayl_text_input_utf8_prefix_bytes (string, mark);
      return true;
    }

  ptrdiff_t start = min (point, mark);
  ptrdiff_t end = max (point, mark);
  ptrdiff_t selected_bytes
    = pwayl_text_input_utf8_span_bytes (string, start, end);

  if (selected_bytes > max_bytes)
    return false;

  ptrdiff_t context_budget = max_bytes - selected_bytes;
  ptrdiff_t before_budget = context_budget / 2;
  ptrdiff_t before_chars
    = pwayl_text_input_utf8_bytes_to_chars (string, start,
					 (uint32_t) before_budget, true);
  ptrdiff_t before_start = start - before_chars;
  ptrdiff_t before_bytes
    = pwayl_text_input_utf8_span_bytes (string, before_start, start);
  ptrdiff_t after_budget = context_budget - before_bytes;
  ptrdiff_t after_chars
    = pwayl_text_input_utf8_bytes_to_chars (string, end,
					 (uint32_t) after_budget, false);

  start = before_start;
  end += after_chars;

  Lisp_Object slice = Fsubstring_no_properties (string, make_fixnum (start),
						make_fixnum (end));
  encoded = (SCHARS (slice) == SBYTES (slice)
	     ? slice
	     : Fencode_coding_string (slice, Qutf_8, Qt, Qnil));
  if (memchr (SSDATA (encoded), '\0', SBYTES (encoded))
      || SBYTES (encoded) > max_bytes)
    return false;

  *encoded_return = encoded;
  *point_byte_return = pwayl_text_input_utf8_prefix_bytes (slice,
						       point - start);
  *mark_byte_return = pwayl_text_input_utf8_prefix_bytes (slice, mark - start);
  return true;
}

static bool
pwayl_text_input_get_surrounding_string (struct frame *f, ptrdiff_t before,
					 ptrdiff_t after, Lisp_Object *string,
					 ptrdiff_t *point, ptrdiff_t *mark)
{
  char *text;
  ptrdiff_t length, bytes, offset, start, end;

  text = get_surrounding_text (f, before, after, &length, &bytes, &offset,
			       &start, &end);
  if (!text)
    return false;

  *string = make_string (text, bytes);
  xfree (text);
  *mark = min (max (start, 0), SCHARS (*string));
  *point = min (max (end, 0), SCHARS (*string));
  return true;
}

/* Queue TEXT with cursor/anchor byte offsets for the compositor, unless
   it matches the state last sent for the current focus (point motion
   recomputes identical surrounding text constantly).  The cache is
   invalidated on text-input focus changes.  Value is true if a request
   was queued, and queueing none lets the caller skip the commit, which
   leaves text_input_request_serial untouched and the done-serial
   gating exact.  */
static bool
pwayl_text_input_send_surrounding_text (struct pwayl_display_info *dpyinfo,
					const char *text,
					ptrdiff_t point_byte,
					ptrdiff_t mark_byte)
{
  bool from_ime = dpyinfo->text_input_change_from_ime;

  dpyinfo->text_input_change_from_ime = false;
  if (dpyinfo->text_input_surrounding_valid
      && dpyinfo->text_input_surrounding_point == point_byte
      && dpyinfo->text_input_surrounding_mark == mark_byte
      && strcmp (dpyinfo->text_input_surrounding, text) == 0)
    return false;

  /* Every commit resets the pending change cause to `input_method';
     flag external changes (point motion, user edits, window switches,
     C-g) so a conforming IME drops its preedit instead of resuming
     composition around the new position.  Only pushes triggered by
     applying the IME's own commit/delete events keep the default.  */
  if (!from_ime)
    zwp_text_input_v3_set_text_change_cause
      (dpyinfo->text_input, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
  zwp_text_input_v3_set_surrounding_text (dpyinfo->text_input, text,
					  point_byte, mark_byte);

  xfree (dpyinfo->text_input_surrounding);
  dpyinfo->text_input_surrounding = xstrdup (text);
  dpyinfo->text_input_surrounding_point = point_byte;
  dpyinfo->text_input_surrounding_mark = mark_byte;
  dpyinfo->text_input_surrounding_valid = true;
  return true;
}

/* The effective text-conversion-style for frame F: the overriding
   style unless that is `lambda', else the `text-conversion-style' of
   F's selected window's buffer.  nil means the input method must be
   disabled.  */
static Lisp_Object
pwayl_text_conversion_style (struct frame *f)
{
  Lisp_Object style = Voverriding_text_conversion_style;

  if (EQ (style, Qlambda))
    {
      if (!WINDOWP (f->selected_window))
	return Qnil;
      style = BVAR (XBUFFER (WINDOW_BUFFER (XWINDOW (f->selected_window))),
		    text_conversion_style);
    }
  return style;
}

static bool
pwayl_text_input_update_surrounding_text (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;
  Lisp_Object string, encoded;
  ptrdiff_t point, mark;
  ptrdiff_t point_byte, mark_byte;
  struct buffer *b = NULL;
  modiff_count modiff = 0;
  ptrdiff_t window_pt = -1, mark_pos = -1;
  bool have_state = false, queued;

  dpyinfo = FRAME_DISPLAY_INFO (f);

  /* Password-style conversion must never ship buffer text to the
     compositor; wipe any context pushed before the style changed.  */
  if (EQ (pwayl_text_conversion_style (f), Qpassword))
    return pwayl_text_input_send_surrounding_text (dpyinfo, "", 0, 0);

  /* The point_changed hook fires once per command; when the buffer
     state get_surrounding_text reads is unchanged since the last push,
     skip the extraction and encoding entirely.  (get_surrounding_text
     redirects inactive minibuffer windows, so no key is recorded for
     those.)  */
  if (WINDOW_LIVE_P (f->old_selected_window)
      && !MINI_WINDOW_P (XWINDOW (f->old_selected_window)))
    {
      struct window *w = XWINDOW (f->old_selected_window);

      b = XBUFFER (WINDOW_BUFFER (w));
      modiff = BUF_MODIFF (b);
      window_pt = (w == XWINDOW (selected_window)
		   ? BUF_PT (b) : marker_position (w->pointm));
      mark_pos = ((!NILP (BVAR (b, mark_active))
		   && XMARKER (BVAR (b, mark))->buffer)
		  ? marker_position (BVAR (b, mark)) : -1);
      have_state = true;

      if (dpyinfo->text_input_surrounding_valid
	  && dpyinfo->text_input_surrounding_buffer == b
	  && dpyinfo->text_input_surrounding_modiff == modiff
	  && dpyinfo->text_input_surrounding_pt == window_pt
	  && dpyinfo->text_input_surrounding_mark_pos == mark_pos)
	return false;
    }

  if (!pwayl_text_input_get_surrounding_string
      (f, PWAYL_TEXT_INPUT_SURROUNDING_CHARS,
       PWAYL_TEXT_INPUT_SURROUNDING_CHARS, &string, &point, &mark)
      || !pwayl_text_input_encode_surrounding_text (string, point, mark,
						    &encoded, &point_byte,
						    &mark_byte))
    queued = pwayl_text_input_send_surrounding_text (dpyinfo, "", 0, 0);
  else
    queued = pwayl_text_input_send_surrounding_text (dpyinfo, SSDATA (encoded),
						     point_byte, mark_byte);

  if (have_state && dpyinfo->text_input_surrounding_valid)
    {
      dpyinfo->text_input_surrounding_buffer = b;
      dpyinfo->text_input_surrounding_modiff = modiff;
      dpyinfo->text_input_surrounding_pt = window_pt;
      dpyinfo->text_input_surrounding_mark_pos = mark_pos;
    }
  else
    dpyinfo->text_input_surrounding_buffer = NULL;
  return queued;
}

/* Return the number of whole UTF-8 characters in TEXT between bytes
   FROM and TO.  */
static ptrdiff_t
pwayl_text_input_utf8_chars (const char *text, ptrdiff_t from, ptrdiff_t to)
{
  ptrdiff_t chars = 0;

  while (from < to && TRAILING_CODE_P (text[from]))
    from++;
  to = from + pwayl_utf8_prefix_bytes (text + from, to - from);
  for (; from < to; from++)
    chars += CHAR_HEAD_P (text[from]);
  return chars;
}

/* The input method measured the deletion against the surrounding text
   it was last sent, which the done-serial gate guarantees is the cached
   one.  Reading the buffer instead would select windows from inside
   the socket reader.  */
static void
pwayl_text_input_apply_delete_surrounding (struct pwayl_display_info *dpyinfo,
					   struct frame *f)
{
  const char *text = dpyinfo->text_input_surrounding;
  ptrdiff_t before = dpyinfo->text_input_delete_before;
  ptrdiff_t after = dpyinfo->text_input_delete_after;
  ptrdiff_t length, point, left, right;

  if ((before == 0 && after == 0)
      || !dpyinfo->text_input_surrounding_valid)
    return;

  length = strlen (text);
  point = min (max (dpyinfo->text_input_surrounding_point, 0), length);
  left = pwayl_text_input_utf8_chars (text, max (point - before, 0), point);
  right = pwayl_text_input_utf8_chars (text, point,
				       min (point + after, length));

  if (left > 0 || right > 0)
    {
      delete_surrounding_text (f, left, right,
			       dpyinfo->text_input_done_serial);
      dpyinfo->text_input_change_from_ime = true;
    }
}

/* Record FOCUS as the text input focus and forget the state sent for
   the previous one.  Value is false if there is no text input or the
   frames are not live.  */
static bool
pwayl_text_input_note_focus (struct pwayl_display_info *dpyinfo,
			     struct frame *surface_frame, struct frame *focus)
{
  if (!dpyinfo->text_input || !surface_frame || !focus
      || !FRAME_LIVE_P (surface_frame) || !FRAME_LIVE_P (focus))
    return false;

  /* The last rectangle is only worth re-sending for the same frame.  */
  if (dpyinfo->text_input_focus != focus)
    dpyinfo->text_input_cursor_width = 0;
  dpyinfo->text_input_focus_surface = surface_frame;
  dpyinfo->text_input_focus = focus;
  dpyinfo->text_input_cursor_rect_valid = false;
  dpyinfo->text_input_surrounding_valid = false;
  dpyinfo->text_input_surrounding_buffer = NULL;
  dpyinfo->text_input_change_from_ime = false;
  return true;
}

/* Bring the input method in line with frame F, the text input focus:
   enabled under a non-nil style, with the content type after an enable
   or focus change, the surrounding text and the cursor rectangle, all
   in one commit.  This selects windows and runs Lisp, so it must never
   run from the socket reader.  */
static void
pwayl_text_input_sync (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;
  uint32_t hint = ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE;
  uint32_t purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
  Lisp_Object style;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f))
    return;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  if (!dpyinfo->text_input || dpyinfo->text_input_focus != f)
    return;

  /* A nil `text-conversion-style' obliges the backend to disable the
     input method (buffer.c), as does keyboard.c's conversion
     suppression (read-char, mid key sequence).  The focus frames stay
     recorded so the reset after resume re-enables the input.  */
  style = pwayl_text_conversion_style (f);
  if (NILP (style) || conversion_disabled_p ())
    {
      pwayl_text_input_disable (dpyinfo);
      return;
    }

  if (!dpyinfo->text_input_active)
    {
      zwp_text_input_v3_enable (dpyinfo->text_input);
      dpyinfo->text_input_active = true;
    }

  if (!dpyinfo->text_input_surrounding_valid)
    {
      if (EQ (style, Qpassword))
	{
	  hint = (ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT
		  | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA);
	  purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
	}
      zwp_text_input_v3_set_content_type (dpyinfo->text_input, hint, purpose);
    }

  /* A fresh state always queues its surrounding text.  The bitwise OR
     makes both requests run.  */
  if (pwayl_text_input_update_surrounding_text (f)
      | pwayl_text_input_set_cursor_rectangle (f))
    pwayl_text_input_commit_state (dpyinfo);
}

static void
pwayl_text_input_focus_in (struct pwayl_display_info *dpyinfo,
			   struct frame *surface_frame, struct frame *focus)
{
  if (!pwayl_text_input_note_focus (dpyinfo, surface_frame, focus))
    return;

  /* The socket reader runs nested inside redisplay, where reading the
     buffer for the surrounding text would switch frames under a live
     iterator.  textconv runs the update from the command loop.  */
  request_point_update (focus, 0);
}

static void
pwayl_text_input_note_clear_preedit (struct pwayl_display_info *dpyinfo,
				     struct frame *surface_frame,
				     struct frame *focus)
{
  if (!dpyinfo->text_input_preedit_active)
    return;

  pwayl_text_input_note_pending_target (dpyinfo, surface_frame, focus);
  xfree (dpyinfo->text_input_preedit);
  dpyinfo->text_input_preedit = xstrdup ("");
  dpyinfo->text_input_preedit_pending = true;
  dpyinfo->text_input_pending_done = true;
}

void
pwayl_text_input_focus_out (struct pwayl_display_info *dpyinfo,
			    struct frame *surface_frame, struct frame *focus)
{
  if (!dpyinfo->text_input)
    return;

  if (!pwayl_text_input_focus_owned_by (dpyinfo, surface_frame, focus))
    return;

  pwayl_text_input_disable (dpyinfo);
  pwayl_text_input_note_clear_preedit (dpyinfo, surface_frame, focus);
  dpyinfo->text_input_focus_surface = NULL;
  dpyinfo->text_input_focus = NULL;
}

static void
pwayl_text_input_reset_conversion (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f))
    return;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  if (conversion_disabled_p ()
      || NILP (pwayl_text_conversion_style (f)))
    pwayl_text_input_focus_out (dpyinfo, dpyinfo->text_input_focus_surface, f);
  else if (dpyinfo->kbd_focus == f
	   && pwayl_text_input_note_focus (dpyinfo,
					   dpyinfo->kbd_focus_surface, f))
    /* The invalidated surrounding cache forces a fresh push so the
       external change cause reaches the IME.  */
    pwayl_text_input_sync (f);
}

static void
pwayl_text_input_point_changed (struct frame *f, struct window *w,
				struct buffer *buffer)
{
  pwayl_text_input_sync (f);
}

static void
pwayl_text_input_notify_conversion (unsigned long counter)
{
}

static struct textconv_interface pwayl_text_conversion_interface =
  {
    pwayl_text_input_reset_conversion,
    pwayl_text_input_point_changed,
    pwayl_text_input_sync,
    pwayl_text_input_notify_conversion,
  };

static void
pwayl_text_input_enter (void *data, struct zwp_text_input_v3 *text_input,
			struct wl_surface *surface)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);
  struct frame *focus = pwayl_effective_focus_frame (f);

#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_enter_count++;
#endif
  if (focus)
    pwayl_text_input_focus_in (dpyinfo, f, focus);
}

static void
pwayl_text_input_leave (void *data, struct zwp_text_input_v3 *text_input,
			struct wl_surface *surface)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);
  struct frame *focus = pwayl_effective_focus_frame (f);

#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_leave_count++;
#endif
  pwayl_text_input_focus_out (dpyinfo, f, focus);
}

static void
pwayl_text_input_preedit_string (void *data,
				 struct zwp_text_input_v3 *text_input,
				 const char *text,
				 int32_t cursor_begin, int32_t cursor_end)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_text_input_note_current_pending_target (dpyinfo);
  xfree (dpyinfo->text_input_preedit);
  dpyinfo->text_input_preedit = xstrdup (text ? text : "");
  dpyinfo->text_input_preedit_cursor_begin = cursor_begin;
  dpyinfo->text_input_preedit_cursor_end = cursor_end;
  dpyinfo->text_input_preedit_pending = true;
#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_preedit_count++;
#endif
}

static void
pwayl_text_input_commit_string (void *data,
				struct zwp_text_input_v3 *text_input,
				const char *text)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_text_input_note_current_pending_target (dpyinfo);
  xfree (dpyinfo->text_input_commit);
  dpyinfo->text_input_commit = xstrdup (text ? text : "");
  dpyinfo->text_input_commit_pending = true;
#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_commit_count++;
#endif
}

static void
pwayl_text_input_delete_surrounding_text (void *data,
					  struct zwp_text_input_v3 *text_input,
					  uint32_t before_length,
					  uint32_t after_length)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_text_input_note_current_pending_target (dpyinfo);
  dpyinfo->text_input_delete_before = before_length;
  dpyinfo->text_input_delete_after = after_length;
#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_delete_count++;
#endif
}

static void
pwayl_text_input_done (void *data, struct zwp_text_input_v3 *text_input,
		       uint32_t serial)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_text_input_note_current_pending_target (dpyinfo);
  dpyinfo->text_input_done_serial = serial;
  dpyinfo->text_input_pending_done = true;
#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->text_input_done_count++;
#endif
}

static const struct zwp_text_input_v3_listener pwayl_text_input_listener = {
  pwayl_text_input_enter,
  pwayl_text_input_leave,
  pwayl_text_input_preedit_string,
  pwayl_text_input_commit_string,
  pwayl_text_input_delete_surrounding_text,
  pwayl_text_input_done,
};

void
pwayl_text_input_setup (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->text_input_manager || !dpyinfo->seat || dpyinfo->text_input)
    return;

  dpyinfo->text_input
    = zwp_text_input_manager_v3_get_text_input (dpyinfo->text_input_manager,
						dpyinfo->seat);
  zwp_text_input_v3_add_listener (dpyinfo->text_input,
				  &pwayl_text_input_listener, dpyinfo);
}

void
pwayl_text_input_handle_pending (struct pwayl_display_info *dpyinfo)
{
  struct frame *f = dpyinfo->text_input_pending_focus;

  if (!dpyinfo->text_input_pending_done)
    return;

  if (!f || !FRAME_LIVE_P (f))
    f = dpyinfo->text_input_focus;
  if (!f || !FRAME_LIVE_P (f))
    {
      pwayl_text_input_free_pending (dpyinfo);
      return;
    }

  if (dpyinfo->text_input_commit_pending
      && dpyinfo->text_input_preedit_active)
    {
      pwayl_enqueue_preedit (f, Qnil);
      dpyinfo->text_input_preedit_active = false;
    }

  /* Apply delete_surrounding only when the input method has seen our
     latest committed state (done.serial catches up to the commit
     count); stale deletions were computed against surrounding text we
     have since replaced.  Preedit and commit strings stay
     unconditional.  */
  if (dpyinfo->text_input_done_serial == dpyinfo->text_input_request_serial)
    pwayl_text_input_apply_delete_surrounding (dpyinfo, f);

  if (dpyinfo->text_input_commit_pending
      && dpyinfo->text_input_commit
      && dpyinfo->text_input_commit[0])
    {
      Lisp_Object string
	= make_string_from_utf8 (dpyinfo->text_input_commit,
				 strlen (dpyinfo->text_input_commit));
      /* Commit strings enter Emacs as ordinary character input, so
	 modes that remap self-insert-command see the same events as
	 physical key presses.  */
      pwayl_enqueue_string (f, string);
      /* The next surrounding push reflects the IME's own edit.  */
      dpyinfo->text_input_change_from_ime = true;
    }

  if (dpyinfo->text_input_preedit_pending)
    {
      if (dpyinfo->text_input_preedit
	  && dpyinfo->text_input_preedit[0])
	{
	  ptrdiff_t nbytes = strlen (dpyinfo->text_input_preedit);
	  Lisp_Object preedit
	    = make_string_from_utf8 (dpyinfo->text_input_preedit, nbytes);
	  Lisp_Object cursor = Qnil;

	  /* cursor_begin is a byte index into the UTF-8 preedit text
	     (negative means the cursor is hidden); the Lisp side wants
	     a character position.  */
	  if (dpyinfo->text_input_preedit_cursor_begin >= 0)
	    {
	      ptrdiff_t byte
		= min ((ptrdiff_t) dpyinfo->text_input_preedit_cursor_begin,
		       nbytes);
	      ptrdiff_t chars = 0;

	      for (ptrdiff_t i = 0; i < byte; i++)
		if ((dpyinfo->text_input_preedit[i] & 0xc0) != 0x80)
		  chars++;
	      cursor = make_fixnum (chars);
	    }
	  pwayl_enqueue_preedit (f, Fcons (preedit, cursor));
	  dpyinfo->text_input_preedit_active = true;
	}
      else if (dpyinfo->text_input_preedit_active)
	{
	  pwayl_enqueue_preedit (f, Qnil);
	  dpyinfo->text_input_preedit_active = false;
	}
    }

  pwayl_text_input_free_pending (dpyinfo);
}

/* Drop the seat's text input object and every pending state derived
   from it; a re-announced seat sets it up again from scratch.  */
void
pwayl_text_input_release (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->text_input)
    {
      struct frame *preedit_frame = NULL;

      pwayl_text_input_focus_out (dpyinfo, dpyinfo->text_input_focus_surface,
				  dpyinfo->text_input_focus);
      if (dpyinfo->text_input_preedit_active)
	{
	  preedit_frame = dpyinfo->text_input_pending_focus;
	  if (!preedit_frame || !FRAME_LIVE_P (preedit_frame))
	    preedit_frame = dpyinfo->kbd_focus;
	}
      zwp_text_input_v3_destroy (dpyinfo->text_input);
      dpyinfo->text_input = NULL;
      dpyinfo->text_input_active = false;
      /* The preedit-clear focus_out just queued is about to be freed
	 with the rest of the pending state; push the nil preedit
	 directly so no ghost preedit outlives the seat.  */
      if (preedit_frame)
	pwayl_enqueue_preedit (preedit_frame, Qnil);
      dpyinfo->text_input_preedit_active = false;
      /* A replacement zwp_text_input_v3 object starts a fresh
	 done-serial space; the request counter must restart with it or
	 the delete_surrounding serial gate can never match again.  */
      dpyinfo->text_input_request_serial = 0;
      dpyinfo->text_input_done_serial = 0;
      dpyinfo->text_input_change_from_ime = false;
    }
  pwayl_text_input_free_pending (dpyinfo);
  xfree (dpyinfo->text_input_surrounding);
  dpyinfo->text_input_surrounding = NULL;
  dpyinfo->text_input_surrounding_valid = false;
}

void
pwayl_text_input_init (void)
{
  register_textconv_interface (&pwayl_text_conversion_interface);
}

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylim-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */
