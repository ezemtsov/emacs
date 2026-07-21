/* Test hooks for Wayland frame functions (pwaylfns.c).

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

/* This file is textually included by pwaylfns.c when Emacs is configured
   with --enable-pwayl-skia-test-hooks; it is not compiled standalone.
   The hooks poke pwaylfns.c-internal static state on purpose, which is
   why they live in the host's translation unit rather than a separate
   object file.  Development / smoke-test use only: not for upstream.  */

/* Forward declarations for the DEFUNs below.  In regular source
   files make-docfile generates these in globals.h; it does not
   scan this textually-included file.  */
EXFUN (Fwl_skia_test_mouse_absolute_position, 1);

DEFUN ("pwayl-skia-test-mouse-absolute-position",
       Fwl_skia_test_mouse_absolute_position,
       Swl_skia_test_mouse_absolute_position, 0, 1, 0,
       doc: /* Return non-nil if Wayland cached pointer coordinates are
reported.  This is only available in PWAYL_SKIA_TEST_HOOKS builds.  */)
  (Lisp_Object frame)
{
  struct frame *f = decode_window_system_frame (frame);
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  struct frame *saved_pointer_focus = dpyinfo->pointer_focus;
  int saved_pointer_x = dpyinfo->pointer_x;
  int saved_pointer_y = dpyinfo->pointer_y;
  Lisp_Object expected, actual;

  dpyinfo->pointer_focus = f;
  dpyinfo->pointer_x = 23;
  dpyinfo->pointer_y = 37;

  expected = Fcons (make_fixnum (f->left_pos + dpyinfo->pointer_x),
		    make_fixnum (f->top_pos + dpyinfo->pointer_y));
  actual = Fwayland_mouse_absolute_pixel_position ();

  dpyinfo->pointer_focus = saved_pointer_focus;
  dpyinfo->pointer_x = saved_pointer_x;
  dpyinfo->pointer_y = saved_pointer_y;

  return Fequal (actual, expected);
}

static void
pwayl_defsubr_pwaylfns_tests (void)
{
  defsubr (&Swl_skia_test_mouse_absolute_position);
}
