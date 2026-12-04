# Emacs with a native Wayland backend

This fork of GNU Emacs adds `pwayl`, a window-system backend that makes
Emacs a native Wayland client.  It talks to the compositor directly and
draws with Skia on the GPU; GTK, GDK and Cairo are not involved.

Everything else is ordinary Emacs.  There is no new Lisp API: your
configuration and packages work as they do on any other build.

## Why

Emacs has two ways to run on Wayland:

- through XWayland, an X11 emulation layer;
- as `pgtk`, a pure GTK 3 build that draws with Cairo on the CPU.

On high-resolution, high-refresh displays both make redisplay
CPU-bound, and it gets worse under load or with power saving on.
Upstream is tied to GTK 3 and Cairo, and a GTK 4 port would be a large
job.  This fork removes the toolkit instead and replaces Cairo with
Skia over EGL.  The goal is a redisplay that stays responsive at 4K and
120 Hz without spending the CPU on it.

## Approach

- **A new backend beside the existing ones.**  `pwayl` sits next to
  X11, `pgtk` and the others, and is selected with `--with-pwayl`.
  Other backends are unchanged.
- **Wayland directly.**  xdg-shell toplevels and popups, subsurface
  child frames, fractional scale, input methods over text-input-v3,
  clipboard, primary selection and drag and drop.
- **Skia on the GPU.**  One EGL and Skia context per display, a
  persistent framebuffer for Emacs's incremental redisplay, damage
  passed to the compositor, a GPU image cache, and FreeType fonts
  shaped with HarfBuzz.
- **Upstream shape.**  The backend is a short series of commits in GNU
  style, with ChangeLog messages, NEWS, INSTALL and tests, that could
  be sent to emacs-devel as it is.

[admin/notes/pwayl](admin/notes/pwayl) has the design: file layout,
the renderer seam, contexts, presentation and coordinates.

## Results

Against stock `emacs-pgtk` 31.1 (same Emacs version, both built by
nixpkgs with native compilation) under headless sway on an AMD Radeon
890M:

| Display              | Redisplays per second |
|----------------------|-----------------------|
| 1920×1080, scale 1   | 1.6–2.4× pgtk         |
| 2560×1440, scale 1.5 | 1.75–3.6× pgtk        |
| 3840×2160, scale 2   | 1.6–3.8× pgtk         |

Each redisplay costs 2–6× less CPU.  The low end is image churn, where
both builds decode images on the CPU.  The high end is scrolling at a
fractional scale, where GTK 3 paints a buffer twice the size and the
compositor scales it down.

Frames the compositor suspends are not redisplayed, so hidden frames
cost nothing.  It is most noticeable when editing text and in terminal
emulators such as `vterm` or [el-rio](https://codeberg.org/ezemtsov/el-rio).

## Status

I use it every day, both as a regular Wayland client and under
[EWM](https://codeberg.org/ezemtsov/ewm), where Emacs is the
compositor.  Any compositor with linux-dmabuf version 4 should work;
sway and GNOME (mutter) are tested on every update.  Please report
problems in the [issues](https://codeberg.org/ezemtsov/emacs/issues).

Differences from other builds:

- The compositor places windows, so `set-frame-position` has no effect.
- Frames lay out in device pixels at one scale for the whole display,
  the largest among its outputs; `frame-scale-factor` returns 1.

## Getting it

| Branch           | Base                  | Contents                     |
|------------------|-----------------------|------------------------------|
| `wayland-31`     | upstream `emacs-31`   | the backend                  |
| `wayland-32`     | upstream `master`     | the backend                  |
| `wayland-31-dev` | `wayland-31`          | plus the development harness |
| `wayland-32-dev` | `wayland-32`          | plus this README and the harness |

The branches follow upstream, updated by hand every so often.

Build with `./configure --with-pwayl`.  It needs Skia, libepoxy,
wayland-client, wayland-cursor, xkbcommon, gbm, libdrm,
wayland-protocols 1.45 or later and wayland-scanner; see
[INSTALL](INSTALL).

With Nix, use `emacs-pwayl` from
[emacs-overlay](https://github.com/nix-community/emacs-overlay)
(`wayland-31`), or `emacs31-pwayl` and `emacs32-pwayl` from the EWM
flake's overlay.

## Upstreaming

There is no plan to upstream this, though the series is kept clean
enough to send.  It is still being tested.  The code was written over
months by AI agents, which current GNU policy does not accept.  And the
amount of work needed the freedom to decide design questions quickly.
If the Emacs community wants it, I am happy to help refactor it into
whatever shape it needs.

The rest of this tree is GNU Emacs; its own readme is [README](README).
