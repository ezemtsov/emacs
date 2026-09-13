/* Selection (clipboard) support for the native Wayland + Skia backend.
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

/* Implements the CLIPBOARD selection on the wl_data_device protocol (the
   core Wayland clipboard).  Written from the Wayland protocol and Emacs's
   own selection model; the Emacs-facing entry points mirror xselect.c /
   pgtkselect.c so term/pwayl-win.el's gui-backend-*-selection methods
   drive copy and paste.  PRIMARY (zwp_primary_selection) and basic
   drag-and-drop use the same MIME/fd transfer shape.  */

#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lisp.h"
#include "blockinput.h"
#include "coding.h"
#include "systime.h"
#include "termhooks.h"
#include "window.h"
#include "pwaylterm.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

/* Text MIME types we offer (when owning) and accept (when pasting), best
   first.  All are encoded/decoded as UTF-8; STRING/TEXT are nominally
   Latin-1 but UTF-8 is what every modern Wayland client exchanges.  */
static const char *const pwayl_text_mimes[] = {
  "text/plain;charset=utf-8",
  "text/plain",
  "UTF8_STRING",
  "STRING",
  "TEXT",
};
enum { PWAYL_N_TEXT_MIMES = ARRAYELTS (pwayl_text_mimes) };

static const char *const pwayl_receive_mimes[] = {
  "text/uri-list",
  "text/plain;charset=utf-8",
  "text/plain",
  "UTF8_STRING",
  "STRING",
  "TEXT",
};
enum { PWAYL_N_RECEIVE_MIMES = ARRAYELTS (pwayl_receive_mimes) };

enum
  {
    PWAYL_SELECTION_READ_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_DND_START_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_DND_RELEASE_TIMEOUT_MS = 5000,
    PWAYL_SELECTION_WRITE_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_WRITE_CHUNK_SIZE = 4096
  };

/* Per-offer state, hung off the wl_data_offer's user data.  Keep the full
   advertised MIME list for TARGETS and arbitrary media reads, plus the best
   text/URI MIME for legacy paste and DnD paths.  */
struct pwayl_offer_info
{
  char **mimes;
  int n_mimes;
  int cap_mimes;
  int best;
  uint32_t source_actions;
  uint32_t action;
  bool source_actions_seen;
};

enum pwayl_selection_kind
{
  PWAYL_SELECTION_NONE,
  PWAYL_SELECTION_CLIPBOARD,
  PWAYL_SELECTION_PRIMARY,
  PWAYL_SELECTION_DND,
};

/* A drag icon: a translucent copy of the glyph row a drag started on,
   in a wl_shm buffer on a surface that wl_data_device.start_drag gives
   the drag-icon role.  Lives as long as the drag's payload.  */

struct pwayl_dnd_icon
{
  struct wl_surface *surface;
  struct wp_viewport *viewport;
  struct wl_buffer *buffer;
  void *map;
  size_t map_size;
  /* Top-left corner relative to the pointer hotspot, logical pixels.  */
  int offset_x, offset_y;
};

struct pwayl_selection_source_payload
{
  struct pwayl_display_info *dpyinfo;
  Lisp_Object selection;
  Lisp_Object value;
  Lisp_Object targets;
  /* Vector parallel to TARGETS: for each target the exact bytes (a
     unibyte string) a requesting client receives, or nil when the
     target cannot be served.  Filled at own-selection time by
     pwayl_selection_convert_targets, so the source send listeners
     never have to run Lisp (they fire inside Wayland dispatch under
     block_input).  */
  Lisp_Object converted;
  /* Identity check for pwayl_selection_payload_live_p: distinguishes
     this payload from a later one that xmalloc happened to place at
     the same address.  */
  uintmax_t serial;
  enum pwayl_selection_kind kind;
  union
  {
    struct wl_data_source *clipboard;
    struct zwp_primary_selection_source_v1 *primary;
  } source;
  bool dnd_drop_performed;
  bool dnd_finished;
  bool dnd_cancelled;
  /* The action negotiated with the drop target, until then the one
     `pwayl-begin-drag' asked for.  */
  uint32_t dnd_action;
  struct pwayl_dnd_icon *dnd_icon;
  struct pwayl_selection_source_payload *next;
};

static void
pwayl_dnd_icon_destroy (struct pwayl_dnd_icon *icon)
{
  if (!icon)
    return;
  if (icon->viewport)
    wp_viewport_destroy (icon->viewport);
  if (icon->surface)
    wl_surface_destroy (icon->surface);
  if (icon->buffer)
    wl_buffer_destroy (icon->buffer);
  if (icon->map)
    munmap (icon->map, icon->map_size);
  xfree (icon);
}

static enum pwayl_selection_kind
pwayl_selection_kind (Lisp_Object selection)
{
  if (EQ (selection, intern_c_string ("CLIPBOARD")))
    return PWAYL_SELECTION_CLIPBOARD;
  if (EQ (selection, intern_c_string ("PRIMARY")))
    return PWAYL_SELECTION_PRIMARY;
  if (EQ (selection, intern_c_string ("XdndSelection")))
    return PWAYL_SELECTION_DND;
  return PWAYL_SELECTION_NONE;
}

static struct pwayl_selection_source_payload *
pwayl_selection_source_payload_create (struct pwayl_display_info *dpyinfo,
				    enum pwayl_selection_kind kind,
				    Lisp_Object selection,
				    Lisp_Object value,
				    Lisp_Object targets)
{
  static uintmax_t serial_counter;
  struct pwayl_selection_source_payload *payload = xmalloc (sizeof *payload);

  payload->dpyinfo = dpyinfo;
  payload->selection = selection;
  payload->value = value;
  payload->targets = targets;
  payload->converted = Qnil;
  payload->serial = ++serial_counter;
  payload->kind = kind;
  payload->source.clipboard = NULL;
  payload->dnd_drop_performed = false;
  payload->dnd_finished = false;
  payload->dnd_cancelled = false;
  payload->dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  payload->dnd_icon = NULL;
  payload->next = dpyinfo->selection_source_payloads;
  dpyinfo->selection_source_payloads = payload;
  return payload;
}

static void
pwayl_selection_source_payload_unlink
  (struct pwayl_selection_source_payload *payload)
{
  struct pwayl_display_info *dpyinfo = payload->dpyinfo;
  struct pwayl_selection_source_payload **link;

  if (!dpyinfo)
    return;

  for (link = &dpyinfo->selection_source_payloads; *link;
       link = &(*link)->next)
    if (*link == payload)
      {
	*link = payload->next;
	break;
      }
}

static void
pwayl_selection_source_payload_free
  (struct pwayl_selection_source_payload *payload)
{
  if (!payload)
    return;

  pwayl_selection_source_payload_unlink (payload);
  pwayl_dnd_icon_destroy (payload->dnd_icon);
  payload->dnd_icon = NULL;
  payload->selection = Qnil;
  payload->value = Qnil;
  payload->targets = Qnil;
  payload->converted = Qnil;
  xfree (payload);
}

static struct pwayl_selection_source_payload *
pwayl_selection_clipboard_payload (struct pwayl_display_info *dpyinfo,
				struct wl_data_source *source)
{
  for (struct pwayl_selection_source_payload *payload
	 = dpyinfo->selection_source_payloads;
       payload; payload = payload->next)
    if (payload->kind == PWAYL_SELECTION_CLIPBOARD
	&& payload->source.clipboard == source)
      return payload;
  return NULL;
}

static struct pwayl_selection_source_payload *
pwayl_selection_primary_payload (struct pwayl_display_info *dpyinfo,
			      struct zwp_primary_selection_source_v1 *source)
{
  for (struct pwayl_selection_source_payload *payload
	 = dpyinfo->selection_source_payloads;
       payload; payload = payload->next)
    if (payload->kind == PWAYL_SELECTION_PRIMARY
	&& payload->source.primary == source)
      return payload;
  return NULL;
}

static struct pwayl_selection_source_payload *
pwayl_selection_current_payload (struct pwayl_display_info *dpyinfo,
			      enum pwayl_selection_kind kind)
{
  if (kind == PWAYL_SELECTION_CLIPBOARD && dpyinfo->selection_source)
    return pwayl_selection_clipboard_payload (dpyinfo,
					      dpyinfo->selection_source);
  else if (kind == PWAYL_SELECTION_PRIMARY
	   && dpyinfo->primary_selection_source)
    return pwayl_selection_primary_payload
      (dpyinfo, dpyinfo->primary_selection_source);
  else if (kind == PWAYL_SELECTION_DND)
    return dpyinfo->dnd_selection_payload;

  return NULL;
}

static void
pwayl_selection_destroy_source_payload
  (struct pwayl_selection_source_payload *payload)
{
  struct pwayl_display_info *dpyinfo;

  if (!payload)
    return;

  dpyinfo = payload->dpyinfo;
  if (payload->kind == PWAYL_SELECTION_CLIPBOARD && payload->source.clipboard)
    {
      if (dpyinfo && dpyinfo->selection_source == payload->source.clipboard)
	dpyinfo->selection_source = NULL;
      wl_data_source_destroy (payload->source.clipboard);
      payload->source.clipboard = NULL;
    }
  else if (payload->kind == PWAYL_SELECTION_DND && payload->source.clipboard)
    {
      if (dpyinfo && dpyinfo->dnd_source == payload->source.clipboard)
	dpyinfo->dnd_source = NULL;
      wl_data_source_destroy (payload->source.clipboard);
      payload->source.clipboard = NULL;
    }
  else if (payload->kind == PWAYL_SELECTION_PRIMARY && payload->source.primary)
    {
      if (dpyinfo
	  && dpyinfo->primary_selection_source == payload->source.primary)
	dpyinfo->primary_selection_source = NULL;
      zwp_primary_selection_source_v1_destroy (payload->source.primary);
      payload->source.primary = NULL;
    }

  if (dpyinfo && dpyinfo->dnd_selection_payload == payload)
    dpyinfo->dnd_selection_payload = NULL;

  pwayl_selection_source_payload_free (payload);
}

static struct pwayl_offer_info *
pwayl_offer_info_create (void)
{
  struct pwayl_offer_info *info = xmalloc (sizeof *info);
  info->mimes = NULL;
  info->n_mimes = 0;
  info->cap_mimes = 0;
  info->best = PWAYL_N_RECEIVE_MIMES;
  info->source_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  info->action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  info->source_actions_seen = false;
  return info;
}

static void
pwayl_offer_info_free (struct pwayl_offer_info *info)
{
  if (!info)
    return;

  for (int i = 0; i < info->n_mimes; i++)
    xfree (info->mimes[i]);
  xfree (info->mimes);
  xfree (info);
}

static bool
pwayl_offer_info_has_mime (struct pwayl_offer_info *info, const char *mime)
{
  if (!info || !mime)
    return false;

  for (int i = 0; i < info->n_mimes; i++)
    if (!strcmp (info->mimes[i], mime))
      return true;

  return false;
}

static void
pwayl_offer_info_add_mime (struct pwayl_offer_info *info, const char *mime)
{
  if (!info || !mime || pwayl_offer_info_has_mime (info, mime))
    return;

  if (info->n_mimes == info->cap_mimes)
    {
      info->cap_mimes = info->cap_mimes ? info->cap_mimes * 2 : 8;
      info->mimes = xrealloc (info->mimes,
			      sizeof *info->mimes * info->cap_mimes);
    }
  info->mimes[info->n_mimes++] = xstrdup (mime);

  for (int i = 0; i < info->best && i < PWAYL_N_RECEIVE_MIMES; i++)
    if (!strcmp (mime, pwayl_receive_mimes[i]))
      {
	info->best = i;
	break;
      }
}

static const char *
pwayl_offer_best_mime (struct pwayl_offer_info *info)
{
  return info && info->best < PWAYL_N_RECEIVE_MIMES
    ? pwayl_receive_mimes[info->best] : NULL;
}

static void
pwayl_dnd_accept_offer (struct wl_data_offer *offer, uint32_t serial)
{
  struct pwayl_offer_info *info;
  const char *mime;
  uint32_t action;

  if (!offer)
    return;

  info = wl_data_offer_get_user_data (offer);
  mime = pwayl_offer_best_mime (info);
  action = (mime
	    && (!info->source_actions_seen
		|| (info->source_actions
		    & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)))
    ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
    : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;

  wl_data_offer_accept (offer, serial, mime);

  if (wl_data_offer_get_version (offer)
      >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
    wl_data_offer_set_actions (offer, action, action);
}

static bool
pwayl_dnd_offer_finishable_p (struct wl_data_offer *offer)
{
  struct pwayl_offer_info *info;

  if (!offer
      || wl_data_offer_get_version (offer)
	    < WL_DATA_OFFER_FINISH_SINCE_VERSION)
    return false;

  info = wl_data_offer_get_user_data (offer);
  return (pwayl_offer_best_mime (info)
	  && (info->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
	      || info->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE));
}

static int
pwayl_selection_timeout_ms_until (struct timespec deadline)
{
  struct timespec now = monotonic_coarse_timespec ();

  if (timespec_cmp (deadline, now) <= 0)
    return 0;

  struct timespec remaining = timespec_sub (deadline, now);
  if (remaining.tv_sec > INT_MAX / 1000)
    return INT_MAX;

  int ms = remaining.tv_sec * 1000 + remaining.tv_nsec / 1000000;
  return max (ms, 1);
}

static int
pwayl_selection_poll_fd_until (int fd, short events, struct timespec deadline)
{
  for (;;)
    {
      struct pollfd pfd = { .fd = fd, .events = events };
      int timeout = pwayl_selection_timeout_ms_until (deadline);

      if (timeout <= 0)
	return 0;

      int ready = poll (&pfd, 1, timeout);
      if (ready < 0 && errno == EINTR)
	continue;
      if (ready <= 0)
	return ready;

      return pfd.revents;
    }
}

static bool
pwayl_selection_errno_would_block_p (void)
{
  return (errno == EAGAIN
#if defined EWOULDBLOCK && EWOULDBLOCK != EAGAIN
	  || errno == EWOULDBLOCK
#endif
	  );
}

static bool
pwayl_write_bytes_to_fd_with_timeout (const char *bytes, ptrdiff_t left,
				   int fd, int timeout_ms)
{
  /* Source send callbacks run from the input path; bound writes so a
     stalled peer cannot wedge the Wayland event loop.  */
  struct timespec deadline
    = timespec_add (monotonic_coarse_timespec (),
		    make_timespec (timeout_ms / 1000,
				   (timeout_ms % 1000) * 1000000));
  int flags = fcntl (fd, F_GETFL, 0);

  if (flags >= 0)
    fcntl (fd, F_SETFL, flags | O_NONBLOCK);

  while (left > 0)
    {
      int revents = pwayl_selection_poll_fd_until (fd, POLLOUT, deadline);
      if (!(revents & POLLOUT))
	return false;

      ptrdiff_t chunk
	= min (left, (ptrdiff_t) PWAYL_SELECTION_WRITE_CHUNK_SIZE);
      ssize_t n = write (fd, bytes, chunk);

      if (n > 0)
	{
	  bytes += n;
	  left -= n;
	}
      else if (n < 0 && (errno == EINTR
			 || pwayl_selection_errno_would_block_p ()))
	continue;
      else
	return false;
    }

  return true;
}

static bool pwayl_selection_text_mime_p (const char *);
static Lisp_Object pwayl_selection_data_string (Lisp_Object);

/* Return the pre-converted bytes cached in PAYLOAD for the target
   named MIME, or nil.  Runs from source send listeners, so it must
   not call into Lisp (no allocation, no interning): compare MIME
   against the target symbols' names directly.  */

static Lisp_Object
pwayl_selection_cached_bytes (struct pwayl_selection_source_payload *payload,
			   const char *mime)
{
  if (!payload || !mime
      || !VECTORP (payload->targets) || !VECTORP (payload->converted))
    return Qnil;

  ptrdiff_t n = min (ASIZE (payload->targets), ASIZE (payload->converted));
  for (ptrdiff_t i = 0; i < n; i++)
    {
      Lisp_Object target = AREF (payload->targets, i);

      if (SYMBOLP (target)
	  && !strcmp (SSDATA (SYMBOL_NAME (target)), mime))
	return AREF (payload->converted, i);
    }

  return Qnil;
}

/* Serve a send request for PAYLOAD from the conversion cache and
   close FD.  This runs inside Wayland dispatch, normally under
   block_input (pwayl_read_socket and every wl_display_roundtrip
   dispatch pending events), where running Lisp is illegal: a
   selection converter could quit, signal, GC, or mutate buffers in
   the middle of redisplay.  The conversion therefore already happened
   at own-selection time (pwayl_selection_convert_targets); here we
   only write the cached bytes.  */

static void
pwayl_selection_send_cached (struct pwayl_selection_source_payload *payload,
			  const char *mime, int32_t fd)
{
  Lisp_Object data = pwayl_selection_cached_bytes (payload, mime);

  if (STRINGP (data))
    pwayl_write_bytes_to_fd_with_timeout (SSDATA (data), SBYTES (data), fd,
					  PWAYL_SELECTION_WRITE_TIMEOUT_MS);
  close (fd);
}

static bool
pwayl_selection_text_mime_p (const char *mime)
{
  return (mime
	  && (!strncmp (mime, "text/", 5)
	      || !strcmp (mime, "UTF8_STRING")
	      || !strcmp (mime, "STRING")
	      || !strcmp (mime, "TEXT")));
}

static const char *
pwayl_selection_target_mime (Lisp_Object target_type)
{
  if (!SYMBOLP (target_type))
    return NULL;

  return SSDATA (SYMBOL_NAME (target_type));
}

static bool
pwayl_selection_source_target_p (Lisp_Object target)
{
  const char *name;

  if (!SYMBOLP (target))
    return false;

  name = SSDATA (SYMBOL_NAME (target));
  return strchr (name, '/') || pwayl_selection_text_mime_p (name);
}

static Lisp_Object
pwayl_selection_converter_alist (void)
{
  Lisp_Object symbol = intern_c_string ("selection-converter-alist");
  Lisp_Object value = find_symbol_value (symbol);

  return BASE_EQ (value, Qunbound) ? Qnil : value;
}

static Lisp_Object
pwayl_selection_payload_target (Lisp_Object value, Lisp_Object target)
{
  if (!STRINGP (value))
    return Qnil;

  return Fget_text_property (make_fixnum (0), target, value);
}

static Lisp_Object
pwayl_selection_add_target (Lisp_Object target, Lisp_Object targets)
{
  if (pwayl_selection_source_target_p (target)
      && NILP (Fmemq (target, targets)))
    return Fcons (target, targets);
  return targets;
}

static Lisp_Object
pwayl_selection_targets_vector (Lisp_Object targets)
{
  Lisp_Object list = Fnreverse (targets);
  ptrdiff_t count = 0;

  for (Lisp_Object tail = list; CONSP (tail); tail = XCDR (tail))
    count++;

  Lisp_Object vector = make_vector (count, Qnil);
  ptrdiff_t i = 0;

  for (Lisp_Object tail = list; CONSP (tail); tail = XCDR (tail))
    ASET (vector, i++, XCAR (tail));

  return vector;
}

static Lisp_Object
pwayl_selection_source_targets (Lisp_Object selection, Lisp_Object value)
{
  Lisp_Object targets = Qnil;
  Lisp_Object alist = pwayl_selection_converter_alist ();

  FOR_EACH_TAIL_SAFE (alist)
    {
      Lisp_Object converter = XCAR (alist);
      Lisp_Object target, handler, predicate;

      if (!CONSP (converter) || !SYMBOLP (XCAR (converter)))
	continue;

      target = XCAR (converter);
      if (!pwayl_selection_source_target_p (target))
	continue;

      handler = XCDR (converter);
      predicate = Qnil;
      if (CONSP (handler))
	predicate = XCAR (handler);

      if (NILP (predicate)
	  || !NILP (safe_calln (predicate, selection, target, value)))
	targets = pwayl_selection_add_target (target, targets);
    }

  if (STRINGP (value))
    {
      Lisp_Object plist = Ftext_properties_at (make_fixnum (0), value);

      for (; CONSP (plist) && CONSP (XCDR (plist));
	   plist = XCDR (XCDR (plist)))
	if (STRINGP (XCAR (XCDR (plist))))
	  targets = pwayl_selection_add_target (XCAR (plist), targets);
    }

  return pwayl_selection_targets_vector (targets);
}

static Lisp_Object
pwayl_selection_data_string (Lisp_Object data)
{
  if (CONSP (data) && SYMBOLP (XCAR (data)))
    {
      data = XCDR (data);
      if (CONSP (data) && NILP (XCDR (data)))
	data = XCAR (data);
    }

  return STRINGP (data) ? data : Qnil;
}

static Lisp_Object
pwayl_selection_convert (Lisp_Object selection, Lisp_Object target,
		      Lisp_Object value, bool local_request)
{
  Lisp_Object handler
    = Fcdr (Fassq (target, pwayl_selection_converter_alist ()));
  Lisp_Object payload = pwayl_selection_payload_target (value, target);
  Lisp_Object converted;
  specpdl_ref count = SPECPDL_INDEX ();

  if (CONSP (handler))
    handler = XCDR (handler);

  specbind (Qinhibit_quit, Qt);

  if (!NILP (payload) && NILP (handler))
    converted = local_request ? payload : Fcons (target, payload);
  else if (!NILP (handler))
    converted = safe_calln (handler, selection,
			    local_request ? Qnil : target,
			    NILP (payload) ? value : payload);
  else
    converted = Qnil;

  return unbind_to (count, converted);
}

/* Convert VALUE to every target in TARGETS (a vector of target
   symbols) and encode the results to the exact bytes a requesting
   client receives; return a vector parallel to TARGETS of unibyte
   strings (nil where conversion failed).

   This runs when Emacs takes ownership of a selection, not when
   another client requests it: selection converters are arbitrary Lisp
   (`selection-converter-alist' is a documented extension point) and
   the send requests arrive inside Wayland dispatch under block_input,
   where Lisp must not run.  The cost is that the converted data is a
   snapshot from own-selection time -- for the string values
   `gui-set-selection' produces this is indistinguishable from the X
   model of converting lazily at request time.  */

static Lisp_Object
pwayl_selection_convert_targets (Lisp_Object selection, Lisp_Object value,
			      Lisp_Object targets)
{
  ptrdiff_t n = ASIZE (targets);
  Lisp_Object cache = make_vector (n, Qnil);

  for (ptrdiff_t i = 0; i < n; i++)
    {
      Lisp_Object target = AREF (targets, i);

      if (!SYMBOLP (target))
	continue;

      Lisp_Object data = pwayl_selection_data_string
	(pwayl_selection_convert (selection, target, value, false));

      if (!STRINGP (data))
	continue;

      if (STRING_MULTIBYTE (data))
	{
	  if (!pwayl_selection_text_mime_p (SSDATA (SYMBOL_NAME (target))))
	    continue;
	  data = Fencode_coding_string (data, Qutf_8, Qt, Qnil);
	}

      /* The text targets typically all convert to the same bytes;
	 share one string instead of caching a copy per target.  */
      for (ptrdiff_t j = 0; j < i; j++)
	{
	  Lisp_Object prev = AREF (cache, j);

	  if (STRINGP (prev) && SBYTES (prev) == SBYTES (data)
	      && !memcmp (SDATA (prev), SDATA (data), SBYTES (data)))
	    {
	      data = prev;
	      break;
	    }
	}

      ASET (cache, i, data);
    }

  return cache;
}

static Lisp_Object
pwayl_offer_targets (struct pwayl_offer_info *info)
{
  Lisp_Object targets;

  if (!info || info->n_mimes == 0)
    return Qnil;

  targets = make_vector (info->n_mimes, Qnil);
  for (int i = 0; i < info->n_mimes; i++)
    ASET (targets, i, intern_c_string (info->mimes[i]));
  return targets;
}

/* ==========================================================================
   wl_data_source -- we own the selection and serve it to others
   ========================================================================= */

static void
pwayl_source_target (void *data, struct wl_data_source *source,
		     const char *mime)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload ? payload->dpyinfo : NULL;

  if (payload && payload->kind == PWAYL_SELECTION_DND
      && dpyinfo && dpyinfo->dnd_source == source)
    pwayl_dnd_update_cursor (dpyinfo,
			     (mime ? payload->dnd_action
			      : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE));
}

/* The compositor asks us to write the selection to FD in format MIME.
   Dispatched under block_input; only the pre-converted cache may be
   touched here (see pwayl_selection_send_cached).  */
static void
pwayl_source_send (void *data, struct wl_data_source *source, const char *mime,
		int32_t fd)
{
  (void) source;

  pwayl_selection_send_cached (data, mime, fd);
}

/* Another client took the selection; we no longer own it.  */
static void
pwayl_source_cancelled (void *data, struct wl_data_source *source)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload ? payload->dpyinfo : NULL;

  if (payload && payload->kind == PWAYL_SELECTION_DND)
    {
      /* wlroots compositors also send this after dnd_finished, in the
	 same batch; a drop the target has finished is not cancelled.  */
      if (!payload->dnd_finished)
	payload->dnd_cancelled = true;
      payload->dnd_finished = true;
      if (dpyinfo && dpyinfo->dnd_source == source)
	dpyinfo->dnd_source = NULL;
      return;
    }

  if (dpyinfo && dpyinfo->selection_source == source)
    dpyinfo->selection_source = NULL;
  wl_data_source_destroy (source);
  if (payload)
    {
      payload->source.clipboard = NULL;
      pwayl_selection_source_payload_free (payload);
    }
}

static void
pwayl_source_dnd_drop_performed (void *data, struct wl_data_source *source)
{
  (void) source;

  struct pwayl_selection_source_payload *payload = data;

  if (payload && payload->kind == PWAYL_SELECTION_DND)
    payload->dnd_drop_performed = true;
}

static void
pwayl_source_dnd_finished (void *data, struct wl_data_source *source)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload ? payload->dpyinfo : NULL;

  if (payload && payload->kind == PWAYL_SELECTION_DND)
    {
      payload->dnd_finished = true;
      if (dpyinfo && dpyinfo->dnd_source == source)
	dpyinfo->dnd_source = NULL;
    }
  (void) source;
}

static void
pwayl_source_action (void *data, struct wl_data_source *source,
		     uint32_t action)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload ? payload->dpyinfo : NULL;

  if (payload && payload->kind == PWAYL_SELECTION_DND)
    {
      payload->dnd_action = action;
      if (dpyinfo && dpyinfo->dnd_source == source)
	pwayl_dnd_update_cursor (dpyinfo, action);
    }
}

static const struct wl_data_source_listener wl_data_source_listener = {
  .target = pwayl_source_target,
  .send = pwayl_source_send,
  .cancelled = pwayl_source_cancelled,
  .dnd_drop_performed = pwayl_source_dnd_drop_performed,
  .dnd_finished = pwayl_source_dnd_finished,
  .action = pwayl_source_action,
};

/* ==========================================================================
   zwp_primary_selection_source_v1 -- we own PRIMARY
   ========================================================================= */

static void
pwayl_primary_source_send (void *data,
			struct zwp_primary_selection_source_v1 *source,
			const char *mime, int32_t fd)
{
  (void) source;

  pwayl_selection_send_cached (data, mime, fd);
}

static void
pwayl_primary_source_cancelled
  (void *data, struct zwp_primary_selection_source_v1 *source)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload ? payload->dpyinfo : NULL;

  if (dpyinfo && dpyinfo->primary_selection_source == source)
    dpyinfo->primary_selection_source = NULL;
  zwp_primary_selection_source_v1_destroy (source);
  if (payload)
    {
      payload->source.primary = NULL;
      pwayl_selection_source_payload_free (payload);
    }
}

static const struct zwp_primary_selection_source_v1_listener
pwayl_primary_selection_source_listener = {
  .send = pwayl_primary_source_send,
  .cancelled = pwayl_primary_source_cancelled,
};

/* ==========================================================================
   wl_data_offer -- another client owns the selection; we read it
   ========================================================================= */

static void
pwayl_offer_offer (void *data, struct wl_data_offer *offer, const char *mime)
{
  struct pwayl_offer_info *info = data;

  pwayl_offer_info_add_mime (info, mime);
}

static void
pwayl_offer_source_actions (void *data, struct wl_data_offer *offer,
			 uint32_t actions)
{
  struct pwayl_offer_info *info = data;

  info->source_actions = actions;
  info->source_actions_seen = true;
}

static void
pwayl_offer_action (void *data, struct wl_data_offer *offer, uint32_t action)
{
  struct pwayl_offer_info *info = data;

  info->action = action;
}

static const struct wl_data_offer_listener wl_data_offer_listener = {
  .offer = pwayl_offer_offer,
  .source_actions = pwayl_offer_source_actions,
  .action = pwayl_offer_action,
};

/* Release OFFER and free the bookkeeping hung off it.  */
static void
pwayl_destroy_offer (struct wl_data_offer *offer)
{
  if (!offer)
    return;
  struct pwayl_offer_info *info = wl_data_offer_get_user_data (offer);
  pwayl_offer_info_free (info);
  wl_data_offer_destroy (offer);
}

static struct wl_data_offer *
pwayl_dnd_clear_state (struct pwayl_display_info *dpyinfo)
{
  struct wl_data_offer *offer = dpyinfo->dnd_offer;

  dpyinfo->dnd_offer = NULL;
  dpyinfo->dnd_frame = NULL;
  dpyinfo->dnd_drop_pending = false;

  return offer == dpyinfo->selection_offer ? NULL : offer;
}

static void
pwayl_dnd_clear (struct pwayl_display_info *dpyinfo)
{
  struct wl_data_offer *offer = pwayl_dnd_clear_state (dpyinfo);

  if (offer)
    pwayl_destroy_offer (offer);
}

static void
pwayl_primary_offer_offer (void *data,
			struct zwp_primary_selection_offer_v1 *offer,
			const char *mime)
{
  struct pwayl_offer_info *info = data;

  pwayl_offer_info_add_mime (info, mime);
}

static const struct zwp_primary_selection_offer_v1_listener
pwayl_primary_selection_offer_listener = {
  .offer = pwayl_primary_offer_offer,
};

static void
pwayl_destroy_primary_offer (struct zwp_primary_selection_offer_v1 *offer)
{
  if (!offer)
    return;
  struct pwayl_offer_info *info
    = zwp_primary_selection_offer_v1_get_user_data (offer);
  pwayl_offer_info_free (info);
  zwp_primary_selection_offer_v1_destroy (offer);
}

void
pwayl_selection_mark (struct pwayl_display_info *dpyinfo)
{
  for (struct pwayl_selection_source_payload *payload
	 = dpyinfo->selection_source_payloads;
       payload; payload = payload->next)
    {
      mark_object (payload->selection);
      mark_object (payload->value);
      mark_object (payload->targets);
      mark_object (payload->converted);
    }
}

/* Release the per-seat selection objects: the devices and every offer
   they introduced (including one caught between its data_offer event
   and the claiming selection/enter event).  Local sources and their
   payloads outlive the seat -- they are destroyed by their own
   cancellation listeners or by pwayl_selection_teardown.  Called when
   the compositor removes the seat and from teardown.  */
void
pwayl_selection_release_seat_devices (struct pwayl_display_info *dpyinfo)
{
  pwayl_dnd_clear (dpyinfo);

  if (dpyinfo->selection_offer)
    pwayl_destroy_offer (dpyinfo->selection_offer);
  dpyinfo->selection_offer = NULL;

  if (dpyinfo->pending_data_offer)
    pwayl_destroy_offer (dpyinfo->pending_data_offer);
  dpyinfo->pending_data_offer = NULL;

  if (dpyinfo->primary_selection_offer)
    pwayl_destroy_primary_offer (dpyinfo->primary_selection_offer);
  dpyinfo->primary_selection_offer = NULL;

  if (dpyinfo->pending_primary_offer)
    pwayl_destroy_primary_offer (dpyinfo->pending_primary_offer);
  dpyinfo->pending_primary_offer = NULL;

  if (dpyinfo->data_device)
    {
      if (wl_data_device_get_version (dpyinfo->data_device)
	  >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
	wl_data_device_release (dpyinfo->data_device);
      else
	wl_data_device_destroy (dpyinfo->data_device);
      dpyinfo->data_device = NULL;
    }

  if (dpyinfo->primary_selection_device)
    {
      zwp_primary_selection_device_v1_destroy
	(dpyinfo->primary_selection_device);
      dpyinfo->primary_selection_device = NULL;
    }
}

void
pwayl_selection_teardown (struct pwayl_display_info *dpyinfo)
{
  while (dpyinfo->selection_source_payloads)
    pwayl_selection_destroy_source_payload
      (dpyinfo->selection_source_payloads);

  dpyinfo->selection_source = NULL;
  dpyinfo->primary_selection_source = NULL;
  dpyinfo->dnd_source = NULL;
  dpyinfo->dnd_selection_payload = NULL;

  pwayl_selection_release_seat_devices (dpyinfo);
}

void
pwayl_selection_cancel_frame_dnd (struct pwayl_display_info *dpyinfo,
			       struct frame *f)
{
  if (dpyinfo->dnd_frame == f)
    pwayl_dnd_clear (dpyinfo);
}

/* ==========================================================================
   wl_data_device -- selection change notifications
   ========================================================================= */

static void
pwayl_dd_data_offer (void *data, struct wl_data_device *dd,
		  struct wl_data_offer *offer)
{
  struct pwayl_display_info *dpyinfo = data;

  /* A new offer is being introduced.  Attach bookkeeping and listen for its
     advertised MIME types; the offer becomes ours to track once a
     selection or enter event claims it.  Remember it meanwhile so
     teardown between the two events cannot leak it.  */
  struct pwayl_offer_info *info = pwayl_offer_info_create ();
  wl_data_offer_set_user_data (offer, info);
  wl_data_offer_add_listener (offer, &wl_data_offer_listener, info);
  dpyinfo->pending_data_offer = offer;
}

static void
pwayl_dd_selection (void *data, struct wl_data_device *dd,
		 struct wl_data_offer *offer)
{
  struct pwayl_display_info *dpyinfo = data;

  if (offer && dpyinfo->pending_data_offer == offer)
    dpyinfo->pending_data_offer = NULL;

  /* Replace the tracked clipboard offer (OFFER is NULL when the selection
     was cleared).  */
  if (dpyinfo->selection_offer && dpyinfo->selection_offer != offer)
    pwayl_destroy_offer (dpyinfo->selection_offer);
  dpyinfo->selection_offer = offer;
}

static void
pwayl_dd_enter (void *data, struct wl_data_device *dd, uint32_t serial,
	     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
	     struct wl_data_offer *offer)
{
  struct pwayl_display_info *dpyinfo = data;

  if (offer && dpyinfo->pending_data_offer == offer)
    dpyinfo->pending_data_offer = NULL;

  if (dpyinfo->dnd_offer != offer)
    pwayl_dnd_clear (dpyinfo);

  dpyinfo->dnd_offer = offer;
  dpyinfo->dnd_frame = pwayl_surface_to_frame (dpyinfo, surface);
  dpyinfo->dnd_serial = serial;
  dpyinfo->dnd_time = dpyinfo->last_user_time;
  dpyinfo->dnd_x = wl_fixed_to_int (x);
  dpyinfo->dnd_y = wl_fixed_to_int (y);
  dpyinfo->dnd_drop_pending = false;

  /* An Emacs-sourced drag refuses drops on our own frames unless the
     caller of `pwayl-begin-drag' allowed the current frame
     (mouse-drag-and-drop-region would otherwise insert twice).  */
  if (dpyinfo->dnd_source && !dpyinfo->dnd_allow_current_frame)
    {
      dpyinfo->dnd_frame = NULL;
      if (offer)
	{
	  wl_data_offer_accept (offer, serial, NULL);
	  if (wl_data_offer_get_version (offer)
	      >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
	    wl_data_offer_set_actions
	      (offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
	       WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
	}
      return;
    }

  pwayl_dnd_accept_offer (offer, serial);
}

static void
pwayl_dd_leave (void *data, struct wl_data_device *dd)
{
  struct pwayl_display_info *dpyinfo = data;

  /* A drop and its trailing leave can arrive in one dispatch batch,
     before pwayl_read_socket has handled the recorded drop.  Keep the
     offer and state alive; pwayl_selection_handle_pending_dnd tears
     them down once the drop is delivered.  */
  if (dpyinfo->dnd_drop_pending)
    return;

  pwayl_dnd_clear (dpyinfo);
}

static void
pwayl_dd_motion (void *data, struct wl_data_device *dd, uint32_t time,
	      wl_fixed_t x, wl_fixed_t y)
{
  struct pwayl_display_info *dpyinfo = data;

  dpyinfo->dnd_time = time;
  dpyinfo->dnd_x = wl_fixed_to_int (x);
  dpyinfo->dnd_y = wl_fixed_to_int (y);
}

static void
pwayl_dd_drop (void *data, struct wl_data_device *dd)
{
  struct pwayl_display_info *dpyinfo = data;

  if (dpyinfo->dnd_offer && dpyinfo->dnd_frame)
    dpyinfo->dnd_drop_pending = true;
}

static const struct wl_data_device_listener wl_data_device_listener = {
  .data_offer = pwayl_dd_data_offer,
  .enter = pwayl_dd_enter,
  .leave = pwayl_dd_leave,
  .motion = pwayl_dd_motion,
  .drop = pwayl_dd_drop,
  .selection = pwayl_dd_selection,
};

/* ==========================================================================
   zwp_primary_selection_device_v1 -- primary selection change notifications
   ========================================================================= */

static void
pwayl_primary_device_data_offer
  (void *data, struct zwp_primary_selection_device_v1 *device,
   struct zwp_primary_selection_offer_v1 *offer)
{
  struct pwayl_display_info *dpyinfo = data;

  struct pwayl_offer_info *info = pwayl_offer_info_create ();
  zwp_primary_selection_offer_v1_set_user_data (offer, info);
  zwp_primary_selection_offer_v1_add_listener
    (offer, &pwayl_primary_selection_offer_listener, info);
  dpyinfo->pending_primary_offer = offer;
}

static void
pwayl_primary_device_selection
  (void *data, struct zwp_primary_selection_device_v1 *device,
   struct zwp_primary_selection_offer_v1 *offer)
{
  struct pwayl_display_info *dpyinfo = data;

  if (offer && dpyinfo->pending_primary_offer == offer)
    dpyinfo->pending_primary_offer = NULL;

  if (dpyinfo->primary_selection_offer
      && dpyinfo->primary_selection_offer != offer)
    pwayl_destroy_primary_offer (dpyinfo->primary_selection_offer);
  dpyinfo->primary_selection_offer = offer;
}

static const struct zwp_primary_selection_device_v1_listener
pwayl_primary_selection_device_listener = {
  .data_offer = pwayl_primary_device_data_offer,
  .selection = pwayl_primary_device_selection,
};

/* Bind the data device to the seat once both are known.  Called from
   pwayl_term_init after the registry round-trip.  */
void
pwayl_selection_setup (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->seat)
    return;

  if (dpyinfo->data_device_manager && !dpyinfo->data_device)
    {
      dpyinfo->data_device
	= wl_data_device_manager_get_data_device (dpyinfo->data_device_manager,
						  dpyinfo->seat);
      if (dpyinfo->data_device)
	wl_data_device_add_listener (dpyinfo->data_device,
				     &wl_data_device_listener, dpyinfo);
    }

  if (dpyinfo->primary_selection_manager && !dpyinfo->primary_selection_device)
    {
      dpyinfo->primary_selection_device
	= zwp_primary_selection_device_manager_v1_get_device
	  (dpyinfo->primary_selection_manager, dpyinfo->seat);
      if (dpyinfo->primary_selection_device)
	zwp_primary_selection_device_v1_add_listener
	  (dpyinfo->primary_selection_device,
	   &pwayl_primary_selection_device_listener, dpyinfo);
    }
}

/* ==========================================================================
   Read the foreign clipboard into a Lisp string (blocks until the owning
   client finishes writing, with a timeout so a stuck peer cannot wedge us)
   ========================================================================= */

/* Free the buffer pointed to by *DATA (a char ** whose pointee is
   reallocated as it grows, so the unwind must go through the
   location, not a snapshot of the pointer).  */

static void
pwayl_free_growing_buffer_unwind (void *data)
{
  char **location = data;

  xfree (*location);
}

static Lisp_Object
pwayl_read_fd_as_string (int fd, bool text)
{
  /* Bound the total transfer time (a fixed deadline, not a per-poll
     budget, so a trickling owner cannot wedge the UI) and the total
     size (so a hostile owner cannot pin memory); both fail the read.  */
  enum { PWAYL_SELECTION_READ_MAX_BYTES = 64 * 1024 * 1024 };
  struct timespec deadline
    = timespec_add (monotonic_coarse_timespec (),
		    make_timespec (PWAYL_SELECTION_READ_TIMEOUT_MS / 1000,
				   (PWAYL_SELECTION_READ_TIMEOUT_MS % 1000)
				   * 1000000));
  ptrdiff_t size = 0, cap = 4096;
  specpdl_ref count = SPECPDL_INDEX ();
  char *buf = xmalloc (cap);
  Lisp_Object result = Qnil;

  /* xrealloc, make_unibyte_string and Fdecode_coding_string below can
     signal (memory_full); release the transfer buffer through the
     unwind so a signal mid-transfer cannot leak up to 64 MB.  */
  record_unwind_protect_ptr (pwayl_free_growing_buffer_unwind, &buf);

  for (;;)
    {
      int revents = pwayl_selection_poll_fd_until (fd, POLLIN, deadline);
      if (revents <= 0)
	break;				/* Timed out or error.  */
      if (size == cap)
	{
	  if (cap >= PWAYL_SELECTION_READ_MAX_BYTES)
	    break;			/* Unreasonably large; fail.  */
	  cap = min (cap * 2, (ptrdiff_t) PWAYL_SELECTION_READ_MAX_BYTES);
	  buf = xrealloc (buf, cap);
	}
      ssize_t n = read (fd, buf + size, cap - size);
      if (n < 0)
	{
	  if (errno == EINTR)
	    continue;
	  break;
	}
      if (n == 0)
	{
	  Lisp_Object raw = make_unibyte_string (buf, size);

	  /* EOF: the peer finished.  Decode text, but keep media bytes
	     literal so yank-media handlers can write or decode them.  */
	  result = text ? Fdecode_coding_string (raw, Qutf_8, Qt, Qnil) : raw;
	  break;
	}
      size += n;
    }

  return unbind_to (count, result);
}

static Lisp_Object
pwayl_read_data_offer_mime (struct pwayl_display_info *dpyinfo,
			 struct wl_data_offer *offer, const char *mime,
			 bool decode_text)
{
  if (!offer)
    return Qnil;

  struct pwayl_offer_info *info = wl_data_offer_get_user_data (offer);
  if (!info || !pwayl_offer_info_has_mime (info, mime))
    return Qnil;

  int fds[2];
  if (pipe2 (fds, O_CLOEXEC) != 0)
    return Qnil;

  /* A memory_full signal while reading (the transfer buffer can grow
     to 64 MB) must not leak the pipe fd.  */
  specpdl_ref count = SPECPDL_INDEX ();
  record_unwind_protect_int (close_file_unwind, fds[0]);

  wl_data_offer_receive (offer, mime, fds[1]);
  close (fds[1]);
  pwayl_display_info_flush (dpyinfo);

  Lisp_Object result = pwayl_read_fd_as_string
    (fds[0], decode_text && pwayl_selection_text_mime_p (mime));
  return unbind_to (count, result);
}

static Lisp_Object
pwayl_read_data_offer (struct pwayl_display_info *dpyinfo,
		    struct wl_data_offer *offer)
{
  struct pwayl_offer_info *info;
  const char *mime;

  if (!offer)
    return Qnil;

  info = wl_data_offer_get_user_data (offer);
  mime = pwayl_offer_best_mime (info);
  return mime ? pwayl_read_data_offer_mime (dpyinfo, offer, mime, true) : Qnil;
}

static Lisp_Object
pwayl_read_primary_offer_mime (struct pwayl_display_info *dpyinfo,
			    struct zwp_primary_selection_offer_v1 *offer,
			    const char *mime, bool decode_text)
{
  if (!offer)
    return Qnil;

  struct pwayl_offer_info *info
    = zwp_primary_selection_offer_v1_get_user_data (offer);
  if (!info || !pwayl_offer_info_has_mime (info, mime))
    return Qnil;

  int fds[2];
  if (pipe2 (fds, O_CLOEXEC) != 0)
    return Qnil;

  /* As in pwayl_read_data_offer_mime: do not leak the fd on a
     memory_full signal from the reader.  */
  specpdl_ref count = SPECPDL_INDEX ();
  record_unwind_protect_int (close_file_unwind, fds[0]);

  zwp_primary_selection_offer_v1_receive (offer, mime, fds[1]);
  close (fds[1]);
  pwayl_display_info_flush (dpyinfo);

  Lisp_Object result = pwayl_read_fd_as_string
    (fds[0], decode_text && pwayl_selection_text_mime_p (mime));
  return unbind_to (count, result);
}

/* The value of a drop onto one of our own frames from the drag this
   Emacs started.  Receiving it through the compositor would deadlock:
   our own send request arrives on the connection the pipe reader does
   not dispatch.  */

static Lisp_Object
pwayl_dnd_self_drop_value (struct pwayl_display_info *dpyinfo,
			   struct pwayl_offer_info *info)
{
  struct pwayl_selection_source_payload *payload
    = wl_data_source_get_user_data (dpyinfo->dnd_source);
  const char *mime = pwayl_offer_best_mime (info);
  Lisp_Object data = pwayl_selection_cached_bytes (payload, mime);

  if (!STRINGP (data))
    return Qnil;
  return (pwayl_selection_text_mime_p (mime)
	  ? Fdecode_coding_string (data, Qutf_8, Qt, Qnil) : data);
}

void
pwayl_selection_handle_pending_dnd (struct pwayl_display_info *dpyinfo)
{
  if (!dpyinfo->dnd_drop_pending || !dpyinfo->dnd_offer)
    return;

  struct wl_data_offer *offer = dpyinfo->dnd_offer;
  struct pwayl_offer_info *info = wl_data_offer_get_user_data (offer);
  struct frame *frame = dpyinfo->dnd_frame;
  Time time = dpyinfo->dnd_time;
  int x = dpyinfo->dnd_x;
  int y = dpyinfo->dnd_y;
  bool finishable;

  pwayl_dnd_accept_offer (offer, dpyinfo->dnd_serial);
  finishable = pwayl_dnd_offer_finishable_p (offer);
  /* Read with dnd_offer still set, so a signal (memory_full) here leaves
     OFFER reachable for teardown rather than orphaning it.  */
  Lisp_Object value = (dpyinfo->dnd_source
		       ? pwayl_dnd_self_drop_value (dpyinfo, info)
		       : pwayl_read_data_offer (dpyinfo, offer));
  Lisp_Object kind = (info && info->best == 0
		      ? intern_c_string ("uri") : intern_c_string ("text"));
  if (finishable && !NILP (value))
    wl_data_offer_finish (offer);

  /* Nulls the dnd_* fields and destroys OFFER unless it is the shared
     selection offer.  */
  pwayl_dnd_clear (dpyinfo);

  if (!NILP (value))
    {
      dpyinfo->dnd_drop_count++;
      pwayl_enqueue_drag_n_drop (frame, time, x, y, Fcons (kind, value));
    }
}

/* ==========================================================================
   Outbound drag-and-drop
   ========================================================================= */

static bool
pwayl_dnd_symbol_action (Lisp_Object action, uint32_t *pwayl_action)
{
  if (NILP (action)
      || EQ (action, intern_c_string ("XdndActionCopy"))
      /* Wayland has no link action; a copy is the closest a target
	 can do.  */
      || EQ (action, intern_c_string ("XdndActionLink")))
    {
      *pwayl_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
      return true;
    }

  if (EQ (action, intern_c_string ("XdndActionMove")))
    {
      *pwayl_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
      return true;
    }

  if (EQ (action, intern_c_string ("XdndActionAsk")))
    {
      *pwayl_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
      return true;
    }

  *pwayl_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  return false;
}

static uint32_t
pwayl_dnd_actions_from_lisp (Lisp_Object action)
{
  uint32_t pwayl_action;

  if (NILP (action) || SYMBOLP (action))
    {
      if (pwayl_dnd_symbol_action (action, &pwayl_action))
	return pwayl_action;
      signal_error ("Wayland drag-and-drop action is not supported",
		    action);
      return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }

  if (CONSP (action))
    {
      Lisp_Object tail = action;
      uint32_t actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;

      CHECK_LIST (action);
      FOR_EACH_TAIL (tail)
	{
	  Lisp_Object item = XCAR (tail);
	  Lisp_Object symbol;

	  CHECK_CONS (item);
	  symbol = XCAR (item);
	  CHECK_SYMBOL (symbol);
	  CHECK_STRING (XCDR (item));

	  if (pwayl_dnd_symbol_action (symbol, &pwayl_action))
	    actions |= pwayl_action;
	}
      CHECK_LIST_END (tail, action);

      if (actions != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE)
	return actions;
      signal_error ("Wayland drag-and-drop action is not supported",
		    action);
      return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }

  signal_error ("Invalid drag-and-drop action", action);
  return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static uint32_t
pwayl_dnd_first_action (uint32_t actions)
{
  if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
  if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
  if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
  return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static Lisp_Object
pwayl_dnd_action_symbol (uint32_t action)
{
  switch (action)
    {
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY:
      return intern_c_string ("XdndActionCopy");
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE:
      return intern_c_string ("XdndActionMove");
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK:
      return intern_c_string ("XdndActionAsk");
    default:
      return Qnil;
    }
}

static Lisp_Object
pwayl_dnd_targets_vector (Lisp_Object targets)
{
  Lisp_Object tail = targets;
  ptrdiff_t count = 0;

  CHECK_LIST (targets);
  FOR_EACH_TAIL (tail)
    {
      CHECK_STRING (XCAR (tail));
      if (++count > 2048)
	error ("Too many targets");
    }
  CHECK_LIST_END (tail, targets);

  Lisp_Object vector = make_vector (count, Qnil);
  ptrdiff_t i = 0;
  for (tail = targets; CONSP (tail); tail = XCDR (tail), i++)
    ASET (vector, i, intern_c_string (SSDATA (XCAR (tail))));

  return vector;
}

/* Whether PAYLOAD (captured before Lisp last ran) is still a live
   payload with the identity it had when SERIAL was recorded.  The
   drag wait loop runs timers and process filters -- arbitrary Lisp --
   which can free a payload (`gui-set-selection' on XdndSelection
   replaces it; `delete-terminal' tears every payload down along with
   its display info), so captured payload pointers must be re-resolved
   through the registry before every dereference.  Comparing SERIAL
   guards against the freed block being recycled for a new payload at
   the same address.  Only pointer values are compared until the
   payload is proven live.  */

static bool
pwayl_selection_payload_live_p (struct pwayl_selection_source_payload *payload,
			     uintmax_t serial)
{
  for (struct pwayl_display_info *dpyinfo = x_display_list; dpyinfo;
       dpyinfo = dpyinfo->next)
    for (struct pwayl_selection_source_payload *p
	   = dpyinfo->selection_source_payloads;
	 p; p = p->next)
      if (p == payload)
	return p->serial == serial;

  return false;
}

/* A payload reference an unwind handler can hold safely: the payload
   is re-resolved through the registry at unwind time instead of being
   dereferenced.  Heap-allocated because the specpdl slot holds a
   single pointer; the unwind frees it (unwinds run exactly once, on
   both the normal and the non-local exit path).  */

struct pwayl_dnd_payload_ref
{
  struct pwayl_selection_source_payload *payload;
  uintmax_t serial;
};

static struct pwayl_dnd_payload_ref *
pwayl_dnd_payload_ref_create (struct pwayl_selection_source_payload *payload)
{
  struct pwayl_dnd_payload_ref *ref = xmalloc (sizeof *ref);

  ref->payload = payload;
  ref->serial = payload->serial;
  return ref;
}

static void
pwayl_dnd_destroy_payload_ref_unwind (void *data)
{
  struct pwayl_dnd_payload_ref *ref = data;

  if (pwayl_selection_payload_live_p (ref->payload, ref->serial))
    pwayl_selection_destroy_source_payload (ref->payload);
  xfree (ref);
}

/* A file descriptor for SIZE bytes of shared memory, or -1.  */

static int
pwayl_dnd_icon_fd (size_t size)
{
  int fd = -1;

#ifdef MFD_CLOEXEC
  fd = memfd_create ("emacs-drag-icon", MFD_CLOEXEC);
#endif
  if (fd < 0)
    {
      static const char suffix[] = "/emacs-drag-icon-XXXXXX";
      const char *dir = getenv ("XDG_RUNTIME_DIR");
      char name[256];

      if (!dir || strlen (dir) + sizeof suffix > sizeof name)
	return -1;
      strcpy (name, dir);
      strcat (name, suffix);
      fd = mkostemp (name, O_CLOEXEC);
      if (fd < 0)
	return -1;
      unlink (name);
    }
  if (ftruncate (fd, size) != 0)
    {
      emacs_close (fd);
      return -1;
    }
  return fd;
}

/* A drag icon showing F's pixels in the frame rectangle X, Y, WIDTH,
   HEIGHT, its top-left corner OFFSET_X, OFFSET_Y from the pointer
   hotspot; NULL if they cannot be read.  */

static struct pwayl_dnd_icon *
pwayl_dnd_icon_from_rect (struct frame *f, int x, int y, int width, int height,
			  int offset_x, int offset_y)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_frame_output *out = FRAME_WL_OUTPUT (f);
  struct pwayl_damage_rect rect;
  struct wl_shm_pool *pool = NULL;
  struct pwayl_dnd_icon *icon;
  ptrdiff_t stride;
  size_t size;
  int fd;

  if (!out
      || !pwayl_logical_rect_to_device_rect (out, &rect, x, y, width, height))
    return NULL;
  stride = (ptrdiff_t) rect.width * 4;
  size = stride * rect.height;
  if (size > INT32_MAX)
    return NULL;

  icon = xzalloc (sizeof *icon);
  fd = pwayl_dnd_icon_fd (size);
  if (fd >= 0)
    {
      void *map = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

      if (map != MAP_FAILED)
	{
	  icon->map = map;
	  icon->map_size = size;
	  pool = wl_shm_create_pool (dpyinfo->shm, fd, (int32_t) size);
	}
      emacs_close (fd);
    }
  if (pool)
    {
      icon->buffer = wl_shm_pool_create_buffer (pool, 0, rect.width,
						rect.height, (int32_t) stride,
						WL_SHM_FORMAT_ARGB8888);
      wl_shm_pool_destroy (pool);
      icon->surface = wl_compositor_create_surface (dpyinfo->compositor);
    }
  if (!icon->buffer || !icon->surface
      || !pwayl_read_frame_pixels (f, &rect, icon->map, stride))
    {
      pwayl_dnd_icon_destroy (icon);
      return NULL;
    }

  /* Translucent, so the drop target underneath stays readable; the
     channels are premultiplied and scale together.  */
  unsigned char *pixels = icon->map;
  for (size_t i = 0; i < size; i++)
    pixels[i] = pixels[i] * 3 / 4;

  icon->offset_x = offset_x;
  icon->offset_y = offset_y;
  if (dpyinfo->viewporter)
    {
      icon->viewport = wp_viewporter_get_viewport (dpyinfo->viewporter,
						   icon->surface);
      if (icon->viewport)
	wp_viewport_set_destination (icon->viewport, width, height);
    }
  else
    {
      int scale = pwayl_surface_buffer_scale (out);

      if (scale > 1 && rect.width % scale == 0 && rect.height % scale == 0
	  && (wl_surface_get_version (icon->surface)
	      >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION))
	wl_surface_set_buffer_scale (icon->surface, scale);
    }
  return icon;
}

/* The glyph row of F under the pointer position PX, PY as a frame
   rectangle; false if the pointer is not over text.  */

static bool
pwayl_dnd_row_under_pointer (struct frame *f, int px, int py, int *x, int *y,
			     int *width, int *height)
{
  enum window_part part;
  Lisp_Object window
    = window_from_coordinates (f, px, py, &part, false, false, false);
  struct window *w;
  struct glyph_row *row, *end;
  int box_x, box_y, box_width, box_height, wy;

  if (!WINDOWP (window) || part != ON_TEXT)
    return false;
  w = XWINDOW (window);
  if (!w->current_matrix)
    return false;

  wy = FRAME_TO_WINDOW_PIXEL_Y (w, py);
  end = MATRIX_BOTTOM_TEXT_ROW (w->current_matrix, w);
  for (row = MATRIX_FIRST_TEXT_ROW (w->current_matrix); row < end; row++)
    if (row->enabled_p && row->y <= wy && wy < MATRIX_ROW_BOTTOM_Y (row))
      break;
  if (row >= end || row->pixel_width <= 0 || row->height <= 0)
    return false;

  window_box (w, TEXT_AREA, &box_x, &box_y, &box_width, &box_height);
  *x = box_x;
  *y = WINDOW_TO_FRAME_PIXEL_Y (w, row->y);
  *width = min (row->pixel_width, box_width);
  *height = row->height;
  return true;
}

/* The visible tooltip frame shown on F, or NULL.  */

static struct frame *
pwayl_dnd_tooltip_frame (struct frame *f)
{
  Lisp_Object tail, frame;

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *tip = XFRAME (frame);

      if (FRAME_WAYLAND_P (tip) && FRAME_TOOLTIP_P (tip)
	  && FRAME_VISIBLE_P (tip) && FRAME_PARENT_FRAME (tip) == f)
	return tip;
    }
  return NULL;
}

/* A drag icon for a drag from F, positioned so that it appears to lift
   off in place: the tooltip shown on F if FOLLOW_TOOLTIP, which is
   then hidden, as X moves it along with the pointer instead; else the
   glyph row under the pointer.  NULL when there is neither.  */

static struct pwayl_dnd_icon *
pwayl_dnd_make_icon (struct frame *f, bool follow_tooltip)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  int px = dpyinfo->pointer_x, py = dpyinfo->pointer_y;
  struct frame *tip;
  struct pwayl_dnd_icon *icon;
  int x, y, width, height;

  if (!dpyinfo->shm || !dpyinfo->compositor || dpyinfo->pointer_focus != f)
    return NULL;

  tip = follow_tooltip ? pwayl_dnd_tooltip_frame (f) : NULL;
  if (tip)
    {
      icon = pwayl_dnd_icon_from_rect (tip, 0, 0, FRAME_PIXEL_WIDTH (tip),
				       FRAME_PIXEL_HEIGHT (tip),
				       tip->left_pos - px, tip->top_pos - py);
      if (icon)
	{
	  FRAME_TERMINAL (tip)->frame_visible_invisible_hook (tip, false);
	  return icon;
	}
    }

  if (!pwayl_dnd_row_under_pointer (f, px, py, &x, &y, &width, &height))
    return NULL;
  return pwayl_dnd_icon_from_rect (f, x, y, width, height, x - px, y - py);
}

/* Show ICON's pixels, once start_drag has given its surface the
   drag-icon role.  */

static void
pwayl_dnd_icon_commit (struct pwayl_dnd_icon *icon)
{
  struct wl_surface *surface = icon->surface;

  if (wl_surface_get_version (surface) >= WL_SURFACE_OFFSET_SINCE_VERSION)
    {
      wl_surface_attach (surface, icon->buffer, 0, 0);
      wl_surface_offset (surface, icon->offset_x, icon->offset_y);
    }
  else
    wl_surface_attach (surface, icon->buffer, icon->offset_x,
		       icon->offset_y);
  wl_surface_damage (surface, 0, 0, INT32_MAX, INT32_MAX);
  wl_surface_commit (surface);
}

/* The compositor consumes the button release that ends a drag, so
   clear the grab bit the press set, and put back the cursor of the
   frame under the pointer, if any.  DATA is the display info,
   re-resolved through the display list in case `delete-terminal'
   freed it.  */

static void
pwayl_dnd_end_unwind (void *data)
{
  for (struct pwayl_display_info *dpyinfo = x_display_list; dpyinfo;
       dpyinfo = dpyinfo->next)
    if (dpyinfo == data)
      {
	struct frame *f = dpyinfo->pointer_focus;

	dpyinfo->grabbed = 0;
	if (f && FRAME_LIVE_P (f) && FRAME_WL_OUTPUT (f))
	  FRAME_RIF (f)->define_frame_cursor
	    (f, FRAME_WL_OUTPUT (f)->current_cursor);
      }
}

/* Whether the drag wait should give up: NOW is past the grace period
   that begins when the drop has been performed (the target may never
   finish) or when the button is no longer held (the compositor did not
   take the drag).  *DEADLINE records the end of that period.  */

static bool
pwayl_dnd_wait_timed_out_p (bool mouse_grabbed, bool drop_performed,
			    struct timespec now, struct timespec *deadline)
{
  if (mouse_grabbed && !drop_performed)
    return false;
  if (!timespec_valid_p (*deadline))
    *deadline
      = timespec_add (now,
		      make_timespec (PWAYL_SELECTION_DND_RELEASE_TIMEOUT_MS
				     / 1000,
				     (PWAYL_SELECTION_DND_RELEASE_TIMEOUT_MS
				      % 1000) * 1000000));
  return timespec_cmp (*deadline, now) <= 0;
}

/* ==========================================================================
   Emacs-facing primitives (driven by term/pwayl-win.el)
   ========================================================================= */

/* Return the display info for the Wayland frame FRAME, else for the
   selected frame, else the first connection; NULL if there is none.  */
static struct pwayl_display_info *
pwayl_selection_display_info (Lisp_Object frame)
{
  if (FRAMEP (frame) && FRAME_LIVE_P (XFRAME (frame))
      && FRAME_WAYLAND_P (XFRAME (frame)))
    return FRAME_DISPLAY_INFO (XFRAME (frame));
  if (FRAME_WAYLAND_P (SELECTED_FRAME ()))
    return FRAME_DISPLAY_INFO (SELECTED_FRAME ());
  return x_display_list;
}

DEFUN ("pwayl-own-selection-internal", Fwl_own_selection_internal,
       Swl_own_selection_internal, 2, 3, 0,
       doc: /* Assert ownership of SELECTION with value VALUE.
SELECTION is a symbol, typically `PRIMARY' or `CLIPBOARD'.  VALUE is any
selection value that `selection-converter-alist' can convert to Wayland MIME
byte streams.  FRAME is the frame whose display should own the selection;
it defaults to the selected frame.  Selections other than `PRIMARY',
`CLIPBOARD' and `XdndSelection' have no Wayland representation; for those
this function does nothing and returns nil.  */)
  (Lisp_Object selection, Lisp_Object value, Lisp_Object frame)
{
  struct pwayl_display_info *dpyinfo;
  enum pwayl_selection_kind kind;
  Lisp_Object targets, converted;

  CHECK_SYMBOL (selection);

  dpyinfo = pwayl_selection_display_info (frame);
  kind = pwayl_selection_kind (selection);
  if (!dpyinfo || kind == PWAYL_SELECTION_NONE)
    /* Do not pretend to own selections we cannot represent.  */
    return Qnil;

  targets = pwayl_selection_source_targets (selection, value);
  /* Convert VALUE for every offered target now, at Lisp level, so the
     send listeners never run converter Lisp from inside Wayland
     dispatch (see pwayl_selection_convert_targets).  */
  converted = pwayl_selection_convert_targets (selection, value, targets);

  block_input ();
  if (kind == PWAYL_SELECTION_DND)
    {
      if (dpyinfo->dnd_selection_payload)
	pwayl_selection_destroy_source_payload
	  (dpyinfo->dnd_selection_payload);
      dpyinfo->dnd_selection_payload = pwayl_selection_source_payload_create
	(dpyinfo, PWAYL_SELECTION_DND, selection, value, targets);
      dpyinfo->dnd_selection_payload->converted = converted;
    }
  else if (kind == PWAYL_SELECTION_CLIPBOARD
      && dpyinfo->data_device && dpyinfo->data_device_manager)
    {
      struct wl_data_source *source;
      struct pwayl_selection_source_payload *payload;

      /* Create the self-tracked payload before the source, so a non-local
	 exit inside payload creation cannot orphan the source proxy.  */
      payload = pwayl_selection_source_payload_create
	(dpyinfo, PWAYL_SELECTION_CLIPBOARD, selection, value, targets);
      payload->converted = converted;

      source = wl_data_device_manager_create_data_source
	(dpyinfo->data_device_manager);
      if (source)
	{
	  payload->source.clipboard = source;
	  wl_data_source_add_listener (source, &wl_data_source_listener,
				       payload);
	  for (int i = 0; i < ASIZE (targets); i++)
	    wl_data_source_offer
	      (source, SSDATA (SYMBOL_NAME (AREF (targets, i))));

	  dpyinfo->selection_source = source;
	  wl_data_device_set_selection (dpyinfo->data_device, source,
					dpyinfo->last_serial);
	  pwayl_display_info_flush (dpyinfo);
	}
      else
	pwayl_selection_destroy_source_payload (payload);
    }
  else if (kind == PWAYL_SELECTION_PRIMARY
	   && dpyinfo->primary_selection_device
	   && dpyinfo->primary_selection_manager)
    {
      struct zwp_primary_selection_source_v1 *source;
      struct pwayl_selection_source_payload *payload;

      /* Create the self-tracked payload before the source, so a non-local
	 exit inside payload creation cannot orphan the source proxy.  */
      payload = pwayl_selection_source_payload_create
	(dpyinfo, PWAYL_SELECTION_PRIMARY, selection, value, targets);
      payload->converted = converted;

      source = zwp_primary_selection_device_manager_v1_create_source
	(dpyinfo->primary_selection_manager);
      if (source)
	{
	  payload->source.primary = source;
	  zwp_primary_selection_source_v1_add_listener
	    (source, &pwayl_primary_selection_source_listener, payload);
	  for (int i = 0; i < ASIZE (targets); i++)
	    zwp_primary_selection_source_v1_offer
	      (source, SSDATA (SYMBOL_NAME (AREF (targets, i))));

	  dpyinfo->primary_selection_source = source;
	  zwp_primary_selection_device_v1_set_selection
	    (dpyinfo->primary_selection_device, source, dpyinfo->last_serial);
	  pwayl_display_info_flush (dpyinfo);
	}
      else
	pwayl_selection_destroy_source_payload (payload);
    }
  unblock_input ();

  return value;
}

DEFUN ("pwayl-get-selection-internal", Fwl_get_selection_internal,
       Swl_get_selection_internal, 2, 4, 0,
       doc: /* Return the value of SELECTION as TARGET-TYPE.
If we own SELECTION, return our value directly; otherwise read it from the
owning client (this blocks until the transfer completes).  Data read from
another client is returned as the raw transferred bytes with a
`foreign-selection' text property; `gui-get-selection' decodes such
strings (Wayland text is UTF-8 in practice).  TIME-STAMP and TERMINAL are
accepted for compatibility.  */)
  (Lisp_Object selection, Lisp_Object target_type, Lisp_Object time_stamp,
   Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);
  enum pwayl_selection_kind kind;

  CHECK_SYMBOL (selection);
  CHECK_SYMBOL (target_type);
  if (!dpyinfo)
    return Qnil;
  kind = pwayl_selection_kind (selection);
  if (kind == PWAYL_SELECTION_NONE)
    return Qnil;

  if (EQ (target_type, intern_c_string ("TARGETS")))
    {
      if (kind == PWAYL_SELECTION_CLIPBOARD)
	{
	  struct pwayl_selection_source_payload *payload
	    = pwayl_selection_current_payload (dpyinfo, kind);
	  if (payload)
	    return payload->targets;
	  if (dpyinfo->selection_offer)
	    return pwayl_offer_targets
	      (wl_data_offer_get_user_data (dpyinfo->selection_offer));
	}
      else if (kind == PWAYL_SELECTION_PRIMARY)
	{
	  struct pwayl_selection_source_payload *payload
	    = pwayl_selection_current_payload (dpyinfo, kind);
	  if (payload)
	    return payload->targets;
	  if (dpyinfo->primary_selection_offer)
	    return pwayl_offer_targets
	      (zwp_primary_selection_offer_v1_get_user_data
	       (dpyinfo->primary_selection_offer));
	}
      else if (kind == PWAYL_SELECTION_DND)
	{
	  struct pwayl_selection_source_payload *payload
	    = pwayl_selection_current_payload (dpyinfo, kind);
	  if (payload)
	    return payload->targets;
	}
      return Qnil;
    }

  /* We own it: convert our own value without a Wayland round-trip.  */
  struct pwayl_selection_source_payload *payload
    = pwayl_selection_current_payload (dpyinfo, kind);
  if (payload)
    return pwayl_selection_data_string
      (pwayl_selection_convert (selection, target_type, payload->value, true));

  if (kind == PWAYL_SELECTION_DND)
    return Qnil;

  Lisp_Object result;
  const char *mime = pwayl_selection_target_mime (target_type);
  if (!mime)
    return Qnil;

  block_input ();
  if (kind == PWAYL_SELECTION_CLIPBOARD)
    result = pwayl_read_data_offer_mime (dpyinfo, dpyinfo->selection_offer,
					 mime, false);
  else
    result = pwayl_read_primary_offer_mime (dpyinfo,
					    dpyinfo->primary_selection_offer,
					    mime, false);
  unblock_input ();

  /* Mark foreign data so `gui-get-selection' decodes it according to
     `selection-coding-system' (the pgtk/X model); the bytes are
     returned here exactly as transferred.  */
  if (STRINGP (result) && SCHARS (result) > 0)
    Fput_text_property (make_fixnum (0), make_fixnum (SCHARS (result)),
			Qforeign_selection, target_type, result);
  return result;
}

DEFUN ("pwayl-disown-selection-internal", Fwl_disown_selection_internal,
       Swl_disown_selection_internal, 1, 3, 0,
       doc: /* Give up ownership of SELECTION.
TIME-OBJECT and TERMINAL are accepted for compatibility.  */)
  (Lisp_Object selection, Lisp_Object time_object, Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);
  enum pwayl_selection_kind kind;

  CHECK_SYMBOL (selection);
  kind = pwayl_selection_kind (selection);
  if (!dpyinfo || kind == PWAYL_SELECTION_NONE)
    return Qnil;

  block_input ();
  if (kind == PWAYL_SELECTION_CLIPBOARD
      && dpyinfo->data_device && dpyinfo->selection_source)
    {
      wl_data_device_set_selection (dpyinfo->data_device, NULL,
				    dpyinfo->last_serial);
      dpyinfo->selection_source = NULL;
      pwayl_display_info_flush (dpyinfo);
    }
  else if (kind == PWAYL_SELECTION_PRIMARY
	   && dpyinfo->primary_selection_device
	   && dpyinfo->primary_selection_source)
    {
      zwp_primary_selection_device_v1_set_selection
	(dpyinfo->primary_selection_device, NULL, dpyinfo->last_serial);
      dpyinfo->primary_selection_source = NULL;
      pwayl_display_info_flush (dpyinfo);
    }
  else if (kind == PWAYL_SELECTION_DND && dpyinfo->dnd_selection_payload)
    pwayl_selection_destroy_source_payload (dpyinfo->dnd_selection_payload);
  unblock_input ();

  return Qt;
}

DEFUN ("pwayl-selection-owner-p", Fwl_selection_owner_p, Swl_selection_owner_p,
       0, 2, 0,
       doc: /* Whether this Emacs owns SELECTION.  */)
  (Lisp_Object selection, Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);

  if (NILP (selection))
    selection = intern_c_string ("PRIMARY");
  if (!dpyinfo)
    return Qnil;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_CLIPBOARD
      && dpyinfo->selection_source)
    return Qt;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_PRIMARY
      && dpyinfo->primary_selection_source)
    return Qt;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_DND
      && dpyinfo->dnd_selection_payload)
    return Qt;
  return Qnil;
}

DEFUN ("pwayl-selection-exists-p", Fwl_selection_exists_p,
       Swl_selection_exists_p, 0, 2, 0,
       doc: /* Whether there is an owner for SELECTION.  */)
  (Lisp_Object selection, Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);

  if (NILP (selection))
    selection = intern_c_string ("PRIMARY");
  if (!dpyinfo)
    return Qnil;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_CLIPBOARD
      && (dpyinfo->selection_source || dpyinfo->selection_offer))
    return Qt;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_PRIMARY
      && (dpyinfo->primary_selection_source
	  || dpyinfo->primary_selection_offer))
    return Qt;
  if (pwayl_selection_kind (selection) == PWAYL_SELECTION_DND
      && dpyinfo->dnd_selection_payload)
    return Qt;
  return Qnil;
}

DEFUN ("pwayl-begin-drag", Fwayland_begin_drag, Swayland_begin_drag,
       1, 6, 0,
       doc: /* Begin dragging the local `XdndSelection' from FRAME.
TARGETS is a list of MIME or legacy DnD target names to offer.  ACTION
is one of `XdndActionCopy', `XdndActionMove', `XdndActionAsk',
`XdndActionLink', or a list of action-description conses using those
symbols; Wayland has no link action, so `XdndActionLink' is offered as
a copy.  Return the action selected by the Wayland drop target, or nil
if the drag is cancelled.

Unless ALLOW-CURRENT-FRAME or RETURN-FRAME is non-nil, drops on this
Emacs's own frames are refused for the duration of the drag.  Wayland
cannot return the pointer to Emacs before the drag ends, so a non-nil
RETURN-FRAME lets such a drop through instead, as a `drag-n-drop'
event.  If FOLLOW-TOOLTIP is non-nil and a tooltip is shown on FRAME,
it becomes the icon that follows the pointer during the drag; otherwise
the glyph row under the pointer does.  */)
  (Lisp_Object targets, Lisp_Object action, Lisp_Object frame,
   Lisp_Object return_frame, Lisp_Object allow_current_frame,
   Lisp_Object follow_tooltip)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct pwayl_selection_source_payload *local_payload;
  struct pwayl_selection_source_payload *payload;
  struct wl_data_source *source;
  Lisp_Object dnd_selection, dnd_value, converted;
  Lisp_Object target_vector;
  Lisp_Object result, wait_cell;
  uint32_t actions;
  uintmax_t payload_serial;
  specpdl_ref count;
  struct timespec deadline = invalid_timespec ();

  if (!FRAME_WAYLAND_P (f) || !FRAME_WL_SURFACE (f))
    error ("Frame must be a visible Wayland frame");
  if (!FRAME_VISIBLE_P (f))
    error ("Frame must be visible");

  if (!dpyinfo->data_device || !dpyinfo->data_device_manager)
    error ("Wayland data device is not available");
  if (dpyinfo->dnd_source)
    error ("A drag-and-drop session is already in progress");
  if (!gui_mouse_grabbed (dpyinfo) || !dpyinfo->last_mouse_button_serial)
    return Qnil;

  local_payload = dpyinfo->dnd_selection_payload;
  if (!local_payload)
    error ("No local value for XdndSelection");

  /* Capture the Lisp members now: the target checks and converters
     below, and the timers the drag wait loop runs, are arbitrary Lisp
     that can disown or replace the local payload.  LOCAL_PAYLOAD must
     not be dereferenced past this point; the unwind re-resolves it
     through the payload registry.  */
  dnd_selection = local_payload->selection;
  dnd_value = local_payload->value;

  count = SPECPDL_INDEX ();
  record_unwind_protect_ptr (pwayl_dnd_destroy_payload_ref_unwind,
			     pwayl_dnd_payload_ref_create (local_payload));

  target_vector = pwayl_dnd_targets_vector (targets);
  actions = pwayl_dnd_actions_from_lisp (action);
  /* Convert eagerly, as pwayl-own-selection-internal does: the send
     requests arrive during the drag inside Wayland dispatch under
     block_input, where only the cache may be consulted.  */
  converted = pwayl_selection_convert_targets (dnd_selection, dnd_value,
					       target_vector);

  block_input ();
  if (!pwayl_display_info_flush_with_timeout
      (dpyinfo, PWAYL_SELECTION_DND_START_TIMEOUT_MS))
    {
      unblock_input ();
      return unbind_to (count, Qnil);
    }

  /* Create and arm the payload before the source, so a non-local exit in
     payload creation cannot orphan the source proxy.  */
  payload = pwayl_selection_source_payload_create
    (dpyinfo, PWAYL_SELECTION_DND, dnd_selection, dnd_value, target_vector);
  payload->converted = converted;
  payload_serial = payload->serial;
  record_unwind_protect_ptr (pwayl_dnd_destroy_payload_ref_unwind,
			     pwayl_dnd_payload_ref_create (payload));

  source = wl_data_device_manager_create_data_source
    (dpyinfo->data_device_manager);
  if (!source || wl_display_get_error (dpyinfo->display))
    {
      if (source)
	wl_data_source_destroy (source);
      unblock_input ();
      return unbind_to (count, Qnil);
    }
  payload->source.clipboard = source;
  dpyinfo->dnd_source = source;
  /* Only consulted while DND_SOURCE is live (pwayl_dd_enter).  */
  dpyinfo->dnd_allow_current_frame
    = !NILP (allow_current_frame) || !NILP (return_frame);
  wl_data_source_add_listener (source, &wl_data_source_listener, payload);
  for (int i = 0; i < ASIZE (target_vector); i++)
    wl_data_source_offer
      (source, SSDATA (SYMBOL_NAME (AREF (target_vector, i))));
  if (wl_data_source_get_version (source)
      >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
    wl_data_source_set_actions (source, actions);
  payload->dnd_action = pwayl_dnd_first_action (actions);
  payload->dnd_icon = pwayl_dnd_make_icon (f, !NILP (follow_tooltip));
  record_unwind_protect_ptr (pwayl_dnd_end_unwind, dpyinfo);
  wl_data_device_start_drag (dpyinfo->data_device, source,
			     FRAME_WL_SURFACE (f),
			     payload->dnd_icon ? payload->dnd_icon->surface
			     : NULL,
			     dpyinfo->last_mouse_button_serial);
  if (payload->dnd_icon)
    pwayl_dnd_icon_commit (payload->dnd_icon);
  pwayl_dnd_update_cursor (dpyinfo, payload->dnd_action);
  if (!pwayl_display_info_flush (dpyinfo))
    {
      unblock_input ();
      return unbind_to (count, Qnil);
    }
  unblock_input ();

  wait_cell = Fcons (Qnil, Qnil);

  for (;;)
    {
      maybe_quit ();
      /* The wait below runs timers and process filters -- arbitrary
	 Lisp.  `delete-terminal' from such Lisp tears down PAYLOAD
	 (and DPYINFO) under us: re-validate after every return from
	 Lisp, before any dereference, and give up if the drag payload
	 is gone.  */
      if (!pwayl_selection_payload_live_p (payload, payload_serial))
	return unbind_to (count, Qnil);
      if (payload->dnd_finished || payload->dnd_cancelled)
	break;
      if (wl_display_get_error (dpyinfo->display))
	{
	  payload->dnd_cancelled = true;
	  break;
	}
      if (pwayl_dnd_wait_timed_out_p
	  (gui_mouse_grabbed (dpyinfo), payload->dnd_drop_performed,
	   monotonic_coarse_timespec (), &deadline))
	{
	  if (!payload->dnd_drop_performed)
	    payload->dnd_cancelled = true;
	  break;
	}
      /* Waiting for a cell also waits on the connection, whose fd
	 callback dispatches the drag's events, and is not cut short by
	 pending input, which there is from the first iteration on (the
	 compositor's wl_pointer.leave at drag start queues a help-echo
	 event); timers and process filters run in the second call.  */
      wait_reading_process_output (0, 20 * 1000 * 1000, 0, false,
				   wait_cell, NULL, 0);
      wait_reading_process_output (-1, 0, 0, false, Qnil, NULL, 0);
    }

  result = (payload->dnd_drop_performed && !payload->dnd_cancelled
	    ? pwayl_dnd_action_symbol (payload->dnd_action) : Qnil);

  return unbind_to (count, result);
}

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylselect-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */

void
syms_of_pwaylselect (void)
{
  DEFSYM (Qforeign_selection, "foreign-selection");

  defsubr (&Swl_own_selection_internal);
  defsubr (&Swl_get_selection_internal);
  defsubr (&Swl_disown_selection_internal);
  defsubr (&Swl_selection_owner_p);
  defsubr (&Swl_selection_exists_p);
  defsubr (&Swayland_begin_drag);
#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_defsubr_pwaylselect_tests ();
#endif
}
