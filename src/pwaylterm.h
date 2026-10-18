/* Definitions and headers for the native Wayland + Skia backend.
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

#ifndef PWAYLTERM_H
#define PWAYLTERM_H

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "dispextern.h"
#include "frame.h"
#include "pwaylrender.h"

struct zwp_linux_dmabuf_v1;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct xdg_popup;
struct wl_subcompositor;
struct wl_subsurface;
struct wp_viewporter;
struct wp_viewport;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct zwp_primary_selection_device_manager_v1;
struct zwp_primary_selection_device_v1;
struct zwp_primary_selection_source_v1;
struct zwp_primary_selection_offer_v1;
struct zwp_text_input_manager_v3;
struct zwp_text_input_v3;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct zxdg_output_manager_v1;
struct zxdg_output_v1;
#ifdef PWAYL_SKIA_TEST_HOOKS
struct wp_presentation;
struct wp_presentation_feedback;
#endif
struct xdg_activation_v1;
struct xdg_activation_token_v1;
struct ext_background_effect_manager_v1;
struct ext_background_effect_surface_v1;
struct xkb_compose_table;
struct xkb_compose_state;
#ifdef PWAYL_SKIA_TEST_HOOKS
struct pwayl_presentation_feedback_record;
#endif
struct pwayl_activation_token_record;
struct pwayl_selection_source_payload;

enum
  {
    /* Fixed wire-format overhead for every Wayland message and string
       argument.  Variable string bytes are NUL-terminated and padded.  */
    PWAYL_WIRE_MESSAGE_HEADER_BYTES = 8,
    PWAYL_WIRE_STRING_LENGTH_BYTES = 4
  };

extern ptrdiff_t pwayl_request_string_max_bytes (ptrdiff_t);
extern ptrdiff_t pwayl_utf8_prefix_bytes (const char *, ptrdiff_t);
extern char *pwayl_xmemdup0 (const char *, ptrdiff_t);

/* A physical Wayland output advertised by the compositor.  Do not confuse
   this with pwayl_frame_output, which is Emacs's per-frame backend state.  */
struct pwayl_monitor
{
  struct pwayl_monitor *next;
  struct pwayl_display_info *display_info;
  struct wl_output *output;
  struct zxdg_output_v1 *xdg_output;
  uint32_t registry_name;

  int x, y;
  int width, height;
  int logical_x, logical_y;
  int logical_width, logical_height;
  int refresh;
  int mm_width, mm_height;
  int subpixel, transform;
  int scale;
  bool done;
  /* A property changed since the last done, so the state is torn.  */
  bool pending;
  bool logical_position_valid;
  bool logical_size_valid;
#ifdef PWAYL_SKIA_TEST_HOOKS
  bool xdg_done;
#endif

  char *make;
  char *model;
  char *name;
  char *description;
  char *xdg_name;
  char *xdg_description;
};

/* Bitmap cache record.  */
struct pwayl_bitmap_record
{
  char *file;
  int refcount;
  int height, width, depth;
  skia_image_t *skia_image;
};

/* A touch sequence in progress on a frame, from wl_touch.down until
   wl_touch.up or wl_touch.cancel.  */
struct pwayl_touch_point
{
  struct pwayl_touch_point *next;
  /* The wl_touch sequence id.  */
  int32_t id;
  /* The identifier of this sequence reported to Lisp.  */
  EMACS_INT local_detail;
  /* The last position, in frame pixels.  */
  int x, y;
  struct frame *frame;
  /* Whether the sequence began on the tool bar, which handles it
     instead of Lisp.  */
  bool tool_bar_p;
};

/* Display-level state.  One per Wayland connection (the Display_Info
   for this backend).  */
struct pwayl_display_info
{
  /* Chain of all display connections.  */
  struct pwayl_display_info *next;

  /* The generic terminal and its display-info back-pointer.  */
  struct terminal *terminal;

  /* The Wayland connection and globals bound from the registry.  */
  struct wl_display *display;
  /* The connection file descriptor (wl_display_get_fd).  Registered with
     Emacs's fd callback layer for read readiness and, while libwayland has
     pending outgoing bytes, write readiness.  */
  int connection;
  bool connection_write_watch;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_subcompositor *subcompositor;
  struct xdg_wm_base *wm_base;
  /* Fractional-scale + viewport globals (NULL if the compositor lacks
     them, in which case frames render at scale 1.0).  */
  struct wp_viewporter *viewporter;
  struct wp_fractional_scale_manager_v1 *fractional_scale_manager;
  struct zxdg_decoration_manager_v1 *decoration_manager;
  struct ext_background_effect_manager_v1 *background_effect_manager;
  struct zxdg_output_manager_v1 *xdg_output_manager;
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct wp_presentation *presentation;
  uint32_t presentation_clock_id;
  bool presentation_clock_id_valid;
#endif
  struct xdg_activation_v1 *activation;
  struct zwp_linux_dmabuf_v1 *linux_dmabuf;
  struct pwayl_activation_token_record *activation_tokens;
#ifdef PWAYL_SKIA_TEST_HOOKS
  uintmax_t activation_request_count;
  uintmax_t activation_done_count;
  uintmax_t activation_activate_count;
#endif
  struct wl_data_device_manager *data_device_manager;
  struct wl_seat *seat;
  /* Registry name the seat was announced under, so global_remove can
     tear it down (single-seat model; extra seats are ignored).  */
  uint32_t seat_registry_name;
  struct wl_keyboard *keyboard;

  /* Renderer state for this connection (pwaylrender.h).  */
  struct pwayl_skia_display skia;

  /* xkb keyboard state.  The keymap comes from the compositor over the
     wl_keyboard.keymap event; xkb_state tracks pressed modifiers/group.  */
  struct xkb_context *xkb_context;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;

  /* Client-side dead-key composition (xkb-compose): without it dead
     keysyms produce no input at all when no compositor IME is active.
     The table is built once from the locale; the state is reset on
     keymap replacement and keyboard focus loss.  */
  struct xkb_compose_table *xkb_compose_table;
  struct xkb_compose_state *xkb_compose_state;
  bool xkb_compose_unavailable;

  /* The raw frame whose Wayland surface owns wl_keyboard focus.  */
  struct frame *kbd_focus_surface;

  /* The effective frame that currently receives keyboard events.  */
  struct frame *kbd_focus;

  /* Most recent input event time, for focus handling.  */
  Time last_user_time;

  /* Client-side key auto-repeat.  Wayland delivers a single key press and
     release, so the client synthesizes repeats at the compositor's rate.
     A timerfd (registered as a keyboard wait descriptor) fires while a
     repeatable key is held; pwayl_read_socket drains it and re-sends the
     key once the compositor answers a roundtrip.  */
  int repeat_timer_fd;		/* timerfd, -1 if unavailable */
  struct wl_callback *repeat_sync; /* roundtrip of the due repeat */
  int repeat_rate;		/* repeats per second; 0 disables repeat */
  int repeat_delay;		/* ms before the first repeat */
  uint32_t repeat_key;		/* held evdev keycode, 0 if none */
  /* Timestamp stamped on synthesized events.  */
  Time repeat_time;

  /* Selection state (pwaylselect.c).  LAST_SERIAL is the most recent input
     event serial, required by set_selection requests.  */
  uint32_t last_serial;
  struct wl_data_device *data_device;
  struct wl_data_source *selection_source;  /* set while we own CLIPBOARD */
  struct wl_data_offer *selection_offer;	/* set when a peer owns it */
  /* Offer introduced by wl_data_device.data_offer but not yet claimed
     by a selection or enter event; destroyed at teardown if the claim
     never arrives.  */
  struct wl_data_offer *pending_data_offer;
  struct zwp_primary_selection_device_manager_v1 *primary_selection_manager;
  struct zwp_primary_selection_device_v1 *primary_selection_device;
  struct zwp_primary_selection_source_v1 *primary_selection_source;
  struct zwp_primary_selection_offer_v1 *primary_selection_offer;
  struct zwp_primary_selection_offer_v1 *pending_primary_offer;
  struct wl_data_source *dnd_source;	/* set while outbound DnD runs */
  /* Whether the outbound drag in progress may drop on our own frames
     (the ALLOW-CURRENT-FRAME argument of `pwayl-begin-drag').  */
  bool dnd_allow_current_frame;
  struct pwayl_selection_source_payload *dnd_selection_payload;
  /* Live source payloads, including replaced sources waiting for compositor
     cancellation.  */
  struct pwayl_selection_source_payload *selection_source_payloads;

  /* Input method support (zwp_text_input_v3).  Protocol callbacks only
     collect pending state while input is blocked; pwayl_read_socket applies it
     after unblocking and enqueues normal Emacs events.  */
  struct zwp_text_input_manager_v3 *text_input_manager;
  struct zwp_text_input_v3 *text_input;
  struct frame *text_input_focus_surface;
  struct frame *text_input_focus;
  struct frame *text_input_pending_focus_surface;
  struct frame *text_input_pending_focus;
  bool text_input_active;
  uint32_t text_input_request_serial;
  uint32_t text_input_done_serial;
  char *text_input_preedit;
  bool text_input_preedit_pending;
  bool text_input_preedit_active;
  int32_t text_input_preedit_cursor_begin;
  int32_t text_input_preedit_cursor_end;
  char *text_input_commit;
  bool text_input_commit_pending;
  uint32_t text_input_delete_before;
  uint32_t text_input_delete_after;
  bool text_input_pending_done;
  bool text_input_cursor_rect_valid;
  int text_input_cursor_x;
  int text_input_cursor_y;
  int text_input_cursor_width;
  int text_input_cursor_height;
  /* Last surrounding-text state pushed to the compositor, so point
     motion that leaves (text, cursor, anchor) unchanged skips the
     set_surrounding_text+commit round trip.  Invalidated on text-input
     focus changes (the compositor forgets state across enable).  */
  bool text_input_surrounding_valid;
  char *text_input_surrounding;
  ptrdiff_t text_input_surrounding_point;
  ptrdiff_t text_input_surrounding_mark;
  /* Buffer state behind the last surrounding push, an upstream dedup:
     when unchanged, the extraction and encoding are skipped entirely.
     The buffer pointer is compared for identity only.  */
  struct buffer *text_input_surrounding_buffer;
  modiff_count text_input_surrounding_modiff;
  ptrdiff_t text_input_surrounding_pt;
  ptrdiff_t text_input_surrounding_mark_pos;
  /* Whether the next surrounding push reflects buffer changes made by
     applying the input method's own commit/delete events; external
     changes are flagged to the IME via set_text_change_cause.  */
  bool text_input_change_from_ime;
#ifdef PWAYL_SKIA_TEST_HOOKS
  int text_input_enter_count;
  int text_input_leave_count;
  int text_input_preedit_count;
  int text_input_commit_count;
  int text_input_delete_count;
  int text_input_done_count;
#endif

  /* Incoming drag-and-drop state.  The Wayland data-device listener only
     records the drop while input is blocked; pwayl_read_socket drains it after
     unblocking and queues the Emacs drag-n-drop event.  */
  struct wl_data_offer *dnd_offer;
  struct frame *dnd_frame;
  uint32_t dnd_serial;
  Time dnd_time;
  int dnd_x, dnd_y;
  bool dnd_drop_pending;
#ifdef PWAYL_SKIA_TEST_HOOKS
  int dnd_drop_count;
#endif

  /* Cached resource name / class for frames.  */
  Lisp_Object name_list_element;

  /* Fields the generic display/redisplay code expects on any
     window-system display-info.  */
  int reference_count;
  int n_planes;
  int n_fonts;
  int smallest_char_width;
  int smallest_font_height;
  double resx, resy;
  int grabbed;
  Window root_window;
  XrmDatabase rdb;

  /* Physical outputs currently advertised by the compositor.  */
  struct pwayl_monitor *monitors;
  int n_monitors;
  /* The display's layout scale: the largest device scale among its
     monitors (pwayl_update_display_scale).  Frames lay out in device
     pixels at it, and RESX/RESY are 96 dpi times it.  A decrease
     waits for SCALE_TIMER.  */
  double scale;
  struct atimer *scale_timer;
  /* Depth of pwayl_read_socket, whose exit flushes the queued input
     events; a roundtrip outside it asks for a read instead
     (pwayl_roundtrip).  */
  int reading_socket;

  /* Bitmap cache, used by image.c.  */
  struct pwayl_bitmap_record *bitmaps;
  ptrdiff_t bitmaps_size;
  ptrdiff_t bitmaps_last;

  /* Read by xdisp.c, never set: this backend has no scroll bars.  */
  Emacs_Cursor vertical_scroll_bar_cursor;

  /* Mouse-highlight state and focus tracking.  */
  Mouse_HLInfo mouse_highlight;
  struct frame *focus_frame, *highlight_frame, *x_focus_frame;
  struct frame *last_mouse_frame, *last_mouse_motion_frame;
  struct frame *last_mouse_glyph_frame;
  int last_mouse_motion_x, last_mouse_motion_y;
  XRectangle last_mouse_glyph;
  Time last_mouse_movement_time;

  /* Touch screen (wl_touch) input and the sequences in progress.  */
  struct wl_touch *touch;
  struct pwayl_touch_point *touchpoints;

  /* Pointer (wl_pointer / mouse) input.  Pointer focus is tracked
     separately from kbd_focus (independent surfaces on Wayland), and
     button/axis events carry no coordinates, so the latest pointer
     position is cached from enter/motion.  */
  struct wl_pointer *pointer;
  struct frame *pointer_focus;
  uint32_t pointer_enter_serial;	/* required by wl_pointer.set_cursor */
  /* Serial of the most recent pointer button PRESS (never a release;
     grab-serial consumers such as wl_data_device.start_drag reject
     release serials).  */
  uint32_t last_mouse_button_serial;
  /* Serial of the most recent key or button press, for requests that
     take an implicit-grab serial (xdg_popup.grab).  */
  uint32_t last_implicit_grab_serial;
  /* Device px at the pointer-focus frame's scale.  */
  int pointer_x, pointer_y;
  uint32_t pointer_time;
  /* Scrolling accumulated within one wl_pointer.frame group, flushed
     to wheel events by the frame handler: wheel steps in units of
     1/PWAYL_WHEEL_UNITS, and axis distances.  */
  int32_t scroll_steps_x, scroll_steps_y;
  wl_fixed_t scroll_smooth_x, scroll_smooth_y;
  /* What earlier frames left short of a whole wheel step, in the same
     units, and short of a whole line or column, in device pixels.  */
  int32_t scroll_steps_rem_x, scroll_steps_rem_y;
  double scroll_lines_rem_x, scroll_lines_rem_y;
  uint32_t scroll_axis_source;
  bool scroll_axis_source_valid;
  bool scroll_touch_active;
  bool scroll_stop;

  /* Pointer cursor (classic wayland-cursor route).  The theme is
     loaded at cursor_theme_size * cursor_theme_scale device pixels and
     reloaded when the pointer's output scale changes;
     cursor_theme_generation invalidates the wl_cursor pointers cached
     in each Emacs_Cursor across reloads.  */
  struct wl_shm *shm;
  struct wl_cursor_theme *cursor_theme;
  struct wl_cursor *cursor_default;
  struct wl_surface *cursor_surface;
  /* $XCURSOR_THEME, or NULL for the default.  */
  char *cursor_theme_name;
  int cursor_theme_size;		/* logical px, from $XCURSOR_SIZE */
  int cursor_theme_scale;
  unsigned cursor_theme_generation;
  /* Cursor last applied to the compositor for the current pointer
     focus; re-sends of the same cursor for the same enter serial are
     skipped.  Invalid until the first apply after wl_pointer.enter
     (the compositor resets the cursor on enter).  */
  Emacs_Cursor applied_cursor;
  uint32_t applied_cursor_serial;
  bool applied_cursor_valid;
  /* Copy, move, ask and no-drop cursors shown during a drag from this
     Emacs, created on first use (pwayl_dnd_update_cursor).  */
  Emacs_Cursor dnd_cursors[4];
};

/* How long a deferred present waits for a wl_surface.frame callback
   before giving up on the compositor and presenting anyway.  */
#define PWAYL_FRAME_CALLBACK_TIMEOUT_MS 100

/* The wp_fractional_scale_v1 unit: scales are multiples of 1/120.  */
#define PWAYL_SCALE_UNITS 120

/* The wl_pointer.axis_value120 unit: a wheel turns multiples of 1/120
   of a step.  */
#define PWAYL_WHEEL_UNITS 120

/* Factor applied to the axis distance of a precise scroll source, the
   one WebKit uses.  */
#define PWAYL_PRECISE_SCROLL_FACTOR 2.5

/* How long a decrease of the display scale waits before it applies, so
   an output that flaps costs no font reload.  */
#define PWAYL_SCALE_DECREASE_DELAY_MS 1500

enum pwayl_surface_role
{
  PWAYL_SURFACE_ROLE_NONE,
  PWAYL_SURFACE_ROLE_TOPLEVEL,
  PWAYL_SURFACE_ROLE_SUBSURFACE,
  PWAYL_SURFACE_ROLE_POPUP,
};

/* Per-frame backend state: f->output_data.pwayl.  */
struct pwayl_frame_output
{
  /* The frame this belongs to.  */
  struct frame *frame;

  /* Connection-level info.  */
  struct pwayl_display_info *display_info;

  /* Wayland surface stack.  */
  struct wl_surface *surface;
  struct wl_subsurface *subsurface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *xdg_toplevel;
  char *toplevel_title;
  struct xdg_popup *xdg_popup;
  struct zxdg_toplevel_decoration_v1 *toplevel_decoration;
  struct ext_background_effect_surface_v1 *background_effect;
  /* Cached pending regions; both default to empty on a new wl_surface.  */
  bool opaque_region_set, blur_region_set, surface_regions_dirty;
  enum pwayl_surface_role surface_role;

  /* Surface geometry is split by owner: Emacs owns requested child sizes,
     xdg_toplevel.configure owns configured toplevel sizes, and applied_*
     records the logical size currently represented by the buffer/viewport.  */
  bool configured;
  int requested_width, requested_height;
  int configured_width, configured_height;
  int applied_width, applied_height;
  /* Whether the last xdg_toplevel.configure carried a state
     (maximized/fullscreen/tiled/resizing) that makes the compositor's
     size authoritative; while false the client may resize itself.  */
  bool toplevel_size_dictated;
  /* The last configure carried the suspended state (xdg-shell v6).  */
  bool toplevel_suspended;
  uint32_t decoration_requested_mode;
  uint32_t decoration_mode;
#ifdef PWAYL_SKIA_TEST_HOOKS
  int decoration_configure_count;
#endif
  int subsurface_x, subsurface_y;
  int popup_x, popup_y, popup_width, popup_height;
  uint32_t popup_reposition_token;
  bool popup_done;
#ifdef PWAYL_SKIA_TEST_HOOKS
  int popup_done_count;
#endif
  bool popup_grab_requested;
  bool popup_grabbed;
  /* Whether the current xdg_popup generation has received its
     xdg_popup.configure.  A configure sequence sent for a previous
     (destroyed) popup role can still arrive on the retained
     xdg_surface; acking its serial is a fatal xdg_wm_base error, so
     xdg_surface.configure acks are gated on this flag.  */
  bool popup_configure_seen;
#ifdef PWAYL_SKIA_TEST_HOOKS
  uintmax_t minimize_request_count;
#endif
  /* Set when the frame was minimized via xdg_toplevel.set_minimized;
     cleared on keyboard focus.  xdg-shell has no unset_minimized, so
     make-frame-visible deiconifies by requesting activation.  */
  bool minimize_requested;
  bool surface_mapped;
#ifdef PWAYL_SKIA_TEST_HOOKS
  uintmax_t surface_unmap_count;
#endif
  /* Whether the current xdg_toplevel generation has received its
     xdg_toplevel.configure; the toplevel counterpart of
     POPUP_CONFIGURE_SEEN above.  Unmapping destroys the xdg_toplevel
     role object but keeps the xdg_surface, so a configure sequence for
     the previous mapping can still arrive; acking its stale serial is
     a fatal xdg_wm_base error, and marking the surface configured
     would let the remap skip its mandatory initial-configure cycle.  */
  bool toplevel_configure_seen;

  /* The scale this frame's buffer and grid are laid out at: the
     display's when the frame was created or its fonts last reopened
     (pwayl_new_font).  The render buffer is sized at logical * SCALE
     and VIEWPORT maps it back down to the logical window size.  */
  double scale;
  /* Scale the compositor last preferred for this surface
     (wp_fractional_scale_v1), 0 if none yet; the scale of its monitor
     on a compositor without xdg-output.  */
  double preferred_scale;
  struct wp_viewport *viewport;
  struct wp_fractional_scale_v1 *fractional_scale;
  /* The monitor of the most recently entered output the surface is
     still on, NULL if none is known.  */
  struct pwayl_monitor *monitor;
  /* Outputs the surface has entered and not left, most recent last.  */
  struct wl_output **entered_outputs;
  int n_entered_outputs;
  ptrdiff_t entered_outputs_size;

  /* Renderer state for this frame (pwaylrender.h).  */
  struct pwayl_skia_frame skia;
  struct atimer *visible_bell_timer;

  /* Current device-pixel render size of the frame's buffer.  */
  int render_width, render_height;
  bool render_has_alpha;
  bool render_dirty;
  /* Whether the internal border strips must be repainted at the next
     update (frame cleared, or the border regions were overwritten).  */
  bool internal_border_dirty;
  /* Geometry and fill color of the last internal-border paint, so the
     unconditional clear_under_internal_border calls xdisp makes before
     every update_frame no-op in the steady state.  */
  bool internal_border_painted;
  int internal_border_painted_border;
  int internal_border_painted_width, internal_border_painted_height;
  int internal_border_painted_margin, internal_border_painted_bottom_margin;
  unsigned long internal_border_painted_color;
  /* Effective alpha last applied by pwayl_set_frame_alpha, so
     focus-highlight transitions with unchanged alpha (the default) do
     not garbage the frame.  */
  bool applied_alpha_valid;
  double applied_frame_alpha;
  double applied_alpha_background;
  struct pwayl_damage_region damage;
  struct pwayl_damage_region damage_history[PWAYL_DAMAGE_HISTORY_SIZE];
  /* Force the next present to publish full buffer damage.  Set when
     a resize or a recreated render target invalidates the presented
     state, since damage relative to it would leave the compositor
     showing stale pixels, such as an old cursor.  Cleared once such a
     present commits.  */
  bool present_needs_full_damage;

#ifdef PWAYL_SKIA_TEST_HOOKS
  /* Development/test presentation counters.  Queue/present rectangles are
     current-frame damage.  Draw rectangles are the window buffer repair
     region, which may include older damage when buffer age is > 1.  Pixel
     totals sum region rectangles; last-rect fields store region bounds.  */
  uintmax_t present_queue_area_count;
  uintmax_t present_queue_full_count;
  uintmax_t present_queue_area_pixels;
  uintmax_t present_queue_full_pixels;
  int present_queue_last_x, present_queue_last_y;
  int present_queue_last_width, present_queue_last_height;
  uintmax_t present_draw_count, present_draw_full_clip_count;
  uintmax_t present_draw_pixels;
  int present_draw_last_x, present_draw_last_y;
  int present_draw_last_width, present_draw_last_height;
  uintmax_t present_commit_count;
  uintmax_t present_commit_pixels;
  int present_commit_last_x, present_commit_last_y;
  int present_commit_last_width, present_commit_last_height;
  int present_last_buffer_age;
#endif
  struct wl_callback *frame_callback;
  /* When FRAME_CALLBACK was requested; deferred presents stop waiting
     for compositors that withhold callbacks (e.g. for occluded
     surfaces) once it is older than PWAYL_FRAME_CALLBACK_TIMEOUT_MS.  */
  struct timespec frame_callback_since;
#ifdef PWAYL_SKIA_TEST_HOOKS
  uintmax_t frame_callback_done_count;
  uintmax_t frame_callback_deferred_count;
  uintmax_t frame_callback_timeout_count;
#endif
  bool pending_present;
#ifdef PWAYL_SKIA_TEST_HOOKS
  struct pwayl_presentation_feedback_record *presentation_feedbacks;
#endif
#ifdef PWAYL_SKIA_TEST_HOOKS
  uintmax_t presentation_feedback_requested_count;
  uintmax_t presentation_feedback_presented_count;
  uintmax_t presentation_feedback_discarded_count;
  uintmax_t presentation_feedback_sync_output_count;
  uint64_t presentation_feedback_last_time_sec;
  uint32_t presentation_feedback_last_time_nsec;
  uint32_t presentation_feedback_last_refresh;
  uint64_t presentation_feedback_last_sequence;
  uint32_t presentation_feedback_last_flags;
  bool presentation_feedback_enabled;
  uintmax_t copy_area_gl_count;
  uintmax_t copy_area_fallback_count;
  uintmax_t copy_area_failure_count;
  uintmax_t copy_area_declined_count;
  uintmax_t copy_area_prepare_count;
  int copy_area_last_x, copy_area_last_y;
  int copy_area_last_width, copy_area_last_height;
#endif

  /* Transient text cursor overlay.  Rectangle cursors are composited into
     the window buffer during pwayl_present_frame, after the persistent
     content framebuffer has been blitted, which keeps cursor pixels out
     of the content backing store.  */
  bool cursor_overlay_visible;
  bool cursor_overlay_presented_visible;
  enum text_cursor_kinds cursor_overlay_type;
  int cursor_overlay_x, cursor_overlay_y;
  int cursor_overlay_width, cursor_overlay_height;
  int cursor_overlay_clip_x, cursor_overlay_clip_y;
  int cursor_overlay_clip_width, cursor_overlay_clip_height;
  int cursor_overlay_cursor_width;
  enum text_cursor_kinds cursor_overlay_presented_type;
  int cursor_overlay_presented_x, cursor_overlay_presented_y;
  int cursor_overlay_presented_width, cursor_overlay_presented_height;
  int cursor_overlay_presented_clip_x, cursor_overlay_presented_clip_y;
  int cursor_overlay_presented_clip_width;
  int cursor_overlay_presented_clip_height;
  unsigned long cursor_overlay_color;
  unsigned long cursor_overlay_presented_color;

  /* Emacs frame bookkeeping shared with generic code.  */
  struct font *font;
  int fontset;
  int baseline_offset;
  unsigned long background_color, foreground_color, cursor_color;
  unsigned long cursor_foreground_color, border_color;
  int border_width, internal_border_width;

  /* Relief colors for 3D box drawing.  Computed lazily by
     pwayl_setup_relief_colors from RELIEF_BACKGROUND; only the
     xgcv.foreground pixel is consumed by pwayl_draw_relief_rect.  */
  struct pwayl_relief
  {
    Emacs_GC xgcv;
  } white_relief, black_relief;
  /* The background the relief colors above were computed for, and
     whether they have been computed at all.  */
  unsigned long relief_background;
  bool relief_background_valid_p;

  /* Read by frame.c for `parent-id'; always 0, like ROOT_WINDOW.  */
  Window parent_desc;

  /* Cursor shapes, accessed by the generic redisplay code.  */
  Emacs_Cursor current_cursor;
  Emacs_Cursor text_cursor;
  Emacs_Cursor nontext_cursor;
  Emacs_Cursor modeline_cursor;
  Emacs_Cursor hand_cursor;
  Emacs_Cursor hourglass_cursor;
  Emacs_Cursor horizontal_drag_cursor;
  Emacs_Cursor vertical_drag_cursor;
  Emacs_Cursor left_edge_cursor;
  Emacs_Cursor top_left_corner_cursor;
  Emacs_Cursor top_edge_cursor;
  Emacs_Cursor top_right_corner_cursor;
  Emacs_Cursor right_edge_cursor;
  Emacs_Cursor bottom_right_corner_cursor;
  Emacs_Cursor bottom_edge_cursor;
  Emacs_Cursor bottom_left_corner_cursor;
  bool hourglass_visible;
};

/* Frame accessors.  */
#define FRAME_X_OUTPUT(f)        ((f)->output_data.pwayl)
#define FRAME_OUTPUT_DATA(f)     FRAME_X_OUTPUT (f)
#define FRAME_PWAYL_OUTPUT(f)    FRAME_X_OUTPUT (f)
#define FRAME_DISPLAY_INFO(f)    (FRAME_X_OUTPUT (f)->display_info)
#define FRAME_FONT(f)            (FRAME_X_OUTPUT (f)->font)
#define FRAME_FONTSET(f)         (FRAME_X_OUTPUT (f)->fontset)
#define FRAME_BASELINE_OFFSET(f) (FRAME_X_OUTPUT (f)->baseline_offset)
#define FRAME_PWAYL_SURFACE(f)   (FRAME_X_OUTPUT (f)->surface)
#define FRAME_SKIA_SURFACE(f)    (FRAME_X_OUTPUT (f)->skia.surface)
#define FRAME_SKIA_CANVAS(f)     (FRAME_X_OUTPUT (f)->skia.canvas)
#define FRAME_SKIA_GL_CONTEXT(f) (FRAME_DISPLAY_INFO (f)->skia.gl_context)
#define FRAME_SKIA_PAINT(f)      (FRAME_X_OUTPUT (f)->skia.paint)

/* There is no native window handle distinct from the surface.  */
#define FRAME_NATIVE_WINDOW(f)   (FRAME_X_OUTPUT (f)->surface)

#define BLACK_PIX_DEFAULT(f) 0x000000
#define WHITE_PIX_DEFAULT(f) 0xFFFFFF

#define RGB_TO_ULONG(r, g, b) (((r) << 16) | ((g) << 8) | (b))
#define ARGB_TO_ULONG(a, r, g, b) \
  (((a) << 24) | ((r) << 16) | ((g) << 8) | (b))
#define ALPHA_FROM_ULONG(color) ((color) >> 24)
#define RED_FROM_ULONG(color)	(((color) >> 16) & 0xff)
#define GREEN_FROM_ULONG(color) (((color) >> 8) & 0xff)
#define BLUE_FROM_ULONG(color)	((color) & 0xff)

/* The global list of Wayland display connections.  */
extern struct pwayl_display_info *x_display_list;

/* pwaylterm.c */
extern frame_parm_handler pwayl_frame_parm_handlers[];
extern struct pwayl_display_info *pwayl_term_init (Lisp_Object display_name);
extern struct pwayl_display_info *pwayl_display_info_for_name (Lisp_Object);
extern void pwayl_delete_terminal (struct terminal *);
extern bool pwayl_present_frame (struct frame *f);
extern double pwayl_frame_alpha (struct frame *f);
extern bool pwayl_frame_needs_buffer_alpha (struct frame *f);
extern void pwayl_invalidate_presented_state (struct pwayl_frame_output *out);
extern bool pwayl_make_surface (struct frame *f, int width, int height);
extern bool pwayl_reparent_frame (struct frame *f, Lisp_Object new_value);
extern bool pwayl_create_xdg_popup (struct frame *f, int width, int height);
extern bool pwayl_create_xdg_toplevel (struct frame *f);
extern bool
pwayl_commit_surface_wait_for_configure (struct pwayl_frame_output *out);
extern void
pwayl_commit_surface_elicit_configure (struct pwayl_frame_output *out);
extern void pwayl_update_surface_regions (struct pwayl_frame_output *out);
extern void pwayl_make_frame_visible (struct frame *f);
extern void pwayl_iconify_frame (struct frame *f);
/* Free F's Wayland and renderer resources (and its faces).  Does not
   touch terminal/display reference counts, so it is also safe for
   frames that never became official (unwind_create_frame).  */
extern void pwayl_destroy_window (struct frame *f);
extern void pwayl_enqueue_delete_frame (struct frame *f);
extern void pwayl_enqueue_drag_n_drop (struct frame *f, Time time, int x,
				       int y, Lisp_Object arg);
extern void pwayl_initialize_frame_cursors (struct frame *f);
extern void pwayl_dnd_update_cursor (struct pwayl_display_info *dpyinfo,
				     uint32_t action);
extern int pwayl_surface_buffer_scale (struct pwayl_frame_output *out);
extern void pwayl_clear_frame (struct frame *f);
extern void pwayl_clear_under_internal_border (struct frame *f);
extern struct frame *
pwayl_surface_to_frame (struct pwayl_display_info *dpyinfo,
			struct wl_surface *surface);
extern struct pwayl_monitor *pwayl_monitor_for_output
  (struct pwayl_display_info *dpyinfo, struct wl_output *output);
extern void pwayl_note_entered_output (struct pwayl_frame_output *out,
				       struct wl_output *output,
				       bool entered);
extern struct pwayl_monitor *
pwayl_entered_monitor (struct pwayl_frame_output *out);
extern bool pwayl_defined_color (struct frame *f, const char *color_name,
				 Emacs_Color *color, bool alloc,
				 bool make_index);
extern double pwayl_monitor_device_scale (struct pwayl_monitor *monitor);
extern void pwayl_update_display_scale (struct pwayl_display_info *dpyinfo);
extern int pwayl_roundtrip (struct pwayl_display_info *dpyinfo);
extern long pwayl_scale_units (double scale);
extern int pwayl_physical_size (struct pwayl_frame_output *out, int logical);
extern double pwayl_frame_output_scale (struct pwayl_frame_output *out);
extern int pwayl_logical_coord (struct pwayl_frame_output *out, int device);
extern int pwayl_logical_size (struct pwayl_frame_output *out, int device);
extern int pwayl_frame_coord_from_fixed (struct frame *f, wl_fixed_t fixed);
extern void pwayl_display_pixel_size (struct pwayl_display_info *dpyinfo,
				      int *width, int *height);
extern void pwayl_monitor_logical_geometry (struct pwayl_monitor *monitor,
					    double *x, double *y,
					    double *width, double *height);
extern void pwayl_monitor_device_geometry (struct pwayl_monitor *monitor,
					   int *x, int *y, int *width,
					   int *height);

/* Skia drawing seam shared with skiafont.c.  */
extern skia_canvas_t *pwayl_begin_skia_clip (struct frame *f);
extern void pwayl_end_skia_clip (struct frame *f);
extern void pwayl_set_paint_color (struct frame *f, unsigned long color,
				   bool respects_alpha_background);
extern void pwayl_set_glyph_string_clipping (struct glyph_string *s,
					     skia_canvas_t *canvas);
extern void init_pwaylterm (void);
extern void syms_of_pwaylterm (void);
extern void mark_pwaylterm (void);

/* pwaylselect.c */
extern void pwayl_selection_setup (struct pwayl_display_info *dpyinfo);
extern void
pwayl_selection_cancel_frame_dnd (struct pwayl_display_info *dpyinfo,
				  struct frame *f);
extern void
pwayl_selection_handle_pending_dnd (struct pwayl_display_info *dpyinfo);
extern void pwayl_selection_mark (struct pwayl_display_info *dpyinfo);
extern void pwayl_selection_teardown (struct pwayl_display_info *dpyinfo);
extern void
pwayl_selection_release_seat_devices (struct pwayl_display_info *dpyinfo);
extern void syms_of_pwaylselect (void);
extern bool pwayl_display_info_flush (struct pwayl_display_info *dpyinfo);
extern bool
pwayl_display_info_flush_with_timeout (struct pwayl_display_info *dpyinfo,
				       int timeout_ms);

/* pwaylmenu.c */
extern Lisp_Object pwayl_menu_show (struct frame *, int, int, int, Lisp_Object,
				    const char **);
extern Lisp_Object pwayl_popup_dialog (struct frame *, Lisp_Object,
				       Lisp_Object);
extern void syms_of_pwaylmenu (void);

/* pwaylfns.c */
extern void pwayl_default_font_parameter (struct frame *f, Lisp_Object parms);
extern void pwayl_implicitly_set_name (struct frame *f, Lisp_Object arg,
				       Lisp_Object oldval);
extern void pwayl_change_tab_bar_height (struct frame *f, int height);
extern void pwayl_change_tool_bar_height (struct frame *f, int height);
extern bool pwayl_apply_configured_toplevel_size (struct frame *f, bool safe,
						  bool resize_buffer);
/* Return true when the child surface or frame size actually changed.  */
extern bool pwayl_apply_requested_child_size (struct frame *f,
					      int width, int height);
extern bool pwayl_apply_scale_to_current_size (struct frame *f);
extern void syms_of_pwaylfns (void);

/* Defined in pwaylim.c.  */
extern void pwayl_text_input_init (void);
extern void pwayl_text_input_setup (struct pwayl_display_info *);
extern void pwayl_text_input_release (struct pwayl_display_info *);
extern void pwayl_text_input_handle_pending (struct pwayl_display_info *);
extern void pwayl_text_input_focus_out (struct pwayl_display_info *,
					struct frame *, struct frame *);
extern void pwayl_text_input_update_cursor_rectangle (struct frame *);

/* Defined in pwaylterm.c for pwaylim.c.  */
extern void pwayl_enqueue_string (struct frame *, Lisp_Object);
extern void pwayl_enqueue_preedit (struct frame *, Lisp_Object);
extern struct frame *pwayl_effective_focus_frame (struct frame *);
extern bool pwayl_text_input_focus_owned_by (struct pwayl_display_info *,
					     struct frame *, struct frame *);

#endif /* PWAYLTERM_H */
