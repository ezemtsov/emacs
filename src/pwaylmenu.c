/* Wayland popup menus and dialogs.
   Copyright (C) 2026 Free Software Foundation, Inc.

This file is part of GNU Emacs.

GNU Emacs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

GNU Emacs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.  */

#include <config.h>

#include "lisp.h"
#include "frame.h"
#include "keyboard.h"
#include "menu.h"
#include "termhooks.h"
#include "pwaylterm.h"

static Lisp_Object
pwayl_menu_item_model (int id, Lisp_Object label, Lisp_Object enable,
		    Lisp_Object selected, Lisp_Object type,
		    Lisp_Object key, Lisp_Object help, int indent)
{
  return listn (18,
		Qkind, Qitem,
		QCid, make_fixnum (id),
		QClabel, label,
		QCenabled, !NILP (enable) ? Qt : Qnil,
		QCselected, !NILP (selected) ? Qt : Qnil,
		/* The Lisp renderer matches the plain symbols `toggle'
		   and `radio', not the :toggle/:radio keywords menu_items
		   carries.  */
		QCbutton, (EQ (type, QCtoggle) ? Qtoggle
			   : EQ (type, QCradio) ? Qradio : Qnil),
		QCkey, key,
		QChelp, STRINGP (help) ? help : Qnil,
		QCindent, make_fixnum (indent));
}

static Lisp_Object
pwayl_menu_pane_model (Lisp_Object label)
{
  return listn (4, Qkind, Qpane, QClabel, label);
}

static Lisp_Object
pwayl_menu_separator_model (int indent)
{
  return listn (4, Qkind, Qseparator, QCindent, make_fixnum (indent));
}

static void
pwayl_menu_build_model (int menuflags, Lisp_Object *roots)
{
  int submenu_depth = 0;
  int i = 0;

  roots[0] = Qnil;		/* Model.  */
  roots[1] = Qnil;		/* Current model entry.  */
  roots[2] = Qnil;		/* Current display label.  */

  while (i < menu_items_used)
    {
      if (NILP (AREF (menu_items, i)))
	{
	  submenu_depth++;
	  i++;
	}
      else if (EQ (AREF (menu_items, i), Qlambda))
	{
	  if (submenu_depth > 0)
	    submenu_depth--;
	  i++;
	}
      else if (EQ (AREF (menu_items, i), Qquote))
	{
	  roots[1] = pwayl_menu_separator_model (submenu_depth);
	  roots[0] = Fcons (roots[1], roots[0]);
	  i++;
	}
      else if (EQ (AREF (menu_items, i), Qt))
	{
	  Lisp_Object pane_name = AREF (menu_items,
					i + MENU_ITEMS_PANE_NAME);
	  Lisp_Object prefix = AREF (menu_items,
				     i + MENU_ITEMS_PANE_PREFIX);

	  if ((menuflags & MENU_KEYMAPS) && !NILP (prefix)
	      && STRINGP (pane_name) && SCHARS (pane_name) > 0)
	    pane_name = Fsubstring (pane_name, make_fixnum (1), Qnil);

	  if (submenu_depth == 0 && menu_items_n_panes > 1)
	    {
	      roots[2] = pane_name;
	      roots[1] = pwayl_menu_pane_model (roots[2]);
	      roots[0] = Fcons (roots[1], roots[0]);
	    }

	  i += MENU_ITEMS_PANE_LENGTH;
	}
      else
	{
	  Lisp_Object item_name = AREF (menu_items,
					i + MENU_ITEMS_ITEM_NAME);
	  Lisp_Object enable = AREF (menu_items,
				     i + MENU_ITEMS_ITEM_ENABLE);
	  Lisp_Object def = AREF (menu_items,
				  i + MENU_ITEMS_ITEM_DEFINITION);
	  Lisp_Object type = AREF (menu_items,
				   i + MENU_ITEMS_ITEM_TYPE);
	  Lisp_Object selected = AREF (menu_items,
				       i + MENU_ITEMS_ITEM_SELECTED);
	  Lisp_Object key = AREF (menu_items,
				  i + MENU_ITEMS_ITEM_EQUIV_KEY);
	  Lisp_Object help = AREF (menu_items,
				   i + MENU_ITEMS_ITEM_HELP);

	  if (STRINGP (item_name)
	      && NILP (def)
	      && menu_separator_name_p (SSDATA (item_name)))
	    {
	      roots[1] = pwayl_menu_separator_model (submenu_depth);
	      roots[0] = Fcons (roots[1], roots[0]);
	    }
	  else if (STRINGP (item_name))
	    {
	      roots[1] = pwayl_menu_item_model (i, item_name, enable,
					     selected, type, key,
					     help,
					     submenu_depth);
	      roots[0] = Fcons (roots[1], roots[0]);
	    }

	  i += MENU_ITEMS_ITEM_LENGTH;
	}
    }

  roots[0] = Fnreverse (roots[0]);
}

/* Return a vector mapping each item id (index into menu_items) to the
   selection result for that item.  The Lisp menu loop runs arbitrary
   code with menu_items_inuse unbound, so a re-entrant menu can clobber
   menu_items before the selected id comes back; resolving ids against
   this snapshot keeps the mapping stable.  */

static Lisp_Object
pwayl_menu_snapshot_results (int menuflags)
{
  Lisp_Object snapshot = make_nil_vector (max (menu_items_used, 1));
  Lisp_Object *subprefix_stack;
  Lisp_Object prefix = Qnil;
  Lisp_Object entry = Qnil;
  int submenu_depth = 0;
  int i = 0;
  USE_SAFE_ALLOCA;

  SAFE_NALLOCA (subprefix_stack, 1, max (menu_items_used, 1));

  while (i < menu_items_used)
    {
      if (NILP (AREF (menu_items, i)))
	{
	  subprefix_stack[submenu_depth++] = prefix;
	  prefix = entry;
	  i++;
	}
      else if (EQ (AREF (menu_items, i), Qlambda))
	{
	  if (submenu_depth > 0)
	    prefix = subprefix_stack[--submenu_depth];
	  i++;
	}
      else if (EQ (AREF (menu_items, i), Qt))
	{
	  prefix = AREF (menu_items, i + MENU_ITEMS_PANE_PREFIX);
	  i += MENU_ITEMS_PANE_LENGTH;
	}
      else if (EQ (AREF (menu_items, i), Qquote))
	i++;
      else
	{
	  Lisp_Object result;

	  entry = AREF (menu_items, i + MENU_ITEMS_ITEM_VALUE);
	  result = entry;
	  if (menuflags & MENU_KEYMAPS)
	    {
	      result = list1 (entry);
	      if (!NILP (prefix))
		result = Fcons (prefix, result);
	      for (int j = submenu_depth - 1; j >= 0; j--)
		if (!NILP (subprefix_stack[j]))
		  result = Fcons (subprefix_stack[j], result);
	    }
	  ASET (snapshot, i, result);
	  i += MENU_ITEMS_ITEM_LENGTH;
	}
    }

  SAFE_FREE ();
  return snapshot;
}

Lisp_Object
pwayl_menu_show (struct frame *f, int x, int y, int menuflags,
	      Lisp_Object title, const char **error_name)
{
  struct pwayl_display_info *dpyinfo = FRAME_DISPLAY_INFO (f);
  Lisp_Object *roots;
  Lisp_Object selection;
  USE_SAFE_ALLOCA;

  eassert (FRAME_WAYLAND_P (f));

  *error_name = NULL;

  if (menu_items_n_panes == 0)
    return Qnil;

  if (menu_items_used <= MENU_ITEMS_PANE_LENGTH || !VECTORP (menu_items))
    {
      *error_name = "Empty menu";
      return Qnil;
    }

  if (NILP (Ffboundp (Qpwayl__menu_show)))
    {
      *error_name = "Wayland popup menu renderer is not loaded";
      return Qnil;
    }

  SAFE_ALLOCA_LISP (roots, 6);
  XSETFRAME (roots[3], f);
  roots[4] = title;
  pwayl_menu_build_model (menuflags, roots);
  /* Snapshot the id -> result mapping while menu_items is still
     valid; the calln below runs arbitrary Lisp that may reuse it.  */
  roots[5] = pwayl_menu_snapshot_results (menuflags);
  /* Treat the popup as click-driven when a pointer button is held as
     it opens, not only when menu.c set MENU_FOR_CLICK: a menu popped
     up from a command (e.g. mouse-minor-mode-menu) arrives with a
     precomputed position and loses that flag, yet the toolkits (GTK,
     Xt) still let the opening click's release keep the menu up.
     DPYINFO->grabbed is the mask of buttons currently down.  */
  selection = calln (Qpwayl__menu_show, roots[3], make_fixnum (x),
		     make_fixnum (y), roots[4], roots[0],
		     ((menuflags & MENU_FOR_CLICK) || dpyinfo->grabbed)
		     ? Qt : Qnil,
		     (menuflags & MENU_KBD_NAVIGATION) ? Qt : Qnil);

  if (NILP (selection))
    {
      SAFE_FREE ();
      if (!(menuflags & MENU_FOR_CLICK))
	quit ();
      return Qnil;
    }

  if (CONSP (selection) && FIXNUMP (XCAR (selection))
      && FIXNUMP (XCDR (selection)))
    {
      SAFE_FREE ();
      return selection;
    }

  if (!FIXNUMP (selection)
      || XFIXNUM (selection) < 0
      || XFIXNUM (selection) >= ASIZE (roots[5]))
    {
      SAFE_FREE ();
      *error_name = "Invalid Wayland menu selection";
      return Qnil;
    }

  Lisp_Object result = AREF (roots[5], XFIXNUM (selection));
  SAFE_FREE ();
  return result;
}

Lisp_Object
pwayl_popup_dialog (struct frame *f, Lisp_Object header, Lisp_Object contents)
{
  Lisp_Object title;
  Lisp_Object selection;
  const char *error_name = NULL;
  specpdl_ref specpdl_count = SPECPDL_INDEX ();

  check_window_system (f);

  title = Fcar (contents);
  CHECK_STRING (title);
  record_unwind_protect_void (unuse_menu_items);

  if (NILP (Fcar (Fcdr (contents))))
    contents = list2 (title, Fcons (build_string ("Ok"), Qt));

  list_of_panes (list1 (contents));

  /* Match menu.c's Fx_popup_menu: release menu_items_inuse before
     the Lisp menu loop runs arbitrary code (timers, process
     filters), so a re-entrant menu does not signal "Trying to use a
     menu from within a menu-entry".  pwayl_menu_show snapshots
     everything it needs from menu_items before calling Lisp.  */
  unbind_to (specpdl_count, Qnil);
  record_unwind_protect_void (discard_menu_items);

  /* TITLE is the dialog's actual message (the single pane's name,
     which pwayl_menu_build_model suppresses for single-pane menus);
     it must be what the popup displays, as on the other ports
     (e.g. haikumenu.c shows the pane name as the alert text).  */
  selection = pwayl_menu_show (f, FRAME_PIXEL_WIDTH (f) / 2,
			    FRAME_PIXEL_HEIGHT (f) / 2, 0,
			    title, &error_name);

  unbind_to (specpdl_count, Qnil);

  if (error_name)
    error ("%s", error_name);

  return selection;
}

void
syms_of_pwaylmenu (void)
{
  DEFSYM (Qpwayl__menu_show, "pwayl--menu-show");
  DEFSYM (Qkind, ":kind");
  DEFSYM (Qpane, "pane");
  DEFSYM (Qitem, "item");
  DEFSYM (Qseparator, "separator");
  DEFSYM (Qtoggle, "toggle");
  DEFSYM (Qradio, "radio");
  DEFSYM (QCid, ":id");
  DEFSYM (QClabel, ":label");
  DEFSYM (QCenabled, ":enabled");
  DEFSYM (QCselected, ":selected");
  DEFSYM (QCbutton, ":button");
  DEFSYM (QCkey, ":key");
  DEFSYM (QChelp, ":help");
  DEFSYM (QCindent, ":indent");
}
