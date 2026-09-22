/* Native Wayland + Skia terminal backend for GNU Emacs.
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

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <math.h>
#include <string.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/timerfd.h>		/* client-side key auto-repeat */
#include <linux/input-event-codes.h>	/* BTN_LEFT, BTN_RIGHT, ...  */
#include <xkbcommon/xkbcommon-names.h>
#include <xkbcommon/xkbcommon-compose.h>

#include "lisp.h"
#include "blockinput.h"
#include "frame.h"
#include "dispextern.h"
#include "termhooks.h"
#include "termchar.h"
#include "keyboard.h"
#include "buffer.h"
#include "window.h"
#include "font.h"
#include "fontset.h"
#include "atimer.h"
#include "coding.h"
#include "character.h"
#include "textconv.h"
#include "process.h"

#include "pwaylterm.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <wayland-egl.h>
#include <wayland-cursor.h>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"

/* All Wayland connections.  Mirrors x_display_list.  */
struct pwayl_display_info *x_display_list;

static int pwayl_read_socket (struct terminal *terminal,
			   struct input_event *hold_quit);
static void pwayl_connection_fd_callback (int fd, void *data);

ptrdiff_t
pwayl_request_string_max_bytes (ptrdiff_t non_string_payload_bytes)
{
  ptrdiff_t fixed_bytes = (PWAYL_WIRE_MESSAGE_HEADER_BYTES
			   + PWAYL_WIRE_STRING_LENGTH_BYTES
			   + non_string_payload_bytes);
  eassert (non_string_payload_bytes >= 0);
  eassert (fixed_bytes < WL_MAX_MESSAGE_SIZE);
  return ((WL_MAX_MESSAGE_SIZE - fixed_bytes) & ~(ptrdiff_t) 3) - 1;
}

ptrdiff_t
pwayl_utf8_prefix_bytes (const char *bytes, ptrdiff_t limit)
{
  while (limit > 0 && ((unsigned char) bytes[limit] & 0xc0) == 0x80)
    limit--;
  return limit;
}

char *
pwayl_xmemdup0 (const char *bytes, ptrdiff_t nbytes)
{
  char *copy = xmalloc (nbytes + 1);
  memcpy (copy, bytes, nbytes);
  copy[nbytes] = '\0';
  return copy;
}

struct pwayl_presentation_feedback_record
{
  struct pwayl_presentation_feedback_record *next;
  struct pwayl_frame_output *out;
  struct wp_presentation_feedback *feedback;
};

struct pwayl_activation_token_record
{
  struct pwayl_activation_token_record *next;
  struct pwayl_display_info *dpyinfo;
  struct frame *frame;
  struct xdg_activation_token_v1 *token;
};

static void pwayl_set_frame_alpha (struct frame *f);
static void pwayl_frame_rehighlight (struct frame *f);

/* Name -> pixel alist loaded from etc/rgb.txt, for resolving named
   colors (there is no X server / GDK to query).  staticpro'd so it
   survives GC; a single connection in M1.  */
static Lisp_Object pwayl_color_map;

/* Whether a HELP_EVENT with real help text has been generated, so
   pointer/keyboard focus loss can clear the displayed help with a nil
   HELP_EVENT (the xterm/pgtk bookkeeping).  */
static bool any_help_event_p;

/* Queue of input events produced by Wayland event callbacks (which fire
   during wl_display_dispatch_pending inside the read_socket hook) and
   drained into the keyboard buffer by pwayl_read_socket.  Mirrors the pgtk
   event_q.  */
static struct
{
  union buffered_input_event *q;
  int head, nr, cap;
} pwayl_event_q;

static bool
pwayl_display_failed_p (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo || !dpyinfo->display)
    return true;

  return wl_display_get_error (dpyinfo->display) != 0;
}

static bool
pwayl_errno_would_block_p (void)
{
  return (errno == EAGAIN
#if defined EWOULDBLOCK && EWOULDBLOCK != EAGAIN
	  || errno == EWOULDBLOCK
#endif
	  );
}

static void
pwayl_display_info_set_write_watch (struct pwayl_display_info *dpyinfo,
				 bool enabled)
{
  if (!dpyinfo || dpyinfo->connection < 0)
    return;

  if (enabled)
    {
      if (!dpyinfo->connection_write_watch)
	{
	  add_write_fd (dpyinfo->connection, pwayl_connection_fd_callback,
			dpyinfo);
	  dpyinfo->connection_write_watch = true;
	}
    }
  else if (dpyinfo->connection_write_watch)
    {
      delete_write_fd (dpyinfo->connection);
      dpyinfo->connection_write_watch = false;
    }
}

bool
pwayl_display_info_flush (struct pwayl_display_info *dpyinfo)
{
  int ret;

  if (!dpyinfo || !dpyinfo->display)
    return false;

  ret = wl_display_flush (dpyinfo->display);
  if (ret < 0)
    {
      if (pwayl_errno_would_block_p ())
	{
	  pwayl_display_info_set_write_watch (dpyinfo, true);
	  return !pwayl_display_failed_p (dpyinfo);
	}

      /* Hard error: the connection is dead, so a lingering write watch
	 would only spin the fd callback (and later fire on a reused fd).  */
      pwayl_display_info_set_write_watch (dpyinfo, false);
      return false;
    }

  pwayl_display_info_set_write_watch (dpyinfo, false);
  return !pwayl_display_failed_p (dpyinfo);
}

bool
pwayl_display_info_flush_with_timeout (struct pwayl_display_info *dpyinfo,
				    int timeout_ms)
{
  struct timespec deadline;

  if (!dpyinfo || !dpyinfo->display)
    return false;

  deadline = timespec_add (monotonic_coarse_timespec (),
			   make_timespec (timeout_ms / 1000,
					  (timeout_ms % 1000) * 1000000));

  for (;;)
    {
      int ret = wl_display_flush (dpyinfo->display);

      if (ret >= 0)
	{
	  pwayl_display_info_set_write_watch (dpyinfo, false);
	  return !pwayl_display_failed_p (dpyinfo);
	}
      if (!pwayl_errno_would_block_p ())
	{
	  pwayl_display_info_set_write_watch (dpyinfo, false);
	  return false;
	}

      pwayl_display_info_set_write_watch (dpyinfo, true);

      struct timespec now = monotonic_coarse_timespec ();
      if (timespec_cmp (deadline, now) <= 0)
	return false;

      struct timespec remaining = timespec_sub (deadline, now);
      int timeout = remaining.tv_sec > INT_MAX / 1000
	? INT_MAX : max (1, remaining.tv_sec * 1000
			 + remaining.tv_nsec / 1000000);
      struct pollfd pfd = { .fd = dpyinfo->connection, .events = POLLOUT };
      int ready = poll (&pfd, 1, timeout);

      if (ready < 0 && errno == EINTR)
	continue;
      if (ready <= 0 || !(pfd.revents & POLLOUT))
	return false;
    }
}

struct pwayl_emacs_cursor
{
  const char *name;
  struct wl_cursor *cursor;
  /* dpyinfo->cursor_theme_generation CURSOR was resolved against; a
     mismatch means the theme was reloaded and CURSOR is stale.  */
  unsigned generation;
};

static void
pwayl_evq_compact (void)
{
  if (pwayl_event_q.head == 0)
    return;

  if (pwayl_event_q.nr > 0)
    memmove (pwayl_event_q.q, pwayl_event_q.q + pwayl_event_q.head,
	     sizeof *pwayl_event_q.q * pwayl_event_q.nr);
  pwayl_event_q.head = 0;
}

static void
pwayl_evq_reserve_tail (void)
{
  if (pwayl_event_q.cap == 0)
    {
      pwayl_event_q.cap = 16;
      pwayl_event_q.q = xmalloc (sizeof *pwayl_event_q.q * pwayl_event_q.cap);
    }

  if (pwayl_event_q.head + pwayl_event_q.nr >= pwayl_event_q.cap)
    {
      pwayl_evq_compact ();
      if (pwayl_event_q.nr >= pwayl_event_q.cap)
	{
	  pwayl_event_q.cap += pwayl_event_q.cap / 2;
	  pwayl_event_q.q = xrealloc (pwayl_event_q.q,
				   sizeof *pwayl_event_q.q
				   * pwayl_event_q.cap);
	}
    }
}

static union buffered_input_event *
pwayl_evq_at (int index)
{
  eassert (index >= 0 && index < pwayl_event_q.nr);
  return &pwayl_event_q.q[pwayl_event_q.head + index];
}

static bool
pwayl_evq_pop (union buffered_input_event *ev)
{
  if (pwayl_event_q.nr <= 0)
    return false;

  *ev = *pwayl_evq_at (0);
  pwayl_event_q.head++;
  pwayl_event_q.nr--;
  if (pwayl_event_q.nr == 0)
    pwayl_event_q.head = 0;
  return true;
}

static void
pwayl_evq_enqueue (union buffered_input_event *ev)
{
  pwayl_evq_reserve_tail ();
  pwayl_event_q.q[pwayl_event_q.head + pwayl_event_q.nr++] = *ev;
}

static int
pwayl_evq_flush (struct input_event *hold_quit)
{
  int n = 0;
  union buffered_input_event ev;

  while (pwayl_evq_pop (&ev))
    {
      /* Pop before storing: kbd_buffer_store_buffered_event may longjmp,
	 and we must not reprocess events (cf. pgtk Bug#52941).  */
      kbd_buffer_store_buffered_event (&ev, hold_quit);
      n++;
    }
  return n;
}

/* Drop queued events for frames that have been deleted.  */
static void
pwayl_evq_discard_dead_frames (void)
{
  int kept = 0;

  for (int i = 0; i < pwayl_event_q.nr; i++)
    {
      union buffered_input_event *ev = pwayl_evq_at (i);
      Lisp_Object obj = ev->ie.frame_or_window;

      if (WINDOWP (obj))
	obj = WINDOW_FRAME (XWINDOW (obj));
      if (FRAMEP (obj) && !FRAME_LIVE_P (XFRAME (obj)))
	continue;
      *pwayl_evq_at (kept++) = *ev;
    }
  pwayl_event_q.nr = kept;
}

void
pwayl_enqueue_delete_frame (struct frame *f)
{
  union buffered_input_event inev;

  if (!f || !FRAME_LIVE_P (f))
    return;

  EVENT_INIT (inev.ie);
  inev.ie.kind = DELETE_WINDOW_EVENT;
  inev.ie.arg = Qnil;
  XSETFRAME (inev.ie.frame_or_window, f);
  pwayl_evq_enqueue (&inev);
}

void
pwayl_enqueue_drag_n_drop (struct frame *f, Time time, int x, int y,
			Lisp_Object arg)
{
  union buffered_input_event inev;

  if (!f || !FRAME_LIVE_P (f))
    return;

  EVENT_INIT (inev.ie);
  inev.ie.kind = DRAG_N_DROP_EVENT;
  inev.ie.modifiers = 0;
  inev.ie.arg = arg;
  inev.ie.timestamp = time;
  XSETINT (inev.ie.x, x);
  XSETINT (inev.ie.y, y);
  XSETFRAME (inev.ie.frame_or_window, f);
  pwayl_evq_enqueue (&inev);
}

static void
pwayl_enqueue_preedit (struct frame *f, Lisp_Object preedit)
{
  union buffered_input_event inev;

  if (!f || !FRAME_LIVE_P (f))
    return;

  EVENT_INIT (inev.ie);
  inev.ie.kind = PREEDIT_TEXT_EVENT;
  inev.ie.arg = preedit;
  inev.ie.code = 0;
  inev.ie.modifiers = 0;
  inev.ie.timestamp = 0;
  XSETFRAME (inev.ie.frame_or_window, f);
  pwayl_evq_enqueue (&inev);
}

static void
pwayl_enqueue_string (struct frame *f, Lisp_Object string)
{
  ptrdiff_t charidx = 0;
  ptrdiff_t byteidx = 0;

  if (!f || !FRAME_LIVE_P (f) || !STRINGP (string))
    return;

  while (charidx < SCHARS (string))
    {
      union buffered_input_event inev;
      int c = fetch_string_char_advance (string, &charidx, &byteidx);

      EVENT_INIT (inev.ie);
      inev.ie.kind = (SINGLE_BYTE_CHAR_P (c)
		      ? ASCII_KEYSTROKE_EVENT
		      : MULTIBYTE_CHAR_KEYSTROKE_EVENT);
      inev.ie.arg = Qnil;
      inev.ie.code = c;
      inev.ie.modifiers = 0;
      inev.ie.timestamp = 0;
      XSETFRAME (inev.ie.frame_or_window, f);
      pwayl_evq_enqueue (&inev);
    }
}

/* Enqueue a HELP_EVENT for HELP on frame F, mirroring gen_help_event's
   payload (this backend's listeners queue all events through the
   pwayl_evq so GC marking and longjmp safety are uniform).  */
static void
pwayl_enqueue_help_event (Lisp_Object help, struct frame *f,
			  Lisp_Object window, Lisp_Object object,
			  ptrdiff_t pos)
{
  union buffered_input_event inev;
  Lisp_Object frame;

  if (!f || !FRAME_LIVE_P (f))
    return;

  XSETFRAME (frame, f);
  EVENT_INIT (inev.ie);
  inev.ie.kind = HELP_EVENT;
  inev.ie.frame_or_window = frame;
  inev.ie.arg = object;
  inev.ie.x = WINDOWP (window) ? window : frame;
  inev.ie.y = help;
  inev.ie.timestamp = pos;
  pwayl_evq_enqueue (&inev);
}

/* Forward declarations.  */
static struct terminal *pwayl_create_terminal (struct pwayl_display_info *);
static void pwayl_mark_render_dirty (struct frame *);
static void pwayl_note_damage (struct frame *, int, int, int, int);
static void pwayl_sync_cursor_overlay (struct frame *);
static bool pwayl_present_or_defer_frame (struct frame *);
static void pwayl_text_input_setup (struct pwayl_display_info *);
static void pwayl_text_input_handle_pending (struct pwayl_display_info *);
static void pwayl_text_input_focus_out (struct pwayl_display_info *,
				     struct frame *, struct frame *);
static void pwayl_text_input_update_cursor_rectangle (struct frame *);

/* ==========================================================================
   Present
   ========================================================================= */

bool
pwayl_frame_needs_buffer_alpha (struct frame *f)
{
  return f->alpha_background < 1.0;
}

bool
pwayl_logical_size_to_device_size (int logical_size, double scale,
				int *device_size)
{
  double scaled;

  if (logical_size <= 0 || scale <= 0.0)
    return false;

  scaled = round ((double) logical_size * scale);
  if (scaled < 1.0 || scaled > INT_MAX)
    return false;

  *device_size = (int) scaled;
  return true;
}

double
pwayl_frame_alpha (struct frame *f)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  double alpha = 1.0;
  double alpha_min = 1.0;

  if (dpyinfo && dpyinfo->highlight_frame == f)
    alpha = f->alpha[0];
  else
    alpha = f->alpha[1];

  if (alpha < 0.0)
    return 1.0;

  if (FLOATP (Vframe_alpha_lower_limit))
    alpha_min = XFLOAT_DATA (Vframe_alpha_lower_limit);
  else if (FIXNUMP (Vframe_alpha_lower_limit))
    alpha_min = XFIXNUM (Vframe_alpha_lower_limit) / 100.0;

  if (alpha > 1.0)
    alpha = 1.0;
  else if (alpha < alpha_min && alpha_min <= 1.0)
    alpha = alpha_min;

  return alpha;
}

static void
pwayl_set_frame_alpha (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  double alpha;

  if (!out || !out->surface)
    return;

  /* Called on every focus-highlight transition (for both frames); with
     the default alpha nothing changes, and garbaging would force a full
     redraw plus a full-buffer present per Alt-Tab.  The alpha is baked
     into the presented buffer, so a real change needs the garbage.  */
  alpha = pwayl_frame_alpha (f);
  if (out->applied_alpha_valid
      && out->applied_frame_alpha == alpha
      && out->applied_alpha_background == f->alpha_background)
    return;

  out->applied_alpha_valid = true;
  out->applied_frame_alpha = alpha;
  out->applied_alpha_background = f->alpha_background;

  pwayl_update_surface_regions (out);
  if (FRAME_VISIBLE_P (f))
    SET_FRAME_GARBAGED (f);
}

static void
pwayl_presentation_clock_id (void *data, struct wp_presentation *presentation,
			  uint32_t clk_id)
{
  struct pwayl_display_info *dpyinfo = data;

  dpyinfo->presentation_clock_id = clk_id;
  dpyinfo->presentation_clock_id_valid = true;
}

static const struct wp_presentation_listener pwayl_presentation_listener =
  {
    .clock_id = pwayl_presentation_clock_id,
  };

static void
pwayl_destroy_frame_callback (struct pwayl_frame_output *out)
{
  if (out->frame_callback)
    {
      wl_callback_destroy (out->frame_callback);
      out->frame_callback = NULL;
    }
}

static void
pwayl_frame_callback_done (void *data, struct wl_callback *callback,
			uint32_t callback_data)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  (void) callback_data;

  block_input ();
  if (out && out->frame_callback == callback)
    {
      out->frame_callback = NULL;
#ifdef PWAYL_SKIA_TEST_HOOKS
      out->frame_callback_done_count++;
#endif
      wl_callback_destroy (callback);

      if (out->pending_present && !buffer_flipping_blocked_p ())
	{
	  pwayl_sync_cursor_overlay (f);
	  pwayl_present_or_defer_frame (f);
	}
    }
  else
    wl_callback_destroy (callback);
  unblock_input ();
}

static const struct wl_callback_listener pwayl_frame_callback_listener =
  {
    .done = pwayl_frame_callback_done,
  };

static void
pwayl_presentation_feedback_forget
  (struct pwayl_presentation_feedback_record *record, bool destroy_proxy)
{
  struct pwayl_frame_output *out = record->out;

  if (out)
    {
      struct pwayl_presentation_feedback_record **link
	= &out->presentation_feedbacks;
      while (*link)
	{
	  if (*link == record)
	    {
	      *link = record->next;
	      break;
	    }
	  link = &(*link)->next;
	}
    }

  if (destroy_proxy && record->feedback)
    wp_presentation_feedback_destroy (record->feedback);
  xfree (record);
}

static void
pwayl_presentation_feedback_sync_output
  (void *data, struct wp_presentation_feedback *feedback,
   struct wl_output *output)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_presentation_feedback_record *record = data;

  if (record->out)
    record->out->presentation_feedback_sync_output_count++;
#else
  (void) data;
#endif
}

static void
pwayl_presentation_feedback_presented (void *data,
				    struct wp_presentation_feedback *feedback,
				    uint32_t tv_sec_hi, uint32_t tv_sec_lo,
				    uint32_t tv_nsec, uint32_t refresh,
				    uint32_t seq_hi, uint32_t seq_lo,
				    uint32_t flags)
{
  struct pwayl_presentation_feedback_record *record = data;
  struct pwayl_frame_output *out = record->out;

#ifdef PWAYL_SKIA_TEST_HOOKS
  if (out)
    {
      out->presentation_feedback_presented_count++;
      out->presentation_feedback_last_time_sec
	= ((uint64_t) tv_sec_hi << 32) | tv_sec_lo;
      out->presentation_feedback_last_time_nsec = tv_nsec;
      out->presentation_feedback_last_refresh = refresh;
      out->presentation_feedback_last_sequence
	= ((uint64_t) seq_hi << 32) | seq_lo;
      out->presentation_feedback_last_flags = flags;
    }
#else
  (void) out;
#endif

  /* The protocol delivers exactly one presented/discarded event; the
     proxy must be destroyed here or it leaks per present.  */
  pwayl_presentation_feedback_forget (record, true);
}

static void
pwayl_presentation_feedback_discarded (void *data,
				    struct wp_presentation_feedback *feedback)
{
  struct pwayl_presentation_feedback_record *record = data;

#ifdef PWAYL_SKIA_TEST_HOOKS
  if (record->out)
    record->out->presentation_feedback_discarded_count++;
#endif

  pwayl_presentation_feedback_forget (record, true);
}

static const struct wp_presentation_feedback_listener
pwayl_presentation_feedback_listener =
  {
    .sync_output = pwayl_presentation_feedback_sync_output,
    .presented = pwayl_presentation_feedback_presented,
    .discarded = pwayl_presentation_feedback_discarded,
  };

static bool
pwayl_presentation_feedback_enabled (struct pwayl_frame_output *out)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  return out && out->presentation_feedback_enabled;
#else
  (void) out;
  return false;
#endif
}

static struct pwayl_presentation_feedback_record *
pwayl_request_presentation_feedback (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  struct pwayl_presentation_feedback_record *record;

  if (!pwayl_presentation_feedback_enabled (out)
      || !dpyinfo->presentation || !out->surface)
    return NULL;

  record = xzalloc (sizeof *record);
  record->out = out;
  record->feedback = wp_presentation_feedback (dpyinfo->presentation,
					       out->surface);
  if (!record->feedback)
    {
      xfree (record);
      return NULL;
    }
  wp_presentation_feedback_add_listener (record->feedback,
					 &pwayl_presentation_feedback_listener,
					 record);
  record->next = out->presentation_feedbacks;
  out->presentation_feedbacks = record;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->presentation_feedback_requested_count++;
#endif
  return record;
}

static void
pwayl_destroy_presentation_feedbacks (struct pwayl_frame_output *out)
{
  while (out->presentation_feedbacks)
    pwayl_presentation_feedback_forget (out->presentation_feedbacks, true);
}

bool
pwayl_damage_region_valid (const struct pwayl_damage_region *region)
{
  return region->full || region->nrects > 0;
}

void
pwayl_damage_region_clear (struct pwayl_damage_region *region)
{
  region->full = false;
  region->nrects = 0;
}

void
pwayl_damage_history_clear (struct pwayl_frame_output *out)
{
  if (!out)
    return;

  for (int i = 0; i < PWAYL_DAMAGE_HISTORY_SIZE; ++i)
    pwayl_damage_region_clear (&out->damage_history[i]);
}

void
pwayl_invalidate_presented_state (struct pwayl_frame_output *out)
{
  if (!out)
    return;

  pwayl_damage_history_clear (out);
  out->cursor_overlay_presented_visible = false;
  out->present_needs_full_damage = true;
}

static bool
pwayl_damage_rect_is_full (struct pwayl_frame_output *out,
			const struct pwayl_damage_rect *rect)
{
  return (rect->valid
	  && rect->x == 0 && rect->y == 0
	  && rect->width >= out->render_width
	  && rect->height >= out->render_height);
}

void
pwayl_damage_rect_set_full (struct pwayl_frame_output *out,
			 struct pwayl_damage_rect *rect)
{
  rect->valid = true;
  rect->x = 0;
  rect->y = 0;
  rect->width = max (out->render_width, 1);
  rect->height = max (out->render_height, 1);
}

bool
pwayl_damage_region_is_full (const struct pwayl_damage_region *region)
{
  return region->full;
}

void
pwayl_damage_region_set_full (struct pwayl_damage_region *region)
{
  region->full = true;
  region->nrects = 0;
}

static bool
pwayl_damage_rect_clip (struct pwayl_frame_output *out,
		     struct pwayl_damage_rect *rect,
		     int x, int y, int width, int height)
{
  int x2, y2;

  if (!out || width <= 0 || height <= 0
      || out->render_width <= 0 || out->render_height <= 0)
    return false;

  x2 = min (x + width, out->render_width);
  y2 = min (y + height, out->render_height);
  x = max (x, 0);
  y = max (y, 0);

  if (x2 <= x || y2 <= y)
    return false;

  rect->valid = true;
  rect->x = x;
  rect->y = y;
  rect->width = x2 - x;
  rect->height = y2 - y;
  return true;
}

bool
pwayl_logical_rect_to_device_rect (struct pwayl_frame_output *out,
				struct pwayl_damage_rect *rect,
				int x, int y, int width, int height)
{
  double scale;
  int left, top, right, bottom;

  if (!out || width <= 0 || height <= 0)
    return false;

  scale = out->scale > 0.0 ? out->scale : 1.0;
  left = (int) floor (x * scale);
  top = (int) floor (y * scale);
  right = (int) ceil ((x + width) * scale);
  bottom = (int) ceil ((y + height) * scale);

  return pwayl_damage_rect_clip (out, rect, left, top,
			      right - left, bottom - top);
}

static void
pwayl_damage_rect_union (struct pwayl_damage_rect *rect,
		      const struct pwayl_damage_rect *other)
{
  int x1, y1, x2, y2;

  if (!other->valid)
    return;
  if (!rect->valid)
    {
      *rect = *other;
      return;
    }

  x1 = min (rect->x, other->x);
  y1 = min (rect->y, other->y);
  x2 = max (rect->x + rect->width, other->x + other->width);
  y2 = max (rect->y + rect->height, other->y + other->height);

  rect->x = x1;
  rect->y = y1;
  rect->width = x2 - x1;
  rect->height = y2 - y1;
}

static bool
pwayl_damage_rects_touch_or_overlap (const struct pwayl_damage_rect *a,
				  const struct pwayl_damage_rect *b)
{
  return (a->valid && b->valid
	  && a->x <= b->x + b->width
	  && b->x <= a->x + a->width
	  && a->y <= b->y + b->height
	  && b->y <= a->y + a->height);
}

#ifdef PWAYL_SKIA_TEST_HOOKS
static void
pwayl_damage_rect_clear (struct pwayl_damage_rect *rect)
{
  rect->valid = false;
  rect->x = rect->y = rect->width = rect->height = 0;
}

static uintmax_t
pwayl_damage_rect_pixels (const struct pwayl_damage_rect *rect)
{
  return rect->valid && rect->width > 0 && rect->height > 0
    ? (uintmax_t) rect->width * rect->height : 0;
}

void
pwayl_damage_region_bounds (struct pwayl_frame_output *out,
			 const struct pwayl_damage_region *region,
			 struct pwayl_damage_rect *bounds)
{
  pwayl_damage_rect_clear (bounds);
  if (region->full)
    {
      pwayl_damage_rect_set_full (out, bounds);
      return;
    }

  for (int i = 0; i < region->nrects; ++i)
    pwayl_damage_rect_union (bounds, &region->rects[i]);
}

static uintmax_t
pwayl_damage_region_pixels (struct pwayl_frame_output *out,
			 const struct pwayl_damage_region *region)
{
  uintmax_t pixels = 0;

  if (region->full)
    {
      struct pwayl_damage_rect full;
      pwayl_damage_rect_set_full (out, &full);
      return pwayl_damage_rect_pixels (&full);
    }

  for (int i = 0; i < region->nrects; ++i)
    pixels += pwayl_damage_rect_pixels (&region->rects[i]);
  return pixels;
}
#endif

static bool
pwayl_damage_region_add_rect (struct pwayl_frame_output *out,
			   struct pwayl_damage_region *region,
			   const struct pwayl_damage_rect *rect)
{
  struct pwayl_damage_rect merged;

  if (!out || !rect->valid)
    return false;
  if (region->full)
    return false;
  if (pwayl_damage_rect_is_full (out, rect))
    {
      pwayl_damage_region_set_full (region);
      return true;
    }

  merged = *rect;
  for (int i = 0; i < region->nrects; ++i)
    {
      if (!pwayl_damage_rects_touch_or_overlap (&region->rects[i], &merged))
	continue;

      pwayl_damage_rect_union (&merged, &region->rects[i]);
      region->rects[i] = region->rects[--region->nrects];
      i = -1;
    }

  if (pwayl_damage_rect_is_full (out, &merged))
    {
      pwayl_damage_region_set_full (region);
      return true;
    }

  if (region->nrects < PWAYL_DAMAGE_REGION_MAX_RECTS)
    {
      region->rects[region->nrects++] = merged;
      return true;
    }

  for (int i = 0; i < region->nrects; ++i)
    pwayl_damage_rect_union (&merged, &region->rects[i]);
  pwayl_damage_region_clear (region);
  if (pwayl_damage_rect_is_full (out, &merged))
    pwayl_damage_region_set_full (region);
  else
    region->rects[region->nrects++] = merged;
  return true;
}

bool
pwayl_damage_region_add_region (struct pwayl_frame_output *out,
			     struct pwayl_damage_region *region,
			     const struct pwayl_damage_region *other)
{
  bool changed = false;

  if (region->full || !pwayl_damage_region_valid (other))
    return false;
  if (other->full)
    {
      pwayl_damage_region_set_full (region);
      return true;
    }

  for (int i = 0; i < other->nrects; ++i)
    changed = pwayl_damage_region_add_rect (out, region, &other->rects[i])
      || changed;
  return changed;
}

static bool
pwayl_damage_region_add_logical (struct pwayl_frame_output *out,
			      struct pwayl_damage_region *region,
			      int x, int y, int width, int height)
{
  struct pwayl_damage_rect rect;

  if (!pwayl_logical_rect_to_device_rect (out, &rect, x, y, width, height))
    return false;
  return pwayl_damage_region_add_rect (out, region, &rect);
}

void
pwayl_note_full_damage (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  pwayl_damage_region_set_full (&out->damage);
  out->render_dirty = true;
}

static void
pwayl_note_damage (struct frame *f, int x, int y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  if (pwayl_damage_region_add_logical (out, &out->damage, x, y, width, height))
    pwayl_mark_render_dirty (f);
}

void
pwayl_note_device_damage_rect (struct frame *f,
			    const struct pwayl_damage_rect *rect)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || !rect->valid)
    return;

  if (pwayl_damage_region_add_rect (out, &out->damage, rect))
    pwayl_mark_render_dirty (f);
}

void
pwayl_note_device_damage (struct frame *f, int x, int y,
		       int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_rect rect;

  if (!out)
    return;

  if (pwayl_damage_rect_clip (out, &rect, x, y, width, height))
    pwayl_note_device_damage_rect (f, &rect);
}

static bool
pwayl_cursor_overlay_damage_pending_p (struct pwayl_frame_output *out)
{
  bool current_visible;

  if (!out)
    return false;

  current_visible = out->cursor_overlay_visible;
  if (out->cursor_overlay_presented_visible != current_visible)
    return true;

  return (current_visible
	  && (out->cursor_overlay_presented_x != out->cursor_overlay_x
	      || out->cursor_overlay_presented_y != out->cursor_overlay_y
	      || out->cursor_overlay_presented_width
		 != out->cursor_overlay_width
	      || out->cursor_overlay_presented_height
		 != out->cursor_overlay_height
	      || out->cursor_overlay_presented_type
		 != out->cursor_overlay_type
	      || out->cursor_overlay_presented_color
		 != out->cursor_overlay_color
	      || out->cursor_overlay_presented_clip_x
		 != out->cursor_overlay_clip_x
	      || out->cursor_overlay_presented_clip_y
		 != out->cursor_overlay_clip_y
	      || out->cursor_overlay_presented_clip_width
		 != out->cursor_overlay_clip_width
	      || out->cursor_overlay_presented_clip_height
		 != out->cursor_overlay_clip_height));
}

static void
pwayl_add_cursor_overlay_damage (struct frame *f,
			      struct pwayl_damage_region *damage)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!pwayl_cursor_overlay_damage_pending_p (out))
    return;

  if (out->cursor_overlay_presented_visible)
    pwayl_damage_region_add_logical (out, damage,
				  out->cursor_overlay_presented_x,
				  out->cursor_overlay_presented_y,
				  out->cursor_overlay_presented_width,
				  out->cursor_overlay_presented_height);
  if (out->cursor_overlay_visible)
    pwayl_damage_region_add_logical (out, damage,
				  out->cursor_overlay_x,
				  out->cursor_overlay_y,
				  out->cursor_overlay_width,
				  out->cursor_overlay_height);
}

static bool
pwayl_frame_damage_pending_p (struct pwayl_frame_output *out)
{
  return out && (out->render_dirty
		 || pwayl_cursor_overlay_damage_pending_p (out));
}

static bool
pwayl_current_frame_damage (struct frame *f,
			    struct pwayl_damage_region *damage)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  pwayl_damage_region_clear (damage);
  if (!out)
    return false;

  if (out->render_dirty)
    {
      if (pwayl_damage_region_valid (&out->damage))
	*damage = out->damage;
      else
	pwayl_damage_region_set_full (damage);
    }

  pwayl_add_cursor_overlay_damage (f, damage);
  return pwayl_damage_region_valid (damage);
}

static void
pwayl_note_frame_present_queued (struct pwayl_frame_output *out,
			      const struct pwayl_damage_region *damage)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_damage_rect bounds;

  if (!out || !damage || !pwayl_damage_region_valid (damage))
    return;

  pwayl_damage_region_bounds (out, damage, &bounds);
  if (pwayl_damage_region_is_full (damage))
    {
      out->present_queue_full_count++;
      out->present_queue_full_pixels
	+= pwayl_damage_region_pixels (out, damage);
    }
  else
    {
      out->present_queue_area_count++;
      out->present_queue_area_pixels
	+= pwayl_damage_region_pixels (out, damage);
    }

  out->present_queue_last_x = bounds.x;
  out->present_queue_last_y = bounds.y;
  out->present_queue_last_width = bounds.width;
  out->present_queue_last_height = bounds.height;
#else
  (void) out;
  (void) damage;
#endif
}

static void
pwayl_remember_presented_damage (struct pwayl_frame_output *out,
			      const struct pwayl_damage_region *damage)
{
  for (int i = PWAYL_DAMAGE_HISTORY_SIZE - 1; i > 0; --i)
    out->damage_history[i] = out->damage_history[i - 1];
  out->damage_history[0] = *damage;

  pwayl_damage_region_clear (&out->damage);
  out->render_dirty = false;

  out->cursor_overlay_presented_visible = out->cursor_overlay_visible;
  if (out->cursor_overlay_visible)
    {
      out->cursor_overlay_presented_type = out->cursor_overlay_type;
      out->cursor_overlay_presented_color = out->cursor_overlay_color;
      out->cursor_overlay_presented_x = out->cursor_overlay_x;
      out->cursor_overlay_presented_y = out->cursor_overlay_y;
      out->cursor_overlay_presented_width = out->cursor_overlay_width;
      out->cursor_overlay_presented_height = out->cursor_overlay_height;
      out->cursor_overlay_presented_clip_x = out->cursor_overlay_clip_x;
      out->cursor_overlay_presented_clip_y = out->cursor_overlay_clip_y;
      out->cursor_overlay_presented_clip_width
	= out->cursor_overlay_clip_width;
      out->cursor_overlay_presented_clip_height
	= out->cursor_overlay_clip_height;
    }
}

void
pwayl_note_present_draw (struct pwayl_frame_output *out,
		      const struct pwayl_damage_region *damage)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_damage_rect bounds;

  if (!out)
    return;

  pwayl_damage_region_bounds (out, damage, &bounds);
  out->present_draw_count++;
  out->present_draw_pixels += pwayl_damage_region_pixels (out, damage);
  if (pwayl_damage_region_is_full (damage))
    out->present_draw_full_clip_count++;
  out->present_draw_last_x = bounds.x;
  out->present_draw_last_y = bounds.y;
  out->present_draw_last_width = bounds.width;
  out->present_draw_last_height = bounds.height;
#else
  (void) out;
  (void) damage;
#endif
}

static void
pwayl_note_present_swap (struct pwayl_frame_output *out,
		      const struct pwayl_damage_region *damage)
{
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_damage_rect bounds;

  pwayl_damage_region_bounds (out, damage, &bounds);
  out->present_swap_count++;
  out->present_swap_pixels += pwayl_damage_region_pixels (out, damage);
  out->present_swap_last_x = bounds.x;
  out->present_swap_last_y = bounds.y;
  out->present_swap_last_width = bounds.width;
  out->present_swap_last_height = bounds.height;
#else
  (void) out;
  (void) damage;
#endif
}

static void
pwayl_present_transaction_init (struct pwayl_present_transaction *tx,
			     struct frame *f,
			     const struct pwayl_damage_region *frame_damage)
{
  tx->frame = f;
  tx->out = FRAME_WL_OUTPUT (f);
  tx->alpha = pwayl_frame_alpha (f);
  tx->frame_damage = *frame_damage;
  pwayl_damage_region_clear (&tx->repair_damage);
  pwayl_damage_region_clear (&tx->swap_damage);
  tx->frame_callback = NULL;
  tx->feedback = NULL;
  tx->use_damage_swap = false;
  tx->use_swap_damage = false;
}

static void
pwayl_present_transaction_prepare_commit (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  tx->feedback = pwayl_request_presentation_feedback (tx->frame);
  if (!out->frame_callback && out->surface)
    {
      tx->frame_callback = wl_surface_frame (out->surface);
      if (tx->frame_callback)
	wl_callback_add_listener (tx->frame_callback,
				  &pwayl_frame_callback_listener, tx->frame);
    }

  /* Swap damage tells the compositor what changed relative to the
     previous present of this surface: the accumulated frame damage.
     It is independent of the buffer-age repair region computed for the
     back-buffer blit (tx->use_damage_swap), so pass rects whenever a
     swap-with-damage entry point exists (GDK does the same); fall back
     to full damage for the first present of a surface or when the
     damage region overflowed.  */
  tx->swap_damage = tx->frame_damage;
  tx->use_swap_damage
    = ((out->display_info->skia.egl_swap_buffers_with_damage_ext
	|| out->display_info->skia.egl_swap_buffers_with_damage_khr)
       && out->surface_mapped
       && !out->present_needs_full_damage
       && !pwayl_damage_region_is_full (&tx->swap_damage)
       && tx->swap_damage.nrects > 0);
  if (!tx->use_swap_damage)
    pwayl_damage_region_set_full (&tx->swap_damage);
}

static void
pwayl_present_transaction_rollback (struct pwayl_present_transaction *tx)
{
  if (tx->frame_callback)
    {
      wl_callback_destroy (tx->frame_callback);
      tx->frame_callback = NULL;
    }
  if (tx->feedback)
    {
      pwayl_presentation_feedback_forget (tx->feedback, true);
      tx->feedback = NULL;
    }

  /* The back-buffer draw touched GL state behind Skia's back even
     though the swap failed; resync before Skia's next draw.  */
  pwayl_mark_skia_gl_state_dirty (tx->out);
}

static void
pwayl_present_transaction_commit (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  if (tx->frame_callback)
    {
      out->frame_callback = tx->frame_callback;
      out->frame_callback_since = monotonic_coarse_timespec ();
      tx->frame_callback = NULL;
    }

  tx->feedback = NULL;
  out->surface_mapped = true;
  out->surface_regions_dirty = false;
  /* This present published full buffer damage when the flag was set (see
     pwayl_present_transaction_prepare_commit), so the compositor's
     retained composite is fully refreshed; the per-frame damage chain is
     continuous again.  */
  out->present_needs_full_damage = false;
  pwayl_note_present_swap (out, &tx->swap_damage);
  pwayl_display_info_flush (out->display_info);

  /* We touched GL state behind Skia's back; resync lazily before its next
     draw instead of paying resetContext on cursor-only presents.  */
  pwayl_mark_skia_gl_state_dirty (out);
  pwayl_remember_presented_damage (out, &tx->frame_damage);
}

bool
pwayl_commit_surface_wait_for_configure (struct pwayl_frame_output *out)
{
  struct pwayl_display_info *dpyinfo;

  if (!out || !out->xdg_surface || !out->surface || !out->display_info)
    return false;

  dpyinfo = out->display_info;
  if (pwayl_display_failed_p (dpyinfo))
    return false;

  /* This can run from listener context (recursive dispatch), where C-g
     cannot interrupt it; a compositor that never configures must not
     wedge Emacs, so give up after a generous deadline.  */
  struct timespec deadline
    = timespec_add (monotonic_coarse_timespec (), make_timespec (5, 0));

  pwayl_commit_surface_elicit_configure (out);

  while (!out->configured)
    {
      if (wl_display_roundtrip (dpyinfo->display) < 0
	  || pwayl_display_failed_p (dpyinfo))
	{
	  return false;
	}
      /* A dismissed popup (xdg_popup.popup_done, e.g. a denied grab)
	 may never receive its initial configure; give up immediately
	 instead of spinning out the deadline with input blocked.  */
      if (out->popup_done
	  || (out->surface_role == PWAYL_SURFACE_ROLE_POPUP
	      && !out->xdg_popup))
	return false;
      if (!out->configured
	  && timespec_cmp (monotonic_coarse_timespec (), deadline) >= 0)
	return false;
    }

  return true;
}

/* Commit OUT's surface without a buffer to elicit the initial xdg configure,
   without blocking; the present path defers until ->configured is set.  */
void
pwayl_commit_surface_elicit_configure (struct pwayl_frame_output *out)
{
  if (!out || !out->xdg_surface || !out->surface || !out->display_info
      || pwayl_display_failed_p (out->display_info))
    return;
  out->configured = false;
  wl_surface_commit (out->surface);
}

static bool
pwayl_prepare_xdg_popup_for_present (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || out->surface_role != PWAYL_SURFACE_ROLE_POPUP
      || !out->xdg_surface || out->configured)
    return true;

  eassert (!out->surface_mapped);
  if (!out->xdg_popup)
    {
      if (!pwayl_create_xdg_popup (f, max (FRAME_PIXEL_WIDTH (f), 1),
				max (FRAME_PIXEL_HEIGHT (f), 1)))
	{
	  return false;
	}
    }

  return pwayl_commit_surface_wait_for_configure (out);
}

/* Flush Skia, blit the persistent framebuffer onto the window's back
   buffer, and post it to the compositor.  */
bool
pwayl_present_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_region frame_damage;
  struct pwayl_present_transaction tx;

  if (!out || !out->skia.egl_surface || !out->skia.surface)
    return false;

  if (!pwayl_prepare_xdg_popup_for_present (f))
    return false;

  /* Per xdg-shell, attaching a buffer before the initial configure of
     the current mapping is acked is a fatal protocol error.  An
     unmapped toplevel stays unconfigured until make-frame-visible's
     remap re-creates the role and elicits a fresh configure, so
     nothing may be presented in this state -- and nothing is lost, as
     the remap garbages the frame.  */
  if (out->xdg_surface && !out->configured)
    return false;

  if (!pwayl_render_make_current_and_size (f))
    return false;

  if (!pwayl_current_frame_damage (f, &frame_damage))
    {
      return true;
    }

  pwayl_present_transaction_init (&tx, f, &frame_damage);
  pwayl_present_transaction_draw_back_buffer (&tx);
  pwayl_present_transaction_prepare_commit (&tx);
  if (!pwayl_present_transaction_swap (&tx))
    {
      pwayl_present_transaction_rollback (&tx);
      return false;
    }

  pwayl_present_transaction_commit (&tx);
  return true;
}

static bool
pwayl_present_or_defer_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_region damage;
  bool blocked;

  if (!out)
    return false;

  /* A present is a display update; honor inhibit-redisplay.  */
  if (!NILP (Vinhibit_redisplay))
    {
      out->pending_present = true;
      return false;
    }

  /* Compositors may withhold frame callbacks indefinitely, e.g. for
     occluded surfaces.  Presenting must not wedge behind such a
     callback: once it has been pending for longer than a few output
     frames, stop waiting and present anyway.  */
  if (out->frame_callback)
    {
      struct timespec elapsed
	= timespec_sub (monotonic_coarse_timespec (),
			out->frame_callback_since);
      if (timespec_cmp (elapsed,
			make_timespec (0, (PWAYL_FRAME_CALLBACK_TIMEOUT_MS
					   * 1000000))) > 0)
	{
	  pwayl_destroy_frame_callback (out);
#ifdef PWAYL_SKIA_TEST_HOOKS
	  out->frame_callback_timeout_count++;
#endif
	}
    }

  blocked = buffer_flipping_blocked_p () || out->frame_callback;
  if ((blocked && pwayl_frame_damage_pending_p (out))
      || (buffer_flipping_blocked_p () && out->surface_regions_dirty))
    {
#ifdef PWAYL_SKIA_TEST_HOOKS
      if (out->frame_callback && !out->pending_present)
	out->frame_callback_deferred_count++;
#endif
      out->pending_present = true;
      return false;
    }

  if (!pwayl_current_frame_damage (f, &damage))
    {
      /* Region-only commits need neither a new buffer nor a frame callback.
	 Resizes and alpha changes wait for their pixels to be redrawn.  */
      if (out->surface_regions_dirty && out->surface_mapped
	  && FRAME_VISIBLE_P (f) && !FRAME_GARBAGED_P (f))
	{
	  wl_surface_commit (out->surface);
	  out->surface_regions_dirty = false;
	  pwayl_display_info_flush (out->display_info);
	}
      out->pending_present = false;
      return true;
    }

  pwayl_note_frame_present_queued (out, &damage);
  if (blocked)
    {
#ifdef PWAYL_SKIA_TEST_HOOKS
      if (out->frame_callback && !out->pending_present)
	out->frame_callback_deferred_count++;
#endif
      out->pending_present = true;
      return false;
    }

  if (pwayl_present_frame (f))
    {
      out->pending_present = false;
      return true;
    }

  out->pending_present = true;
  return false;
}

/* Present drawing performed inside a Wayland event listener
   (mouse-face highlight, tab/tool-bar press feedback, the rehighlight
   cursor switch).  The redisplay hooks only present redisplay's own
   drawing; listener drawing would otherwise sit in the render target
   until the next redisplay (pgtk gets this push for free from
   gtk_widget_queue_draw).  While buffer flipping is blocked a
   redisplay is in progress and its frame_up_to_date will present.  */
static void
pwayl_present_event_drawing (struct frame *f)
{
  struct pwayl_frame_output *out;

  if (!f || !FRAME_LIVE_P (f))
    return;

  out = FRAME_WL_OUTPUT (f);
  if (!out || !out->surface_mapped || buffer_flipping_blocked_p ())
    return;

  pwayl_sync_cursor_overlay (f);
  pwayl_present_or_defer_frame (f);
}

/* The fractional output scale of frame F (backs FRAME_SCALE_FACTOR).  */
double
pwayl_frame_scale_factor (struct frame *f)
{
  return FRAME_WL_OUTPUT (f)->scale;
}

/* ==========================================================================
   Wayland listeners
   ========================================================================= */

static void
xdg_wm_base_ping (void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
  xdg_wm_base_pong (wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
  .ping = xdg_wm_base_ping,
};

/* ==========================================================================
   Toplevel activation
   ========================================================================= */

static void
pwayl_activation_token_forget (struct pwayl_activation_token_record *record,
			    bool destroy_proxy)
{
  struct pwayl_display_info *dpyinfo = record->dpyinfo;

  if (dpyinfo)
    {
      struct pwayl_activation_token_record **link
	= &dpyinfo->activation_tokens;
      while (*link)
	{
	  if (*link == record)
	    {
	      *link = record->next;
	      break;
	    }
	  link = &(*link)->next;
	}
    }

  if (destroy_proxy && record->token)
    xdg_activation_token_v1_destroy (record->token);
  xfree (record);
}

static void
pwayl_activation_forget_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out ? out->display_info : NULL;

  if (!dpyinfo)
    return;

  for (struct pwayl_activation_token_record *record
	 = dpyinfo->activation_tokens;
       record; record = record->next)
    if (record->frame == f)
      record->frame = NULL;
}

static void
pwayl_activation_token_done (void *data,
			  struct xdg_activation_token_v1 *token,
			  const char *activation_token)
{
  struct pwayl_activation_token_record *record = data;
  struct pwayl_display_info *dpyinfo = record->dpyinfo;

  if (dpyinfo)
    {
      dpyinfo->activation_done_count++;

      if (dpyinfo->activation && record->frame)
	{
	  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (record->frame);

	/* The compositor-generated token is echoed back with an extra
	   surface object argument.  A maximal inbound token could exceed
	   the outbound request size, and truncating it would only make it
	   invalid.  */
	  enum { PWAYL_ACTIVATION_ACTIVATE_SURFACE_BYTES = 4 };
	  if (out && out->surface && activation_token
	      && strlen (activation_token)
	      <= pwayl_request_string_max_bytes
		   (PWAYL_ACTIVATION_ACTIVATE_SURFACE_BYTES))
	    {
	      xdg_activation_v1_activate (dpyinfo->activation,
					  activation_token, out->surface);
	      dpyinfo->activation_activate_count++;
	    }
	}
    }

  record->token = NULL;
  xdg_activation_token_v1_destroy (token);
  pwayl_activation_token_forget (record, false);
}

static const struct xdg_activation_token_v1_listener
pwayl_activation_token_listener =
  {
    .done = pwayl_activation_token_done,
  };

static void
pwayl_request_activation (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out ? out->display_info : NULL;
  struct pwayl_activation_token_record *record;

  if (!dpyinfo || !dpyinfo->activation || !out->surface)
    return;

  record = xzalloc (sizeof *record);
  record->dpyinfo = dpyinfo;
  record->frame = f;
  record->token = xdg_activation_v1_get_activation_token (dpyinfo->activation);
  if (!record->token)
    {
      xfree (record);
      return;
    }

  record->next = dpyinfo->activation_tokens;
  dpyinfo->activation_tokens = record;
  xdg_activation_token_v1_add_listener (record->token,
					&pwayl_activation_token_listener,
					record);
  if (dpyinfo->seat && dpyinfo->last_serial)
    xdg_activation_token_v1_set_serial (record->token,
					dpyinfo->last_serial,
					dpyinfo->seat);
  xdg_activation_token_v1_set_surface (record->token, out->surface);
  xdg_activation_token_v1_set_app_id (record->token, "Emacs");
  xdg_activation_token_v1_commit (record->token);
  dpyinfo->activation_request_count++;
  pwayl_display_info_flush (dpyinfo);
}

/* ==========================================================================
   Keyboard input (wl_seat / wl_keyboard / xkbcommon)
   ========================================================================= */

/* X keysym range predicates (xkb keysyms share the X values).  */
#define PWAYL_IsCursorKey(k)	(0xff50 <= (k) && (k) < 0xff60)
#define PWAYL_IsMiscFunctionKey(k)	(0xff60 <= (k) && (k) < 0xff6c)
#define PWAYL_IsKeypadKey(k)	(0xff80 <= (k) && (k) < 0xffbe)
#define PWAYL_IsFunctionKey(k)	(0xffbe <= (k) && (k) < 0xffe1)
/* Shift_L .. Hyper_R, plus Mode_switch / Num_Lock.  */
#define PWAYL_IsModifierKey(k)	((0xffe1 <= (k) && (k) <= 0xffee)	\
				 || (k) == 0xff7e || (k) == 0xff7f)

/* Find the frame whose Wayland surface is SURFACE, or NULL.  */
struct frame *
pwayl_surface_to_frame (struct pwayl_display_info *dpyinfo,
		     struct wl_surface *surface)
{
  Lisp_Object tail, frame;

  if (!surface)
    return NULL;

  /* pwayl_make_surface stashes the frame as the surface's user data, so a
     keyboard.enter that arrives before the frame reaches Vframe_list (the
     pre-roundtrip enter) still resolves.  */
  struct frame *f = wl_surface_get_user_data (surface);
  if (f && FRAME_WAYLAND_P (f) && FRAME_DISPLAY_INFO (f) == dpyinfo
      && FRAME_WL_SURFACE (f) == surface)
    return f;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *fr = XFRAME (frame);
      if (FRAME_WAYLAND_P (fr) && FRAME_DISPLAY_INFO (fr) == dpyinfo
	  && FRAME_WL_SURFACE (fr) == surface)
	return fr;
    }
  return NULL;
}

struct pwayl_monitor *
pwayl_monitor_for_output (struct pwayl_display_info *dpyinfo,
		       struct wl_output *output)
{
  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    if (monitor->output == output)
      return monitor;
  return NULL;
}

static void
pwayl_monitor_set_string (char **slot, const char *value)
{
  xfree (*slot);
  *slot = value ? xstrdup (value) : NULL;
}

static int
pwayl_monitor_x (struct pwayl_monitor *monitor)
{
  return monitor->logical_position_valid ? monitor->logical_x : monitor->x;
}

static int
pwayl_monitor_y (struct pwayl_monitor *monitor)
{
  return monitor->logical_position_valid ? monitor->logical_y : monitor->y;
}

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

static void pwayl_update_screen_geometry (struct pwayl_display_info *dpyinfo);

static void
pwayl_xdg_output_logical_position (void *data,
				struct zxdg_output_v1 *xdg_output,
				int32_t x, int32_t y)
{
  struct pwayl_monitor *monitor = data;

  monitor->logical_x = x;
  monitor->logical_y = y;
  monitor->logical_position_valid = true;
}

static void
pwayl_xdg_output_logical_size (void *data,
			    struct zxdg_output_v1 *xdg_output,
			    int32_t width, int32_t height)
{
  struct pwayl_monitor *monitor = data;

  monitor->logical_width = width;
  monitor->logical_height = height;
  monitor->logical_size_valid = width > 0 && height > 0;
}

static void
pwayl_xdg_output_done (void *data, struct zxdg_output_v1 *xdg_output)
{
  struct pwayl_monitor *monitor = data;

  monitor->xdg_done = true;
  /* xdg-output v1/v2 use this event as the atomic update boundary.
     Version 3 deprecates it in favor of wl_output.done.  */
  pwayl_update_screen_geometry (monitor->display_info);
}

static void
pwayl_xdg_output_name (void *data, struct zxdg_output_v1 *xdg_output,
		    const char *name)
{
  struct pwayl_monitor *monitor = data;

  pwayl_monitor_set_string (&monitor->xdg_name, name);
}

static void
pwayl_xdg_output_description (void *data, struct zxdg_output_v1 *xdg_output,
			   const char *description)
{
  struct pwayl_monitor *monitor = data;

  pwayl_monitor_set_string (&monitor->xdg_description, description);
}

static const struct zxdg_output_v1_listener pwayl_xdg_output_listener =
  {
    .logical_position = pwayl_xdg_output_logical_position,
    .logical_size = pwayl_xdg_output_logical_size,
    .done = pwayl_xdg_output_done,
    .name = pwayl_xdg_output_name,
    .description = pwayl_xdg_output_description,
  };

static void
pwayl_create_monitor_xdg_output (struct pwayl_monitor *monitor)
{
  struct pwayl_display_info *dpyinfo;

  if (!monitor || monitor->xdg_output || !monitor->output)
    return;

  dpyinfo = monitor->display_info;
  if (!dpyinfo->xdg_output_manager)
    return;

  monitor->xdg_output
    = zxdg_output_manager_v1_get_xdg_output (dpyinfo->xdg_output_manager,
					     monitor->output);
  zxdg_output_v1_add_listener (monitor->xdg_output,
			       &pwayl_xdg_output_listener, monitor);
}

static void
pwayl_update_screen_geometry (struct pwayl_display_info *dpyinfo)
{
  bool have = false;
  int min_x = 0, min_y = 0, max_x = 0, max_y = 0;

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      int x = pwayl_monitor_x (monitor);
      int y = pwayl_monitor_y (monitor);
      int width = pwayl_monitor_width (monitor);
      int height = pwayl_monitor_height (monitor);

      if (width <= 0 || height <= 0)
	continue;

      if (!have)
	{
	  min_x = x;
	  min_y = y;
	  max_x = x + width;
	  max_y = y + height;
	  have = true;
	}
      else
	{
	  min_x = min (min_x, x);
	  min_y = min (min_y, y);
	  max_x = max (max_x, x + width);
	  max_y = max (max_y, y + height);
	}
    }

  if (have)
    {
      dpyinfo->screen_width = max_x - min_x;
      dpyinfo->screen_height = max_y - min_y;
    }
  else
    {
      dpyinfo->screen_width = 1920;
      dpyinfo->screen_height = 1080;
    }
}

static void
pwayl_apply_monitor_scale (struct pwayl_monitor *monitor)
{
  Lisp_Object tail, frame;

  if (!monitor || monitor->scale <= 0)
    return;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *f = XFRAME (frame);

      if (!FRAME_WAYLAND_P (f) || !FRAME_LIVE_P (f)
	  || FRAME_DISPLAY_INFO (f) != monitor->display_info
	  || !FRAME_WL_OUTPUT (f)
	  || FRAME_WL_OUTPUT (f)->monitor != monitor
	  || FRAME_WL_OUTPUT (f)->fractional_scale
	  || FRAME_WL_OUTPUT (f)->scale == monitor->scale)
	continue;

      FRAME_WL_OUTPUT (f)->scale = monitor->scale;
      if (FRAME_WL_OUTPUT (f)->skia.render_fbo)
	pwayl_apply_scale_to_current_size (f);
    }
}

static void
pwayl_destroy_monitor (struct pwayl_monitor *monitor)
{
  if (!monitor)
    return;

  if (monitor->xdg_output)
    zxdg_output_v1_destroy (monitor->xdg_output);
  if (monitor->output)
    {
      if (wl_output_get_version (monitor->output)
	  >= WL_OUTPUT_RELEASE_SINCE_VERSION)
	wl_output_release (monitor->output);
      else
	wl_output_destroy (monitor->output);
    }
  xfree (monitor->make);
  xfree (monitor->model);
  xfree (monitor->name);
  xfree (monitor->description);
  xfree (monitor->xdg_name);
  xfree (monitor->xdg_description);
  xfree (monitor);
}

static void
pwayl_forget_monitor (struct pwayl_display_info *dpyinfo, uint32_t name)
{
  struct pwayl_monitor **link = &dpyinfo->monitors;

  while (*link)
    {
      struct pwayl_monitor *monitor = *link;

      if (monitor->registry_name == name)
	{
	  Lisp_Object tail, frame;

	  *link = monitor->next;
	  dpyinfo->n_monitors--;
	  FOR_EACH_FRAME (tail, frame)
	    {
	      struct frame *f = XFRAME (frame);
	      if (FRAME_WAYLAND_P (f) && FRAME_WL_OUTPUT (f)
		  && FRAME_WL_OUTPUT (f)->monitor == monitor)
		FRAME_WL_OUTPUT (f)->monitor = NULL;
	    }
	  pwayl_destroy_monitor (monitor);
	  pwayl_update_screen_geometry (dpyinfo);
	  return;
	}
      link = &monitor->next;
    }
}

static void
pwayl_output_geometry (void *data, struct wl_output *output, int32_t x,
		    int32_t y, int32_t physical_width, int32_t physical_height,
		    int32_t subpixel, const char *make, const char *model,
		    int32_t transform)
{
  struct pwayl_monitor *monitor = data;
  bool pixel_geometry_changed;

  pixel_geometry_changed = (monitor->subpixel != subpixel
			    || monitor->transform != transform);
  monitor->x = x;
  monitor->y = y;
  monitor->mm_width = physical_width;
  monitor->mm_height = physical_height;
  monitor->subpixel = subpixel;
  monitor->transform = transform;
  pwayl_monitor_set_string (&monitor->make, make);
  pwayl_monitor_set_string (&monitor->model, model);
  pwayl_update_screen_geometry (monitor->display_info);
  if (pixel_geometry_changed)
    {
      Lisp_Object tail, frame;

      FOR_EACH_FRAME (tail, frame)
	{
	  struct frame *f = XFRAME (frame);
	  struct pwayl_frame_output *out;

	  if (!FRAME_WAYLAND_P (f) || !FRAME_LIVE_P (f)
	      || FRAME_DISPLAY_INFO (f) != monitor->display_info)
	    continue;

	  out = FRAME_WL_OUTPUT (f);
	  if (out && out->monitor == monitor && out->skia.render_fbo)
	    pwayl_recreate_skia_surface_for_render_target (out);
	}
    }
}

static void
wl_output_mode (void *data, struct wl_output *output, uint32_t flags,
		int32_t width, int32_t height, int32_t refresh)
{
  struct pwayl_monitor *monitor = data;

  if (!(flags & WL_OUTPUT_MODE_CURRENT))
    return;

  monitor->width = width;
  monitor->height = height;
  monitor->refresh = refresh;
  pwayl_update_screen_geometry (monitor->display_info);
}

static void
pwayl_output_done (void *data, struct wl_output *output)
{
  struct pwayl_monitor *monitor = data;

  monitor->done = true;
  pwayl_update_screen_geometry (monitor->display_info);
}

static void
pwayl_output_scale (void *data, struct wl_output *output, int32_t factor)
{
  struct pwayl_monitor *monitor = data;

  monitor->scale = max (factor, 1);
  pwayl_apply_monitor_scale (monitor);
}

static void
pwayl_output_name (void *data, struct wl_output *output, const char *name)
{
  struct pwayl_monitor *monitor = data;

  pwayl_monitor_set_string (&monitor->name, name);
}

static void
pwayl_output_description (void *data, struct wl_output *output,
		       const char *description)
{
  struct pwayl_monitor *monitor = data;

  pwayl_monitor_set_string (&monitor->description, description);
}

static const struct wl_output_listener wl_output_listener =
  {
    .geometry = pwayl_output_geometry,
    .mode = wl_output_mode,
    .done = pwayl_output_done,
    .scale = pwayl_output_scale,
    .name = pwayl_output_name,
    .description = pwayl_output_description,
  };

/* Translate the active xkb modifier state to Emacs modifier bits.  */
static int
pwayl_keyboard_modifiers (struct pwayl_display_info *dpyinfo)
{
  struct xkb_state *st = dpyinfo->xkb_state;
  int mods = 0;

  if (!st)
    return 0;
  if (xkb_state_mod_name_is_active (st, XKB_MOD_NAME_CTRL,
				    XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= ctrl_modifier;
  if (xkb_state_mod_name_is_active (st, XKB_MOD_NAME_ALT,
				    XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= meta_modifier;
  if (xkb_state_mod_name_is_active (st, XKB_MOD_NAME_SHIFT,
				    XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= shift_modifier;
  if (xkb_state_mod_name_is_active (st, XKB_MOD_NAME_LOGO,
				    XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= super_modifier;
  return mods;
}

/* Stop synthesizing repeats for the currently held key.  */
static void
pwayl_disarm_repeat (struct pwayl_display_info *dpyinfo)
{
  dpyinfo->repeat_key = 0;
  if (dpyinfo->repeat_timer_fd >= 0)
    {
      struct itimerspec its = { 0 };
      timerfd_settime (dpyinfo->repeat_timer_fd, 0, &its, NULL);
    }
}

/* Begin synthesizing repeats for evdev KEY: the timerfd fires once after the
   compositor's delay, then every 1/rate seconds.  */
static void
pwayl_arm_repeat (struct pwayl_display_info *dpyinfo, uint32_t key)
{
  if (dpyinfo->repeat_timer_fd < 0 || dpyinfo->repeat_rate <= 0)
    return;

  /* timerfd_settime below resets the expiration count, so expirations
     left over from a previous key need no drain read.  */
  dpyinfo->repeat_key = key;

  long period_ns = 1000000000L / dpyinfo->repeat_rate;
  long delay_ms = dpyinfo->repeat_delay > 0 ? dpyinfo->repeat_delay : 1;
  struct itimerspec its;
  its.it_value.tv_sec = delay_ms / 1000;
  its.it_value.tv_nsec = (delay_ms % 1000) * 1000000L;
  its.it_interval.tv_sec = period_ns / 1000000000L;
  its.it_interval.tv_nsec = period_ns % 1000000000L;
  timerfd_settime (dpyinfo->repeat_timer_fd, 0, &its, NULL);
}

/* Build the xkb-compose table (locale compose sequences, notably dead
   keys) and its per-seat state.  Wayland delivers dead keysyms raw;
   without client-side composition they would produce no input at all
   whenever no compositor IME is active (the Qt/foot/winit model).  A
   failed table load (unusual locale) is recorded and not retried.  */
static void
pwayl_ensure_compose_state (struct pwayl_display_info *dpyinfo)
{
  const char *locale;

  if (dpyinfo->xkb_compose_state || dpyinfo->xkb_compose_unavailable
      || !dpyinfo->xkb_context)
    return;

  locale = getenv ("LC_ALL");
  if (!locale || !*locale)
    locale = getenv ("LC_CTYPE");
  if (!locale || !*locale)
    locale = getenv ("LANG");
  if (!locale || !*locale)
    locale = "C";

  dpyinfo->xkb_compose_table
    = xkb_compose_table_new_from_locale (dpyinfo->xkb_context, locale,
					 XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (dpyinfo->xkb_compose_table)
    dpyinfo->xkb_compose_state
      = xkb_compose_state_new (dpyinfo->xkb_compose_table,
			       XKB_COMPOSE_STATE_NO_FLAGS);

  if (!dpyinfo->xkb_compose_state)
    {
      if (dpyinfo->xkb_compose_table)
	{
	  xkb_compose_table_unref (dpyinfo->xkb_compose_table);
	  dpyinfo->xkb_compose_table = NULL;
	}
      dpyinfo->xkb_compose_unavailable = true;
    }
}

static void
pwayl_keyboard_keymap (void *data, struct wl_keyboard *kbd, uint32_t format,
		    int32_t fd, uint32_t size)
{
  struct pwayl_display_info *dpyinfo = data;
  char *map;

  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1)
    {
      close (fd);
      return;
    }

  /* A NULL xkb_context would crash in xkb_keymap_new_from_string; guard
     defensively, mirroring pwayl_ensure_compose_state.  */
  if (!dpyinfo->xkb_context)
    {
      close (fd);
      return;
    }

  map = mmap (NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close (fd);
  if (map == MAP_FAILED)
    return;

  struct xkb_keymap *keymap
    = xkb_keymap_new_from_string (dpyinfo->xkb_context, map,
				  XKB_KEYMAP_FORMAT_TEXT_V1,
				  XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap (map, size);
  if (!keymap)
    return;

  struct xkb_state *state = xkb_state_new (keymap);
  if (!state)
    {
      xkb_keymap_unref (keymap);
      return;
    }

  if (dpyinfo->xkb_state)
    xkb_state_unref (dpyinfo->xkb_state);
  if (dpyinfo->xkb_keymap)
    xkb_keymap_unref (dpyinfo->xkb_keymap);
  dpyinfo->xkb_keymap = keymap;
  dpyinfo->xkb_state = state;

  /* A half-typed sequence cannot continue across a keymap change.  */
  pwayl_ensure_compose_state (dpyinfo);
  if (dpyinfo->xkb_compose_state)
    xkb_compose_state_reset (dpyinfo->xkb_compose_state);
}

static struct frame *
pwayl_effective_focus_frame (struct frame *f)
{
  /* A no-accept-focus frame redirects focus to its parent; cascading
     submenus nest several such frames, so walk up until one accepts
     focus.  Stopping after a single hop lands focus on an intermediate
     menu level, whose focus-in reads as a `switch-frame' that dismisses
     the menu.  */
  while (f && FRAME_LIVE_P (f) && FRAME_NO_ACCEPT_FOCUS (f))
    f = FRAME_PARENT_FRAME (f);

  return f && FRAME_LIVE_P (f) ? f : NULL;
}

/* Set the xkb modifier and layout state from the compositor's masks.  */
static void
pwayl_keyboard_set_modifiers (struct pwayl_display_info *dpyinfo,
			      uint32_t depressed, uint32_t latched,
			      uint32_t locked, uint32_t group)
{
  if (dpyinfo->xkb_state)
    xkb_state_update_mask (dpyinfo->xkb_state, depressed, latched, locked,
			   0, 0, group);
}

/* Forget what the keyboard was in the middle of: key repeat, a pending
   compose sequence and held modifiers.  wl_keyboard.leave resets the
   keyboard state to its defaults and the releases of keys held at that
   point are never delivered, so pointer events on whichever frame has
   pointer focus would otherwise keep carrying the modifiers.  */
static void
pwayl_keyboard_reset_state (struct pwayl_display_info *dpyinfo)
{
  pwayl_disarm_repeat (dpyinfo);
  if (dpyinfo->xkb_compose_state)
    xkb_compose_state_reset (dpyinfo->xkb_compose_state);
  pwayl_keyboard_set_modifiers (dpyinfo, 0, 0, 0, 0);
}

/* Unconditionally drop keyboard focus state: forget repeat, compose
   and held modifiers, send FOCUS_OUT for the focused frame, and
   defocus the text input.  Used by wl_keyboard.leave, keyboard
   capability loss, and seat teardown;
   no surface comparison is done because the compositor is
   authoritative when it says keyboard focus is gone (GTK model), and
   no-accept-focus redirection can make a stored focus disagree with
   the leave's surface argument.  */
static void
pwayl_keyboard_clear_focus (struct pwayl_display_info *dpyinfo)
{
  struct frame *focus = dpyinfo->kbd_focus;

  pwayl_keyboard_reset_state (dpyinfo);

  if (focus)
    {
      union buffered_input_event inev;
      EVENT_INIT (inev.ie);
      inev.ie.kind = FOCUS_OUT_EVENT;
      XSETFRAME (inev.ie.frame_or_window, focus);
      pwayl_evq_enqueue (&inev);

      /* Clear any displayed help echo (the pgtk focus-loss model).  */
      if (any_help_event_p)
	{
	  help_echo_string = Qnil;
	  pwayl_enqueue_help_event (Qnil, focus, Qnil, Qnil, 0);
	}
    }

  pwayl_text_input_focus_out (dpyinfo, dpyinfo->text_input_focus_surface,
			      dpyinfo->text_input_focus);
  dpyinfo->kbd_focus_surface = NULL;
  dpyinfo->kbd_focus = NULL;
  if (focus)
    {
      if (dpyinfo->focus_frame == focus)
	dpyinfo->focus_frame = NULL;
      if (dpyinfo->x_focus_frame == focus)
	dpyinfo->x_focus_frame = NULL;
      pwayl_frame_rehighlight (focus);
    }
}

static void
pwayl_keyboard_enter (void *data, struct wl_keyboard *kbd, uint32_t serial,
		   struct wl_surface *surface, struct wl_array *keys)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);
  struct frame *focus = pwayl_effective_focus_frame (f);

  /* xdg-activation tokens are validated by compositors against the seat's
     keyboard-enter serial.  Seed LAST_SERIAL here so a programmatic
     `x-focus-frame' immediately after mapping can still request activation
     before the user has typed a key.  */
  dpyinfo->last_serial = serial;
  dpyinfo->kbd_focus_surface = focus ? f : NULL;
  dpyinfo->kbd_focus = focus;
  dpyinfo->focus_frame = focus;
  dpyinfo->x_focus_frame = focus;
  /* Keyboard focus implies the toplevel is not minimized any more.  */
  if (f && FRAME_WL_OUTPUT (f))
    FRAME_WL_OUTPUT (f)->minimize_requested = false;
  if (f && FRAME_ICONIFIED_P (f))
    {
      union buffered_input_event inev;

      SET_FRAME_VISIBLE (f, 1);
      SET_FRAME_ICONIFIED (f, false);
      EVENT_INIT (inev.ie);
      inev.ie.kind = DEICONIFY_EVENT;
      XSETFRAME (inev.ie.frame_or_window, f);
      pwayl_evq_enqueue (&inev);
    }
  if (focus)
    pwayl_frame_rehighlight (focus);
  if (focus)
    {
      union buffered_input_event inev;
      EVENT_INIT (inev.ie);
      inev.ie.kind = FOCUS_IN_EVENT;
      XSETFRAME (inev.ie.frame_or_window, focus);
      pwayl_evq_enqueue (&inev);
    }
}

static void
pwayl_keyboard_leave (void *data, struct wl_keyboard *kbd, uint32_t serial,
		   struct wl_surface *surface)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_keyboard_clear_focus (dpyinfo);
}

/* Build and enqueue an Emacs key event for the evdev KEY on frame F,
   stamping it with TIME.  Returns true if a real key event was enqueued
   (false for NoSymbol or a bare modifier).  Shared by the key handler and
   the auto-repeat path.  */
static bool
pwayl_send_key_event (struct pwayl_display_info *dpyinfo, struct frame *f,
		   uint32_t key, uint32_t time)
{
  union buffered_input_event inev;
  /* Wayland/evdev keycodes are offset by 8 from xkb keycodes.  */
  xkb_keysym_t keysym
    = xkb_state_key_get_one_sym (dpyinfo->xkb_state, key + 8);
  uint32_t composed_uc = 0;
  bool composed = false;

  if (keysym == XKB_KEY_NoSymbol || PWAYL_IsModifierKey (keysym))
    return false;

  /* Client-side dead-key/Compose handling.  A keysym inside a compose
     sequence is swallowed; the final one is replaced by the sequence's
     result.  Keysyms outside any sequence fall through unchanged.  */
  if (dpyinfo->xkb_compose_state
      && (xkb_compose_state_feed (dpyinfo->xkb_compose_state, keysym)
	  == XKB_COMPOSE_FEED_ACCEPTED))
    switch (xkb_compose_state_get_status (dpyinfo->xkb_compose_state))
      {
      case XKB_COMPOSE_COMPOSING:
	return false;
      case XKB_COMPOSE_CANCELLED:
	xkb_compose_state_reset (dpyinfo->xkb_compose_state);
	return false;
      case XKB_COMPOSE_COMPOSED:
	{
	  xkb_keysym_t sym
	    = xkb_compose_state_get_one_sym (dpyinfo->xkb_compose_state);

	  if (sym != XKB_KEY_NoSymbol)
	    composed_uc = xkb_keysym_to_utf32 (sym);
	  xkb_compose_state_reset (dpyinfo->xkb_compose_state);
	  if (!composed_uc)
	    return false;
	  composed = true;
	}
	break;
      case XKB_COMPOSE_NOTHING:
	break;
      }

  EVENT_INIT (inev.ie);
  inev.ie.kind = NO_EVENT;
  inev.ie.arg = Qnil;
  XSETFRAME (inev.ie.frame_or_window, f);
  inev.ie.modifiers = pwayl_keyboard_modifiers (dpyinfo);
  inev.ie.timestamp = time;

  if (composed)
    {
      inev.ie.kind = (composed_uc < 128
		      ? ASCII_KEYSTROKE_EVENT
		      : MULTIBYTE_CHAR_KEYSTROKE_EVENT);
      inev.ie.code = composed_uc;
    }
  else if (keysym >= 32 && keysym < 128)
    {
      /* Plain ASCII; make_lispy_event folds in ctrl/meta.  */
      inev.ie.kind = ASCII_KEYSTROKE_EVENT;
      inev.ie.code = keysym;
    }
  else if (keysym >= 0x01000000 && keysym <= 0x0110ffff)
    {
      /* Keysyms that directly encode a Unicode code point.  */
      inev.ie.kind = (keysym < 0x01000080
		      ? ASCII_KEYSTROKE_EVENT
		      : MULTIBYTE_CHAR_KEYSTROKE_EVENT);
      inev.ie.code = keysym & 0xffffff;
    }
  else if ((keysym >= 0xff08 && keysym <= 0xff1b) /* BackSpace .. Escape */
	   || keysym == 0xffff			  /* Delete */
	   || PWAYL_IsCursorKey (keysym)
	   || PWAYL_IsMiscFunctionKey (keysym)
	   || PWAYL_IsKeypadKey (keysym)
	   || PWAYL_IsFunctionKey (keysym)
	   /* Dead keysyms not consumed by compose become bindable
	      <dead-acute> etc. function keys (iso_lispy_function_keys),
	      matching xterm/pgtk.  */
	   || (keysym >= 0xfe50 && keysym <= 0xfe93)
	   || (keysym & (1 << 28)))		  /* vendor-specific */
    {
      /* make_lispy_event maps the keysym to a symbol (e.g. <left>).  */
      inev.ie.kind = NON_ASCII_KEYSTROKE_EVENT;
      inev.ie.code = keysym;
    }
  else
    {
      /* Fall back to the character the key produces (keysym-to-Unicode
	 mapping; dead-key composition was handled above).  */
      uint32_t uc = xkb_state_key_get_utf32 (dpyinfo->xkb_state, key + 8);
      if (uc)
	{
	  inev.ie.kind = (uc < 128
			  ? ASCII_KEYSTROKE_EVENT
			  : MULTIBYTE_CHAR_KEYSTROKE_EVENT);
	  inev.ie.code = uc;
	}
    }

  if (inev.ie.kind != NO_EVENT)
    {
      pwayl_evq_enqueue (&inev);
      return true;
    }
  return false;
}

/* Drain the auto-repeat timerfd and re-send the held key once per expiration
   the kernel counted (capped to avoid a burst after a stall).  Called from
   pwayl_read_socket whenever the connection or the timerfd wakes us.  */
static void
pwayl_check_key_repeat (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->repeat_timer_fd < 0 || dpyinfo->repeat_key == 0)
    return;

  uint64_t expirations = 0;
  ssize_t n = read (dpyinfo->repeat_timer_fd, &expirations,
		    sizeof expirations);
  if (n != (ssize_t) sizeof expirations || expirations == 0)
    return;

  struct frame *f = dpyinfo->kbd_focus;
  if (!f)
    {
      pwayl_disarm_repeat (dpyinfo);
      return;
    }

  if (expirations > 32)
    expirations = 32;
  /* Advance the synthesized timestamp by the repeat interval per event
     so repeats do not all carry the original press time.  LAST_USER_TIME
     is left alone: repeats are not fresh user interaction.  */
  uint32_t interval = (dpyinfo->repeat_rate > 0
		       ? max (1, 1000 / dpyinfo->repeat_rate) : 1);
  for (uint64_t i = 0; i < expirations; i++)
    {
      dpyinfo->repeat_time += interval;
      pwayl_send_key_event (dpyinfo, f, dpyinfo->repeat_key,
			    dpyinfo->repeat_time);
    }
}

static void
pwayl_keyboard_key (void *data, struct wl_keyboard *kbd, uint32_t serial,
		 uint32_t time, uint32_t key, uint32_t key_state)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = dpyinfo->kbd_focus;

  dpyinfo->last_serial = serial;
  if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED)
    dpyinfo->last_implicit_grab_serial = serial;

  if (!f || !dpyinfo->xkb_state)
    return;

  dpyinfo->last_user_time = time;

  if (key_state != WL_KEYBOARD_KEY_STATE_PRESSED)
    {
      /* Wayland sends one release; stop repeating if it was the held key.  */
      if (dpyinfo->repeat_key == key)
	pwayl_disarm_repeat (dpyinfo);
      return;
    }

  bool sent = pwayl_send_key_event (dpyinfo, f, key, time);

  if (dpyinfo->repeat_rate > 0 && dpyinfo->xkb_keymap
      && xkb_keymap_key_repeats (dpyinfo->xkb_keymap, key + 8))
    {
      dpyinfo->repeat_time = time;
      pwayl_arm_repeat (dpyinfo, key);
    }
  else if (sent)
    /* A non-repeating key that produced input cancels any active repeat; a
       bare modifier (sent == false) leaves it running.  */
    pwayl_disarm_repeat (dpyinfo);
}

static void
pwayl_keyboard_modifiers_cb (void *data, struct wl_keyboard *kbd,
			  uint32_t serial, uint32_t mods_depressed,
			  uint32_t mods_latched, uint32_t mods_locked,
			  uint32_t group)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_keyboard_set_modifiers (dpyinfo, mods_depressed, mods_latched,
				mods_locked, group);
}

static void
pwayl_keyboard_repeat_info (void *data, struct wl_keyboard *kbd, int32_t rate,
			 int32_t delay)
{
  struct pwayl_display_info *dpyinfo = data;

  /* RATE is repeats per second (0 disables repeat); DELAY is the ms before
     the first repeat.  Applied when the next key is pressed.  */
  dpyinfo->repeat_rate = rate;
  dpyinfo->repeat_delay = delay;
  if (rate <= 0)
    pwayl_disarm_repeat (dpyinfo);
}

static const struct wl_keyboard_listener wl_keyboard_listener = {
  .keymap = pwayl_keyboard_keymap,
  .enter = pwayl_keyboard_enter,
  .leave = pwayl_keyboard_leave,
  .key = pwayl_keyboard_key,
  .modifiers = pwayl_keyboard_modifiers_cb,
  .repeat_info = pwayl_keyboard_repeat_info,
};

/* ==========================================================================
   Pointer input (wl_pointer)
   ========================================================================= */

/* (Re)load the cursor theme at cursor_theme_size * SCALE device pixels
   (the GTK model: XCURSOR_SIZE stays a logical size, the theme is
   reloaded per integer output scale).  Cached wl_cursor lookups are
   invalidated via the generation counter; the previous theme's buffer
   is immediately replaced on the cursor surface by the caller.  On
   load failure the previous theme is kept.  */
static void
pwayl_ensure_cursor_theme (struct pwayl_display_info *dpyinfo, int scale)
{
  struct wl_cursor_theme *theme;

  if (!dpyinfo->shm || dpyinfo->cursor_theme_scale == scale)
    return;

  theme = wl_cursor_theme_load (dpyinfo->cursor_theme_name,
				dpyinfo->cursor_theme_size * scale,
				dpyinfo->shm);
  if (!theme)
    {
      /* With no theme at all there is nothing to retry against; record
	 the scale so this runs once per scale, not per cursor set
	 (this sits ahead of the dedup check in pwayl_set_cursor).  A
	 failed rescale keeps the old theme and its recorded scale.  */
      if (!dpyinfo->cursor_theme)
	dpyinfo->cursor_theme_scale = scale;
      return;
    }

  if (dpyinfo->cursor_theme)
    wl_cursor_theme_destroy (dpyinfo->cursor_theme);
  dpyinfo->cursor_theme = theme;
  dpyinfo->cursor_theme_scale = scale;
  dpyinfo->cursor_theme_generation++;
  dpyinfo->cursor_default = wl_cursor_theme_get_cursor (theme, "left_ptr");
  if (!dpyinfo->cursor_default)
    dpyinfo->cursor_default = wl_cursor_theme_get_cursor (theme, "default");
  /* The old theme's buffers are gone; force a re-send.  */
  dpyinfo->applied_cursor_valid = false;
}

/* Load the default "left_ptr" cursor once a pointer and wl_shm exist.  On
   failure (no theme) cursor_default stays NULL and pwayl_set_cursor is a
   no-op, falling back to whatever cursor the compositor provides.  */
static void
pwayl_init_cursor (struct pwayl_display_info *dpyinfo)
{
  const char *env;

  if (dpyinfo->cursor_surface || !dpyinfo->shm)
    return;

  /* XCURSOR_SIZE/XCURSOR_THEME take precedence over the built-in
     defaults (conventional Wayland client behavior; libwayland-cursor
     itself ignores both).  */
  dpyinfo->cursor_theme_size = 24;
  if ((env = getenv ("XCURSOR_SIZE")) && atoi (env) > 0)
    dpyinfo->cursor_theme_size = atoi (env);
  if ((env = getenv ("XCURSOR_THEME")) && *env)
    dpyinfo->cursor_theme_name = xstrdup (env);

  pwayl_ensure_cursor_theme (dpyinfo, 1);
  dpyinfo->cursor_surface = wl_compositor_create_surface (dpyinfo->compositor);
}

static Emacs_Cursor
pwayl_make_cursor (struct pwayl_display_info *dpyinfo,
		   const char *const *names)
{
  struct pwayl_emacs_cursor *cursor = xzalloc (sizeof *cursor);

  pwayl_init_cursor (dpyinfo);
  cursor->name = names[0];
  cursor->generation = dpyinfo->cursor_theme_generation;

  if (dpyinfo->cursor_theme)
    for (int i = 0; names[i]; i++)
      {
	cursor->cursor
	  = wl_cursor_theme_get_cursor (dpyinfo->cursor_theme, names[i]);
	if (cursor->cursor && cursor->cursor->image_count > 0)
	  {
	    cursor->name = names[i];
	    break;
	  }
      }

  return cursor;
}

#define PWAYL_CURSOR_NAMES(...) ((const char *[]) { __VA_ARGS__, NULL })

void
pwayl_initialize_frame_cursors (struct frame *f)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  out->text_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("xterm", "text"));
  out->nontext_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("left_ptr", "default"));
  out->modeline_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("left_ptr", "default"));
  out->hand_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("hand2", "pointer", "hand1"));
  out->hourglass_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("watch", "wait", "progress"));
  out->horizontal_drag_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("sb_h_double_arrow",
						"ew-resize", "col-resize"));
  out->vertical_drag_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("sb_v_double_arrow",
						"ns-resize", "row-resize"));
  out->left_edge_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("left_side", "w-resize",
						"ew-resize"));
  out->right_edge_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("right_side", "e-resize",
						"ew-resize"));
  out->top_edge_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("top_side", "n-resize",
						"ns-resize"));
  out->bottom_edge_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("bottom_side", "s-resize",
					     "ns-resize"));
  out->top_left_corner_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("top_left_corner",
						"nw-resize", "nwse-resize"));
  out->top_right_corner_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("top_right_corner",
						"ne-resize", "nesw-resize"));
  out->bottom_right_corner_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("bottom_right_corner",
						"se-resize", "nwse-resize"));
  out->bottom_left_corner_cursor
    = pwayl_make_cursor (dpyinfo, PWAYL_CURSOR_NAMES ("bottom_left_corner",
						"sw-resize", "nesw-resize"));

  out->current_cursor = out->nontext_cursor;
}

static void
pwayl_free_cursor (Emacs_Cursor cursor)
{
  xfree (cursor);
}

static void
pwayl_free_frame_cursors (struct pwayl_frame_output *out)
{
  if (!out)
    return;

  pwayl_free_cursor (out->text_cursor);
  pwayl_free_cursor (out->nontext_cursor);
  pwayl_free_cursor (out->modeline_cursor);
  pwayl_free_cursor (out->hand_cursor);
  pwayl_free_cursor (out->hourglass_cursor);
  pwayl_free_cursor (out->horizontal_drag_cursor);
  pwayl_free_cursor (out->vertical_drag_cursor);
  pwayl_free_cursor (out->left_edge_cursor);
  pwayl_free_cursor (out->top_left_corner_cursor);
  pwayl_free_cursor (out->top_edge_cursor);
  pwayl_free_cursor (out->top_right_corner_cursor);
  pwayl_free_cursor (out->right_edge_cursor);
  pwayl_free_cursor (out->bottom_right_corner_cursor);
  pwayl_free_cursor (out->bottom_edge_cursor);
  pwayl_free_cursor (out->bottom_left_corner_cursor);
}

static struct wl_cursor *
wl_cursor_image (struct pwayl_display_info *dpyinfo, Emacs_Cursor cursor)
{
  if (cursor && dpyinfo->cursor_theme
      && cursor->generation != dpyinfo->cursor_theme_generation)
    {
      /* The theme was reloaded at another scale; the cached wl_cursor
	 belongs to the destroyed theme.  Re-resolve by name (only the
	 size changes across reloads, so the name still matches).  */
      cursor->cursor
	= wl_cursor_theme_get_cursor (dpyinfo->cursor_theme, cursor->name);
      cursor->generation = dpyinfo->cursor_theme_generation;
    }
  if (cursor && cursor->cursor && cursor->cursor->image_count > 0)
    return cursor->cursor;
  return dpyinfo->cursor_default;
}

/* Integer scale for the cursor surface: the ceiling of the pointer
   focus's output scale (wl_surface.set_buffer_scale only takes
   integers, and is a v3 request).  */
static int
pwayl_cursor_scale (struct pwayl_display_info *dpyinfo)
{
  /* During a drag no surface has pointer focus; the frame the drag
     started on is still the pointer's output.  */
  struct frame *f = (dpyinfo->pointer_focus ? dpyinfo->pointer_focus
		     : dpyinfo->last_mouse_frame);
  double scale = 1.0;

  if (dpyinfo->cursor_surface
      && (wl_surface_get_version (dpyinfo->cursor_surface)
	  < WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION))
    return 1;
  if (f && FRAME_LIVE_P (f) && FRAME_WL_OUTPUT (f))
    scale = FRAME_WL_OUTPUT (f)->scale;
  if (!(scale > 1.0))
    return 1;
  return min ((int) ceil (scale), 8);
}

/* Point the pointer at CURSOR.  SERIAL must be the most recent
   wl_pointer.enter serial, or the request is silently ignored.
   Re-sends of the cursor already applied for SERIAL are skipped;
   wl_pointer.enter invalidates that state, as the compositor forgets
   the cursor across focus changes.  Only the first image of an
   animated cursor is shown (cursor animation is out of scope for this
   backend).  */
static void
pwayl_set_cursor (struct pwayl_display_info *dpyinfo, Emacs_Cursor cursor,
	       uint32_t serial)
{
  if (!dpyinfo->pointer)
    return;

  if (cursor)
    /* Match the theme to the focused output's scale before the dedup
       check: a reload invalidates the applied state below.  */
    pwayl_ensure_cursor_theme (dpyinfo, pwayl_cursor_scale (dpyinfo));

  if (dpyinfo->applied_cursor_valid
      && dpyinfo->applied_cursor == cursor
      && dpyinfo->applied_cursor_serial == serial)
    return;

  if (!cursor)
    {
      wl_pointer_set_cursor (dpyinfo->pointer, serial, NULL, 0, 0);
      pwayl_display_info_flush (dpyinfo);
      dpyinfo->applied_cursor = NULL;
      dpyinfo->applied_cursor_serial = serial;
      dpyinfo->applied_cursor_valid = true;
      return;
    }

  struct wl_cursor *wl_cursor = wl_cursor_image (dpyinfo, cursor);
  if (!wl_cursor || !dpyinfo->cursor_surface)
    return;

  struct wl_cursor_image *image = wl_cursor->images[0];
  struct wl_buffer *buffer = wl_cursor_image_get_buffer (image);
  if (!buffer)
    return;

  /* The buffer dimensions must be divisible by the buffer scale (the
     theme may not ship size * scale images); degrade to the largest
     scale that divides them, as GTK does.  */
  int scale = dpyinfo->cursor_theme_scale;
  if (wl_surface_get_version (dpyinfo->cursor_surface)
      < WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
    scale = 1;
  while (scale > 1 && (image->width % scale || image->height % scale))
    scale--;

  wl_surface_attach (dpyinfo->cursor_surface, buffer, 0, 0);
  if (wl_surface_get_version (dpyinfo->cursor_surface)
      >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
    wl_surface_set_buffer_scale (dpyinfo->cursor_surface, scale);
  /* damage_buffer is a v4 request; the fallback damages in surface
     coordinates (buffer px / scale).  */
  if (wl_surface_get_version (dpyinfo->cursor_surface)
      >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
    wl_surface_damage_buffer (dpyinfo->cursor_surface, 0, 0,
			      image->width, image->height);
  else
    wl_surface_damage (dpyinfo->cursor_surface, 0, 0,
		       image->width / scale, image->height / scale);
  wl_surface_commit (dpyinfo->cursor_surface);
  wl_pointer_set_cursor (dpyinfo->pointer, serial, dpyinfo->cursor_surface,
			 image->hotspot_x / scale, image->hotspot_y / scale);
  pwayl_display_info_flush (dpyinfo);

  dpyinfo->applied_cursor = cursor;
  dpyinfo->applied_cursor_serial = serial;
  dpyinfo->applied_cursor_valid = true;
}

/* Show the cursor for ACTION, the dnd_action negotiated so far by a
   drag this Emacs started (NONE while no target accepts the data).
   The client holding the drag grab may set the cursor although no
   surface has pointer focus; compositors that disagree ignore it.  */
void
pwayl_dnd_update_cursor (struct pwayl_display_info *dpyinfo, uint32_t action)
{
  static const char *const names[][5] = {
    { "dnd-copy", "copy", "grabbing" },
    { "dnd-move", "move", "grabbing" },
    { "dnd-ask", "help", "grabbing" },
    { "dnd-no-drop", "no-drop", "not-allowed", "grabbing" },
  };
  int i;

  switch (action)
    {
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY:
      i = 0;
      break;
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE:
      i = 1;
      break;
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK:
      i = 2;
      break;
    default:
      i = 3;
      break;
    }

  if (!dpyinfo->dnd_cursors[i])
    dpyinfo->dnd_cursors[i] = pwayl_make_cursor (dpyinfo, names[i]);
  pwayl_set_cursor (dpyinfo, dpyinfo->dnd_cursors[i],
		    dpyinfo->pointer_enter_serial);
}

/* Mouse-movement bookkeeping shared by wl_pointer motion and enter,
   using the cached pointer position.  note_mouse_highlight is the
   expensive part; run it only when the pointer has left the glyph it
   was on at the last sighting or changed frames (the xterm/pgtk
   note_mouse_movement model).  remember_mouse_glyph degrades the rect
   to 1x1 under mouse-fine-grained-tracking, so per-pixel tracking
   still reports every position.  */
static void
pwayl_note_mouse_movement (struct pwayl_display_info *dpyinfo,
			   struct frame *f)
{
  XRectangle *r = &dpyinfo->last_mouse_glyph;

  dpyinfo->last_mouse_motion_frame = f;
  dpyinfo->last_mouse_motion_x = dpyinfo->pointer_x;
  dpyinfo->last_mouse_motion_y = dpyinfo->pointer_y;

  previous_help_echo_string = help_echo_string;
  help_echo_string = Qnil;

  if (f != dpyinfo->last_mouse_glyph_frame
      || dpyinfo->pointer_x < r->x
      || dpyinfo->pointer_x >= r->x + (int) r->width
      || dpyinfo->pointer_y < r->y
      || dpyinfo->pointer_y >= r->y + (int) r->height)
    {
      f->mouse_moved = true;
      dpyinfo->last_mouse_scroll_bar = NULL;
      note_mouse_highlight (f, dpyinfo->pointer_x, dpyinfo->pointer_y);
      /* Remember which glyph we're now on.  */
      remember_mouse_glyph (f, dpyinfo->pointer_x, dpyinfo->pointer_y, r);
      dpyinfo->last_mouse_glyph_frame = f;
    }
  else
    /* The glyph-rect gate skipped note_mouse_highlight, so the help
       text cannot have changed (the pgtk note_mouse_movement model).  */
    help_echo_string = previous_help_echo_string;

  /* If the help text changed, tell keyboard.c; show_help_echo in the
     command loop displays or clears it.  */
  if (!NILP (help_echo_string) || !NILP (previous_help_echo_string))
    {
      any_help_event_p = true;
      pwayl_enqueue_help_event (help_echo_string, f, help_echo_window,
				help_echo_object, help_echo_pos);
    }
}

static void
pwayl_pointer_enter (void *data, struct wl_pointer *pointer, uint32_t serial,
		  struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);

  dpyinfo->pointer_focus = f;
  dpyinfo->last_mouse_frame = f;
  dpyinfo->pointer_enter_serial = serial;
  dpyinfo->pointer_x = wl_fixed_to_int (sx);
  dpyinfo->pointer_y = wl_fixed_to_int (sy);
  /* The compositor resets the cursor on enter, so whatever was applied
     before no longer shows.  */
  dpyinfo->applied_cursor_valid = false;
  pwayl_set_cursor (dpyinfo, f && FRAME_WL_OUTPUT (f)
		 ? FRAME_WL_OUTPUT (f)->current_cursor : NULL, serial);

  /* Enter counts as mouse movement: run the highlight bookkeeping once
     with the enter coordinates so mouse-face/help-echo appear before
     the first motion event.  */
  if (f && !dpyinfo->dnd_source)
    {
      pwayl_note_mouse_movement (dpyinfo, f);
      pwayl_present_event_drawing (f);
    }
}

static void
pwayl_clear_pointer_focus (struct pwayl_display_info *dpyinfo, struct frame *f)
{
  Mouse_HLInfo *hlinfo = &dpyinfo->mouse_highlight;

  if (!f)
    return;

  bool focus_matches = dpyinfo->pointer_focus == f;
  bool glyph_matches = dpyinfo->last_mouse_glyph_frame == f;

  if (!focus_matches && !glyph_matches)
    return;

  if (focus_matches)
    {
      dpyinfo->pointer_focus = NULL;
      dpyinfo->applied_cursor_valid = false;
    }
  /* Drop any mouse-face highlight left on the frame.  Clear directly,
     not via note_mouse_highlight (f, -1, -1): that is skipped entirely
     while the pointer is invisible (leaving a ghost highlight) and
     re-stamps mouse_face_mouse_frame with the frame the pointer just
     left (the xterm/pgtk leave model).  */
  if (f == hlinfo->mouse_face_mouse_frame)
    {
      clear_mouse_face (hlinfo);
      hlinfo->mouse_face_mouse_frame = 0;
    }
  dpyinfo->last_mouse_glyph_frame = NULL;

  if (any_help_event_p)
    {
      help_echo_string = Qnil;
      pwayl_enqueue_help_event (Qnil, f, Qnil, Qnil, 0);
    }

  pwayl_present_event_drawing (f);
}

static void
pwayl_pointer_leave (void *data, struct wl_pointer *pointer, uint32_t serial,
		  struct wl_surface *surface)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);

  pwayl_clear_pointer_focus (dpyinfo, f);
}

static void
pwayl_pointer_motion (void *data, struct wl_pointer *pointer, uint32_t time,
		   wl_fixed_t sx, wl_fixed_t sy)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = dpyinfo->pointer_focus;

  dpyinfo->pointer_x = wl_fixed_to_int (sx);
  dpyinfo->pointer_y = wl_fixed_to_int (sy);
  dpyinfo->pointer_time = time;
  dpyinfo->last_user_time = time;
  dpyinfo->last_mouse_movement_time = time;

  if (!f)
    return;

  if (dpyinfo->dnd_source)
    return;

  /* Maybe generate a SELECT_WINDOW_EVENT for `mouse-autoselect-window'
     (with `focus-follows-mouse' non-nil also across frames); the
     pgtk/xterm motion model.  */
  if (!NILP (Vmouse_autoselect_window)
      /* Don't switch if we're currently in the minibuffer.  */
      && !MINI_WINDOW_P (XWINDOW (selected_window))
      && (f == XFRAME (selected_frame) || !NILP (focus_follows_mouse)))
    {
      Lisp_Object window
	= window_from_coordinates (f, dpyinfo->pointer_x,
				   dpyinfo->pointer_y, 0, false, false,
				   false);

      /* A window is autoselected only when it is not selected now and
	 the last mouse movement event was not in it.  */
      if (WINDOWP (window) && !EQ (window, last_mouse_window)
	  && !EQ (window, selected_window))
	{
	  union buffered_input_event inev;

	  EVENT_INIT (inev.ie);
	  inev.ie.kind = SELECT_WINDOW_EVENT;
	  inev.ie.frame_or_window = window;
	  pwayl_evq_enqueue (&inev);
	}

      /* Remember the last window where we saw the mouse.  */
      last_mouse_window = window;
    }

  pwayl_note_mouse_movement (dpyinfo, f);
  pwayl_present_event_drawing (f);
}

static void
pwayl_pointer_button (void *data, struct wl_pointer *pointer, uint32_t serial,
		   uint32_t time, uint32_t button, uint32_t state)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = (gui_mouse_grabbed (dpyinfo)
		     ? dpyinfo->last_mouse_frame : dpyinfo->pointer_focus);
  union buffered_input_event inev;
  Lisp_Object tab_bar_arg = Qnil;
  bool tab_bar_p = false;
  bool tool_bar_p = false;
  bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
  int code;

  if (!f)
    return;

  /* Linux evdev button codes are non-contiguous; map to Emacs button
     numbers (0=left, 1=middle, 2=right).  The thumb/side buttons map
     past the legacy wheel codes 3-6 to mouse-8 and up, matching what
     GDK/pgtk and X deliver for the same physical buttons.  */
  switch (button)
    {
    case BTN_LEFT:    code = 0; break;
    case BTN_MIDDLE:  code = 1; break;
    case BTN_RIGHT:   code = 2; break;
    case BTN_SIDE:    code = 7; break;
    case BTN_EXTRA:   code = 8; break;
    case BTN_FORWARD: code = 9; break;
    case BTN_BACK:    code = 10; break;
    case BTN_TASK:    code = 11; break;
    default: return;
    }

  dpyinfo->last_user_time = time;
  dpyinfo->last_serial = serial;
  if (pressed)
    {
      /* Grab-serial consumers (xdg_popup.grab, start_drag) need the
	 serial of a press; release serials are rejected.  */
      dpyinfo->last_mouse_button_serial = serial;
      dpyinfo->last_implicit_grab_serial = serial;
    }
  dpyinfo->last_mouse_glyph_frame = NULL;

  if (pressed)
    {
      dpyinfo->grabbed |= (1 << code);
      dpyinfo->last_mouse_frame = f;
    }
  else
    dpyinfo->grabbed &= ~(1 << code);

  if (dpyinfo->dnd_source)
    return;

  /* Route clicks on the internal tab bar and tool bar (the xterm
     model): handle_*_bar_click draws the pressed item and generates
     the TAB_BAR/TOOL_BAR event on release; the plain click must then
     be suppressed, or keyboard.c reports an undefined key.  */
  if (WINDOWP (f->tab_bar_window)
      && WINDOW_TOTAL_LINES (XWINDOW (f->tab_bar_window)))
    {
      Lisp_Object window
	= window_from_coordinates (f, dpyinfo->pointer_x,
				   dpyinfo->pointer_y, 0, true, true, true);

      tab_bar_p = EQ (window, f->tab_bar_window);
      if (tab_bar_p)
	tab_bar_arg
	  = handle_tab_bar_click (f, dpyinfo->pointer_x, dpyinfo->pointer_y,
				  pressed, pwayl_keyboard_modifiers (dpyinfo));
    }

  if (WINDOWP (f->tool_bar_window)
      && WINDOW_TOTAL_LINES (XWINDOW (f->tool_bar_window)))
    {
      Lisp_Object window
	= window_from_coordinates (f, dpyinfo->pointer_x,
				   dpyinfo->pointer_y, 0, true, true, true);

      tool_bar_p = (EQ (window, f->tool_bar_window)
		    && (pressed || f->last_tool_bar_item != -1));
      if (tool_bar_p && code < 3)
	handle_tool_bar_click (f, dpyinfo->pointer_x, dpyinfo->pointer_y,
			       pressed, pwayl_keyboard_modifiers (dpyinfo));
    }

  if (pressed)
    {
      if (!tab_bar_p)
	f->last_tab_bar_item = -1;
      if (!tool_bar_p)
	f->last_tool_bar_item = -1;
    }

  f->mouse_moved = false;

  if ((tab_bar_p && NILP (tab_bar_arg)) || tool_bar_p)
    {
      /* The bar handler drew the pressed/released item from a Wayland
	 listener; make that visible without waiting for redisplay.  */
      pwayl_present_event_drawing (f);
      return;
    }

  EVENT_INIT (inev.ie);
  inev.ie.kind = MOUSE_CLICK_EVENT;
  inev.ie.arg = tab_bar_arg;
  inev.ie.code = code;
  XSETINT (inev.ie.x, dpyinfo->pointer_x);
  XSETINT (inev.ie.y, dpyinfo->pointer_y);
  XSETFRAME (inev.ie.frame_or_window, f);
  inev.ie.timestamp = time;
  inev.ie.modifiers = (pwayl_keyboard_modifiers (dpyinfo)
		       | (pressed ? down_modifier : up_modifier));
  pwayl_evq_enqueue (&inev);
}

static void pwayl_pointer_frame (void *data, struct wl_pointer *pointer);

/* Pointers bound below wl_pointer.frame's version never send frame
   events, so accumulated scroll state must be flushed per axis event.  */
static bool
pwayl_pointer_lacks_frame_event (struct wl_pointer *pointer)
{
  return wl_pointer_get_version (pointer) < WL_POINTER_FRAME_SINCE_VERSION;
}

static void
wl_pointer_axis (void *data, struct wl_pointer *pointer, uint32_t time,
		 uint32_t axis, wl_fixed_t value)
{
  struct pwayl_display_info *dpyinfo = data;

  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    dpyinfo->scroll_smooth_y += value;
  else
    dpyinfo->scroll_smooth_x += value;
  dpyinfo->pointer_time = time;

  if (pwayl_pointer_lacks_frame_event (pointer))
    pwayl_pointer_frame (data, pointer);
}

static void
pwayl_pointer_axis_discrete (void *data, struct wl_pointer *pointer,
			  uint32_t axis, int32_t discrete)
{
  struct pwayl_display_info *dpyinfo = data;

  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    dpyinfo->scroll_discrete_y += discrete;
  else
    dpyinfo->scroll_discrete_x += discrete;

  if (pwayl_pointer_lacks_frame_event (pointer))
    pwayl_pointer_frame (data, pointer);
}

static void
wl_pointer_axis_source (void *data, struct wl_pointer *pointer,
			uint32_t axis_source)
{
  struct pwayl_display_info *dpyinfo = data;

  dpyinfo->scroll_axis_source = axis_source;
  dpyinfo->scroll_axis_source_valid = true;
}

static void
pwayl_pointer_axis_stop (void *data, struct wl_pointer *pointer,
		      uint32_t time, uint32_t axis)
{
  struct pwayl_display_info *dpyinfo = data;

  dpyinfo->pointer_time = time;
  dpyinfo->scroll_stop = true;
}

static bool
pwayl_scroll_precise_p (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->scroll_axis_source_valid)
    return (dpyinfo->scroll_discrete_x == 0
	    && dpyinfo->scroll_discrete_y == 0);

  return (dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_FINGER
	  || dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_CONTINUOUS);
}

static bool
pwayl_scroll_wheel_p (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->scroll_axis_source_valid)
    return dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_WHEEL;

  return (dpyinfo->scroll_discrete_x != 0
	  || dpyinfo->scroll_discrete_y != 0);
}

static Lisp_Object
pwayl_scroll_pixel_arg (struct pwayl_display_info *dpyinfo)
{
  /* Match WebKit WPEPlatform's scale for precise touchpad and
     trackpoint scroll deltas.  Wayland reports the raw axis distance;
     WebKit applies this multiplier before handing it to WebCore.  */
  const double precise_delta_multiplier = 2.5;

  return list3 (Qnil,
		make_float (-wl_fixed_to_double (dpyinfo->scroll_smooth_x)
			    * precise_delta_multiplier),
		make_float (-wl_fixed_to_double (dpyinfo->scroll_smooth_y)
			    * precise_delta_multiplier));
}

static int
pwayl_scroll_wheel_step (int view_width_or_height)
{
  if (view_width_or_height > 0)
    return max (1, (int) lround (pow (view_width_or_height, 2.0 / 3.0)));

  return 40;
}

static Lisp_Object
pwayl_scroll_wheel_pixel_arg (struct frame *f, int dx, int dy)
{
  int x_step = pwayl_scroll_wheel_step (f ? FRAME_PIXEL_WIDTH (f) : 0);
  int y_step = pwayl_scroll_wheel_step (f ? FRAME_PIXEL_HEIGHT (f) : 0);
  int lines = max (eabs (dx), eabs (dy));

  return list3 (make_fixnum (lines),
		make_float ((double) -dx * x_step),
		make_float ((double) -dy * y_step));
}

static int
pwayl_scroll_axis_delta (int32_t discrete, wl_fixed_t smooth)
{
  if (discrete != 0)
    return discrete;
  if (smooth != 0)
    return smooth > 0 ? 1 : -1;
  return 0;
}

static void
pwayl_enqueue_touch_end (struct pwayl_display_info *dpyinfo, struct frame *f)
{
  union buffered_input_event inev;

  EVENT_INIT (inev.ie);
  inev.ie.kind = TOUCH_END_EVENT;
  inev.ie.arg = Qnil;
  XSETINT (inev.ie.x, dpyinfo->pointer_x);
  XSETINT (inev.ie.y, dpyinfo->pointer_y);
  XSETFRAME (inev.ie.frame_or_window, f);
  inev.ie.timestamp = dpyinfo->pointer_time;
  inev.ie.modifiers = pwayl_keyboard_modifiers (dpyinfo);
  pwayl_evq_enqueue (&inev);
}

/* Post one wheel event of KIND for F.  Wayland's positive axis is
   scroll-down (vertical) / scroll-right (horizontal), which Emacs encodes
   as down_modifier; negative is up/left == up_modifier.  */
static void
pwayl_enqueue_wheel (struct pwayl_display_info *dpyinfo, struct frame *f,
		  int kind, int delta, Lisp_Object arg)
{
  union buffered_input_event inev;

  EVENT_INIT (inev.ie);
  inev.ie.kind = kind;
  inev.ie.arg = arg;
  XSETINT (inev.ie.x, dpyinfo->pointer_x);
  XSETINT (inev.ie.y, dpyinfo->pointer_y);
  XSETFRAME (inev.ie.frame_or_window, f);
  inev.ie.timestamp = dpyinfo->pointer_time;
  inev.ie.modifiers = (pwayl_keyboard_modifiers (dpyinfo)
		       | (delta > 0 ? down_modifier : up_modifier));
  pwayl_evq_enqueue (&inev);
}

/* End of a logical pointer event group (wl_pointer v5): commit the
   accumulated scroll as wheel events.  */
static void
pwayl_pointer_frame (void *data, struct wl_pointer *pointer)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = dpyinfo->pointer_focus;

  if (dpyinfo->dnd_source)
    {
      dpyinfo->scroll_discrete_x = dpyinfo->scroll_discrete_y = 0;
      dpyinfo->scroll_smooth_x = dpyinfo->scroll_smooth_y = 0;
      dpyinfo->scroll_stop = false;
      return;
    }

  if (f)
    {
      /* Prefer discrete notches; fall back to the smooth delta's sign for
	 sources (e.g. touchpads) that send no discrete steps.  */
      int vy = pwayl_scroll_axis_delta (dpyinfo->scroll_discrete_y,
				     dpyinfo->scroll_smooth_y);
      int vx = pwayl_scroll_axis_delta (dpyinfo->scroll_discrete_x,
				     dpyinfo->scroll_smooth_x);
      bool precise = pwayl_scroll_precise_p (dpyinfo);
      bool wheel = pwayl_scroll_wheel_p (dpyinfo);
      bool has_smooth = (dpyinfo->scroll_smooth_x != 0
			 || dpyinfo->scroll_smooth_y != 0);
      Lisp_Object pixel_arg = Qnil;
      if (precise && has_smooth)
	{
	  pixel_arg = pwayl_scroll_pixel_arg (dpyinfo);
	  dpyinfo->scroll_touch_active = true;
	}
      else if (wheel && (vx != 0 || vy != 0))
	pixel_arg = pwayl_scroll_wheel_pixel_arg (f, vx, vy);

      if (vy != 0)
	pwayl_enqueue_wheel (dpyinfo, f, WHEEL_EVENT, vy, pixel_arg);
      if (vx != 0)
	pwayl_enqueue_wheel (dpyinfo, f, HORIZ_WHEEL_EVENT, vx, pixel_arg);
      if (dpyinfo->scroll_stop
	  && dpyinfo->scroll_touch_active
	  && !has_smooth)
	{
	  pwayl_enqueue_touch_end (dpyinfo, f);
	  dpyinfo->scroll_touch_active = false;
	}
    }

  if (dpyinfo->scroll_stop
      && dpyinfo->scroll_smooth_x == 0
      && dpyinfo->scroll_smooth_y == 0)
    dpyinfo->scroll_touch_active = false;

  dpyinfo->scroll_discrete_x = dpyinfo->scroll_discrete_y = 0;
  dpyinfo->scroll_smooth_x = dpyinfo->scroll_smooth_y = 0;
  dpyinfo->scroll_axis_source_valid = false;
  dpyinfo->scroll_stop = false;
}

static const struct wl_pointer_listener wl_pointer_listener = {
  .enter = pwayl_pointer_enter,
  .leave = pwayl_pointer_leave,
  .motion = pwayl_pointer_motion,
  .button = pwayl_pointer_button,
  .axis = wl_pointer_axis,
  .frame = pwayl_pointer_frame,
  .axis_source = wl_pointer_axis_source,
  .axis_stop = pwayl_pointer_axis_stop,
  .axis_discrete = pwayl_pointer_axis_discrete,
};

/* Drop the wl_keyboard: clear focus/repeat state first, then release
   the proxy (release is a v3 request).  */
static void
pwayl_release_keyboard_device (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->keyboard)
    return;

  pwayl_keyboard_clear_focus (dpyinfo);
  if (wl_keyboard_get_version (dpyinfo->keyboard)
      >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
    wl_keyboard_release (dpyinfo->keyboard);
  else
    wl_keyboard_destroy (dpyinfo->keyboard);
  dpyinfo->keyboard = NULL;
}

/* Drop the wl_pointer likewise.  */
static void
pwayl_release_pointer_device (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->pointer)
    return;

  pwayl_clear_pointer_focus (dpyinfo, dpyinfo->pointer_focus);
  if (wl_pointer_get_version (dpyinfo->pointer)
      >= WL_POINTER_RELEASE_SINCE_VERSION)
    wl_pointer_release (dpyinfo->pointer);
  else
    wl_pointer_destroy (dpyinfo->pointer);
  dpyinfo->pointer = NULL;
  dpyinfo->applied_cursor_valid = false;
  /* Button releases from the dead pointer can never arrive; a stale
     grab bit would keep gui_mouse_grabbed true forever.  */
  dpyinfo->grabbed = 0;
}

static void
pwayl_seat_handle_capabilities (void *data, struct wl_seat *seat,
			     uint32_t caps)
{
  struct pwayl_display_info *dpyinfo = data;

  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !dpyinfo->keyboard)
    {
      dpyinfo->keyboard = wl_seat_get_keyboard (seat);
      wl_keyboard_add_listener (dpyinfo->keyboard, &wl_keyboard_listener,
				dpyinfo);
    }
  else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && dpyinfo->keyboard)
    pwayl_release_keyboard_device (dpyinfo);

  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !dpyinfo->pointer)
    {
      dpyinfo->pointer = wl_seat_get_pointer (seat);
      wl_pointer_add_listener (dpyinfo->pointer, &wl_pointer_listener,
			       dpyinfo);
      pwayl_init_cursor (dpyinfo);
    }
  else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && dpyinfo->pointer)
    pwayl_release_pointer_device (dpyinfo);
}

static void
pwayl_seat_handle_name (void *data, struct wl_seat *seat, const char *name)
{
}

static const struct wl_seat_listener wl_seat_listener = {
  .capabilities = pwayl_seat_handle_capabilities,
  .name = pwayl_seat_handle_name,
};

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
}

static void
pwayl_text_input_disable (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->text_input || !dpyinfo->text_input_active)
    return;

  zwp_text_input_v3_disable (dpyinfo->text_input);
  pwayl_text_input_commit_state (dpyinfo);
  pwayl_display_info_flush (dpyinfo);
  dpyinfo->text_input_active = false;
}

static void
pwayl_text_input_update_cursor_rectangle (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;
  struct pwayl_frame_output *out;
  int x = 0, y = 0, width = 1, height = 1;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_WAYLAND_P (f) || !FRAME_WL_OUTPUT (f))
    return;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  out = FRAME_WL_OUTPUT (f);
  if (!dpyinfo->text_input || !dpyinfo->text_input_active
      || dpyinfo->text_input_focus != f)
    return;

  if (out->cursor_overlay_visible)
    {
      x = out->cursor_overlay_x;
      y = out->cursor_overlay_y;
      width = max (1, out->cursor_overlay_width);
      height = max (1, out->cursor_overlay_height);
    }
  else
    {
      height = max (1, FRAME_LINE_HEIGHT (f));
      y = max (0, dpyinfo->pointer_y);
      x = max (0, dpyinfo->pointer_x);
    }

  if (dpyinfo->text_input_cursor_rect_valid
      && dpyinfo->text_input_cursor_x == x
      && dpyinfo->text_input_cursor_y == y
      && dpyinfo->text_input_cursor_width == width
      && dpyinfo->text_input_cursor_height == height)
    return;

  dpyinfo->text_input_cursor_rect_valid = true;
  dpyinfo->text_input_cursor_x = x;
  dpyinfo->text_input_cursor_y = y;
  dpyinfo->text_input_cursor_width = width;
  dpyinfo->text_input_cursor_height = height;

  zwp_text_input_v3_set_cursor_rectangle (dpyinfo->text_input,
					  x, y, width, height);
  pwayl_text_input_commit_state (dpyinfo);
  pwayl_display_info_flush (dpyinfo);
}

#ifdef HAVE_TEXT_CONVERSION
enum
  {
    /* zwp_text_input_v3.set_surrounding_text specifies a stricter cap than
       the core Wayland wire limit.  The request also carries cursor and
       anchor int32 arguments outside the string payload.  */
    PWAYL_TEXT_INPUT_SURROUNDING_PROTOCOL_MAX_BYTES = 4000,
    PWAYL_TEXT_INPUT_SURROUNDING_EXTRA_BYTES = 8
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

/* Push TEXT with cursor/anchor byte offsets to the compositor, unless
   it matches the state last sent for the current focus (point motion
   recomputes identical surrounding text constantly).  The cache is
   invalidated on text-input focus changes.  Skipping the commit also
   leaves text_input_request_serial untouched, keeping the done-serial
   gating exact.  */
static void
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
    return;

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
  pwayl_text_input_commit_state (dpyinfo);
  pwayl_display_info_flush (dpyinfo);

  xfree (dpyinfo->text_input_surrounding);
  dpyinfo->text_input_surrounding = xstrdup (text);
  dpyinfo->text_input_surrounding_point = point_byte;
  dpyinfo->text_input_surrounding_mark = mark_byte;
  dpyinfo->text_input_surrounding_valid = true;
}

/* The effective text-conversion-style for frame F: the overriding
   style unless that is `lambda', else the `text-conversion-style' of
   F's selected window's buffer (the android_reset_conversion model).
   nil means the input method must be disabled.  */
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

static void
pwayl_text_input_update_surrounding_text (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;
  Lisp_Object string, encoded;
  ptrdiff_t point, mark;
  ptrdiff_t point_byte, mark_byte;
  struct buffer *b = NULL;
  modiff_count modiff = 0;
  ptrdiff_t window_pt = -1, mark_pos = -1;
  bool have_state = false;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_WAYLAND_P (f) || !FRAME_WL_OUTPUT (f))
    return;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  if (!dpyinfo->text_input || !dpyinfo->text_input_active
      || dpyinfo->text_input_focus != f)
    return;

  /* Password-style conversion must never ship buffer text to the
     compositor; wipe any context pushed before the style changed.  */
  if (EQ (pwayl_text_conversion_style (f), Qpassword))
    {
      pwayl_text_input_send_surrounding_text (dpyinfo, "", 0, 0);
      return;
    }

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
	return;
    }

  if (!pwayl_text_input_get_surrounding_string (f, 400, 400, &string, &point,
					     &mark)
      || !pwayl_text_input_encode_surrounding_text (string, point, mark,
						    &encoded, &point_byte,
						    &mark_byte))
    pwayl_text_input_send_surrounding_text (dpyinfo, "", 0, 0);
  else
    pwayl_text_input_send_surrounding_text (dpyinfo, SSDATA (encoded),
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
}

static void
pwayl_text_input_apply_delete_surrounding (struct pwayl_display_info *dpyinfo,
					struct frame *f)
{
  Lisp_Object string;
  ptrdiff_t point, mark;
  ptrdiff_t before = min ((uintmax_t) dpyinfo->text_input_delete_before,
			  (uintmax_t) PTRDIFF_MAX);
  ptrdiff_t after = min ((uintmax_t) dpyinfo->text_input_delete_after,
			 (uintmax_t) PTRDIFF_MAX);
  ptrdiff_t left, right;

  if (before == 0 && after == 0)
    return;

  if (!pwayl_text_input_get_surrounding_string (f, before, after, &string,
					     &point, &mark))
    return;

  left = pwayl_text_input_utf8_bytes_to_chars
    (string, point, dpyinfo->text_input_delete_before, true);
  right = pwayl_text_input_utf8_bytes_to_chars
    (string, point, dpyinfo->text_input_delete_after, false);

  if (left > 0 || right > 0)
    {
      delete_surrounding_text (f, left, right,
			       dpyinfo->text_input_done_serial);
      dpyinfo->text_input_change_from_ime = true;
    }
}
#endif

static void
pwayl_text_input_focus_in (struct pwayl_display_info *dpyinfo,
			struct frame *surface_frame, struct frame *focus)
{
  uint32_t hint = ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE;
  uint32_t purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;

  if (!dpyinfo->text_input || !surface_frame || !focus
      || !FRAME_LIVE_P (surface_frame) || !FRAME_LIVE_P (focus))
    return;

  dpyinfo->text_input_focus_surface = surface_frame;
  dpyinfo->text_input_focus = focus;
  dpyinfo->text_input_cursor_rect_valid = false;
  dpyinfo->text_input_surrounding_valid = false;

#ifdef HAVE_TEXT_CONVERSION
  Lisp_Object style = pwayl_text_conversion_style (focus);

  dpyinfo->text_input_change_from_ime = false;
  /* A nil `text-conversion-style' obliges the backend to disable the
     input method (buffer.c), as does keyboard.c's conversion
     suppression (read-char, mid key sequence); a compositor-driven
     enter must not re-enable it behind their backs.  The focus frames
     stay recorded so the reset after resume re-enables the input.  */
  if (NILP (style) || conversion_disabled_p ())
    {
      pwayl_text_input_disable (dpyinfo);
      return;
    }

  if (EQ (style, Qpassword))
    {
      hint = (ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT
	      | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA);
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
    }
#endif

  if (!dpyinfo->text_input_active)
    {
      zwp_text_input_v3_enable (dpyinfo->text_input);
      dpyinfo->text_input_active = true;
    }

  zwp_text_input_v3_set_content_type (dpyinfo->text_input, hint, purpose);
#ifdef HAVE_TEXT_CONVERSION
  pwayl_text_input_update_surrounding_text (focus);
#else
  zwp_text_input_v3_set_surrounding_text (dpyinfo->text_input, "", 0, 0);
#endif
  pwayl_text_input_update_cursor_rectangle (focus);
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

static bool
pwayl_text_input_focus_owned_by (struct pwayl_display_info *dpyinfo,
			      struct frame *surface_frame, struct frame *focus)
{
  return (surface_frame && surface_frame == dpyinfo->text_input_focus_surface
	  && focus && focus == dpyinfo->text_input_focus);
}

static void
pwayl_text_input_focus_out (struct pwayl_display_info *dpyinfo,
			 struct frame *surface_frame, struct frame *focus)
{
  if (!dpyinfo->text_input)
    return;

  if (!pwayl_text_input_focus_owned_by (dpyinfo, surface_frame, focus))
    return;

  pwayl_text_input_disable (dpyinfo);

  dpyinfo->text_input_cursor_rect_valid = false;
  dpyinfo->text_input_surrounding_valid = false;
  pwayl_text_input_note_clear_preedit (dpyinfo, surface_frame, focus);
  dpyinfo->text_input_focus_surface = NULL;
  dpyinfo->text_input_focus = NULL;
}

#ifdef HAVE_TEXT_CONVERSION
static void
pwayl_text_input_reset_conversion (struct frame *f)
{
  struct pwayl_display_info *dpyinfo;

  if (!f || !FRAME_LIVE_P (f) || !FRAME_WAYLAND_P (f) || !FRAME_WL_OUTPUT (f))
    return;

  dpyinfo = FRAME_DISPLAY_INFO (f);
  if (conversion_disabled_p ()
      || NILP (pwayl_text_conversion_style (f)))
    pwayl_text_input_focus_out (dpyinfo, dpyinfo->text_input_focus_surface, f);
  else if (dpyinfo->kbd_focus == f)
    /* focus_in recomputes and applies the style (content type,
       surrounding gating); its invalidated surrounding cache forces a
       fresh push so the external change cause reaches the IME.  */
    pwayl_text_input_focus_in (dpyinfo, dpyinfo->kbd_focus_surface, f);
}

static void
pwayl_text_input_point_changed (struct frame *f, struct window *w,
			     struct buffer *buffer)
{
  pwayl_text_input_update_surrounding_text (f);
  pwayl_text_input_update_cursor_rectangle (f);
}

static void
pwayl_text_input_compose_region_changed (struct frame *f)
{
  pwayl_text_input_update_surrounding_text (f);
  pwayl_text_input_update_cursor_rectangle (f);
}

static void
pwayl_text_input_notify_conversion (unsigned long counter)
{
}

static struct textconv_interface pwayl_text_conversion_interface =
  {
    pwayl_text_input_reset_conversion,
    pwayl_text_input_point_changed,
    pwayl_text_input_compose_region_changed,
    pwayl_text_input_notify_conversion,
  };
#endif

static void
pwayl_text_input_enter (void *data, struct zwp_text_input_v3 *text_input,
		     struct wl_surface *surface)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);
  struct frame *focus = pwayl_effective_focus_frame (f);

  dpyinfo->text_input_enter_count++;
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

  dpyinfo->text_input_leave_count++;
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
  dpyinfo->text_input_preedit_count++;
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
  dpyinfo->text_input_commit_count++;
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
  dpyinfo->text_input_delete_count++;
}

static void
pwayl_text_input_done (void *data, struct zwp_text_input_v3 *text_input,
		    uint32_t serial)
{
  struct pwayl_display_info *dpyinfo = data;

  pwayl_text_input_note_current_pending_target (dpyinfo);
  dpyinfo->text_input_done_serial = serial;
  dpyinfo->text_input_pending_done = true;
  dpyinfo->text_input_done_count++;
}

static const struct zwp_text_input_v3_listener pwayl_text_input_listener = {
  pwayl_text_input_enter,
  pwayl_text_input_leave,
  pwayl_text_input_preedit_string,
  pwayl_text_input_commit_string,
  pwayl_text_input_delete_surrounding_text,
  pwayl_text_input_done,
};

static void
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

static void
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

#ifdef HAVE_TEXT_CONVERSION
  /* Apply delete_surrounding only when the input method has seen our
     latest committed state (done.serial catches up to the commit
     count); stale deletions were computed against surrounding text we
     have since replaced.  Preedit and commit strings stay
     unconditional (GTK model).  */
  if (dpyinfo->text_input_done_serial == dpyinfo->text_input_request_serial)
    pwayl_text_input_apply_delete_surrounding (dpyinfo, f);
#endif

  if (dpyinfo->text_input_commit_pending
      && dpyinfo->text_input_commit
      && dpyinfo->text_input_commit[0])
    {
      Lisp_Object string
	= make_string_from_utf8 (dpyinfo->text_input_commit,
				 strlen (dpyinfo->text_input_commit));
      /* Match the pgtk IM path: commit strings enter Emacs as ordinary
	 character input so modes that remap self-insert-command (terminals,
	 shells, etc.) see the same events as physical key presses.  */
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

/* Drop every object derived from the current seat: the input device
   proxies (with their focus/repeat state), the text input, and the
   per-seat selection devices, then the seat itself.  Used when the
   compositor removes the seat from the registry and during display
   teardown; afterwards a re-announced seat can be bound from
   scratch.  */
static void
pwayl_release_seat (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->seat)
    return;

  pwayl_release_keyboard_device (dpyinfo);
  pwayl_release_pointer_device (dpyinfo);
  /* Serials from the dead seat must not be passed to grab-serial
     consumers (start_drag, xdg_popup.grab) after a re-bind.  */
  dpyinfo->last_mouse_button_serial = 0;
  dpyinfo->last_implicit_grab_serial = 0;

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

  pwayl_selection_release_seat_devices (dpyinfo);

  if (wl_seat_get_version (dpyinfo->seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
    wl_seat_release (dpyinfo->seat);
  else
    wl_seat_destroy (dpyinfo->seat);
  dpyinfo->seat = NULL;
  dpyinfo->seat_registry_name = 0;
}

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
		 const char *interface, uint32_t version)
{
  struct pwayl_display_info *dpyinfo = data;

  if (!strcmp (interface, wl_compositor_interface.name))
    dpyinfo->compositor
      = wl_registry_bind (registry, name, &wl_compositor_interface,
			  version < 4 ? version : 4);
  else if (!strcmp (interface, wl_subcompositor_interface.name))
    dpyinfo->subcompositor
      = wl_registry_bind (registry, name, &wl_subcompositor_interface, 1);
  else if (!strcmp (interface, xdg_wm_base_interface.name))
    {
      /* Cap at 3 to enable xdg_popup.reposition (v3); not higher, as v4/v5
	 add configure_bounds/wm_capabilities events we don't listen for.  */
      dpyinfo->wm_base
	= wl_registry_bind (registry, name, &xdg_wm_base_interface,
			    version < 3 ? version : 3);
      xdg_wm_base_add_listener (dpyinfo->wm_base, &xdg_wm_base_listener,
				dpyinfo);
    }
  else if (!strcmp (interface, wl_seat_interface.name))
    {
      /* Single-seat model: additional seats are ignored while one is
	 bound; a removed seat may be re-announced and is rebound here,
	 restoring the seat-derived selection and text-input devices.  */
      if (!dpyinfo->seat)
	{
	  dpyinfo->seat
	    = wl_registry_bind (registry, name, &wl_seat_interface,
				version < 5 ? version : 5);
	  dpyinfo->seat_registry_name = name;
	  wl_seat_add_listener (dpyinfo->seat, &wl_seat_listener, dpyinfo);
	  pwayl_selection_setup (dpyinfo);
	  pwayl_text_input_setup (dpyinfo);
	}
    }
  else if (!strcmp (interface, wl_shm_interface.name))
    /* Needed by wl_cursor_theme_load for the pointer cursor.  */
    dpyinfo->shm = wl_registry_bind (registry, name, &wl_shm_interface, 1);
  else if (!strcmp (interface, wl_output_interface.name))
    {
      struct pwayl_monitor *monitor = xzalloc (sizeof *monitor);
      struct pwayl_monitor **link = &dpyinfo->monitors;

      monitor->display_info = dpyinfo;
      monitor->registry_name = name;
      monitor->scale = 1;
      monitor->output
	= wl_registry_bind (registry, name, &wl_output_interface,
			    version < 4 ? version : 4);
      wl_output_add_listener (monitor->output, &wl_output_listener, monitor);
      while (*link)
	link = &(*link)->next;
      *link = monitor;
      dpyinfo->n_monitors++;
      pwayl_create_monitor_xdg_output (monitor);
    }
  else if (!strcmp (interface, wp_viewporter_interface.name))
    dpyinfo->viewporter
      = wl_registry_bind (registry, name, &wp_viewporter_interface, 1);
  else if (!strcmp (interface, wp_fractional_scale_manager_v1_interface.name))
    dpyinfo->fractional_scale_manager
      = wl_registry_bind (registry, name,
			  &wp_fractional_scale_manager_v1_interface, 1);
  else if (!strcmp (interface, wl_data_device_manager_interface.name))
    dpyinfo->data_device_manager
      = wl_registry_bind (registry, name, &wl_data_device_manager_interface,
			  version < 3 ? version : 3);
  else if (!strcmp (interface,
		    zwp_primary_selection_device_manager_v1_interface.name))
    dpyinfo->primary_selection_manager
      = wl_registry_bind (registry, name,
			  &zwp_primary_selection_device_manager_v1_interface,
			  1);
  else if (!strcmp (interface, zwp_text_input_manager_v3_interface.name))
    dpyinfo->text_input_manager
      = wl_registry_bind (registry, name,
			  &zwp_text_input_manager_v3_interface, 1);
  else if (!strcmp (interface, zxdg_decoration_manager_v1_interface.name))
    dpyinfo->decoration_manager
      = wl_registry_bind (registry, name,
			  &zxdg_decoration_manager_v1_interface, 1);
  else if (!strcmp (interface, zxdg_output_manager_v1_interface.name))
    {
      dpyinfo->xdg_output_manager
	= wl_registry_bind (registry, name, &zxdg_output_manager_v1_interface,
			    version < 3 ? version : 3);
      for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
	   monitor = monitor->next)
	pwayl_create_monitor_xdg_output (monitor);
    }
  else if (!strcmp (interface, wp_presentation_interface.name))
    {
      dpyinfo->presentation
	= wl_registry_bind (registry, name, &wp_presentation_interface,
			    version < 2 ? version : 2);
      wp_presentation_add_listener (dpyinfo->presentation,
				    &pwayl_presentation_listener, dpyinfo);
    }
  else if (!strcmp (interface, xdg_activation_v1_interface.name))
    dpyinfo->activation
      = wl_registry_bind (registry, name, &xdg_activation_v1_interface, 1);
  else if (!strcmp (interface,
		    ext_background_effect_manager_v1_interface.name))
    dpyinfo->background_effect_manager
      = wl_registry_bind (registry, name,
			  &ext_background_effect_manager_v1_interface, 1);
}

static void
registry_global_remove (void *data, struct wl_registry *registry,
			uint32_t name)
{
  struct pwayl_display_info *dpyinfo = data;

  if (dpyinfo->seat && name == dpyinfo->seat_registry_name)
    pwayl_release_seat (dpyinfo);

  pwayl_forget_monitor (dpyinfo, name);
}

static const struct wl_registry_listener registry_listener = {
  .global = registry_global,
  .global_remove = registry_global_remove,
};

/* ==========================================================================
   Event loop
   ========================================================================= */

/* read_socket_hook: pump pending Wayland events.  The connection fd is
   registered as a keyboard wait descriptor, so Emacs wakes us when the
   compositor sends events; here we dispatch them.  Real input events are
   enqueued at M2+.  */
static int
pwayl_read_socket (struct terminal *terminal, struct input_event *hold_quit)
{
  struct pwayl_display_info *dpyinfo = terminal->display_info.wl;
  struct wl_display *display = dpyinfo->display;
  int count = 0;
  bool display_failed = false;

  if (!display)
    return 0;

  block_input ();

  /* First dispatch anything already in the local queue.  */
  if (wl_display_dispatch_pending (display) < 0
      || pwayl_display_failed_p (dpyinfo))
    {
      display_failed = true;
      goto out;
    }
  if (!pwayl_display_info_flush (dpyinfo))
    {
      display_failed = true;
      goto out;
    }

  /* Then READ new events from the connection and dispatch them.  Emacs
     registered our fd as a keyboard wait descriptor and calls us when it
     is readable, but it can also call speculatively, so the read must be
     non-blocking -- otherwise key presses and configure events that
     arrive while Emacs is idle are never read (only wl_display_dispatch_
     pending was called before, which dispatches the queue but never
     touches the socket).  This is the canonical libwayland integration
     for an external poll loop.  */
  while (wl_display_prepare_read (display) != 0)
    {
      if (pwayl_display_failed_p (dpyinfo))
	{
	  display_failed = true;
	  goto out;
	}
      if (wl_display_dispatch_pending (display) < 0
	  || pwayl_display_failed_p (dpyinfo))
	{
	  display_failed = true;
	  goto out;
	}
    }

  struct pollfd pfd = { .fd = dpyinfo->connection, .events = POLLIN };
  if (poll (&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
    {
      if (wl_display_read_events (display) == 0)
	{
	  if (pwayl_display_failed_p (dpyinfo))
	    {
	      display_failed = true;
	      goto out;
	    }
	  if (wl_display_dispatch_pending (display) < 0
	      || pwayl_display_failed_p (dpyinfo))
	    {
	      display_failed = true;
	      goto out;
	    }
	}
      else if (pwayl_display_failed_p (dpyinfo))
	display_failed = true;
    }
  else
    {
      wl_display_cancel_read (display);
    }

  if (!pwayl_display_info_flush (dpyinfo))
    display_failed = true;

  /* Synthesize any due key repeats (the timerfd is also a keyboard wait
     descriptor, so a repeat tick wakes us here too).  */
  if (!display_failed)
    pwayl_check_key_repeat (dpyinfo);

 out:
  /* On a dead connection the write watch must not stay armed: the fd
     callback would spin, and the fd number may be reused.  */
  if (display_failed)
    {
      pwayl_display_info_set_write_watch (dpyinfo, false);
      /* The dead socket also stays permanently readable (POLLHUP), so
	 the read fd and the repeat timerfd must be deregistered too,
	 or the select loop wakes and re-enters here forever.  Guarded
	 by CONNECTION so the teardown -- in particular the frame
	 deletions below -- runs only once: gobble_input keeps calling
	 this hook for the dead terminal regardless of fd state.  */
      if (dpyinfo->connection >= 0)
	{
	  delete_read_fd (dpyinfo->connection);
	  dpyinfo->connection = -1;
	  if (dpyinfo->repeat_timer_fd >= 0)
	    {
	      delete_keyboard_wait_descriptor (dpyinfo->repeat_timer_fd);
	      close (dpyinfo->repeat_timer_fd);
	      dpyinfo->repeat_timer_fd = -1;
	    }

	  /* Nothing will ever arrive from the compositor again; hand
	     the frames to the normal deletion machinery (frame.el
	     decides whether to delete them or save-and-exit), which
	     also deletes the terminal once the last one goes, instead
	     of leaving zombies behind.  */
	  Lisp_Object tail, frame;
	  FOR_EACH_FRAME (tail, frame)
	    {
	      struct frame *f = XFRAME (frame);

	      if (FRAME_WAYLAND_P (f) && FRAME_LIVE_P (f)
		  && FRAME_DISPLAY_INFO (f) == dpyinfo)
		pwayl_enqueue_delete_frame (f);
	    }
	}
    }
  unblock_input ();

  /* Drain events the callbacks above enqueued into the keyboard buffer.
     kbd_buffer_store_buffered_event may longjmp, so this must run after
     unblock_input.  */
  if (!display_failed)
    {
      pwayl_text_input_handle_pending (dpyinfo);
      pwayl_selection_handle_pending_dnd (dpyinfo);
    }
  count = pwayl_evq_flush (hold_quit);

  /* Apply any frame size change a configure deferred while redisplaying.  */
  if (!display_failed)
    do_pending_window_change (false);
  return count;
}

static void
pwayl_connection_fd_callback (int fd, void *data)
{
  struct pwayl_display_info *dpyinfo = data;

  if (!dpyinfo || fd != dpyinfo->connection || !dpyinfo->terminal)
    return;

  pwayl_read_socket (dpyinfo->terminal, NULL);
}

/* ==========================================================================
   Terminal hooks (minimal M0 set)
   ========================================================================= */

void
pwayl_clear_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || !out->skia.canvas)
    return;

  mark_window_cursors_off (XWINDOW (FRAME_ROOT_WINDOW (f)));

  block_input ();
  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    {
      unblock_input ();
      return;
    }

  /* Clear the whole surface to the frame background.  */
  unsigned long bg = FRAME_BACKGROUND_PIXEL (f);
  uint8_t alpha = out->render_has_alpha
    ? (uint8_t) (f->alpha_background * 255.0) : 255;
  emacs_skia_canvas_clear (canvas,
			   EMACS_SKIA_COLOR (alpha,
					     (bg >> 16) & 0xFF,
					     (bg >> 8) & 0xFF,
					     bg & 0xFF));
  out->cursor_overlay_visible = false;
  out->internal_border_dirty = true;
  pwayl_note_full_damage (f);
  pwayl_end_skia_clip (f);
  unblock_input ();
}

static void
pwayl_present_visible_bell (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  pwayl_present_or_defer_frame (f);
  pwayl_display_info_flush (out->display_info);
}

static void
pwayl_recover_from_visible_bell (struct atimer *timer)
{
  struct frame *f = timer->client_data;
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  bool stale;

  if (!out)
    return;

  block_input ();
  out->visible_bell_timer = NULL;

  /* The snapshot predates the flash.  If redisplay drew newer content
     since (render target dirty), or the render target changed size,
     restoring it would revert those pixels to stale content that the
     current matrices believe is up to date.  Drop the snapshot and
     repaint from the matrices instead.  */
  stale = (out->render_dirty
	   || (out->skia.visible_bell_image
	       && (emacs_skia_image_width (out->skia.visible_bell_image)
		   != out->render_width
		   || emacs_skia_image_height (out->skia.visible_bell_image)
		   != out->render_height)));
  if (stale)
    {
      SET_FRAME_GARBAGED (f);
      pwayl_note_full_damage (f);
    }
  else if (pwayl_skia_make_current (f)
	   && pwayl_draw_visible_bell_image (f))
    pwayl_present_visible_bell (f);
  pwayl_destroy_visible_bell_image (f);
  unblock_input ();
}

static void
pwayl_ring_bell (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  emacs_skia_canvas_t *canvas;
  emacs_skia_paint_t *paint;
  int height, flash_height, flash_left, flash_right, width;
  struct timespec delay;

  if (!visible_bell || !out)
    return;

  block_input ();
  if (!pwayl_skia_make_current (f))
    {
      unblock_input ();
      return;
    }

  canvas = out->skia.canvas;
  paint = out->skia.paint;

  if (pwayl_draw_visible_bell_image (f))
    pwayl_destroy_visible_bell_image (f);

  emacs_skia_surface_flush (out->skia.surface);
  out->skia.visible_bell_image
    = emacs_skia_surface_make_image_snapshot (out->skia.surface, NULL);
  if (!out->skia.visible_bell_image)
    {
      unblock_input ();
      return;
    }

  emacs_skia_paint_set_image_shader (paint, NULL);
  emacs_skia_paint_set_dash (paint, NULL, 0, 0.0f);
  emacs_skia_paint_set_color (paint, EMACS_SKIA_COLOR_RGB (255, 255, 255));
  emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_DIFFERENCE);
  emacs_skia_paint_set_stroke (paint, false);

  height = FRAME_PIXEL_HEIGHT (f);
  flash_height = FRAME_LINE_HEIGHT (f);
  flash_left = FRAME_INTERNAL_BORDER_WIDTH (f);
  flash_right = FRAME_PIXEL_WIDTH (f) - FRAME_INTERNAL_BORDER_WIDTH (f);
  width = flash_right - flash_left;

  if (height > 3 * FRAME_LINE_HEIGHT (f))
    {
      emacs_skia_rect_t rect1
	= { flash_left,
	    FRAME_INTERNAL_BORDER_WIDTH (f) + FRAME_TOP_MARGIN_HEIGHT (f),
	    flash_left + width,
	    (FRAME_INTERNAL_BORDER_WIDTH (f) + FRAME_TOP_MARGIN_HEIGHT (f)
	     + flash_height) };
      emacs_skia_rect_t rect2
	= { flash_left,
	    height - flash_height - FRAME_INTERNAL_BORDER_WIDTH (f)
	      - FRAME_BOTTOM_MARGIN_HEIGHT (f),
	    flash_left + width,
	    height - FRAME_INTERNAL_BORDER_WIDTH (f)
	      - FRAME_BOTTOM_MARGIN_HEIGHT (f) };

      emacs_skia_canvas_draw_rect (canvas, &rect1, paint);
      emacs_skia_canvas_draw_rect (canvas, &rect2, paint);
    }
  else
    {
      emacs_skia_rect_t rect
	= { flash_left, FRAME_INTERNAL_BORDER_WIDTH (f),
	    flash_left + width,
	    height - FRAME_INTERNAL_BORDER_WIDTH (f) };
      emacs_skia_canvas_draw_rect (canvas, &rect, paint);
    }

  emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC_OVER);
  pwayl_note_full_damage (f);
  pwayl_present_visible_bell (f);

  delay = make_timespec (0, 50 * 1000 * 1000);
  if (out->visible_bell_timer)
    {
      cancel_atimer (out->visible_bell_timer);
      out->visible_bell_timer = NULL;
    }
  out->visible_bell_timer
    = start_atimer (ATIMER_RELATIVE, delay,
		    pwayl_recover_from_visible_bell, f);
  unblock_input ();
}

static void
pwayl_update_begin (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  /* Refilling the border strips on every update would generate
     near-full-frame damage whenever internal-border-width > 0 (and
     defeat partial swap damage); repaint them only when they were
     invalidated -- the frame was cleared or the border regions were
     overwritten.  Frame-parameter changes repaint them directly.  */
  if (!out || out->internal_border_dirty)
    pwayl_clear_under_internal_border (f);
}

static void
pwayl_update_end (struct frame *f)
{
  /* Mouse highlight may be displayed again.  */
  MOUSE_HL_INFO (f)->mouse_face_defer = false;
}

static void
pwayl_frame_up_to_date (struct frame *f)
{
  block_input ();
  /* Re-run mouse-face/help-echo against the freshly built matrices so the
     highlight follows text that scrolled under a stationary pointer.  */
  FRAME_MOUSE_UPDATE (f);
  pwayl_sync_cursor_overlay (f);
  pwayl_present_or_defer_frame (f);
  unblock_input ();
}

static void
pwayl_buffer_flipping_unblocked_hook (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  block_input ();
  if (out && out->pending_present)
    {
      pwayl_sync_cursor_overlay (f);
      pwayl_present_or_defer_frame (f);
    }
  unblock_input ();
}

/* mouse_position_hook: report the frame under the pointer and the pointer
   position.  Wayland offers no synchronous pointer query, so return the
   position cached by the wl_pointer enter/motion handlers.  */
static void
pwayl_mouse_position (struct frame **fp, int insist, Lisp_Object *bar_window,
		   enum scroll_bar_part *part, Lisp_Object *x, Lisp_Object *y,
		   Time *timestamp)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (*fp);
  struct frame *f1;
  Lisp_Object tail, frame;

  block_input ();

  /* Clear mouse_moved everywhere so some_mouse_moved stops firing until
     the next real motion event.  */
  FOR_EACH_FRAME (tail, frame)
    if (FRAME_WAYLAND_P (XFRAME (frame))
	&& FRAME_DISPLAY_INFO (XFRAME (frame)) == dpyinfo)
      XFRAME (frame)->mouse_moved = false;

  f1 = (gui_mouse_grabbed (dpyinfo)
	? dpyinfo->last_mouse_frame : dpyinfo->pointer_focus);

  /* When the caller insists on an answer but the pointer is outside
     every Emacs surface, degrade to the selected frame with the last
     cached coordinates (the xterm model).  */
  if (!f1 && insist > 0)
    {
      struct frame *sf = SELECTED_FRAME ();

      if (FRAME_WAYLAND_P (sf) && FRAME_DISPLAY_INFO (sf) == dpyinfo)
	f1 = sf;
    }

  if (f1)
    {
      remember_mouse_glyph (f1, dpyinfo->pointer_x, dpyinfo->pointer_y,
			    &dpyinfo->last_mouse_glyph);
      dpyinfo->last_mouse_glyph_frame = f1;
      *bar_window = Qnil;
      *part = scroll_bar_above_handle;
      *fp = f1;
      XSETINT (*x, dpyinfo->pointer_x);
      XSETINT (*y, dpyinfo->pointer_y);
      *timestamp = dpyinfo->last_mouse_movement_time;
    }
  else
    *fp = NULL;

  unblock_input ();
}

bool
pwayl_defined_color (struct frame *f, const char *color_name,
		  Emacs_Color *color, bool alloc, bool make_index)
{
  unsigned short r, g, b;

  /* Numeric specs: #rrggbb, rgb:R/G/B, rgbi:R/G/B (shared parser).  */
  if (parse_color_spec (color_name, &r, &g, &b))
    {
      color->red = r;
      color->green = g;
      color->blue = b;
      color->pixel = RGB_TO_ULONG (r >> 8, g >> 8, b >> 8);
      return true;
    }

  /* Named colors via etc/rgb.txt (loaded into pwayl_color_map).  */
  for (Lisp_Object tem = pwayl_color_map; CONSP (tem); tem = XCDR (tem))
    {
      Lisp_Object elt = XCAR (tem);
      if (CONSP (elt) && STRINGP (XCAR (elt))
	  && !xstrcasecmp (SSDATA (XCAR (elt)), color_name))
	{
	  unsigned long pixel = XFIXNUM (XCDR (elt));
	  color->red = RED_FROM_ULONG (pixel) * 257;
	  color->green = GREEN_FROM_ULONG (pixel) * 257;
	  color->blue = BLUE_FROM_ULONG (pixel) * 257;
	  color->pixel = pixel;
	  return true;
	}
    }
  return false;
}

static void
pwayl_query_colors (struct frame *f, Emacs_Color *colors, int ncolors)
{
  for (int i = 0; i < ncolors; i++)
    {
      unsigned long p = colors[i].pixel;
      colors[i].red = ((p >> 16) & 0xff) * 257;
      colors[i].green = ((p >> 8) & 0xff) * 257;
      colors[i].blue = (p & 0xff) * 257;
    }
}

static void
pwayl_query_frame_background_color (struct frame *f, Emacs_Color *bgcolor)
{
  bgcolor->pixel = FRAME_WL_OUTPUT (f)->background_color;
  pwayl_query_colors (f, bgcolor, 1);
}

/* Free a staging pixmap created by image.c.  The actual pixels were handed
   to Skia (img->skia_data) at load time; only the bookkeeping struct (and
   any leftover data) remains to free.  image_clear_image_1 calls this
   unconditionally on every image clear, so the terminal must provide it.  */
static void
pwayl_free_pixmap (struct frame *f, Emacs_Pixmap pixmap)
{
  if (pixmap)
    {
      xfree (pixmap->data);
      xfree (pixmap);
    }
}

static void
pwayl_frame_rehighlight (struct frame *f)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct frame *old_highlight = dpyinfo->highlight_frame;

  if (dpyinfo->x_focus_frame)
    {
      dpyinfo->highlight_frame
	= (FRAMEP (FRAME_FOCUS_FRAME (dpyinfo->x_focus_frame))
	   ? XFRAME (FRAME_FOCUS_FRAME (dpyinfo->x_focus_frame))
	   : dpyinfo->x_focus_frame);
      if (!FRAME_LIVE_P (dpyinfo->highlight_frame))
	{
	  fset_focus_frame (dpyinfo->x_focus_frame, Qnil);
	  dpyinfo->highlight_frame = dpyinfo->x_focus_frame;
	}
    }
  else
    dpyinfo->highlight_frame = NULL;

  if (dpyinfo->highlight_frame != old_highlight)
    {
      /* The hollow/filled cursor switch drawn by gui_update_cursor
	 happens outside redisplay, whose hooks would otherwise be the
	 only thing presenting it; present it explicitly.  */
      if (old_highlight)
	{
	  gui_update_cursor (old_highlight, true);
	  pwayl_set_frame_alpha (old_highlight);
	  pwayl_present_event_drawing (old_highlight);
	}
      if (dpyinfo->highlight_frame)
	{
	  gui_update_cursor (dpyinfo->highlight_frame, true);
	  pwayl_set_frame_alpha (dpyinfo->highlight_frame);
	  pwayl_present_event_drawing (dpyinfo->highlight_frame);
	}
    }
}

static void
pwayl_frame_raise_lower (struct frame *f, bool raise_flag)
{
  if (raise_flag)
    {
      block_input ();
      pwayl_request_activation (f);
      unblock_input ();
    }
}

static void
pwayl_calc_absolute_position (struct frame *f)
{
  struct frame *p = FRAME_PARENT_FRAME (f);

  if (f->size_hint_flags & XNegative)
    {
      int width = FRAME_PIXEL_WIDTH (f);
      if (p)
	f->left_pos = (FRAME_PIXEL_WIDTH (p) - width
		       - 2 * f->border_width + f->left_pos);
      else
	f->left_pos = (FRAME_DISPLAY_INFO (f)->screen_width - width
		       + f->left_pos);
    }

  if (f->size_hint_flags & YNegative)
    {
      int height = FRAME_PIXEL_HEIGHT (f);
      if (p)
	f->top_pos = (FRAME_PIXEL_HEIGHT (p) - height
		      - 2 * f->border_width + f->top_pos);
      else
	f->top_pos = (FRAME_DISPLAY_INFO (f)->screen_height - height
		      + f->top_pos);
    }

  f->size_hint_flags &= ~(XNegative | YNegative);
}

static void
pwayl_update_subsurface_position (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct frame *p = FRAME_PARENT_FRAME (f);

  if (!out || !out->subsurface)
    return;

  wl_subsurface_set_position (out->subsurface, f->left_pos, f->top_pos);
  out->subsurface_x = f->left_pos;
  out->subsurface_y = f->top_pos;

  /* Subsurface placement state is applied on the parent surface commit.  */
  if (p && FRAME_LIVE_P (p) && FRAME_WL_SURFACE (p))
    wl_surface_commit (FRAME_WL_SURFACE (p));
  pwayl_display_info_flush (out->display_info);
}

static void
pwayl_set_offset (struct frame *f, int xoff, int yoff, int change_gravity)
{
  if (change_gravity > 0)
    {
      f->top_pos = yoff;
      f->left_pos = xoff;
      f->size_hint_flags &= ~(XNegative | YNegative);
      if (xoff < 0)
	f->size_hint_flags |= XNegative;
      if (yoff < 0)
	f->size_hint_flags |= YNegative;
      f->win_gravity = NorthWestGravity;
    }

  pwayl_calc_absolute_position (f);

  block_input ();
  if (change_gravity != 0)
    pwayl_update_subsurface_position (f);
  unblock_input ();
}

static Lisp_Object
pwayl_get_focus_frame (struct frame *f)
{
  struct frame *focus = FRAME_DISPLAY_INFO (f)->focus_frame;
  Lisp_Object lisp_focus = Qnil;
  if (focus)
    XSETFRAME (lisp_focus, focus);
  return lisp_focus;
}

static void
pwayl_focus_frame (struct frame *f, bool noactivate)
{
  if (!noactivate)
    {
      block_input ();
      pwayl_request_activation (f);
      unblock_input ();
    }
}

static void
pwayl_set_window_size (struct frame *f, bool change_gravity,
		    int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out && (out->surface_role == PWAYL_SURFACE_ROLE_SUBSURFACE
	      || out->surface_role == PWAYL_SURFACE_ROLE_POPUP))
    {
      bool was_mapped = out->surface_mapped;
      bool surface_stale = (width != out->applied_width
			    || height != out->applied_height);
      bool resized = false;

      block_input ();
      if (pwayl_apply_requested_child_size (f, width, height))
	{
	  resized = true;
	}
      unblock_input ();

      if (resized && was_mapped && surface_stale)
	{
	  block_input ();
	  pwayl_present_or_defer_frame (f);
	  unblock_input ();
	}
      return;
    }

  /* xdg-shell lets a floating client resize itself by attaching a
     buffer of a different size; adopt the Lisp-requested size as the
     configured size so `set-frame-size' and friends work.  */
  if (out && out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL
      && !out->toplevel_size_dictated && width > 0 && height > 0)
    {
      block_input ();
      out->configured_width = width;
      out->configured_height = height;
      pwayl_apply_configured_toplevel_size (f, true, true);
      if (out->surface_mapped)
	pwayl_present_or_defer_frame (f);
      unblock_input ();
      return;
    }

  /* While maximized/fullscreen/tiled the compositor dictates the surface
     size; re-assert it so an implied resize (e.g. when the default font
     is realized) can't shrink the frame away from the render buffer.
     Honour the requested size only before the first configure.  */
  if (!pwayl_apply_configured_toplevel_size (f, true, false))
    change_frame_size (f, width, height, false, true, false);
}

static void
pwayl_make_frame_invisible (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    {
      SET_FRAME_VISIBLE (f, 0);
      SET_FRAME_ICONIFIED (f, false);
      return;
    }

  if (out->display_info->highlight_frame == f)
    out->display_info->highlight_frame = NULL;

  block_input ();
  pwayl_destroy_frame_callback (out);
  pwayl_destroy_presentation_feedbacks (out);
  out->pending_present = false;
  pwayl_invalidate_presented_state (out);
  pwayl_note_full_damage (f);

  if (out->surface && out->surface_mapped)
    {
      struct frame *parent = FRAME_PARENT_FRAME (f);

      if (out->xdg_popup)
	{
	  /* Unmap per xdg-shell: attach a NULL buffer and commit, then
	     destroy the role object.  A re-show commits before the new
	     initial configure, which is a fatal 'unconfigured_buffer'
	     error on strict compositors if a buffer stayed attached.  */
	  wl_surface_attach (out->surface, NULL, 0, 0);
	  wl_surface_commit (out->surface);
	  xdg_popup_destroy (out->xdg_popup);
	  out->xdg_popup = NULL;
	  out->popup_grabbed = false;
	  out->popup_configure_seen = false;
	}
      else
	{
	  wl_surface_attach (out->surface, NULL, 0, 0);
	  wl_surface_commit (out->surface);
	  /* Destroy the toplevel role object like the popup branch
	     above: configure sequences for this mapping then land on a
	     dead proxy instead of being acked while unmapped (a fatal
	     error) or marking the surface configured, and re-creating
	     the role on remap makes every compositor start a fresh
	     initial-configure cycle (the GDK hide model).  */
	  if (out->xdg_toplevel)
	    {
	      if (out->toplevel_decoration)
		{
		  zxdg_toplevel_decoration_v1_destroy
		    (out->toplevel_decoration);
		  out->toplevel_decoration = NULL;
		}
	      xdg_toplevel_destroy (out->xdg_toplevel);
	      out->xdg_toplevel = NULL;
	      out->toplevel_configure_seen = false;
	    }
	}
      out->surface_mapped = false;
      out->surface_unmap_count++;
      if (out->xdg_surface)
	{
	  out->configured = false;
	  out->configured_width = 0;
	  out->configured_height = 0;
	}

      if (out->subsurface && parent && FRAME_LIVE_P (parent)
	  && FRAME_WL_SURFACE (parent))
	{
	  wl_surface_commit (FRAME_WL_SURFACE (parent));
	}

      pwayl_display_info_flush (out->display_info);
    }

  SET_FRAME_VISIBLE (f, 0);
  SET_FRAME_ICONIFIED (f, false);
  unblock_input ();
}

static bool
pwayl_remap_xdg_surface_if_needed (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out || !out->xdg_surface || out->configured)
    return true;

  if (FRAME_PARENT_FRAME (f) && FRAME_OVERRIDE_REDIRECT (f)
      && !out->xdg_popup)
    return true;

  /* Popups keep the synchronous path (created at present time).  */
  if (out->surface_role != PWAYL_SURFACE_ROLE_TOPLEVEL)
    return pwayl_commit_surface_wait_for_configure (out);

  /* Unmapping destroyed the toplevel role object; re-create it so the
     compositor starts a fresh initial-configure cycle.  */
  if (!out->xdg_toplevel && !pwayl_create_xdg_toplevel (f))
    return false;
  /* Re-elicit without blocking; present defers until reconfigured.  */
  pwayl_commit_surface_elicit_configure (out);
  return true;
}

static void
pwayl_make_frame_visible_invisible (struct frame *f, bool visible)
{
  if (visible)
    pwayl_make_frame_visible (f);
  else
    pwayl_make_frame_invisible (f);
}

/* Apply F's requested fullscreen state to its toplevel, mirroring pgtk's
   set_fullscreen_state.  xdg-shell has no half-tiled request, so the
   width/height variants are ignored as they are under GTK.  */
static void
pwayl_fullscreen (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!FRAME_VISIBLE_P (f) || !out->xdg_toplevel)
    return;

  block_input ();
  switch (f->want_fullscreen)
    {
    case FULLSCREEN_NONE:
      xdg_toplevel_unset_fullscreen (out->xdg_toplevel);
      xdg_toplevel_unset_maximized (out->xdg_toplevel);
      store_frame_param (f, Qfullscreen, Qnil);
      break;

    case FULLSCREEN_BOTH:
      xdg_toplevel_unset_maximized (out->xdg_toplevel);
      xdg_toplevel_set_fullscreen (out->xdg_toplevel, NULL);
      store_frame_param (f, Qfullscreen, Qfullboth);
      break;

    case FULLSCREEN_MAXIMIZED:
      xdg_toplevel_unset_fullscreen (out->xdg_toplevel);
      xdg_toplevel_set_maximized (out->xdg_toplevel);
      store_frame_param (f, Qfullscreen, Qmaximized);
      break;

    case FULLSCREEN_WIDTH:
    case FULLSCREEN_HEIGHT:
      break;
    }
  f->want_fullscreen = FULLSCREEN_NONE;
  pwayl_display_info_flush (out->display_info);
  unblock_input ();
}

void
pwayl_iconify_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (FRAME_DISPLAY_INFO (f)->highlight_frame == f)
    FRAME_DISPLAY_INFO (f)->highlight_frame = NULL;

  if (FRAME_ICONIFIED_P (f) || !out
      || out->surface_role != PWAYL_SURFACE_ROLE_TOPLEVEL)
    return;

  /* Minimizing needs a mapped toplevel, and unmapping destroys the
     xdg_toplevel role object; remap the frame first (X's map-as-iconic
     equivalent -- xdg-shell can only minimize a mapped window).  */
  if (!FRAME_VISIBLE_P (f))
    pwayl_make_frame_visible (f);
  if (!out->xdg_toplevel)
    return;

  block_input ();
  xdg_toplevel_set_minimized (out->xdg_toplevel);
  out->minimize_request_count++;
  out->minimize_requested = true;
  pwayl_display_info_flush (out->display_info);

  /* xdg-shell reports no minimized state back; trust the request (the
     pgtk model) so `frame-visible-p' returns `icon', and clear it when
     keyboard focus returns to the frame.  */
  SET_FRAME_VISIBLE (f, 0);
  SET_FRAME_ICONIFIED (f, true);
  {
    union buffered_input_event inev;

    EVENT_INIT (inev.ie);
    inev.ie.kind = ICONIFY_EVENT;
    XSETFRAME (inev.ie.frame_or_window, f);
    pwayl_evq_enqueue (&inev);
  }
  unblock_input ();
}

/* Destroy F's render target and entire Wayland surface stack, nulling each
   handle, then commit the old parent so a subsurface removal takes effect.
   Shared by pwayl_reparent_frame (which rebuilds against a new parent) and
   pwayl_destroy_window (which frees OUT next, so its nulls are moot but
   harmless).  A wl_surface's role -- and a wl_subsurface's parent -- are
   fixed for life, hence the whole stack must go, not just be mutated.  */
static void
pwayl_teardown_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct frame *parent = FRAME_PARENT_FRAME (f);
  struct wl_surface *parent_surface
    = (out->subsurface && parent && FRAME_LIVE_P (parent)
       ? FRAME_WL_SURFACE (parent) : NULL);

  pwayl_render_destroy_frame_target (f);
  out->applied_alpha_valid = false;
  out->opaque_region_set = out->blur_region_set = false;
  out->surface_regions_dirty = false;
  if (out->subsurface)
    { wl_subsurface_destroy (out->subsurface); out->subsurface = NULL; }
  if (out->xdg_popup)
    { xdg_popup_destroy (out->xdg_popup); out->xdg_popup = NULL; }
  if (out->toplevel_decoration)
    { zxdg_toplevel_decoration_v1_destroy (out->toplevel_decoration);
      out->toplevel_decoration = NULL; }
  if (out->background_effect)
    { ext_background_effect_surface_v1_destroy (out->background_effect);
      out->background_effect = NULL; }
  if (out->xdg_toplevel)
    { xdg_toplevel_destroy (out->xdg_toplevel); out->xdg_toplevel = NULL; }
  if (out->xdg_surface)
    { xdg_surface_destroy (out->xdg_surface); out->xdg_surface = NULL; }
  if (out->fractional_scale)
    { wp_fractional_scale_v1_destroy (out->fractional_scale);
      out->fractional_scale = NULL; }
  if (out->viewport)
    { wp_viewport_destroy (out->viewport); out->viewport = NULL; }
  if (out->surface)
    { wl_surface_destroy (out->surface); out->surface = NULL; }
  /* Commit the parent so the removal takes effect; a flush suffices (no
     reply needed, and a roundtrip here would stall redisplay).  */
  if (parent_surface)
    {
      wl_surface_commit (parent_surface);
      pwayl_display_info_flush (out->display_info);
    }
}

/* Reparent F to NEW_VALUE -- a live Wayland frame, or nil to detach F into a
   toplevel -- by tearing its surface stack down and rebuilding it against the
   new parent (see pwayl_teardown_surface), like pgtk_set_parent_frame rebuilds
   the GTK hierarchy.  FRAME_PARENT_FRAME is retargeted regardless; returns
   false only if the surface could not be recreated, leaving F surfaceless.  */
bool
pwayl_reparent_frame (struct frame *f, Lisp_Object new_value)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  bool was_visible = FRAME_VISIBLE_P (f);
  int width = max (FRAME_PIXEL_WIDTH (f), 1);
  int height = max (FRAME_PIXEL_HEIGHT (f), 1);
  bool ok;

  block_input ();
  if (out->display_info->highlight_frame == f)
    out->display_info->highlight_frame = NULL;
  pwayl_destroy_frame_callback (out);
  pwayl_destroy_presentation_feedbacks (out);
  pwayl_teardown_surface (f);

  /* Clear the per-generation surface state pwayl_make_surface expects fresh.
     It re-derives sizes, scale and role itself; only the mapping/config gates
     -- which would otherwise ack a stale compositor serial or skip the
     mandatory initial configure -- need clearing here.  */
  out->surface_role = PWAYL_SURFACE_ROLE_NONE;
  out->surface_mapped = false;
  out->surface_unmap_count++;
  out->pending_present = false;
  out->configured = false;
  out->configured_width = out->configured_height = 0;
  out->toplevel_configure_seen = false;
  out->popup_configure_seen = false;
  out->popup_grabbed = out->popup_grab_requested = out->popup_done = false;
  out->toplevel_size_dictated = false;
  out->decoration_mode = out->decoration_requested_mode = 0;
  out->decoration_configure_count = 0;
  pwayl_invalidate_presented_state (out);
  pwayl_note_full_damage (f);

  /* pwayl_make_surface reads FRAME_PARENT_FRAME to pick subsurface vs.
     toplevel and to locate the parent surface, so retarget first.  */
  fset_parent_frame (f, new_value);
  ok = pwayl_make_surface (f, width, height);
  unblock_input ();

  /* The rebuilt surface starts bufferless; a visible frame needs a present to
     remap (a hidden child frame stays hidden until it is shown).  */
  if (ok && was_visible)
    {
      SET_FRAME_GARBAGED (f);
      block_input ();
      pwayl_present_or_defer_frame (f);
      unblock_input ();
    }
  return ok;
}

void
pwayl_destroy_window (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  block_input ();
  if (out)
    {
      struct pwayl_display_info *dpyinfo = out->display_info;

      /* Free the realized faces (and their fonts/GCs) while the
	 backend output data they reference is still alive, as
	 pgtk_free_frame_resources does.  */
      free_frame_faces (f);

      if (dpyinfo->text_input_focus_surface == f)
	pwayl_text_input_focus_out (dpyinfo, f, dpyinfo->text_input_focus);
      if (dpyinfo->text_input_focus == f)
	pwayl_text_input_focus_out (dpyinfo, dpyinfo->text_input_focus_surface,
				    f);
      if (dpyinfo->text_input_pending_focus_surface == f
	  || dpyinfo->text_input_pending_focus == f)
	{
	  dpyinfo->text_input_pending_focus_surface = NULL;
	  dpyinfo->text_input_pending_focus = NULL;
	}
      if (dpyinfo->kbd_focus_surface == f)
	{
	  struct frame *focus = dpyinfo->kbd_focus;
	  dpyinfo->kbd_focus_surface = NULL;
	  dpyinfo->kbd_focus = NULL;
	  if (dpyinfo->focus_frame == focus)
	    dpyinfo->focus_frame = NULL;
	  if (dpyinfo->x_focus_frame == focus)
	    dpyinfo->x_focus_frame = NULL;
	  pwayl_keyboard_reset_state (dpyinfo);
	}
      if (dpyinfo->kbd_focus == f)
	{
	  dpyinfo->kbd_focus_surface = NULL;
	  dpyinfo->kbd_focus = NULL;
	  pwayl_keyboard_reset_state (dpyinfo);
	}
      if (dpyinfo->pointer_focus == f)
	dpyinfo->pointer_focus = NULL;
      if (dpyinfo->focus_frame == f)
	dpyinfo->focus_frame = NULL;
      if (dpyinfo->highlight_frame == f)
	dpyinfo->highlight_frame = NULL;
      if (dpyinfo->x_focus_frame == f)
	dpyinfo->x_focus_frame = NULL;
      if (dpyinfo->last_mouse_frame == f)
	dpyinfo->last_mouse_frame = NULL;
      if (dpyinfo->last_mouse_motion_frame == f)
	dpyinfo->last_mouse_motion_frame = NULL;
      if (dpyinfo->last_mouse_glyph_frame == f)
	dpyinfo->last_mouse_glyph_frame = NULL;
      /* A dead frame must not linger in the display-level mouse
	 highlight: a later clear_mouse_face would dereference it
	 (the pgtk_free_frame_resources model).  */
      if (f == dpyinfo->mouse_highlight.mouse_face_mouse_frame)
	reset_mouse_highlight (&dpyinfo->mouse_highlight);
      if (dpyinfo->dnd_frame == f)
	pwayl_selection_cancel_frame_dnd (dpyinfo, f);
      pwayl_activation_forget_frame (f);
      pwayl_destroy_frame_callback (out);
      pwayl_destroy_presentation_feedbacks (out);
      if (out->visible_bell_timer)
	{
	  cancel_atimer (out->visible_bell_timer);
	  out->visible_bell_timer = NULL;
	}
      pwayl_destroy_visible_bell_image (f);

      pwayl_teardown_surface (f);
      xfree (out->toplevel_title);
      pwayl_free_frame_cursors (out);
      xfree (out);
      FRAME_X_OUTPUT (f) = NULL;
    }
  unblock_input ();
}

static void
pwayl_delete_frame (struct frame *f)
{
  struct pwayl_display_info *dpyinfo
    = FRAME_X_OUTPUT (f) ? FRAME_DISPLAY_INFO (f) : NULL;

  pwayl_destroy_window (f);

  /* Balances the official-point increment in Fx_create_frame.  Frames
     abandoned mid-creation are freed by unwind_create_frame, which
     never reaches this hook.  */
  if (dpyinfo)
    dpyinfo->reference_count--;
}

/* ==========================================================================
   Frame visibility / mapping
   ========================================================================= */

void
pwayl_make_frame_visible (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  block_input ();
  if (!pwayl_remap_xdg_surface_if_needed (f))
    {
      unblock_input ();
      return;
    }
  /* xdg-shell offers no unset_minimized; a compositor deiconifies the
     toplevel when it is activated, so request activation if the frame
     is iconified, whether that was Emacs's own `iconify-frame' or a
     compositor-side minimize (titlebar button, taskbar).  */
  if (out && out->xdg_toplevel
      && (out->minimize_requested || FRAME_ICONIFIED_P (f)))
    pwayl_request_activation (f);
  SET_FRAME_VISIBLE (f, 1);
  SET_FRAME_ICONIFIED (f, false);
  /* xdg-shell discards all toplevel state on unmap, and the
     fullscreen hook cannot act on an invisible frame; re-assert the
     desired fullscreen/maximized state when (re)mapping (xterm's
     check-fullscreen-on-map model).  */
  if (out && out->xdg_toplevel && !out->surface_mapped)
    {
      if (f->want_fullscreen == FULLSCREEN_NONE)
	{
	  Lisp_Object fullscreen = get_frame_param (f, Qfullscreen);

	  if (EQ (fullscreen, Qfullboth) || EQ (fullscreen, Qfullscreen))
	    f->want_fullscreen = FULLSCREEN_BOTH;
	  else if (EQ (fullscreen, Qmaximized))
	    f->want_fullscreen = FULLSCREEN_MAXIMIZED;
	}
      if (f->want_fullscreen != FULLSCREEN_NONE)
	pwayl_fullscreen (f);
    }
  SET_FRAME_GARBAGED (f);
  if (out && out->display_info)
    pwayl_display_info_flush (out->display_info);
  unblock_input ();
}

/* ==========================================================================
   Redisplay interface
   ========================================================================= */

/* --- Skia drawing seam (some shared with skiafont.c) --------------------- */

/* Save the canvas state (so clipping can be undone) and return it.  The
   Wayland surface and canvas are created once in pwayl_make_surface, so this
   is far simpler than pgtk_begin_skia_clip (which also drives GTK's GL
   surface lifecycle).  */
/* Output scale of the frame currently being drawn, stashed here by
   pwayl_begin_skia_clip so pwayl_skia_set_clip_rectangles -- which only
   gets the canvas -- can round the clip out to whole device pixels.  */
static double pwayl_active_scale = 1.0;

emacs_skia_canvas_t *
pwayl_begin_skia_clip (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  emacs_skia_canvas_t *canvas = FRAME_SKIA_CANVAS (f);
  if (!canvas)
    return NULL;
  pwayl_finish_copy_batch (out);
  pwayl_active_scale = out->scale;
  if (!FRAME_SKIA_PAINT (f))
    FRAME_SKIA_PAINT (f) = emacs_skia_paint_create ();
  if (!FRAME_SKIA_PAINT (f))
    return NULL;
  if (out->skia.gl_context && out->skia.gl_state_dirty)
    {
      emacs_skia_gl_context_reset (out->skia.gl_context);
      out->skia.gl_state_dirty = false;
    }
  emacs_skia_canvas_save (canvas);
  return canvas;
}

static void
pwayl_mark_render_dirty (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out)
    out->render_dirty = true;
}

void
pwayl_end_skia_clip (struct frame *f)
{
  emacs_skia_canvas_t *canvas = FRAME_SKIA_CANVAS (f);
  if (canvas)
    emacs_skia_canvas_restore (canvas);
}

static unsigned int
pwayl_color_to_skia (unsigned long color, uint8_t alpha)
{
  return EMACS_SKIA_COLOR (alpha, RED_FROM_ULONG (color),
			   GREEN_FROM_ULONG (color), BLUE_FROM_ULONG (color));
}

static emacs_skia_rect_t
pwayl_skia_snap_rect (double scale, double left, double top,
		   double right, double bottom)
{
  emacs_skia_rect_t rect;

  rect.left = round (left * scale) / scale;
  rect.top = round (top * scale) / scale;
  rect.right = round (right * scale) / scale;
  rect.bottom = round (bottom * scale) / scale;
  return rect;
}

static bool
pwayl_skia_transform_identity_p (const double matrix[3][3])
{
  static const double identity[3][3] = {
    { 1.0, 0.0, 0.0 },
    { 0.0, 1.0, 0.0 },
    { 0.0, 0.0, 1.0 },
  };

  for (int row = 0; row < 3; row++)
    for (int col = 0; col < 3; col++)
      if (fabs (matrix[row][col] - identity[row][col]) > 1e-9)
	return false;

  return true;
}

static double
pwayl_skia_snap_coord (struct frame *f, double coord)
{
  double scale = FRAME_WL_OUTPUT (f)->scale;

  if (scale <= 0.0)
    return coord;

  return round (coord * scale) / scale;
}

static void
pwayl_skia_draw_snapped_rect (struct frame *f, emacs_skia_canvas_t *canvas,
			   double left, double top, double right,
			   double bottom)
{
  double scale = FRAME_WL_OUTPUT (f)->scale;

  if (scale <= 0.0)
    return;

  emacs_skia_rect_t rect = pwayl_skia_snap_rect (scale, left, top, right,
					      bottom);

  if (rect.right <= rect.left || rect.bottom <= rect.top)
    return;

  emacs_skia_canvas_draw_rect (canvas, &rect, FRAME_SKIA_PAINT (f));
}

static void
pwayl_skia_draw_snapped_hline_rect (struct frame *f,
				 emacs_skia_canvas_t *canvas,
				 double left, double top, double right,
				 double height)
{
  double scale = FRAME_WL_OUTPUT (f)->scale;

  if (scale <= 0.0 || height <= 0.0)
    return;

  int device_height = max (1, (int) round (height * scale));
  double snapped_left = round (left * scale) / scale;
  double snapped_top = round (top * scale) / scale;
  double snapped_right = round (right * scale) / scale;
  emacs_skia_rect_t rect;
  rect.left = (float) snapped_left;
  rect.top = (float) snapped_top;
  rect.right = (float) snapped_right;
  rect.bottom = (float) (snapped_top + (double) device_height / scale);

  if (rect.right <= rect.left || rect.bottom <= rect.top)
    return;

  emacs_skia_canvas_draw_rect (canvas, &rect, FRAME_SKIA_PAINT (f));
}

static double
pwayl_skia_device_pixel_size (struct frame *f, double size)
{
  double scale = FRAME_WL_OUTPUT (f)->scale;

  if (scale <= 0.0 || size <= 0.0)
    return size;

  return (double) max (1, (int) round (size * scale)) / scale;
}

static double
pwayl_skia_snap_stroke_center (struct frame *f, double center,
			    double stroke_width)
{
  double scale = FRAME_WL_OUTPUT (f)->scale;

  if (scale <= 0.0 || stroke_width <= 0.0)
    return center;

  int device_width = max (1, (int) round (stroke_width * scale));
  int device_top = (int) round ((center - stroke_width / 2.0) * scale);
  return ((double) device_top + device_width / 2.0) / scale;
}

static void
pwayl_fill_horizontal_decoration (struct frame *f, unsigned long color,
			       int x, int y, int width, int height)
{
  if (width <= 0 || height <= 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_skia_set_paint_color (f, color, false);
  pwayl_skia_draw_snapped_hline_rect (f, canvas, x, y, x + width, height);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

static bool
pwayl_rect_intersects_p (int ax, int ay, int aw, int ah,
		      int bx, int by, int bw, int bh)
{
  return (aw > 0 && ah > 0 && bw > 0 && bh > 0
	  && ax < bx + bw && bx < ax + aw
	  && ay < by + bh && by < ay + ah);
}

bool
pwayl_intersect_rects (int ax, int ay, int aw, int ah,
		    int bx, int by, int bw, int bh,
		    int *rx, int *ry, int *rw, int *rh)
{
  int x0 = max (ax, bx);
  int y0 = max (ay, by);
  int x1 = min (ax + aw, bx + bw);
  int y1 = min (ay + ah, by + bh);

  if (x1 <= x0 || y1 <= y0)
    return false;

  *rx = x0;
  *ry = y0;
  *rw = x1 - x0;
  *rh = y1 - y0;
  return true;
}

static void
pwayl_cursor_overlay_hide (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out)
    out->cursor_overlay_visible = false;
}

static void
pwayl_cursor_overlay_hide_if_intersects (struct frame *f,
				      int x, int y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (out && out->cursor_overlay_visible
      && pwayl_rect_intersects_p (x, y, width, height,
			       out->cursor_overlay_x,
			       out->cursor_overlay_y,
			       out->cursor_overlay_width,
			       out->cursor_overlay_height))
    out->cursor_overlay_visible = false;
}

static void
pwayl_row_clip_rect (struct window *w, struct glyph_row *row,
		  enum glyph_row_area area, XRectangle *rect)
{
  int window_x, window_y, window_width;

  window_box (w, area, &window_x, &window_y, &window_width, 0);
  rect->x = window_x;
  rect->y = WINDOW_TO_FRAME_PIXEL_Y (w, max (0, row->y));
  rect->y = max (rect->y, window_y);
  rect->width = window_width;
  rect->height = row->visible_height;
}

static void
pwayl_cursor_overlay_set (struct frame *f, enum text_cursor_kinds type,
		       unsigned long color, int x, int y,
		       int width, int height, int cursor_width,
		       const XRectangle *clip)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  out->cursor_overlay_visible = false;

  if (width <= 0 || height <= 0 || !clip
      || clip->width <= 0 || clip->height <= 0)
    return;

  out->cursor_overlay_visible = true;
  out->cursor_overlay_type = type;
  out->cursor_overlay_color = color;
  out->cursor_overlay_x = x;
  out->cursor_overlay_y = y;
  out->cursor_overlay_width = width;
  out->cursor_overlay_height = height;
  out->cursor_overlay_clip_x = clip->x;
  out->cursor_overlay_clip_y = clip->y;
  out->cursor_overlay_clip_width = clip->width;
  out->cursor_overlay_clip_height = clip->height;
  out->cursor_overlay_cursor_width = cursor_width;
}

void
pwayl_skia_set_paint_color (struct frame *f, unsigned long color,
			 bool respects_alpha_background)
{
  emacs_skia_paint_t *paint = FRAME_SKIA_PAINT (f);
  if (!paint)
    return;

  uint8_t a = (respects_alpha_background
	       ? (uint8_t) (f->alpha_background * 255.0) : 255);
  /* No image-shader/dash reset here (pgtk model): the only user that
     sets an image shader on the shared paint, the stipple branch of
     pwayl_fill_background_by_face_color, resets it itself, and nothing
     in this backend sets a dash (dashed underlines are drawn as
     discrete rectangles by pwayl_draw_dash).  */
  emacs_skia_paint_set_blend_mode (paint, respects_alpha_background
					  ? EMACS_SKIA_BLEND_SRC
					  : EMACS_SKIA_BLEND_SRC_OVER);
  emacs_skia_paint_set_stroke (paint, false);
  emacs_skia_paint_set_color (paint, pwayl_color_to_skia (color, a));
}

/* Clip CANVAS to the union of N rectangles.  Successive clipRect calls
   intersect, so multiple rectangles (the OVERLAPS case) go through a
   path to get union semantics.  */
static void
pwayl_skia_set_clip_rectangles (emacs_skia_canvas_t *canvas,
			     XRectangle *rectangles, int n)
{
  if (n <= 0)
    return;
  /* Snap each clip edge to the nearest whole device pixel.  On the scaled
     canvas a fractional clip edge clips the background fill mid-pixel;
     rounding the clip the same way as the fill (pwayl_fill_rectangle) makes
     them agree, so a redrawn row covers its cell exactly -- no excluded
     boundary row, and adjacent rows tile without gap or overlap.  */
  double s = pwayl_active_scale;
  if (n == 1)
    {
      emacs_skia_rect_t rect
	= pwayl_skia_snap_rect (s, rectangles[0].x, rectangles[0].y,
			     rectangles[0].x + rectangles[0].width,
			     rectangles[0].y + rectangles[0].height);
      emacs_skia_canvas_clip_rect (canvas, &rect);
    }
  else
    {
      emacs_skia_path_t *path = emacs_skia_path_create ();
      if (!path)
	return;
      for (int i = 0; i < n; i++)
	{
	  emacs_skia_rect_t rect
	    = pwayl_skia_snap_rect (s, rectangles[i].x, rectangles[i].y,
				 rectangles[i].x + rectangles[i].width,
				 rectangles[i].y + rectangles[i].height);
	  emacs_skia_path_add_rect (path, &rect);
	}
      emacs_skia_canvas_clip_path (canvas, path);
      emacs_skia_path_destroy (path);
    }
}

void
pwayl_skia_set_glyph_string_clipping (struct glyph_string *s,
				   emacs_skia_canvas_t *canvas)
{
  XRectangle r[2];
  int n = get_glyph_string_clip_rects (s, r, 2);
  if (n > 0)
    pwayl_skia_set_clip_rectangles (canvas, r, n);
}

static void
pwayl_skia_set_glyph_string_clipping_exactly (struct glyph_string *src,
					   struct glyph_string *dst,
					   emacs_skia_canvas_t *canvas)
{
  dst->clip[0].x = src->x;
  dst->clip[0].y = src->y;
  dst->clip[0].width = src->width;
  dst->clip[0].height = src->height;
  dst->num_clips = 1;

  pwayl_skia_set_clip_rectangles (canvas, dst->clip, 1);
}

static void
pwayl_skia_clip_to_row (struct window *w, struct glyph_row *row,
		     enum glyph_row_area area, emacs_skia_canvas_t *canvas)
{
  XRectangle rect;

  pwayl_row_clip_rect (w, row, area, &rect);
  pwayl_skia_set_clip_rectangles (canvas, &rect, 1);
}

/* RIF:
   Compute left and right overhang of glyph string S.  */
static void
pwayl_compute_glyph_string_overhangs (struct glyph_string *s)
{
  if (s->cmp == NULL
      && (s->first_glyph->type == CHAR_GLYPH
	  || s->first_glyph->type == COMPOSITE_GLYPH))
    {
      struct font_metrics metrics;

      if (s->first_glyph->type == CHAR_GLYPH)
	{
	  unsigned *code = alloca (sizeof (unsigned) * s->nchars);
	  struct font *font = s->font;

	  for (int i = 0; i < s->nchars; i++)
	    code[i] = s->char2b[i];
	  font->driver->text_extents (font, code, s->nchars, &metrics);
	}
      else
	{
	  Lisp_Object gstring = composition_gstring_from_id (s->cmp_id);

	  composition_gstring_width (gstring, s->cmp_from, s->cmp_to,
				     &metrics);
	}

      s->right_overhang = (metrics.rbearing > metrics.width
			   ? metrics.rbearing - metrics.width
			   : 0);
      s->left_overhang = metrics.lbearing < 0 ? -metrics.lbearing : 0;
    }
  else if (s->cmp)
    {
      s->right_overhang = s->cmp->rbearing - s->cmp->pixel_width;
      s->left_overhang = -s->cmp->lbearing;
    }
}

static void
pwayl_glyph_string_damage_rect (int x, int y, int width, int height,
			     int left_overhang, int right_overhang,
			     int *damage_x, int *damage_y,
			     int *damage_width, int *damage_height)
{
  left_overhang = max (0, left_overhang);
  right_overhang = max (0, right_overhang);

  *damage_x = x - left_overhang;
  *damage_y = y;
  *damage_width = max (0, width) + left_overhang + right_overhang;
  *damage_height = height;
}

/* --- Rectangle fills ----------------------------------------------------- */

static void
pwayl_fill_rectangle (struct frame *f, unsigned long color, int x, int y,
		   int width, int height, bool respect_alpha_background)
{
  if (width <= 0 || height <= 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  pwayl_skia_set_paint_color (f, color, respect_alpha_background);
  /* Snap the rectangle to the device-pixel grid.  Under a fractional scale
     an edge at a fractional device row leaves that row only partly covered,
     exposing stale pixels (e.g. the edges of a cursor the cursor has moved
     away from) until the next full redraw.  Rounding each edge the way Skia
     rounds the clip makes fills tile exactly and cover their cells fully.  */
  pwayl_skia_draw_snapped_rect (f, canvas, x, y, x + width, y + height);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

static void
pwayl_draw_rectangle (struct frame *f, unsigned long color, int x, int y,
		   int width, int height, bool respect_alpha_background)
{
  if (width < 0 || height < 0)
    return;

  /* Skia strokes are antialiased and, with the fractional-scale canvas
     transform, their half-pixel edges can land between device pixels.
     Draw rectangle outlines as filled snapped edges instead, matching the
     X rectangle's inclusive right/bottom edge without leaving stale cursor
     pixels behind after incremental redisplay.  */
  pwayl_fill_rectangle (f, color, x, y, width + 1, 1,
		     respect_alpha_background);
  if (height > 0)
    pwayl_fill_rectangle (f, color, x, y + height, width + 1, 1,
		       respect_alpha_background);
  pwayl_fill_rectangle (f, color, x, y, 1, height + 1,
		     respect_alpha_background);
  if (width > 0)
    pwayl_fill_rectangle (f, color, x + width, y, 1, height + 1,
		       respect_alpha_background);
}

/* --- Glyph string background + GC ---------------------------------------- */

static void
pwayl_clear_glyph_string_rect (struct glyph_string *s, int x, int y,
			    int w, int h)
{
  pwayl_fill_rectangle (s->f, s->xgcv.background, x, y, w, h,
		     s->hl != DRAW_CURSOR);
}

static void
pwayl_fill_background_by_face_color (struct frame *f, struct face *face,
				  unsigned long background, int x, int y,
				  int width, int height)
{
  struct pwayl_bitmap_record *stipple = NULL;

  if (face->stipple == 0)
    {
      pwayl_fill_rectangle (f, background, x, y, width, height, true);
      return;
    }

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  emacs_skia_paint_t *paint = FRAME_SKIA_PAINT (f);
  emacs_skia_rect_t rect
    = pwayl_skia_snap_rect (FRAME_WL_OUTPUT (f)->scale,
			 x, y, x + width, y + height);

  emacs_skia_canvas_save (canvas);
  emacs_skia_canvas_clip_rect (canvas, &rect);

  pwayl_skia_set_paint_color (f, background, true);
  emacs_skia_canvas_draw_rect (canvas, &rect, paint);

  if (face->stipple > 0
      && face->stipple <= FRAME_DISPLAY_INFO (f)->bitmaps_last)
    stipple = &FRAME_DISPLAY_INFO (f)->bitmaps[face->stipple - 1];
  if (stipple && stipple->skia_image)
    {
      pwayl_skia_set_paint_color (f, face->foreground, true);
      emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC_OVER);
      emacs_skia_paint_set_image_shader (paint, stipple->skia_image);
      emacs_skia_canvas_draw_rect (canvas, &rect, paint);
      emacs_skia_paint_set_image_shader (paint, NULL);
    }

  emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC_OVER);
  emacs_skia_canvas_restore (canvas);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

static void
pwayl_fill_background_by_face (struct frame *f, struct face *face, int x,
			    int y, int width, int height)
{
  pwayl_fill_background_by_face_color (f, face, face->background, x, y,
				    width, height);
}

static void
pwayl_draw_glyph_string_bg_rect (struct glyph_string *s, int x, int y,
			      int w, int h)
{
  if (s->stippled_p)
    pwayl_fill_background_by_face (s->f, s->face, x, y, w, h);
  else
    pwayl_clear_glyph_string_rect (s, x, y, w, h);
}

static void
pwayl_draw_glyph_string_background (struct glyph_string *s, bool force_p)
{
  if (!s->background_filled_p)
    {
      int box_line_width = max (s->face->box_horizontal_line_width, 0);

      if (s->stippled_p)
	{
	  pwayl_draw_glyph_string_bg_rect (s, s->x, s->y + box_line_width,
					s->background_width,
					s->height - 2 * box_line_width);
	  s->background_filled_p = true;
	}
      else if (FONT_HEIGHT (s->font) < s->height - 2 * box_line_width
	  || FONT_TOO_HIGH (s->font) || s->font_not_found_p
	  || s->extends_to_end_of_line_p || force_p)
	{
	  pwayl_draw_glyph_string_bg_rect (s, s->x, s->y + box_line_width,
					s->background_width,
					s->height - 2 * box_line_width);
	  s->background_filled_p = true;
	}
    }
}

static void
pwayl_set_cursor_gc (struct glyph_string *s)
{
  unsigned long cursor = FRAME_X_OUTPUT (s->f)->cursor_color;

  if (s->font == FRAME_FONT (s->f)
      && s->face->background == FRAME_BACKGROUND_PIXEL (s->f)
      && s->face->foreground == FRAME_FOREGROUND_PIXEL (s->f)
      && !s->cmp)
    {
      s->xgcv.background = cursor;
      s->xgcv.foreground = FRAME_X_OUTPUT (s->f)->cursor_foreground_color;
    }
  else
    {
      Emacs_GC xgcv;
      xgcv.background = cursor;
      xgcv.foreground = s->face->background;
      if (xgcv.foreground == xgcv.background)
	xgcv.foreground = s->face->foreground;
      if (xgcv.foreground == xgcv.background)
	xgcv.foreground = FRAME_X_OUTPUT (s->f)->cursor_foreground_color;
      if (xgcv.foreground == xgcv.background)
	xgcv.foreground = s->face->foreground;
      if (xgcv.background == s->face->background
	  && xgcv.foreground == s->face->foreground)
	{
	  xgcv.background = s->face->foreground;
	  xgcv.foreground = s->face->background;
	}
      s->xgcv = xgcv;
    }
}

static void
pwayl_set_glyph_string_gc (struct glyph_string *s)
{
  prepare_face_for_display (s->f, s->face);

  switch (s->hl)
    {
    case DRAW_NORMAL_TEXT:
    case DRAW_INVERSE_VIDEO:
    case DRAW_MOUSE_FACE:
    case DRAW_IMAGE_RAISED:
    case DRAW_IMAGE_SUNKEN:
      s->xgcv.foreground = s->face->foreground;
      s->xgcv.background = s->face->background;
      s->stippled_p = s->face->stipple != 0;
      break;
    case DRAW_CURSOR:
      pwayl_set_cursor_gc (s);
      s->stippled_p = false;
      break;
    default:
      emacs_abort ();
    }
}

/* --- Glyph string foreground --------------------------------------------- */

static void
pwayl_draw_glyph_string_foreground (struct glyph_string *s)
{
  int i, x;

  if (s->face->box != FACE_NO_BOX && s->first_glyph->left_box_line_p)
    x = s->x + max (s->face->box_vertical_line_width, 0);
  else
    x = s->x;

  if (s->font_not_found_p)
    {
      /* Draw a hollow box for each glyph of a missing font.  */
      for (i = 0; i < s->nchars; ++i)
	{
	  struct glyph *g = s->first_glyph + i;
	  pwayl_draw_rectangle (s->f, s->face->foreground, x, s->y,
			     g->pixel_width - 1, s->height - 1, false);
	  x += g->pixel_width;
	}
    }
  else
    {
      struct font *font = s->font;
      int boff = font->baseline_offset;
      int y;

      if (font->vertical_centering)
	boff = VCENTER_BASELINE_OFFSET (font, s->f) - boff;

      y = s->ybase - boff;
      if (s->for_overlaps || (s->background_filled_p && s->hl != DRAW_CURSOR))
	font->driver->draw (s, 0, s->nchars, x, y, false);
      else
	font->driver->draw (s, 0, s->nchars, x, y, true);
      if (s->face->overstrike)
	font->driver->draw (s, 0, s->nchars, x + 1, y, false);
    }
}

/* Draw the foreground of composite glyph string S (used by the harfbuzz
   font driver for automatic compositions, i.e. ordinary shaped text).  */
static void
pwayl_draw_composite_glyph_string_foreground (struct glyph_string *s)
{
  int i, j, x;
  struct font *font = s->font;

  if (s->face && s->face->box != FACE_NO_BOX
      && s->first_glyph->left_box_line_p)
    x = s->x + max (s->face->box_vertical_line_width, 0);
  else
    x = s->x;

  if (s->font_not_found_p)
    {
      if (s->cmp_from == 0)
	pwayl_draw_rectangle (s->f, s->face->foreground, x, s->y,
			   s->width - 1, s->height - 1, false);
    }
  else if (!s->first_glyph->u.cmp.automatic)
    {
      int y = s->ybase;

      for (i = 0, j = s->cmp_from; i < s->nchars; i++, j++)
	if (COMPOSITION_GLYPH (s->cmp, j) != '\t')
	  {
	    int xx = x + s->cmp->offsets[j * 2];
	    int yy = y - s->cmp->offsets[j * 2 + 1];

	    font->driver->draw (s, j, j + 1, xx, yy, false);
	    if (s->face->overstrike)
	      font->driver->draw (s, j, j + 1, xx + 1, yy, false);
	  }
    }
  else
    {
      Lisp_Object gstring = composition_gstring_from_id (s->cmp_id);
      Lisp_Object glyph;
      int y = s->ybase;
      int width = 0;

      for (i = j = s->cmp_from; i < s->cmp_to; i++)
	{
	  glyph = LGSTRING_GLYPH (gstring, i);
	  if (NILP (LGLYPH_ADJUSTMENT (glyph)))
	    width += LGLYPH_WIDTH (glyph);
	  else
	    {
	      int xoff, yoff, wadjust;

	      if (j < i)
		{
		  font->driver->draw (s, j, i, x, y, false);
		  if (s->face->overstrike)
		    font->driver->draw (s, j, i, x + 1, y, false);
		  x += width;
		}
	      xoff = LGLYPH_XOFF (glyph);
	      yoff = LGLYPH_YOFF (glyph);
	      wadjust = LGLYPH_WADJUST (glyph);
	      font->driver->draw (s, i, i + 1, x + xoff, y + yoff, false);
	      if (s->face->overstrike)
		font->driver->draw (s, i, i + 1, x + xoff + 1, y + yoff,
				    false);
	      x += wadjust;
	      j = i + 1;
	      width = 0;
	    }
	}
      if (j < i)
	{
	  font->driver->draw (s, j, i, x, y, false);
	  if (s->face->overstrike)
	    font->driver->draw (s, j, i, x + 1, y, false);
	}
    }
}

/* --- Mouse-face GC (used by stretch cursor clearing) --------------------- */

/* Set S->xgcv for drawing the mouse-face highlight.  Unlike X/pgtk this
   allocates no resources; it only updates the foreground/background pixels
   in S->xgcv.  Mirrors pgtk_set_mouse_face_gc.  */
static void
pwayl_set_mouse_face_gc (struct glyph_string *s)
{
  prepare_face_for_display (s->f, s->face);

  s->xgcv.foreground = s->face->foreground;
  s->xgcv.background = s->face->background;
}

/* --- Stretch glyphs (whitespace / tabs / end of line) -------------------- */

static void
pwayl_draw_stretch_glyph_string (struct glyph_string *s)
{
  eassert (s->first_glyph->type == STRETCH_GLYPH);

  if (s->hl == DRAW_CURSOR && !x_stretch_cursor_p)
    {
      /* If `x-stretch-cursor' is nil, don't draw a block cursor as wide
	 as the stretch glyph.  */
      int width, background_width = s->background_width;
      int x = s->x;

      if (!s->row->reversed_p)
	{
	  int left_x = window_box_left_offset (s->w, TEXT_AREA);

	  if (x < left_x)
	    {
	      background_width -= left_x - x;
	      x = left_x;
	    }
	}
      else
	{
	  /* In R2L rows, draw the cursor on the right edge of the stretch
	     glyph.  */
	  int right_x = window_box_right (s->w, TEXT_AREA);

	  if (x + background_width > right_x)
	    background_width -= x - right_x;
	  x += background_width;
	}
      width = min (FRAME_COLUMN_WIDTH (s->f), background_width);
      if (s->row->reversed_p)
	x -= width;

      /* Draw cursor.  */
      pwayl_draw_glyph_string_bg_rect (s, x, s->y, width, s->height);

      /* Clear rest using the GC of the original non-cursor face.  */
      if (width < background_width)
	{
	  int y = s->y;
	  int w = background_width - width, h = s->height;
	  XRectangle r;
	  unsigned long color;

	  if (!s->row->reversed_p)
	    x += width;
	  else
	    x = s->x;
	  if (s->row->mouse_face_p && cursor_in_mouse_face_p (s->w))
	    {
	      pwayl_set_mouse_face_gc (s);
	      color = s->xgcv.foreground;
	    }
	  else
	    color = s->face->background;

	  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
	  if (!canvas)
	    return;

	  get_glyph_string_clip_rect (s, &r);
	  pwayl_skia_set_clip_rectangles (canvas, &r, 1);

	  if (s->face->stipple)
	    pwayl_fill_background_by_face (s->f, s->face, x, y, w, h);
	  else
	    pwayl_fill_rectangle (s->f, color, x, y, w, h, true);

	  pwayl_end_skia_clip (s->f);
	}
    }
  else if (!s->background_filled_p)
    {
      int background_width = s->background_width;
      int x = s->x, text_left_x = window_box_left (s->w, TEXT_AREA);

      /* Don't draw into left fringe or scrollbar area except for header
	 line and mode line.  */
      if (s->area == TEXT_AREA && x < text_left_x && !s->row->mode_line_p)
	{
	  background_width -= text_left_x - x;
	  x = text_left_x;
	}

      if (background_width > 0)
	pwayl_draw_glyph_string_bg_rect (s, x, s->y, background_width,
					 s->height);
    }

  s->background_filled_p = true;
}

/* --- 3D / simple box and relief ------------------------------------------ */

/* Indices into the corner mask used by pwayl_erase_corners_for_relief; the
   comments give the angular range each corner covers (degrees, clockwise
   from +x).  Mirrors the local enum in pgtkterm.c.  */
enum corners
{
  CORNER_BOTTOM_RIGHT,		/* 0 -> 90 */
  CORNER_BOTTOM_LEFT,		/* 90 -> 180 */
  CORNER_TOP_LEFT,		/* 180 -> 270 */
  CORNER_TOP_RIGHT,		/* 270 -> 360 */
  CORNER_LAST
};

/* Fill a trapezoid (the mitred end of a relief line) with COLOR.  */
static void
pwayl_fill_trapezoid_for_relief (struct frame *f, unsigned long color, int x,
			      int y, int width, int height, int top_p)
{
  if (width <= 0 || height <= 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  emacs_skia_path_t *path = emacs_skia_path_create ();
  if (!path)
    {
      pwayl_end_skia_clip (f);
      return;
    }

  pwayl_skia_set_paint_color (f, color, false);

  emacs_skia_path_move_to (path, top_p ? x : x + height, y);
  emacs_skia_path_line_to (path, x, y + height);
  emacs_skia_path_line_to (path, top_p ? x + width - height : x + width,
			   y + height);
  emacs_skia_path_line_to (path, x + width, y);
  emacs_skia_canvas_draw_path (canvas, path, FRAME_SKIA_PAINT (f));
  emacs_skia_path_destroy (path);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

/* Erase the rounded corners of a relief box by filling them with COLOR,
   clipped to arcs so the relief lines look mitred.  */
static void
pwayl_erase_corners_for_relief (struct frame *f, unsigned long color, int x,
			     int y, int width, int height, double radius,
			     double margin, int corners)
{
  if (width <= 0 || height <= 0 || radius <= 0.0 || corners == 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  emacs_skia_path_t *clip_path = emacs_skia_path_create ();
  int i;
  if (!clip_path)
    {
      pwayl_end_skia_clip (f);
      return;
    }

  /* Build a clipping path from the corner arcs.  */
  for (i = 0; i < CORNER_LAST; i++)
    if (corners & (1 << i))
      {
	double xm, ym, xc, yc;
	emacs_skia_rect_t oval;

	if (i == CORNER_TOP_LEFT || i == CORNER_BOTTOM_LEFT)
	  xm = x - margin, xc = xm + radius;
	else
	  xm = x + width + margin, xc = xm - radius;
	if (i == CORNER_TOP_LEFT || i == CORNER_TOP_RIGHT)
	  ym = y - margin, yc = ym + radius;
	else
	  ym = y + height + margin, yc = ym - radius;

	xm = pwayl_skia_snap_coord (f, xm);
	ym = pwayl_skia_snap_coord (f, ym);
	emacs_skia_path_move_to (clip_path, xm, ym);
	/* Arc bounding box.  */
	oval.left = pwayl_skia_snap_coord (f, xc - radius);
	oval.top = pwayl_skia_snap_coord (f, yc - radius);
	oval.right = pwayl_skia_snap_coord (f, xc + radius);
	oval.bottom = pwayl_skia_snap_coord (f, yc + radius);
	/* i * 90 degrees, sweeping 90 degrees.  */
	emacs_skia_path_arc_to (clip_path, &oval, i * 90.0, 90.0, false);
      }

  emacs_skia_canvas_save (canvas);
  emacs_skia_canvas_clip_path (canvas, clip_path);
  pwayl_skia_set_paint_color (f, color, false);
  pwayl_skia_draw_snapped_rect (f, canvas, x, y, x + width, y + height);
  emacs_skia_canvas_restore (canvas);
  emacs_skia_path_destroy (clip_path);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

/* Pixel-color helpers needed by relief shading.  In this backend a pixel
   is already 0xRRGGBB, so pwayl_query_color just expands it into a 16-bit
   Emacs_Color (mirroring pwayl_query_colors); no server round-trip.  */
static void
pwayl_query_color (struct frame *f, Emacs_Color *color)
{
  unsigned long pixel = color->pixel;
  color->red = RED_FROM_ULONG (pixel) * 257;
  color->green = GREEN_FROM_ULONG (pixel) * 257;
  color->blue = BLUE_FROM_ULONG (pixel) * 257;
}

/* See pgtk_compute_lighter_color: brighten/darken *PIXEL by FACTOR, with
   an additive DELTA boost for dark colors so the relief stays visible.  */
#define HIGHLIGHT_COLOR_DARK_BOOST_LIMIT 48000

static void
pwayl_compute_lighter_color (struct frame *f, unsigned long *pixel,
			  double factor, int delta)
{
  Emacs_Color color, new;
  long bright;

  /* Get RGB color values.  */
  color.pixel = *pixel;
  pwayl_query_color (f, &color);

  /* Change RGB values by specified FACTOR.  Avoid overflow!  */
  eassert (factor >= 0);
  new.red = min (0xffff, factor * color.red);
  new.green = min (0xffff, factor * color.green);
  new.blue = min (0xffff, factor * color.blue);

  /* Calculate brightness of COLOR.  */
  bright = (2 * color.red + 3 * color.green + color.blue) / 6;

  /* We only boost colors that are darker than
     HIGHLIGHT_COLOR_DARK_BOOST_LIMIT.  */
  if (bright < HIGHLIGHT_COLOR_DARK_BOOST_LIMIT)
    {
      /* How far below the limit this color is (0 - 1, 1 being darker).  */
      double dimness = 1 - (double) bright / HIGHLIGHT_COLOR_DARK_BOOST_LIMIT;
      /* The additive adjustment.  */
      int min_delta = delta * dimness * factor / 2;

      if (factor < 1)
	{
	  new.red = max (0, new.red - min_delta);
	  new.green = max (0, new.green - min_delta);
	  new.blue = max (0, new.blue - min_delta);
	}
      else
	{
	  new.red = min (0xffff, min_delta + new.red);
	  new.green = min (0xffff, min_delta + new.green);
	  new.blue = min (0xffff, min_delta + new.blue);
	}
    }

  new.pixel = (new.red >> 8 << 16 | new.green >> 8 << 8 | new.blue >> 8);

  if (new.pixel == *pixel)
    {
      /* If we end up with the same color as before, try adding delta to
	 the RGB values.  */
      new.red = min (0xffff, delta + color.red);
      new.green = min (0xffff, delta + color.green);
      new.blue = min (0xffff, delta + color.blue);
      new.pixel = (new.red >> 8 << 16 | new.green >> 8 << 8 | new.blue >> 8);
    }

  *pixel = new.pixel;
}

/* Compute one relief color (RELIEF) from the cached relief background,
   shaded by FACTOR/DELTA, falling back to DEFAULT_PIXEL.  */
static void
pwayl_setup_relief_color (struct frame *f, struct pwayl_relief *relief,
		       double factor, int delta, unsigned long default_pixel)
{
  Emacs_GC xgcv;
  struct pwayl_frame_output *di = FRAME_X_OUTPUT (f);
  unsigned long pixel;
  unsigned long background = di->relief_background;

  xgcv.foreground = default_pixel;
  pixel = background;
  pwayl_compute_lighter_color (f, &pixel, factor, delta);
  xgcv.foreground = pixel;

  relief->xgcv = xgcv;
}

/* Set up the white/black relief colors for glyph string S, recomputing
   them only when the relevant background changes.  */
static void
pwayl_setup_relief_colors (struct glyph_string *s)
{
  struct pwayl_frame_output *di = FRAME_X_OUTPUT (s->f);
  unsigned long color;

  if (s->face->use_box_color_for_shadows_p)
    color = s->face->box_color;
  else if (s->first_glyph->type == IMAGE_GLYPH && s->img->pixmap
	   && !IMAGE_BACKGROUND_TRANSPARENT (s->img, s->f, 0))
    color = IMAGE_BACKGROUND (s->img, s->f, 0);
  else
    /* Get the background color of the face.  */
    color = s->xgcv.background;

  if (!di->relief_background_valid_p || di->relief_background != color)
    {
      di->relief_background_valid_p = true;
      di->relief_background = color;
      pwayl_setup_relief_color (s->f, &di->white_relief, 1.2, 0x8000,
			     WHITE_PIX_DEFAULT (s->f));
      pwayl_setup_relief_color (s->f, &di->black_relief, 0.6, 0x4000,
			     BLACK_PIX_DEFAULT (s->f));
    }
}

/* Draw a 3D relief box around the rectangle (LEFT_X, TOP_Y)-(RIGHT_X,
   BOTTOM_Y) of frame F.  */
static void
pwayl_draw_relief_rect (struct frame *f, int left_x, int top_y, int right_x,
		     int bottom_y, int hwidth, int vwidth, bool raised_p,
		     bool top_p, bool bot_p, bool left_p, bool right_p,
		     XRectangle *clip_rect)
{
  unsigned long top_left_color, bottom_right_color;
  int corners = 0;

  if (raised_p)
    {
      top_left_color = FRAME_X_OUTPUT (f)->white_relief.xgcv.foreground;
      bottom_right_color = FRAME_X_OUTPUT (f)->black_relief.xgcv.foreground;
    }
  else
    {
      top_left_color = FRAME_X_OUTPUT (f)->black_relief.xgcv.foreground;
      bottom_right_color = FRAME_X_OUTPUT (f)->white_relief.xgcv.foreground;
    }

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  pwayl_skia_set_clip_rectangles (canvas, clip_rect, 1);

  if (left_p)
    {
      pwayl_fill_rectangle (f, top_left_color, left_x, top_y, vwidth,
			 bottom_y + 1 - top_y, false);
      if (top_p)
	corners |= 1 << CORNER_TOP_LEFT;
      if (bot_p)
	corners |= 1 << CORNER_BOTTOM_LEFT;
    }
  if (right_p)
    {
      pwayl_fill_rectangle (f, bottom_right_color, right_x + 1 - vwidth, top_y,
			 vwidth, bottom_y + 1 - top_y, false);
      if (top_p)
	corners |= 1 << CORNER_TOP_RIGHT;
      if (bot_p)
	corners |= 1 << CORNER_BOTTOM_RIGHT;
    }
  if (top_p)
    {
      if (!right_p)
	pwayl_fill_rectangle (f, top_left_color, left_x, top_y,
			   right_x + 1 - left_x, hwidth, false);
      else
	pwayl_fill_trapezoid_for_relief (f, top_left_color, left_x, top_y,
				      right_x + 1 - left_x, hwidth, 1);
    }
  if (bot_p)
    {
      if (!left_p)
	pwayl_fill_rectangle (f, bottom_right_color, left_x,
			   bottom_y + 1 - hwidth, right_x + 1 - left_x,
			   hwidth, false);
      else
	pwayl_fill_trapezoid_for_relief (f, bottom_right_color, left_x,
				      bottom_y + 1 - hwidth,
				      right_x + 1 - left_x, hwidth, 0);
    }
  if (left_p && vwidth > 1)
    pwayl_fill_rectangle (f, bottom_right_color, left_x, top_y, 1,
		       bottom_y + 1 - top_y, false);
  if (top_p && hwidth > 1)
    pwayl_fill_rectangle (f, bottom_right_color, left_x, top_y,
		       right_x + 1 - left_x, 1, false);
  if (corners)
    pwayl_erase_corners_for_relief (f, FRAME_BACKGROUND_PIXEL (f), left_x,
				    top_y, right_x - left_x + 1,
				    bottom_y - top_y + 1, 6,
				 1, corners);

  pwayl_end_skia_clip (f);
}

/* Draw a simple (flat) box around glyph string S.  */
static void
pwayl_draw_box_rect (struct glyph_string *s, int left_x, int top_y,
		  int right_x, int bottom_y, int hwidth, int vwidth,
		  bool left_p,
		  bool right_p, XRectangle *clip_rect)
{
  unsigned long foreground_backup;

  foreground_backup = s->xgcv.foreground;
  s->xgcv.foreground = s->face->box_color;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
  if (!canvas)
    {
      s->xgcv.foreground = foreground_backup;
      return;
    }
  pwayl_skia_set_clip_rectangles (canvas, clip_rect, 1);

  /* Top.  */
  pwayl_fill_rectangle (s->f, s->xgcv.foreground, left_x, top_y,
		     right_x - left_x + 1, hwidth, false);

  /* Left.  */
  if (left_p)
    pwayl_fill_rectangle (s->f, s->xgcv.foreground, left_x, top_y, vwidth,
		       bottom_y - top_y + 1, false);

  /* Bottom.  */
  pwayl_fill_rectangle (s->f, s->xgcv.foreground, left_x,
			bottom_y - hwidth + 1, right_x - left_x + 1, hwidth,
			false);

  /* Right.  */
  if (right_p)
    pwayl_fill_rectangle (s->f, s->xgcv.foreground, right_x - vwidth + 1,
			  top_y, vwidth, bottom_y - top_y + 1, false);

  s->xgcv.foreground = foreground_backup;

  pwayl_end_skia_clip (s->f);
}

/* Draw a box (simple or 3D relief) around glyph string S.  */
static void
pwayl_draw_glyph_string_box (struct glyph_string *s)
{
  int hwidth, vwidth, left_x, right_x, top_y, bottom_y, last_x;
  bool raised_p, left_p, right_p;
  struct glyph *last_glyph;
  XRectangle clip_rect;

  last_x = ((s->row->full_width_p && !s->w->pseudo_window_p)
	    ? WINDOW_RIGHT_EDGE_X (s->w)
	    : window_box_right (s->w, s->area));

  /* The glyph that may have a right box line.  */
  last_glyph = (s->cmp || s->img ? s->first_glyph
		: s->first_glyph + s->nchars - 1);

  vwidth = eabs (s->face->box_vertical_line_width);
  hwidth = eabs (s->face->box_horizontal_line_width);
  raised_p = s->face->box == FACE_RAISED_BOX;
  left_x = s->x;
  right_x = (s->row->full_width_p && s->extends_to_end_of_line_p
	     ? last_x - 1
	     : min (last_x, s->x + s->background_width) - 1);
  top_y = s->y;
  bottom_y = top_y + s->height - 1;

  left_p = (s->first_glyph->left_box_line_p
	    || (s->hl == DRAW_MOUSE_FACE
		&& (s->prev == NULL || s->prev->hl != s->hl)));
  right_p = (last_glyph->right_box_line_p
	     || (s->hl == DRAW_MOUSE_FACE
		 && (s->next == NULL || s->next->hl != s->hl)));

  get_glyph_string_clip_rect (s, &clip_rect);

  if (s->face->box == FACE_SIMPLE_BOX)
    pwayl_draw_box_rect (s, left_x, top_y, right_x, bottom_y, hwidth, vwidth,
		      left_p, right_p, &clip_rect);
  else
    {
      pwayl_setup_relief_colors (s);
      pwayl_draw_relief_rect (s->f, left_x, top_y, right_x, bottom_y, hwidth,
			   vwidth, raised_p, true, true, left_p, right_p,
			   &clip_rect);
    }
}

/* --- Underline / overline / strike-through ------------------------------- */

/* Draw a wavy horizontal line of WIDTH x HEIGHT at (X, Y) with COLOR,
   using a polyline whose zig-zag period is 2*WAVE_LENGTH.  */
static void
pwayl_draw_horizontal_wave (struct frame *f, unsigned long color, int x, int y,
			 int width, int height, int wave_length)
{
  emacs_skia_paint_t *paint;
  emacs_skia_path_t *path;
  double dx, px, py, top_y, bottom_y;
  int damage_y = y;
  int xoffset, n;
  bool draw_down = true;

  if (width <= 0 || height <= 0 || wave_length <= 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  paint = FRAME_SKIA_PAINT (f);
  path = emacs_skia_path_create ();
  dx = wave_length;
  if (!path)
    {
      pwayl_end_skia_clip (f);
      return;
    }

  emacs_skia_canvas_save (canvas);
  emacs_skia_rect_t clip = { x, y, x + width, y + height };
  emacs_skia_canvas_clip_rect (canvas, &clip);

  if (x >= 0)
    {
      xoffset = x % (wave_length * 2);
      if (xoffset == 0)
	xoffset = wave_length * 2;
    }
  else
    xoffset = x % (wave_length * 2) + wave_length * 2;
  n = (width + xoffset) / wave_length + 1;
  if (xoffset > wave_length)
    {
      xoffset -= wave_length;
      --n;
      draw_down = false;
    }

  top_y = pwayl_skia_snap_stroke_center (f, damage_y + 0.5, 1.0);
  bottom_y = pwayl_skia_snap_stroke_center (f, damage_y + height - 0.5,
					 1.0);

  px = x - xoffset + 0.5;
  py = draw_down ? top_y : bottom_y;
  emacs_skia_path_move_to (path, px, py);
  while (--n >= 0)
    {
      px += dx;
      py = draw_down ? bottom_y : top_y;
      emacs_skia_path_line_to (path, px, py);
      draw_down = !draw_down;
    }

  pwayl_skia_set_paint_color (f, color, false);
  emacs_skia_paint_set_stroke (paint, true);
  emacs_skia_paint_set_stroke_width (paint,
				     pwayl_skia_device_pixel_size (f, 1.0));
  emacs_skia_canvas_draw_path (canvas, path, paint);
  emacs_skia_paint_set_stroke (paint, false);
  emacs_skia_canvas_restore (canvas);
  emacs_skia_path_destroy (path);

  pwayl_note_damage (f, x, damage_y, width, height);
  pwayl_end_skia_clip (f);
}

/* Draw a wavy underline for glyph string S in COLOR.  */
static void
pwayl_draw_underwave (struct glyph_string *s, unsigned long color,
		   int decoration_width)
{
  int wave_height = 3, wave_length = 2;

  pwayl_draw_horizontal_wave (s->f, color, s->x, s->ybase - wave_height + 3,
			   decoration_width, wave_height, wave_length);
}

/* Draw a dashed or dotted line for the underline of glyph string S.  */
static void
pwayl_draw_dash (struct frame *f, struct glyph_string *s,
	      unsigned long foreground, int width, char segment, int offset,
	      int thickness)
{
  int end_x, pattern, phase, dash_x;

  if (width <= 0 || segment <= 0 || thickness <= 0)
    return;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_skia_set_paint_color (f, foreground, false);

  end_x = s->x + width;
  pattern = segment * 2;
  phase = s->x % pattern;
  if (phase < 0)
    phase += pattern;
  dash_x = s->x - phase;
  if (phase >= segment)
    dash_x += pattern;

  for (; dash_x < end_x; dash_x += pattern)
    {
      int left = max (dash_x, s->x);
      int right = min (dash_x + segment, end_x);

      if (right > left)
	pwayl_skia_draw_snapped_hline_rect (f, canvas, left,
					 s->ybase + offset, right,
					 thickness);
    }

  pwayl_note_damage (f, s->x, s->ybase + offset, width, thickness);
  pwayl_end_skia_clip (f);
}

/* Draw a solid, dashed or dotted underline for glyph string S.  */
static void
pwayl_fill_underline (struct frame *f, struct glyph_string *s,
		   unsigned long foreground, enum face_underline_type style,
		   int position, int decoration_width, int thickness)
{
  int segment;

  segment = thickness * 3;

  switch (style)
    {
      /* FACE_UNDERLINE_DOUBLE_LINE is treated like SINGLE; the second
	 line is drawn by a second call to this function.  */
    case FACE_UNDERLINE_SINGLE:
    case FACE_UNDERLINE_DOUBLE_LINE:
      pwayl_fill_horizontal_decoration (f, foreground, s->x,
				     s->ybase + position,
				     decoration_width, thickness);
      break;

    case FACE_UNDERLINE_DOTS:
      segment = thickness;
      FALLTHROUGH;

    case FACE_UNDERLINE_DASHES:
      pwayl_draw_dash (f, s, foreground, decoration_width, segment, position,
		    thickness);
      break;

    case FACE_NO_UNDERLINE:
    case FACE_UNDERLINE_WAVE:
    default:
      emacs_abort ();
    }
}

/* --- Glyphless glyph foreground ------------------------------------------ */

/* Draw the foreground of glyph string S for glyphless characters: the
   acronym/hex text (when applicable) plus the surrounding rectangle.  */
static void
pwayl_draw_glyphless_glyph_string_foreground (struct glyph_string *s)
{
  struct glyph *glyph = s->first_glyph;
  unsigned char2b[8];
  int x, i, j;

  /* If first glyph of S has a left box line, start drawing the text of S
     to the right of that box line.  */
  if (s->face && s->face->box != FACE_NO_BOX
      && s->first_glyph->left_box_line_p)
    x = s->x + max (s->face->box_vertical_line_width, 0);
  else
    x = s->x;

  s->char2b = char2b;

  for (i = 0; i < s->nchars; i++, glyph++)
    {
#ifdef GCC_LINT
      enum
      {
	PACIFY_GCC_BUG_81401 = 1
      };
#else
      enum
      {
	PACIFY_GCC_BUG_81401 = 0
      };
#endif
      char buf[7 + PACIFY_GCC_BUG_81401];
      char *str = NULL;
      int len = glyph->u.glyphless.len;

      if (glyph->u.glyphless.method == GLYPHLESS_DISPLAY_ACRONYM)
	{
	  if (len > 0 && CHAR_TABLE_P (Vglyphless_char_display)
	      && (CHAR_TABLE_EXTRA_SLOTS
		  (XCHAR_TABLE (Vglyphless_char_display))
		  >= 1))
	    {
	      Lisp_Object acronym
		= (!glyph->u.glyphless.for_no_font
		   ? CHAR_TABLE_REF (Vglyphless_char_display,
				     glyph->u.glyphless.ch)
		   : XCHAR_TABLE (Vglyphless_char_display)->extras[0]);
	      if (CONSP (acronym))
		acronym = XCAR (acronym);
	      if (STRINGP (acronym))
		str = SSDATA (acronym);
	    }
	}
      else if (glyph->u.glyphless.method == GLYPHLESS_DISPLAY_HEX_CODE)
	{
	  unsigned int ch = glyph->u.glyphless.ch;
	  eassume (ch <= MAX_CHAR);
	  sprintf (buf, "%0*X", ch < 0x10000 ? 4 : 6, ch);
	  str = buf;
	}

      if (str)
	{
	  int upper_len = (len + 1) / 2;

	  /* It is assured that all LEN characters in STR are ASCII.  */
	  for (j = 0; j < len; j++)
	    char2b[j]
	      = s->font->driver->encode_char (s->font, str[j]) & 0xFFFF;
	  s->font->driver->draw (s, 0, upper_len,
				 x + glyph->slice.glyphless.upper_xoff,
				 s->ybase + glyph->slice.glyphless.upper_yoff,
				 false);
	  s->font->driver->draw (s, upper_len, len,
				 x + glyph->slice.glyphless.lower_xoff,
				 s->ybase + glyph->slice.glyphless.lower_yoff,
				 false);
	}
      if (glyph->u.glyphless.method != GLYPHLESS_DISPLAY_THIN_SPACE)
	pwayl_draw_rectangle (s->f, s->face->foreground, x,
			   s->ybase - glyph->ascent, glyph->pixel_width - 1,
			   glyph->ascent + glyph->descent - 1, false);
      x += glyph->pixel_width;
    }

  /* Pacify GCC 12 even though s->char2b is not used after this function
     returns.  */
  s->char2b = NULL;
}

/* --- Image glyph strings (ported from pgtk; shared Skia core) ------------ */

/* Draw a relief around image glyph string S.  */
static void
pwayl_draw_image_relief (struct glyph_string *s)
{
  int x1, y1, thick;
  bool raised_p, top_p, bot_p, left_p, right_p;
  int extra_x, extra_y;
  XRectangle r;
  int x = s->x;
  int y = s->ybase - image_ascent (s->img, s->face, &s->slice);

  /* If first glyph of S has a left box line, start drawing it to the
     right of that line.  */
  if (s->face->box != FACE_NO_BOX && s->first_glyph->left_box_line_p
      && s->slice.x == 0)
    x += max (s->face->box_vertical_line_width, 0);

  /* If there is a margin around the image, adjust the position.  */
  if (s->slice.x == 0)
    x += s->img->hmargin;
  if (s->slice.y == 0)
    y += s->img->vmargin;

  if (s->hl == DRAW_IMAGE_SUNKEN || s->hl == DRAW_IMAGE_RAISED)
    {
      if (s->face->id == TAB_BAR_FACE_ID)
	thick = (tab_bar_button_relief < 0
		 ? DEFAULT_TAB_BAR_BUTTON_RELIEF
		 : min (tab_bar_button_relief, 1000000));
      else
	thick = (tool_bar_button_relief < 0
		 ? DEFAULT_TOOL_BAR_BUTTON_RELIEF
		 : min (tool_bar_button_relief, 1000000));
      raised_p = s->hl == DRAW_IMAGE_RAISED;
    }
  else
    {
      thick = eabs (s->img->relief);
      raised_p = s->img->relief > 0;
    }

  x1 = x + s->slice.width - 1;
  y1 = y + s->slice.height - 1;

  extra_x = extra_y = 0;
  if (s->face->id == TAB_BAR_FACE_ID)
    {
      if (CONSP (Vtab_bar_button_margin)
	  && FIXNUMP (XCAR (Vtab_bar_button_margin))
	  && FIXNUMP (XCDR (Vtab_bar_button_margin)))
	{
	  extra_x = XFIXNUM (XCAR (Vtab_bar_button_margin)) - thick;
	  extra_y = XFIXNUM (XCDR (Vtab_bar_button_margin)) - thick;
	}
      else if (FIXNUMP (Vtab_bar_button_margin))
	extra_x = extra_y = XFIXNUM (Vtab_bar_button_margin) - thick;
    }

  if (s->face->id == TOOL_BAR_FACE_ID)
    {
      if (CONSP (Vtool_bar_button_margin)
	  && FIXNUMP (XCAR (Vtool_bar_button_margin))
	  && FIXNUMP (XCDR (Vtool_bar_button_margin)))
	{
	  extra_x = XFIXNUM (XCAR (Vtool_bar_button_margin));
	  extra_y = XFIXNUM (XCDR (Vtool_bar_button_margin));
	}
      else if (FIXNUMP (Vtool_bar_button_margin))
	extra_x = extra_y = XFIXNUM (Vtool_bar_button_margin);
    }

  top_p = bot_p = left_p = right_p = false;

  if (s->slice.x == 0)
    x -= thick + extra_x, left_p = true;
  if (s->slice.y == 0)
    y -= thick + extra_y, top_p = true;
  if (s->slice.x + s->slice.width == s->img->width)
    x1 += thick + extra_x, right_p = true;
  if (s->slice.y + s->slice.height == s->img->height)
    y1 += thick + extra_y, bot_p = true;

  pwayl_setup_relief_colors (s);
  get_glyph_string_clip_rect (s, &r);
  pwayl_draw_relief_rect (s->f, x, y, x1, y1, thick, thick, raised_p,
		       top_p, bot_p, left_p, right_p, &r);
}

/* Draw the foreground of image glyph string S into its Skia canvas.  */
static void
pwayl_draw_image_foreground (struct glyph_string *s)
{
  int x = s->x;
  int y = s->ybase - image_ascent (s->img, s->face, &s->slice);

  /* If first glyph of S has a left box line, start drawing it to the
     right of that line.  */
  if (s->face->box != FACE_NO_BOX && s->first_glyph->left_box_line_p
      && s->slice.x == 0)
    x += max (s->face->box_vertical_line_width, 0);

  /* If there is a margin around the image, adjust the position.  */
  if (s->slice.x == 0)
    x += s->img->hmargin;
  if (s->slice.y == 0)
    y += s->img->vmargin;

  if (s->img->skia_data)
    {
      bool transformed = (s->img->skia_transform_p
			  && !pwayl_skia_transform_identity_p
			    (s->img->skia_transform));
      bool opaque_image = !s->img->mask;
      struct pwayl_gpu_resource_cache_entry *cached_texture = NULL;

      if (!transformed)
	cached_texture = pwayl_display_gpu_resource_cache_image_texture
	  (s->f, s->img, !opaque_image);
      else if (pwayl_skia_transform_simple_scale_p (s->img->skia_transform))
	cached_texture = pwayl_display_gpu_resource_cache_image_variant
	  (s->f, s->img, !opaque_image);

      emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
      if (!canvas)
	return;
      emacs_skia_paint_t *paint = FRAME_SKIA_PAINT (s->f);
      emacs_skia_rect_t clip_rect
	= { x, y, x + s->slice.width, y + s->slice.height };

      pwayl_skia_set_glyph_string_clipping (s, canvas);
      emacs_skia_canvas_save (canvas);
      emacs_skia_canvas_clip_rect (canvas, &clip_rect);

      /* Opaque white paint: draw the image at full opacity, untinted.  */
      pwayl_skia_set_paint_color (s->f, 0xffffff, false);

      if (transformed && cached_texture)
	{
	  double scale = FRAME_WL_OUTPUT (s->f)->scale;
	  emacs_skia_rect_t src_rect
	    = { 0, 0, cached_texture->width, cached_texture->height };
	  emacs_skia_rect_t dst_rect
	    = pwayl_skia_snap_rect (scale, x - s->slice.x, y - s->slice.y,
				 x - s->slice.x + s->img->width,
				 y - s->slice.y + s->img->height);
	  emacs_skia_rect_t slice_rect
	    = pwayl_skia_snap_rect (scale, x, y, x + s->slice.width,
				 y + s->slice.height);

	  emacs_skia_canvas_restore (canvas);
	  emacs_skia_canvas_save (canvas);
	  emacs_skia_canvas_clip_rect (canvas, &slice_rect);

	  if (opaque_image)
	    emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC);
	  emacs_skia_canvas_draw_gl_texture_rect
	    (canvas, FRAME_WL_OUTPUT (s->f)->skia.gl_context,
	     cached_texture->texture, cached_texture->gl_format,
	     cached_texture->width, cached_texture->height,
	     cached_texture->has_alpha,
	     &src_rect, &dst_rect, false, paint);
	  if (opaque_image)
	    emacs_skia_paint_set_blend_mode (paint,
					     EMACS_SKIA_BLEND_SRC_OVER);
	}
      else if (transformed)
	{
	  emacs_skia_canvas_draw_image_transformed
	    (canvas, s->img->skia_data, s->img->skia_transform,
	     x - s->slice.x, y - s->slice.y,
	     s->img->skia_transform_smoothing, paint);
	}
      else
	{
	  emacs_skia_rect_t src_rect
	    = { s->slice.x, s->slice.y,
		s->slice.x + s->slice.width,
		s->slice.y + s->slice.height };
	  emacs_skia_rect_t dst_rect
	    = pwayl_skia_snap_rect (FRAME_WL_OUTPUT (s->f)->scale,
				 x, y, x + s->slice.width,
				 y + s->slice.height);

	  emacs_skia_canvas_restore (canvas);
	  emacs_skia_canvas_save (canvas);
	  emacs_skia_canvas_clip_rect (canvas, &dst_rect);

	  if (opaque_image)
	    emacs_skia_paint_set_blend_mode (paint, EMACS_SKIA_BLEND_SRC);
	  if (cached_texture)
	    emacs_skia_canvas_draw_gl_texture_rect
	      (canvas, FRAME_WL_OUTPUT (s->f)->skia.gl_context,
	       cached_texture->texture, cached_texture->gl_format,
	       cached_texture->width, cached_texture->height,
	       cached_texture->has_alpha,
	       &src_rect, &dst_rect, true, paint);
	  else
	    emacs_skia_canvas_draw_image_rect (canvas, s->img->skia_data,
					       &src_rect, &dst_rect,
					       true, paint);
	  if (opaque_image)
	    emacs_skia_paint_set_blend_mode (paint,
					     EMACS_SKIA_BLEND_SRC_OVER);
	}

      emacs_skia_canvas_restore (canvas);
      pwayl_note_damage (s->f, x, y, s->slice.width, s->slice.height);

      /* A maskless image gets a cursor box drawn around it so a block
	 cursor stays visible.  */
      if (!s->img->mask && s->hl == DRAW_CURSOR)
	{
	  int relief = eabs (s->img->relief);
	  pwayl_draw_rectangle (s->f, s->xgcv.foreground,
			     x - relief, y - relief,
			     s->slice.width + relief * 2 - 1,
			     s->slice.height + relief * 2 - 1, false);
	}
      pwayl_end_skia_clip (s->f);
    }
  else
    /* Draw a rectangle if the image could not be loaded.  */
    pwayl_draw_rectangle (s->f, s->xgcv.foreground, x, y,
		       s->slice.width - 1, s->slice.height - 1, false);
}

/* Draw image glyph string S.  */
static void
pwayl_draw_image_glyph_string (struct glyph_string *s)
{
  int box_line_hwidth = max (s->face->box_vertical_line_width, 0);
  int box_line_vwidth = max (s->face->box_horizontal_line_width, 0);
  int height = s->height;

  if (s->slice.y == 0)
    height -= box_line_vwidth;
  if (s->slice.y + s->slice.height >= s->img->height)
    height -= box_line_vwidth;

  /* Fill background with face under the image.  Do it only if the row is
     taller than the image or if the image has a clip mask, to reduce
     flickering.  */
  s->stippled_p = s->face->stipple != 0;
  if (height > s->slice.height || s->img->hmargin || s->img->vmargin
      || s->img->mask || s->img->pixmap == 0
      || s->width != s->background_width)
    {
      int x = s->x;
      int y = s->y;
      int width = s->background_width;

      if (s->first_glyph->left_box_line_p && s->slice.x == 0)
	{
	  x += box_line_hwidth;
	  width -= box_line_hwidth;
	}

      if (s->slice.y == 0)
	y += box_line_vwidth;

      pwayl_draw_glyph_string_bg_rect (s, x, y, width, height);

      s->background_filled_p = true;
    }

  pwayl_draw_image_foreground (s);

  /* If we must draw a relief around the image, do it.  */
  if (s->img->relief || s->hl == DRAW_IMAGE_RAISED
      || s->hl == DRAW_IMAGE_SUNKEN)
    pwayl_draw_image_relief (s);
}

/* --- Glyph string orchestrator ------------------------------------------- */

static void
pwayl_draw_glyph_string (struct glyph_string *s)
{
  bool relief_drawn_p = false;
  emacs_skia_canvas_t *canvas;
  int damage_x, damage_y, damage_width, damage_height;

  pwayl_glyph_string_damage_rect (s->x, s->y, s->width, s->height,
			       s->left_overhang, s->right_overhang,
			       &damage_x, &damage_y,
			       &damage_width, &damage_height);

  /* If S draws into a successor's background, draw that first.  */
  if (s->next && s->right_overhang && !s->for_overlaps)
    {
      int width;
      struct glyph_string *next;

      for (width = 0, next = s->next;
	   next && width < s->right_overhang;
	   width += next->width, next = next->next)
	if (next->first_glyph->type != IMAGE_GLYPH)
	  {
	    canvas = pwayl_begin_skia_clip (next->f);
	    if (!canvas)
	      continue;
	    pwayl_set_glyph_string_gc (next);
	    pwayl_skia_set_glyph_string_clipping (next, canvas);
	    if (next->first_glyph->type == STRETCH_GLYPH)
	      pwayl_draw_stretch_glyph_string (next);
	    else
	      pwayl_draw_glyph_string_background (next, true);
	    next->num_clips = 0;
	    pwayl_end_skia_clip (next->f);
	  }
    }

  pwayl_set_glyph_string_gc (s);

  pwayl_cursor_overlay_hide_if_intersects (s->f, damage_x, damage_y,
					damage_width, damage_height);

  canvas = pwayl_begin_skia_clip (s->f);
  if (!canvas)
    return;

  /* Draw relief (if any) in advance for char/composition so that the
     glyph string can be drawn over it.  */
  if (!s->for_overlaps && s->face->box != FACE_NO_BOX
      && (s->first_glyph->type == CHAR_GLYPH
	  || s->first_glyph->type == COMPOSITE_GLYPH))
    {
      pwayl_skia_set_glyph_string_clipping (s, canvas);
      pwayl_draw_glyph_string_background (s, true);
      pwayl_draw_glyph_string_box (s);
      pwayl_skia_set_glyph_string_clipping (s, canvas);
      relief_drawn_p = true;
    }
  else if (!s->clip_head /* draw_glyphs didn't specify a clip mask.  */
	   && !s->clip_tail
	   && ((s->prev && s->prev->hl != s->hl && s->left_overhang)
	       || (s->next && s->next->hl != s->hl && s->right_overhang)))
    /* We must clip just this glyph.  left_overhang part has already drawn
       when s->prev was drawn, and right_overhang part will be drawn later
       when s->next is drawn.  */
    pwayl_skia_set_glyph_string_clipping_exactly (s, s, canvas);
  else
    pwayl_skia_set_glyph_string_clipping (s, canvas);

  switch (s->first_glyph->type)
    {
    case STRETCH_GLYPH:
      pwayl_draw_stretch_glyph_string (s);
      break;

    case CHAR_GLYPH:
      if (s->for_overlaps)
	s->background_filled_p = true;
      else
	pwayl_draw_glyph_string_background (s, false);
      pwayl_draw_glyph_string_foreground (s);
      break;

    case COMPOSITE_GLYPH:
      if (s->for_overlaps
	  || (s->cmp_from > 0 && !s->first_glyph->u.cmp.automatic))
	s->background_filled_p = true;
      else
	pwayl_draw_glyph_string_background (s, true);
      pwayl_draw_composite_glyph_string_foreground (s);
      break;

    case GLYPHLESS_GLYPH:
      if (s->for_overlaps)
	s->background_filled_p = true;
      else
	pwayl_draw_glyph_string_background (s, true);
      pwayl_draw_glyphless_glyph_string_foreground (s);
      break;

    case IMAGE_GLYPH:
      pwayl_draw_image_glyph_string (s);
      break;

    case XWIDGET_GLYPH:
      /* No xwidget support on this backend yet.  */
      break;

    default:
      emacs_abort ();
    }

  if (!s->for_overlaps)
    {
      int area_x, area_width;
      int area_max_x, decoration_width;

      window_box (s->w, s->area, &area_x, NULL, &area_width, NULL);
      area_max_x = area_x + area_width - 1;
      decoration_width = s->width;
      if (!s->row->mode_line_p
	  && !s->row->tab_line_p
	  && area_max_x < (s->x + decoration_width - 1))
	decoration_width -= (s->x + decoration_width - 1) - area_max_x;
      decoration_width = max (0, decoration_width);

      /* Draw relief if not yet drawn.  */
      if (!relief_drawn_p && s->face->box != FACE_NO_BOX)
	pwayl_draw_glyph_string_box (s);

      /* Draw underline.  */
      if (s->face->underline)
	{
	  if (s->face->underline == FACE_UNDERLINE_WAVE)
	    {
	      if (s->face->underline_defaulted_p)
		pwayl_draw_underwave (s, s->xgcv.foreground, decoration_width);
	      else
		pwayl_draw_underwave (s, s->face->underline_color,
				   decoration_width);
	    }
	  else if (s->face->underline >= FACE_UNDERLINE_SINGLE)
	    {
	      unsigned long thickness, position;
	      unsigned long foreground;

	      if (s->prev
		  && (s->prev->face->underline != FACE_UNDERLINE_WAVE
		      && s->prev->face->underline >= FACE_UNDERLINE_SINGLE)
		  && (s->prev->face->underline_at_descent_line_p
		      == s->face->underline_at_descent_line_p)
		  && (s->prev->face->underline_pixels_above_descent_line
		      == s->face->underline_pixels_above_descent_line))
		{
		  /* We use the same underline style as the previous one.  */
		  thickness = s->prev->underline_thickness;
		  position = s->prev->underline_position;
		}
	      else
		{
		  struct font *font = font_for_underline_metrics (s);

		  /* Get the underline thickness.  Default is 1 pixel.  */
		  if (font && font->underline_thickness > 0)
		    thickness = font->underline_thickness;
		  else
		    thickness = 1;
		  if ((x_underline_at_descent_line
		       || s->face->underline_at_descent_line_p))
		    position
		      = ((s->height - thickness) - (s->ybase - s->y)
			 - s->face->underline_pixels_above_descent_line);
		  else
		    {
		      /* Get the underline position.  This is the recommended
			 vertical offset in pixels from the baseline to the
			 top of the underline.  This is a signed value
			 according to the specs, and its default is

			 ROUND ((maximum descent) / 2), with
			 ROUND(x) = floor (x + 0.5)  */

		      if (x_use_underline_position_properties && font
			  && font->underline_position >= 0)
			position = font->underline_position;
		      else if (font)
			position = (font->descent + 1) / 2;
		      else
			position = underline_minimum_offset;
		    }

		  /* Ignore minimum_offset if the amount of pixels was
		     explicitly specified.  */
		  if (!s->face->underline_pixels_above_descent_line)
		    position = max (position, underline_minimum_offset);
		}
	      /* Check the sanity of thickness and position.  We should
		 avoid drawing underline out of the current line area.  */
	      if (s->y + s->height <= s->ybase + position)
		position = (s->height - 1) - (s->ybase - s->y);
	      if (s->y + s->height < s->ybase + position + thickness)
		thickness = (s->y + s->height) - (s->ybase + position);
	      s->underline_thickness = thickness;
	      s->underline_position = position;

	      if (s->face->underline_defaulted_p)
		foreground = s->xgcv.foreground;
	      else
		foreground = s->face->underline_color;

	      pwayl_fill_underline (s->f, s, foreground, s->face->underline,
				 position, decoration_width, thickness);

	      /* Place a second underline above the first if this was
		 requested in the face specification.  */
	      if (s->face->underline == FACE_UNDERLINE_DOUBLE_LINE)
		{
		  /* Compute the position of the second underline.  */
		  position = position - thickness - 1;
		  pwayl_fill_underline (s->f, s, foreground,
					s->face->underline, position,
					decoration_width, thickness);
		}
	    }
	}
      /* Draw overline.  */
      if (s->face->overline_p)
	{
	  unsigned long dy = 0, h = 1;

	  if (s->face->overline_color_defaulted_p)
	    pwayl_fill_horizontal_decoration (s->f, s->xgcv.foreground, s->x,
					   s->y + dy, decoration_width, h);
	  else
	    pwayl_fill_horizontal_decoration (s->f, s->face->overline_color,
					   s->x, s->y + dy,
					   decoration_width, h);
	}

      /* Draw strike-through.  */
      if (s->face->strike_through_p)
	{
	  /* Y-coordinate and height of the glyph string's first glyph.  We
	     cannot use s->y and s->height because those could be larger if
	     there are taller display elements (e.g., characters displayed
	     with a larger font) in the same glyph row.  */
	  int glyph_y = s->ybase - s->first_glyph->ascent;
	  int glyph_height = s->first_glyph->ascent + s->first_glyph->descent;
	  /* Strike-through width and offset from the glyph string's top
	     edge.  */
	  unsigned long h = 1;
	  unsigned long dy = (glyph_height - h) / 2;

	  if (s->face->strike_through_color_defaulted_p)
	    pwayl_fill_horizontal_decoration (s->f, s->xgcv.foreground, s->x,
					   glyph_y + dy, decoration_width, h);
	  else
	    pwayl_fill_horizontal_decoration (s->f,
					      s->face->strike_through_color,
					      s->x, glyph_y + dy,
					   decoration_width, h);
	}

      if (s->prev)
	{
	  struct glyph_string *prev;

	  for (prev = s->prev; prev; prev = prev->prev)
	    if (prev->hl != s->hl
		&& prev->x + prev->width + prev->right_overhang > s->x)
	      {
		/* PREV was drawn clipped to its own area; redraw its
		   right overhang using S's highlight now.  */
		enum draw_glyphs_face save = prev->hl;

		prev->hl = s->hl;
		pwayl_set_glyph_string_gc (prev);
		emacs_skia_canvas_save (canvas);
		pwayl_skia_set_glyph_string_clipping_exactly (s, prev, canvas);
		if (prev->first_glyph->type == CHAR_GLYPH)
		  pwayl_draw_glyph_string_foreground (prev);
		else
		  pwayl_draw_composite_glyph_string_foreground (prev);
		prev->hl = save;
		prev->num_clips = 0;
		emacs_skia_canvas_restore (canvas);
	      }
	}

      if (s->next)
	{
	  struct glyph_string *next;

	  for (next = s->next; next; next = next->next)
	    if (next->hl != s->hl
		&& next->x - next->left_overhang < s->x + s->width)
	      {
		/* NEXT will be drawn clipped to its own area; redraw its
		   left overhang using S's highlight now.  */
		enum draw_glyphs_face save = next->hl;

		next->hl = s->hl;
		pwayl_set_glyph_string_gc (next);
		emacs_skia_canvas_save (canvas);
		pwayl_skia_set_glyph_string_clipping_exactly (s, next, canvas);
		if (next->first_glyph->type == CHAR_GLYPH)
		  pwayl_draw_glyph_string_foreground (next);
		else
		  pwayl_draw_composite_glyph_string_foreground (next);
		emacs_skia_canvas_restore (canvas);
		next->hl = save;
		next->num_clips = 0;
		next->clip_head = s->next;
	      }
	}
    }

  if (!s->row->stipple_p)
    s->row->stipple_p = s->face->stipple;

  s->num_clips = 0;
  pwayl_note_damage (s->f, damage_x, damage_y, damage_width, damage_height);
  pwayl_end_skia_clip (s->f);
}

void
pwayl_clear_frame_area (struct frame *f, int x, int y, int width, int height)
{
  pwayl_fill_rectangle (f, FRAME_BACKGROUND_PIXEL (f), x, y, width, height,
		     true);
  pwayl_cursor_overlay_hide_if_intersects (f, x, y, width, height);
}

/* --- Cursor -------------------------------------------------------------- */

/* Whether W is the selected window of its frame.  The per-frame cursor
   overlay only represents the selected window's cursor; cursors in
   other windows are drawn into the render target (xterm model).  */
static bool
pwayl_window_cursor_uses_overlay_p (struct window *w)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));

  return WINDOWP (f->selected_window) && w == XWINDOW (f->selected_window);
}

/* Fill a cursor rectangle directly into the render target, clipped to
   CLIP.  Cursor erasure redraws the cursor glyph, which overwrites
   this.  */
static void
pwayl_draw_cursor_rect_clipped (struct frame *f, unsigned long color,
			     int x, int y, int width, int height,
			     const XRectangle *clip)
{
  int rx, ry, rw, rh;

  if (pwayl_intersect_rects (x, y, width, height, clip->x, clip->y,
			  clip->width, clip->height, &rx, &ry, &rw, &rh))
    pwayl_fill_rectangle (f, color, rx, ry, rw, rh, false);
}

static void
pwayl_draw_hollow_cursor (struct window *w, struct glyph_row *row)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));
  bool overlay = pwayl_window_cursor_uses_overlay_p (w);
  int x, y, wd, h;
  struct glyph *cursor_glyph;
  XRectangle clip;

  cursor_glyph = get_phys_cursor_glyph (w);
  if (cursor_glyph == NULL)
    {
      if (overlay)
	pwayl_cursor_overlay_hide (f);
      return;
    }

  get_phys_cursor_geometry (w, row, cursor_glyph, &x, &y, &h);
  wd = w->phys_cursor_width - 1;

  if ((cursor_glyph->resolved_level & 1) != 0
      && cursor_glyph->pixel_width > wd)
    {
      x += cursor_glyph->pixel_width - wd;
      if (wd > 0)
	wd -= 1;
    }

  pwayl_row_clip_rect (w, row, TEXT_AREA, &clip);
  if (overlay)
    pwayl_cursor_overlay_set (f, HOLLOW_BOX_CURSOR,
			   FRAME_X_OUTPUT (f)->cursor_color,
			   x, y, wd + 1, h, 0, &clip);
  else
    {
      /* Hollow box in a non-selected window: draw the four edges into
	 the render target (geometry as in x_draw_hollow_cursor).  */
      unsigned long color = FRAME_X_OUTPUT (f)->cursor_color;
      int width = wd + 1;

      pwayl_draw_cursor_rect_clipped (f, color, x, y, width, 1, &clip);
      if (h > 1)
	pwayl_draw_cursor_rect_clipped (f, color, x, y + h - 1, width, 1,
				     &clip);
      pwayl_draw_cursor_rect_clipped (f, color, x, y, 1, h, &clip);
      if (width > 1)
	pwayl_draw_cursor_rect_clipped (f, color, x + width - 1, y, 1, h,
				     &clip);
    }
}

static void
pwayl_draw_bar_cursor (struct window *w, struct glyph_row *row, int width,
		    enum text_cursor_kinds kind)
{
  struct frame *f = XFRAME (w->frame);
  bool overlay = pwayl_window_cursor_uses_overlay_p (w);
  struct glyph *cursor_glyph;

  cursor_glyph = get_phys_cursor_glyph (w);
  if (cursor_glyph == NULL)
    {
      if (overlay)
	pwayl_cursor_overlay_hide (f);
      return;
    }
  if (cursor_glyph->type == XWIDGET_GLYPH)
    {
      if (overlay)
	pwayl_cursor_overlay_hide (f);
      return;
    }

  if (cursor_glyph->type == IMAGE_GLYPH)
    {
      struct glyph_row *r = MATRIX_ROW (w->current_matrix,
					w->phys_cursor.vpos);
      if (overlay)
	pwayl_cursor_overlay_hide (f);
      draw_phys_cursor_glyph (w, r, DRAW_CURSOR);
      return;
    }

  struct face *face = FACE_FROM_ID (f, cursor_glyph->face_id);
  unsigned long color = (face->background == FRAME_X_OUTPUT (f)->cursor_color
			 ? face->foreground
			 : FRAME_X_OUTPUT (f)->cursor_color);

  XRectangle clip;
  pwayl_row_clip_rect (w, row, TEXT_AREA, &clip);

  if (kind == BAR_CURSOR)
    {
      int x = WINDOW_TEXT_TO_FRAME_PIXEL_X (w, w->phys_cursor.x);
      if (width < 0)
	width = FRAME_CURSOR_WIDTH (f);
      width = min (cursor_glyph->pixel_width, width);
      w->phys_cursor_width = width;
      if ((cursor_glyph->resolved_level & 1) != 0)
	x += cursor_glyph->pixel_width - width;
      if (overlay)
	pwayl_cursor_overlay_set (f, BAR_CURSOR, color, x,
			       WINDOW_TO_FRAME_PIXEL_Y (w, w->phys_cursor.y),
			       width, row->height, width, &clip);
      else
	pwayl_draw_cursor_rect_clipped (f, color, x,
				     WINDOW_TO_FRAME_PIXEL_Y
				     (w, w->phys_cursor.y),
				     width, row->height, &clip);
    }
  else /* HBAR_CURSOR */
    {
      int dummy_x, dummy_y, dummy_h;
      int x = WINDOW_TEXT_TO_FRAME_PIXEL_X (w, w->phys_cursor.x);
      if (width < 0)
	width = row->height;
      width = min (row->height, width);
      get_phys_cursor_geometry (w, row, cursor_glyph, &dummy_x, &dummy_y,
				&dummy_h);
      if ((cursor_glyph->resolved_level & 1) != 0
	  && cursor_glyph->pixel_width > w->phys_cursor_width - 1)
	x += cursor_glyph->pixel_width - w->phys_cursor_width + 1;
      if (overlay)
	pwayl_cursor_overlay_set (f, HBAR_CURSOR, color, x,
			       WINDOW_TO_FRAME_PIXEL_Y (w, (w->phys_cursor.y
							    + row->height
							    - width)),
			       w->phys_cursor_width - 1, width, width, &clip);
      else
	pwayl_draw_cursor_rect_clipped (f, color, x,
				     WINDOW_TO_FRAME_PIXEL_Y
				     (w, (w->phys_cursor.y
					  + row->height - width)),
				     w->phys_cursor_width - 1, width, &clip);
    }
}

static void
pwayl_draw_window_cursor (struct window *w, struct glyph_row *glyph_row, int x,
		       int y, enum text_cursor_kinds cursor_type,
		       int cursor_width, bool on_p, bool active_p)
{
  /* Only the selected window's cursor lives in the per-frame overlay;
     cursors in other windows are drawn into (and erased from) the
     render target, so they must not disturb the overlay.  */
  bool overlay = pwayl_window_cursor_uses_overlay_p (w);

  if (!on_p)
    {
      if (overlay)
	pwayl_cursor_overlay_hide (XFRAME (w->frame));
      return;
    }

  w->phys_cursor_type = cursor_type;
  w->phys_cursor_on_p = true;

  if (glyph_row->exact_window_width_line_p
      && (glyph_row->reversed_p
	  ? (w->phys_cursor.hpos < 0)
	  : (w->phys_cursor.hpos >= glyph_row->used[TEXT_AREA])))
    {
      glyph_row->cursor_in_fringe_p = true;
      if (overlay)
	pwayl_cursor_overlay_hide (XFRAME (w->frame));
      draw_fringe_bitmap (w, glyph_row, glyph_row->reversed_p);
      return;
    }

  switch (cursor_type)
    {
    case HOLLOW_BOX_CURSOR:
      pwayl_draw_hollow_cursor (w, glyph_row);
      break;
    case FILLED_BOX_CURSOR:
      if (overlay)
	pwayl_cursor_overlay_hide (XFRAME (w->frame));
      draw_phys_cursor_glyph (w, glyph_row, DRAW_CURSOR);
      break;
    case BAR_CURSOR:
      pwayl_draw_bar_cursor (w, glyph_row, cursor_width, BAR_CURSOR);
      break;
    case HBAR_CURSOR:
      pwayl_draw_bar_cursor (w, glyph_row, cursor_width, HBAR_CURSOR);
      break;
    case NO_CURSOR:
      if (overlay)
	pwayl_cursor_overlay_hide (XFRAME (w->frame));
      w->phys_cursor_width = 0;
      break;
    default:
      emacs_abort ();
    }
}

static void
pwayl_sync_cursor_overlay (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  if (!WINDOWP (f->selected_window))
    {
      pwayl_cursor_overlay_hide (f);
      return;
    }

  struct window *w = XWINDOW (f->selected_window);

  if (w->pseudo_window_p || !w->current_matrix || !w->phys_cursor_on_p)
    {
      pwayl_cursor_overlay_hide (f);
      return;
    }

  int vpos = w->phys_cursor.vpos;
  if (vpos < 0 || vpos >= w->current_matrix->nrows)
    {
      pwayl_cursor_overlay_hide (f);
      return;
    }

  struct glyph_row *row = MATRIX_ROW (w->current_matrix, vpos);
  if (!row->enabled_p || row->visible_height <= 0)
    {
      pwayl_cursor_overlay_hide (f);
      return;
    }

  if (row->cursor_in_fringe_p)
    {
      pwayl_cursor_overlay_hide (f);
      return;
    }

  switch (w->phys_cursor_type)
    {
    case HOLLOW_BOX_CURSOR:
      pwayl_draw_hollow_cursor (w, row);
      break;

    case BAR_CURSOR:
      pwayl_draw_bar_cursor (w, row,
			  out->cursor_overlay_cursor_width > 0
			  ? out->cursor_overlay_cursor_width : -1,
			  BAR_CURSOR);
      break;

    case HBAR_CURSOR:
      pwayl_draw_bar_cursor (w, row,
			  out->cursor_overlay_cursor_width > 0
			  ? out->cursor_overlay_cursor_width : -1,
			  HBAR_CURSOR);
      break;

    default:
      pwayl_cursor_overlay_hide (f);
      break;
    }

  pwayl_text_input_update_cursor_rectangle (f);
}

/* Fringe bitmaps.  */

static int pwayl_max_fringe_bmp;
static emacs_skia_image_t **pwayl_fringe_bmp;

static bool
pwayl_ensure_fringe_bitmap_capacity (int which)
{
  if (which < 0 || which > INT_MAX - 20)
    return false;

  if (which >= pwayl_max_fringe_bmp)
    {
      int i = pwayl_max_fringe_bmp;
      pwayl_max_fringe_bmp = which + 20;
      pwayl_fringe_bmp = xnrealloc (pwayl_fringe_bmp, pwayl_max_fringe_bmp,
				 sizeof *pwayl_fringe_bmp);
      while (i < pwayl_max_fringe_bmp)
	pwayl_fringe_bmp[i++] = NULL;
    }

  return true;
}

static emacs_skia_image_t *
pwayl_create_fringe_bitmap_image (unsigned short *bits, int h, int wd)
{
  if (!bits || h <= 0 || wd <= 0 || wd > 16)
    return NULL;

  int stride = (wd + 7) / 8;
  unsigned char *bitmap_data = xnmalloc (h, stride);
  for (int i = 0; i < h; i++)
    {
      ptrdiff_t row = (ptrdiff_t) i * stride;
      bitmap_data[row] = bits[i] & 0xff;
      if (stride > 1)
	bitmap_data[row + 1] = (bits[i] >> 8) & 0xff;
    }

  emacs_skia_image_t *img
    = emacs_skia_image_create_from_bitmap (bitmap_data, wd, h, stride);
  xfree (bitmap_data);
  return img;
}

static void
pwayl_define_fringe_bitmap (int which, unsigned short *bits, int h, int wd)
{
  if (!pwayl_ensure_fringe_bitmap_capacity (which))
    return;

  emacs_skia_image_t *img = pwayl_create_fringe_bitmap_image (bits, h, wd);

  block_input ();
  if (pwayl_fringe_bmp[which])
    emacs_skia_image_destroy (pwayl_fringe_bmp[which]);
  pwayl_fringe_bmp[which] = img;
  unblock_input ();
}

static void
pwayl_destroy_fringe_bitmap (int which)
{
  if (which < 0 || which >= pwayl_max_fringe_bmp)
    return;

  block_input ();
  if (pwayl_fringe_bmp[which])
    {
      emacs_skia_image_destroy (pwayl_fringe_bmp[which]);
      pwayl_fringe_bmp[which] = NULL;
    }
  unblock_input ();
}

/* Draw fringe bitmap P (background plus an alpha-masked glyph) for window
   W's row ROW.  The bitmap image itself is cached through the
   define/destroy_fringe_bitmap RIF hooks, the same lifecycle used by the
   traditional GUI terminals.  */
static void
pwayl_draw_fringe_bitmap (struct window *w, struct glyph_row *row,
		       struct draw_fringe_bitmap_params *p)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));
  struct face *face = p->face;

  emacs_skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  emacs_skia_paint_t *paint = FRAME_SKIA_PAINT (f);

  /* Must clip because of partially visible lines.  */
  pwayl_skia_clip_to_row (w, row, ANY_AREA, canvas);

  if (p->bx >= 0 && !p->overlay_p)
    pwayl_fill_background_by_face (f, face, p->bx, p->by, p->nx, p->ny);

  if (p->which > 0 && p->which < max_used_fringe_bitmap)
    {
      unsigned long foreground
	= (p->cursor_p
	   ? (p->overlay_p ? face->background
	      : FRAME_X_OUTPUT (f)->cursor_color)
	   : face->foreground);

      if (p->which >= pwayl_max_fringe_bmp || !pwayl_fringe_bmp[p->which])
	gui_define_fringe_bitmap (f, p->which);

      if (p->which < pwayl_max_fringe_bmp && pwayl_fringe_bmp[p->which])
	{
	  emacs_skia_image_t *img = pwayl_fringe_bmp[p->which];

	  /* Draw background if not an overlay.  Honor the fringe face
	     background (also for child frames, whose fringe face may
	     legitimately differ from the default background).  */
	  if (!p->overlay_p)
	    pwayl_fill_rectangle (f, face->background, p->x, p->y, p->wd, p->h,
			       false);

	  /* Draw the fringe bitmap as a mask with the foreground color.
	     The image is alpha-only (A8): Skia uses the paint's color as
	     RGB and the image's alpha as opacity.  */
	  pwayl_skia_set_paint_color (f, foreground, false);

	  emacs_skia_rect_t fringe_rect
	    = pwayl_skia_snap_rect (FRAME_WL_OUTPUT (f)->scale,
				 p->x, p->y, p->x + p->wd, p->y + p->h);
	  emacs_skia_canvas_save (canvas);
	  emacs_skia_canvas_clip_rect (canvas, &fringe_rect);

	  /* DH is a source-row offset for periodic fringe bitmaps.  Match
	     the Cairo path: copy rows [DH, DH + H) to the visible
	     destination at (X, Y).  */
	  emacs_skia_rect_t src = { 0, p->dh, p->wd, p->dh + p->h };
	  emacs_skia_rect_t dst
	    = pwayl_skia_snap_rect (FRAME_WL_OUTPUT (f)->scale,
				 p->x, p->y, p->x + p->wd, p->y + p->h);
	  emacs_skia_canvas_draw_image_rect (canvas, img, &src, &dst, false,
					     paint);
	  emacs_skia_canvas_restore (canvas);
	  pwayl_note_damage (f, p->x, p->y, p->wd, p->h);
	}
    }

  pwayl_end_skia_clip (f);
}

static void
pwayl_draw_vertical_window_border (struct window *w, int x, int y0, int y1)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));
  struct face *face = FACE_FROM_ID_OR_NULL (f, VERTICAL_BORDER_FACE_ID);
  unsigned long color = face ? face->foreground : FRAME_FOREGROUND_PIXEL (f);

  pwayl_fill_rectangle (f, color, x, y0, 1, y1 - y0, false);
}

static void
pwayl_draw_window_divider (struct window *w, int x0, int x1, int y0, int y1)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));
  struct face *face = FACE_FROM_ID_OR_NULL (f, WINDOW_DIVIDER_FACE_ID);
  struct face *face_first
    = FACE_FROM_ID_OR_NULL (f, WINDOW_DIVIDER_FIRST_PIXEL_FACE_ID);
  struct face *face_last
    = FACE_FROM_ID_OR_NULL (f, WINDOW_DIVIDER_LAST_PIXEL_FACE_ID);
  unsigned long color = face ? face->foreground : FRAME_FOREGROUND_PIXEL (f);
  unsigned long color_first
    = face_first ? face_first->foreground : FRAME_FOREGROUND_PIXEL (f);
  unsigned long color_last
    = face_last ? face_last->foreground : FRAME_FOREGROUND_PIXEL (f);
  bool alpha = f->borders_respect_alpha_background;

  if (y1 - y0 > x1 - x0 && x1 - x0 > 2)
    {
      pwayl_fill_rectangle (f, color_first, x0, y0, 1, y1 - y0, alpha);
      pwayl_fill_rectangle (f, color, x0 + 1, y0, x1 - x0 - 2,
			 y1 - y0, alpha);
      pwayl_fill_rectangle (f, color_last, x1 - 1, y0, 1, y1 - y0,
			 alpha);
    }
  else if (x1 - x0 > y1 - y0 && y1 - y0 > 3)
    {
      pwayl_fill_rectangle (f, color_first, x0, y0, x1 - x0, 1, alpha);
      pwayl_fill_rectangle (f, color, x0, y0 + 1, x1 - x0,
			 y1 - y0 - 2, alpha);
      pwayl_fill_rectangle (f, color_last, x0, y1 - 1, x1 - x0, 1,
			 alpha);
    }
  else
    pwayl_fill_rectangle (f, color, x0, y0, x1 - x0, y1 - y0, alpha);
}

static void
pwayl_define_frame_cursor (struct frame *f, Emacs_Cursor cursor)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);

  if (!out)
    return;

  if (out->current_cursor != cursor)
    out->current_cursor = cursor;

  if (dpyinfo->pointer_focus != f)
    return;

  if (f->pointer_invisible)
    pwayl_set_cursor (dpyinfo, NULL, dpyinfo->pointer_enter_serial);
  else if (out->hourglass_visible)
    pwayl_set_cursor (dpyinfo, out->hourglass_cursor,
		   dpyinfo->pointer_enter_serial);
  else
    pwayl_set_cursor (dpyinfo, cursor, dpyinfo->pointer_enter_serial);
}

static void
pwayl_toggle_invisible_pointer (struct frame *f, bool invisible)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);

  if (!out)
    return;

  f->pointer_invisible = invisible;
  if (dpyinfo->pointer_focus != f)
    return;

  if (invisible)
    pwayl_set_cursor (dpyinfo, NULL, dpyinfo->pointer_enter_serial);
  else if (out->hourglass_visible)
    pwayl_set_cursor (dpyinfo, out->hourglass_cursor,
		   dpyinfo->pointer_enter_serial);
  else
    pwayl_set_cursor (dpyinfo, out->current_cursor,
		   dpyinfo->pointer_enter_serial);
}

static void
pwayl_show_hourglass (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  out->hourglass_visible = true;
  if (FRAME_DISPLAY_INFO (f)->pointer_focus == f)
    pwayl_set_cursor (FRAME_DISPLAY_INFO (f), out->hourglass_cursor,
		   FRAME_DISPLAY_INFO (f)->pointer_enter_serial);
}

static void
pwayl_hide_hourglass (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (!out)
    return;

  out->hourglass_visible = false;
  if (FRAME_DISPLAY_INFO (f)->pointer_focus == f)
    pwayl_set_cursor (FRAME_DISPLAY_INFO (f),
		   f->pointer_invisible ? NULL : out->current_cursor,
		   FRAME_DISPLAY_INFO (f)->pointer_enter_serial);
}

void
pwayl_clear_under_internal_border (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  if (FRAME_INTERNAL_BORDER_WIDTH (f) > 0)
    {
      int border = FRAME_INTERNAL_BORDER_WIDTH (f);
      int width = FRAME_PIXEL_WIDTH (f);
      int height = FRAME_PIXEL_HEIGHT (f);
      int margin = FRAME_TOP_MARGIN_HEIGHT (f);
      int bottom_margin = FRAME_BOTTOM_MARGIN_HEIGHT (f);
      int face_id
	= (FRAME_PARENT_FRAME (f)
	   ? (!NILP (Vface_remapping_alist)
	      ? lookup_basic_face (NULL, f, CHILD_FRAME_BORDER_FACE_ID)
	      : CHILD_FRAME_BORDER_FACE_ID)
	   : (!NILP (Vface_remapping_alist)
	      ? lookup_basic_face (NULL, f, INTERNAL_BORDER_FACE_ID)
	      : INTERNAL_BORDER_FACE_ID));
      struct face *face = FACE_FROM_ID_OR_NULL (f, face_id);
      unsigned long color
	= face ? face->background : FRAME_BACKGROUND_PIXEL (f);

      /* xdisp calls this redisplay-interface member unconditionally
	 before every update_frame; refilling (and re-damaging) the
	 full frame perimeter each time would defeat partial presents.
	 Skip the fill while the strips are intact and identical.  */
      if (out
	  && !out->internal_border_dirty
	  && out->internal_border_painted
	  && out->internal_border_painted_border == border
	  && out->internal_border_painted_width == width
	  && out->internal_border_painted_height == height
	  && out->internal_border_painted_margin == margin
	  && out->internal_border_painted_bottom_margin == bottom_margin
	  && out->internal_border_painted_color == color)
	return;

      if (out)
	{
	  out->internal_border_dirty = false;
	  out->internal_border_painted = true;
	  out->internal_border_painted_border = border;
	  out->internal_border_painted_width = width;
	  out->internal_border_painted_height = height;
	  out->internal_border_painted_margin = margin;
	  out->internal_border_painted_bottom_margin = bottom_margin;
	  out->internal_border_painted_color = color;
	}

      if (face)
	{
	  pwayl_fill_background_by_face (f, face, 0, margin, width, border);
	  pwayl_fill_background_by_face (f, face, 0, 0, border, height);
	  pwayl_fill_background_by_face (f, face, width - border, 0, border,
				      height);
	  pwayl_fill_background_by_face (f, face, 0,
				      height - bottom_margin - border,
				      width, border);
	}
      else
	{
	  pwayl_clear_frame_area (f, 0, 0, border, height);
	  pwayl_clear_frame_area (f, 0, margin, width, border);
	  pwayl_clear_frame_area (f, width - border, 0, border, height);
	  pwayl_clear_frame_area (f, 0, height - bottom_margin - border,
			       width, border);
	}
    }
  else if (out)
    {
      out->internal_border_dirty = false;
      out->internal_border_painted = false;
    }
}

bool
pwayl_copy_surface_area_device_rects (struct pwayl_frame_output *out,
				   int src_x, int src_y,
				   int dst_x, int dst_y,
				   int width, int height,
				   struct pwayl_damage_rect *src_rect,
				   struct pwayl_damage_rect *dst_rect)
{
  double scale;
  int src_left, src_top, src_right, src_bottom;
  int dst_left, dst_top, dst_right, dst_bottom;
  int copy_width, copy_height;

  if (!out || width <= 0 || height <= 0)
    return false;

  /* Snap every edge of both rectangles to the nearest device pixel,
     exactly as drawing does (pwayl_skia_snap_rect): the moved band must
     land on the rows and columns subsequent draws will abut.  */
  scale = out->scale > 0.0 ? out->scale : 1.0;

  /* A blit can only translate pixels by whole device pixels.  If the
     logical translation maps to a fractional device distance, any
     integer copy places the band up to half a device pixel away from
     where redisplay will draw and abut rows; repeated scrolls re-snap
     from logical coordinates, so the placement error compounds into
     visibly displaced and overlapping lines (pixel-precision scroll at
     fractional scales).  Decline and let the caller redraw instead.
     (At integer scales every translation is integral.)  */
  if (!pwayl_double_integral_p ((dst_x - src_x) * scale)
      || !pwayl_double_integral_p ((dst_y - src_y) * scale))
    return false;

  src_left = (int) round (src_x * scale);
  src_top = (int) round (src_y * scale);
  src_right = (int) round ((src_x + width) * scale);
  src_bottom = (int) round ((src_y + height) * scale);
  dst_left = (int) round (dst_x * scale);
  dst_top = (int) round (dst_y * scale);
  dst_right = (int) round ((dst_x + width) * scale);
  dst_bottom = (int) round ((dst_y + height) * scale);
  copy_width = src_right - src_left;
  copy_height = src_bottom - src_top;

  if (copy_width <= 0 || copy_height <= 0)
    return false;

  /* Even when the translation is integral, the independently snapped
     edges can still disagree by one device pixel: the floating-point
     products can land on opposite sides of a rounding tie (e.g. at
     scale 0.7, widths 393 at x 2432 and 2572 snap to 275 and 276).
     Copying such a mismatched band would leave a one-pixel stale seam
     at an edge redisplay believes it has moved, so decline those too.  */
  if (dst_right - dst_left != copy_width
      || dst_bottom - dst_top != copy_height)
    return false;

  src_rect->valid = true;
  src_rect->x = src_left;
  src_rect->y = src_top;
  src_rect->width = copy_width;
  src_rect->height = copy_height;

  dst_rect->valid = true;
  dst_rect->x = dst_left;
  dst_rect->y = dst_top;
  dst_rect->width = copy_width;
  dst_rect->height = copy_height;
  return true;
}

/* Scroll part of the display as described by RUN.  Pixels are moved in the
   persistent render target.  The common path is a GPU framebuffer blit
   through a scratch FBO, matching pgtk's Skia path and preserving overlap
   semantics.  If direct GL copy is unavailable, fall back to a Skia
   snapshot-and-draw copy.  */
static void
pwayl_scroll_run (struct window *w, struct run *run)
{
  struct frame *f = XFRAME (w->frame);
  int x, y, width, height, from_y, to_y, bottom_y;

  /* Get frame-relative bounding box of the text display area of W,
     without mode lines.  Include the left and right fringe of W.  */
  window_box (w, ANY_AREA, &x, &y, &width, &height);

  from_y = WINDOW_TO_FRAME_PIXEL_Y (w, run->current_y);
  to_y = WINDOW_TO_FRAME_PIXEL_Y (w, run->desired_y);
  bottom_y = y + height;

  if (to_y < from_y)
    {
      /* Scrolling up.  Don't copy part of the mode line at the bottom.  */
      if (from_y + run->height > bottom_y)
	height = bottom_y - from_y;
      else
	height = run->height;
    }
  else
    {
      /* Scrolling down.  Don't copy over the mode line at the bottom.  */
      if (to_y + run->height > bottom_y)
	height = bottom_y - to_y;
      else
	height = run->height;
    }

  if (width <= 0 || height <= 0)
    return;

  block_input ();

  /* Cursor off.  Will be switched on again in the window-end hook.  */
  gui_clear_cursor (w);
  if (!pwayl_copy_surface_area (f, x, from_y, x, to_y, width, height))
    {
      /* The renderer could not move the pixels: a GL failure, or a
	 snapping decline.  The latter still happens routinely at
	 non-integral scales because try_window_reusing_current_matrix
	 and try_window_id call this hook directly, bypassing the
	 no_scrolling_p veto pwayl_update_window_begin sets for
	 dispnew's scrolling_window.  The current matrices already
	 assume the rows moved, so repaint the frame from scratch.  */
      SET_FRAME_GARBAGED (f);
      pwayl_note_full_damage (f);
    }

  unblock_input ();
}

static void
pwayl_after_update_window_line (struct window *w,
				struct glyph_row *desired_row)
{
  struct frame *f;
  int width, height;

  eassert (w);

  if (!desired_row->mode_line_p && !w->pseudo_window_p)
    desired_row->redraw_fringe_bitmaps_p = 1;

  /* When a window has disappeared, make sure that no rest of
     full-width rows stays visible in the internal border.  */
  if (windows_or_buffers_changed && desired_row->full_width_p
      && (f = XFRAME (w->frame),
	  width = FRAME_INTERNAL_BORDER_WIDTH (f), width != 0)
      && (height = desired_row->visible_height, height > 0))
    {
      int y = WINDOW_TO_FRAME_PIXEL_Y (w, max (0, desired_row->y));
      int face_id
	= (FRAME_PARENT_FRAME (f)
	   ? (!NILP (Vface_remapping_alist)
	      ? lookup_basic_face (NULL, f, CHILD_FRAME_BORDER_FACE_ID)
	      : CHILD_FRAME_BORDER_FACE_ID)
	   : (!NILP (Vface_remapping_alist)
	      ? lookup_basic_face (NULL, f, INTERNAL_BORDER_FACE_ID)
	      : INTERNAL_BORDER_FACE_ID));
      struct face *face = FACE_FROM_ID_OR_NULL (f, face_id);

      block_input ();
      if (face)
	{
	  /* Fill with the border face now, as xterm does: this
	     update's present would otherwise flash the strips in the
	     frame background until the next update repaints them.  */
	  pwayl_fill_background_by_face (f, face, 0, y, width, height);
	  pwayl_fill_background_by_face (f, face,
					 FRAME_PIXEL_WIDTH (f) - width, y,
					 width, height);
	}
      else
	{
	  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

	  pwayl_clear_frame_area (f, 0, y, width, height);
	  pwayl_clear_frame_area (f, FRAME_PIXEL_WIDTH (f) - width, y,
				  width, height);
	  /* The strips were cleared to the frame background; repaint
	     them with the border face at the next update.  */
	  if (out)
	    out->internal_border_dirty = true;
	}
      unblock_input ();
    }
}

void
pwayl_update_window_begin (struct window *w)
{
  struct frame *f = XFRAME (w->frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  /* A framebuffer blit moves pixels by whole device pixels, so at a
     non-integral scale scroll runs almost never translate to an exact
     device distance and pwayl_copy_surface_area_device_rects declines
     them.  Veto the scrolling optimization in update_window for this
     update instead: every changed row then goes through the regular
     drawing path, rather than declined copies leaving stale pixels
     behind.  (GTK's gdk_window_scroll and Qt's Wayland backing store
     likewise repaint instead of blitting.  xdisp's direct scroll_run
     calls bypass this flag; see the fallback in pwayl_scroll_run.)  */
  if (out && !pwayl_double_integral_p (out->scale))
    w->desired_matrix->no_scrolling_p = true;

  pwayl_begin_copy_batch (out);
}

void
pwayl_update_window_end (struct window *w, bool cursor_on_p,
		      bool mouse_face_overwritten_p)
{
  struct frame *f = XFRAME (w->frame);

  (void) cursor_on_p;
  (void) mouse_face_overwritten_p;
  pwayl_finish_copy_batch (FRAME_WL_OUTPUT (f));
}

static void
pwayl_flush (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  block_input ();
  if (out)
    {
      pwayl_sync_cursor_overlay (f);
      pwayl_present_or_defer_frame (f);
    }

  if (FRAME_DISPLAY_INFO (f)->display)
    pwayl_display_info_flush (FRAME_DISPLAY_INFO (f));
  unblock_input ();
}

static struct redisplay_interface pwayl_redisplay_interface =
  {
    pwayl_frame_parm_handlers,
    gui_produce_glyphs,
    gui_write_glyphs,
    gui_insert_glyphs,
    gui_clear_end_of_line,
    pwayl_scroll_run,
    pwayl_after_update_window_line,
    pwayl_update_window_begin,
    pwayl_update_window_end,
    pwayl_flush,
    gui_clear_window_mouse_face,
    gui_get_glyph_overhangs,
    gui_fix_overlapping_area,
    pwayl_draw_fringe_bitmap,
    pwayl_define_fringe_bitmap,
    pwayl_destroy_fringe_bitmap,
    pwayl_compute_glyph_string_overhangs,
    pwayl_draw_glyph_string,
    pwayl_define_frame_cursor,
    pwayl_clear_frame_area,
    pwayl_clear_under_internal_border,
    pwayl_draw_window_cursor,
    pwayl_draw_vertical_window_border,
    pwayl_draw_window_divider,
    NULL, /* shift_glyphs_for_insert */
    pwayl_show_hourglass,
    pwayl_hide_hourglass,
    pwayl_default_font_parameter,
  };

/* ==========================================================================
   Terminal / display init
   ========================================================================= */

/* Destroy every registry-bound global and per-display Wayland object
   of DPYINFO.  Shared by pwayl_delete_terminal and the pwayl_term_init
   error paths, so it must tolerate partially-initialized state; the
   Emacs-side resources (fds, bitmaps, xkb, renderer) remain the
   callers' responsibility.  */
static void
pwayl_destroy_display_globals (struct pwayl_display_info *dpyinfo)
{
  pwayl_selection_teardown (dpyinfo);
  pwayl_release_seat (dpyinfo);
  if (dpyinfo->text_input_manager)
    {
      zwp_text_input_manager_v3_destroy (dpyinfo->text_input_manager);
      dpyinfo->text_input_manager = NULL;
    }
  if (dpyinfo->decoration_manager)
    {
      zxdg_decoration_manager_v1_destroy (dpyinfo->decoration_manager);
      dpyinfo->decoration_manager = NULL;
    }
  if (dpyinfo->background_effect_manager)
    {
      ext_background_effect_manager_v1_destroy
	(dpyinfo->background_effect_manager);
      dpyinfo->background_effect_manager = NULL;
    }
  if (dpyinfo->subcompositor)
    {
      wl_subcompositor_destroy (dpyinfo->subcompositor);
      dpyinfo->subcompositor = NULL;
    }
  while (dpyinfo->monitors)
    {
      struct pwayl_monitor *monitor = dpyinfo->monitors;
      dpyinfo->monitors = monitor->next;
      pwayl_destroy_monitor (monitor);
    }
  dpyinfo->n_monitors = 0;
  if (dpyinfo->xdg_output_manager)
    {
      zxdg_output_manager_v1_destroy (dpyinfo->xdg_output_manager);
      dpyinfo->xdg_output_manager = NULL;
    }
  if (dpyinfo->presentation)
    {
      wp_presentation_destroy (dpyinfo->presentation);
      dpyinfo->presentation = NULL;
    }
  while (dpyinfo->activation_tokens)
    pwayl_activation_token_forget (dpyinfo->activation_tokens, true);
  if (dpyinfo->activation)
    {
      xdg_activation_v1_destroy (dpyinfo->activation);
      dpyinfo->activation = NULL;
    }
  if (dpyinfo->cursor_surface)
    {
      wl_surface_destroy (dpyinfo->cursor_surface);
      dpyinfo->cursor_surface = NULL;
    }
  for (int i = 0; i < ARRAYELTS (dpyinfo->dnd_cursors); i++)
    {
      pwayl_free_cursor (dpyinfo->dnd_cursors[i]);
      dpyinfo->dnd_cursors[i] = NULL;
    }
  if (dpyinfo->cursor_theme)
    {
      wl_cursor_theme_destroy (dpyinfo->cursor_theme);
      dpyinfo->cursor_theme = NULL;
      dpyinfo->cursor_default = NULL;
    }
  xfree (dpyinfo->cursor_theme_name);
  dpyinfo->cursor_theme_name = NULL;
  if (dpyinfo->viewporter)
    {
      wp_viewporter_destroy (dpyinfo->viewporter);
      dpyinfo->viewporter = NULL;
    }
  if (dpyinfo->fractional_scale_manager)
    {
      wp_fractional_scale_manager_v1_destroy
	(dpyinfo->fractional_scale_manager);
      dpyinfo->fractional_scale_manager = NULL;
    }
  if (dpyinfo->data_device_manager)
    {
      wl_data_device_manager_destroy (dpyinfo->data_device_manager);
      dpyinfo->data_device_manager = NULL;
    }
  if (dpyinfo->primary_selection_manager)
    {
      zwp_primary_selection_device_manager_v1_destroy
	(dpyinfo->primary_selection_manager);
      dpyinfo->primary_selection_manager = NULL;
    }
  if (dpyinfo->shm)
    {
      wl_shm_destroy (dpyinfo->shm);
      dpyinfo->shm = NULL;
    }
  if (dpyinfo->wm_base)
    {
      xdg_wm_base_destroy (dpyinfo->wm_base);
      dpyinfo->wm_base = NULL;
    }
  if (dpyinfo->compositor)
    {
      wl_compositor_destroy (dpyinfo->compositor);
      dpyinfo->compositor = NULL;
    }
  if (dpyinfo->registry)
    {
      wl_registry_destroy (dpyinfo->registry);
      dpyinfo->registry = NULL;
    }
}

void
pwayl_delete_terminal (struct terminal *terminal)
{
  struct pwayl_display_info *dpyinfo = terminal->display_info.wl;
  Lisp_Object tail, frame;

  /* delete_terminal below clears the name; nothing to do if it ran.  */
  if (!terminal->name)
    return;

  block_input ();

  /* Delete the frames while the connection is still up, so their
     surfaces are released cleanly.  */
  FOR_EACH_FRAME (tail, frame)
    if (FRAME_LIVE_P (XFRAME (frame))
	&& XFRAME (frame)->terminal == terminal)
      delete_frame (frame, Qnoelisp);
  pwayl_evq_discard_dead_frames ();

  if (dpyinfo->display)
    {
      image_destroy_all_bitmaps (dpyinfo);
      if (dpyinfo->connection >= 0)
	{
	  pwayl_display_info_set_write_watch (dpyinfo, false);
	  delete_read_fd (dpyinfo->connection);
	}
      if (dpyinfo->repeat_timer_fd >= 0)
	{
	  delete_keyboard_wait_descriptor (dpyinfo->repeat_timer_fd);
	  close (dpyinfo->repeat_timer_fd);
	  dpyinfo->repeat_timer_fd = -1;
	}
      pwayl_destroy_display_globals (dpyinfo);
      pwayl_render_release_display (dpyinfo);
      wl_display_disconnect (dpyinfo->display);
      dpyinfo->display = NULL;
      dpyinfo->connection = -1;
    }

  if (dpyinfo->xkb_compose_state)
    {
      xkb_compose_state_unref (dpyinfo->xkb_compose_state);
      dpyinfo->xkb_compose_state = NULL;
    }
  if (dpyinfo->xkb_compose_table)
    {
      xkb_compose_table_unref (dpyinfo->xkb_compose_table);
      dpyinfo->xkb_compose_table = NULL;
    }
  if (dpyinfo->xkb_state)
    {
      xkb_state_unref (dpyinfo->xkb_state);
      dpyinfo->xkb_state = NULL;
    }
  if (dpyinfo->xkb_keymap)
    {
      xkb_keymap_unref (dpyinfo->xkb_keymap);
      dpyinfo->xkb_keymap = NULL;
    }
  if (dpyinfo->xkb_context)
    {
      xkb_context_unref (dpyinfo->xkb_context);
      dpyinfo->xkb_context = NULL;
    }

  delete_terminal (terminal);

  /* Unlink from x_display_list and free the display info.  */
  if (x_display_list == dpyinfo)
    x_display_list = dpyinfo->next;
  else
    for (struct pwayl_display_info *d = x_display_list; d; d = d->next)
      if (d->next == dpyinfo)
	{
	  d->next = dpyinfo->next;
	  break;
	}
  xfree (dpyinfo->bitmaps);
  dpyinfo->terminal = NULL;
  terminal->display_info.wl = NULL;
  xfree (dpyinfo);
  unblock_input ();
}

/* No X-style resource database on Wayland; report no resource found.  */
static const char *
pwayl_get_string_resource (void *rdb, const char *name, const char *class)
{
  return NULL;
}

/* Wayland has no pointer warping; this is a no-op.  */
void
frame_set_mouse_pixel_position (struct frame *f, int pix_x, int pix_y)
{
}

/* Install FONT_OBJECT (for FONTSET) as the font of frame F, and derive
   the frame's character cell metrics.  This is terminal->set_new_font_hook,
   called by gui_set_font; without it FRAME_FONT stays NULL.  */
static Lisp_Object
pwayl_new_font (struct frame *f, Lisp_Object font_object, int fontset)
{
  struct font *font = XFONT_OBJECT (font_object);
  int font_ascent, font_descent;

  if (fontset < 0)
    fontset = fontset_from_font (font_object);
  FRAME_FONTSET (f) = fontset;

  if (FRAME_FONT (f) == font)
    /* Already the frame font; nothing to do.  */
    return font_object;

  /* Never replace a working frame font with a degenerate zero-pixel one:
     some font-resolution paths re-resolve the default family to a
     size-0 entity, which would wipe out the real font (and, via
     recompute_basic_faces, the realized default face).  */
  if (font->pixel_size == 0 && FRAME_FONT (f) != NULL)
    return font_object;

  FRAME_FONT (f) = font;

  FRAME_BASELINE_OFFSET (f) = font->baseline_offset;
  FRAME_COLUMN_WIDTH (f) = font->average_width;
  get_font_ascent_descent (font, &font_ascent, &font_descent);
  FRAME_LINE_HEIGHT (f) = font_ascent + font_descent;

  FRAME_TAB_BAR_HEIGHT (f)
    = FRAME_TAB_BAR_LINES (f) * FRAME_LINE_HEIGHT (f);

  /* Now make the frame display the given font.  */
  if (FRAME_WL_SURFACE (f) != NULL)
    adjust_frame_size (f, FRAME_COLS (f) * FRAME_COLUMN_WIDTH (f),
		       FRAME_LINES (f) * FRAME_LINE_HEIGHT (f), 3,
		       false, Qfont);

  return font_object;
}

static struct terminal *
pwayl_create_terminal (struct pwayl_display_info *dpyinfo)
{
  struct terminal *terminal;

  terminal = create_terminal (output_pwayl, &pwayl_redisplay_interface);
  terminal->display_info.wl = dpyinfo;
  dpyinfo->terminal = terminal;

  terminal->clear_frame_hook = pwayl_clear_frame;
  terminal->ring_bell_hook = pwayl_ring_bell;
  terminal->toggle_invisible_pointer_hook = pwayl_toggle_invisible_pointer;
  terminal->update_begin_hook = pwayl_update_begin;
  terminal->update_end_hook = pwayl_update_end;
  terminal->read_socket_hook = pwayl_read_socket;
  terminal->frame_up_to_date_hook = pwayl_frame_up_to_date;
  terminal->buffer_flipping_unblocked_hook
    = pwayl_buffer_flipping_unblocked_hook;
  terminal->mouse_position_hook = pwayl_mouse_position;
  terminal->defined_color_hook = pwayl_defined_color;
  terminal->free_pixmap = pwayl_free_pixmap;
  terminal->query_frame_background_color = pwayl_query_frame_background_color;
  terminal->set_frame_alpha_hook = pwayl_set_frame_alpha;
  terminal->query_colors = pwayl_query_colors;
  terminal->get_string_resource_hook = pwayl_get_string_resource;
  terminal->get_focus_frame = pwayl_get_focus_frame;
  terminal->focus_frame_hook = pwayl_focus_frame;
  terminal->frame_rehighlight_hook = pwayl_frame_rehighlight;
  terminal->frame_raise_lower_hook = pwayl_frame_raise_lower;
  terminal->frame_visible_invisible_hook = pwayl_make_frame_visible_invisible;
  terminal->fullscreen_hook = pwayl_fullscreen;
  terminal->iconify_frame_hook = pwayl_iconify_frame;
  terminal->menu_show_hook = pwayl_menu_show;
  terminal->popup_dialog_hook = pwayl_popup_dialog;
  terminal->set_frame_offset_hook = pwayl_set_offset;
  terminal->set_window_size_hook = pwayl_set_window_size;
  terminal->set_new_font_hook = pwayl_new_font;
  terminal->implicit_set_name_hook = pwayl_implicitly_set_name;
  terminal->change_tab_bar_height_hook = pwayl_change_tab_bar_height;
  terminal->change_tool_bar_height_hook = pwayl_change_tool_bar_height;
  terminal->clear_image_resources_hook = pwayl_clear_image_resources;
  terminal->delete_frame_hook = pwayl_delete_frame;
  terminal->delete_terminal_hook = pwayl_delete_terminal;

  return terminal;
}

struct pwayl_display_info *
pwayl_term_init (Lisp_Object display_name)
{
  struct wl_display *display;
  struct pwayl_display_info *dpyinfo;
  struct terminal *terminal;
  char *name;

  /* Load the X11 color-name database before allocating Wayland state, so a
     non-local exit here cannot orphan the connection, its fds, or dpyinfo.  */
  if (NILP (pwayl_color_map))
    pwayl_color_map = Fx_load_color_file (Fexpand_file_name
					  (build_string ("rgb.txt"),
					   Vdata_directory));

  block_input ();

  if (STRINGP (display_name))
    name = SSDATA (display_name);
  else
    name = NULL;

  display = wl_display_connect (name);
  if (!display)
    {
      unblock_input ();
      return NULL;
    }

  baud_rate = 19200;

  dpyinfo = xzalloc (sizeof *dpyinfo);
  dpyinfo->display = display;
  dpyinfo->connection = wl_display_get_fd (display);
  /* Client-side key auto-repeat: expirations of this timerfd drive the
     synthesized repeats (see pwayl_check_key_repeat).  The rate/delay are
     overridden by wl_keyboard.repeat_info; default until it arrives.  */
  dpyinfo->repeat_timer_fd = timerfd_create (CLOCK_MONOTONIC,
					     TFD_NONBLOCK | TFD_CLOEXEC);
  dpyinfo->repeat_rate = 25;
  dpyinfo->repeat_delay = 400;
  dpyinfo->n_planes = 24;
  dpyinfo->color_p = 1;
  dpyinfo->screen_width = 1920;
  dpyinfo->screen_height = 1080;
  /* Logical font resolution in dots per inch.  Point sizes (e.g. the "-10"
     in "monospace-10") convert to pixels through this; compositor buffer
     scaling is handled separately through pwayl_frame_output.scale.  Do not
     replace this with physical monitor DPI, or point-size fonts are scaled
     once by font opening and again by Wayland/Skia surface scaling.  */
  dpyinfo->resx = 96;
  dpyinfo->resy = 96;

  dpyinfo->registry = wl_display_get_registry (display);
  wl_registry_add_listener (dpyinfo->registry, &registry_listener, dpyinfo);
  wl_display_roundtrip (display);
  if (dpyinfo->xdg_output_manager && dpyinfo->monitors)
    wl_display_roundtrip (display);

  if (!dpyinfo->compositor || !dpyinfo->wm_base)
    {
      if (dpyinfo->repeat_timer_fd >= 0)
	close (dpyinfo->repeat_timer_fd);
      pwayl_destroy_display_globals (dpyinfo);
      wl_display_disconnect (display);
      xfree (dpyinfo);
      unblock_input ();
      error ("Wayland compositor lacks wl_compositor or xdg_wm_base");
    }

  if (!pwayl_init_egl (dpyinfo))
    {
      if (dpyinfo->repeat_timer_fd >= 0)
	close (dpyinfo->repeat_timer_fd);
      pwayl_destroy_display_globals (dpyinfo);
      wl_display_disconnect (display);
      xfree (dpyinfo);
      unblock_input ();
      error ("Failed to initialize EGL on the Wayland display");
    }

  dpyinfo->xkb_context = xkb_context_new (XKB_CONTEXT_NO_FLAGS);
  if (!dpyinfo->xkb_context)
    {
      /* A NULL xkb_context (OOM or missing xkeyboard-config) would crash in
	 xkb_keymap_new_from_string on the first keymap event; refuse now.  */
      if (dpyinfo->repeat_timer_fd >= 0)
	close (dpyinfo->repeat_timer_fd);
      pwayl_destroy_display_globals (dpyinfo);
      pwayl_render_release_display (dpyinfo);
      wl_display_disconnect (display);
      xfree (dpyinfo);
      unblock_input ();
      error ("Failed to create an xkbcommon context");
    }

  terminal = pwayl_create_terminal (dpyinfo);

  /* Keyboard.  */
  terminal->kboard = allocate_kboard (Qpwayl);
  terminal->kboard->reference_count++;

  dpyinfo->next = x_display_list;
  x_display_list = dpyinfo;

  Lisp_Object lisp_name
    = build_string (name ? name : "pwayl");
  dpyinfo->name_list_element = Fcons (lisp_name, Qnil);
  terminal->name = xlispstrdup (lisp_name);

  /* Bind the data device to the seat for CLIPBOARD support.  */
  pwayl_selection_setup (dpyinfo);
  pwayl_text_input_setup (dpyinfo);

  /* Wake Emacs when the compositor sends us events, and when a held key's
     repeat timer fires.  */
  if (dpyinfo->connection >= 0)
    add_read_fd (dpyinfo->connection, pwayl_connection_fd_callback, dpyinfo);
  if (dpyinfo->repeat_timer_fd >= 0)
    add_keyboard_wait_descriptor (dpyinfo->repeat_timer_fd);

  unblock_input ();
  return dpyinfo;
}

/* Process-wide setup that does not depend on a Wayland display.  Core
   code dereferences the text conversion interface on every key sequence,
   so it must be registered even in sessions that never open one.  */

void
init_pwaylterm (void)
{
#ifdef HAVE_TEXT_CONVERSION
  register_textconv_interface (&pwayl_text_conversion_interface);
#endif
}

/* Return the display info for the Wayland display named NAME, opening a
   connection if none is open; NULL if the connection fails.  Shared by
   check_x_display_info and Fx_open_connection, which differ only in how
   they report that failure.  */

struct pwayl_display_info *
pwayl_display_info_for_name (Lisp_Object name)
{
  for (struct pwayl_display_info *d = x_display_list; d; d = d->next)
    if (!NILP (Fstring_equal (XCAR (d->name_list_element), name)))
      return d;

  return pwayl_term_init (name);
}

/* Return the display info designated by OBJECT: nil for the selected
   frame's display, a terminal, a display name (connecting to it if it
   is not open), or a frame.  */

struct pwayl_display_info *
check_x_display_info (Lisp_Object object)
{
  if (NILP (object))
    {
      struct frame *sf = XFRAME (selected_frame);

      if (FRAME_WAYLAND_P (sf) && FRAME_LIVE_P (sf))
	return FRAME_DISPLAY_INFO (sf);
      if (x_display_list)
	return x_display_list;
      error ("No Wayland display connection");
    }

  if (TERMINALP (object))
    {
      struct terminal *t = decode_live_terminal (object);

      if (t->type != output_pwayl)
	error ("Terminal %d is not a Wayland display", t->id);
      return t->display_info.wl;
    }

  if (STRINGP (object))
    {
      struct pwayl_display_info *dpyinfo = pwayl_display_info_for_name (object);

      if (!dpyinfo)
	error ("Cannot connect to Wayland display %s", SSDATA (object));
      return dpyinfo;
    }

  return FRAME_DISPLAY_INFO (decode_window_system_frame (object));
}

/* Return the name of the keysym KEYSYM (xkb keysym value).  */
char *
get_keysym_name (int keysym)
{
  static char buffer[64];
  xkb_keysym_get_name (keysym, buffer, sizeof buffer);
  return buffer;
}

DEFUN ("pwayl-skia-gl-enabled-p", Fwl_skia_gl_enabled_p,
       Swl_skia_gl_enabled_p, 0, 1, 0,
       doc: /* Return non-nil if FRAME has a live Wayland Skia GL surface.
If FRAME is nil, use the selected frame.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);

  return (out && out->skia.egl_surface && out->skia.egl_context
	  && out->skia.gl_context && out->skia.surface && out->skia.canvas
	  && out->skia.render_fbo)
    ? Qt : Qnil;
}

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylterm-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */

/* ==========================================================================
   GC / marking / syms
   ========================================================================= */

void
mark_pwaylterm (void)
{
  for (int i = 0; i < pwayl_event_q.nr; i++)
    {
      union buffered_input_event *ev = pwayl_evq_at (i);

      if (ev->ie.kind == SELECTION_REQUEST_EVENT
	  || ev->ie.kind == SELECTION_CLEAR_EVENT)
	continue;

      mark_object (ev->ie.x);
      mark_object (ev->ie.y);
      mark_object (ev->ie.frame_or_window);
      mark_object (ev->ie.arg);
      mark_object (ev->ie.device);
    }

  for (struct pwayl_display_info *d = x_display_list; d; d = d->next)
    {
      mark_object (d->name_list_element);
      pwayl_selection_mark (d);
    }
}

/* All DEFVAR variables here live in the generated `globals' struct, so
   no backing C globals are declared in this file.  */

void
syms_of_pwaylterm (void)
{
  pwayl_color_map = Qnil;
  staticpro (&pwayl_color_map);

  DEFVAR_LISP ("x-ctrl-keysym", Vx_ctrl_keysym,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_ctrl_keysym = Qnil;
  DEFVAR_LISP ("x-alt-keysym", Vx_alt_keysym,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_alt_keysym = Qnil;
  DEFVAR_LISP ("x-hyper-keysym", Vx_hyper_keysym,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_hyper_keysym = Qnil;
  DEFVAR_LISP ("x-meta-keysym", Vx_meta_keysym,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_meta_keysym = Qnil;
  DEFVAR_LISP ("x-super-keysym", Vx_super_keysym,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_super_keysym = Qnil;

  DEFVAR_BOOL ("x-use-underline-position-properties",
	       x_use_underline_position_properties,
	       doc: /* SKIP: real doc in xterm.c.  */);
  x_use_underline_position_properties = true;

  DEFVAR_BOOL ("x-underline-at-descent-line",
	       x_underline_at_descent_line,
	       doc: /* SKIP: real doc in xterm.c.  */);
  x_underline_at_descent_line = false;

  DEFVAR_LISP ("x-toolkit-scroll-bars", Vx_toolkit_scroll_bars,
	       doc: /* SKIP: real doc in xterm.c.  */);
  Vx_toolkit_scroll_bars = Qnil;

  DEFVAR_BOOL ("pwayl-partial-present", pwayl_partial_present,
	       doc: /* Non-nil means present only damaged frame regions.
When non-nil and the EGL implementation supports buffer age and
swap-with-damage, Emacs restricts buffer swaps to the regions that
actually changed instead of presenting the full frame.  This reduces
compositor work but is still experimental; leave it nil if you see
rendering artifacts.  */);
  pwayl_partial_present = false;

  defsubr (&Swl_skia_gl_enabled_p);

#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_defsubr_pwaylterm_tests ();
  pwayl_defsubr_pwaylskia_tests ();
#endif

  Fprovide (Qpwayl, Qnil);
}
