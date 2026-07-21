/* Test hooks for Wayland selections and DnD (pwaylselect.c).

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

/* This file is textually included by pwaylselect.c when Emacs is configured
   with --enable-pwayl-skia-test-hooks; it is not compiled standalone.
   The hooks poke pwaylselect.c-internal static state on purpose, which is
   why they live in the host's translation unit rather than a separate
   object file.  Development / smoke-test use only: not for upstream.  */

/* Forward declarations for the DEFUNs below.  In regular source
   files make-docfile generates these in globals.h; it does not
   scan this textually-included file.  */
EXFUN (Fwl_selection_test_dnd_local_source, 1);
EXFUN (Fwl_selection_test_dnd_timeouts, 0);
EXFUN (Fwl_selection_test_state, 0);
EXFUN (Fwl_selection_test_dnd_frame_clear, 1);
EXFUN (Fwl_selection_test_write_timeout, 0);
EXFUN (Fwl_selection_test_media_offer, 0);
EXFUN (Fwl_selection_test_media_source, 0);

DEFUN ("pwayl-selection-test-dnd-local-source",
       Fwl_selection_test_dnd_local_source,
       Swl_selection_test_dnd_local_source, 0, 1, 0,
       doc: /* Return non-nil if local XdndSelection source plumbing works.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  Lisp_Object selection = intern_c_string ("XdndSelection");
  Lisp_Object target = intern_c_string ("text/plain");
  Lisp_Object value = build_string ("pwayl-dnd-source");
  Lisp_Object fetched, targets, owner, disowned;
  struct pwayl_display_info *dpyinfo = x_display_list;
  struct pwayl_selection_source_payload *local_payload;
  uint32_t action;
  bool target_seen = false;
  bool copy_ok, move_ok, list_ok, unsupported_ok, cleanup_ok;

  Fwl_own_selection_internal (selection, value, frame);
  owner = Fwl_selection_owner_p (selection, Qnil);
  targets = Fwl_get_selection_internal
    (selection, intern_c_string ("TARGETS"), Qnil, Qnil);
  fetched = Fwl_get_selection_internal (selection, target, Qnil, Qnil);

  if (VECTORP (targets))
    for (int i = 0; i < ASIZE (targets); i++)
      if (EQ (AREF (targets, i), target))
	{
	  target_seen = true;
	  break;
	}

  copy_ok = (pwayl_dnd_actions_from_lisp (intern_c_string ("XdndActionCopy"))
	     == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
  move_ok = (pwayl_dnd_actions_from_lisp (intern_c_string ("XdndActionMove"))
	     == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
  list_ok = (pwayl_dnd_actions_from_lisp
	     (Fcons (Fcons (intern_c_string ("XdndActionMove"),
			    build_string ("Move")),
		     Qnil))
	     == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
  unsupported_ok
    = !pwayl_dnd_symbol_action (intern_c_string ("XdndActionLink"), &action);

  Fwl_disown_selection_internal (selection, Qnil, Qnil);
  disowned = Fwl_selection_owner_p (selection, Qnil);

  Fwl_own_selection_internal (selection, value, frame);
  local_payload = dpyinfo ? dpyinfo->dnd_selection_payload : NULL;
  if (local_payload)
    pwayl_dnd_destroy_payload_ref_unwind
      (pwayl_dnd_payload_ref_create (local_payload));
  cleanup_ok = NILP (Fwl_selection_owner_p (selection, Qnil));

  return (!NILP (owner)
	  && target_seen
	  && !NILP (Fequal (fetched, value))
	  && copy_ok && move_ok && list_ok && unsupported_ok
	  && NILP (disowned) && cleanup_ok) ? Qt : Qnil;
}

DEFUN ("pwayl-selection-test-dnd-timeouts",
       Fwl_selection_test_dnd_timeouts,
       Swl_selection_test_dnd_timeouts, 0, 0, 0,
       doc: /* Return non-nil if outbound DnD timeout decisions work.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (void)
{
  struct timespec start = make_timespec (10, 0);
  struct timespec release_deadline = invalid_timespec ();
  struct timespec watchdog_deadline
    = timespec_add (start,
		    make_timespec
		    (PWAYL_SELECTION_DND_WATCHDOG_TIMEOUT_MS / 1000,
		     (PWAYL_SELECTION_DND_WATCHDOG_TIMEOUT_MS % 1000)
		     * 1000000));
  bool active_ok, release_ok, drop_ok, watchdog_ok;

  active_ok = (!pwayl_dnd_wait_timed_out_p (true, false, start, start,
					 &release_deadline)
	       && !timespec_valid_p (release_deadline));
  watchdog_ok = pwayl_dnd_wait_timed_out_p (true, false, watchdog_deadline,
					 start, &release_deadline);

  release_deadline = invalid_timespec ();
  release_ok = (!pwayl_dnd_wait_timed_out_p (false, false, start, start,
					  &release_deadline)
		&& timespec_valid_p (release_deadline)
		&& pwayl_dnd_wait_timed_out_p (false, false, release_deadline,
					    start, &release_deadline));

  release_deadline = invalid_timespec ();
  drop_ok = (!pwayl_dnd_wait_timed_out_p (true, true, start, start,
				       &release_deadline)
	     && timespec_valid_p (release_deadline)
	     && pwayl_dnd_wait_timed_out_p (true, true, release_deadline,
					 start, &release_deadline));

  return active_ok && watchdog_ok && release_ok && drop_ok ? Qt : Qnil;
}

DEFUN ("pwayl-selection-test-state", Fwl_selection_test_state,
       Swl_selection_test_state, 0, 0, 0,
       doc: /* Return Wayland selection/DnD state for smoke tests.  */)
  (void)
{
  struct pwayl_display_info *dpyinfo = x_display_list;

  if (!dpyinfo)
    return Qnil;

  return listn (16,
		intern_c_string (":clipboard-device"),
		dpyinfo->data_device ? Qt : Qnil,
		intern_c_string (":clipboard-owner"),
		dpyinfo->selection_source ? Qt : Qnil,
		intern_c_string (":clipboard-offer"),
		dpyinfo->selection_offer ? Qt : Qnil,
		intern_c_string (":primary-device"),
		dpyinfo->primary_selection_device ? Qt : Qnil,
		intern_c_string (":primary-owner"),
		dpyinfo->primary_selection_source ? Qt : Qnil,
		intern_c_string (":primary-offer"),
		dpyinfo->primary_selection_offer ? Qt : Qnil,
		intern_c_string (":dnd-offer"),
		dpyinfo->dnd_offer ? Qt : Qnil,
		intern_c_string (":dnd-drop-count"),
		make_fixnum (dpyinfo->dnd_drop_count));
}

DEFUN ("pwayl-selection-test-dnd-frame-clear",
       Fwl_selection_test_dnd_frame_clear,
       Swl_selection_test_dnd_frame_clear, 0, 1, 0,
       doc: /* Return non-nil if DnD frame cleanup clears pending drops.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct wl_data_offer *saved_dnd_offer = dpyinfo->dnd_offer;
  struct wl_data_offer *saved_selection_offer = dpyinfo->selection_offer;
  struct frame *saved_dnd_frame = dpyinfo->dnd_frame;
  bool saved_dnd_drop_pending = dpyinfo->dnd_drop_pending;
  struct wl_data_offer *sentinel = (struct wl_data_offer *) dpyinfo;
  struct wl_data_offer *detached;
  bool cancelled, preserved_selection;

  dpyinfo->dnd_offer = NULL;
  dpyinfo->dnd_frame = f;
  dpyinfo->dnd_drop_pending = true;

  pwayl_selection_cancel_frame_dnd (dpyinfo, f);
  cancelled = (dpyinfo->dnd_offer == NULL
	       && dpyinfo->dnd_frame == NULL
	       && !dpyinfo->dnd_drop_pending);

  dpyinfo->selection_offer = sentinel;
  dpyinfo->dnd_offer = sentinel;
  dpyinfo->dnd_frame = f;
  dpyinfo->dnd_drop_pending = true;

  detached = pwayl_dnd_clear_state (dpyinfo);
  preserved_selection = dpyinfo->selection_offer == sentinel;

  dpyinfo->dnd_offer = saved_dnd_offer;
  dpyinfo->selection_offer = saved_selection_offer;
  dpyinfo->dnd_frame = saved_dnd_frame;
  dpyinfo->dnd_drop_pending = saved_dnd_drop_pending;

  return cancelled && preserved_selection && detached == NULL ? Qt : Qnil;
}

DEFUN ("pwayl-selection-test-write-timeout",
       Fwl_selection_test_write_timeout,
       Swl_selection_test_write_timeout, 0, 0, 0,
       doc: /* Return non-nil if selection source writes time out on a
full pipe.  This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (void)
{
  int fds[2];
  char fill[PWAYL_SELECTION_WRITE_CHUNK_SIZE];
  bool full = false;
  bool timed_out;

  if (pipe2 (fds, O_CLOEXEC) != 0)
    return Qnil;

  memset (fill, 'x', sizeof fill);
  int flags = fcntl (fds[1], F_GETFL, 0);
  if (flags >= 0)
    fcntl (fds[1], F_SETFL, flags | O_NONBLOCK);
  for (;;)
    {
      ssize_t n = write (fds[1], fill, sizeof fill);

      if (n > 0)
	continue;
      if (n < 0 && pwayl_selection_errno_would_block_p ())
	{
	  full = true;
	  break;
	}
      break;
    }

  timed_out = !pwayl_write_bytes_to_fd_with_timeout ("y", 1, fds[1], 25);
  close (fds[0]);
  close (fds[1]);

  return full && timed_out ? Qt : Qnil;
}

DEFUN ("pwayl-selection-test-media-offer",
       Fwl_selection_test_media_offer,
       Swl_selection_test_media_offer, 0, 0, 0,
       doc: /* Return diagnostics for non-text selection offers.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (void)
{
  static const char png_signature[] = "\211PNG\r\n\032\n";
  struct pwayl_offer_info *info = pwayl_offer_info_create ();
  Lisp_Object targets, raw;
  const char *best;
  int fds[2];
  bool wrote_raw = false;

  pwayl_offer_info_add_mime (info, "image/png");
  pwayl_offer_info_add_mime (info, "text/html");
  pwayl_offer_info_add_mime (info, "image/png");
  pwayl_offer_info_add_mime (info, "text/plain;charset=utf-8");

  targets = pwayl_offer_targets (info);
  best = pwayl_offer_best_mime (info);

  if (pipe2 (fds, O_CLOEXEC) == 0)
    {
      ssize_t n = write (fds[1], png_signature, sizeof png_signature - 1);
      wrote_raw = n == (ssize_t) (sizeof png_signature - 1);
      close (fds[1]);
      raw = pwayl_read_fd_as_string (fds[0], false);
      close (fds[0]);
    }
  else
    raw = Qnil;

  Lisp_Object best_mime = best ? build_string (best) : Qnil;
  bool deduplicated = info->n_mimes == 3;
  bool has_png = pwayl_offer_info_has_mime (info, "image/png");
  bool missing_svg = !pwayl_offer_info_has_mime (info, "image/svg+xml");
  bool raw_bytes = (wrote_raw
		    && STRINGP (raw)
		    && !STRING_MULTIBYTE (raw)
		    && SBYTES (raw) == (ptrdiff_t) (sizeof png_signature - 1)
		    && memcmp (SSDATA (raw), png_signature,
			       sizeof png_signature - 1) == 0);

  pwayl_offer_info_free (info);

  return listn (14,
		intern_c_string (":targets"), targets,
		intern_c_string (":best-mime"), best_mime,
		intern_c_string (":deduplicated"),
		deduplicated ? Qt : Qnil,
		intern_c_string (":has-image-png"),
		has_png ? Qt : Qnil,
		intern_c_string (":missing-svg"),
		missing_svg ? Qt : Qnil,
		intern_c_string (":raw-bytes"), raw,
		intern_c_string (":raw-bytes-ok"),
		raw_bytes ? Qt : Qnil);
}

DEFUN ("pwayl-selection-test-media-source",
       Fwl_selection_test_media_source,
       Swl_selection_test_media_source, 0, 0, 0,
       doc: /* Return diagnostics for non-text selection sources.
This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (void)
{
  static const char png_signature[] = "\211PNG\r\n\032\n";
  Lisp_Object selection = intern_c_string ("CLIPBOARD");
  Lisp_Object image_png = intern_c_string ("image/png");
  Lisp_Object text_plain_utf8 = intern_c_string ("text/plain;charset=utf-8");
  Lisp_Object carrier = build_string ("x");
  Lisp_Object raw = make_unibyte_string (png_signature,
					 sizeof png_signature - 1);
  Lisp_Object targets, converted, local, text, text_source;
  bool has_png = false;
  bool has_text = false;

  Fput_text_property (make_fixnum (0), make_fixnum (SCHARS (carrier)),
		      image_png, raw, carrier);

  targets = pwayl_selection_source_targets (selection, carrier);
  for (int i = 0; i < ASIZE (targets); i++)
    {
      if (EQ (AREF (targets, i), image_png))
	has_png = true;
      if (EQ (AREF (targets, i), text_plain_utf8))
	has_text = true;
    }

  converted = pwayl_selection_data_string
    (pwayl_selection_convert (selection, image_png, carrier, false));
  local = pwayl_selection_data_string
    (pwayl_selection_convert (selection, image_png, carrier, true));

  text_source = build_string ("abc");
  text = pwayl_selection_data_string
    (pwayl_selection_convert (selection, text_plain_utf8, text_source, false));

  bool raw_ok = (STRINGP (converted)
		 && !STRING_MULTIBYTE (converted)
		 && SBYTES (converted)
		    == (ptrdiff_t) (sizeof png_signature - 1)
		 && memcmp (SSDATA (converted), png_signature,
			    sizeof png_signature - 1) == 0);
  bool local_ok = (STRINGP (local)
		   && !STRING_MULTIBYTE (local)
		   && SBYTES (local) == (ptrdiff_t) (sizeof png_signature - 1)
		   && memcmp (SSDATA (local), png_signature,
			      sizeof png_signature - 1) == 0);
  bool text_ok = (STRINGP (text)
		  && !STRING_MULTIBYTE (text)
		  && SBYTES (text) == 3
		  && memcmp (SSDATA (text), "abc", 3) == 0);

  return listn (16,
		intern_c_string (":targets"), targets,
		intern_c_string (":has-image-png"),
		has_png ? Qt : Qnil,
		intern_c_string (":has-text"),
		has_text ? Qt : Qnil,
		intern_c_string (":raw-bytes"), converted,
		intern_c_string (":raw-bytes-ok"),
		raw_ok ? Qt : Qnil,
		intern_c_string (":local-bytes-ok"),
		local_ok ? Qt : Qnil,
		intern_c_string (":text-bytes"), text,
		intern_c_string (":text-bytes-ok"),
		text_ok ? Qt : Qnil);
}

static void
pwayl_defsubr_pwaylselect_tests (void)
{
  defsubr (&Swl_selection_test_dnd_local_source);
  defsubr (&Swl_selection_test_dnd_timeouts);
  defsubr (&Swl_selection_test_state);
  defsubr (&Swl_selection_test_dnd_frame_clear);
  defsubr (&Swl_selection_test_write_timeout);
  defsubr (&Swl_selection_test_media_offer);
  defsubr (&Swl_selection_test_media_source);
}
