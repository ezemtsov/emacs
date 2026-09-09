/* Selection (clipboard) support for the native Wayland backend.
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
   core Wayland clipboard) for the gui-backend-*-selection methods of
   term/pwayl-win.el.  PRIMARY (zwp_primary_selection) and basic
   drag-and-drop use the same MIME/fd transfer shape.  */

#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lisp.h"
#include "atimer.h"
#include "blockinput.h"
#include "coding.h"
#include "process.h"
#include "systime.h"
#include "termhooks.h"
#include "window.h"
#include "pwaylterm.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

/* MIME types accepted when pasting or receiving a drop, best first.
   All are decoded as UTF-8.  */
static const char *const pwayl_receive_mimes[] = {
  "text/uri-list",
  "text/plain;charset=utf-8",
  "text/plain",
  "UTF8_STRING",
  "STRING",
  "TEXT",
};
enum { PWAYL_N_RECEIVE_MIMES = countof (pwayl_receive_mimes) };

enum
  {
    /* How long the owner of a selection or drop may take to write it,
       and how often a read which may quit looks for a quit.  */
    PWAYL_SELECTION_READ_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_READ_POLL_MS = 100,
    /* How long a client may take to read a selection.  */
    PWAYL_SELECTION_WRITE_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_DND_START_TIMEOUT_MS = 2000,
    PWAYL_SELECTION_DND_RELEASE_TIMEOUT_MS = 5000,
    PWAYL_SELECTION_DND_POLL_NS = 20 * 1000 * 1000,
    /* Most targets a drag may offer.  */
    PWAYL_SELECTION_DND_MAX_TARGETS = 2048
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

/* A selection being written to a client which did not take all of it
   at once.  */
struct pwayl_selection_transfer
{
  struct pwayl_display_info *dpyinfo;
  int fd;
  /* The unibyte string to write, and how many of its bytes have been
     written.  */
  Lisp_Object data;
  ptrdiff_t offset;
  /* Ends the transfer if the client reads too slowly.  */
  struct atimer *timeout;
  struct pwayl_selection_transfer *next;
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
  /* Identifies this payload to pwayl_selection_payload_by_serial once
     Lisp that can free it has run.  */
  intmax_t serial;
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
  if (EQ (selection, QCLIPBOARD))
    return PWAYL_SELECTION_CLIPBOARD;
  if (EQ (selection, QPRIMARY))
    return PWAYL_SELECTION_PRIMARY;
  if (EQ (selection, QXdndSelection))
    return PWAYL_SELECTION_DND;
  return PWAYL_SELECTION_NONE;
}

/* Callers create the payload before its Wayland source, so that a
   non-local exit here cannot orphan the source proxy.  */
static struct pwayl_selection_source_payload *
pwayl_selection_source_payload_create (struct pwayl_display_info *dpyinfo,
				       enum pwayl_selection_kind kind,
				       Lisp_Object selection,
				       Lisp_Object value,
				       Lisp_Object targets,
				       Lisp_Object converted)
{
  static intmax_t serial_counter;
  struct pwayl_selection_source_payload *payload = xmalloc (sizeof *payload);

  payload->dpyinfo = dpyinfo;
  payload->selection = selection;
  payload->value = value;
  payload->targets = targets;
  payload->converted = converted;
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
  xfree (payload);
}

/* Return the payload of the selection of kind KIND that Emacs owns on
   DPYINFO, or NULL if it owns none.  */
static struct pwayl_selection_source_payload *
pwayl_selection_current_payload (struct pwayl_display_info *dpyinfo,
				 enum pwayl_selection_kind kind)
{
  if (kind == PWAYL_SELECTION_CLIPBOARD && dpyinfo->selection_source)
    return wl_data_source_get_user_data (dpyinfo->selection_source);
  else if (kind == PWAYL_SELECTION_PRIMARY
	   && dpyinfo->primary_selection_source)
    return zwp_primary_selection_source_v1_get_user_data
      (dpyinfo->primary_selection_source);
  else if (kind == PWAYL_SELECTION_DND)
    return dpyinfo->dnd_selection_payload;

  return NULL;
}

/* Destroy the Wayland source of PAYLOAD, if any, clear the references
   its display holds to the source and to PAYLOAD, and free PAYLOAD.
   PAYLOAD may be NULL.  */
static void
pwayl_selection_destroy_source_payload
  (struct pwayl_selection_source_payload *payload)
{
  struct pwayl_display_info *dpyinfo;

  if (!payload)
    return;

  dpyinfo = payload->dpyinfo;
  if (payload->kind != PWAYL_SELECTION_PRIMARY && payload->source.clipboard)
    {
      if (dpyinfo->selection_source == payload->source.clipboard)
	dpyinfo->selection_source = NULL;
      if (dpyinfo->dnd_source == payload->source.clipboard)
	dpyinfo->dnd_source = NULL;
      wl_data_source_destroy (payload->source.clipboard);
      payload->source.clipboard = NULL;
    }
  else if (payload->kind == PWAYL_SELECTION_PRIMARY && payload->source.primary)
    {
      if (dpyinfo->primary_selection_source == payload->source.primary)
	dpyinfo->primary_selection_source = NULL;
      zwp_primary_selection_source_v1_destroy (payload->source.primary);
      payload->source.primary = NULL;
    }

  if (dpyinfo->dnd_selection_payload == payload)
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
  if (!mime)
    return false;

  for (int i = 0; i < info->n_mimes; i++)
    if (!strcmp (info->mimes[i], mime))
      return true;

  return false;
}

static void
pwayl_offer_info_add_mime (struct pwayl_offer_info *info, const char *mime)
{
  if (!mime || pwayl_offer_info_has_mime (info, mime))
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
pwayl_dnd_answer_offer (struct wl_data_offer *offer, uint32_t serial,
			const char *mime, uint32_t action)
{
  wl_data_offer_accept (offer, serial, mime);

  if (wl_data_offer_get_version (offer)
      >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
    wl_data_offer_set_actions (offer, action, action);
}

/* Answer the drag OFFER for the enter or motion event SERIAL: accept
   its best MIME type with the copy action, or refuse it if it has no
   usable type or its source does not allow copying.  OFFER may be
   NULL.  */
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

  pwayl_dnd_answer_offer (offer, serial, mime, action);
}

/* Return true if wl_data_offer.finish may be sent for OFFER: its
   version has the request, a MIME type was accepted and the compositor
   chose the copy or move action.  */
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

/* Return the pre-converted bytes cached in PAYLOAD for the target
   named MIME, or nil.  Runs from source send listeners, so it must
   not call into Lisp (no allocation, no interning): compare MIME
   against the target symbols' names directly.  */

static Lisp_Object
pwayl_selection_cached_bytes (struct pwayl_selection_source_payload *payload,
			      const char *mime)
{
  if (!mime || !VECTORP (payload->targets) || !VECTORP (payload->converted))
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

/* End TRANSFER and close its pipe.  */

static void
pwayl_selection_transfer_finish (struct pwayl_selection_transfer *transfer)
{
  struct pwayl_selection_transfer **link
    = &transfer->dpyinfo->selection_transfers;

  while (*link != transfer)
    link = &(*link)->next;
  *link = transfer->next;
  delete_write_fd (transfer->fd);
  emacs_close (transfer->fd);
  if (transfer->timeout)
    cancel_atimer (transfer->timeout);
  xfree (transfer);
}

static void
pwayl_selection_transfer_timeout (struct atimer *atimer)
{
  struct pwayl_selection_transfer *transfer = atimer->client_data;

  /* The timer which ran is freed by its caller.  */
  transfer->timeout = NULL;
  pwayl_selection_transfer_finish (transfer);
}

/* Write as much of the transfer DATA as its pipe FD takes.  */

static void
pwayl_selection_transfer_write (int fd, void *data)
{
  struct pwayl_selection_transfer *transfer = data;
  ptrdiff_t left = SBYTES (transfer->data) - transfer->offset;
  ptrdiff_t n = emacs_write (fd, SDATA (transfer->data) + transfer->offset,
			     left);

  transfer->offset += n;
  if (n == left || !pwayl_errno_would_block_p ())
    pwayl_selection_transfer_finish (transfer);
}

/* Serve a send request for PAYLOAD from the conversion cache.  This
   runs inside Wayland dispatch, normally under block_input, where
   running Lisp is illegal: a selection converter could quit, signal,
   GC, or mutate buffers in the middle of redisplay.  The conversion
   therefore already happened at own-selection time
   (pwayl_selection_convert_targets).  Write what FD takes at once;
   the rest, if any, is written as a transfer when the reader has made
   room, so that a slow reader does not stall Emacs.  A reader gets
   PWAYL_SELECTION_WRITE_TIMEOUT_MS to take it all.  */

static void
pwayl_selection_send_cached (struct pwayl_selection_source_payload *payload,
			     const char *mime, int32_t fd)
{
  Lisp_Object data = pwayl_selection_cached_bytes (payload, mime);
  int flags = fcntl (fd, F_GETFL, 0);

  if (!STRINGP (data) || flags < 0
      || fcntl (fd, F_SETFL, flags | O_NONBLOCK) < 0)
    {
      emacs_close (fd);
      return;
    }

  ptrdiff_t n = emacs_write (fd, SDATA (data), SBYTES (data));

  /* A descriptor this large cannot be watched; wait for it here.  */
  if (fd >= FD_SETSIZE)
    {
      struct timespec deadline
	= pwayl_deadline_after_ms (PWAYL_SELECTION_WRITE_TIMEOUT_MS);

      while (n < SBYTES (data) && pwayl_errno_would_block_p ()
	     && pwayl_poll_fd_until (fd, POLLOUT, deadline) > 0)
	n += emacs_write (fd, SDATA (data) + n, SBYTES (data) - n);
    }

  if (n == SBYTES (data) || !pwayl_errno_would_block_p ()
      || fd >= FD_SETSIZE)
    {
      emacs_close (fd);
      return;
    }

  struct pwayl_selection_transfer *transfer = xmalloc (sizeof *transfer);

  transfer->dpyinfo = payload->dpyinfo;
  transfer->fd = fd;
  transfer->data = data;
  transfer->offset = n;
  transfer->timeout
    = start_atimer (ATIMER_RELATIVE,
		    make_timespec (PWAYL_SELECTION_WRITE_TIMEOUT_MS / 1000,
				   (PWAYL_SELECTION_WRITE_TIMEOUT_MS % 1000
				    * 1000000)),
		    pwayl_selection_transfer_timeout, transfer);
  transfer->next = payload->dpyinfo->selection_transfers;
  payload->dpyinfo->selection_transfers = transfer;
  add_write_fd (fd, pwayl_selection_transfer_write, transfer);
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

/* Return true if TARGET is a symbol that can be offered to other
   clients as a MIME type: its name contains a slash or is one of the
   text target names.  */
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
pwayl_selection_value_property (Lisp_Object value, Lisp_Object target)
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

/* Return a vector of the targets that the value VALUE of SELECTION
   can be offered as: those in `selection-converter-alist' whose
   predicate, if any, accepts VALUE, and the text properties of VALUE
   that hold a string.  */
static Lisp_Object
pwayl_selection_source_targets (Lisp_Object selection, Lisp_Object value)
{
  Lisp_Object targets = Qnil;
  Lisp_Object alist = Vselection_converter_alist;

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

  targets = Fnreverse (targets);
  return Fvconcat (1, &targets);
}

/* Return the string in DATA, the result of a selection converter:
   either a string or (TYPE . STRING) or (TYPE STRING).  Return nil if
   DATA holds no string.  */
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

/* Convert the value VALUE of SELECTION to TARGET with its converter
   in `selection-converter-alist', or with the text property TARGET of
   VALUE when there is no converter.  If LOCAL_REQUEST, the result is
   for `pwayl-get-selection-internal': the converter is called with a
   nil type and a property is returned bare.  Otherwise the converter
   is called with TARGET and a property is returned as (TARGET
   . PROPERTY).  Return nil if VALUE cannot be converted.  */
static Lisp_Object
pwayl_selection_convert (Lisp_Object selection, Lisp_Object target,
			 Lisp_Object value, bool local_request)
{
  Lisp_Object handler = Fcdr (Fassq (target, Vselection_converter_alist));
  Lisp_Object property = pwayl_selection_value_property (value, target);
  Lisp_Object converted;
  specpdl_ref count = SPECPDL_INDEX ();

  if (CONSP (handler))
    handler = XCDR (handler);

  specbind (Qinhibit_quit, Qt);

  if (!NILP (property) && NILP (handler))
    converted = local_request ? property : Fcons (target, property);
  else if (!NILP (handler))
    converted = safe_calln (handler, selection,
			    local_request ? Qnil : target,
			    NILP (property) ? value : property);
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
   where Lisp must not run.  The converted data is therefore a
   snapshot from own-selection time.  */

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



/* wl_data_source -- we own the selection and serve it to others.  */

static void
pwayl_source_target (void *data, struct wl_data_source *source,
		     const char *mime)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload->dpyinfo;

  if (payload->kind == PWAYL_SELECTION_DND && dpyinfo->dnd_source == source)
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
  pwayl_selection_send_cached (data, mime, fd);
}

/* Another client took the selection; we no longer own it.  */
static void
pwayl_source_cancelled (void *data, struct wl_data_source *source)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload->dpyinfo;

  if (payload->kind == PWAYL_SELECTION_DND)
    {
      /* wlroots compositors also send this after dnd_finished, in the
	 same batch; a drop the target has finished is not cancelled.  */
      if (!payload->dnd_finished)
	payload->dnd_cancelled = true;
      payload->dnd_finished = true;
      if (dpyinfo->dnd_source == source)
	dpyinfo->dnd_source = NULL;
      return;
    }

  pwayl_selection_destroy_source_payload (payload);
}

static void
pwayl_source_dnd_drop_performed (void *data, struct wl_data_source *source)
{
  struct pwayl_selection_source_payload *payload = data;

  if (payload->kind == PWAYL_SELECTION_DND)
    payload->dnd_drop_performed = true;
}

static void
pwayl_source_dnd_finished (void *data, struct wl_data_source *source)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload->dpyinfo;

  if (payload->kind == PWAYL_SELECTION_DND)
    {
      payload->dnd_finished = true;
      if (dpyinfo->dnd_source == source)
	dpyinfo->dnd_source = NULL;
    }
}

static void
pwayl_source_action (void *data, struct wl_data_source *source,
		     uint32_t action)
{
  struct pwayl_selection_source_payload *payload = data;
  struct pwayl_display_info *dpyinfo = payload->dpyinfo;

  if (payload->kind == PWAYL_SELECTION_DND)
    {
      payload->dnd_action = action;
      if (dpyinfo->dnd_source == source)
	pwayl_dnd_update_cursor (dpyinfo, action);
    }
}

static const struct wl_data_source_listener pwayl_data_source_listener = {
  .target = pwayl_source_target,
  .send = pwayl_source_send,
  .cancelled = pwayl_source_cancelled,
  .dnd_drop_performed = pwayl_source_dnd_drop_performed,
  .dnd_finished = pwayl_source_dnd_finished,
  .action = pwayl_source_action,
};



/* zwp_primary_selection_source_v1 -- we own PRIMARY.  */

static void
pwayl_primary_source_send (void *data,
			   struct zwp_primary_selection_source_v1 *source,
			   const char *mime, int32_t fd)
{
  pwayl_selection_send_cached (data, mime, fd);
}

static void
pwayl_primary_source_cancelled
  (void *data, struct zwp_primary_selection_source_v1 *source)
{
  pwayl_selection_destroy_source_payload (data);
}

static const struct zwp_primary_selection_source_v1_listener
pwayl_primary_selection_source_listener = {
  .send = pwayl_primary_source_send,
  .cancelled = pwayl_primary_source_cancelled,
};



/* wl_data_offer -- another client owns the selection; we read it.  */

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

static const struct wl_data_offer_listener pwayl_data_offer_listener = {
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

static void
pwayl_dnd_clear (struct pwayl_display_info *dpyinfo)
{
  struct wl_data_offer *offer = dpyinfo->dnd_offer;

  dpyinfo->dnd_offer = NULL;
  dpyinfo->dnd_frame = NULL;
  dpyinfo->dnd_drop_pending = false;

  /* An offer that is also the clipboard's stays owned by it.  */
  if (offer != dpyinfo->selection_offer)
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

/* Mark the Lisp objects in DPYINFO's selection state for GC.  */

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

  for (struct pwayl_selection_transfer *transfer
	 = dpyinfo->selection_transfers;
       transfer; transfer = transfer->next)
    mark_object (transfer->data);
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

/* Release DPYINFO's selection sources, transfers and seat devices.  */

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

  while (dpyinfo->selection_transfers)
    pwayl_selection_transfer_finish (dpyinfo->selection_transfers);

  pwayl_selection_release_seat_devices (dpyinfo);
}

/* Forget the drag over F, if DPYINFO has one.  */

void
pwayl_selection_cancel_frame_dnd (struct pwayl_display_info *dpyinfo,
				  struct frame *f)
{
  if (dpyinfo->dnd_frame == f)
    pwayl_dnd_clear (dpyinfo);
}



/* wl_data_device -- selection change notifications.  */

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
  wl_data_offer_add_listener (offer, &pwayl_data_offer_listener, info);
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
  dpyinfo->dnd_x = pwayl_frame_coord_from_fixed (dpyinfo->dnd_frame, x);
  dpyinfo->dnd_y = pwayl_frame_coord_from_fixed (dpyinfo->dnd_frame, y);
  dpyinfo->dnd_drop_pending = false;

  /* An Emacs-sourced drag refuses drops on our own frames unless the
     caller of `pwayl-begin-drag' allowed the current frame
     (mouse-drag-and-drop-region would otherwise insert twice).  */
  if (dpyinfo->dnd_source && !dpyinfo->dnd_allow_current_frame)
    {
      dpyinfo->dnd_frame = NULL;
      if (offer)
	pwayl_dnd_answer_offer (offer, serial, NULL,
				WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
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
  dpyinfo->dnd_x = pwayl_frame_coord_from_fixed (dpyinfo->dnd_frame, x);
  dpyinfo->dnd_y = pwayl_frame_coord_from_fixed (dpyinfo->dnd_frame, y);
}

static void
pwayl_dd_drop (void *data, struct wl_data_device *dd)
{
  struct pwayl_display_info *dpyinfo = data;

  if (dpyinfo->dnd_offer && dpyinfo->dnd_frame)
    dpyinfo->dnd_drop_pending = true;
}

static const struct wl_data_device_listener pwayl_data_device_listener = {
  .data_offer = pwayl_dd_data_offer,
  .enter = pwayl_dd_enter,
  .leave = pwayl_dd_leave,
  .motion = pwayl_dd_motion,
  .drop = pwayl_dd_drop,
  .selection = pwayl_dd_selection,
};



/* zwp_primary_selection_device_v1 -- primary selection change
   notifications.  */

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
				     &pwayl_data_device_listener, dpyinfo);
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



/* Reading a selection from another client.  */

/* Free the buffer pointed to by *DATA (a char ** whose pointee is
   reallocated as it grows, so the unwind must go through the
   location, not a snapshot of the pointer).  */

static void
pwayl_free_growing_buffer_unwind (void *data)
{
  char **location = data;

  xfree (*location);
}

/* Return what is written to FD until its end as a string, decoded if
   TEXT; nil if that fails or takes too long.  If QUIT, the read can
   be quit; the caller must be able to quit.  */

static Lisp_Object
pwayl_read_fd_as_string (int fd, bool text, bool quit)
{
  /* Bound the total transfer time (a fixed deadline, not a per-poll
     budget, so a trickling owner cannot wedge the UI) and the total
     size (so a hostile owner cannot pin memory); both fail the read.  */
  enum { PWAYL_SELECTION_READ_MAX_BYTES = 64 * 1024 * 1024 };
  struct timespec deadline
    = pwayl_deadline_after_ms (PWAYL_SELECTION_READ_TIMEOUT_MS);
  ptrdiff_t size = 0, cap = 4096;
  specpdl_ref count = SPECPDL_INDEX ();
  char *buf = xmalloc (cap);
  Lisp_Object result = Qnil;

  /* xrealloc, make_unibyte_string and Fdecode_coding_string below can
     signal (memory_full); release the transfer buffer through the
     unwind so a signal mid-transfer cannot leak it.  */
  record_unwind_protect_ptr (pwayl_free_growing_buffer_unwind, &buf);

  for (;;)
    {
      struct timespec slice
	= pwayl_deadline_after_ms (PWAYL_SELECTION_READ_POLL_MS);

      if (timespec_cmp (deadline, slice) < 0)
	slice = deadline;
      if (quit)
	maybe_quit ();

      int revents = pwayl_poll_fd_until (fd, POLLIN, slice);
      if (revents < 0)
	break;
      if (revents == 0)
	{
	  if (timespec_cmp (deadline, monotonic_coarse_timespec ()) <= 0)
	    break;			/* Timed out.  */
	  continue;
	}
      if (size == cap)
	{
	  if (cap >= PWAYL_SELECTION_READ_MAX_BYTES)
	    break;			/* Unreasonably large; fail.  */
	  cap = min (cap * 2, (ptrdiff_t) PWAYL_SELECTION_READ_MAX_BYTES);
	  buf = xrealloc (buf, cap);
	}
      ptrdiff_t n = emacs_read (fd, buf + size, cap - size);
      if (n < 0)
	break;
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

/* Make a pipe for receiving MIME from the offer described by INFO.
   Return its read end and store its write end in *WRITE_FD; return
   -1 if the offer lacks MIME or there is no pipe.  */

static int
pwayl_offer_open_pipe (struct pwayl_offer_info *info, const char *mime,
		       int *write_fd)
{
  int fds[2];

  if (!pwayl_offer_info_has_mime (info, mime) || emacs_pipe (fds) != 0)
    return -1;

  *write_fd = fds[1];
  return fds[0];
}

/* Return what the owner of an offer writes to the pipe READ_FD and
   WRITE_FD, closing both.  The caller has sent the receive request
   for WRITE_FD.  TEXT and QUIT are as for pwayl_read_fd_as_string.  */

static Lisp_Object
pwayl_offer_read_pipe (struct pwayl_display_info *dpyinfo, int read_fd,
		       int write_fd, bool text, bool quit)
{
  specpdl_ref count = SPECPDL_INDEX ();

  /* A memory_full signal while reading must not leak the pipe fd.  */
  record_unwind_protect_int (close_file_unwind, read_fd);

  emacs_close (write_fd);
  pwayl_display_info_flush (dpyinfo);

  return unbind_to (count, pwayl_read_fd_as_string (read_fd, text, quit));
}

/* Return the data of OFFER in the format MIME.  DROP means it is a
   drop, read where Emacs cannot quit, whose text is decoded.  */

static Lisp_Object
pwayl_read_data_offer_mime (struct pwayl_display_info *dpyinfo,
			    struct wl_data_offer *offer, const char *mime,
			    bool drop)
{
  int read_fd, write_fd;

  if (!offer)
    return Qnil;

  read_fd = pwayl_offer_open_pipe (wl_data_offer_get_user_data (offer),
				   mime, &write_fd);
  if (read_fd < 0)
    return Qnil;

  wl_data_offer_receive (offer, mime, write_fd);
  return pwayl_offer_read_pipe
    (dpyinfo, read_fd, write_fd,
     drop && pwayl_selection_text_mime_p (mime), !drop);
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
			       const char *mime)
{
  int read_fd, write_fd;

  if (!offer)
    return Qnil;

  read_fd = pwayl_offer_open_pipe
    (zwp_primary_selection_offer_v1_get_user_data (offer), mime, &write_fd);
  if (read_fd < 0)
    return Qnil;

  zwp_primary_selection_offer_v1_receive (offer, mime, write_fd);
  return pwayl_offer_read_pipe (dpyinfo, read_fd, write_fd, false, true);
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

/* Read the drop pending on DPYINFO, if any, and queue it as a
   drag-n-drop event for the frame it was dropped on.  */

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
  const char *mime = pwayl_offer_best_mime (info);
  Lisp_Object kind = mime && !strcmp (mime, "text/uri-list") ? Quri : Qtext;
  if (finishable && !NILP (value))
    wl_data_offer_finish (offer);

  /* Nulls the dnd_* fields and destroys OFFER unless it is the shared
     selection offer.  */
  pwayl_dnd_clear (dpyinfo);

  if (!NILP (value))
    pwayl_enqueue_drag_n_drop (frame, time, x, y, Fcons (kind, value));
}



/* Outbound drag-and-drop.  */

static uint32_t
pwayl_dnd_symbol_action (Lisp_Object action)
{
  if (NILP (action)
      || EQ (action, QXdndActionCopy)
      /* Wayland has no link action; a copy is the closest a target
	 can do.  */
      || EQ (action, QXdndActionLink))
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
  if (EQ (action, QXdndActionMove))
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
  if (EQ (action, QXdndActionAsk))
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
  return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static uint32_t
pwayl_dnd_actions_from_lisp (Lisp_Object action)
{
  uint32_t actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;

  if (SYMBOLP (action))
    actions = pwayl_dnd_symbol_action (action);
  else if (CONSP (action))
    {
      Lisp_Object tail = action;

      FOR_EACH_TAIL (tail)
	{
	  Lisp_Object item = XCAR (tail);
	  Lisp_Object symbol;

	  CHECK_CONS (item);
	  symbol = XCAR (item);
	  CHECK_SYMBOL (symbol);
	  CHECK_STRING (XCDR (item));

	  actions |= pwayl_dnd_symbol_action (symbol);
	}
      CHECK_LIST_END (tail, action);
    }
  else
    signal_error ("Invalid drag-and-drop action", action);

  if (actions == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE)
    signal_error ("Wayland drag-and-drop action is not supported", action);
  return actions;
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
      return QXdndActionCopy;
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE:
      return QXdndActionMove;
    case WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK:
      return QXdndActionAsk;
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
      if (++count > PWAYL_SELECTION_DND_MAX_TARGETS)
	error ("Too many targets");
    }
  CHECK_LIST_END (tail, targets);

  Lisp_Object vector = make_vector (count, Qnil);
  ptrdiff_t i = 0;
  for (tail = targets; CONSP (tail); tail = XCDR (tail), i++)
    ASET (vector, i, Fintern (XCAR (tail), Qnil));

  return vector;
}

/* Return the live payload whose serial is SERIAL, or NULL.  Lisp run
   by the drag wait loop can free a payload, so a payload captured
   before Lisp ran must be resolved again through the registry before
   every dereference.  */

static struct pwayl_selection_source_payload *
pwayl_selection_payload_by_serial (intmax_t serial)
{
  for (struct pwayl_display_info *dpyinfo = x_display_list; dpyinfo;
       dpyinfo = dpyinfo->next)
    for (struct pwayl_selection_source_payload *p
	   = dpyinfo->selection_source_payloads;
	 p; p = p->next)
      if (p->serial == serial)
	return p;

  return NULL;
}

static void
pwayl_dnd_destroy_payload_unwind (intmax_t serial)
{
  pwayl_selection_destroy_source_payload
    (pwayl_selection_payload_by_serial (serial));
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
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_damage_rect rect;
  struct wl_shm_pool *pool = NULL;
  struct pwayl_dnd_icon *icon;
  ptrdiff_t stride;
  size_t size;
  int fd;

  if (!out
      || !pwayl_damage_rect_clip (out, &rect, x, y, width, height))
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

  icon->offset_x = pwayl_logical_coord (out, offset_x);
  icon->offset_y = pwayl_logical_coord (out, offset_y);
  if (dpyinfo->viewporter)
    {
      icon->viewport = wp_viewporter_get_viewport (dpyinfo->viewporter,
						   icon->surface);
      if (icon->viewport)
	wp_viewport_set_destination (icon->viewport,
				     pwayl_logical_size (out, width),
				     pwayl_logical_size (out, height));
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

      if (FRAME_PWAYL_P (tip) && FRAME_TOOLTIP_P (tip)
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
	if (f && FRAME_LIVE_P (f) && FRAME_PWAYL_OUTPUT (f))
	  FRAME_RIF (f)->define_frame_cursor
	    (f, FRAME_PWAYL_OUTPUT (f)->current_cursor);
      }
}

/* Return true if the drag wait for PAYLOAD should give up.  The first
   call after the drop has been performed (the target may never finish)
   or after the button is no longer held (the compositor did not take
   the drag) starts a grace period that ends at *DEADLINE.  */

static bool
pwayl_dnd_wait_expired (struct pwayl_display_info *dpyinfo,
			struct pwayl_selection_source_payload *payload,
			struct timespec *deadline)
{
  struct timespec now = monotonic_coarse_timespec ();

  if (gui_mouse_grabbed (dpyinfo) && !payload->dnd_drop_performed)
    return false;
  if (!timespec_valid_p (*deadline))
    *deadline
      = pwayl_deadline_after_ms (PWAYL_SELECTION_DND_RELEASE_TIMEOUT_MS);
  return timespec_cmp (*deadline, now) <= 0;
}



/* Emacs-facing primitives (driven by term/pwayl-win.el).  */

/* Return the display info for OBJECT, a live frame or terminal; NULL
   if that is not a Wayland one.  If OBJECT is nil, use the selected
   frame, else the first connection.  */
static struct pwayl_display_info *
pwayl_selection_display_info (Lisp_Object object)
{
  struct terminal *t;

  if (NILP (object))
    {
      if (FRAME_PWAYL_P (SELECTED_FRAME ()))
	return FRAME_DISPLAY_INFO (SELECTED_FRAME ());
      return x_display_list;
    }

  t = decode_live_terminal (object);
  return t->type == output_pwayl ? t->display_info.pwayl : NULL;
}

static bool
pwayl_selection_owned_p (struct pwayl_display_info *dpyinfo,
			 enum pwayl_selection_kind kind)
{
  switch (kind)
    {
    case PWAYL_SELECTION_CLIPBOARD:
      return dpyinfo->selection_source != NULL;
    case PWAYL_SELECTION_PRIMARY:
      return dpyinfo->primary_selection_source != NULL;
    case PWAYL_SELECTION_DND:
      return dpyinfo->dnd_selection_payload != NULL;
    default:
      return false;
    }
}

DEFUN ("pwayl-own-selection-internal", Fpwayl_own_selection_internal,
       Spwayl_own_selection_internal, 2, 3, 0,
       doc: /* Assert ownership of SELECTION with value VALUE.
SELECTION is a symbol, typically `PRIMARY' or `CLIPBOARD'.  VALUE is any
selection value that `selection-converter-alist' can convert to Wayland MIME
byte streams.  Selections other than `PRIMARY', `CLIPBOARD' and
`XdndSelection' have no Wayland representation; for those this function
does nothing and returns nil.

FRAME should be a terminal object or a frame specifying the Wayland
display to use.  If omitted or nil, that stands for the selected
frame's display, or the first available Wayland display.  */)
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
	(dpyinfo, PWAYL_SELECTION_DND, selection, value, targets, converted);
    }
  else if (kind == PWAYL_SELECTION_CLIPBOARD
	   && dpyinfo->data_device && dpyinfo->data_device_manager)
    {
      struct wl_data_source *source;
      struct pwayl_selection_source_payload *payload;

      payload = pwayl_selection_source_payload_create
	(dpyinfo, PWAYL_SELECTION_CLIPBOARD, selection, value, targets,
	 converted);

      source = wl_data_device_manager_create_data_source
	(dpyinfo->data_device_manager);
      if (source)
	{
	  payload->source.clipboard = source;
	  wl_data_source_add_listener (source, &pwayl_data_source_listener,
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

      payload = pwayl_selection_source_payload_create
	(dpyinfo, PWAYL_SELECTION_PRIMARY, selection, value, targets,
	 converted);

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

DEFUN ("pwayl-get-selection-internal", Fpwayl_get_selection_internal,
       Spwayl_get_selection_internal, 2, 4, 0,
       doc: /* Return text selected from some Wayland client.
SELECTION is a symbol, typically `PRIMARY' or `CLIPBOARD'.
TARGET-TYPE is the type of data desired, a symbol naming a MIME type
or `TARGETS'; for `TARGETS', return a vector of the available types.
Return nil if SELECTION has no owner or cannot be converted to
TARGET-TYPE.  A string from another client is unibyte and has the
`foreign-selection' text property.  TIME-STAMP is ignored.

TERMINAL should be a terminal object or a frame specifying the Wayland
display to query.  If omitted or nil, that stands for the selected
frame's display, or the first available Wayland display.  */)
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

  struct pwayl_selection_source_payload *payload
    = pwayl_selection_current_payload (dpyinfo, kind);

  if (EQ (target_type, QTARGETS))
    {
      if (payload)
	return payload->targets;
      if (kind == PWAYL_SELECTION_CLIPBOARD && dpyinfo->selection_offer)
	return pwayl_offer_targets
	  (wl_data_offer_get_user_data (dpyinfo->selection_offer));
      if (kind == PWAYL_SELECTION_PRIMARY && dpyinfo->primary_selection_offer)
	return pwayl_offer_targets
	  (zwp_primary_selection_offer_v1_get_user_data
	   (dpyinfo->primary_selection_offer));
      return Qnil;
    }

  /* We own it: convert our own value without a Wayland round-trip.  */
  if (payload)
    return pwayl_selection_data_string
      (pwayl_selection_convert (selection, target_type, payload->value, true));

  if (kind == PWAYL_SELECTION_DND)
    return Qnil;

  Lisp_Object result;
  const char *mime = pwayl_selection_target_mime (target_type);
  if (!mime)
    return Qnil;

  if (kind == PWAYL_SELECTION_CLIPBOARD)
    result = pwayl_read_data_offer_mime (dpyinfo, dpyinfo->selection_offer,
					 mime, false);
  else
    result = pwayl_read_primary_offer_mime (dpyinfo,
					    dpyinfo->primary_selection_offer,
					    mime);

  /* Mark foreign data so `gui-get-selection' decodes it according to
     `selection-coding-system'; the bytes are returned here exactly as
     transferred.  */
  if (STRINGP (result) && SCHARS (result) > 0)
    Fput_text_property (make_fixnum (0), make_fixnum (SCHARS (result)),
			Qforeign_selection, target_type, result);
  return result;
}

DEFUN ("pwayl-disown-selection-internal", Fpwayl_disown_selection_internal,
       Spwayl_disown_selection_internal, 1, 3, 0,
       doc: /* Give up ownership of SELECTION.
TIME-OBJECT is accepted for compatibility.

TERMINAL should be a terminal object or a frame specifying the Wayland
display to query.  If omitted or nil, that stands for the selected
frame's display, or the first available Wayland display.  */)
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

DEFUN ("pwayl-selection-owner-p", Fpwayl_selection_owner_p,
       Spwayl_selection_owner_p, 0, 2, 0,
       doc: /* Return non-nil if this Emacs owns SELECTION.
SELECTION is a symbol, typically `PRIMARY' or `CLIPBOARD'; nil stands
for `PRIMARY'.

TERMINAL should be a terminal object or a frame specifying the Wayland
display to query.  If omitted or nil, that stands for the selected
frame's display, or the first available Wayland display.  */)
  (Lisp_Object selection, Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);

  if (NILP (selection))
    selection = QPRIMARY;
  CHECK_SYMBOL (selection);
  if (!dpyinfo)
    return Qnil;
  return (pwayl_selection_owned_p (dpyinfo, pwayl_selection_kind (selection))
	  ? Qt : Qnil);
}

DEFUN ("pwayl-selection-exists-p", Fpwayl_selection_exists_p,
       Spwayl_selection_exists_p, 0, 2, 0,
       doc: /* Return non-nil if there is an owner for SELECTION.
SELECTION is a symbol, typically `PRIMARY' or `CLIPBOARD'; nil stands
for `PRIMARY'.

TERMINAL should be a terminal object or a frame specifying the Wayland
display to query.  If omitted or nil, that stands for the selected
frame's display, or the first available Wayland display.  */)
  (Lisp_Object selection, Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = pwayl_selection_display_info (terminal);
  enum pwayl_selection_kind kind;

  if (NILP (selection))
    selection = QPRIMARY;
  CHECK_SYMBOL (selection);
  if (!dpyinfo)
    return Qnil;
  kind = pwayl_selection_kind (selection);
  return (pwayl_selection_owned_p (dpyinfo, kind)
	  || (kind == PWAYL_SELECTION_CLIPBOARD && dpyinfo->selection_offer)
	  || (kind == PWAYL_SELECTION_PRIMARY
	      && dpyinfo->primary_selection_offer)
	  ? Qt : Qnil);
}

DEFUN ("pwayl-begin-drag", Fpwayl_begin_drag, Spwayl_begin_drag,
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
  intmax_t payload_serial;
  specpdl_ref count;
  struct timespec deadline = invalid_timespec ();

  if (!FRAME_PWAYL_P (f) || !FRAME_PWAYL_SURFACE (f))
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
  record_unwind_protect_intmax (pwayl_dnd_destroy_payload_unwind,
				local_payload->serial);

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
    (dpyinfo, PWAYL_SELECTION_DND, dnd_selection, dnd_value, target_vector,
     converted);
  payload_serial = payload->serial;
  record_unwind_protect_intmax (pwayl_dnd_destroy_payload_unwind,
				payload_serial);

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
  wl_data_source_add_listener (source, &pwayl_data_source_listener, payload);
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
			     FRAME_PWAYL_SURFACE (f),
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
      payload = pwayl_selection_payload_by_serial (payload_serial);
      if (!payload)
	return unbind_to (count, Qnil);
      if (payload->dnd_finished || payload->dnd_cancelled)
	break;
      if (wl_display_get_error (dpyinfo->display))
	return unbind_to (count, Qnil);
      if (pwayl_dnd_wait_expired (dpyinfo, payload, &deadline))
	break;
      /* Waiting for a cell also waits on the connection, whose fd
	 callback dispatches the drag's events, and is not cut short by
	 pending input, which there is from the first iteration on (the
	 compositor's wl_pointer.leave at drag start queues a help-echo
	 event); timers and process filters run in the second call.  */
      wait_reading_process_output (0, PWAYL_SELECTION_DND_POLL_NS, 0, false,
				   wait_cell, NULL, 0);
      wait_reading_process_output (-1, 0, 0, false, Qnil, NULL, 0);
    }

  result = (payload->dnd_drop_performed && !payload->dnd_cancelled
	    ? pwayl_dnd_action_symbol (payload->dnd_action) : Qnil);

  return unbind_to (count, result);
}

void
syms_of_pwaylselect (void)
{
  DEFSYM (QCLIPBOARD, "CLIPBOARD");
  DEFSYM (QTARGETS, "TARGETS");
  DEFSYM (QXdndSelection, "XdndSelection");
  DEFSYM (QXdndActionCopy, "XdndActionCopy");
  DEFSYM (QXdndActionMove, "XdndActionMove");
  DEFSYM (QXdndActionAsk, "XdndActionAsk");
  DEFSYM (QXdndActionLink, "XdndActionLink");
  DEFSYM (Quri, "uri");
  DEFSYM (Qforeign_selection, "foreign-selection");

  DEFVAR_LISP ("selection-converter-alist", Vselection_converter_alist,
	       doc: /* SKIP: real doc in xselect.c.  */);
  Vselection_converter_alist = Qnil;

  defsubr (&Spwayl_own_selection_internal);
  defsubr (&Spwayl_get_selection_internal);
  defsubr (&Spwayl_disown_selection_internal);
  defsubr (&Spwayl_selection_owner_p);
  defsubr (&Spwayl_selection_exists_p);
  defsubr (&Spwayl_begin_drag);
}
