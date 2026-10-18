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
#include "termopts.h"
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
#include <wayland-cursor.h>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#ifdef PWAYL_SKIA_TEST_HOOKS
#include "presentation-time-client-protocol.h"
#endif
#include "xdg-activation-v1-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"

/* All Wayland connections.  */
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

#ifdef PWAYL_SKIA_TEST_HOOKS
struct pwayl_presentation_feedback_record
{
  struct pwayl_presentation_feedback_record *next;
  struct pwayl_frame_output *out;
  struct wp_presentation_feedback *feedback;
};
#endif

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
   survives GC.  */
static Lisp_Object pwayl_color_map;

/* Whether a HELP_EVENT with real help text has been generated, so
   pointer/keyboard focus loss can clear the displayed help with a nil
   HELP_EVENT.  */
static bool any_help_event_p;

/* Queue of input events produced by Wayland event callbacks (which fire
   during wl_display_dispatch_pending inside the read_socket hook) and
   drained into the keyboard buffer by pwayl_read_socket.  */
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
	 and we must not reprocess events.  */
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

void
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

void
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

/* Enqueue a HELP_EVENT for HELP on frame F with the payload of
   gen_help_event.  Listeners queue all events through pwayl_evq, so GC
   marking and longjmp safety are uniform.  */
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
static void pwayl_sync_cursor_overlay (struct frame *);
static bool pwayl_present_or_defer_frame (struct frame *);


/***********************************************************************
				Present
 ***********************************************************************/

bool
pwayl_frame_needs_buffer_alpha (struct frame *f)
{
  return f->alpha_background < 1.0;
}

/* The scale OUT is laid out at, 1.0 when unknown.  Frames lay out in
   device pixels; these helpers convert at the protocol boundary only.  */
double
pwayl_frame_output_scale (struct pwayl_frame_output *out)
{
  return out && out->scale > 0.0 ? out->scale : 1.0;
}

int
pwayl_physical_size (struct pwayl_frame_output *out, int logical)
{
  return (int) (logical * pwayl_frame_output_scale (out) + 0.5);
}

int
pwayl_logical_coord (struct pwayl_frame_output *out, int device)
{
  return (int) round (device / pwayl_frame_output_scale (out));
}

int
pwayl_logical_size (struct pwayl_frame_output *out, int device)
{
  return max (1, pwayl_logical_coord (out, device));
}

int
pwayl_frame_coord_from_fixed (struct frame *f, wl_fixed_t fixed)
{
  struct pwayl_frame_output *out = f ? FRAME_PWAYL_OUTPUT (f) : NULL;

  return (int) round (wl_fixed_to_double (fixed)
		      * pwayl_frame_output_scale (out));
}

/* The fringe width at scale 1, in pixels.  */
enum { PWAYL_DEFAULT_FRINGE_WIDTH = 8 };

/* The default fringe width of F, scaled to its device pixels.  */
int
pwayl_default_fringe_width (struct frame *f)
{
  double scale;

  if (!FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f))
    return PWAYL_DEFAULT_FRINGE_WIDTH;
  scale = pwayl_frame_output_scale (FRAME_PWAYL_OUTPUT (f));
  return max (1, (int) round (PWAYL_DEFAULT_FRINGE_WIDTH * scale));
}

/* SCALE in units of 1/PWAYL_SCALE_UNITS.  */
long
pwayl_scale_units (double scale)
{
  return lround (scale * PWAYL_SCALE_UNITS);
}

/* MONITOR's mode in the output's orientation: modes are untransformed,
   the odd transforms rotate by 90 or 270 degrees.  */
static void
pwayl_monitor_mode_size (struct pwayl_monitor *monitor, int *width,
			 int *height)
{
  bool swap = monitor->transform & 1;

  *width = swap ? monitor->height : monitor->width;
  *height = swap ? monitor->width : monitor->height;
}

/* MONITOR's mode over its xdg-output logical size, in scale units; 0
   without a logical size or when the two axes disagree.  */
static long
pwayl_monitor_xdg_ratio (struct pwayl_monitor *monitor)
{
  int mode_width, mode_height;

  if (!monitor->xdg_output || !monitor->logical_size_valid
      || monitor->width <= 0 || monitor->height <= 0
      || monitor->logical_width <= 0 || monitor->logical_height <= 0)
    return 0;
  pwayl_monitor_mode_size (monitor, &mode_width, &mode_height);
  /* The longer logical axis rounds least; the other must agree with
     it within one unit.  */
  bool wide = monitor->logical_width >= monitor->logical_height;
  double w = (double) mode_width / monitor->logical_width;
  double h = (double) mode_height / monitor->logical_height;
  long ratio = pwayl_scale_units (wide ? w : h);
  long other = pwayl_scale_units (wide ? h : w);

  return labs (ratio - other) <= 1 ? ratio : 0;
}

/* Whether MONITOR's compositor lays outputs out in physical pixels:
   it advertises the mode as the xdg-output logical size although the
   output is scaled, so that size and position count physical pixels.  */
static bool
pwayl_monitor_physical_layout_p (struct pwayl_monitor *monitor)
{
  long ratio = pwayl_monitor_xdg_ratio (monitor);

  return ratio > 0 && ratio <= PWAYL_SCALE_UNITS && monitor->scale > 1;
}

/* The fractional scale the compositor last preferred for a frame on
   MONITOR, 0 if none.  */
static double
pwayl_monitor_preferred_scale (struct pwayl_monitor *monitor)
{
  Lisp_Object tail, frame;
  double scale = 0.0;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *f = XFRAME (frame);
      struct pwayl_frame_output *out;

      if (!FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f))
	continue;
      out = FRAME_PWAYL_OUTPUT (f);
      if (out->monitor == monitor && out->preferred_scale > scale)
	scale = out->preferred_scale;
    }
  return scale;
}

/* MONITOR's device scale: its mode over its xdg-output logical size,
   its integer scale in a physical layout, else the fractional scale
   last preferred for a frame on it, else its integer scale.  0 while
   the monitor is being described, at first or after a change.  */
double
pwayl_monitor_device_scale (struct pwayl_monitor *monitor)
{
  if (!monitor || !monitor->done || monitor->pending)
    return 0.0;
  if (monitor->xdg_output)
    {
      long ratio;

      if (!monitor->logical_size_valid)
	return 0.0;
      ratio = pwayl_monitor_xdg_ratio (monitor);
      if (ratio > 0)
	return (pwayl_monitor_physical_layout_p (monitor)
		? monitor->scale : (double) ratio / PWAYL_SCALE_UNITS);
    }
  else
    {
      double preferred = pwayl_monitor_preferred_scale (monitor);

      if (preferred > 0.0)
	return pwayl_scale_units (preferred) / (double) PWAYL_SCALE_UNITS;
    }
  return max (monitor->scale, 1);
}

/* The scale the display lays out at: the largest device scale among
   its monitors, an integer without wp_viewporter (frames then scale
   by wl_surface.set_buffer_scale).  The current scale while no
   monitor is described.  */
static double
pwayl_display_scale (struct pwayl_display_info *dpyinfo)
{
  double scale = 0.0;

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      double monitor_scale = pwayl_monitor_device_scale (monitor);

      if (monitor_scale > scale)
	scale = monitor_scale;
    }
  if (scale <= 0.0)
    return dpyinfo->scale;
  if (!dpyinfo->viewporter)
    scale = ((pwayl_scale_units (scale) + PWAYL_SCALE_UNITS - 1)
	     / PWAYL_SCALE_UNITS);
  return scale;
}

/* Make SCALE the display's and have `reconsider-frame-fonts' reopen
   the fonts of every frame on it at the new resolution.  */
static void
pwayl_apply_display_scale (struct pwayl_display_info *dpyinfo, double scale)
{
  struct input_event event;

  dpyinfo->scale = scale;
  dpyinfo->resx = dpyinfo->resy = 96.0 * scale;
  if (!dpyinfo->terminal)
    return;
  EVENT_INIT (event);
  event.kind = CONFIG_CHANGED_EVENT;
  event.frame_or_window = XCAR (dpyinfo->name_list_element);
  event.arg = Qfont_render;
  kbd_buffer_store_event (&event);
}

/* Apply the decrease of the display scale that waited for a flapping
   output to settle.  */
static void
pwayl_display_scale_timer (struct atimer *timer)
{
  struct pwayl_display_info *dpyinfo = timer->client_data;
  double scale = pwayl_display_scale (dpyinfo);

  dpyinfo->scale_timer = NULL;
  if (pwayl_scale_units (scale) != pwayl_scale_units (dpyinfo->scale))
    pwayl_apply_display_scale (dpyinfo, scale);
}

/* Recompute the display scale from its monitors and apply a change:
   an increase at once, a decrease after PWAYL_SCALE_DECREASE_DELAY_MS,
   so an output that flaps costs no font reload.  */
void
pwayl_update_display_scale (struct pwayl_display_info *dpyinfo)
{
  double scale = pwayl_display_scale (dpyinfo);
  long new_units = pwayl_scale_units (scale);
  long old_units = pwayl_scale_units (dpyinfo->scale);

  if (dpyinfo->scale_timer)
    {
      cancel_atimer (dpyinfo->scale_timer);
      dpyinfo->scale_timer = NULL;
    }
  if (new_units < old_units && dpyinfo->terminal)
    dpyinfo->scale_timer
      = start_atimer (ATIMER_RELATIVE,
		      dtotimespec (PWAYL_SCALE_DECREASE_DELAY_MS / 1000.0),
		      pwayl_display_scale_timer, dpyinfo);
  else if (new_units != old_units)
    pwayl_apply_display_scale (dpyinfo, scale);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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

#ifdef PWAYL_SKIA_TEST_HOOKS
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
#endif

static void
pwayl_destroy_frame_callback (struct pwayl_frame_output *out)
{
  if (out->frame_callback)
    {
      wl_callback_destroy (out->frame_callback);
      out->frame_callback = NULL;
    }
}

/* Present F if what held its present back is gone: a frame callback, or
   the compositor holding all its window buffers.  */
void
pwayl_present_pending_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  block_input ();
  /* The render target of a garbaged frame was replaced after the
     present was deferred and is empty.  Redisplay presents it.  */
  if (out && out->pending_present && !buffer_flipping_blocked_p ()
      && !FRAME_GARBAGED_P (f))
    {
      pwayl_sync_cursor_overlay (f);
      pwayl_present_or_defer_frame (f);
    }
  unblock_input ();
}

static void
pwayl_frame_callback_done (void *data, struct wl_callback *callback,
			   uint32_t callback_data)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  (void) callback_data;

  block_input ();
  if (out && out->frame_callback == callback)
    {
      out->frame_callback = NULL;
#ifdef PWAYL_SKIA_TEST_HOOKS
      out->frame_callback_done_count++;
#endif
      wl_callback_destroy (callback);

      pwayl_present_pending_frame (f);
    }
  else
    wl_callback_destroy (callback);
  unblock_input ();
}

static const struct wl_callback_listener pwayl_frame_callback_listener =
  {
    .done = pwayl_frame_callback_done,
  };

#ifdef PWAYL_SKIA_TEST_HOOKS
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
  struct pwayl_presentation_feedback_record *record = data;

  if (record->out)
    record->out->presentation_feedback_sync_output_count++;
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

  /* The protocol delivers exactly one presented/discarded event; the
     proxy must be destroyed here or it leaks per present.  */
  pwayl_presentation_feedback_forget (record, true);
}

static void
pwayl_presentation_feedback_discarded (void *data,
				    struct wp_presentation_feedback *feedback)
{
  struct pwayl_presentation_feedback_record *record = data;

  if (record->out)
    record->out->presentation_feedback_discarded_count++;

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
  return out && out->presentation_feedback_enabled;
}

static struct pwayl_presentation_feedback_record *
pwayl_request_presentation_feedback (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  out->presentation_feedback_requested_count++;
  return record;
}

static void
pwayl_destroy_presentation_feedbacks (struct pwayl_frame_output *out)
{
  while (out->presentation_feedbacks)
    pwayl_presentation_feedback_forget (out->presentation_feedbacks, true);
}
#endif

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

bool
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
pwayl_damage_region_add_clipped (struct pwayl_frame_output *out,
				 struct pwayl_damage_region *region,
				 int x, int y, int width, int height)
{
  struct pwayl_damage_rect rect;

  if (!pwayl_damage_rect_clip (out, &rect, x, y, width, height))
    return false;
  return pwayl_damage_region_add_rect (out, region, &rect);
}

void
pwayl_note_full_damage (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return;

  pwayl_damage_region_set_full (&out->damage);
  out->render_dirty = true;
}

void
pwayl_note_damage (struct frame *f, int x, int y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return;

  if (pwayl_damage_region_add_clipped (out, &out->damage, x, y, width, height))
    pwayl_mark_render_dirty (f);
}

void
pwayl_note_device_damage_rect (struct frame *f,
			       const struct pwayl_damage_rect *rect)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !rect->valid)
    return;

  if (pwayl_damage_region_add_rect (out, &out->damage, rect))
    pwayl_mark_render_dirty (f);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!pwayl_cursor_overlay_damage_pending_p (out))
    return;

  if (out->cursor_overlay_presented_visible)
    pwayl_damage_region_add_clipped (out, damage,
				     out->cursor_overlay_presented_x,
				     out->cursor_overlay_presented_y,
				     out->cursor_overlay_presented_width,
				     out->cursor_overlay_presented_height);
  if (out->cursor_overlay_visible)
    pwayl_damage_region_add_clipped (out, damage,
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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

#ifdef PWAYL_SKIA_TEST_HOOKS
static void
pwayl_note_frame_present_queued (struct pwayl_frame_output *out,
			      const struct pwayl_damage_region *damage)
{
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
}
#endif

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

#ifdef PWAYL_SKIA_TEST_HOOKS
void
pwayl_note_present_draw (struct pwayl_frame_output *out,
		      const struct pwayl_damage_region *damage)
{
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
}
#endif

#ifdef PWAYL_SKIA_TEST_HOOKS
static void
pwayl_note_present_commit (struct pwayl_frame_output *out,
		      const struct pwayl_damage_region *damage)
{
  struct pwayl_damage_rect bounds;

  pwayl_damage_region_bounds (out, damage, &bounds);
  out->present_commit_count++;
  out->present_commit_pixels += pwayl_damage_region_pixels (out, damage);
  out->present_commit_last_x = bounds.x;
  out->present_commit_last_y = bounds.y;
  out->present_commit_last_width = bounds.width;
  out->present_commit_last_height = bounds.height;
}
#endif

static void
pwayl_present_transaction_init (struct pwayl_present_transaction *tx,
				struct frame *f,
				const struct pwayl_damage_region *frame_damage)
{
  tx->frame = f;
  tx->out = FRAME_PWAYL_OUTPUT (f);
  tx->alpha = pwayl_frame_alpha (f);
  tx->frame_damage = *frame_damage;
  pwayl_damage_region_clear (&tx->surface_damage);
  tx->frame_callback = NULL;
#ifdef PWAYL_SKIA_TEST_HOOKS
  tx->feedback = NULL;
#endif
}

static void
pwayl_present_transaction_prepare_commit (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

#ifdef PWAYL_SKIA_TEST_HOOKS
  tx->feedback = pwayl_request_presentation_feedback (tx->frame);
#endif
  if (!out->frame_callback && out->surface)
    {
      tx->frame_callback = wl_surface_frame (out->surface);
      if (tx->frame_callback)
	wl_callback_add_listener (tx->frame_callback,
				  &pwayl_frame_callback_listener, tx->frame);
    }

  /* The compositor learns what changed since the surface's last
     present, all of it on the first one.  */
  tx->surface_damage = tx->frame_damage;
  if (!out->surface_mapped || out->present_needs_full_damage
      || tx->surface_damage.nrects == 0)
    pwayl_damage_region_set_full (&tx->surface_damage);
}

static void
pwayl_present_transaction_finish (struct pwayl_present_transaction *tx)
{
  struct pwayl_frame_output *out = tx->out;

  if (tx->frame_callback)
    {
      out->frame_callback = tx->frame_callback;
      out->frame_callback_since = monotonic_coarse_timespec ();
      tx->frame_callback = NULL;
    }

#ifdef PWAYL_SKIA_TEST_HOOKS
  tx->feedback = NULL;
#endif
  out->surface_mapped = true;
  out->surface_regions_dirty = false;
  /* This present published full buffer damage when the flag was set (see
     pwayl_present_transaction_prepare_commit), so the compositor's
     retained composite is fully refreshed; the per-frame damage chain is
     continuous again.  */
  out->present_needs_full_damage = false;
#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_note_present_commit (out, &tx->surface_damage);
#endif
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
      if (pwayl_roundtrip (dpyinfo) < 0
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

/* A roundtrip outside pwayl_read_socket: the events it dispatches wait
   in the queues read_socket flushes, so have the command loop read the
   connection soon.  */
int
pwayl_roundtrip (struct pwayl_display_info *dpyinfo)
{
  int result = wl_display_roundtrip (dpyinfo->display);

  if (dpyinfo->reading_socket == 0)
    pending_signals = true;
  return result;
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->surface || out->surface_role != PWAYL_SURFACE_ROLE_POPUP
      || out->configured)
    return true;

  eassert (!out->surface_mapped);
  if (!out->xdg_popup)
    {
      if (!pwayl_create_xdg_popup
	  (f, pwayl_logical_size (out, FRAME_PIXEL_WIDTH (f)),
	   pwayl_logical_size (out, FRAME_PIXEL_HEIGHT (f))))
	{
	  return false;
	}
    }

  return pwayl_commit_surface_wait_for_configure (out);
}

/* Flush Skia, blit the persistent framebuffer to a window buffer, and
   hand it to the compositor.  */
bool
pwayl_present_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_damage_region frame_damage;
  struct pwayl_present_transaction tx;

  if (!out || !out->skia.surface)
    return false;

  /* Nothing reaches the compositor on a failed connection.  */
  if (pwayl_display_failed_p (out->display_info))
    return false;

  if (!pwayl_prepare_xdg_popup_for_present (f))
    return false;

  /* Per xdg-shell, attaching a buffer before the initial configure of
     the current mapping is acked is a fatal protocol error.  An
     unmapped toplevel stays unconfigured until make-frame-visible's
     remap re-creates the role and elicits a fresh configure, so
     nothing may be presented in this state -- and nothing is lost, as
     the remap garbages the frame.  */
  if (out->surface_role != PWAYL_SURFACE_ROLE_SUBSURFACE && !out->configured)
    return false;

  if (!pwayl_current_frame_damage (f, &frame_damage))
    return true;

  pwayl_present_transaction_init (&tx, f, &frame_damage);
  if (!pwayl_present_transaction_draw_buffer (&tx))
    return false;
  pwayl_present_transaction_prepare_commit (&tx);
  pwayl_present_transaction_commit_buffer (&tx);
  pwayl_present_transaction_finish (&tx);
  return true;
}

static bool
pwayl_present_or_defer_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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

#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_note_frame_present_queued (out, &damage);
#endif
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

/* Present drawing performed inside a Wayland event listener (mouse-face
   highlight, tab/tool-bar press feedback, the rehighlight cursor
   switch).  The redisplay hooks only present redisplay's own drawing;
   listener drawing would otherwise sit in the render target until the
   next redisplay.  While buffer flipping is blocked a redisplay is in
   progress and its frame_up_to_date will present.  */
static void
pwayl_present_event_drawing (struct frame *f)
{
  struct pwayl_frame_output *out;

  if (!f || !FRAME_LIVE_P (f))
    return;

  out = FRAME_PWAYL_OUTPUT (f);
  if (!out || !out->surface_mapped || buffer_flipping_blocked_p ())
    return;

  pwayl_sync_cursor_overlay (f);
  pwayl_present_or_defer_frame (f);
}


/***********************************************************************
			   Wayland listeners
 ***********************************************************************/

static void
pwayl_xdg_wm_base_ping (void *data, struct xdg_wm_base *wm_base,
			uint32_t serial)
{
  xdg_wm_base_pong (wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
  .ping = pwayl_xdg_wm_base_ping,
};


/***********************************************************************
			  Toplevel activation
 ***********************************************************************/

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
#ifdef PWAYL_SKIA_TEST_HOOKS
      dpyinfo->activation_done_count++;
#endif

      if (dpyinfo->activation && record->frame)
	{
	  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (record->frame);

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
#ifdef PWAYL_SKIA_TEST_HOOKS
	      dpyinfo->activation_activate_count++;
#endif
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  xdg_activation_token_v1_set_app_id (record->token, EMACS_CLASS);
  xdg_activation_token_v1_commit (record->token);
#ifdef PWAYL_SKIA_TEST_HOOKS
  dpyinfo->activation_request_count++;
#endif
  pwayl_display_info_flush (dpyinfo);
}


/***********************************************************************
			     Keyboard input
 ***********************************************************************/

/* The X11 IsCursorKey, IsMiscFunctionKey, IsKeypadKey, IsFunctionKey
   and IsModifierKey ranges.  xkb keysyms share the X values.  */
#define pwayl_cursor_key_p(k) (XKB_KEY_Home <= (k) && (k) < XKB_KEY_Select)
#define pwayl_misc_function_key_p(k)			\
  (XKB_KEY_Select <= (k) && (k) <= XKB_KEY_Break)
#define pwayl_keypad_key_p(k)				\
  (XKB_KEY_KP_Space <= (k) && (k) <= XKB_KEY_KP_Equal)
#define pwayl_function_key_p(k) (XKB_KEY_F1 <= (k) && (k) <= XKB_KEY_F35)
#define pwayl_modifier_key_p(k)					\
  ((XKB_KEY_Shift_L <= (k) && (k) <= XKB_KEY_Hyper_R)		\
   || (XKB_KEY_ISO_Lock <= (k) && (k) <= XKB_KEY_ISO_Level5_Lock)	\
   || (k) == XKB_KEY_Mode_switch || (k) == XKB_KEY_Num_Lock)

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
  if (f && FRAME_PWAYL_P (f) && FRAME_DISPLAY_INFO (f) == dpyinfo
      && FRAME_PWAYL_SURFACE (f) == surface)
    return f;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *fr = XFRAME (frame);
      if (FRAME_PWAYL_P (fr) && FRAME_DISPLAY_INFO (fr) == dpyinfo
	  && FRAME_PWAYL_SURFACE (fr) == surface)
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

/* Record that OUT's surface entered (ENTERED) or left OUTPUT, and
   follow its monitor: the Skia surface depends on the monitor's pixel
   geometry and scale.  */
void
pwayl_note_entered_output (struct pwayl_frame_output *out,
			   struct wl_output *output, bool entered)
{
  struct pwayl_monitor *monitor;
  int i = 0;

  while (i < out->n_entered_outputs && out->entered_outputs[i] != output)
    i++;
  if (i < out->n_entered_outputs)
    {
      memmove (out->entered_outputs + i, out->entered_outputs + i + 1,
	       ((out->n_entered_outputs - i - 1)
		* sizeof *out->entered_outputs));
      out->n_entered_outputs--;
    }
  if (entered)
    {
      if (out->n_entered_outputs == out->entered_outputs_size)
	out->entered_outputs
	  = xpalloc (out->entered_outputs, &out->entered_outputs_size, 1, -1,
		     sizeof *out->entered_outputs);
      out->entered_outputs[out->n_entered_outputs++] = output;
    }
  monitor = pwayl_entered_monitor (out);
  if (monitor != out->monitor)
    {
      out->monitor = monitor;
      if (out->skia.render_fbo)
	pwayl_recreate_skia_surface_for_render_target (out);
    }
}

/* The monitor of the most recently entered output OUT's surface is still
   on, NULL if none of them is a known monitor.  */
struct pwayl_monitor *
pwayl_entered_monitor (struct pwayl_frame_output *out)
{
  for (int i = out->n_entered_outputs - 1; i >= 0; i--)
    {
      struct pwayl_monitor *monitor
	= pwayl_monitor_for_output (out->display_info,
				    out->entered_outputs[i]);
      if (monitor)
	return monitor;
    }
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

/* MONITOR's position and size in logical pixels.  A compositor laying
   outputs out in physical pixels reports both in physical pixels;
   without xdg-output the size known is the mode's, in the output's
   own pixels and orientation.  */
void
pwayl_monitor_logical_geometry (struct pwayl_monitor *monitor, double *x,
				double *y, double *width, double *height)
{
  double device = pwayl_monitor_device_scale (monitor);
  double per_unit = (pwayl_monitor_physical_layout_p (monitor) && device > 0
		     ? 1.0 / device : 1.0);

  *x = pwayl_monitor_x (monitor) * per_unit;
  *y = pwayl_monitor_y (monitor) * per_unit;
  if (monitor->logical_size_valid)
    {
      *width = monitor->logical_width * per_unit;
      *height = monitor->logical_height * per_unit;
    }
  else
    {
      int mode_width, mode_height;
      double s = device > 0 ? device : 1.0;

      pwayl_monitor_mode_size (monitor, &mode_width, &mode_height);
      *width = mode_width / s;
      *height = mode_height / s;
    }
}

/* MONITOR's geometry in device pixels at the display scale.  */
void
pwayl_monitor_device_geometry (struct pwayl_monitor *monitor, int *x, int *y,
			       int *width, int *height)
{
  double scale = monitor->display_info->scale;
  double lx, ly, lw, lh;

  pwayl_monitor_logical_geometry (monitor, &lx, &ly, &lw, &lh);
  *x = (int) round (lx * scale);
  *y = (int) round (ly * scale);
  *width = (int) round (lw * scale);
  *height = (int) round (lh * scale);
}

/* The display size reported while no monitor is known.  */
enum
  {
    PWAYL_FALLBACK_DISPLAY_WIDTH = 1920,
    PWAYL_FALLBACK_DISPLAY_HEIGHT = 1080
  };

/* The display's size in device pixels: the bounding box of its
   monitors, or a placeholder while none is known.  */
void
pwayl_display_pixel_size (struct pwayl_display_info *dpyinfo,
			  int *width, int *height)
{
  bool have = false;
  int min_x = 0, min_y = 0, max_x = 0, max_y = 0;

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      int x, y, w, h;

      pwayl_monitor_device_geometry (monitor, &x, &y, &w, &h);
      if (w <= 0 || h <= 0)
	continue;
      min_x = have ? min (min_x, x) : x;
      min_y = have ? min (min_y, y) : y;
      max_x = have ? max (max_x, x + w) : x + w;
      max_y = have ? max (max_y, y + h) : y + h;
      have = true;
    }

  *width = have ? max_x - min_x : PWAYL_FALLBACK_DISPLAY_WIDTH;
  *height = have ? max_y - min_y : PWAYL_FALLBACK_DISPLAY_HEIGHT;
}

static void
pwayl_xdg_output_logical_position (void *data,
				   struct zxdg_output_v1 *xdg_output,
				   int32_t x, int32_t y)
{
  struct pwayl_monitor *monitor = data;

  monitor->logical_x = x;
  monitor->logical_y = y;
  monitor->logical_position_valid = true;
  monitor->pending = true;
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
  monitor->pending = true;
}

static void
pwayl_xdg_output_done (void *data, struct zxdg_output_v1 *xdg_output)
{
  struct pwayl_monitor *monitor = data;

#ifdef PWAYL_SKIA_TEST_HOOKS
  monitor->xdg_done = true;
#endif
  monitor->pending = false;
  pwayl_update_display_scale (monitor->display_info);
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
	      struct pwayl_frame_output *out;

	      if (!FRAME_PWAYL_P (f) || !FRAME_PWAYL_OUTPUT (f)
		  || FRAME_DISPLAY_INFO (f) != dpyinfo)
		continue;
	      out = FRAME_PWAYL_OUTPUT (f);
	      pwayl_note_entered_output (out, monitor->output, false);
	    }
	  pwayl_destroy_monitor (monitor);
	  pwayl_update_display_scale (dpyinfo);
	  return;
	}
      link = &monitor->next;
    }
}

static void
pwayl_output_geometry (void *data, struct wl_output *output, int32_t x,
		       int32_t y, int32_t physical_width,
		       int32_t physical_height, int32_t subpixel,
		       const char *make, const char *model,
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
  monitor->pending = true;
  pwayl_monitor_set_string (&monitor->make, make);
  pwayl_monitor_set_string (&monitor->model, model);
  if (pixel_geometry_changed)
    {
      Lisp_Object tail, frame;

      FOR_EACH_FRAME (tail, frame)
	{
	  struct frame *f = XFRAME (frame);
	  struct pwayl_frame_output *out;

	  if (!FRAME_PWAYL_P (f) || !FRAME_LIVE_P (f)
	      || FRAME_DISPLAY_INFO (f) != monitor->display_info)
	    continue;

	  out = FRAME_PWAYL_OUTPUT (f);
	  if (out && out->monitor == monitor && out->skia.render_fbo)
	    pwayl_recreate_skia_surface_for_render_target (out);
	}
    }
}

static void
pwayl_output_mode (void *data, struct wl_output *output, uint32_t flags,
		   int32_t width, int32_t height, int32_t refresh)
{
  struct pwayl_monitor *monitor = data;

  if (!(flags & WL_OUTPUT_MODE_CURRENT))
    return;

  monitor->width = width;
  monitor->height = height;
  monitor->refresh = refresh;
  monitor->pending = true;
}

static void
pwayl_output_done (void *data, struct wl_output *output)
{
  struct pwayl_monitor *monitor = data;

  monitor->done = true;
  monitor->pending = false;
  pwayl_update_display_scale (monitor->display_info);
}

static void
pwayl_output_scale (void *data, struct wl_output *output, int32_t factor)
{
  struct pwayl_monitor *monitor = data;

  monitor->scale = max (factor, 1);
  monitor->pending = true;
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
    .mode = pwayl_output_mode,
    .done = pwayl_output_done,
    .scale = pwayl_output_scale,
    .name = pwayl_output_name,
    .description = pwayl_output_description,
  };

/* Return the modifier bits KEYSYM, an x-*-keysym variable's value,
   substitutes for MODIFIER.  */
static int
pwayl_modifier (Lisp_Object keysym, int modifier)
{
  Lisp_Object value = Fget (keysym, Qmodifier_value);

  return FIXNUMP (value) ? XFIXNUM (value) & INT_MAX : modifier;
}

/* Translate the active xkb modifier state to Emacs modifier bits, as
   x_find_modifier_meanings and x_x_to_emacs_modifiers do.  */
static int
pwayl_keyboard_modifiers (struct pwayl_display_info *dpyinfo)
{
  struct xkb_state *st = dpyinfo->xkb_state;

  if (!st)
    return 0;

  struct xkb_keymap *keymap = xkb_state_get_keymap (st);
  xkb_mod_mask_t state
    = xkb_state_serialize_mods (st, XKB_STATE_MODS_EFFECTIVE);
  xkb_mod_mask_t shift = xkb_keymap_mod_get_mask (keymap, XKB_MOD_NAME_SHIFT);
  xkb_mod_mask_t ctrl = xkb_keymap_mod_get_mask (keymap, XKB_MOD_NAME_CTRL);
  xkb_mod_mask_t mod1 = xkb_keymap_mod_get_mask (keymap, XKB_MOD_NAME_MOD1);
  xkb_mod_mask_t mod4 = xkb_keymap_mod_get_mask (keymap, XKB_MOD_NAME_MOD4);
  xkb_mod_mask_t meta = xkb_keymap_mod_get_mask (keymap, XKB_VMOD_NAME_META);
  xkb_mod_mask_t alt = xkb_keymap_mod_get_mask (keymap, XKB_VMOD_NAME_ALT);
  xkb_mod_mask_t super = xkb_keymap_mod_get_mask (keymap, XKB_VMOD_NAME_SUPER);
  xkb_mod_mask_t hyper = xkb_keymap_mod_get_mask (keymap, XKB_VMOD_NAME_HYPER);

  /* Alt keys stand in for missing meta keys, and Mod1 and Mod4 for
     virtual modifiers the keymap lacks.  */
  if (!meta)
    meta = alt ? alt : mod1;
  if (!super)
    super = mod4;
  alt &= ~meta;
  hyper &= ~super;

  return ((state & shift ? shift_modifier : 0)
	  | (state & ctrl ? pwayl_modifier (Vx_ctrl_keysym, ctrl_modifier) : 0)
	  | (state & meta ? pwayl_modifier (Vx_meta_keysym, meta_modifier) : 0)
	  | (state & alt ? pwayl_modifier (Vx_alt_keysym, alt_modifier) : 0)
	  | (state & super
	     ? pwayl_modifier (Vx_super_keysym, super_modifier) : 0)
	  | (state & hyper
	     ? pwayl_modifier (Vx_hyper_keysym, hyper_modifier) : 0));
}

/* Stop synthesizing repeats for the currently held key.  */
static void
pwayl_disarm_repeat (struct pwayl_display_info *dpyinfo)
{
  dpyinfo->repeat_key = 0;
  if (dpyinfo->repeat_sync)
    {
      wl_callback_destroy (dpyinfo->repeat_sync);
      dpyinfo->repeat_sync = NULL;
    }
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

  /* A roundtrip still pending for the previous key must not repeat this
     one.  */
  pwayl_disarm_repeat (dpyinfo);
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
   whenever no compositor IME is active.  A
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

  /* A NULL xkb_context would crash in xkb_keymap_new_from_string.  */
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

struct frame *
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

/* Unconditionally drop keyboard focus state: forget repeat, compose and
   held modifiers, send FOCUS_OUT for the focused frame, and defocus the
   text input.  Used by wl_keyboard.leave, keyboard capability loss, and
   seat teardown.  No surface comparison is done because the compositor
   is authoritative when it says keyboard focus is gone, and
   no-accept-focus redirection can make a stored focus disagree with the
   leave's surface argument.  */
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

      /* Clear any displayed help echo.  */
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
  if (f && FRAME_PWAYL_OUTPUT (f))
    FRAME_PWAYL_OUTPUT (f)->minimize_requested = false;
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

  if (keysym == XKB_KEY_NoSymbol || pwayl_modifier_key_p (keysym))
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
  else if ((keysym >= XKB_KEY_BackSpace && keysym <= XKB_KEY_Escape)
	   || keysym == XKB_KEY_Delete
	   || pwayl_cursor_key_p (keysym)
	   || pwayl_misc_function_key_p (keysym)
	   || pwayl_keypad_key_p (keysym)
	   || pwayl_function_key_p (keysym)
	   /* Dead keysyms not consumed by compose become bindable
	      <dead-acute> etc. function keys (iso_lispy_function_keys).  */
	   || (keysym >= XKB_KEY_dead_grave
	       && keysym <= XKB_KEY_dead_longsolidusoverlay)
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
      else if (keysym != XKB_KEY_VoidSymbol)
	{
	  /* No character: a function key, as under X (ISO_Left_Tab,
	     Henkan, Hangul ...).  */
	  inev.ie.kind = NON_ASCII_KEYSTROKE_EVENT;
	  inev.ie.code = keysym;
	}
    }

  if (inev.ie.kind != NO_EVENT)
    {
      pwayl_evq_enqueue (&inev);
      return true;
    }
  return false;
}

/* The compositor answered the roundtrip of a due repeat: the key is still
   held, since a release it sent earlier would have disarmed the repeat and
   destroyed this callback.  */
static void
pwayl_repeat_sync_done (void *data, struct wl_callback *callback,
			uint32_t callback_data)
{
  struct pwayl_display_info *dpyinfo = data;

  (void) callback_data;
  wl_callback_destroy (callback);
  dpyinfo->repeat_sync = NULL;

  /* Advance the synthesized timestamp by the repeat interval per event
     so repeats do not all carry the original press time.  LAST_USER_TIME
     is left alone: repeats are not fresh user interaction.  */
  dpyinfo->repeat_time += (dpyinfo->repeat_rate > 0
			   ? max (1, 1000 / dpyinfo->repeat_rate) : 1);
  pwayl_send_key_event (dpyinfo, dpyinfo->kbd_focus, dpyinfo->repeat_key,
			dpyinfo->repeat_time);
}

static const struct wl_callback_listener pwayl_repeat_sync_listener =
  {
    .done = pwayl_repeat_sync_done,
  };

/* Drain the auto-repeat timerfd and, when it expired, ask the compositor
   for a roundtrip whose answer sends one repeat.  Expirations that pass
   while Emacs is busy or the compositor is slow are not caught up, so the
   key never keeps repeating after its release, and a release still on its
   way from the compositor lands before the answer.  Called from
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

  if (!dpyinfo->kbd_focus)
    {
      pwayl_disarm_repeat (dpyinfo);
      return;
    }

  if (!dpyinfo->repeat_sync)
    {
      dpyinfo->repeat_sync = wl_display_sync (dpyinfo->display);
      wl_callback_add_listener (dpyinfo->repeat_sync,
				&pwayl_repeat_sync_listener, dpyinfo);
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


/***********************************************************************
			     Pointer input
 ***********************************************************************/

/* (Re)load the cursor theme at cursor_theme_size * SCALE device pixels:
   XCURSOR_SIZE is a logical size, and the theme is reloaded per integer
   output scale.  Cached wl_cursor lookups are invalidated via the
   generation counter; the previous theme's buffer is immediately
   replaced on the cursor surface by the caller.  On load failure the
   previous theme is kept.  */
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

/* The cursor size in logical pixels when $XCURSOR_SIZE is unset.  */
enum { PWAYL_DEFAULT_CURSOR_SIZE = 24 };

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
  dpyinfo->cursor_theme_size = PWAYL_DEFAULT_CURSOR_SIZE;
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("sb_h_double_arrow",
					     "ew-resize", "col-resize"));
  out->vertical_drag_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("sb_v_double_arrow",
					     "ns-resize", "row-resize"));
  out->left_edge_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("left_side", "w-resize",
					     "ew-resize"));
  out->right_edge_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("right_side", "e-resize",
					     "ew-resize"));
  out->top_edge_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("top_side", "n-resize",
					     "ns-resize"));
  out->bottom_edge_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("bottom_side", "s-resize",
					     "ns-resize"));
  out->top_left_corner_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("top_left_corner",
					     "nw-resize", "nwse-resize"));
  out->top_right_corner_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("top_right_corner",
					     "ne-resize", "nesw-resize"));
  out->bottom_right_corner_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("bottom_right_corner",
					     "se-resize", "nwse-resize"));
  out->bottom_left_corner_cursor
    = pwayl_make_cursor (dpyinfo,
			 PWAYL_CURSOR_NAMES ("bottom_left_corner",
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
pwayl_cursor_image (struct pwayl_display_info *dpyinfo, Emacs_Cursor cursor)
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
   focus's output scale, or of the display's while that output is
   unknown (wl_surface.set_buffer_scale only takes integers, and is a
   v3 request).  */
static int
pwayl_cursor_scale (struct pwayl_display_info *dpyinfo)
{
  /* During a drag no surface has pointer focus; the frame the drag
     started on is still the pointer's output.  */
  struct frame *f = (dpyinfo->pointer_focus ? dpyinfo->pointer_focus
		     : dpyinfo->last_mouse_frame);
  double scale = dpyinfo->scale;

  if (dpyinfo->cursor_surface
      && (wl_surface_get_version (dpyinfo->cursor_surface)
	  < WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION))
    return 1;
  if (f && FRAME_LIVE_P (f) && FRAME_PWAYL_OUTPUT (f)
      && FRAME_PWAYL_OUTPUT (f)->monitor)
    {
      double monitor_scale
	= pwayl_monitor_device_scale (FRAME_PWAYL_OUTPUT (f)->monitor);

      if (monitor_scale > 0.0)
	scale = monitor_scale;
    }
  if (!(scale > 1.0))
    return 1;
  return min ((int) ceil (scale), 8);
}

/* Point the pointer at CURSOR.  SERIAL must be the most recent
   wl_pointer.enter serial, or the request is silently ignored.
   Re-sends of the cursor already applied for SERIAL are skipped;
   wl_pointer.enter invalidates that state, as the compositor forgets
   the cursor across focus changes.  Only the first image of an
   animated cursor is shown.  */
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

  struct wl_cursor *wl_cursor = pwayl_cursor_image (dpyinfo, cursor);
  if (!wl_cursor || !dpyinfo->cursor_surface)
    return;

  struct wl_cursor_image *image = wl_cursor->images[0];
  struct wl_buffer *buffer = wl_cursor_image_get_buffer (image);
  if (!buffer)
    return;

  /* The buffer dimensions must be divisible by the buffer scale (the
     theme may not ship size * scale images); degrade to the largest
     scale that divides them.  */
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
   was on at the last sighting or changed frames.  remember_mouse_glyph
   degrades the rect to 1x1 under mouse-fine-grained-tracking, so
   per-pixel tracking still reports every position.  */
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
      note_mouse_highlight (f, dpyinfo->pointer_x, dpyinfo->pointer_y);
      /* Remember which glyph we're now on.  */
      remember_mouse_glyph (f, dpyinfo->pointer_x, dpyinfo->pointer_y, r);
      dpyinfo->last_mouse_glyph_frame = f;
    }
  else
    /* The glyph-rect gate skipped note_mouse_highlight, so the help
       text cannot have changed.  */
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
  dpyinfo->pointer_x = pwayl_frame_coord_from_fixed (f, sx);
  dpyinfo->pointer_y = pwayl_frame_coord_from_fixed (f, sy);
  /* The compositor resets the cursor on enter, so whatever was applied
     before no longer shows.  */
  dpyinfo->applied_cursor_valid = false;
  pwayl_set_cursor (dpyinfo, f && FRAME_PWAYL_OUTPUT (f)
		    ? FRAME_PWAYL_OUTPUT (f)->current_cursor : NULL, serial);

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
     left.  */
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

  dpyinfo->pointer_x = pwayl_frame_coord_from_fixed (f, sx);
  dpyinfo->pointer_y = pwayl_frame_coord_from_fixed (f, sy);
  dpyinfo->pointer_time = time;
  dpyinfo->last_user_time = time;
  dpyinfo->last_mouse_movement_time = time;

  if (!f)
    return;

  if (dpyinfo->dnd_source)
    return;

  /* Maybe generate a SELECT_WINDOW_EVENT for `mouse-autoselect-window'
     (with `focus-follows-mouse' non-nil also across frames).  */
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
     GDK and X deliver for the same physical buttons.  */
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

  /* Route clicks on the internal tab bar and tool bar:
     handle_*_bar_click draws the pressed item and generates the
     TAB_BAR/TOOL_BAR event on release; the plain click must then be
     suppressed, or keyboard.c reports an undefined key.  */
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
pwayl_pointer_axis (void *data, struct wl_pointer *pointer, uint32_t time,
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
    dpyinfo->scroll_steps_y += PWAYL_WHEEL_UNITS * discrete;
  else
    dpyinfo->scroll_steps_x += PWAYL_WHEEL_UNITS * discrete;

  if (pwayl_pointer_lacks_frame_event (pointer))
    pwayl_pointer_frame (data, pointer);
}

static void
pwayl_pointer_axis_value120 (void *data, struct wl_pointer *pointer,
			     uint32_t axis, int32_t value120)
{
  struct pwayl_display_info *dpyinfo = data;

  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    dpyinfo->scroll_steps_y += value120;
  else
    dpyinfo->scroll_steps_x += value120;
}

static void
pwayl_pointer_axis_source (void *data, struct wl_pointer *pointer,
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
    return (dpyinfo->scroll_steps_x == 0
	    && dpyinfo->scroll_steps_y == 0);

  return (dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_FINGER
	  || dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_CONTINUOUS);
}

static bool
pwayl_scroll_wheel_p (struct pwayl_display_info *dpyinfo)
{
  if (dpyinfo->scroll_axis_source_valid)
    return (dpyinfo->scroll_axis_source == WL_POINTER_AXIS_SOURCE_WHEEL
	    || (dpyinfo->scroll_axis_source
		== WL_POINTER_AXIS_SOURCE_WHEEL_TILT));

  return (dpyinfo->scroll_steps_x != 0
	  || dpyinfo->scroll_steps_y != 0);
}

static int
pwayl_scroll_wheel_step (int view_width_or_height)
{
  return max (1, (int) lround (pow (view_width_or_height, 2.0 / 3.0)));
}

/* Return how many wheel steps of STEP device pixels, or for a precise
   source how many lines of UNIT device pixels, one axis of a pointer
   frame scrolls, and set *PIXELS to that distance.  Carry the
   remainder in *STEPS_REM or *LINES_REM.  If
   `mwheel-coalesce-scroll-events' is nil, return only the direction.
   DISTANCE is ignored for a wheel.  */
static int
pwayl_scroll_axis (bool wheel, bool precise, int32_t steps, double distance,
		   int step, int unit, int32_t *steps_rem,
		   double *lines_rem, double *pixels)
{
  int count;

  if (wheel)
    {
      if (!mwheel_coalesce_scroll_events)
	{
	  *pixels = (double) steps * step / PWAYL_WHEEL_UNITS;
	  return (steps > 0) - (steps < 0);
	}

      *steps_rem += steps;
      count = *steps_rem / PWAYL_WHEEL_UNITS;
      *steps_rem %= PWAYL_WHEEL_UNITS;
      *pixels = (double) count * step;
      return count;
    }

  if (precise && mwheel_coalesce_scroll_events)
    {
      *lines_rem += distance;
      count = (int) (*lines_rem / unit);
      *lines_rem -= (double) count * unit;
      *pixels = (double) count * unit;
      return count;
    }

  *pixels = precise ? distance : 0;
  return (distance > 0) - (distance < 0);
}

/* Set *VX and *VY to what the pointer frame accumulated in DPYINFO
   scrolls, as pwayl_scroll_axis counts it, and return the argument of
   its wheel events.  FACTOR converts an axis distance to device
   pixels; STEP and UNIT hold the horizontal and the vertical STEP and
   UNIT of pwayl_scroll_axis.  */
static Lisp_Object
pwayl_scroll_pointer_frame (struct pwayl_display_info *dpyinfo,
			    double factor, const int step[2],
			    const int unit[2], int *vx, int *vy)
{
  bool wheel = pwayl_scroll_wheel_p (dpyinfo);
  bool precise = pwayl_scroll_precise_p (dpyinfo);
  double dx, dy;

  *vx = pwayl_scroll_axis (wheel, precise, dpyinfo->scroll_steps_x,
			   wl_fixed_to_double (dpyinfo->scroll_smooth_x)
			   * factor,
			   step[0], unit[0], &dpyinfo->scroll_steps_rem_x,
			   &dpyinfo->scroll_lines_rem_x, &dx);
  *vy = pwayl_scroll_axis (wheel, precise, dpyinfo->scroll_steps_y,
			   wl_fixed_to_double (dpyinfo->scroll_smooth_y)
			   * factor,
			   step[1], unit[1], &dpyinfo->scroll_steps_rem_y,
			   &dpyinfo->scroll_lines_rem_y, &dy);

  if (!wheel && !precise)
    return Qnil;

  return list3 ((mwheel_coalesce_scroll_events
		 ? make_fixnum (max (eabs (*vx), eabs (*vy))) : Qnil),
		make_float (-dx), make_float (-dy));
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
      dpyinfo->scroll_steps_x = dpyinfo->scroll_steps_y = 0;
      dpyinfo->scroll_smooth_x = dpyinfo->scroll_smooth_y = 0;
      dpyinfo->scroll_stop = false;
      return;
    }

  if (f)
    {
      bool has_smooth = (dpyinfo->scroll_smooth_x != 0
			 || dpyinfo->scroll_smooth_y != 0);
      int step[] = { pwayl_scroll_wheel_step (FRAME_PIXEL_WIDTH (f)),
		     pwayl_scroll_wheel_step (FRAME_PIXEL_HEIGHT (f)) };
      int unit[] = { FRAME_COLUMN_WIDTH (f), FRAME_LINE_HEIGHT (f) };
      double factor
	= (PWAYL_PRECISE_SCROLL_FACTOR
	   * pwayl_frame_output_scale (FRAME_PWAYL_OUTPUT (f)));
      int vx, vy;
      Lisp_Object arg = pwayl_scroll_pointer_frame (dpyinfo, factor, step,
						    unit, &vx, &vy);

      if (has_smooth && pwayl_scroll_precise_p (dpyinfo))
	dpyinfo->scroll_touch_active = true;

      if (vy != 0)
	pwayl_enqueue_wheel (dpyinfo, f, WHEEL_EVENT, vy, arg);
      if (vx != 0)
	pwayl_enqueue_wheel (dpyinfo, f, HORIZ_WHEEL_EVENT, vx, arg);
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

  /* A scroll that stopped leaves nothing for the next one.  */
  if (dpyinfo->scroll_stop)
    dpyinfo->scroll_lines_rem_x = dpyinfo->scroll_lines_rem_y = 0;

  dpyinfo->scroll_steps_x = dpyinfo->scroll_steps_y = 0;
  dpyinfo->scroll_smooth_x = dpyinfo->scroll_smooth_y = 0;
  dpyinfo->scroll_axis_source_valid = false;
  dpyinfo->scroll_stop = false;
}

static const struct wl_pointer_listener wl_pointer_listener = {
  .enter = pwayl_pointer_enter,
  .leave = pwayl_pointer_leave,
  .motion = pwayl_pointer_motion,
  .button = pwayl_pointer_button,
  .axis = pwayl_pointer_axis,
  .frame = pwayl_pointer_frame,
  .axis_source = pwayl_pointer_axis_source,
  .axis_stop = pwayl_pointer_axis_stop,
  .axis_discrete = pwayl_pointer_axis_discrete,
  .axis_value120 = pwayl_pointer_axis_value120,
};

/* Touch screen input.  Each wl_touch sequence is reported to Lisp as
   TOUCHSCREEN_BEGIN_EVENT, TOUCHSCREEN_UPDATE_EVENT and
   TOUCHSCREEN_END_EVENT, as pgtkterm.c does for GTK touch events, and
   touch-screen.el turns them into clicks, scrolling and gestures.  A
   sequence that begins on the tool bar presses its item instead.  */

static struct pwayl_touch_point *
pwayl_find_touch_point (struct pwayl_display_info *dpyinfo, int32_t id)
{
  struct pwayl_touch_point *point;

  for (point = dpyinfo->touchpoints; point; point = point->next)
    if (point->id == id)
      return point;

  return NULL;
}

/* Remove the touch sequence ID from DPYINFO and return it, or NULL if
   there is none.  The caller frees it.  */
static struct pwayl_touch_point *
pwayl_unlink_touch_point (struct pwayl_display_info *dpyinfo, int32_t id)
{
  struct pwayl_touch_point **next, *point;

  for (next = &dpyinfo->touchpoints; (point = *next); next = &point->next)
    if (point->id == id)
      {
	*next = point->next;
	return point;
      }

  return NULL;
}

/* Forget the touch sequences on F, or all of them if F is NULL, as
   their frame or the seat goes away.  */
static void
pwayl_unlink_touch_points (struct pwayl_display_info *dpyinfo,
			   struct frame *f)
{
  struct pwayl_touch_point **next, *point;

  for (next = &dpyinfo->touchpoints; (point = *next);)
    if (!f || point->frame == f)
      {
	*next = point->next;
	xfree (point);
      }
    else
      next = &point->next;
}

/* End the touch sequence POINT at TIME; CANCEL means the compositor
   took the sequence over.  A sequence on the tool bar releases the
   item it pressed, others are reported to Lisp.  */
static void
pwayl_end_touch_point (struct pwayl_touch_point *point, uint32_t time,
		       bool cancel)
{
  struct frame *f = point->frame;
  union buffered_input_event inev;

  if (point->tool_bar_p)
    {
      if (!cancel && f->last_tool_bar_item != -1)
	handle_tool_bar_click (f, point->x, point->y, false, 0);
      f->last_tool_bar_item = -1;
      note_mouse_highlight (f, -1, -1);
      pwayl_present_event_drawing (f);
      return;
    }

  EVENT_INIT (inev.ie);
  inev.ie.kind = TOUCHSCREEN_END_EVENT;
  inev.ie.timestamp = time;
  inev.ie.modifiers = cancel;
  XSETFRAME (inev.ie.frame_or_window, f);
  XSETINT (inev.ie.x, point->x);
  XSETINT (inev.ie.y, point->y);
  XSETINT (inev.ie.arg, point->local_detail);
  pwayl_evq_enqueue (&inev);
}

static void
pwayl_touch_down (void *data, struct wl_touch *touch, uint32_t serial,
		  uint32_t time, struct wl_surface *surface, int32_t id,
		  wl_fixed_t x, wl_fixed_t y)
{
  struct pwayl_display_info *dpyinfo = data;
  struct frame *f = pwayl_surface_to_frame (dpyinfo, surface);
  struct pwayl_touch_point *point;
  union buffered_input_event inev;
  static EMACS_INT local_detail;

  dpyinfo->last_user_time = time;
  dpyinfo->last_serial = serial;
  /* A touch down starts an implicit grab, as a button press does.  */
  dpyinfo->last_implicit_grab_serial = serial;

  if (!f || dpyinfo->dnd_source || pwayl_find_touch_point (dpyinfo, id))
    return;

  if (FIXNUM_OVERFLOW_P (local_detail))
    local_detail = 0;

  point = xmalloc (sizeof *point);
  point->next = dpyinfo->touchpoints;
  point->id = id;
  point->local_detail = local_detail++;
  point->x = pwayl_frame_coord_from_fixed (f, x);
  point->y = pwayl_frame_coord_from_fixed (f, y);
  point->frame = f;
  point->tool_bar_p
    = (WINDOWP (f->tool_bar_window)
       && WINDOW_TOTAL_LINES (XWINDOW (f->tool_bar_window))
       && EQ (window_from_coordinates (f, point->x, point->y, 0,
				       true, true, true),
	      f->tool_bar_window));
  dpyinfo->touchpoints = point;

  if (point->tool_bar_p)
    {
      if (!NILP (Vmouse_highlight))
	{
	  f->pointer_invisible = false;
	  note_mouse_highlight (f, point->x, point->y);
	  memset (&dpyinfo->last_mouse_glyph, 0,
		  sizeof dpyinfo->last_mouse_glyph);
	  dpyinfo->last_mouse_glyph_frame = f;
	}
      handle_tool_bar_click (f, point->x, point->y, true, 0);
      pwayl_present_event_drawing (f);
      return;
    }

  EVENT_INIT (inev.ie);
  inev.ie.kind = TOUCHSCREEN_BEGIN_EVENT;
  inev.ie.timestamp = time;
  XSETFRAME (inev.ie.frame_or_window, f);
  XSETINT (inev.ie.x, point->x);
  XSETINT (inev.ie.y, point->y);
  XSETINT (inev.ie.arg, point->local_detail);
  pwayl_evq_enqueue (&inev);
}

static void
pwayl_touch_up (void *data, struct wl_touch *touch, uint32_t serial,
		uint32_t time, int32_t id)
{
  struct pwayl_display_info *dpyinfo = data;
  struct pwayl_touch_point *point = pwayl_unlink_touch_point (dpyinfo, id);

  dpyinfo->last_user_time = time;
  if (!point)
    return;

  pwayl_end_touch_point (point, time, false);
  xfree (point);
}

static void
pwayl_touch_motion (void *data, struct wl_touch *touch, uint32_t time,
		    int32_t id, wl_fixed_t x, wl_fixed_t y)
{
  struct pwayl_display_info *dpyinfo = data;
  struct pwayl_touch_point *point = pwayl_find_touch_point (dpyinfo, id);
  union buffered_input_event inev;
  Lisp_Object arg = Qnil;
  int nx, ny;

  dpyinfo->last_user_time = time;
  if (!point || point->tool_bar_p)
    return;

  nx = pwayl_frame_coord_from_fixed (point->frame, x);
  ny = pwayl_frame_coord_from_fixed (point->frame, y);
  if (nx == point->x && ny == point->y)
    return;
  point->x = nx;
  point->y = ny;

  /* An update lists every sequence on the frame, as in pgtkterm.c.  */
  for (struct pwayl_touch_point *p = dpyinfo->touchpoints; p; p = p->next)
    if (p->frame == point->frame && !p->tool_bar_p)
      arg = Fcons (list3i (p->x, p->y, p->local_detail), arg);

  EVENT_INIT (inev.ie);
  inev.ie.kind = TOUCHSCREEN_UPDATE_EVENT;
  inev.ie.timestamp = time;
  XSETFRAME (inev.ie.frame_or_window, point->frame);
  inev.ie.arg = arg;
  pwayl_evq_enqueue (&inev);
}

static void
pwayl_touch_frame (void *data, struct wl_touch *touch)
{
}

static void
pwayl_touch_cancel (void *data, struct wl_touch *touch)
{
  struct pwayl_display_info *dpyinfo = data;
  struct pwayl_touch_point *point;

  while ((point = dpyinfo->touchpoints))
    {
      dpyinfo->touchpoints = point->next;
      pwayl_end_touch_point (point, dpyinfo->last_user_time, true);
      xfree (point);
    }
}

static void
pwayl_touch_shape (void *data, struct wl_touch *touch, int32_t id,
		   wl_fixed_t major, wl_fixed_t minor)
{
}

static void
pwayl_touch_orientation (void *data, struct wl_touch *touch, int32_t id,
			 wl_fixed_t orientation)
{
}

static const struct wl_touch_listener wl_touch_listener = {
  .down = pwayl_touch_down,
  .up = pwayl_touch_up,
  .motion = pwayl_touch_motion,
  .frame = pwayl_touch_frame,
  .cancel = pwayl_touch_cancel,
  .shape = pwayl_touch_shape,
  .orientation = pwayl_touch_orientation,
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

/* Drop the wl_touch and the sequences it left in progress.  */
static void
pwayl_release_touch_device (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->touch)
    return;

  pwayl_unlink_touch_points (dpyinfo, NULL);
  if (wl_touch_get_version (dpyinfo->touch) >= WL_TOUCH_RELEASE_SINCE_VERSION)
    wl_touch_release (dpyinfo->touch);
  else
    wl_touch_destroy (dpyinfo->touch);
  dpyinfo->touch = NULL;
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

  if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !dpyinfo->touch)
    {
      dpyinfo->touch = wl_seat_get_touch (seat);
      wl_touch_add_listener (dpyinfo->touch, &wl_touch_listener, dpyinfo);
    }
  else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && dpyinfo->touch)
    pwayl_release_touch_device (dpyinfo);
}

static void
pwayl_seat_handle_name (void *data, struct wl_seat *seat, const char *name)
{
}

static const struct wl_seat_listener wl_seat_listener = {
  .capabilities = pwayl_seat_handle_capabilities,
  .name = pwayl_seat_handle_name,
};

bool
pwayl_text_input_focus_owned_by (struct pwayl_display_info *dpyinfo,
				 struct frame *surface_frame,
				 struct frame *focus)
{
  return (surface_frame && surface_frame == dpyinfo->text_input_focus_surface
	  && focus && focus == dpyinfo->text_input_focus);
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
  pwayl_release_touch_device (dpyinfo);
  /* Serials from the dead seat must not be passed to grab-serial
     consumers (start_drag, xdg_popup.grab) after a re-bind.  */
  dpyinfo->last_mouse_button_serial = 0;
  dpyinfo->last_implicit_grab_serial = 0;

  pwayl_text_input_release (dpyinfo);

  pwayl_selection_release_seat_devices (dpyinfo);

  if (wl_seat_get_version (dpyinfo->seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
    wl_seat_release (dpyinfo->seat);
  else
    wl_seat_destroy (dpyinfo->seat);
  dpyinfo->seat = NULL;
  dpyinfo->seat_registry_name = 0;
}

static void
pwayl_registry_global (void *data, struct wl_registry *registry, uint32_t name,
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
      /* Cap at 6, the highest version whose events we listen for: v3
	 adds xdg_popup.reposition, v4/v5 configure_bounds/wm_capabilities
	 and v6 the suspended toplevel state.  */
      dpyinfo->wm_base
	= wl_registry_bind (registry, name, &xdg_wm_base_interface,
			    version < 6 ? version : 6);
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
				version < 8 ? version : 8);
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
#ifdef PWAYL_SKIA_TEST_HOOKS
  else if (!strcmp (interface, wp_presentation_interface.name))
    {
      dpyinfo->presentation
	= wl_registry_bind (registry, name, &wp_presentation_interface,
			    version < 2 ? version : 2);
      wp_presentation_add_listener (dpyinfo->presentation,
				    &pwayl_presentation_listener, dpyinfo);
    }
#endif
  else if (!strcmp (interface, xdg_activation_v1_interface.name))
    dpyinfo->activation
      = wl_registry_bind (registry, name, &xdg_activation_v1_interface, 1);
  else if (!strcmp (interface,
		    ext_background_effect_manager_v1_interface.name))
    dpyinfo->background_effect_manager
      = wl_registry_bind (registry, name,
			  &ext_background_effect_manager_v1_interface, 1);
  /* Version 4 names the device to allocate window buffers on.  */
  else if (!strcmp (interface, zwp_linux_dmabuf_v1_interface.name)
	   && version >= 4)
    dpyinfo->linux_dmabuf
      = wl_registry_bind (registry, name, &zwp_linux_dmabuf_v1_interface, 4);
}

static void
pwayl_registry_global_remove (void *data, struct wl_registry *registry,
			      uint32_t name)
{
  struct pwayl_display_info *dpyinfo = data;

  if (dpyinfo->seat && name == dpyinfo->seat_registry_name)
    pwayl_release_seat (dpyinfo);

  pwayl_forget_monitor (dpyinfo, name);
}

static const struct wl_registry_listener registry_listener = {
  .global = pwayl_registry_global,
  .global_remove = pwayl_registry_global_remove,
};


/***********************************************************************
			       Event loop
 ***********************************************************************/

/* read_socket_hook: pump pending Wayland events.  The connection fd is
   registered as a keyboard wait descriptor, so Emacs wakes us when the
   compositor sends events; here we dispatch them.  */
static int
pwayl_read_socket (struct terminal *terminal, struct input_event *hold_quit)
{
  struct pwayl_display_info *dpyinfo = terminal->display_info.pwayl;
  struct wl_display *display = dpyinfo->display;
  int count = 0;
  bool display_failed = false;

  if (!display)
    return 0;

  block_input ();
  dpyinfo->reading_socket++;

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

  /* Then read new events from the connection and dispatch them.  Emacs
     calls this hook when our fd is readable but also speculatively, so
     the read must not block.  */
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

  /* Ask for any due key repeat before the flush sends the request (the
     timerfd is also a keyboard wait descriptor, so a repeat tick wakes us
     here too).  */
  if (!display_failed)
    pwayl_check_key_repeat (dpyinfo);

  if (!pwayl_display_info_flush (dpyinfo))
    display_failed = true;

 out:
  dpyinfo->reading_socket--;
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

	      if (FRAME_PWAYL_P (f) && FRAME_LIVE_P (f)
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


/***********************************************************************
			     Terminal hooks
 ***********************************************************************/

void
pwayl_clear_frame (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->skia.canvas)
    return;

  mark_window_cursors_off (XWINDOW (FRAME_ROOT_WINDOW (f)));

  block_input ();
  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    {
      unblock_input ();
      return;
    }

  /* Clear the whole surface to the frame background.  */
  unsigned long bg = FRAME_BACKGROUND_PIXEL (f);
  uint8_t alpha = out->render_has_alpha
    ? (uint8_t) (f->alpha_background * 255.0) : 255;
  skia_canvas_clear (canvas,
		     SKIA_COLOR (alpha,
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return;

  pwayl_present_or_defer_frame (f);
  pwayl_display_info_flush (out->display_info);
}

/* End the flash of the visible bell.  Redisplay may have drawn over
   it, so repaint the frame from the glyph matrices.  */
static void
pwayl_recover_from_visible_bell (struct atimer *timer)
{
  struct frame *f = timer->client_data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return;

  out->visible_bell_timer = NULL;
  SET_FRAME_GARBAGED (f);
}

static void
pwayl_ring_bell (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  skia_canvas_t *canvas;
  skia_paint_t *paint;
  int height, flash_height, flash_left, flash_right, width;
  struct timespec delay;

  /* A second flash would undo one that is still showing.  */
  if (!visible_bell || !out || out->visible_bell_timer)
    return;

  block_input ();
  if (!pwayl_skia_make_current (f))
    {
      unblock_input ();
      return;
    }

  canvas = out->skia.canvas;
  paint = out->skia.paint;

  skia_paint_set_image_shader (paint, NULL);
  skia_paint_set_dash (paint, NULL, 0, 0.0f);
  skia_paint_set_color (paint, SKIA_COLOR_RGB (255, 255, 255));
  skia_paint_set_blend_mode (paint, SKIA_BLEND_DIFFERENCE);
  skia_paint_set_stroke (paint, false);

  height = FRAME_PIXEL_HEIGHT (f);
  flash_height = FRAME_LINE_HEIGHT (f);
  flash_left = FRAME_INTERNAL_BORDER_WIDTH (f);
  flash_right = FRAME_PIXEL_WIDTH (f) - FRAME_INTERNAL_BORDER_WIDTH (f);
  width = flash_right - flash_left;

  if (height > 3 * FRAME_LINE_HEIGHT (f))
    {
      skia_rect_t rect1
	= { flash_left,
	    FRAME_INTERNAL_BORDER_WIDTH (f) + FRAME_TOP_MARGIN_HEIGHT (f),
	    flash_left + width,
	    (FRAME_INTERNAL_BORDER_WIDTH (f) + FRAME_TOP_MARGIN_HEIGHT (f)
	     + flash_height) };
      skia_rect_t rect2
	= { flash_left,
	    height - flash_height - FRAME_INTERNAL_BORDER_WIDTH (f)
	      - FRAME_BOTTOM_MARGIN_HEIGHT (f),
	    flash_left + width,
	    height - FRAME_INTERNAL_BORDER_WIDTH (f)
	      - FRAME_BOTTOM_MARGIN_HEIGHT (f) };

      skia_canvas_draw_rect (canvas, &rect1, paint);
      skia_canvas_draw_rect (canvas, &rect2, paint);
    }
  else
    {
      skia_rect_t rect
	= { flash_left, FRAME_INTERNAL_BORDER_WIDTH (f),
	    flash_left + width,
	    height - FRAME_INTERNAL_BORDER_WIDTH (f) };
      skia_canvas_draw_rect (canvas, &rect, paint);
    }

  skia_paint_set_blend_mode (paint, SKIA_BLEND_SRC_OVER);
  pwayl_note_full_damage (f);
  pwayl_present_visible_bell (f);

  delay = make_timespec (0, 50 * 1000 * 1000);
  out->visible_bell_timer
    = start_atimer (ATIMER_RELATIVE, delay,
		    pwayl_recover_from_visible_bell, f);
  unblock_input ();
}

static void
pwayl_update_begin (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  /* Refilling the border strips on every update would generate
     near-full-frame damage whenever internal-border-width > 0 (and
     defeat partial presents).  Repaint them only when they were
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
		      enum scroll_bar_part *part, Lisp_Object *x,
		      Lisp_Object *y, Time *timestamp)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (*fp);
  struct frame *f1;
  Lisp_Object tail, frame;

  block_input ();

  /* Clear mouse_moved everywhere so some_mouse_moved stops firing until
     the next real motion event.  */
  FOR_EACH_FRAME (tail, frame)
    if (FRAME_PWAYL_P (XFRAME (frame))
	&& FRAME_DISPLAY_INFO (XFRAME (frame)) == dpyinfo)
      XFRAME (frame)->mouse_moved = false;

  f1 = (gui_mouse_grabbed (dpyinfo)
	? dpyinfo->last_mouse_frame : dpyinfo->pointer_focus);

  /* When the caller insists on an answer but the pointer is outside
     every Emacs surface, degrade to the selected frame with the last
     cached coordinates.  */
  if (!f1 && insist > 0)
    {
      struct frame *sf = SELECTED_FRAME ();

      if (FRAME_PWAYL_P (sf) && FRAME_DISPLAY_INFO (sf) == dpyinfo)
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
  bgcolor->pixel = FRAME_PWAYL_OUTPUT (f)->background_color;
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
  int screen_width, screen_height;

  pwayl_display_pixel_size (FRAME_DISPLAY_INFO (f), &screen_width,
			    &screen_height);
  if (f->size_hint_flags & XNegative)
    {
      int width = FRAME_PIXEL_WIDTH (f);
      if (p)
	f->left_pos = (FRAME_PIXEL_WIDTH (p) - width
		       - 2 * f->border_width + f->left_pos);
      else
	f->left_pos = screen_width - width + f->left_pos;
    }

  if (f->size_hint_flags & YNegative)
    {
      int height = FRAME_PIXEL_HEIGHT (f);
      if (p)
	f->top_pos = (FRAME_PIXEL_HEIGHT (p) - height
		      - 2 * f->border_width + f->top_pos);
      else
	f->top_pos = screen_height - height + f->top_pos;
    }

  f->size_hint_flags &= ~(XNegative | YNegative);
}

static void
pwayl_update_subsurface_position (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct frame *p = FRAME_PARENT_FRAME (f);

  if (!out || !out->subsurface)
    return;

  out->subsurface_x = pwayl_logical_coord (out, f->left_pos);
  out->subsurface_y = pwayl_logical_coord (out, f->top_pos);
  wl_subsurface_set_position (out->subsurface, out->subsurface_x,
			      out->subsurface_y);

  /* Subsurface placement state is applied on the parent surface commit.  */
  if (p && FRAME_LIVE_P (p) && FRAME_PWAYL_SURFACE (p))
    wl_surface_commit (FRAME_PWAYL_SURFACE (p));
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (out && (out->surface_role == PWAYL_SURFACE_ROLE_SUBSURFACE
	      || out->surface_role == PWAYL_SURFACE_ROLE_POPUP))
    {
      bool was_mapped = out->surface_mapped;
      bool surface_stale = (pwayl_logical_size (out, width)
			    != out->applied_width
			    || pwayl_logical_size (out, height)
			    != out->applied_height);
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
      out->configured_width = pwayl_logical_size (out, width);
      out->configured_height = pwayl_logical_size (out, height);
      pwayl_apply_configured_toplevel_size (f, true, true);
      if (out->surface_mapped)
	pwayl_present_or_defer_frame (f);
      unblock_input ();
      return;
    }

  /* While maximized/fullscreen/tiled the compositor dictates the surface
     size; re-assert it so an implied resize (e.g. when the default font
     is realized) can't shrink the frame away from the render buffer.
     Honor the requested size only before the first configure.  */
  if (!pwayl_apply_configured_toplevel_size (f, true, false))
    change_frame_size (f, width, height, false, true, false);
}

/* Destroy OUT's xdg role object, its decoration and its xdg_surface;
   pwayl_create_xdg_surface makes both anew when the frame is shown
   again.  */
static void
pwayl_destroy_xdg_role (struct pwayl_frame_output *out)
{
  if (out->xdg_popup)
    {
      xdg_popup_destroy (out->xdg_popup);
      out->xdg_popup = NULL;
    }
  if (out->toplevel_decoration)
    {
      zxdg_toplevel_decoration_v1_destroy (out->toplevel_decoration);
      out->toplevel_decoration = NULL;
    }
  if (out->xdg_toplevel)
    {
      xdg_toplevel_destroy (out->xdg_toplevel);
      out->xdg_toplevel = NULL;
    }
  if (out->xdg_surface)
    {
      xdg_surface_destroy (out->xdg_surface);
      out->xdg_surface = NULL;
      out->configured = false;
      out->configured_width = out->configured_height = 0;
    }
  out->popup_grabbed = false;
  out->popup_configure_seen = false;
  out->toplevel_configure_seen = false;
}

static void
pwayl_make_frame_invisible (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_destroy_presentation_feedbacks (out);
#endif
  out->pending_present = false;
  pwayl_invalidate_presented_state (out);
  pwayl_note_full_damage (f);

  if (out->surface && out->surface_mapped)
    {
      struct frame *parent = FRAME_PARENT_FRAME (f);

      /* Unmap per xdg-shell: attach a NULL buffer and commit, then
	 destroy the role object and its xdg_surface, so that a re-show
	 starts a fresh initial-configure cycle with no buffer attached
	 (committing one before that configure is a fatal error) and
	 late configures of this mapping land on a dead proxy.  */
      wl_surface_attach (out->surface, NULL, 0, 0);
      wl_surface_commit (out->surface);
      pwayl_render_drop_present_buffers (out);
      pwayl_destroy_xdg_role (out);
      out->surface_mapped = false;
#ifdef PWAYL_SKIA_TEST_HOOKS
      out->surface_unmap_count++;
#endif

      if (out->subsurface && parent && FRAME_LIVE_P (parent)
	  && FRAME_PWAYL_SURFACE (parent))
	{
	  wl_surface_commit (FRAME_PWAYL_SURFACE (parent));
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->surface || out->configured)
    return true;

  if (FRAME_PARENT_FRAME (f) && FRAME_OVERRIDE_REDIRECT (f)
      && !out->xdg_popup)
    return true;

  /* Popups keep the synchronous path (created at present time).  */
  if (out->surface_role != PWAYL_SURFACE_ROLE_TOPLEVEL)
    return pwayl_commit_surface_wait_for_configure (out);

  /* Unmapping destroyed the toplevel role object and its xdg_surface;
     re-create them so the compositor starts a fresh initial-configure
     cycle.  */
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

/* Apply F's requested fullscreen state to its toplevel.  xdg-shell has
   no half-tiled request, so the width/height variants are ignored.  */
static void
pwayl_fullscreen (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (FRAME_DISPLAY_INFO (f)->highlight_frame == f)
    FRAME_DISPLAY_INFO (f)->highlight_frame = NULL;

  if (FRAME_ICONIFIED_P (f) || !out
      || out->surface_role != PWAYL_SURFACE_ROLE_TOPLEVEL)
    return;

  /* Minimizing needs a mapped toplevel, and unmapping destroys the
     xdg_toplevel role object; remap the frame first.  */
  if (!FRAME_VISIBLE_P (f))
    pwayl_make_frame_visible (f);
  if (!out->xdg_toplevel)
    return;

  block_input ();
  xdg_toplevel_set_minimized (out->xdg_toplevel);
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->minimize_request_count++;
#endif
  out->minimize_requested = true;
  pwayl_display_info_flush (out->display_info);

  /* xdg-shell reports no minimized state back; trust the request so
     `frame-visible-p' returns `icon', and clear it when keyboard focus
     returns to the frame.  */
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

/* Destroy F's render target and entire Wayland surface stack, nulling
   each handle, then commit the old parent so a subsurface removal takes
   effect.  Shared by pwayl_reparent_frame, which rebuilds against a new
   parent, and pwayl_destroy_window.  A wl_surface's role -- and a
   wl_subsurface's parent -- are fixed for life, hence the whole stack
   must go, not just be mutated.  */
static void
pwayl_teardown_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct frame *parent = FRAME_PARENT_FRAME (f);
  struct wl_surface *parent_surface
    = (out->subsurface && parent && FRAME_LIVE_P (parent)
       ? FRAME_PWAYL_SURFACE (parent) : NULL);

  pwayl_render_destroy_frame_target (f);
  out->applied_alpha_valid = false;
  out->opaque_region_set = out->blur_region_set = false;
  out->surface_regions_dirty = false;
  if (out->subsurface)
    {
      wl_subsurface_destroy (out->subsurface);
      out->subsurface = NULL;
    }
  pwayl_destroy_xdg_role (out);
  if (out->background_effect)
    {
      ext_background_effect_surface_v1_destroy (out->background_effect);
      out->background_effect = NULL;
    }
  if (out->fractional_scale)
    {
      wp_fractional_scale_v1_destroy (out->fractional_scale);
      out->fractional_scale = NULL;
      out->preferred_scale = 0.0;
    }
  if (out->viewport)
    {
      wp_viewport_destroy (out->viewport);
      out->viewport = NULL;
    }
  if (out->surface)
    {
      wl_surface_destroy (out->surface);
      out->surface = NULL;
    }
  out->n_entered_outputs = 0;
  out->monitor = NULL;
  /* Commit the parent so the removal takes effect; a flush suffices (no
     reply needed, and a roundtrip here would stall redisplay).  */
  if (parent_surface)
    {
      wl_surface_commit (parent_surface);
      pwayl_display_info_flush (out->display_info);
    }
}

/* Reparent F to NEW_VALUE -- a live Wayland frame, or nil to detach F
   into a toplevel -- by tearing its surface stack down and rebuilding
   it against the new parent (see pwayl_teardown_surface).
   FRAME_PARENT_FRAME is retargeted regardless; returns false only if
   the surface could not be recreated, leaving F surfaceless.  */
bool
pwayl_reparent_frame (struct frame *f, Lisp_Object new_value)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  bool was_visible = FRAME_VISIBLE_P (f);
  int width = max (FRAME_PIXEL_WIDTH (f), 1);
  int height = max (FRAME_PIXEL_HEIGHT (f), 1);
  bool ok;

  block_input ();
  if (out->display_info->highlight_frame == f)
    out->display_info->highlight_frame = NULL;
  pwayl_destroy_frame_callback (out);
#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_destroy_presentation_feedbacks (out);
#endif
  pwayl_teardown_surface (f);

  /* Clear the per-generation surface state pwayl_make_surface expects fresh.
     It re-derives sizes and role itself; only the mapping/config gates
     -- which would otherwise ack a stale compositor serial or skip the
     mandatory initial configure -- need clearing here.  */
  out->surface_role = PWAYL_SURFACE_ROLE_NONE;
  out->surface_mapped = false;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->surface_unmap_count++;
#endif
  out->pending_present = false;
  out->configured = false;
  out->configured_width = out->configured_height = 0;
  out->toplevel_configure_seen = false;
  out->popup_configure_seen = false;
  out->popup_grabbed = out->popup_grab_requested = out->popup_done = false;
  out->toplevel_size_dictated = false;
  out->decoration_mode = out->decoration_requested_mode = 0;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->decoration_configure_count = 0;
#endif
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  block_input ();
  if (out)
    {
      struct pwayl_display_info *dpyinfo = out->display_info;

      /* Free the realized faces (and their fonts/GCs) while the
	 backend output data they reference is still alive.  */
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
      pwayl_unlink_touch_points (dpyinfo, f);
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
	 highlight: a later clear_mouse_face would dereference it.  */
      if (f == dpyinfo->mouse_highlight.mouse_face_mouse_frame)
	reset_mouse_highlight (&dpyinfo->mouse_highlight);
      if (dpyinfo->dnd_frame == f)
	pwayl_selection_cancel_frame_dnd (dpyinfo, f);
      pwayl_activation_forget_frame (f);
      pwayl_destroy_frame_callback (out);
#ifdef PWAYL_SKIA_TEST_HOOKS
      pwayl_destroy_presentation_feedbacks (out);
#endif
      if (out->visible_bell_timer)
	{
	  cancel_atimer (out->visible_bell_timer);
	  out->visible_bell_timer = NULL;
	}

      pwayl_teardown_surface (f);
      xfree (out->toplevel_title);
      xfree (out->entered_outputs);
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


/***********************************************************************
		      Frame visibility and mapping
 ***********************************************************************/

void
pwayl_make_frame_visible (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
     desired fullscreen/maximized state when (re)mapping.  */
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


/***********************************************************************
			   Skia drawing seam
 ***********************************************************************/

/* Save the canvas state (so clipping can be undone) and return it.  */
skia_canvas_t *
pwayl_begin_skia_clip (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  skia_canvas_t *canvas = FRAME_SKIA_CANVAS (f);
  if (!canvas)
    return NULL;
  pwayl_finish_copy_batch (out);
  if (!FRAME_SKIA_PAINT (f))
    FRAME_SKIA_PAINT (f) = skia_paint_create ();
  if (!FRAME_SKIA_PAINT (f))
    return NULL;
  if (out->display_info->skia.gl_state_dirty)
    {
      skia_gl_context_reset (out->display_info->skia.gl_context);
      out->display_info->skia.gl_state_dirty = false;
    }
  skia_canvas_save (canvas);
  return canvas;
}

static void
pwayl_mark_render_dirty (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (out)
    out->render_dirty = true;
}

void
pwayl_end_skia_clip (struct frame *f)
{
  skia_canvas_t *canvas = FRAME_SKIA_CANVAS (f);
  if (canvas)
    skia_canvas_restore (canvas);
}

static unsigned int
pwayl_color_to_skia (unsigned long color, uint8_t alpha)
{
  return SKIA_COLOR (alpha, RED_FROM_ULONG (color),
		     GREEN_FROM_ULONG (color), BLUE_FROM_ULONG (color));
}

static skia_rect_t
pwayl_rect (double left, double top, double right, double bottom)
{
  return (skia_rect_t) { left, top, right, bottom };
}

static bool
pwayl_transform_identity_p (const double matrix[3][3])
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

static void
pwayl_fill_rect (struct frame *f, skia_canvas_t *canvas,
		 double left, double top, double right, double bottom)
{
  skia_rect_t rect = pwayl_rect (left, top, right, bottom);

  if (rect.right <= rect.left || rect.bottom <= rect.top)
    return;

  skia_canvas_draw_rect (canvas, &rect, FRAME_SKIA_PAINT (f));
}

static void
pwayl_fill_horizontal_decoration (struct frame *f, unsigned long color,
				  int x, int y, int width, int height)
{
  if (width <= 0 || height <= 0)
    return;

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_set_paint_color (f, color, false);
  pwayl_fill_rect (f, canvas, x, y, x + width, y + height);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (out)
    out->cursor_overlay_visible = false;
}

static void
pwayl_cursor_overlay_hide_if_intersects (struct frame *f,
					 int x, int y, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
pwayl_set_paint_color (struct frame *f, unsigned long color,
		       bool respects_alpha_background)
{
  skia_paint_t *paint = FRAME_SKIA_PAINT (f);
  if (!paint)
    return;

  uint8_t a = (respects_alpha_background
	       ? (uint8_t) (f->alpha_background * 255.0) : 255);
  /* No image-shader/dash reset here: the only user that sets an image
     shader on the shared paint, the stipple branch of
     pwayl_fill_background_by_face_color, resets it itself, and nothing
     in this backend sets a dash (dashed underlines are drawn as
     discrete rectangles by pwayl_draw_dash).  */
  skia_paint_set_blend_mode (paint, (respects_alpha_background
				     ? SKIA_BLEND_SRC
				     : SKIA_BLEND_SRC_OVER));
  skia_paint_set_stroke (paint, false);
  skia_paint_set_color (paint, pwayl_color_to_skia (color, a));
}

/* Clip CANVAS to the union of N rectangles.  Successive clipRect calls
   intersect, so multiple rectangles (the OVERLAPS case) go through a
   path to get union semantics.  */
static void
pwayl_set_clip_rectangles (skia_canvas_t *canvas,
			   XRectangle *rectangles, int n)
{
  if (n <= 0)
    return;
  if (n == 1)
    {
      skia_rect_t rect
	= pwayl_rect (rectangles[0].x, rectangles[0].y,
		      rectangles[0].x + rectangles[0].width,
		      rectangles[0].y + rectangles[0].height);
      skia_canvas_clip_rect (canvas, &rect);
    }
  else
    {
      skia_path_t *path = skia_path_create ();
      if (!path)
	return;
      for (int i = 0; i < n; i++)
	{
	  skia_rect_t rect
	    = pwayl_rect (rectangles[i].x, rectangles[i].y,
			  rectangles[i].x + rectangles[i].width,
			  rectangles[i].y + rectangles[i].height);
	  skia_path_add_rect (path, &rect);
	}
      skia_canvas_clip_path (canvas, path);
      skia_path_destroy (path);
    }
}

void
pwayl_set_glyph_string_clipping (struct glyph_string *s,
				 skia_canvas_t *canvas)
{
  XRectangle r[2];
  int n = get_glyph_string_clip_rects (s, r, 2);
  if (n > 0)
    pwayl_set_clip_rectangles (canvas, r, n);
}

static void
pwayl_set_glyph_string_clipping_exactly (struct glyph_string *src,
					 struct glyph_string *dst,
					 skia_canvas_t *canvas)
{
  dst->clip[0].x = src->x;
  dst->clip[0].y = src->y;
  dst->clip[0].width = src->width;
  dst->clip[0].height = src->height;
  dst->num_clips = 1;

  pwayl_set_clip_rectangles (canvas, dst->clip, 1);
}

static void
pwayl_clip_to_row (struct window *w, struct glyph_row *row,
		   enum glyph_row_area area, skia_canvas_t *canvas)
{
  XRectangle rect;

  pwayl_row_clip_rect (w, row, area, &rect);
  pwayl_set_clip_rectangles (canvas, &rect, 1);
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

/***********************************************************************
			    Rectangle fills
 ***********************************************************************/

static void
pwayl_fill_rectangle (struct frame *f, unsigned long color, int x, int y,
		      int width, int height, bool respect_alpha_background)
{
  if (width <= 0 || height <= 0)
    return;

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  pwayl_set_paint_color (f, color, respect_alpha_background);
  pwayl_fill_rect (f, canvas, x, y, x + width, y + height);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

static void
pwayl_draw_rectangle (struct frame *f, unsigned long color, int x, int y,
		      int width, int height, bool respect_alpha_background)
{
  if (width < 0 || height < 0)
    return;

  /* Skia strokes are antialiased and their half-pixel edges can land
     between device pixels.  Draw rectangle outlines as filled edges
     instead, matching the X rectangle's inclusive right/bottom edge
     without leaving stale cursor pixels behind after incremental
     redisplay.  */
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

/***********************************************************************
			Glyph string background
 ***********************************************************************/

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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  skia_paint_t *paint = FRAME_SKIA_PAINT (f);
  skia_rect_t rect
    = pwayl_rect (x, y, x + width, y + height);

  skia_canvas_save (canvas);
  skia_canvas_clip_rect (canvas, &rect);

  pwayl_set_paint_color (f, background, true);
  skia_canvas_draw_rect (canvas, &rect, paint);

  if (face->stipple > 0
      && face->stipple <= FRAME_DISPLAY_INFO (f)->bitmaps_last)
    stipple = &FRAME_DISPLAY_INFO (f)->bitmaps[face->stipple - 1];
  if (stipple && stipple->skia_image)
    {
      pwayl_set_paint_color (f, face->foreground, true);
      skia_paint_set_blend_mode (paint, SKIA_BLEND_SRC_OVER);
      skia_paint_set_image_shader (paint, stipple->skia_image);
      skia_canvas_draw_rect (canvas, &rect, paint);
      skia_paint_set_image_shader (paint, NULL);
    }

  skia_paint_set_blend_mode (paint, SKIA_BLEND_SRC_OVER);
  skia_canvas_restore (canvas);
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

/***********************************************************************
			Glyph string foreground
 ***********************************************************************/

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

/***********************************************************************
			     Mouse-face GC
 ***********************************************************************/

/* Set the foreground and background pixels of S->xgcv for drawing the
   mouse-face highlight.  */
static void
pwayl_set_mouse_face_gc (struct glyph_string *s)
{
  prepare_face_for_display (s->f, s->face);

  s->xgcv.foreground = s->face->foreground;
  s->xgcv.background = s->face->background;
}

/***********************************************************************
			     Stretch glyphs
 ***********************************************************************/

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

	  skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
	  if (!canvas)
	    return;

	  get_glyph_string_clip_rect (s, &r);
	  pwayl_set_clip_rectangles (canvas, &r, 1);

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

/***********************************************************************
			    Boxes and relief
 ***********************************************************************/

/* Indices into the corner mask used by pwayl_erase_corners_for_relief; the
   comments give the angular range each corner covers (degrees, clockwise
   from +x).  */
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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  skia_path_t *path = skia_path_create ();
  if (!path)
    {
      pwayl_end_skia_clip (f);
      return;
    }

  pwayl_set_paint_color (f, color, false);

  skia_path_move_to (path, top_p ? x : x + height, y);
  skia_path_line_to (path, x, y + height);
  skia_path_line_to (path, top_p ? x + width - height : x + width,
		     y + height);
  skia_path_line_to (path, x + width, y);
  skia_canvas_draw_path (canvas, path, FRAME_SKIA_PAINT (f));
  skia_path_destroy (path);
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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  skia_path_t *clip_path = skia_path_create ();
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
	skia_rect_t oval;

	if (i == CORNER_TOP_LEFT || i == CORNER_BOTTOM_LEFT)
	  xm = x - margin, xc = xm + radius;
	else
	  xm = x + width + margin, xc = xm - radius;
	if (i == CORNER_TOP_LEFT || i == CORNER_TOP_RIGHT)
	  ym = y - margin, yc = ym + radius;
	else
	  ym = y + height + margin, yc = ym - radius;

	skia_path_move_to (clip_path, xm, ym);
	/* Arc bounding box.  */
	oval.left = xc - radius;
	oval.top = yc - radius;
	oval.right = xc + radius;
	oval.bottom = yc + radius;
	/* i * 90 degrees, sweeping 90 degrees.  */
	skia_path_arc_to (clip_path, &oval, i * 90.0, 90.0, false);
      }

  skia_canvas_save (canvas);
  skia_canvas_clip_path (canvas, clip_path);
  pwayl_set_paint_color (f, color, false);
  pwayl_fill_rect (f, canvas, x, y, x + width, y + height);
  skia_canvas_restore (canvas);
  skia_path_destroy (clip_path);
  pwayl_note_damage (f, x, y, width, height);
  pwayl_end_skia_clip (f);
}

/* Pixel-color helpers needed by relief shading.  In this backend a pixel
   is already 0xRRGGBB, so pwayl_query_color just expands it into a 16-bit
   Emacs_Color.  */
static void
pwayl_query_color (struct frame *f, Emacs_Color *color)
{
  unsigned long pixel = color->pixel;
  color->red = RED_FROM_ULONG (pixel) * 257;
  color->green = GREEN_FROM_ULONG (pixel) * 257;
  color->blue = BLUE_FROM_ULONG (pixel) * 257;
}

/* Brighten or darken *PIXEL by FACTOR, with an additive DELTA boost for
   dark colors so the relief stays visible.  */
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
			  double factor, int delta,
			  unsigned long default_pixel)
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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  pwayl_set_clip_rectangles (canvas, clip_rect, 1);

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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
  if (!canvas)
    {
      s->xgcv.foreground = foreground_backup;
      return;
    }
  pwayl_set_clip_rectangles (canvas, clip_rect, 1);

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

/***********************************************************************
		 Underline, overline and strike-through
 ***********************************************************************/

/* Draw a wavy horizontal line of WIDTH x HEIGHT at (X, Y) with COLOR,
   using a polyline whose zig-zag period is 2*WAVE_LENGTH.  */
static void
pwayl_draw_horizontal_wave (struct frame *f, unsigned long color, int x, int y,
			    int width, int height, int wave_length)
{
  skia_paint_t *paint;
  skia_path_t *path;
  double dx, px, py, top_y, bottom_y;
  int damage_y = y;
  int xoffset, n;
  bool draw_down = true;

  if (width <= 0 || height <= 0 || wave_length <= 0)
    return;

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  paint = FRAME_SKIA_PAINT (f);
  path = skia_path_create ();
  dx = wave_length;
  if (!path)
    {
      pwayl_end_skia_clip (f);
      return;
    }

  skia_canvas_save (canvas);
  skia_rect_t clip = { x, y, x + width, y + height };
  skia_canvas_clip_rect (canvas, &clip);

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

  top_y = damage_y + 0.5;
  bottom_y = damage_y + height - 0.5;

  px = x - xoffset + 0.5;
  py = draw_down ? top_y : bottom_y;
  skia_path_move_to (path, px, py);
  while (--n >= 0)
    {
      px += dx;
      py = draw_down ? bottom_y : top_y;
      skia_path_line_to (path, px, py);
      draw_down = !draw_down;
    }

  pwayl_set_paint_color (f, color, false);
  skia_paint_set_stroke (paint, true);
  skia_paint_set_stroke_width (paint, 1.0f);
  skia_canvas_draw_path (canvas, path, paint);
  skia_paint_set_stroke (paint, false);
  skia_canvas_restore (canvas);
  skia_path_destroy (path);

  pwayl_note_damage (f, x, damage_y, width, height);
  pwayl_end_skia_clip (f);
}

/* Draw a wavy underline for glyph string S in COLOR.  */
static void
pwayl_draw_underwave (struct glyph_string *s, unsigned long color,
		      int decoration_width, int thickness)
{
  int wave_height = 3 * thickness, wave_length = 2 * thickness;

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

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;

  pwayl_set_paint_color (f, foreground, false);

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
	pwayl_fill_rect (f, canvas, left, s->ybase + offset, right,
			 s->ybase + offset + thickness);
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

/***********************************************************************
		       Glyphless glyph foreground
 ***********************************************************************/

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

/***********************************************************************
			  Image glyph strings
 ***********************************************************************/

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

/* Bring the Skia image of IMG up to date with its canvas, to draw IMG
   without a texture.  */
static void
pwayl_update_canvas_image (struct image *img)
{
  uint32_t *canvas_pixels = image_canvas_data (img);

  if (canvas_pixels && img->skia_refresh != img->refresh
      && skia_image_replace_bgra_pixels (img->skia_data, canvas_pixels))
    img->skia_refresh = img->refresh;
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
			  && !pwayl_transform_identity_p
			    (s->img->skia_transform));
      bool opaque_image = !s->img->mask;
      struct pwayl_gpu_resource_cache_entry *cached_texture = NULL;

      if (!transformed
	  || pwayl_skia_transform_simple_scale_p (s->img->skia_transform))
	cached_texture = pwayl_display_gpu_resource_cache_image_texture
	  (s->f, s->img);
      if (!cached_texture)
	pwayl_update_canvas_image (s->img);

      skia_canvas_t *canvas = pwayl_begin_skia_clip (s->f);
      if (!canvas)
	return;
      skia_paint_t *paint = FRAME_SKIA_PAINT (s->f);
      skia_rect_t clip_rect
	= { x, y, x + s->slice.width, y + s->slice.height };

      pwayl_set_glyph_string_clipping (s, canvas);
      skia_canvas_save (canvas);
      skia_canvas_clip_rect (canvas, &clip_rect);

      /* Opaque white paint: draw the image at full opacity, untinted.  */
      pwayl_set_paint_color (s->f, 0xffffff, false);

      if (transformed && cached_texture)
	{
	  skia_rect_t src_rect
	    = { 0, 0, cached_texture->width, cached_texture->height };
	  skia_rect_t dst_rect
	    = pwayl_rect (x - s->slice.x, y - s->slice.y,
			  x - s->slice.x + s->img->width,
			  y - s->slice.y + s->img->height);
	  skia_rect_t slice_rect
	    = pwayl_rect (x, y, x + s->slice.width,
			  y + s->slice.height);

	  skia_canvas_restore (canvas);
	  skia_canvas_save (canvas);
	  skia_canvas_clip_rect (canvas, &slice_rect);

	  if (opaque_image)
	    skia_paint_set_blend_mode (paint, SKIA_BLEND_SRC);
	  skia_canvas_draw_image_rect (canvas, cached_texture->gpu_image,
				       &src_rect, &dst_rect,
				       s->img->skia_transform_smoothing,
				       paint);
	  if (opaque_image)
	    skia_paint_set_blend_mode (paint,
				       SKIA_BLEND_SRC_OVER);
	}
      else if (transformed)
	{
	  skia_canvas_draw_image_transformed
	    (canvas, s->img->skia_data, s->img->skia_transform,
	     x - s->slice.x, y - s->slice.y,
	     s->img->skia_transform_smoothing, paint);
	}
      else
	{
	  skia_rect_t src_rect
	    = { s->slice.x, s->slice.y,
		s->slice.x + s->slice.width,
		s->slice.y + s->slice.height };
	  skia_rect_t dst_rect
	    = pwayl_rect (x, y, x + s->slice.width,
			  y + s->slice.height);

	  skia_canvas_restore (canvas);
	  skia_canvas_save (canvas);
	  skia_canvas_clip_rect (canvas, &dst_rect);

	  if (opaque_image)
	    skia_paint_set_blend_mode (paint, SKIA_BLEND_SRC);
	  skia_canvas_draw_image_rect (canvas,
				       (cached_texture
					? cached_texture->gpu_image
					: s->img->skia_data),
				       &src_rect, &dst_rect, true,
				       paint);
	  if (opaque_image)
	    skia_paint_set_blend_mode (paint,
				       SKIA_BLEND_SRC_OVER);
	}

      skia_canvas_restore (canvas);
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

/***********************************************************************
		       Glyph string orchestrator
 ***********************************************************************/

static void
pwayl_draw_glyph_string (struct glyph_string *s)
{
  bool relief_drawn_p = false;
  skia_canvas_t *canvas;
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
	    pwayl_set_glyph_string_clipping (next, canvas);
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
      pwayl_set_glyph_string_clipping (s, canvas);
      pwayl_draw_glyph_string_background (s, true);
      pwayl_draw_glyph_string_box (s);
      pwayl_set_glyph_string_clipping (s, canvas);
      relief_drawn_p = true;
    }
  else if (!s->clip_head /* draw_glyphs didn't specify a clip mask.  */
	   && !s->clip_tail
	   && ((s->prev && s->prev->hl != s->hl && s->left_overhang)
	       || (s->next && s->next->hl != s->hl && s->right_overhang)))
    /* We must clip just this glyph.  left_overhang part has already drawn
       when s->prev was drawn, and right_overhang part will be drawn later
       when s->next is drawn.  */
    pwayl_set_glyph_string_clipping_exactly (s, s, canvas);
  else
    pwayl_set_glyph_string_clipping (s, canvas);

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
      /* No xwidget support on this backend.  */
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

      struct font *font = font_for_underline_metrics (s);
      unsigned long scaled_thickness;

      /* Get the underline thickness.  Default is 1 pixel.  */
      if (font && font->underline_thickness > 0)
	scaled_thickness = font->underline_thickness;
      else
	scaled_thickness = 1;

      /* Draw relief if not yet drawn.  */
      if (!relief_drawn_p && s->face->box != FACE_NO_BOX)
	pwayl_draw_glyph_string_box (s);

      /* Draw underline.  */
      if (s->face->underline)
	{
	  unsigned long thickness = (underline_line_scaling_flag
				     ? scaled_thickness : 1);
	  if (s->face->underline == FACE_UNDERLINE_WAVE)
	    {
	      if (s->face->underline_defaulted_p)
		pwayl_draw_underwave (s, s->xgcv.foreground, decoration_width,
				      thickness);
	      else
		pwayl_draw_underwave (s, s->face->underline_color,
				      decoration_width, thickness);
	    }
	  else if (s->face->underline >= FACE_UNDERLINE_SINGLE)
	    {
	      unsigned long position;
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
	  unsigned long dy = 0;
	  unsigned long h = overline_line_scaling_flag ? scaled_thickness : 1;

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
	  unsigned long h = (strike_through_line_scaling_flag
			     ? scaled_thickness : 1);
	  unsigned long dy = (glyph_height - h) / 2;

	  if (s->face->strike_through_color_defaulted_p)
	    pwayl_fill_horizontal_decoration (s->f, s->xgcv.foreground, s->x,
					      glyph_y + dy, decoration_width,
					      h);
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
		skia_canvas_save (canvas);
		pwayl_set_glyph_string_clipping_exactly (s, prev, canvas);
		if (prev->first_glyph->type == CHAR_GLYPH)
		  pwayl_draw_glyph_string_foreground (prev);
		else
		  pwayl_draw_composite_glyph_string_foreground (prev);
		prev->hl = save;
		prev->num_clips = 0;
		skia_canvas_restore (canvas);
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
		skia_canvas_save (canvas);
		pwayl_set_glyph_string_clipping_exactly (s, next, canvas);
		if (next->first_glyph->type == CHAR_GLYPH)
		  pwayl_draw_glyph_string_foreground (next);
		else
		  pwayl_draw_composite_glyph_string_foreground (next);
		skia_canvas_restore (canvas);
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

static void
pwayl_clear_frame_area (struct frame *f, int x, int y, int width, int height)
{
  pwayl_fill_rectangle (f, FRAME_BACKGROUND_PIXEL (f), x, y, width, height,
			true);
  pwayl_cursor_overlay_hide_if_intersects (f, x, y, width, height);
}

/***********************************************************************
				 Cursor
 ***********************************************************************/

/* Whether W is the selected window of its frame.  The per-frame cursor
   overlay only represents the selected window's cursor; cursors in
   other windows are drawn into the render target.  */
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
	 the render target.  */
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
				  WINDOW_TO_FRAME_PIXEL_Y (w,
							   w->phys_cursor.y),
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
				  w->phys_cursor_width - 1, width, width,
				  &clip);
      else
	pwayl_draw_cursor_rect_clipped (f, color, x,
					WINDOW_TO_FRAME_PIXEL_Y
					(w, (w->phys_cursor.y
					     + row->height - width)),
					w->phys_cursor_width - 1, width,
					&clip);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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

/***********************************************************************
			     Fringe bitmaps
 ***********************************************************************/

static int pwayl_max_fringe_bmp;
static skia_image_t **pwayl_fringe_bmp;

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

static skia_image_t *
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

  skia_image_t *img
    = skia_image_create_from_bitmap (bitmap_data, wd, h, stride);
  xfree (bitmap_data);
  return img;
}

static void
pwayl_define_fringe_bitmap (int which, unsigned short *bits, int h, int wd)
{
  if (!pwayl_ensure_fringe_bitmap_capacity (which))
    return;

  skia_image_t *img = pwayl_create_fringe_bitmap_image (bits, h, wd);

  block_input ();
  if (pwayl_fringe_bmp[which])
    skia_image_destroy (pwayl_fringe_bmp[which]);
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
      skia_image_destroy (pwayl_fringe_bmp[which]);
      pwayl_fringe_bmp[which] = NULL;
    }
  unblock_input ();
}

/* Draw fringe bitmap P (background plus an alpha-masked glyph) for window
   W's row ROW.  The bitmap image itself is cached through the
   define/destroy_fringe_bitmap RIF hooks.  */
static void
pwayl_draw_fringe_bitmap (struct window *w, struct glyph_row *row,
			  struct draw_fringe_bitmap_params *p)
{
  struct frame *f = XFRAME (WINDOW_FRAME (w));
  struct face *face = p->face;

  skia_canvas_t *canvas = pwayl_begin_skia_clip (f);
  if (!canvas)
    return;
  skia_paint_t *paint = FRAME_SKIA_PAINT (f);

  /* Must clip because of partially visible lines.  */
  pwayl_clip_to_row (w, row, ANY_AREA, canvas);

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
	  skia_image_t *img = pwayl_fringe_bmp[p->which];

	  /* Draw background if not an overlay.  Honor the fringe face
	     background (also for child frames, whose fringe face may
	     legitimately differ from the default background).  */
	  if (!p->overlay_p)
	    pwayl_fill_rectangle (f, face->background, p->x, p->y, p->wd, p->h,
				  false);

	  /* Draw the fringe bitmap as a mask with the foreground color.
	     The image is alpha-only (A8): Skia uses the paint's color as
	     RGB and the image's alpha as opacity.  */
	  pwayl_set_paint_color (f, foreground, false);

	  /* Fringe bitmaps are pixel art drawn 1:1 on a scale-1 output.
	     Scale them with the output, as far as the fringe is wide,
	     anchored as fringe.c aligned them.  A periodic bitmap keeps
	     its 1:1 phase, so it is drawn as is.  */
	  double scale = pwayl_frame_output_scale (FRAME_PWAYL_OUTPUT (f));
	  bool left_p = p->x < window_box_left (w, TEXT_AREA);
	  int avail = (left_p ? WINDOW_LEFT_FRINGE_WIDTH (w)
		       : WINDOW_RIGHT_FRINGE_WIDTH (w));
	  int wd = p->wd, h = p->h, x = p->x, y = p->y;

	  if (scale > 1.0 && p->wd > 0 && p->dh == 0)
	    {
	      enum glyph_row_area area
		= (WINDOW_HAS_FRINGES_OUTSIDE_MARGINS (w)
		   ? (left_p ? LEFT_MARGIN_AREA : RIGHT_MARGIN_AREA)
		   : TEXT_AREA);
	      int fringe_x = (left_p ? window_box_left (w, area) - avail
			      : window_box_right (w, area));
	      int row_top = p->by, row_bottom = p->by + p->ny;

	      wd = min ((int) round (p->wd * scale), max (avail, p->wd));
	      h = (int) round ((double) p->h * wd / p->wd);
	      x = clip_to_bounds (fringe_x, p->x - (wd - p->wd) / 2,
				  max (fringe_x, fringe_x + avail - wd));
	      /* Keep the anchor fringe.c aligned the bitmap by.  */
	      if (p->y <= row_top)
		y = row_top;
	      else if (p->y + p->h >= row_bottom)
		y = row_bottom - h;
	      else
		y = p->y - (h - p->h) / 2;
	      if (h <= p->ny)
		y = clip_to_bounds (row_top, y, row_bottom - h);
	    }

	  skia_rect_t fringe_rect
	    = pwayl_rect (x, y, x + wd, y + h);
	  skia_canvas_save (canvas);
	  skia_canvas_clip_rect (canvas, &fringe_rect);

	  /* DH is a source-row offset for periodic fringe bitmaps: copy
	     rows [DH, DH + H) to the visible destination.  */
	  skia_rect_t src = { 0, p->dh, p->wd, p->dh + p->h };
	  skia_canvas_draw_image_rect (canvas, img, &src, &fringe_rect,
				       false, paint);
	  skia_canvas_restore (canvas);
	  pwayl_note_damage (f, x, y, wd, h);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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

/* Scroll part of the display as described by RUN.  Pixels are moved in
   the persistent render target.  The common path is a GPU framebuffer
   blit through a scratch FBO, which preserves overlap semantics.  If
   direct GL copy is unavailable, fall back to a Skia snapshot-and-draw
   copy.  */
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

      /* Don't draw over the display parts above if destination is off
	 the top of the current window.  */
      if (to_y < y)
	{
	  int d = y - to_y;
	  height -= d;
	  to_y += d;
	  from_y += d;
	}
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
      /* The renderer could not move the pixels.  The current matrices
	 already assume the rows moved, so repaint the frame from
	 scratch.  */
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
	  /* Fill with the border face now: this update's present would
	     otherwise flash the strips in the frame background until
	     the next update repaints them.  */
	  pwayl_fill_background_by_face (f, face, 0, y, width, height);
	  pwayl_fill_background_by_face (f, face,
					 FRAME_PIXEL_WIDTH (f) - width, y,
					 width, height);
	}
      else
	{
	  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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

static void
pwayl_update_window_begin (struct window *w)
{
  struct frame *f = XFRAME (w->frame);
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  pwayl_begin_copy_batch (out);
}

static void
pwayl_update_window_end (struct window *w, bool cursor_on_p,
			 bool mouse_face_overwritten_p)
{
  struct frame *f = XFRAME (w->frame);

  (void) cursor_on_p;
  (void) mouse_face_overwritten_p;
  pwayl_finish_copy_batch (FRAME_PWAYL_OUTPUT (f));
}

static void
pwayl_flush (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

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


/***********************************************************************
		  Terminal and display initialization
 ***********************************************************************/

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
#ifdef PWAYL_SKIA_TEST_HOOKS
  if (dpyinfo->presentation)
    {
      wp_presentation_destroy (dpyinfo->presentation);
      dpyinfo->presentation = NULL;
    }
#endif
  if (dpyinfo->linux_dmabuf)
    {
      zwp_linux_dmabuf_v1_destroy (dpyinfo->linux_dmabuf);
      dpyinfo->linux_dmabuf = NULL;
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
  for (int i = 0; i < countof (dpyinfo->dnd_cursors); i++)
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
  struct pwayl_display_info *dpyinfo = terminal->display_info.pwayl;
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
  if (dpyinfo->scale_timer)
    cancel_atimer (dpyinfo->scale_timer);
  xfree (dpyinfo->bitmaps);
  dpyinfo->terminal = NULL;
  terminal->display_info.pwayl = NULL;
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
   the frame's character cell metrics.  This is
   terminal->set_new_font_hook, called by gui_set_font.  A display scale
   change arrives here too, through `reconsider-frame-fonts': the frame
   is then re-laid out at the new scale even when the font object did
   not change.  */
static Lisp_Object
pwayl_new_font (struct frame *f, Lisp_Object font_object, int fontset)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct font *font = XFONT_OBJECT (font_object);
  int font_ascent, font_descent;
  bool rescaled = out->scale != dpyinfo->scale;

  if (fontset < 0)
    fontset = fontset_from_font (font_object);
  FRAME_FONTSET (f) = fontset;

  if (FRAME_FONT (f) == font
      /* Never replace a working frame font with a degenerate zero-pixel
	 one: some font-resolution paths re-resolve the default family
	 to a size-0 entity, which would wipe out the real font (and,
	 via recompute_basic_faces, the realized default face).  */
      || (font->pixel_size == 0 && FRAME_FONT (f) != NULL))
    {
      if (!rescaled)
	return font_object;
    }
  else
    {
      FRAME_FONT (f) = font;

      FRAME_BASELINE_OFFSET (f) = font->baseline_offset;
      FRAME_COLUMN_WIDTH (f) = font->average_width;
      get_font_ascent_descent (font, &font_ascent, &font_descent);
      FRAME_LINE_HEIGHT (f) = font_ascent + font_descent;

      FRAME_TAB_BAR_HEIGHT (f)
	= FRAME_TAB_BAR_LINES (f) * FRAME_LINE_HEIGHT (f);
    }

  /* Now make the frame display the given font.  A frame laid out at
     another scale keeps its size on screen and gets the default fringe
     width of the new scale; any other font change keeps its columns
     and lines.  */
  if (rescaled)
    {
      if (pwayl_apply_scale_to_current_size (f))
	{
	  specpdl_ref count = SPECPDL_INDEX ();

	  pwayl_update_subsurface_position (f);
	  specbind (Qframe_inhibit_implied_resize, Qforce);
	  gui_set_left_fringe (f, get_frame_param (f, Qleft_fringe), Qnil);
	  gui_set_right_fringe (f, get_frame_param (f, Qright_fringe), Qnil);
	  adjust_frame_size (f, -1, -1, 3, false, Qfont);
	  unbind_to (count, Qnil);
	}
    }
  else if (FRAME_PWAYL_SURFACE (f) != NULL)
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
  terminal->display_info.pwayl = dpyinfo;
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

/* Key repeat rate (per second) and delay (ms) until the compositor
   sends wl_keyboard.repeat_info.  */
enum
  {
    PWAYL_DEFAULT_REPEAT_RATE = 25,
    PWAYL_DEFAULT_REPEAT_DELAY = 400
  };

struct pwayl_display_info *
pwayl_term_init (Lisp_Object display_name)
{
  struct wl_display *display;
  struct pwayl_display_info *dpyinfo;
  struct terminal *terminal;
  char *name;
  const char *failure;

  /* Load the X11 color-name database before allocating Wayland state, so a
     non-local exit here cannot orphan the connection, its fds, or dpyinfo.  */
  if (NILP (pwayl_color_map))
    pwayl_color_map = Fx_load_color_file (Fexpand_file_name
					  (build_string ("rgb.txt"),
					   Vdata_directory));

  block_input ();

  /* Try to use interrupt input; if we can't, then start polling.  */
  Fset_input_interrupt_mode (Qt);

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
  dpyinfo->repeat_rate = PWAYL_DEFAULT_REPEAT_RATE;
  dpyinfo->repeat_delay = PWAYL_DEFAULT_REPEAT_DELAY;
  dpyinfo->n_planes = 24;
  /* Font resolution: 96 dpi at the display scale, since frames lay out
     in device pixels.  The outputs bound in the first roundtrip
     describe themselves in the second, which sets the scale before any
     frame opens a font.  */
  dpyinfo->scale = 1.0;
  dpyinfo->resx = dpyinfo->resy = 96.0;

  /* A roundtrip can bring the keymap, which is dropped without a context.  */
  dpyinfo->xkb_context = xkb_context_new (XKB_CONTEXT_NO_FLAGS);
  if (!dpyinfo->xkb_context)
    {
      failure = "Failed to create an xkbcommon context";
      goto fail;
    }

  dpyinfo->registry = wl_display_get_registry (display);
  wl_registry_add_listener (dpyinfo->registry, &registry_listener, dpyinfo);
  wl_display_roundtrip (display);
  if (dpyinfo->monitors)
    wl_display_roundtrip (display);
  pwayl_update_display_scale (dpyinfo);

  if (!dpyinfo->compositor || !dpyinfo->wm_base)
    {
      failure = "Wayland compositor lacks wl_compositor or xdg_wm_base";
      goto fail;
    }

  /* Presents damage their buffer, which version 4 added.  */
  if (wl_proxy_get_version ((struct wl_proxy *) dpyinfo->compositor) < 4)
    {
      failure = "Wayland compositor lacks wl_compositor version 4";
      goto fail;
    }

  if (!dpyinfo->linux_dmabuf)
    {
      failure = "Wayland compositor lacks linux-dmabuf version 4";
      goto fail;
    }

  failure = pwayl_init_egl (dpyinfo);
  if (failure)
    goto fail;

  terminal = pwayl_create_terminal (dpyinfo);
  gui_init_fringe (terminal->rif);

  /* Keyboard.  */
  terminal->kboard = allocate_kboard (Qpwayl);
  terminal->kboard->reference_count++;

  dpyinfo->next = x_display_list;
  x_display_list = dpyinfo;

  Lisp_Object lisp_name = build_string (name ? name : "wayland-0");
  dpyinfo->name_list_element = Fcons (lisp_name, Qnil);
  terminal->name = xlispstrdup (lisp_name);

  /* Bind the data device to the seat for CLIPBOARD support.  */
  pwayl_selection_setup (dpyinfo);
  pwayl_text_input_setup (dpyinfo);

  /* Wake Emacs when the compositor sends us events, and when a held key's
     repeat timer fires.  SIGIO serves the connection while Emacs blocks
     in a subprocess too, as on X.  */
  if (dpyinfo->connection >= 0)
    {
      add_read_fd (dpyinfo->connection, pwayl_connection_fd_callback, dpyinfo);
#ifdef F_SETOWN
      fcntl (dpyinfo->connection, F_SETOWN, getpid ());
#endif
      if (interrupt_input)
	init_sigio (dpyinfo->connection);
    }
  if (dpyinfo->repeat_timer_fd >= 0)
    add_keyboard_wait_descriptor (dpyinfo->repeat_timer_fd);

  unblock_input ();
  return dpyinfo;

 fail:
  if (dpyinfo->repeat_timer_fd >= 0)
    close (dpyinfo->repeat_timer_fd);
  pwayl_destroy_display_globals (dpyinfo);
  pwayl_render_release_display (dpyinfo);
  if (dpyinfo->xkb_keymap)
    xkb_keymap_unref (dpyinfo->xkb_keymap);
  if (dpyinfo->xkb_state)
    xkb_state_unref (dpyinfo->xkb_state);
  if (dpyinfo->xkb_context)
    xkb_context_unref (dpyinfo->xkb_context);
  wl_display_disconnect (display);
  xfree (dpyinfo);
  unblock_input ();
  error ("%s", failure);
}

/* Process-wide setup that does not depend on a Wayland display.  Core
   code dereferences the text conversion interface on every key sequence,
   so it must be registered even in sessions that never open one.  */

void
init_pwaylterm (void)
{
  pwayl_text_input_init ();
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

      if (FRAME_PWAYL_P (sf) && FRAME_LIVE_P (sf))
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
      return t->display_info.pwayl;
    }

  if (STRINGP (object))
    {
      struct pwayl_display_info *dpyinfo
	= pwayl_display_info_for_name (object);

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

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylterm-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */


/***********************************************************************
		     GC marking and initialization
 ***********************************************************************/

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
  DEFSYM (Qframe_inhibit_implied_resize, "frame-inhibit-implied-resize");
  DEFSYM (Qfont_render, "font-render");
  DEFSYM (Qdynamic_setting, "dynamic-setting");
  Fprovide (Qdynamic_setting, Qnil);
  pwayl_color_map = Qnil;
  staticpro (&pwayl_color_map);

  DEFSYM (Qmodifier_value, "modifier-value");
  DEFSYM (Qalt, "alt");
  DEFSYM (Qhyper, "hyper");
  DEFSYM (Qmeta, "meta");
  DEFSYM (Qsuper, "super");
  DEFSYM (Qcontrol, "control");
  Fput (Qalt, Qmodifier_value, make_fixnum (alt_modifier));
  Fput (Qhyper, Qmodifier_value, make_fixnum (hyper_modifier));
  Fput (Qmeta, Qmodifier_value, make_fixnum (meta_modifier));
  Fput (Qsuper, Qmodifier_value, make_fixnum (super_modifier));
  Fput (Qcontrol, Qmodifier_value, make_fixnum (ctrl_modifier));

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
	       doc: /* Non-nil means a present copies only the changed regions.
When nil, each present copies the whole frame.  When non-nil, it copies
only what changed since that buffer was last shown, which saves GPU
work.  This is experimental; leave it nil if you see rendering
artifacts.  */);
  pwayl_partial_present = false;

#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_defsubr_pwaylterm_tests ();
  pwayl_defsubr_pwaylskia_tests ();
  pwayl_defsubr_pwaylim_tests ();
#endif

  Fprovide (Qpwayl, Qnil);
}
