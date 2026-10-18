/* Lisp frame functions for the native Wayland backend.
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
#include "dispextern.h"
#include "termhooks.h"
#include "font.h"
#include "fontset.h"

#include "pwaylterm.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>		/* GL teardown in pwayl_resize_surface */
#include <math.h>
#include <string.h>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"

/* Decode the color named by ARG, signaling if it is not a defined
   color.  MONO is unused, as there are no monochrome Wayland
   displays.  */
static unsigned long
pwayl_decode_color (struct frame *f, Lisp_Object arg, unsigned long mono)
{
  Emacs_Color cdef;

  CHECK_STRING (arg);
  if (pwayl_defined_color (f, SSDATA (arg), &cdef, false, false))
    return cdef.pixel;
  signal_error ("Undefined color", arg);
}

static unsigned long
pwayl_cursor_foreground_pixel (struct frame *f)
{
  if (!NILP (Vx_cursor_fore_pixel))
    return pwayl_decode_color (f, Vx_cursor_fore_pixel, WHITE_PIX_DEFAULT (f));

  return FRAME_BACKGROUND_PIXEL (f);
}

/* Frame-parameter handlers for colors cached in the frame output.
   pwayl_clear_frame reads FRAME_BACKGROUND_PIXEL, so the pixel must
   track the parameter or empty areas keep the stale initial color.  */
static void
pwayl_set_foreground_color (struct frame *f, Lisp_Object arg,
			    Lisp_Object oldval)
{
  struct pwayl_frame_output *out = FRAME_X_OUTPUT (f);
  unsigned long fg, old_fg;

  fg = pwayl_decode_color (f, arg, BLACK_PIX_DEFAULT (f));

  block_input ();
  old_fg = FRAME_FOREGROUND_PIXEL (f);
  FRAME_FOREGROUND_PIXEL (f) = fg;
  out->foreground_color = fg;
  if (out->cursor_color == old_fg)
    out->cursor_color = fg;
  unblock_input ();

  update_face_from_frame_parameter (f, Qforeground_color, arg);
  if (FRAME_VISIBLE_P (f))
    SET_FRAME_GARBAGED (f);
}

static void
pwayl_set_background_color (struct frame *f, Lisp_Object arg,
			    Lisp_Object oldval)
{
  struct pwayl_frame_output *out = FRAME_X_OUTPUT (f);
  unsigned long bg;

  bg = pwayl_decode_color (f, arg, WHITE_PIX_DEFAULT (f));

  block_input ();
  FRAME_BACKGROUND_PIXEL (f) = bg;
  if (FRAME_VISIBLE_P (f))
    pwayl_clear_frame (f);
  out->background_color = bg;
  out->cursor_foreground_color = pwayl_cursor_foreground_pixel (f);
  unblock_input ();

  update_face_from_frame_parameter (f, Qbackground_color, arg);
  if (FRAME_VISIBLE_P (f))
    SET_FRAME_GARBAGED (f);
}

static void
pwayl_set_border_color (struct frame *f, Lisp_Object arg, Lisp_Object oldval)
{
  struct pwayl_frame_output *out = FRAME_X_OUTPUT (f);
  unsigned long border;

  border = pwayl_decode_color (f, arg, BLACK_PIX_DEFAULT (f));

  block_input ();
  out->border_color = border;
  unblock_input ();

  update_face_from_frame_parameter (f, Qborder_color, arg);
  if (FRAME_VISIBLE_P (f))
    SET_FRAME_GARBAGED (f);
}

static void
pwayl_set_cursor_color (struct frame *f, Lisp_Object arg, Lisp_Object oldval)
{
  struct pwayl_frame_output *out = FRAME_X_OUTPUT (f);
  unsigned long fore_pixel, pixel;

  fore_pixel = pwayl_cursor_foreground_pixel (f);
  pixel = pwayl_decode_color (f, arg, BLACK_PIX_DEFAULT (f));

  /* Keep the text cursor visible against the frame background.  */
  if (pixel == FRAME_BACKGROUND_PIXEL (f))
    {
      pixel = FRAME_FOREGROUND_PIXEL (f);
      if (pixel == fore_pixel)
	fore_pixel = FRAME_BACKGROUND_PIXEL (f);
    }

  block_input ();
  out->cursor_foreground_color = fore_pixel;
  out->cursor_color = pixel;
  unblock_input ();

  update_face_from_frame_parameter (f, Qcursor_color, arg);
  if (FRAME_VISIBLE_P (f))
    {
      gui_update_cursor (f, false);
      gui_update_cursor (f, true);
      SET_FRAME_GARBAGED (f);
    }
}

static void
pwayl_set_cursor_type (struct frame *f, Lisp_Object arg, Lisp_Object oldval)
{
  set_frame_cursor_types (f, arg);
  if (FRAME_VISIBLE_P (f))
    {
      gui_update_cursor (f, false);
      gui_update_cursor (f, true);
    }
}

static void
pwayl_set_name_internal (struct frame *f, Lisp_Object name)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->xdg_toplevel)
    return;

  CHECK_STRING (name);
  Lisp_Object encoded_name = ENCODE_UTF_8 (name);
  const char *title_bytes = SSDATA (encoded_name);
  ptrdiff_t title_len = strlen (title_bytes);
  ptrdiff_t send_len = min (title_len, pwayl_request_string_max_bytes (0));
  if (send_len < title_len)
    send_len = pwayl_utf8_prefix_bytes (title_bytes, send_len);
  char *title = pwayl_xmemdup0 (title_bytes, send_len);

  block_input ();
  xdg_toplevel_set_title (out->xdg_toplevel, title);
  char *old_title = out->toplevel_title;
  out->toplevel_title = title;
  pwayl_display_info_flush (FRAME_DISPLAY_INFO (f));
  unblock_input ();
  xfree (old_title);
}

static void
pwayl_set_name (struct frame *f, Lisp_Object name, bool explicit)
{
  if (explicit)
    {
      if (f->explicit_name && NILP (name))
	update_mode_lines = 12;
      f->explicit_name = !NILP (name);
    }
  else if (f->explicit_name)
    return;

  if (NILP (name))
    name = build_string (EMACS_CLASS);
  else
    CHECK_STRING (name);

  if (!NILP (Fstring_equal (name, f->name)))
    return;

  fset_name (f, name);

  if (!NILP (f->title))
    name = f->title;

  pwayl_set_name_internal (f, name);
}

static void
pwayl_explicitly_set_name (struct frame *f, Lisp_Object arg,
			   Lisp_Object oldval)
{
  pwayl_set_name (f, arg, true);
}

void
pwayl_implicitly_set_name (struct frame *f, Lisp_Object arg,
			   Lisp_Object oldval)
{
  pwayl_set_name (f, arg, false);
}

static void
pwayl_set_title (struct frame *f, Lisp_Object name, Lisp_Object old_name)
{
  if (EQ (name, f->title))
    return;

  update_mode_lines = 22;
  fset_title (f, name);

  if (NILP (name))
    name = f->name;
  else
    CHECK_STRING (name);

  pwayl_set_name_internal (f, name);
}

static void
pwayl_set_child_frame_border_width (struct frame *f, Lisp_Object arg,
				    Lisp_Object oldval)
{
  int border;

  if (NILP (arg))
    border = -1;
  else if (RANGED_FIXNUMP (0, arg, INT_MAX))
    border = XFIXNAT (arg);
  else
    signal_error ("Invalid child frame border width", arg);

  if (border != FRAME_CHILD_FRAME_BORDER_WIDTH (f))
    {
      f->child_frame_border_width = border;
      if (FRAME_PWAYL_SURFACE (f))
	{
	  adjust_frame_size (f, -1, -1, 3, false,
			     Qchild_frame_border_width);
	  pwayl_clear_under_internal_border (f);
	  SET_FRAME_GARBAGED (f);
	}
    }
}

static void
pwayl_set_internal_border_width (struct frame *f, Lisp_Object arg,
				 Lisp_Object oldval)
{
  int border = check_int_nonnegative (arg);

  if (border != FRAME_INTERNAL_BORDER_WIDTH (f))
    {
      f->internal_border_width = border;
      if (FRAME_PWAYL_SURFACE (f))
	{
	  adjust_frame_size (f, -1, -1, 3, false, Qinternal_border_width);
	  pwayl_clear_under_internal_border (f);
	  SET_FRAME_GARBAGED (f);
	}
    }
}

static void
pwayl_change_menu_bar_height (struct frame *f, int height)
{
  int unit = FRAME_LINE_HEIGHT (f);
  int old_height = FRAME_MENU_BAR_HEIGHT (f);
  int lines = (height + unit - 1) / unit;

  fset_redisplay (f);

  FRAME_MENU_BAR_HEIGHT (f) = height;
  FRAME_MENU_BAR_LINES (f) = lines;
  store_frame_param (f, Qmenu_bar_lines, make_fixnum (lines));

  if (FRAME_PWAYL_SURFACE (f) && FRAME_MENU_BAR_HEIGHT (f) == 0)
    {
      clear_frame (f);
      clear_current_matrices (f);
    }

  if ((height < old_height) && WINDOWP (f->menu_bar_window))
    clear_glyph_matrix (XWINDOW (f->menu_bar_window)->current_matrix);

  if (height != old_height)
    adjust_frame_size (f, -1, -1, 3, true, Qmenu_bar_lines);

  adjust_frame_glyphs (f);
  SET_FRAME_GARBAGED (f);
  if (FRAME_PWAYL_SURFACE (f))
    pwayl_clear_under_internal_border (f);
}

static void
pwayl_set_menu_bar_lines (struct frame *f, Lisp_Object value,
			  Lisp_Object oldval)
{
  int nlines;

  if (FRAME_MINIBUF_ONLY_P (f) || FRAME_PARENT_FRAME (f))
    return;

  if (TYPE_RANGED_FIXNUMP (int, value))
    nlines = XFIXNUM (value);
  else
    nlines = 0;

  if (nlines != FRAME_MENU_BAR_LINES (f))
    pwayl_change_menu_bar_height (f, nlines * FRAME_LINE_HEIGHT (f));
}

static void
pwayl_set_tab_bar_lines (struct frame *f, Lisp_Object value,
			 Lisp_Object oldval)
{
  int nlines;

  if (FRAME_MINIBUF_ONLY_P (f))
    return;

  if (RANGED_FIXNUMP (0, value, INT_MAX))
    nlines = XFIXNAT (value);
  else
    nlines = 0;

  pwayl_change_tab_bar_height (f, nlines * FRAME_LINE_HEIGHT (f));
}

static void
pwayl_set_tool_bar_lines (struct frame *f, Lisp_Object value,
			  Lisp_Object oldval)
{
  int nlines;

  if (FRAME_MINIBUF_ONLY_P (f))
    {
      f->tool_bar_resized = true;
      return;
    }

  if (RANGED_FIXNUMP (0, value, INT_MAX))
    nlines = XFIXNAT (value);
  else
    nlines = 0;

  pwayl_change_tool_bar_height (f, nlines * FRAME_LINE_HEIGHT (f));
}

static void
pwayl_set_tool_bar_position (struct frame *f, Lisp_Object new_value,
			     Lisp_Object old_value)
{
  if (!EQ (new_value, Qtop) && !EQ (new_value, Qbottom))
    error ("Tool bar position must be either `top' or `bottom'");

  if (EQ (new_value, old_value))
    return;

  fset_tool_bar_position (f, new_value);
  adjust_frame_size (f, -1, -1, 3, false, Qtool_bar_position);
  adjust_frame_glyphs (f);
  SET_FRAME_GARBAGED (f);
  if (FRAME_PWAYL_SURFACE (f))
    pwayl_clear_under_internal_border (f);
}

void
pwayl_change_tool_bar_height (struct frame *f, int height)
{
  int unit = FRAME_LINE_HEIGHT (f);
  int old_height = FRAME_TOOL_BAR_HEIGHT (f);
  int lines = (height + unit - 1) / unit;
  Lisp_Object fullscreen = get_frame_param (f, Qfullscreen);

  fset_redisplay (f);

  FRAME_TOOL_BAR_HEIGHT (f) = height;
  FRAME_TOOL_BAR_LINES (f) = lines;
  store_frame_param (f, Qtool_bar_lines, make_fixnum (lines));

  if (FRAME_PWAYL_SURFACE (f) && FRAME_TOOL_BAR_HEIGHT (f) == 0)
    {
      clear_frame (f);
      clear_current_matrices (f);
    }

  if ((height < old_height) && WINDOWP (f->tool_bar_window))
    clear_glyph_matrix (XWINDOW (f->tool_bar_window)->current_matrix);

  if (!f->tool_bar_resized)
    {
      if (NILP (fullscreen) || EQ (fullscreen, Qfullwidth))
	adjust_frame_size (f, FRAME_TEXT_WIDTH (f), FRAME_TEXT_HEIGHT (f),
			   1, false, Qtool_bar_lines);
      else
	adjust_frame_size (f, -1, -1, 4, false, Qtool_bar_lines);

      f->tool_bar_resized = f->tool_bar_redisplayed;
    }
  else
    adjust_frame_size (f, -1, -1, 3, false, Qtool_bar_lines);

  adjust_frame_glyphs (f);
  SET_FRAME_GARBAGED (f);
  if (FRAME_PWAYL_SURFACE (f))
    pwayl_clear_under_internal_border (f);
}

void
pwayl_change_tab_bar_height (struct frame *f, int height)
{
  int unit = FRAME_LINE_HEIGHT (f);
  int old_height = FRAME_TAB_BAR_HEIGHT (f);
  Lisp_Object fullscreen = get_frame_param (f, Qfullscreen);

  int lines = height / unit;
  if (lines == 0 && height != 0)
    lines = 1;

  fset_redisplay (f);

  FRAME_TAB_BAR_HEIGHT (f) = height;
  FRAME_TAB_BAR_LINES (f) = lines;
  store_frame_param (f, Qtab_bar_lines, make_fixnum (lines));

  if (FRAME_PWAYL_SURFACE (f) && FRAME_TAB_BAR_HEIGHT (f) == 0)
    {
      clear_frame (f);
      clear_current_matrices (f);
    }

  if ((height < old_height) && WINDOWP (f->tab_bar_window))
    clear_glyph_matrix (XWINDOW (f->tab_bar_window)->current_matrix);

  if (!f->tab_bar_resized)
    {
      if (NILP (fullscreen) || EQ (fullscreen, Qfullwidth))
	adjust_frame_size (f, FRAME_TEXT_WIDTH (f), FRAME_TEXT_HEIGHT (f),
			   1, false, Qtab_bar_lines);
      else
	adjust_frame_size (f, -1, -1, 4, false, Qtab_bar_lines);

      f->tab_bar_resized = f->tab_bar_redisplayed;
    }
  else
    adjust_frame_size (f, -1, -1, 3, false, Qtab_bar_lines);

  adjust_frame_glyphs (f);
  SET_FRAME_GARBAGED (f);
  if (FRAME_PWAYL_SURFACE (f))
    pwayl_clear_under_internal_border (f);
}

static void
pwayl_set_parent_frame (struct frame *f, Lisp_Object new_value,
			Lisp_Object old_value)
{
  struct frame *p = NULL;

  if (!NILP (new_value)
      && (!FRAMEP (new_value)
	  || !FRAME_LIVE_P (p = XFRAME (new_value))
	  || !FRAME_PWAYL_P (p)
	  || FRAME_DISPLAY_INFO (p) != FRAME_DISPLAY_INFO (f)))
    {
      store_frame_param (f, Qparent_frame, old_value);
      error ("Invalid specification of `parent-frame'");
    }

  if (p != FRAME_PARENT_FRAME (f)
      && !pwayl_reparent_frame (f, new_value))
    {
      store_frame_param (f, Qparent_frame, old_value);
      error ("Failed to reparent Wayland frame");
    }
}

static void
pwayl_set_override_redirect (struct frame *f, Lisp_Object new_value,
			     Lisp_Object old_value)
{
  bool value = !NILP (new_value);

  if (FRAME_PWAYL_SURFACE (f) && value != FRAME_OVERRIDE_REDIRECT (f))
    {
      store_frame_param (f, Qoverride_redirect, old_value);
      error ("Cannot change `override-redirect' of a Wayland frame"
	     " after creation");
    }

  FRAME_OVERRIDE_REDIRECT (f) = value;
}

static void
pwayl_set_no_focus_on_map (struct frame *f, Lisp_Object new_value,
			   Lisp_Object old_value)
{
  if (!EQ (new_value, old_value))
    FRAME_NO_FOCUS_ON_MAP (f) = !NILP (new_value);
}

static void
pwayl_set_no_accept_focus (struct frame *f, Lisp_Object new_value,
			   Lisp_Object old_value)
{
  if (!EQ (new_value, old_value))
    {
      FRAME_NO_ACCEPT_FOCUS (f) = !NILP (new_value);
      if (FRAME_NO_ACCEPT_FOCUS (f))
	{
	  Lisp_Object parent = f->parent_frame;
	  if (FRAMEP (parent) && FRAME_LIVE_P (XFRAME (parent)))
	    fset_focus_frame (f, parent);
	}
      else if (FRAMEP (FRAME_FOCUS_FRAME (f))
	       && EQ (FRAME_FOCUS_FRAME (f), f->parent_frame))
	fset_focus_frame (f, Qnil);
    }
}

static void
pwayl_set_alpha_background (struct frame *f, Lisp_Object new_value,
			    Lisp_Object old_value)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  bool old_needs_alpha = pwayl_frame_needs_buffer_alpha (f);

  gui_set_alpha_background (f, new_value, old_value);

  if (out && out->surface)
    {
      block_input ();
      if (old_needs_alpha != pwayl_frame_needs_buffer_alpha (f)
	  && !pwayl_update_frame_buffer_alpha (f))
	{
	  unblock_input ();
	  gui_set_alpha_background (f, old_value, new_value);
	  error ("Failed to update Wayland frame alpha buffer");
	}
      unblock_input ();
    }
}

static void
pwayl_set_blur_background (struct frame *f, Lisp_Object new_value,
			   Lisp_Object old_value)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !out->background_effect
      || NILP (new_value) == NILP (old_value))
    return;

  block_input ();
  pwayl_update_surface_regions (out);
  if (FRAME_VISIBLE_P (f) && out->surface_mapped)
    flush_frame (f);
  unblock_input ();
}

static uint32_t
pwayl_requested_decoration_mode (struct frame *f)
{
  return FRAME_UNDECORATED (f)
    ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
    : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

static void
pwayl_request_decoration_mode (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  uint32_t mode;

  if (!out || !out->toplevel_decoration)
    return;

  mode = pwayl_requested_decoration_mode (f);
  if (out->decoration_requested_mode == mode)
    return;

  zxdg_toplevel_decoration_v1_set_mode (out->toplevel_decoration, mode);
  out->decoration_requested_mode = mode;
  pwayl_display_info_flush (out->display_info);
}

static void
pwayl_set_undecorated (struct frame *f, Lisp_Object new_value,
		       Lisp_Object old_value)
{
  if (!EQ (new_value, old_value))
    {
      FRAME_UNDECORATED (f) = !NILP (new_value);
      block_input ();
      pwayl_request_decoration_mode (f);
      unblock_input ();
    }
}

/* The frame-parameter handler table; a NULL entry means the parameter
   has no window-system effect here.  */
frame_parm_handler pwayl_frame_parm_handlers[] =
  {
    gui_set_autoraise,
    gui_set_autolower,
    pwayl_set_background_color,
    pwayl_set_border_color,
    gui_set_border_width,
    pwayl_set_cursor_color,
    pwayl_set_cursor_type,
    gui_set_font,
    pwayl_set_foreground_color,
    NULL,			/* icon_name */
    NULL,			/* icon_type */
    pwayl_set_child_frame_border_width,
    pwayl_set_internal_border_width,
    gui_set_right_divider_width,
    gui_set_bottom_divider_width,
    pwayl_set_menu_bar_lines,
    NULL,			/* mouse_color */
    pwayl_explicitly_set_name,
    gui_set_scroll_bar_width,
    gui_set_scroll_bar_height,
    pwayl_set_title,
    gui_set_unsplittable,
    gui_set_vertical_scroll_bars,
    gui_set_horizontal_scroll_bars,
    gui_set_visibility,
    pwayl_set_tab_bar_lines,
    pwayl_set_tool_bar_lines,
    NULL,			/* scroll_bar_foreground */
    NULL,			/* scroll_bar_background */
    gui_set_screen_gamma,
    gui_set_line_spacing,
    gui_set_left_fringe,
    gui_set_right_fringe,
    NULL,			/* wait_for_wm */
    gui_set_fullscreen,
    gui_set_font_backend,
    gui_set_alpha,
    NULL,			/* sticky */
    pwayl_set_tool_bar_position,
    NULL,			/* inhibit_double_buffering */
    pwayl_set_undecorated,
    pwayl_set_parent_frame,
    NULL,			/* skip_taskbar */
    pwayl_set_no_focus_on_map,
    pwayl_set_no_accept_focus,
    NULL,			/* z_group */
    pwayl_set_override_redirect,
    gui_set_no_special_glyphs,
    pwayl_set_alpha_background,
    gui_set_borders_respect_alpha_background,
    NULL,			/* use_frame_synchronization */
    pwayl_set_blur_background,
    NULL,			/* display */
    NULL,			/* left */
    NULL,			/* top */
    NULL,			/* width */
    NULL,			/* height */
    NULL,			/* parent_id */
    NULL,			/* window_id */
    NULL,			/* outer_window_id */
    NULL,			/* explicit_name */
    NULL,			/* modeline */
    NULL,			/* buffer_list */
    NULL,			/* buried_buffer_list */
  };

/* Provide a default font, trying a list of names until one opens.  */
void
pwayl_default_font_parameter (struct frame *f, Lisp_Object parms)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  Lisp_Object font_param = gui_display_get_arg (dpyinfo, parms, Qfont,
						NULL, NULL, RES_TYPE_STRING);
  if (BASE_EQ (font_param, Qunbound))
    font_param = Qnil;

  Lisp_Object font
    = (!NILP (font_param) ? font_param
       : gui_display_get_arg (dpyinfo, parms, Qfont, "font", "Font",
			      RES_TYPE_STRING));

  if (!FONTP (font) && !STRINGP (font))
    {
      const char *names[] = {
	"monospace-10",
	"-misc-fixed-medium-r-normal-*-*-140-*-*-c-*-iso8859-1",
	"-*-*-medium-r-normal-*-*-140-*-*-c-*-iso8859-1",
	"fixed",
	NULL
      };

      for (int i = 0; names[i]; i++)
	{
	  font = font_open_by_name (f, build_unibyte_string (names[i]));
	  if (!NILP (font))
	    break;
	}
      if (NILP (font))
	error ("No suitable font was found");
    }

  gui_default_parameter (f, parms, Qfont, font, "font", "Font",
			 RES_TYPE_STRING);
}

/* Publish the surface regions derived from the buffer's translucency:
   mark the whole surface opaque when the submitted buffer has no useful
   alpha, or clear the opaque region so the compositor honors buffer
   alpha and, if the frame's blur-background parameter is set, have the
   compositor blur what lies behind the whole surface.  Oversized regions
   are clipped to the surface, so resizing needs no region updates.  */
void
pwayl_update_surface_regions (struct pwayl_frame_output *out)
{
  struct frame *f = out->frame;
  bool translucent = (f && (pwayl_frame_needs_buffer_alpha (f)
			    || pwayl_frame_alpha (f) < 1.0));
  /* Not get_frame_param: this also runs from Wayland listeners, which
     must not quit.  */
  Lisp_Object blur_param
    = translucent ? assq_no_quit (Qblur_background, f->param_alist) : Qnil;
  bool blur = (out->background_effect && CONSP (blur_param)
	       && !NILP (XCDR (blur_param)));
  struct wl_region *region = NULL;

  if (out->opaque_region_set == !translucent && out->blur_region_set == blur)
    return;
  if (!translucent || blur)
    {
      region = wl_compositor_create_region (out->display_info->compositor);
      if (!region)
	return;
      wl_region_add (region, 0, 0, INT_MAX, INT_MAX);
    }
  if (out->opaque_region_set != !translucent)
    wl_surface_set_opaque_region (out->surface, translucent ? NULL : region);
  if (out->blur_region_set != blur)
    ext_background_effect_surface_v1_set_blur_region
      (out->background_effect, blur ? region : NULL);
  out->opaque_region_set = !translucent;
  out->blur_region_set = blur;
  out->surface_regions_dirty = true;
  if (region)
    wl_region_destroy (region);
}

/* Clamp LOGICAL so that its device extent at OUT's scale fits the GL
   render-target limit (a no-op before the first GL context exists,
   while the limit is still unknown).  The render buffer, the
   wp_viewport destination and the frame layout must shrink together:
   clamping only the buffer makes the compositor scale it back up to
   the unclamped window, distorting the content and misaligning the
   pointer.  */
static int
pwayl_clamp_logical_size (struct pwayl_frame_output *out, int logical)
{
  int limit = out->display_info->skia.max_render_target_size;

  if (limit > 0 && logical > 0)
    {
      int max_logical = (int) (limit / pwayl_frame_output_scale (out));

      if (max_logical > 0)
	logical = min (logical, max_logical);
    }
  return logical;
}

int
pwayl_surface_buffer_scale (struct pwayl_frame_output *out)
{
  int scale;

  if (!out || out->scale <= 1.0)
    return 1;

  scale = (int) out->scale;
  if (scale < out->scale)
    scale++;
  return max (scale, 1);
}

static bool pwayl_reposition_xdg_popup (struct frame *f, int width,
					int height);

static bool
pwayl_surface_target_logical_size (struct frame *f, int *width, int *height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return false;

  switch (out->surface_role)
    {
    case PWAYL_SURFACE_ROLE_TOPLEVEL:
      if (out->configured_width <= 0 && out->configured_height <= 0)
	return false;
      *width = (out->configured_width > 0
		? out->configured_width
		: pwayl_logical_size (out, FRAME_PIXEL_WIDTH (f)));
      *height = (out->configured_height > 0
		 ? out->configured_height
		 : pwayl_logical_size (out, FRAME_PIXEL_HEIGHT (f)));
      return true;

    case PWAYL_SURFACE_ROLE_SUBSURFACE:
    case PWAYL_SURFACE_ROLE_POPUP:
      *width = (out->requested_width > 0
		? out->requested_width
		: pwayl_logical_size (out, FRAME_PIXEL_WIDTH (f)));
      *height = (out->requested_height > 0
		 ? out->requested_height
		 : pwayl_logical_size (out, FRAME_PIXEL_HEIGHT (f)));
      return true;

    case PWAYL_SURFACE_ROLE_NONE:
    default:
      return false;
    }
}

static bool
pwayl_apply_logical_surface_size (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || width <= 0 || height <= 0)
    return false;

  int physical_width = pwayl_physical_size (out, width);
  int physical_height = pwayl_physical_size (out, height);
  bool stale = (physical_width != out->render_width
		|| physical_height != out->render_height
		|| width != out->applied_width
		|| height != out->applied_height);

  if (!pwayl_resize_surface (f, physical_width, physical_height))
    return false;

  if (out->viewport)
    wp_viewport_set_destination (out->viewport, width, height);
  else
    wl_surface_set_buffer_scale (out->surface,
				 pwayl_surface_buffer_scale (out));

  out->applied_width = width;
  out->applied_height = height;
  return stale;
}

static bool
pwayl_apply_surface_logical_size (struct frame *f, int width, int height,
				  bool resize_buffer, bool resize_frame,
				  bool delay, bool safe)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  bool buffer_stale = false;
  bool grid_stale = false;

  /* Clamp here, where both the buffer and the frame grid are driven,
     so they shrink together with the viewport destination and the
     stale test below settles once the clamped size is applied.  */
  if (out)
    {
      width = pwayl_clamp_logical_size (out, width);
      height = pwayl_clamp_logical_size (out, height);
      if (out->surface_role == PWAYL_SURFACE_ROLE_POPUP
	  && out->xdg_popup && out->surface_mapped)
	pwayl_reposition_xdg_popup (f, width, height);
    }

  int physical_width = pwayl_physical_size (out, width);
  int physical_height = pwayl_physical_size (out, height);

  if (resize_buffer)
    buffer_stale = pwayl_apply_logical_surface_size (f, width, height);

  if (resize_frame)
    grid_stale = (physical_width != FRAME_PIXEL_WIDTH (f)
		  || physical_height != FRAME_PIXEL_HEIGHT (f));

  if (resize_frame && (grid_stale || buffer_stale))
    change_frame_size (f, physical_width, physical_height, false, delay,
		       safe);
  if (grid_stale || buffer_stale)
    SET_FRAME_GARBAGED (f);

  return grid_stale || buffer_stale;
}

bool
pwayl_apply_requested_child_size (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || width <= 0 || height <= 0)
    return false;
  eassert (out->surface_role == PWAYL_SURFACE_ROLE_SUBSURFACE
	   || out->surface_role == PWAYL_SURFACE_ROLE_POPUP);

  width = pwayl_logical_size (out, width);
  height = pwayl_logical_size (out, height);
  out->requested_width = width;
  out->requested_height = height;
  return pwayl_apply_surface_logical_size (f, width, height, true, true,
					true, false);
}

/* Resize frame F to the compositor-configured xdg_toplevel size.  With
   RESIZE_BUFFER, also resize the render buffer to match.  SAFE is passed to
   change_frame_size.  Return false if no compositor size has been configured.
   Only toplevel configure is allowed to drive Emacs frame size.  */
bool
pwayl_apply_configured_toplevel_size (struct frame *f, bool safe,
				      bool resize_buffer)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  int width, height;

  if (!out || out->surface_role != PWAYL_SURFACE_ROLE_TOPLEVEL
      || !pwayl_surface_target_logical_size (f, &width, &height))
    return false;

  pwayl_apply_surface_logical_size (f, width, height, resize_buffer, true,
				 false, safe);
  return true;
}

/* Re-lay F out at the display scale: re-derive its buffer and grid
   size from the logical size it shows on screen (the configured or
   requested one, else the one the viewport shows).  */
bool
pwayl_apply_scale_to_current_size (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  int width, height;

  if (!out)
    return false;

  if (!pwayl_surface_target_logical_size (f, &width, &height))
    {
      width = out->applied_width;
      height = out->applied_height;
    }
  out->scale = out->display_info->scale;
  if (!out->surface || width <= 0 || height <= 0)
    return false;

  pwayl_apply_surface_logical_size (f, width, height, true, true, false,
				    false);
  return true;
}

/* The compositor sends xdg_surface.configure to begin (and re-negotiate)
   the surface's lifecycle; we must ack it before attaching the first
   buffer, or the surface never maps.  */
static void
pwayl_xdg_surface_configure (void *data, struct xdg_surface *xdg_surface,
			     uint32_t serial)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  /* Ack only after the role object's own configure, which precedes
     the xdg_surface.configure that ends each configure sequence.  */
  if (out->surface_role == PWAYL_SURFACE_ROLE_POPUP
      && (!out->xdg_popup || !out->popup_configure_seen))
    return;
  if (out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL
      && (!out->xdg_toplevel || !out->toplevel_configure_seen))
    return;

  xdg_surface_ack_configure (xdg_surface, serial);
  /* First configure: force a redraw so the toplevel maps and presents;
     the present path deferred every commit while unconfigured.  */
  if (!out->configured && out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL)
    SET_FRAME_GARBAGED (f);
  out->configured = true;

  /* Adopt compositor-driven size only for toplevels.  Popup configure data
     describes popup placement and is kept separate from Emacs frame size.  */
  if (out->skia.render_fbo)
    {
      if (out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL)
	pwayl_apply_configured_toplevel_size (f, false, true);
      else if (out->surface_role == PWAYL_SURFACE_ROLE_POPUP)
	{
	  int width, height;

	  if (pwayl_surface_target_logical_size (f, &width, &height))
	    pwayl_apply_surface_logical_size (f, width, height, true, false,
					   false, false);
	}
    }
}

static const struct xdg_surface_listener pwayl_xdg_surface_listener = {
  .configure = pwayl_xdg_surface_configure,
};

/* Record whether F's toplevel is suspended (xdg-shell v6), which
   frame_redisplay_p consults.  */
static void
pwayl_set_toplevel_suspended (struct frame *f, bool suspended)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  /* Its contents changed unseen, so redraw the whole frame.  */
  if (out->toplevel_suspended && !suspended)
    SET_FRAME_GARBAGED (f);
  out->toplevel_suspended = suspended;
}

/* xdg_toplevel.configure: record the size and window state the
   compositor chose; the xdg_surface.configure that follows applies
   them.  */
static void
pwayl_xdg_toplevel_configure (void *data, struct xdg_toplevel *xdg_toplevel,
			      int32_t width, int32_t height,
			      struct wl_array *states)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  out->toplevel_configure_seen = true;

  /* A tiling compositor dictates the window size here, in logical
     (surface-local) coordinates.  A zero dimension means "you
     choose".  */
  if (width > 0)
    out->configured_width = width;
  if (height > 0)
    out->configured_height = height;

  /* Reflect the compositor's window state in the `fullscreen' frame
     parameter.  Two opposing tiled edges are reported as a half-screen
     fullscreen.  */
  bool maximized = false, fullscreen = false, resizing = false;
  bool tiled_top = false, tiled_bottom = false;
  bool tiled_left = false, tiled_right = false;
  bool suspended = false;
  uint32_t *state;
  wl_array_for_each (state, states)
    switch (*state)
      {
      case XDG_TOPLEVEL_STATE_MAXIMIZED:
	maximized = true;
	break;
      case XDG_TOPLEVEL_STATE_FULLSCREEN:
	fullscreen = true;
	break;
      case XDG_TOPLEVEL_STATE_RESIZING:
	resizing = true;
	break;
      case XDG_TOPLEVEL_STATE_TILED_TOP:
	tiled_top = true;
	break;
      case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
	tiled_bottom = true;
	break;
      case XDG_TOPLEVEL_STATE_TILED_LEFT:
	tiled_left = true;
	break;
      case XDG_TOPLEVEL_STATE_TILED_RIGHT:
	tiled_right = true;
	break;
      case XDG_TOPLEVEL_STATE_SUSPENDED:
	suspended = true;
	break;
      default:
	break;
      }

  pwayl_set_toplevel_suspended (f, suspended);

  /* While any of these states is active the compositor's configured
     size is authoritative; otherwise (floating) the set_window_size
     hook may resize the toplevel from Lisp.  */
  out->toplevel_size_dictated = (maximized || fullscreen || resizing
				 || tiled_top || tiled_bottom
				 || tiled_left || tiled_right);

  Lisp_Object fs;
  if (fullscreen)
    fs = Qfullboth;
  else if (maximized)
    fs = Qmaximized;
  else if (tiled_top && tiled_bottom)
    fs = Qfullheight;
  else if (tiled_left && tiled_right)
    fs = Qfullwidth;
  else
    fs = Qnil;
  store_frame_param (f, Qfullscreen, fs);
}

static void
pwayl_xdg_toplevel_close (void *data, struct xdg_toplevel *xdg_toplevel)
{
  pwayl_enqueue_delete_frame (data);
}

/* An advisory size limit for a floating toplevel (xdg-shell v4).  */
static void
pwayl_xdg_toplevel_configure_bounds (void *data,
				     struct xdg_toplevel *xdg_toplevel,
				     int32_t width, int32_t height)
{
}

/* The window management actions the compositor supports (xdg-shell
   v5).  */
static void
pwayl_xdg_toplevel_wm_capabilities (void *data,
				    struct xdg_toplevel *xdg_toplevel,
				    struct wl_array *capabilities)
{
}

static const struct xdg_toplevel_listener pwayl_xdg_toplevel_listener = {
  .configure = pwayl_xdg_toplevel_configure,
  .close = pwayl_xdg_toplevel_close,
  .configure_bounds = pwayl_xdg_toplevel_configure_bounds,
  .wm_capabilities = pwayl_xdg_toplevel_wm_capabilities,
};

static void
pwayl_toplevel_decoration_configure
  (void *data, struct zxdg_toplevel_decoration_v1 *decoration,
   uint32_t mode)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  out->decoration_mode = mode;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->decoration_configure_count++;
#endif
}

static const struct zxdg_toplevel_decoration_v1_listener
pwayl_toplevel_decoration_listener = {
  .configure = pwayl_toplevel_decoration_configure,
};

/* Give F's surface an xdg_surface, unless it has one.  It is created
   with the role object and destroyed with it on unmap, as a role
   object cannot be created twice on one xdg_surface.  */
static bool
pwayl_create_xdg_surface (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (out->xdg_surface)
    return true;
  if (!out->surface || !out->display_info->wm_base)
    return false;
  out->xdg_surface = xdg_wm_base_get_xdg_surface (out->display_info->wm_base,
						  out->surface);
  if (!out->xdg_surface)
    return false;
  xdg_surface_add_listener (out->xdg_surface, &pwayl_xdg_surface_listener, f);
  out->configured = false;
  return true;
}

/* Create the xdg_surface and xdg_toplevel role object of F, with title,
   app_id and decoration.  The caller must elicit the initial configure
   with pwayl_commit_surface_elicit_configure.  */
bool
pwayl_create_xdg_toplevel (struct frame *f)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  Lisp_Object title;

  if (!pwayl_create_xdg_surface (f))
    return false;

  out->xdg_toplevel = xdg_surface_get_toplevel (out->xdg_surface);
  if (!out->xdg_toplevel)
    return false;
  out->toplevel_configure_seen = false;
  out->toplevel_suspended = false;
  xdg_toplevel_add_listener (out->xdg_toplevel,
			     &pwayl_xdg_toplevel_listener, f);
  title = NILP (f->title) ? f->name : f->title;
  pwayl_set_name_internal (f, STRINGP (title) ? title
			   : build_string (EMACS_CLASS));
  /* A stable app_id is required for desktop-file matching and is used by
     tiling compositors to place the window.  */
  xdg_toplevel_set_app_id (out->xdg_toplevel, EMACS_CLASS);
  if (dpyinfo->decoration_manager)
    {
      out->toplevel_decoration
	= zxdg_decoration_manager_v1_get_toplevel_decoration
	    (dpyinfo->decoration_manager, out->xdg_toplevel);
      if (!out->toplevel_decoration)
	return false;
      zxdg_toplevel_decoration_v1_add_listener
	(out->toplevel_decoration, &pwayl_toplevel_decoration_listener, f);
      /* The fresh decoration object has no mode yet; force the request
	 past the last-requested-mode dedup.  */
      out->decoration_requested_mode = 0;
      pwayl_request_decoration_mode (f);
    }
  return true;
}

static void
pwayl_xdg_popup_configure (void *data, struct xdg_popup *xdg_popup,
			   int32_t x, int32_t y, int32_t width, int32_t height)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  out->popup_configure_seen = true;
  out->popup_x = x;
  out->popup_y = y;
  out->popup_width = width;
  out->popup_height = height;
}

static void
pwayl_xdg_popup_done (void *data, struct xdg_popup *xdg_popup)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  out->popup_done = true;
#ifdef PWAYL_SKIA_TEST_HOOKS
  out->popup_done_count++;
#endif
  pwayl_enqueue_delete_frame (f);
}

static void
pwayl_xdg_popup_repositioned (void *data, struct xdg_popup *xdg_popup,
			      uint32_t token)
{
}

static const struct xdg_popup_listener pwayl_xdg_popup_listener = {
  .configure = pwayl_xdg_popup_configure,
  .popup_done = pwayl_xdg_popup_done,
  .repositioned = pwayl_xdg_popup_repositioned,
};

/* wp_fractional_scale_v1.preferred_scale: the compositor's preferred scale
   for this surface, as a numerator over 120 (150 => 1.25).  Recorded for
   the frame's monitor, which reads it on a compositor without
   xdg-output.  */
static void
pwayl_preferred_scale (void *data,
		       struct wp_fractional_scale_v1 *fractional_scale,
		       uint32_t scale_120)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out)
    return;
  out->preferred_scale = scale_120 / (double) PWAYL_SCALE_UNITS;
  pwayl_update_display_scale (out->display_info);
}

static const struct wp_fractional_scale_v1_listener
  pwayl_fractional_scale_listener = {
  .preferred_scale = pwayl_preferred_scale,
};

static void
pwayl_surface_enter (void *data, struct wl_surface *surface,
		     struct wl_output *output)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !output)
    return;

  pwayl_note_entered_output (out, output, true);
  pwayl_update_display_scale (out->display_info);
}

static void
pwayl_surface_leave (void *data, struct wl_surface *surface,
		     struct wl_output *output)
{
  struct frame *f = data;
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);

  if (!out || !output)
    return;

  pwayl_note_entered_output (out, output, false);
}

static const struct wl_surface_listener pwayl_surface_listener = {
  .enter = pwayl_surface_enter,
  .leave = pwayl_surface_leave,
};

static struct xdg_positioner *
pwayl_create_xdg_popup_positioner (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  struct xdg_positioner *positioner;

  positioner = xdg_wm_base_create_positioner (dpyinfo->wm_base);
  if (!positioner)
    return NULL;

  xdg_positioner_set_size (positioner, width, height);
  xdg_positioner_set_anchor_rect (positioner, 0, 0, 1, 1);
  xdg_positioner_set_anchor (positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
  xdg_positioner_set_gravity (positioner,
			      XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
  xdg_positioner_set_offset (positioner,
			     pwayl_logical_coord (out, f->left_pos),
			     pwayl_logical_coord (out, f->top_pos));
  xdg_positioner_set_constraint_adjustment
    (positioner,
     XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
     | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
  return positioner;
}

static bool
pwayl_reposition_xdg_popup (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct xdg_positioner *positioner;

  if (!out || !out->xdg_popup
      || xdg_popup_get_version (out->xdg_popup)
	 < XDG_POPUP_REPOSITION_SINCE_VERSION)
    return false;

  positioner = pwayl_create_xdg_popup_positioner (f, width, height);
  if (!positioner)
    return false;

  xdg_popup_reposition (out->xdg_popup, positioner,
			++out->popup_reposition_token);
  xdg_positioner_destroy (positioner);
  return true;
}

bool
pwayl_create_xdg_popup (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  struct frame *parent = FRAME_PARENT_FRAME (f);
  struct pwayl_frame_output *parent_out;
  struct xdg_positioner *positioner;

  if (!parent || !FRAME_LIVE_P (parent))
    return false;

  parent_out = FRAME_PWAYL_OUTPUT (parent);
  if (!parent_out || !parent_out->xdg_surface)
    return false;

  if (!pwayl_create_xdg_surface (f))
    return false;
  positioner = pwayl_create_xdg_popup_positioner (f, width, height);
  if (!positioner)
    return false;

  out->xdg_popup = xdg_surface_get_popup (out->xdg_surface,
					  parent_out->xdg_surface,
					  positioner);
  xdg_positioner_destroy (positioner);
  if (!out->xdg_popup)
    return false;

  out->popup_done = false;
  out->popup_grabbed = false;
  out->popup_configure_seen = false;
  xdg_popup_add_listener (out->xdg_popup, &pwayl_xdg_popup_listener, f);
  /* POPUP_GRAB_REQUESTED persists for the frame's lifetime, so re-shown
     popups re-request their grab.  The grab serial must come from a key
     or button press; compositors deny release serials, and a denied
     grab means an immediate popup_done.  */
  if (out->popup_grab_requested && !FRAME_TOOLTIP_P (f)
      && dpyinfo->seat && dpyinfo->last_implicit_grab_serial
      && (!parent_out->xdg_popup || parent_out->popup_grabbed))
    {
      xdg_popup_grab (out->xdg_popup, dpyinfo->seat,
		      dpyinfo->last_implicit_grab_serial);
      out->popup_grabbed = true;
    }

  return true;
}

/* Create the Wayland surface stack, EGL surface and Skia surface for F
   at WIDTH x HEIGHT device pixels (the surface's logical size is
   device / scale).  Returns false on failure.  */
bool
pwayl_make_surface (struct frame *f, int width, int height)
{
  struct pwayl_frame_output *out = FRAME_PWAYL_OUTPUT (f);
  struct pwayl_display_info *dpyinfo = out->display_info;
  struct frame *parent = FRAME_PARENT_FRAME (f);
  bool popup = parent && FRAME_OVERRIDE_REDIRECT (f);

  /* WIDTH x HEIGHT are device pixels at the frame's scale.  */
  width = pwayl_logical_size (out, width);
  height = pwayl_logical_size (out, height);
  out->requested_width = width;
  out->requested_height = height;

  out->surface = wl_compositor_create_surface (dpyinfo->compositor);
  if (!out->surface)
    return false;
  /* Stash the frame so that wl_keyboard.enter can resolve it before
     the frame is on Vframe_list: the compositor may send the first
     enter during the configure round trip below.  */
  wl_surface_set_user_data (out->surface, f);
  wl_surface_add_listener (out->surface, &pwayl_surface_listener, f);
  /* Create the viewport before the first commit and use fractional-scale
     only together with it; without a viewport, fall back to integer
     wl_surface.buffer_scale.  */
  if (dpyinfo->viewporter)
    out->viewport = wp_viewporter_get_viewport (dpyinfo->viewporter,
						out->surface);
  if (dpyinfo->fractional_scale_manager && out->viewport)
    {
      out->fractional_scale
	= wp_fractional_scale_manager_v1_get_fractional_scale
	    (dpyinfo->fractional_scale_manager, out->surface);
      wp_fractional_scale_v1_add_listener
	(out->fractional_scale, &pwayl_fractional_scale_listener, f);
    }
  if (dpyinfo->background_effect_manager)
    out->background_effect
      = ext_background_effect_manager_v1_get_background_effect
	  (dpyinfo->background_effect_manager, out->surface);
  if (popup)
    /* The xdg_surface and the popup are created at present time; an
       xdg_surface without a role may not be destroyed.  */
    out->surface_role = PWAYL_SURFACE_ROLE_POPUP;
  else if (parent)
    {
      out->surface_role = PWAYL_SURFACE_ROLE_SUBSURFACE;
      if (!dpyinfo->subcompositor || !FRAME_PWAYL_SURFACE (parent))
	return false;

      out->subsurface
	= wl_subcompositor_get_subsurface (dpyinfo->subcompositor,
					   out->surface,
					   FRAME_PWAYL_SURFACE (parent));
      if (!out->subsurface)
	return false;

      out->subsurface_x = pwayl_logical_coord (out, f->left_pos);
      out->subsurface_y = pwayl_logical_coord (out, f->top_pos);
      wl_subsurface_set_position (out->subsurface, out->subsurface_x,
				  out->subsurface_y);
      wl_subsurface_set_desync (out->subsurface);
      out->configured = true;
      wl_surface_commit (FRAME_PWAYL_SURFACE (parent));
    }
  else
    {
      out->surface_role = PWAYL_SURFACE_ROLE_TOPLEVEL;
      if (!pwayl_create_xdg_toplevel (f))
	return false;
      /* Elicit the initial configure without waiting for it: a
	 compositor may withhold it until a window manager client, which
	 Emacs itself might start later, manages the toplevel.  */
      pwayl_commit_surface_elicit_configure (out);
    }

  /* WIDTH x HEIGHT are logical by now; a tiling compositor may instead
     dictate the surface size in xdg_toplevel.configure (also logical).
     The buffer and the frame are sized at logical * scale and the
     viewport maps the buffer back to the logical window; without a
     viewport, fall back to integer scaling.  */
  int logical_width = (out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL
		       && out->configured_width > 0)
    ? out->configured_width : width;
  int logical_height = (out->surface_role == PWAYL_SURFACE_ROLE_TOPLEVEL
			&& out->configured_height > 0)
    ? out->configured_height : height;
  logical_width = pwayl_clamp_logical_size (out, logical_width);
  logical_height = pwayl_clamp_logical_size (out, logical_height);
  width = pwayl_physical_size (out, logical_width);
  height = pwayl_physical_size (out, logical_height);
  if (out->viewport)
    wp_viewport_set_destination (out->viewport, logical_width, logical_height);
  else
    wl_surface_set_buffer_scale (out->surface,
				 pwayl_surface_buffer_scale (out));
  out->applied_width = logical_width;
  out->applied_height = logical_height;

  if (!pwayl_render_create_frame_target (f, width, height))
    return false;

  /* The GL render-target limit becomes known only once this frame's GL
     context exists, so the clamp above cannot act while creating the
     display's first frame.  If the renderer clamped the buffer below
     the requested size, re-apply the clamped logical size so the
     viewport destination and applied size shrink with it.  */
  if (out->render_width < width || out->render_height < height)
    pwayl_apply_logical_surface_size
      (f, pwayl_clamp_logical_size (out, logical_width),
       pwayl_clamp_logical_size (out, logical_height));
  return true;
}

/* Shadow of the shared image cache's refcount at the start of frame
   creation, so unwind_create_frame can tell whether init_frame_faces
   already accounted for the aborted frame.  */
static int image_cache_refcount;

/* Handler for signals raised during Fx_create_frame.  FRAME is the
   frame that was being created when the non-local exit happened.  If
   it never reached the official point (it is not on Vframe_list),
   free its resources directly: delete_frame must not run on it, as
   frame.c would decrement terminal reference counts that are only
   incremented once the frame is official.  */
static void
unwind_create_frame (Lisp_Object frame)
{
  struct frame *f = XFRAME (frame);

  /* If frame is already dead, nothing to do.  This can happen if the
     display is disconnected after the frame has become official, but
     before Fx_create_frame removes the unwind protect.  */
  if (!FRAME_LIVE_P (f))
    return;

  /* If frame is ``official'', nothing to do.  */
  if (NILP (Fmemq (frame, Vframe_list)))
    {
      /* If the frame's image cache refcount is still the same as our
	 private shadow variable, init_frame_faces was not reached, so
	 the cache was never accounted for this frame; compensate so
	 the free_frame_faces call in pwayl_destroy_window does not
	 over-decrement it.  */
      if (FRAME_IMAGE_CACHE (f) != NULL
	  && FRAME_IMAGE_CACHE (f)->refcount == image_cache_refcount)
	FRAME_IMAGE_CACHE (f)->refcount++;

      pwayl_destroy_window (f);
      free_glyphs (f);
    }
}

static void
do_unwind_create_frame (Lisp_Object frame)
{
  unwind_create_frame (frame);
}

DEFUN ("x-create-frame", Fx_create_frame, Sx_create_frame, 1, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object parms)
{
  struct frame *f;
  Lisp_Object frame, tem;
  Lisp_Object name;
  bool minibuffer_only = false;
  specpdl_ref count = SPECPDL_INDEX ();
  Lisp_Object display;
  Lisp_Object parent_frame;
  struct pwayl_display_info *dpyinfo = NULL;
  struct kboard *kb;
  bool override_redirect = false;
  bool undecorated = false;
  bool tooltip;

  parms = Fcopy_alist (parms);

  display = gui_display_get_arg (dpyinfo, parms, Qterminal, 0, 0,
				 RES_TYPE_NUMBER);
  if (BASE_EQ (display, Qunbound))
    display = gui_display_get_arg (dpyinfo, parms, Qdisplay, 0, 0,
				   RES_TYPE_STRING);
  if (BASE_EQ (display, Qunbound))
    display = Qnil;
  dpyinfo = check_x_display_info (display);
  kb = dpyinfo->terminal->kboard;

  if (!dpyinfo->terminal->name)
    error ("Terminal is not live, can't create new frames on it");

  name = gui_display_get_arg (dpyinfo, parms, Qname, "name", "Name",
			      RES_TYPE_STRING);
  if (!STRINGP (name) && !BASE_EQ (name, Qunbound) && !NILP (name))
    error ("Invalid frame name--not a string or nil");

  frame = Qnil;
  tem = gui_display_get_arg (dpyinfo, parms, Qtooltip, NULL, NULL,
			     RES_TYPE_BOOLEAN);
  tooltip = !BASE_EQ (tem, Qunbound) && !NILP (tem);
  tem = gui_display_get_arg (dpyinfo, parms, Qminibuffer, "minibuffer",
			     "Minibuffer", RES_TYPE_SYMBOL);
  /* A tooltip has no minibuffer window.  Borrowing one would make its
     owner a surrogate minibuffer frame that `delete-frame' refuses to
     delete.  */
  if (tooltip)
    f = make_frame (false);
  else if (EQ (tem, Qnone) || NILP (tem))
    f = make_frame_without_minibuffer (Qnil, kb, display);
  else if (EQ (tem, Qonly))
    {
      f = make_minibuffer_frame ();
      minibuffer_only = true;
    }
  else if (WINDOWP (tem))
    f = make_frame_without_minibuffer (tem, kb, display);
  else
    f = make_frame (true);

  parent_frame = gui_display_get_arg (dpyinfo, parms, Qparent_frame,
				      NULL, NULL, RES_TYPE_SYMBOL);
  if (BASE_EQ (parent_frame, Qunbound)
      || NILP (parent_frame)
      || !FRAMEP (parent_frame)
      || !FRAME_LIVE_P (XFRAME (parent_frame))
      || !FRAME_PWAYL_P (XFRAME (parent_frame))
      || FRAME_DISPLAY_INFO (XFRAME (parent_frame)) != dpyinfo)
    parent_frame = Qnil;

  fset_parent_frame (f, parent_frame);
  store_frame_param (f, Qparent_frame, parent_frame);

  tem = gui_display_get_arg (dpyinfo, parms, Qoverride_redirect,
			     NULL, NULL, RES_TYPE_BOOLEAN);
  if (!BASE_EQ (tem, Qunbound) && !NILP (tem))
    override_redirect = true;
  FRAME_OVERRIDE_REDIRECT (f) = override_redirect;
  store_frame_param (f, Qoverride_redirect,
		     override_redirect ? Qt : Qnil);

  tem = gui_display_get_arg (dpyinfo, parms, Qundecorated,
			     NULL, NULL, RES_TYPE_BOOLEAN);
  if (!BASE_EQ (tem, Qunbound) && !NILP (tem))
    undecorated = true;
  FRAME_UNDECORATED (f) = undecorated;
  store_frame_param (f, Qundecorated, undecorated ? Qt : Qnil);

  XSETFRAME (frame, f);

  frame_set_id_from_params (f, parms);

  f->terminal = dpyinfo->terminal;
  f->output_method = output_pwayl;
  f->alpha[0] = -1.0;
  f->alpha[1] = -1.0;
  f->output_data.pwayl = xzalloc (sizeof (struct pwayl_frame_output));
  f->output_data.pwayl->frame = f;
  f->output_data.pwayl->display_info = dpyinfo;
  f->output_data.pwayl->scale = dpyinfo->scale;
  f->output_data.pwayl->internal_border_dirty = true;
  FRAME_FONTSET (f) = -1;
  f->tool_bar_position = Qtop;
  FRAME_DISPLAY_INFO (f) = dpyinfo;

  /* From here until the official point below, a signal or quit must
     free the half-built frame and its live Wayland surface.  */
  record_unwind_protect (do_unwind_create_frame, frame);
  image_cache_refcount
    = FRAME_IMAGE_CACHE (f) ? FRAME_IMAGE_CACHE (f)->refcount : 0;

  tem = gui_display_get_arg (dpyinfo, parms, Qpwayl_popup_grab,
			     NULL, NULL, RES_TYPE_BOOLEAN);
  if (!BASE_EQ (tem, Qunbound) && !NILP (tem))
    f->output_data.pwayl->popup_grab_requested = true;

  /* Mark tooltip frames before any initialization that can run Lisp,
     so they are never observable as ordinary frames.  */
  if (tooltip)
    {
      f->tooltip = true;
      f->wants_modeline = false;
      store_frame_param (f, Qtooltip, Qt);
    }

  /* Seed color pixels directly before init_frame_faces needs them; the
     frame-parameter handlers below keep them synchronized afterwards.  */
  FRAME_FOREGROUND_PIXEL (f) = BLACK_PIX_DEFAULT (f);
  FRAME_BACKGROUND_PIXEL (f) = WHITE_PIX_DEFAULT (f);
  FRAME_X_OUTPUT (f)->foreground_color = FRAME_FOREGROUND_PIXEL (f);
  FRAME_X_OUTPUT (f)->background_color = FRAME_BACKGROUND_PIXEL (f);
  FRAME_X_OUTPUT (f)->cursor_color = BLACK_PIX_DEFAULT (f);
  FRAME_X_OUTPUT (f)->cursor_foreground_color = FRAME_BACKGROUND_PIXEL (f);
  FRAME_X_OUTPUT (f)->border_color = BLACK_PIX_DEFAULT (f);

  if (BASE_EQ (name, Qunbound) || NILP (name))
    {
      fset_name (f, build_string (EMACS_CLASS));
      f->explicit_name = false;
    }
  else
    {
      fset_name (f, name);
      f->explicit_name = true;
    }

  register_font_driver (&skiafont_driver, f);
#ifdef HAVE_HARFBUZZ
  register_font_driver (&skiahbfont_driver, f);
#endif

  gui_default_parameter (f, parms, Qfont_backend, Qnil,
			 "fontBackend", "FontBackend", RES_TYPE_STRING);
  pwayl_default_font_parameter (f, parms);
  if (!FRAME_FONT (f))
    /* The unwind frees the not-yet-official frame.  */
    error ("Invalid frame font");

  gui_default_parameter (f, parms, Qborder_width, make_fixnum (0),
			 "borderWidth", "BorderWidth", RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qinternal_border_width, make_fixnum (0),
			 "internalBorderWidth", "internalBorderWidth",
			 RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qchild_frame_border_width, Qnil,
			 "childFrameBorderWidth", "childFrameBorderWidth",
			 RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qright_divider_width, make_fixnum (0),
			 NULL, NULL, RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qbottom_divider_width, make_fixnum (0),
			 NULL, NULL, RES_TYPE_NUMBER);
  /* No scroll-bar hooks exist yet, so default to none rather than
     advertising bars that cannot be displayed.  */
  gui_default_parameter (f, parms, Qvertical_scroll_bars, Qnil,
			 "verticalScrollBars", "ScrollBars", RES_TYPE_SYMBOL);
  gui_default_parameter (f, parms, Qhorizontal_scroll_bars, Qnil,
			 "horizontalScrollBars", "ScrollBars",
			 RES_TYPE_SYMBOL);
  gui_default_parameter (f, parms, Qforeground_color, build_string ("black"),
			 "foreground", "Foreground", RES_TYPE_STRING);
  gui_default_parameter (f, parms, Qbackground_color, build_string ("white"),
			 "background", "Background", RES_TYPE_STRING);
  gui_default_parameter (f, parms, Qcursor_color, build_string ("black"),
			 "cursorColor", "CursorColor", RES_TYPE_STRING);
  gui_default_parameter (f, parms, Qborder_color, build_string ("black"),
			 "borderColor", "BorderColor", RES_TYPE_STRING);
  gui_default_parameter (f, parms, Qline_spacing, Qnil,
			 "lineSpacing", "LineSpacing", RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qleft_fringe, Qnil,
			 "leftFringe", "LeftFringe", RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qright_fringe, Qnil,
			 "rightFringe", "RightFringe", RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qno_special_glyphs, Qnil,
			 NULL, NULL, RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qalpha_background, Qnil,
			 "alphaBackground", "AlphaBackground",
			 RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qborders_respect_alpha_background, Qnil,
			 "bordersRespectAlphaBackground",
			 "BordersRespectAlphaBackground", RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qblur_background, Qnil,
			 "blurBackground", "BlurBackground", RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qno_focus_on_map, Qnil,
			 NULL, NULL, RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qno_accept_focus, Qnil,
			 NULL, NULL, RES_TYPE_BOOLEAN);

  /* Init faces before any sizing so init_iterator has a face cache.  */
  init_frame_faces (f);

  /* `frame-windows-min-size' needs these during adjust_frame_size.  */
  tem = gui_display_get_arg (dpyinfo, parms, Qmin_width, NULL, NULL,
			     RES_TYPE_NUMBER);
  if (NUMBERP (tem))
    store_frame_param (f, Qmin_width, tem);
  tem = gui_display_get_arg (dpyinfo, parms, Qmin_height, NULL, NULL,
			     RES_TYPE_NUMBER);
  if (NUMBERP (tem))
    store_frame_param (f, Qmin_height, tem);

  adjust_frame_size (f, FRAME_COLS (f) * FRAME_COLUMN_WIDTH (f),
		     FRAME_LINES (f) * FRAME_LINE_HEIGHT (f), 5, true,
		     Qx_create_frame_1);

  gui_default_parameter (f, parms, Qmenu_bar_lines,
			 NILP (Vmenu_bar_mode)
			 ? make_fixnum (0) : make_fixnum (1),
			 NULL, NULL, RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qtab_bar_lines,
			 NILP (Vtab_bar_mode) ? make_fixnum (0)
			 : make_fixnum (1),
			 NULL, NULL, RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qtool_bar_lines,
			 NILP (Vtool_bar_mode)
			 ? make_fixnum (0) : make_fixnum (1),
			 NULL, NULL, RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qtool_bar_position,
			 FRAME_TOOL_BAR_POSITION (f), NULL, NULL,
			 RES_TYPE_SYMBOL);
  gui_default_parameter (f, parms, Qbuffer_predicate, Qnil,
			 "bufferPredicate", "BufferPredicate",
			 RES_TYPE_SYMBOL);
  gui_default_parameter (f, parms, Qtitle, Qnil,
			 "title", "Title", RES_TYPE_STRING);

  /* Compute the window size.  */
  gui_figure_window_size (f, parms, true, true);

  tem = gui_display_get_arg (dpyinfo, parms, Qunsplittable, 0, 0,
			     RES_TYPE_BOOLEAN);
  f->no_split = minibuffer_only || EQ (tem, Qt);

  {
    int width = max (FRAME_PIXEL_WIDTH (f), 1);
    int height = max (FRAME_PIXEL_HEIGHT (f), 1);
    block_input ();
    if (!pwayl_make_surface (f, width, height))
      {
	unblock_input ();
	/* The unwind frees the not-yet-official frame.  */
	error ("Failed to create Wayland surface for frame");
      }
    unblock_input ();
  }

  pwayl_initialize_frame_cursors (f);

  /* Now consider the frame official.  */
  f->terminal->reference_count++;
  FRAME_DISPLAY_INFO (f)->reference_count++;
  Vframe_list = Fcons (frame, Vframe_list);

  gui_default_parameter (f, parms, Qauto_raise, Qnil,
			 "autoRaise", "AutoRaiseLower", RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qauto_lower, Qnil,
			 "autoLower", "AutoRaiseLower", RES_TYPE_BOOLEAN);
  gui_default_parameter (f, parms, Qcursor_type, Qbox,
			 "cursorType", "CursorType", RES_TYPE_SYMBOL);
  gui_default_parameter (f, parms, Qscroll_bar_width, Qnil,
			 "scrollBarWidth", "ScrollBarWidth", RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qscroll_bar_height, Qnil,
			 "scrollBarHeight", "ScrollBarHeight",
			 RES_TYPE_NUMBER);
  gui_default_parameter (f, parms, Qalpha, Qnil,
			 "alpha", "Alpha", RES_TYPE_NUMBER);

  f->can_set_window_size = true;

  adjust_frame_size (f, FRAME_TEXT_WIDTH (f), FRAME_TEXT_HEIGHT (f),
		     0, true, Qx_create_frame_2);

  /* Grow the char grid to the surface's logical size (requested until
     the initial configure arrives).  Must run after the Qx_create_frame_2
     above.  */
  pwayl_apply_configured_toplevel_size (f, true, false);

  gui_default_parameter (f, parms, Qfullscreen, Qnil,
			 "fullscreen", "Fullscreen", RES_TYPE_SYMBOL);

  /* Make the frame visible (or iconified, if so requested).  */
  {
    Lisp_Object visibility
      = gui_display_get_arg (dpyinfo, parms, Qvisibility, 0, 0,
			     RES_TYPE_SYMBOL);
    if (BASE_EQ (visibility, Qunbound))
      visibility = Qt;
    if (EQ (visibility, Qicon))
      pwayl_iconify_frame (f);
    else if (!NILP (visibility))
      pwayl_make_frame_visible (f);
    store_frame_param (f, Qvisibility, visibility);
  }

  /* Initialize `default-minibuffer-frame'.  */
  if (FRAME_HAS_MINIBUF_P (f)
      && (!FRAMEP (KVAR (kb, Vdefault_minibuffer_frame))
	  || !FRAME_LIVE_P (XFRAME (KVAR (kb, Vdefault_minibuffer_frame)))))
    kset_default_minibuffer_frame (kb, frame);

  /* Remaining unused parameters go into the frame's misc alist.  */
  for (tem = parms; CONSP (tem); tem = XCDR (tem))
    if (CONSP (XCAR (tem)) && !NILP (XCAR (XCAR (tem))))
      fset_param_alist (f, Fcons (XCAR (tem), f->param_alist));

  return unbind_to (count, frame);
}

DEFUN ("x-open-connection", Fx_open_connection, Sx_open_connection, 1, 3, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object display, Lisp_Object xrm_string, Lisp_Object must_succeed)
{
  struct pwayl_display_info *dpyinfo;

  CHECK_STRING (display);
  dpyinfo = pwayl_display_info_for_name (display);
  if (!dpyinfo)
    {
      if (!NILP (must_succeed))
	fatal ("Cannot connect to Wayland display %s", SSDATA (display));
      else
	error ("Cannot connect to Wayland display %s", SSDATA (display));
    }
  return Qnil;
}

DEFUN ("x-close-connection", Fx_close_connection, Sx_close_connection, 1, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);

  if (dpyinfo->reference_count > 0)
    error ("Display still has frames on it");

  pwayl_delete_terminal (dpyinfo->terminal);
  return Qnil;
}

DEFUN ("x-display-list", Fx_display_list, Sx_display_list, 0, 0, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (void)
{
  Lisp_Object result = Qnil;
  for (struct pwayl_display_info *d = x_display_list; d; d = d->next)
    result = Fcons (XCAR (d->name_list_element), result);
  return result;
}

DEFUN ("xw-display-color-p", Fxw_display_color_p, Sxw_display_color_p,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return Qt;
}

DEFUN ("xw-color-defined-p", Fxw_color_defined_p, Sxw_color_defined_p, 1, 2, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object color, Lisp_Object frame)
{
  Emacs_Color col;
  struct frame *f = decode_window_system_frame (frame);

  CHECK_STRING (color);

  return pwayl_defined_color (f, SSDATA (color), &col, false, false)
	 ? Qt : Qnil;
}

DEFUN ("xw-color-values", Fxw_color_values, Sxw_color_values, 1, 2, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object color, Lisp_Object frame)
{
  Emacs_Color col;
  struct frame *f = decode_window_system_frame (frame);

  CHECK_STRING (color);

  if (pwayl_defined_color (f, SSDATA (color), &col, false, false))
    return list3i (col.red, col.green, col.blue);
  else
    return Qnil;
}

static const char *
pwayl_monitor_name (struct pwayl_monitor *monitor)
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

/* Resolution assumed for a monitor that reports no physical size.  */
#define PWAYL_FALLBACK_DPI 96.0

/* Physical size in mm, or PWAYL_FALLBACK_DPI logical pixels per inch
   when the compositor reports none, so callers dividing by it do not
   divide by zero.  */
static void
pwayl_monitor_attr_mm_size (struct pwayl_monitor *monitor, int *mm_width,
			    int *mm_height)
{
  double x, y, width, height;

  pwayl_monitor_logical_geometry (monitor, &x, &y, &width, &height);
  *mm_width = (monitor->mm_width > 0 ? monitor->mm_width
	       : (int) (width * 25.4 / PWAYL_FALLBACK_DPI + 0.5));
  *mm_height = (monitor->mm_height > 0 ? monitor->mm_height
		: (int) (height * 25.4 / PWAYL_FALLBACK_DPI + 0.5));
}

/* The display's physical size: along each axis the largest monitor at
   the origin plus the others.  */
static void
pwayl_display_mm_size (struct pwayl_display_info *dpyinfo,
		       int *mm_width, int *mm_height)
{
  int w_at_0 = 0, w_other = 0, h_at_0 = 0, h_other = 0;

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      int x, y, w, h;
      int mm_w, mm_h;

      pwayl_monitor_attr_mm_size (monitor, &mm_w, &mm_h);

      pwayl_monitor_device_geometry (monitor, &x, &y, &w, &h);
      if (x == 0)
	w_at_0 = max (w_at_0, mm_w);
      else
	w_other += mm_w;
      if (y == 0)
	h_at_0 = max (h_at_0, mm_h);
      else
	h_other += mm_h;
    }

  *mm_width = w_at_0 + w_other;
  *mm_height = h_at_0 + h_other;
}

static int
pwayl_monitor_index (struct pwayl_monitor **monitors, int n_monitors,
		     struct pwayl_monitor *monitor)
{
  for (int i = 0; i < n_monitors; ++i)
    if (monitors[i] == monitor)
      return i;
  return 0;
}

DEFUN ("pwayl-display-monitor-attributes-list",
       Fpwayl_display_monitor_attributes_list,
       Spwayl_display_monitor_attributes_list,
       0, 1, 0,
       doc: /* Return a list of physical monitor attributes on TERMINAL.

The optional argument TERMINAL specifies which display to ask about.
TERMINAL should be a terminal object, a frame or a display name (a string).
If omitted or nil, that stands for the selected frame's display.

In addition to the standard attribute keys listed in
`display-monitor-attributes-list', the following keys are contained in
the attributes:
 scale-factor -- The display scale, the number of device pixels per
	   logical pixel; `geometry' and `workarea' are in device pixels
 source -- String describing the source from which multi-monitor
	   information is obtained, "Wayland"

Internal use only, use `display-monitor-attributes-list' instead.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  struct MonitorInfo *monitors;
  struct pwayl_monitor **monitor_by_index = NULL;
  Lisp_Object monitor_frames, attributes_list;
  Lisp_Object tail, frame;
  int n_monitors = 0;
  int i = 0;

  block_input ();

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      int x, y, width, height;

      pwayl_monitor_device_geometry (monitor, &x, &y, &width, &height);
      if (width > 0 && height > 0)
	n_monitors++;
    }

  if (n_monitors == 0)
    n_monitors = 1;

  monitor_frames = make_nil_vector (n_monitors);
  monitors = xzalloc (n_monitors * sizeof *monitors);
  monitor_by_index = xzalloc (n_monitors * sizeof *monitor_by_index);

  for (struct pwayl_monitor *monitor = dpyinfo->monitors; monitor;
       monitor = monitor->next)
    {
      struct MonitorInfo *mi;
      int x, y, width, height;

      pwayl_monitor_device_geometry (monitor, &x, &y, &width, &height);
      if (width <= 0 || height <= 0)
	continue;

      eassert (i < n_monitors);
      monitor_by_index[i] = monitor;
      mi = &monitors[i++];
      mi->geom.x = x;
      mi->geom.y = y;
      mi->geom.width = width;
      mi->geom.height = height;
      mi->work = mi->geom;
      pwayl_monitor_attr_mm_size (monitor, &mi->mm_width, &mi->mm_height);
      mi->scale_factor = dpyinfo->scale;
      mi->name = xstrdup (pwayl_monitor_name (monitor));
    }

  if (i == 0)
    {
      struct MonitorInfo *mi = &monitors[0];
      int width, height;

      pwayl_display_pixel_size (dpyinfo, &width, &height);
      mi->geom.width = width;
      mi->geom.height = height;
      mi->work = mi->geom;
      mi->scale_factor = dpyinfo->scale;
      pwayl_display_mm_size (dpyinfo, &mi->mm_width, &mi->mm_height);
      mi->name = xstrdup ("Wayland fallback output");
    }

  FOR_EACH_FRAME (tail, frame)
    {
      struct frame *f = XFRAME (frame);
      int monitor_index = 0;

      if (!FRAME_PWAYL_P (f) || FRAME_DISPLAY_INFO (f) != dpyinfo
	  || FRAME_TOOLTIP_P (f))
	continue;

      if (FRAME_PWAYL_OUTPUT (f) && FRAME_PWAYL_OUTPUT (f)->monitor)
	monitor_index = pwayl_monitor_index (monitor_by_index, n_monitors,
					  FRAME_PWAYL_OUTPUT (f)->monitor);
      ASET (monitor_frames, monitor_index,
	    Fcons (frame, AREF (monitor_frames, monitor_index)));
    }

  attributes_list = make_monitor_attribute_list (monitors, n_monitors, 0,
						 monitor_frames, "Wayland");
  xfree (monitor_by_index);
  free_monitors (monitors, n_monitors);
  unblock_input ();

  return attributes_list;
}

DEFUN ("x-display-pixel-width", Fx_display_pixel_width, Sx_display_pixel_width,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  int width, height;

  pwayl_display_pixel_size (dpyinfo, &width, &height);
  return make_fixnum (width);
}

DEFUN ("x-display-pixel-height", Fx_display_pixel_height,
       Sx_display_pixel_height, 0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  int width, height;

  pwayl_display_pixel_size (dpyinfo, &width, &height);
  return make_fixnum (height);
}

DEFUN ("x-display-screens", Fx_display_screens, Sx_display_screens,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return make_fixnum (1);
}

DEFUN ("x-display-mm-width", Fx_display_mm_width, Sx_display_mm_width,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  int width, height;

  pwayl_display_mm_size (dpyinfo, &width, &height);
  return make_fixnum (width);
}

DEFUN ("x-display-mm-height", Fx_display_mm_height, Sx_display_mm_height,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  int width, height;

  pwayl_display_mm_size (dpyinfo, &width, &height);
  return make_fixnum (height);
}

DEFUN ("x-display-planes", Fx_display_planes, Sx_display_planes,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  return make_fixnum (dpyinfo->n_planes);
}

DEFUN ("x-display-color-cells", Fx_display_color_cells, Sx_display_color_cells,
       0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  struct pwayl_display_info *dpyinfo = check_x_display_info (terminal);
  /* Force 24+ bit depths to 24 to prevent overflow.  */
  return make_fixnum (1 << min (dpyinfo->n_planes, 24));
}

DEFUN ("x-display-grayscale-p", Fx_display_grayscale_p,
       Sx_display_grayscale_p, 0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return Qt;
}

DEFUN ("x-display-backing-store", Fx_display_backing_store,
       Sx_display_backing_store, 0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return Qnil;
}

DEFUN ("x-display-visual-class", Fx_display_visual_class,
       Sx_display_visual_class, 0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return Qtrue_color;
}

DEFUN ("x-display-save-under", Fx_display_save_under,
       Sx_display_save_under, 0, 1, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object terminal)
{
  check_x_display_info (terminal);
  return Qnil;
}

DEFUN ("x-hide-tip", Fx_hide_tip, Sx_hide_tip, 0, 0, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (void)
{
  /* The tooltip machinery lives in pwayl-win.el.  */
  if (NILP (Ffboundp (Qpwayl__hide_tip)))
    return Qnil;
  return calln (Qpwayl__hide_tip);
}

/* Return geometric attributes of FRAME.  According to the value of
   ATTRIBUTE return the outer edges of FRAME (Qouter_edges), the native
   edges (Qnative_edges) or the inner edges (Qinner_edges).  Any other
   value means to return the geometry as an alist.  The compositor owns
   placement, so the outer position is FRAME's recorded position.  */
static Lisp_Object
pwayl_frame_geometry (Lisp_Object frame, Lisp_Object attribute)
{
  struct frame *f = decode_live_frame (frame);
  Lisp_Object fullscreen_symbol = Fframe_parameter (frame, Qfullscreen);
  bool fullscreen = (EQ (fullscreen_symbol, Qfullboth)
		     || EQ (fullscreen_symbol, Qfullscreen));
  int border = fullscreen ? 0 : f->border_width;
  int native_width = FRAME_PIXEL_WIDTH (f);
  int native_height = FRAME_PIXEL_HEIGHT (f);
  int outer_width = native_width + 2 * border;
  int outer_height = native_height + 2 * border;
  int left_pos = f->left_pos;
  int top_pos = f->top_pos;
  int native_left = left_pos + border;
  int native_top = top_pos + border;
  int native_right = left_pos + outer_width - border;
  int native_bottom = top_pos + outer_height - border;
  int internal_border_width = FRAME_INTERNAL_BORDER_WIDTH (f);
  int menu_bar_height = FRAME_MENU_BAR_HEIGHT (f);
  int menu_bar_width = (menu_bar_height
			? native_width - 2 * internal_border_width : 0);
  int tab_bar_height = FRAME_TAB_BAR_HEIGHT (f);
  int tab_bar_width = (tab_bar_height
		       ? native_width - 2 * internal_border_width : 0);
  int tool_bar_height = FRAME_TOOL_BAR_HEIGHT (f);
  int tool_bar_width = (tool_bar_height
			? native_width - 2 * internal_border_width : 0);

  if (EQ (attribute, Qouter_edges))
    return list4 (make_fixnum (left_pos), make_fixnum (top_pos),
		  make_fixnum (left_pos + outer_width),
		  make_fixnum (top_pos + outer_height));
  else if (EQ (attribute, Qnative_edges))
    return list4 (make_fixnum (native_left), make_fixnum (native_top),
		  make_fixnum (native_right), make_fixnum (native_bottom));
  else if (EQ (attribute, Qinner_edges))
    return list4 (make_fixnum (native_left + internal_border_width),
		  make_fixnum (native_top + menu_bar_height
			       + tab_bar_height
			       + FRAME_TOOL_BAR_TOP_HEIGHT (f)
			       + internal_border_width),
		  make_fixnum (native_right - internal_border_width),
		  make_fixnum (native_bottom - internal_border_width
			       - FRAME_TOOL_BAR_BOTTOM_HEIGHT (f)));
  else
    return CALLN (Flist,
		  Fcons (Qouter_position,
			 Fcons (make_fixnum (left_pos),
				make_fixnum (top_pos))),
		  Fcons (Qouter_size,
			 Fcons (make_fixnum (outer_width),
				make_fixnum (outer_height))),
		  Fcons (Qexternal_border_size,
			 Fcons (make_fixnum (border), make_fixnum (border))),
		  Fcons (Qtitle_bar_size,
			 Fcons (make_fixnum (0), make_fixnum (0))),
		  Fcons (Qmenu_bar_external, Qnil),
		  Fcons (Qmenu_bar_size,
			 Fcons (make_fixnum (menu_bar_width),
				make_fixnum (menu_bar_height))),
		  Fcons (Qtab_bar_size,
			 Fcons (make_fixnum (tab_bar_width),
				make_fixnum (tab_bar_height))),
		  Fcons (Qtool_bar_external, Qnil),
		  Fcons (Qtool_bar_position, FRAME_TOOL_BAR_POSITION (f)),
		  Fcons (Qtool_bar_size,
			 Fcons (make_fixnum (tool_bar_width),
				make_fixnum (tool_bar_height))),
		  Fcons (Qinternal_border_width,
			 make_fixnum (internal_border_width)));
}

DEFUN ("pwayl-frame-geometry", Fpwayl_frame_geometry,
       Spwayl_frame_geometry, 0, 1, 0,
       doc: /* Return geometric attributes of FRAME.
FRAME must be a live frame and defaults to the selected one.  See
`frame-geometry' for the meaning of the returned alist.  */)
  (Lisp_Object frame)
{
  return pwayl_frame_geometry (frame, Qnil);
}

DEFUN ("pwayl-frame-edges", Fpwayl_frame_edges, Spwayl_frame_edges,
       0, 2, 0,
       doc: /* Return edge coordinates of FRAME.
See `frame-edges' for the meaning of TYPE and the return value.  */)
  (Lisp_Object frame, Lisp_Object type)
{
  return pwayl_frame_geometry (frame, ((EQ (type, Qouter_edges)
				     || EQ (type, Qinner_edges))
				    ? type : Qnative_edges));
}

DEFUN ("pwayl-mouse-absolute-pixel-position",
       Fpwayl_mouse_absolute_pixel_position,
       Spwayl_mouse_absolute_pixel_position, 0, 0, 0,
       doc: /* Return absolute position of mouse cursor in pixels.
The position is returned as a cons cell (X . Y).  Wayland has no
global pointer query, so this is the last pointer position within a
frame, offset by the position of that frame.  */)
  (void)
{
  struct frame *selected = SELECTED_FRAME ();
  struct pwayl_display_info *dpyinfo;
  struct frame *f;
  int x, y;

  if (!FRAME_PWAYL_P (selected))
    return Fcons (make_fixnum (0), make_fixnum (0));

  block_input ();

  dpyinfo = FRAME_DISPLAY_INFO (selected);
  f = gui_mouse_grabbed (dpyinfo) ? dpyinfo->last_mouse_frame
    : dpyinfo->pointer_focus;
  if (!f || !FRAME_PWAYL_P (f) || FRAME_DISPLAY_INFO (f) != dpyinfo)
    f = selected;

  x = f->left_pos + dpyinfo->pointer_x;
  y = f->top_pos + dpyinfo->pointer_y;

  unblock_input ();

  return Fcons (make_fixnum (x), make_fixnum (y));
}

#ifdef PWAYL_SKIA_TEST_HOOKS
#include "pwaylfns-tests.inc"
#endif /* PWAYL_SKIA_TEST_HOOKS */

DEFUN ("x-export-frames", Fx_export_frames, Sx_export_frames, 0, 2, 0,
       doc: /* SKIP: real doc in xfns.c.  */)
  (Lisp_Object frames, Lisp_Object type)
{
  Lisp_Object rest, tmp;

  if (!CONSP (frames))
    frames = list1 (frames);

  tmp = Qnil;
  for (rest = frames; CONSP (rest); rest = XCDR (rest))
    {
      struct frame *f = decode_window_system_frame (XCAR (rest));
      Lisp_Object frame;

      if (!FRAME_PWAYL_P (f))
	error ("Frames to be exported must be Wayland frames");
      if (!FRAME_VISIBLE_P (f))
	error ("Frames to be exported must be visible");

      XSETFRAME (frame, f);
      tmp = Fcons (frame, tmp);
    }

  return pwayl_skia_export_frames (Fnreverse (tmp), type);
}

void
syms_of_pwaylfns (void)
{
  DEFSYM (Qpwayl_popup_grab, "pwayl-popup-grab");
  DEFSYM (Qpwayl__hide_tip, "pwayl--hide-tip");
  DEFSYM (Qtrue_color, "true-color");
  DEFSYM (Qpdf, "pdf");

  DEFVAR_LISP ("x-cursor-fore-pixel", Vx_cursor_fore_pixel,
	       doc: /* SKIP: real doc in xfns.c.  */);
  Vx_cursor_fore_pixel = Qnil;

  DEFVAR_LISP ("wayland-version-string", Vwayland_version_string,
	       doc: /* Version info for the Wayland client library.  */);
  Vwayland_version_string = build_string (WAYLAND_VERSION);

  defsubr (&Sx_create_frame);
  defsubr (&Spwayl_frame_geometry);
  defsubr (&Spwayl_frame_edges);
  defsubr (&Spwayl_mouse_absolute_pixel_position);
#ifdef PWAYL_SKIA_TEST_HOOKS
  pwayl_defsubr_pwaylfns_tests ();
#endif
  defsubr (&Sx_export_frames);
  defsubr (&Sx_open_connection);
  defsubr (&Sx_close_connection);
  defsubr (&Sx_display_list);
  defsubr (&Sxw_display_color_p);
  defsubr (&Sxw_color_defined_p);
  defsubr (&Sxw_color_values);
  defsubr (&Spwayl_display_monitor_attributes_list);
  defsubr (&Sx_display_pixel_width);
  defsubr (&Sx_display_pixel_height);
  defsubr (&Sx_display_screens);
  defsubr (&Sx_display_mm_width);
  defsubr (&Sx_display_mm_height);
  defsubr (&Sx_display_planes);
  defsubr (&Sx_display_color_cells);
  defsubr (&Sx_display_grayscale_p);
  defsubr (&Sx_display_backing_store);
  defsubr (&Sx_display_visual_class);
  defsubr (&Sx_display_save_under);
  defsubr (&Sx_hide_tip);
}
