/* Definitions and headers for communication with native Wayland.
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

#ifndef PWAYLGUI_H
#define PWAYLGUI_H

/* The X-flavored typedefs and macros that generic Emacs GUI code
   expects, without any Xlib dependency.  Pixel-container/pixmap types
   come from dispextern.h's USE_SKIA block.  */

/* A cursor here is an Emacs-owned handle (Wayland has no cursor
   objects; shapes are set per-pointer-enter).  Defined opaquely; the
   backend fills in the concrete struct.  */
typedef struct pwayl_emacs_cursor *Emacs_Cursor;

typedef int Window;
typedef struct wl_display Display;

#define WINDOW_HANDLE_UINTPTR(h) ((uintptr_t) (h))

/* Xism */
typedef void *XrmDatabase;

/* Some sort of attempt to normalize rectangle handling.  */
typedef struct
{
  int x, y;
  unsigned width, height;
} XRectangle;

/* This stuff is needed by frame.c.  */
#define NorthWestGravity	1
#define NorthEastGravity	3
#define SouthWestGravity	7
#define SouthEastGravity	9

#define NoValue		0x0000
#define XValue  	0x0001
#define YValue		0x0002
#define WidthValue  	0x0004
#define HeightValue  	0x0008
#define AllValues 	0x000F
#define XNegative 	0x0010
#define YNegative 	0x0020

#define USPosition	(1L << 0)	/* user specified x, y */
#define USSize		(1L << 1)	/* user specified size */

#define PPosition	(1L << 2)	/* program specified position */
#define PSize		(1L << 3)	/* program specified size */

#define NativeRectangle XRectangle

#define CONVERT_TO_EMACS_RECT(xr, nr)		\
  ((xr).x     = (nr).x,				\
   (xr).y     = (nr).y,				\
   (xr).width = (nr).width,			\
   (xr).height = (nr).height)

#define CONVERT_FROM_EMACS_RECT(xr, nr)		\
  ((nr).x      = (xr).x,			\
   (nr).y      = (xr).y,			\
   (nr).width  = (xr).width,			\
   (nr).height = (xr).height)

#define STORE_NATIVE_RECT(nr, px, py, pwidth, pheight)	\
  ((nr).x      = (px),					\
   (nr).y      = (py),					\
   (nr).width  = (pwidth),				\
   (nr).height = (pheight))

#endif /* PWAYLGUI_H */
