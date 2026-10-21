;;; pwaylterm-tests.el --- Wayland backend integration tests  -*- lexical-binding: t -*-


;; Copyright (C) 2026 Free Software Foundation, Inc.

;; This file is part of GNU Emacs.

;; GNU Emacs is free software: you can redistribute it and/or modify
;; it under the terms of the GNU General Public License as published by
;; the Free Software Foundation, either version 3 of the License, or
;; (at your option) any later version.

;; GNU Emacs is distributed in the hope that it will be useful,
;; but WITHOUT ANY WARRANTY; without even the implied warranty of
;; MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
;; GNU General Public License for more details.

;; You should have received a copy of the GNU General Public License
;; along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.

;;; Commentary:

;; Integration coverage for the Wayland Skia backend.  These tests are
;; inert unless Emacs is running on a live Wayland frame built with
;; --enable-pwayl-skia-test-hooks; they exercise rendering, presentation,
;; the GPU resource cache, selections, text input and child frames
;; through the wl-*-test-* hook primitives.  Development use only:
;; not intended for upstream.

;;; Code:

(require 'cl-lib)
(require 'ert)

(when (featurep 'pwayl)
  (require 'term/pwayl-win))

(declare-function pwayl--menu-build-rows "term/pwayl-win"
                  (title model))
(declare-function pwayl--menu-bar-neighbor-position "term/pwayl-win"
                  (frame x delta))
(declare-function pwayl--menu-clamp-scroll "term/pwayl-win"
                  (rows visible-rows selected offset))
(declare-function pwayl--menu-display-help "term/pwayl-win"
                  (help previous-help &optional anchor))
(declare-function pwayl--menu-face-colors "term/pwayl-win"
                  (frame))
(declare-function pwayl--menu-fit-size "term/pwayl-win"
                  (parent cols rows))
(declare-function pwayl--menu-frame-parameters "term/pwayl-win"
                  (parent x y cols rows grab))
(declare-function pwayl--menu-position "term/pwayl-win"
                  (parent x y cols rows))
(declare-function pwayl--menu-render "term/pwayl-win"
                  (buffer rows width selected &optional offset visible-rows))
(declare-function pwayl--menu-row-anchor "term/pwayl-win"
                  (menu-frame selected offset visible-rows))
(declare-function pwayl--tip-position-near-rect "term/pwayl-win"
                  (parent cols rows rect))
(declare-function pwayl-mouse-absolute-pixel-position "pwaylfns.c" ())
(declare-function pwayl-skia-gl-enabled-p "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-clear-area "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-context-state "pwaylterm.c"
                  (frame &optional ensure-current))
(declare-function pwayl-skia-test-copy-bits-damage "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-copy-bits-batched "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-copy-bits-gl-error-return "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-copy-bits-horizontal-overlap "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-copy-bits-snapshot-fallback "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-cursor-overlay-appearance-damage
                  "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-present-failure-retries "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-cursor-state "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-draw-glyph-overlap-clip "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-draw-multirect-clip "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-draw-relief-polarity "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-flush-frame "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-force-surface-update "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-glyph-damage-rect "pwaylterm.c"
                  (x y width height left-overhang right-overhang))
(declare-function pwayl-skia-test-gpu-resource-cache-probe "pwaylterm.c"
                  (frame-a frame-b))
(declare-function pwayl-skia-test-gpu-resource-cache-state "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-image-texture-liveness "pwaylterm.c"
                  (spec &optional frame))
(declare-function pwayl-skia-test-image-resource-keys "pwaylterm.c"
                  (frame first-spec second-spec))
(declare-function pwayl-skia-test-key-event "pwaylterm.c"
                  (key &optional held layout frame))
(declare-function pwayl-skia-test-face-at-buffer-position "pwaylterm.c"
                  (position &optional window))
(declare-function pwayl-skia-test-framebuffer-color-counts "pwaylterm.c"
                  (&optional frame rect))
(declare-function pwayl-skia-test-present-buffer-size "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-framebuffer-size "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-input-unwind-preserved-p "pwaylterm.c" ())
(declare-function pwayl-skia-test-event-queue-order "pwaylterm.c" (count))
(declare-function pwayl-skia-test-pixel-at "pwaylterm.c" (frame x y))
(declare-function pwayl-skia-test-presentation-stats "pwaylterm.c"
                  (&optional frame reset))
(declare-function pwayl-skia-test-redisplay-interface-state "pwaylterm.c" ())
(declare-function pwayl-skia-test-render-target-state "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-scroll-state "pwaylterm.c"
                  (smooth-x smooth-y v120-x v120-y source))
(declare-function pwayl-skia-test-set-cursor "pwaylterm.c" (frame kind))
(declare-function pwayl-skia-test-pointer-focus-clear "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-mouse-absolute-position "pwaylfns.c"
                  (&optional frame))
(declare-function pwayl-skia-test-focus-ownership "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-skia-test-visible-bell-active-p "pwaylterm.c"
                  (&optional frame))
(declare-function pwayl-selection-test-state "pwaylselect.c" ())
(declare-function pwayl-selection-test-dnd-frame-clear "pwaylselect.c"
                  (&optional frame))
(declare-function pwayl-selection-test-dnd-local-source "pwaylselect.c"
                  (&optional frame))
(declare-function pwayl-selection-test-dnd-timeouts "pwaylselect.c" ())
(declare-function pwayl-selection-test-write-timeout "pwaylselect.c" ())
(declare-function pwayl-selection-test-media-offer "pwaylselect.c" ())
(declare-function pwayl-selection-test-media-source "pwaylselect.c" ())
(declare-function pwayl-surface-test-state "pwaylterm.c" (&optional frame))
(declare-function pwayl-skia-test-set-toplevel-suspended "pwaylfns.c"
                  (frame suspended))
(declare-function pwayl-text-input-test-commit "pwaylterm.c"
                  (string &optional frame))
(declare-function pwayl-text-input-test-pending-target "pwaylterm.c"
                  (string &optional frame))
(declare-function pwayl-text-input-test-encode-surrounding-text "pwaylterm.c"
                  (string point mark))
(declare-function pwayl-text-input-test-state "pwaylterm.c" (&optional frame))
(declare-function pwayl-text-input-test-cursor-rectangle "pwaylterm.c"
                  (&optional frame))
(declare-function x-export-frames "pwaylfns.c" (&optional frames type))
(declare-function x-open-connection "pwaylfns.c"
                  (display &optional xrm-string must-succeed))
(declare-function x-display-list "pwaylfns.c" ())
(declare-function x-display-pixel-width "pwaylfns.c" (&optional terminal))
(declare-function x-close-connection "pwaylfns.c" (terminal))


(defun pwayl-tests--skip-unless (condition reason)
  "Skip the current ERT test unless CONDITION is non-nil.
REASON describes the missing test prerequisite."
  (unless condition
    (ert-skip reason)))

(defun pwayl-tests--top-level-frame-p (frame)
  "Return non-nil if FRAME is an ordinary top-level Wayland frame."
  (and (frame-live-p frame)
       (eq (window-system frame) 'pwayl)
       (not (frame-parent frame))
       (not (frame-parameter frame 'tooltip))))

(defun pwayl-tests--live-frame (&rest functions)
  "Return a live Wayland Skia test frame, or skip.
FUNCTIONS are additional PWAYL_SKIA_TEST_HOOKS primitives required by
the caller."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (pwayl-tests--skip-unless (display-graphic-p)
                              "This test needs a graphical display")
  (pwayl-tests--skip-unless (eq (window-system) 'pwayl)
                              "This test needs a Wayland frame")
  (dolist (function (cons 'pwayl-skia-gl-enabled-p functions))
    (pwayl-tests--skip-unless
     (fboundp function)
     (format "%S is not available; rebuild with PWAYL_SKIA_TEST_HOOKS"
             function)))
  ;; A tooltip lingering from an earlier test (or its hide timer) must
  ;; not become the test frame or perturb pixel readback.
  (when (fboundp 'x-hide-tip)
    (x-hide-tip))
  (redisplay t)
  (let ((frame (selected-frame)))
    ;; Never test against tooltip or child frames; if one is selected,
    ;; fall back to an ordinary top-level frame.
    (unless (pwayl-tests--top-level-frame-p frame)
      (setq frame (seq-find #'pwayl-tests--top-level-frame-p
                            (frame-list))))
    (pwayl-tests--skip-unless
     (and frame (frame-live-p frame))
     "No suitable top-level Wayland frame is available")
    (pwayl-tests--skip-unless
     (pwayl-skia-gl-enabled-p frame)
     "The selected Wayland frame has no live Skia GL surface")
    frame))

(defun pwayl-tests--pump-frame (frame)
  "Force FRAME through redisplay and presentation."
  ;; Dispatch configure events before drawing a newly mapped surface.
  (when (fboundp 'pwayl-skia-test-presentation-stats)
    (pwayl-skia-test-presentation-stats frame))
  (force-window-update frame)
  (redraw-frame frame)
  (redisplay t)
  (sit-for 0.05)
  (when (fboundp 'pwayl-skia-test-flush-frame)
    (pwayl-skia-test-flush-frame frame)))

(defun pwayl-tests--rect-p (rect)
  "Return non-nil if RECT has the test-hook rectangle shape."
  (and (proper-list-p rect)
       (= (length rect) 4)
       (catch 'bad
         (dolist (value rect t)
           (unless (and (integerp value) (>= value 0))
             (throw 'bad nil))))
       (> (nth 2 rect) 0)
       (> (nth 3 rect) 0)))

(defun pwayl-tests--framebuffer-size-p (size)
  "Return non-nil if SIZE has the test-hook framebuffer shape."
  (and (proper-list-p size)
       (= (length size) 7)
       (catch 'bad
         (dolist (value (butlast size) t)
           (unless (and (integerp value) (> value 0))
             (throw 'bad nil))))
       (numberp (nth 6 size))
       (> (nth 6 size) 0)))

(defun pwayl-tests--color-counts-p (counts)
  "Return non-nil if COUNTS has the framebuffer color-counts shape."
  (and (proper-list-p counts)
       (= (length counts) 6)
       (catch 'bad
         (dolist (value (butlast counts) t)
           (unless (and (integerp value) (>= value 0))
             (throw 'bad nil))))
       (or (null (nth 5 counts))
           (and (proper-list-p (nth 5 counts))
                (= (length (nth 5 counts)) 4)
                (catch 'bad
                  (dolist (value (nth 5 counts) t)
                    (unless (and (integerp value) (>= value 0))
                      (throw 'bad nil))))))))

(defun pwayl-tests--color-counts (frame rect)
  "Return checked color-count diagnostics for FRAME and RECT."
  (let ((counts (pwayl-skia-test-framebuffer-color-counts frame rect)))
    (should (pwayl-tests--color-counts-p counts))
    counts))

(defun pwayl-tests--has-red-p (frame rect)
  "Return non-nil if RECT contains red pixels in FRAME."
  (> (nth 2 (pwayl-tests--color-counts frame rect)) 0))

(defun pwayl-tests--has-green-p (frame rect)
  "Return non-nil if RECT contains green pixels in FRAME."
  (> (nth 3 (pwayl-tests--color-counts frame rect)) 0))

(defun pwayl-tests--has-translucent-green-p (frame rect)
  "Return non-nil if RECT contains translucent green pixels in FRAME."
  (> (nth 4 (pwayl-tests--color-counts frame rect)) 0))

(defun pwayl-tests--rgb24 (pixel)
  "Return PIXEL masked to an unsigned 24-bit RGB value."
  (logand pixel #xffffff))

(defun pwayl-tests--plist-shape (plist keys)
  "Assert that PLIST has even length and contains KEYS."
  (should (proper-list-p plist))
  (should (zerop (% (length plist) 2)))
  (dolist (key keys)
    (should (plist-member plist key))))

(defun pwayl-tests--plist-values (plist keys)
  "Return PLIST values for KEYS."
  (mapcar (lambda (key) (plist-get plist key)) keys))

(defun pwayl-tests--alist-shape (alist keys)
  "Assert that ALIST contains KEYS."
  (should (proper-list-p alist))
  (dolist (key keys)
    (should (assq key alist))))


(ert-deftest pwayl-tests/scroll-precision-payload ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-skia-test-scroll-state)
   "pwayl-skia-test-scroll-state needs PWAYL_SKIA_TEST_HOOKS")
  ;; Without coalescing every frame scrolls, by its distance.
  (let ((mwheel-coalesce-scroll-events nil))
    (let* ((finger (pwayl-skia-test-scroll-state 4.5 -7.25 0 0 'finger))
           (finger-arg (plist-get finger :arg)))
      (should (plist-get finger :precise))
      (should (= (plist-get finger :horizontal-delta) 1))
      (should (= (plist-get finger :vertical-delta) -1))
      (should (equal (car finger-arg) nil))
      (should (= (cadr finger-arg) -11.25))
      (should (= (caddr finger-arg) 18.125)))
    (let ((unknown-source (pwayl-skia-test-scroll-state -2.0 3.0 0 0 nil)))
      (should (plist-get unknown-source :precise))
      (should (equal (plist-get unknown-source :arg) '(nil 5.0 -7.5))))
    ;; A high-resolution wheel that turned a quarter of a step scrolls a
    ;; quarter of the 40 pixels of a step.
    (let ((wheel (pwayl-skia-test-scroll-state 0.0 3.75 0 30 'wheel)))
      (should (= (plist-get wheel :vertical-delta) 1))
      (should (= (caddr (plist-get wheel :arg)) -10.0))))
  ;; With coalescing only whole wheel steps and whole lines scroll.
  (let ((mwheel-coalesce-scroll-events t))
    (let* ((wheel (pwayl-skia-test-scroll-state 8.0 9.0 -240 360 'wheel))
           (wheel-arg (plist-get wheel :arg)))
      (should-not (plist-get wheel :precise))
      (should (= (plist-get wheel :horizontal-delta) -2))
      (should (= (plist-get wheel :vertical-delta) 3))
      (should (= (car wheel-arg) 3))
      (should (= (cadr wheel-arg) 80.0))
      (should (= (caddr wheel-arg) -120.0)))
    (should (= (plist-get (pwayl-skia-test-scroll-state 0.0 3.75 0 30 'wheel)
                          :vertical-delta)
               0))
    ;; A line is 20 pixels here, and a distance counts 2.5 times.
    (should (= (plist-get (pwayl-skia-test-scroll-state 0.0 4.0 0 0 'finger)
                          :vertical-delta)
               0))
    (let ((finger (pwayl-skia-test-scroll-state 0.0 -10.0 0 0 'finger)))
      (should (= (plist-get finger :vertical-delta) -1))
      (should (equal (plist-get finger :arg) '(1 -0.0 20.0)))))
  ;; A wheel never scrolls by its distance: to a client of an older
  ;; wl_pointer a high-resolution wheel reports the parts of a step it
  ;; turned, also back when it settles, as distances without steps.
  (dolist (coalesce '(nil t))
    (dolist (distance '(1.875 -0.6))
      (let ((mwheel-coalesce-scroll-events coalesce))
        (should (= (plist-get (pwayl-skia-test-scroll-state
                               0.0 distance 0 0 'wheel)
                              :vertical-delta)
                   0))))))

(ert-deftest pwayl-tests/event-queue-order ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-skia-test-event-queue-order)
   "pwayl-skia-test-event-queue-order is not available")
  (should (equal (pwayl-skia-test-event-queue-order 64)
                 (number-sequence 0 127))))


(defconst pwayl-tests--xpm-image
  "/* XPM */
static char *pwayl_tests_xpm[] = {
\"16 16 2 1\",
\"r c #ff0000\",
\"g c #00ff00\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"rrrrrrrrgggggggg\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\",
\"ggggggggrrrrrrrr\"
};")

(defun pwayl-tests--solid-xpm-image (color)
  "Return a 16x16 solid XPM image using COLOR."
  (mapconcat
   #'identity
   `("/* XPM */"
     "static char *pwayl_tests_solid_xpm[] = {"
     "\"16 16 1 1\","
     ,(format "\". c %s\"," color)
     ,@(make-list 15 "\"................\",")
     "\"................\""
     "};")
   "\n"))

(defun pwayl-tests--transparent-xpm-image ()
  "Return a 16x16 XPM image with red and transparent halves."
  (mapconcat
   #'identity
   `("/* XPM */"
     "static char *pwayl_tests_transparent_xpm[] = {"
     "\"16 16 2 1\","
     "\"r c #ff0000\","
     "\". c None\","
     ,@(make-list 15 "\"rrrrrrrr........\",")
     "\"rrrrrrrr........\""
     "};")
   "\n"))

(defun pwayl-tests--dark-pixel-p (pixel)
  "Return non-nil if PIXEL is an opaque black-ish RGBA tuple."
  (and (proper-list-p pixel)
       (= (length pixel) 4)
       (< (nth 0 pixel) 32)
       (< (nth 1 pixel) 32)
       (< (nth 2 pixel) 32)
       (> (nth 3 pixel) 200)))

(defconst pwayl-tests--png-signature
  (unibyte-string #x89 ?P ?N ?G #x0d #x0a #x1a #x0a)
  "PNG file signature.")

(defconst pwayl-tests--pdf-signature "%PDF-"
  "PDF file signature.")

(defun pwayl-tests--export-frame (frame type)
  "Return FRAME exported as TYPE after basic shape checks."
  (let ((data (x-export-frames frame type)))
    (should (stringp data))
    (should-not (multibyte-string-p data))
    (should (> (length data) 32))
    data))

(ert-deftest pwayl-tests/skia-context-and-framebuffer ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-context-state
                'pwayl-skia-test-flush-frame
                'pwayl-skia-test-force-surface-update
                'pwayl-skia-test-framebuffer-size
                'pwayl-skia-test-input-unwind-preserved-p
                'pwayl-skia-test-presentation-stats
                'pwayl-skia-test-redisplay-interface-state
                'pwayl-skia-test-render-target-state
                'pwayl-surface-test-state)))
    (let ((size (pwayl-skia-test-framebuffer-size frame))
          (target (pwayl-skia-test-render-target-state frame)))
      (should (pwayl-tests--framebuffer-size-p size))
      (pwayl-tests--plist-shape
       target
       '(:width :height :scale :has-alpha :monitor-known :pwayl-subpixel
         :pwayl-transform :pixel-geometry :pixel-geometry-known
         :lcd-text-safe))
      (should (= (plist-get target :width) (nth 0 size)))
      (should (= (plist-get target :height) (nth 1 size)))
      (should (= (plist-get target :scale) (nth 6 size)))
      (should (integerp (plist-get target :pwayl-subpixel)))
      (should (integerp (plist-get target :pwayl-transform)))
      (should (memq (plist-get target :pixel-geometry)
                    '(unknown rgb-horizontal bgr-horizontal
                      rgb-vertical bgr-vertical)))
      (when (plist-get target :lcd-text-safe)
        (should (plist-get target :pixel-geometry-known))
        (should-not (plist-get target :has-alpha))))
    (let ((state (pwayl-skia-test-context-state frame t)))
      (should (proper-list-p state))
      (should (= (length state) 9))
      (should (nth 0 state))
      (should (nth 1 state))
      (should (nth 2 state))
      (should (nth 3 state))
      (should (integerp (nth 4 state)))
      (should (integerp (nth 5 state)))
      (should (nth 6 state))
      (should (nth 7 state)))
    (should (pwayl-skia-test-input-unwind-preserved-p))
    (let ((rif (pwayl-skia-test-redisplay-interface-state)))
      (pwayl-tests--plist-shape
       rif
       '(:draw-fringe-bitmap :define-fringe-bitmap
         :destroy-fringe-bitmap :compute-glyph-string-overhangs))
      (should (plist-get rif :draw-fringe-bitmap))
      (should (plist-get rif :compute-glyph-string-overhangs))
      (should (plist-get rif :define-fringe-bitmap))
      (should (plist-get rif :destroy-fringe-bitmap)))
    (pwayl-skia-test-presentation-stats frame t)
    (should (pwayl-skia-test-force-surface-update frame))
    (let ((surface (pwayl-surface-test-state frame)))
      (should (= (plist-get surface :damage-history-count) 0))
      (should (plist-get surface :render-dirty)))
    (should (pwayl-skia-test-flush-frame frame))
    (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
      (pwayl-tests--alist-shape
       stats
       '(queue-area-count draw-count present-count present-last-rect
         frame-callback-done-count feedback-supported)))))

(ert-deftest pwayl-tests/skia-display-gpu-resource-cache ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-gpu-resource-cache-probe
                 'pwayl-skia-test-gpu-resource-cache-state))
        child)
    (let ((state (pwayl-skia-test-gpu-resource-cache-state parent)))
      (pwayl-tests--plist-shape
       state
       '(:enabled :surfaceless :egl-context :skia-context :bytes
         :max-bytes :count :test-textures :image-textures :lru-ok))
      (should (plist-get state :lru-ok))
      (pwayl-tests--skip-unless
       (plist-get state :enabled)
       "Display GPU resource cache is not available"))
    (let ((state (pwayl-skia-test-gpu-resource-cache-state parent)))
      (should (plist-get state :skia-context)))
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 12)
                   (height . 4)
                   (left . 10)
                   (top . 10)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (pwayl-tests--pump-frame parent)
          (pwayl-tests--pump-frame child)
          (let ((probe (pwayl-skia-test-gpu-resource-cache-probe
                        parent child)))
            (pwayl-tests--plist-shape
             probe
             '(:enabled :surfaceless :inserted :visible-in-a
               :visible-in-b :texture :bytes :count :lru-ok))
            (should (plist-get probe :enabled))
            (should (plist-get probe :surfaceless))
            (should (plist-get probe :inserted))
            (should (plist-get probe :visible-in-a))
            (should (plist-get probe :visible-in-b))
            (should (plist-get probe :lru-ok))
            (should (> (plist-get probe :bytes) 0))
            (should (> (plist-get probe :count) 0))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/skia-image-resource-keys-are-not-reused ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-image-resource-keys)))
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (let ((red-image (create-image (pwayl-tests--solid-xpm-image "#ff0000")
                                   'xpm t :ascent 'center))
          (black-image (create-image (pwayl-tests--solid-xpm-image "#000000")
                                     'xpm t :ascent 'center)))
      (unwind-protect
          (let ((keys (pwayl-skia-test-image-resource-keys
                       frame red-image black-image)))
            (pwayl-tests--plist-shape
             keys
             '(:first-id :second-id :first-key :second-key
               :id-reused :keys-distinct))
            (should (plist-get keys :id-reused))
            (should (plist-get keys :keys-distinct)))
        (clear-image-cache frame)))))

(ert-deftest pwayl-tests/skia-cursor-overlay-appearance-damage ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-cursor-overlay-appearance-damage)))
    (pcase-let ((`(,damaged ,first-presented ,second-presented
                   ,draw-count ,present-count)
                 (pwayl-skia-test-cursor-overlay-appearance-damage frame)))
      (should damaged)
      (should first-presented)
      (should second-presented)
      (should (> draw-count 0))
      (should (> present-count 0)))))

(ert-deftest pwayl-tests/present-failure-keeps-pending ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-present-failure-retries)))
    (pcase-let ((`(,pending-after-failure ,retry-presented
                   ,pending-after-retry ,present-count)
                 (pwayl-skia-test-present-failure-retries frame)))
      (should pending-after-failure)
      (should retry-presented)
      (should-not pending-after-retry)
      (should (> present-count 0)))))

(ert-deftest pwayl-tests/skia-glyph-overhang-damage-geometry ()
  (pwayl-tests--live-frame 'pwayl-skia-test-glyph-damage-rect)
  (should (equal (pwayl-skia-test-glyph-damage-rect 10 20 30 12 4 7)
                 '(6 20 41 12)))
  (should (equal (pwayl-skia-test-glyph-damage-rect 10 20 30 12 -4 -7)
                 '(10 20 30 12))))

(ert-deftest pwayl-tests/skia-clear-area-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-clear-area
                 'pwayl-skia-test-framebuffer-color-counts))
         (rects (pwayl-skia-test-clear-area frame)))
    (should (proper-list-p rects))
    (should (= (length rects) 3))
    (dolist (rect rects)
      (should (pwayl-tests--rect-p rect)))
    (let ((left-counts (pwayl-tests--color-counts frame (nth 0 rects)))
          (middle-counts (pwayl-tests--color-counts frame (nth 1 rects)))
          (right-counts (pwayl-tests--color-counts frame (nth 2 rects))))
      (should (> (nth 2 left-counts) 0))
      (should (> (nth 2 right-counts) 0))
      (should (< (nth 2 middle-counts) (nth 2 left-counts))))))

(ert-deftest pwayl-tests/skia-copy-bits-and-damage ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-copy-bits-batched
                'pwayl-skia-test-copy-bits-damage
                'pwayl-skia-test-copy-bits-gl-error-return
                'pwayl-skia-test-copy-bits-horizontal-overlap
                'pwayl-skia-test-copy-bits-snapshot-fallback
                'pwayl-skia-test-framebuffer-color-counts
                'pwayl-skia-test-presentation-stats)))
    (should (pwayl-skia-test-copy-bits-gl-error-return frame))
    (pwayl-skia-test-presentation-stats frame t)
    (let ((dst-rect (pwayl-skia-test-copy-bits-snapshot-fallback frame)))
      (should (pwayl-tests--rect-p dst-rect))
      (should (pwayl-tests--has-red-p frame dst-rect))
      (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
        (should (= 0 (alist-get 'copy-gl-count stats)))
        (should (= 1 (alist-get 'copy-fallback-count stats)))
        (should (= 0 (alist-get 'copy-failure-count stats)))))
    (pwayl-skia-test-presentation-stats frame t)
    (let ((rects (pwayl-skia-test-copy-bits-horizontal-overlap frame)))
      (should (proper-list-p rects))
      (should (= (length rects) 2))
      (dolist (rect rects)
        (should (pwayl-tests--rect-p rect)))
      (should (pwayl-tests--has-red-p frame (nth 0 rects)))
      (should (pwayl-tests--has-green-p frame (nth 1 rects)))
      (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
        (should (= 1 (alist-get 'copy-gl-count stats)))
        (should (= 0 (alist-get 'copy-fallback-count stats)))
        (should (= 0 (alist-get 'copy-failure-count stats)))))
    (pcase-let ((`(,dst-rect ,damage-rect ,valid-damage ,full-damage)
                 (pwayl-skia-test-copy-bits-damage frame)))
      (should (pwayl-tests--rect-p dst-rect))
      (should valid-damage)
      (should (or full-damage
                  (pwayl-tests--rect-p damage-rect))))
    (pwayl-skia-test-presentation-stats frame t)
    (let ((rects (pwayl-skia-test-copy-bits-batched frame)))
      (should (proper-list-p rects))
      (should (= (length rects) 2))
      (dolist (rect rects)
        (should (pwayl-tests--rect-p rect))
        (should (pwayl-tests--has-red-p frame rect)))
      (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
        (should (= 2 (alist-get 'copy-gl-count stats)))
        (should (= 1 (alist-get 'copy-prepare-count stats)))
        (should (= 0 (alist-get 'copy-fallback-count stats)))
        (should (= 0 (alist-get 'copy-failure-count stats)))))))

(ert-deftest pwayl-tests/skia-scroll-run-uses-gpu-copy ()
  "Scroll runs take the GPU copy path with no fallbacks or failures."
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-presentation-stats))
         ;; Not `frame-root-window': if suite residue left FRAME split,
         ;; the root is an internal (non-live) window.
         (window (get-largest-window frame t))
         (previous-buffer (and window (window-buffer window)))
         (buffer (generate-new-buffer " *pwayl-tests-scroll-copy*")))
    (pwayl-tests--skip-unless (window-live-p window)
                                "No live window on the test frame")
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (setq truncate-lines t)
            (dotimes (i 3000)
              (insert (format "%04d %s\n" i (make-string 160 ?x)))))
          (set-window-buffer window buffer)
          (with-selected-window window
            (goto-char (point-min))
            (pwayl-tests--pump-frame frame)
            (pwayl-skia-test-presentation-stats frame t)
            (let ((gl-count 0)
                  (step 0))
              (while (and (< step 8) (zerop gl-count))
                (setq step (1+ step))
                (scroll-up-command step)
                (redisplay t)
                (sit-for 0.1)
                (pwayl-skia-test-flush-frame frame)
                (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
                  (should (= 0 (alist-get 'copy-fallback-count stats)))
                  (should (= 0 (alist-get 'copy-failure-count stats)))
                  (setq gl-count (alist-get 'copy-gl-count stats))))
              (let ((stats (pwayl-skia-test-presentation-stats frame nil)))
                (should (> (alist-get 'copy-gl-count stats) 0))
                (should (= 0 (alist-get 'copy-fallback-count stats)))
                (should (= 0 (alist-get 'copy-failure-count stats)))
                (should (> (alist-get 'present-count stats) 0))))))
      (when (and (window-live-p window) (buffer-live-p previous-buffer))
        (set-window-buffer window previous-buffer))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/skia-clipping-and-relief ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-draw-glyph-overlap-clip
                'pwayl-skia-test-draw-multirect-clip
                'pwayl-skia-test-draw-relief-polarity
                'pwayl-skia-test-framebuffer-color-counts)))
    (dolist (hook '(pwayl-skia-test-draw-multirect-clip
                    pwayl-skia-test-draw-glyph-overlap-clip))
      (let ((rects (funcall hook frame)))
        (should (proper-list-p rects))
        (should (= (length rects) 3))
        (dolist (rect rects)
          (should (pwayl-tests--rect-p rect)))
        (let ((first-red (nth 2 (pwayl-tests--color-counts frame
                                                             (nth 0 rects))))
              (gap-red (nth 2 (pwayl-tests--color-counts frame
                                                           (nth 1 rects))))
              (last-red (nth 2 (pwayl-tests--color-counts frame
                                                            (nth 2 rects)))))
          (should (> first-red 0))
          (should (> last-red 0))
          (should (< gap-red first-red)))))
    (let ((rects (pwayl-skia-test-draw-relief-polarity frame)))
      (should (proper-list-p rects))
      (should (= (length rects) 4))
      (dolist (rect rects)
        (should (pwayl-tests--rect-p rect)))
      (should (pwayl-tests--has-red-p frame (nth 0 rects)))
      (should (pwayl-tests--has-green-p frame (nth 1 rects)))
      (should (pwayl-tests--has-green-p frame (nth 2 rects)))
      (should (pwayl-tests--has-red-p frame (nth 3 rects))))))

(ert-deftest pwayl-tests/elisp-solid-fill-uniformity ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-framebuffer-size))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-solid-fill*")))
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (erase-buffer))
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (set-face-attribute 'default frame
                              :background "#00ff00"
                              :foreground "#ff0000")
          (pwayl-tests--pump-frame frame)
          (let* ((body (window-body-pixel-edges window))
                 (rect (list (+ (nth 0 body)
                                (/ (- (nth 2 body) (nth 0 body)) 8))
                             (+ (nth 1 body)
                                (/ (- (nth 3 body) (nth 1 body)) 8))
                             (/ (- (nth 2 body) (nth 0 body)) 2)
                             (/ (- (nth 3 body) (nth 1 body)) 2)))
                 (counts (pwayl-tests--color-counts frame rect))
                 (device-width (nth 2 rect))
                 (device-height (nth 3 rect))
                 (green-ratio (/ (float (nth 3 counts))
                                 (* device-width device-height))))
            (should (pwayl-tests--rect-p rect))
            (should (>= green-ratio 0.98))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-frame-export ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-cursor-state
                 'x-export-frames))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (blink-cursor-was-on (bound-and-true-p blink-cursor-mode))
         (buffer (generate-new-buffer " *pwayl-tests-export*")))
    (unwind-protect
        (progn
          ;; blink-cursor-mode's timer fires during the `sit-for'
          ;; pumps whenever the compositor focuses this frame; a
          ;; blink transition would make the cursor-state reads
          ;; below land in the cursor-off phase or disagree with
          ;; each other.  Disabling the mode also re-shows the
          ;; cursor (`blink-cursor-suspend' runs `blink-cursor-end').
          (blink-cursor-mode -1)
          (with-current-buffer buffer
            (setq cursor-type 'bar
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (dotimes (_ 20)
              (insert (propertize (make-string 24 ?P)
                                  'face '(:foreground "#ff0000"))
                      (propertize (make-string 24 ?S)
                                  'face '(:foreground "#00ff00"))
                      "\n")))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#ffffff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let* ((overlay-keys '(:overlay-visible :overlay-kind
                                 :overlay-color :overlay-rect
                                 :overlay-clip :overlay-cursor-width
                                 :overlay-presented-visible
                                 :overlay-presented-kind
                                 :overlay-presented-color
                                 :overlay-presented-rect
                                 :overlay-presented-clip))
                 (before (pwayl-skia-test-cursor-state frame))
                 (png (pwayl-tests--export-frame frame 'png))
                 (pdf (pwayl-tests--export-frame frame 'pdf))
                 (default-pdf (pwayl-tests--export-frame frame nil))
                 (svg (pwayl-tests--export-frame frame 'svg))
                 (after (pwayl-skia-test-cursor-state frame)))
            (should (plist-get before :overlay-visible))
            (should (equal (pwayl-tests--plist-values before overlay-keys)
                           (pwayl-tests--plist-values after overlay-keys)))
            (should (equal (substring png 0
                                      (length pwayl-tests--png-signature))
                           pwayl-tests--png-signature))
            (should (equal (substring pdf 0
                                      (length pwayl-tests--pdf-signature))
                           pwayl-tests--pdf-signature))
            (should (equal (substring default-pdf 0
                                      (length pwayl-tests--pdf-signature))
                           pwayl-tests--pdf-signature))
            (should (string-match-p "<svg" svg))
            (should-error (x-export-frames
                           frame 'pwayl-tests--invalid-export-format)
                          :type 'error)))
      (when blink-cursor-was-on
        (blink-cursor-mode 1))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-image-glyph-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-image*")))
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (insert-image
             (create-image pwayl-tests--xpm-image 'xpm t
                           :ascent 'center))
            (insert "\n"))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let* ((body (window-body-pixel-edges window))
                 (rect (list (nth 0 body) (nth 1 body) 16 16)))
            (should (pwayl-tests--rect-p rect))
            (should (pwayl-tests--has-red-p frame rect))
            (should (pwayl-tests--has-green-p frame rect))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

;; Canvas images.  The canvases are 32x32 so that half-size ones still
;; span the 16 pixel wide strip of the first line the tests read back.

(defun pwayl-tests--canvas-refresh (frame canvas argb)
  "Fill CANVAS with ARGB and refresh it on FRAME without a full redraw."
  (fillarray (plist-get (cdr canvas) :data) argb)
  (canvas-refresh canvas t)
  (redisplay)
  (pwayl-skia-test-flush-frame frame))

(defmacro pwayl-tests--with-canvas (spec props &rest body)
  "Run BODY with a red canvas image with PROPS shown in the test frame.
SPEC is (FRAME CANVAS RECT): BODY runs with the frame, the image and a
16 pixel wide rectangle of the first line, which the image spans, bound
to these variables."
  (declare (indent 2))
  (let ((frame (nth 0 spec)) (canvas (nth 1 spec)) (rect (nth 2 spec)))
    `(let* ((,frame (pwayl-tests--live-frame
                     'pwayl-skia-test-flush-frame
                     'pwayl-skia-test-framebuffer-color-counts
                     'pwayl-skia-test-gpu-resource-cache-state
                     'pwayl-skia-test-pixel-at))
            (window (frame-selected-window ,frame))
            (old-buffer (window-buffer window))
            (old-start (window-start window))
            (buffer (generate-new-buffer " *pwayl-tests-canvas*"))
            (,canvas (apply #'create-image
                            (make-vector (* 32 32) #xFFFF0000)
                            'canvas t :data-width 32 :data-height 32
                            ,props)))
       (unwind-protect
           (progn
             (with-current-buffer buffer
               (setq cursor-type nil
                     truncate-lines t
                     mode-line-format nil
                     header-line-format nil)
               (insert (propertize "#" 'display ,canvas) "\n"))
             (set-window-buffer window buffer)
             (set-window-start window (point-min))
             (pwayl-tests--pump-frame ,frame)
             (let* ((edges (window-body-pixel-edges window))
                    (,rect (list (nth 0 edges) (nth 1 edges) 16
                                 (frame-char-height ,frame))))
               (should (pwayl-tests--has-red-p ,frame ,rect))
               (should-not (pwayl-tests--has-green-p ,frame ,rect))
               ,@body))
         (when (window-live-p window)
           (set-window-buffer window old-buffer)
           (set-window-start window old-start)
           (pwayl-tests--pump-frame ,frame))
         (when (buffer-live-p buffer)
           (kill-buffer buffer))))))

(defun pwayl-tests--canvas-shows-green (frame canvas rect)
  "Refresh CANVAS with green pixels and check RECT of FRAME shows them."
  (pwayl-tests--canvas-refresh frame canvas #xFF00FF00)
  (should (pwayl-tests--has-green-p frame rect))
  (should-not (pwayl-tests--has-red-p frame rect)))

(ert-deftest pwayl-tests/canvas-image-refresh-readback ()
  (pwayl-tests--with-canvas (frame canvas rect) nil
    (pwayl-tests--canvas-shows-green frame canvas rect)))

(ert-deftest pwayl-tests/canvas-image-scaled-refresh-readback ()
  (dolist (scale '(0.5 2))
    (pwayl-tests--with-canvas (frame canvas rect) (list :scale scale)
      (pwayl-tests--canvas-shows-green frame canvas rect))))

(ert-deftest pwayl-tests/canvas-image-refresh-adds-no-texture ()
  (pwayl-tests--with-canvas (frame canvas rect) nil
    (let ((before (pwayl-skia-test-gpu-resource-cache-state frame)))
      (pwayl-tests--skip-unless (plist-get before :enabled)
                                "Display GPU resource cache is not available")
      (should (> (plist-get before :image-textures) 0))
      (dotimes (i 20)
        (pwayl-tests--canvas-refresh frame canvas
                                     (if (evenp i) #xFF00FF00 #xFFFF0000)))
      (should (pwayl-tests--has-red-p frame rect))
      (let ((after (pwayl-skia-test-gpu-resource-cache-state frame)))
        (dolist (key '(:count :bytes :image-textures))
          (should (equal (plist-get before key)
                         (plist-get after key))))))))

(ert-deftest pwayl-tests/canvas-image-alpha-ignored ()
  ;; The alpha values of a canvas are not part of the image, so they
  ;; must not make a translucent frame show through, whether the image
  ;; is drawn from a texture or, when rotated, from its pixels.
  (dolist (props '(nil (:rotation 90)))
    (pwayl-tests--with-canvas (frame canvas rect) props
      (let ((old (frame-parameter frame 'alpha-background)))
        (unwind-protect
            (progn
              (set-frame-parameter frame 'alpha-background 50)
              (pwayl-tests--pump-frame frame)
              (dolist (argb '(#x00204060 #x80204060 #xFF204060))
                (pwayl-tests--canvas-refresh frame canvas argb)
                (should (equal (pwayl-skia-test-pixel-at
                                frame
                                (+ (nth 0 rect) 8) (+ (nth 1 rect) 8))
                               '(#x20 #x40 #x60 255)))))
          (set-frame-parameter frame 'alpha-background old))))))

(ert-deftest pwayl-tests/canvas-image-resize-readback ()
  (pwayl-tests--with-canvas (frame canvas rect) '(:scale 1)
    (let ((beyond (cons (+ (nth 0 rect) 32) (cdr rect))))
      (should-not (pwayl-tests--has-red-p frame beyond))
      (plist-put (cdr canvas) :data-width 64)
      (plist-put (cdr canvas) :data (make-vector (* 64 32) #xFFFF0000))
      (pwayl-tests--canvas-shows-green frame canvas rect)
      (should (pwayl-tests--has-green-p frame beyond)))
    (pwayl-tests--canvas-refresh frame canvas #xFFFF0000)
    (should (pwayl-tests--has-red-p frame rect))
    (should-not (pwayl-tests--has-green-p frame rect))))

(ert-deftest pwayl-tests/skia-image-gpu-resource-cache ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-gpu-resource-cache-state))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-image-cache*"))
         image-pos)
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
      (pwayl-tests--skip-unless
       (plist-get state :enabled)
       "Display GPU resource cache is not available"))
    (unwind-protect
        (progn
          (clear-image-cache frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (= (plist-get state :image-textures) 0)))
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (setq image-pos (point))
            (insert-image
             (create-image pwayl-tests--xpm-image 'xpm t
                           :ascent 'center :scale 1))
            (insert "\n"))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (> (plist-get state :image-textures) 0)))
          (let ((pos (pos-visible-in-window-p image-pos window t)))
            (should (proper-list-p pos))
            (let* ((body (window-body-pixel-edges window))
                   (rect (list (+ (nth 0 body) (nth 0 pos))
                               (+ (nth 1 body) (nth 1 pos))
                               16 16)))
              (should (pwayl-tests--rect-p rect))
              (should (pwayl-tests--has-red-p frame rect))))
          (clear-image-cache frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (= (plist-get state :image-textures) 0))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (clear-image-cache frame)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/default-fringe-width-follows-scale ()
  "A frame created without fringe parameters gets 8 px per unit of scale."
  (let* ((frame (pwayl-tests--live-frame 'pwayl-skia-test-framebuffer-size))
         (scale (nth 6 (pwayl-skia-test-framebuffer-size frame)))
         (expected (round (* 8 scale))))
    (should (= (frame-parameter frame 'left-fringe) expected))
    (should (= (frame-parameter frame 'right-fringe) expected))))

(ert-deftest pwayl-tests/skia-image-texture-deleted-after-eviction ()
  "An evicted image texture must not survive its eviction."
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-flush-frame
                'pwayl-skia-test-gpu-resource-cache-state
                'pwayl-skia-test-image-texture-liveness)))
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
      (pwayl-tests--skip-unless
       (plist-get state :enabled)
       "Display GPU resource cache is not available"))
    (pwayl-tests--pump-frame frame)
    (let ((result (pwayl-skia-test-image-texture-liveness
                   (create-image (pwayl-tests--solid-xpm-image "#ff0000")
                                 'xpm t)
                   frame)))
      (pwayl-tests--skip-unless result "Image texture could not be uploaded")
      (pwayl-tests--plist-shape
       result '(:texture :gpu-image :evicted :alive :control))
      (should (> (plist-get result :texture) 0))
      (should (plist-get result :gpu-image))
      (should (plist-get result :evicted))
      (should-not (plist-get result :control))
      (should-not (plist-get result :alive)))))

(ert-deftest pwayl-tests/skia-transparent-image-gpu-resource-cache ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-gpu-resource-cache-state
                 'pwayl-skia-test-pixel-at))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer
                  " *pwayl-tests-transparent-image-cache*"))
         image-pos)
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
      (pwayl-tests--skip-unless
       (plist-get state :enabled)
       "Display GPU resource cache is not available"))
    (unwind-protect
        (progn
          (clear-image-cache frame)
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (setq image-pos (point))
            (insert-image
             (create-image (pwayl-tests--transparent-xpm-image)
                           'xpm t :ascent 'center :scale 1))
            (insert "\n"))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (> (plist-get state :image-textures) 0)))
          (let ((pos (pos-visible-in-window-p image-pos window t)))
            (should (proper-list-p pos))
            (let* ((body (window-body-pixel-edges window))
                   (x (+ (nth 0 body) (nth 0 pos)))
                   (y (+ (nth 1 body) (nth 1 pos))))
              (should (pwayl-tests--has-red-p
                       frame (list x y 8 16)))
              (should (pwayl-tests--dark-pixel-p
                       (pwayl-skia-test-pixel-at frame (+ x 12) (+ y 8)))))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (clear-image-cache frame)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/skia-scaled-image-gpu-resource-cache ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-gpu-resource-cache-state))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-scaled-image-cache*"))
         image-pos)
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
      (pwayl-tests--skip-unless
       (plist-get state :enabled)
       "Display GPU resource cache is not available"))
    (unwind-protect
        (progn
          (clear-image-cache frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (= (plist-get state :image-textures) 0)))
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (setq image-pos (point))
            (insert-image
             (create-image pwayl-tests--xpm-image 'xpm t
                           :ascent 'center :scale 1
                           :width 32 :height 32))
            (insert "\n"))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (> (plist-get state :image-textures) 0)))
          (let ((pos (pos-visible-in-window-p image-pos window t)))
            (should (proper-list-p pos))
            (let* ((body (window-body-pixel-edges window))
                   (rect (list (+ (nth 0 body) (nth 0 pos))
                               (+ (nth 1 body) (nth 1 pos))
                               32 32)))
              (should (pwayl-tests--rect-p rect))
              (should (pwayl-tests--has-red-p frame rect))))
          (clear-image-cache frame)
          (let ((state (pwayl-skia-test-gpu-resource-cache-state frame)))
            (should (= (plist-get state :image-textures) 0))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (clear-image-cache frame)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-image-glyph-replacement-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-pixel-at))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (red-xpm (pwayl-tests--solid-xpm-image "#ff0000"))
         (black-xpm (pwayl-tests--solid-xpm-image "#000000"))
         (buffer (generate-new-buffer " *pwayl-tests-image-replace*")))
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (insert-image (create-image red-xpm 'xpm t :ascent 'center))
            (insert "\n"))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let* ((body (window-body-pixel-edges window))
                 (x (nth 0 body))
                 (y (nth 1 body))
                 (rect (list x y 16 16)))
            (should (pwayl-tests--rect-p rect))
            (should (pwayl-tests--has-red-p frame rect))
            (with-current-buffer buffer
              (let ((inhibit-read-only t))
                (erase-buffer)
                (insert-image
                 (create-image black-xpm 'xpm t :ascent 'center))
                (insert "\n")))
            (pwayl-tests--pump-frame frame)
            (let ((counts (pwayl-tests--color-counts frame rect)))
              (should (= (nth 2 counts) 0))
              (should (= (nth 3 counts) 0)))
            (dolist (point `((,x ,y) (,(+ x 15) ,y)
                             (,x ,(+ y 15)) (,(+ x 8) ,(+ y 8))))
              (should (pwayl-tests--dark-pixel-p
                       (pwayl-skia-test-pixel-at frame
                                              (nth 0 point)
                                              (nth 1 point)))))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-face-decoration-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-face*"))
         (face 'pwayl-tests--decorated-face))
    (unwind-protect
        (progn
          (unless (facep face)
            (make-face face))
          (set-face-attribute
           face frame
           :foreground "#0000ff"
           :background "#00ff00"
           :box '(:line-width 3 :color "#ff0000")
           :underline '(:color "#ff0000" :style line)
           :overline "#ff0000"
           :strike-through "#ff0000")
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (insert (propertize (make-string 24 ?M) 'face face) "\n"))
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let* ((body (window-body-pixel-edges window))
                 (rect (list (nth 0 body) (nth 1 body)
                             (min (- (nth 2 body) (nth 0 body))
                                  (* 24 (frame-char-width frame)))
                             (frame-char-height frame))))
            (should (pwayl-tests--rect-p rect))
            (should (pwayl-tests--has-red-p frame rect))
            (should (pwayl-tests--has-green-p frame rect))))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-stipple-face-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-face-at-buffer-position
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-stipple*"))
         (face 'pwayl-tests--stipple-face)
         (stipple-file (expand-file-name "src/bitmaps/gray3.xbm"
                                          source-directory))
         (stipple-data (list 4 4 (unibyte-string #x01 #x00 #x04 #x00))))
    (pwayl-tests--skip-unless (file-readable-p stipple-file)
                                "The gray3 stipple bitmap is not readable")
    (unwind-protect
        (progn
          (unless (facep face)
            (make-face face))
          (set-face-attribute 'default frame
                              :background "#000000"
                              :foreground "#0000ff")
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (insert (propertize (concat (make-string 47 ?\s) "x")
                                'face face)
                    "\n"))
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (dolist (stipple (list stipple-file stipple-data))
            (set-face-attribute face frame
                                :foreground "#ff0000"
                                :background "#00ff00"
                                :stipple stipple)
            (clear-face-cache)
            (pwayl-tests--pump-frame frame)
            (let* ((body (window-body-pixel-edges window))
                   (rect (list (nth 0 body) (nth 1 body)
                               (min (- (nth 2 body) (nth 0 body))
                                    (* 48 (frame-char-width frame)))
                               (frame-char-height frame)))
                   (face-state
                    (pwayl-skia-test-face-at-buffer-position 1 window))
                   (counts (pwayl-tests--color-counts frame rect)))
              (should (pwayl-tests--rect-p rect))
              (pwayl-tests--plist-shape
               face-state
               '(:face-id :foreground :background :stipple
                 :lface-stipple :stipple-skia-image :stipple-size :end))
              (should (> (plist-get face-state :stipple) 0))
              (should (plist-get face-state :stipple-skia-image))
              (let ((red (nth 2 counts))
                    (green (nth 3 counts)))
                (should (> red 0))
                (should (> green 0))
                (should (> (+ red green) 1000))))))
      (set-face-attribute face frame
                          :foreground 'unspecified
                          :background 'unspecified
                          :stipple nil)
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/elisp-fringe-bitmap-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-fringes (window-fringes window))
         (old-margins (window-margins window))
         (buffer (generate-new-buffer " *pwayl-tests-fringe*"))
         (bitmap 'pwayl-tests--fringe-bitmap)
         (face 'pwayl-tests--fringe-face)
         red-before)
    (unwind-protect
        (progn
          (require 'fringe)
          (unless (facep face)
            (make-face face))
          (set-face-attribute face frame
                              :foreground "#ff0000"
                              :background "#00ff00")
          (define-fringe-bitmap
            bitmap [15 15 15 15 15 15 15 15] 8 8 'center)
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t)
            (insert (propertize
                     "x" 'display `(left-fringe ,bitmap ,face))
                    "\nbody\n"))
          (set-window-buffer window buffer)
          (set-window-fringes window 16 0 nil t)
          (set-window-margins window 0 0)
          (set-window-start window (point-min))
          (pwayl-tests--pump-frame frame)
          (let* ((edges (window-pixel-edges window))
                 (body (window-body-pixel-edges window))
                 (rect (list (nth 0 edges)
                             (nth 1 body)
                             (- (nth 0 body) (nth 0 edges))
                             (min (frame-char-height frame)
                                  (- (nth 3 body) (nth 1 body)))))
                 (half-width (/ (nth 2 rect) 2))
                 (left-rect (list (nth 0 rect)
                                  (nth 1 rect)
                                  half-width
                                  (nth 3 rect)))
                 (right-rect (list (+ (nth 0 rect) half-width)
                                   (nth 1 rect)
                                   (- (nth 2 rect) half-width)
                                   (nth 3 rect)))
                 (counts (pwayl-tests--color-counts frame rect)))
            (should (pwayl-tests--rect-p rect))
            (should (pwayl-tests--rect-p left-rect))
            (should (pwayl-tests--rect-p right-rect))
            (setq red-before (nth 2 counts))
            (should (> red-before 0))
            (should (> (nth 3 counts) 0))
            (should (< (nth 2 (pwayl-tests--color-counts frame left-rect))
                       (nth 2 (pwayl-tests--color-counts frame right-rect))))
            (destroy-fringe-bitmap bitmap)
            (force-window-update window)
            (pwayl-tests--pump-frame frame)
            (should (< (nth 2 (pwayl-tests--color-counts frame rect))
                       red-before))))
      (ignore-errors (destroy-fringe-bitmap bitmap))
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (set-window-fringes window
                            (nth 0 old-fringes)
                            (nth 1 old-fringes)
                            (nth 2 old-fringes)
                            (nth 3 old-fringes))
        (set-window-margins window (car old-margins) (cdr old-margins))
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/border-color-frame-parameter ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-surface-test-state))
         (old-color (frame-parameter frame 'border-color))
         (old-face (face-attribute 'border :background frame))
         (new-color "#00ff00"))
    (unwind-protect
        (progn
          (modify-frame-parameters frame `((border-color . ,new-color)))
          (pwayl-tests--pump-frame frame)
          (should (equal (frame-parameter frame 'border-color)
                         new-color))
          (should (equal (face-attribute 'border :background frame)
                         new-color))
          (should (= (pwayl-tests--rgb24
                      (plist-get (pwayl-surface-test-state frame)
                                 :border-color))
                     #x00ff00))
          (should-error
           (modify-frame-parameters frame '((border-color . 42)))
           :type 'wrong-type-argument))
      (modify-frame-parameters frame `((border-color . ,old-color)))
      (set-face-attribute 'border frame :background old-face)
      (pwayl-tests--pump-frame frame))))

(ert-deftest pwayl-tests/toplevel-title-is-clamped ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-surface-test-state))
         (old-title (frame-parameter frame 'title))
         (prefix (make-string 4082 ?x))
         (title (concat prefix (string #x20ac) "suffix")))
    (unwind-protect
        (progn
          (modify-frame-parameters frame `((title . ,title)))
          (pwayl-tests--pump-frame frame)
          (let ((sent-title (plist-get (pwayl-surface-test-state frame)
                                       :title)))
            (should (stringp sent-title))
            (should (<= (string-bytes sent-title) 4083))
            (should (equal sent-title prefix))))
      (modify-frame-parameters frame `((title . ,old-title)))
      (pwayl-tests--pump-frame frame))))

(ert-deftest pwayl-tests/frames-have-identifiers ()
  (let ((frame (pwayl-tests--live-frame))
        (other (make-frame)))
    (unwind-protect
        (progn
          (should (integerp (frame-id frame)))
          (should (integerp (frame-id other)))
          (should-not (eql (frame-id frame) (frame-id other)))
          (should (eq (frame-by-id (frame-id other)) other)))
      (delete-frame other))))

(defun pwayl-tests--check-blur-region (frame expected)
  "Check that FRAME has a blur region iff EXPECTED.
Skip unless the compositor supports ext-background-effect-v1."
  (let ((state (pwayl-surface-test-state frame)))
    (pwayl-tests--plist-shape
     state '(:background-effect :blur-region :surface-regions-dirty))
    (pwayl-tests--skip-unless (plist-get state :background-effect)
                              "Compositor lacks ext-background-effect-v1")
    (should (eq (plist-get state :blur-region) expected))
    (should-not (plist-get state :surface-regions-dirty))))

(ert-deftest pwayl-tests/blur-background-region ()
  (let* ((frame (pwayl-tests--live-frame 'pwayl-surface-test-state))
         (old-params
          (mapcar (lambda (p) (cons p (frame-parameter frame p)))
                  '(alpha alpha-background blur-background cursor-type))))
    (unwind-protect
        (progn
          (modify-frame-parameters frame '((alpha . nil)
                                           (alpha-background . 50)
                                           (blur-background . nil)
                                           (cursor-type . nil)))
          (pwayl-tests--pump-frame frame)
          ;; Blur-only changes must commit without drawing or swapping.
          (dolist (blur '(t nil t))
            (pwayl-skia-test-presentation-stats frame t)
            (modify-frame-parameters frame `((blur-background . ,blur)))
            (pwayl-tests--check-blur-region frame blur)
            (let ((stats (pwayl-skia-test-presentation-stats frame)))
              (should (zerop (alist-get 'draw-count stats)))
              (should (zerop (alist-get 'present-count stats)))))
          ;; An opaque frame has nothing to blur behind.
          (modify-frame-parameters frame '((alpha-background . nil)))
          (pwayl-tests--pump-frame frame)
          (pwayl-tests--check-blur-region frame nil)
          (modify-frame-parameters frame '((alpha-background . 50)))
          (pwayl-tests--pump-frame frame)
          (pwayl-tests--check-blur-region frame t)
          (modify-frame-parameters frame '((blur-background . nil)))
          (pwayl-tests--pump-frame frame)
          (pwayl-tests--check-blur-region frame nil))
      (modify-frame-parameters frame old-params)
      (pwayl-tests--pump-frame frame))))

(ert-deftest pwayl-tests/blur-background-on-frame-creation ()
  (let ((parent (pwayl-tests--live-frame 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child (make-frame `((parent-frame . ,parent)
                                    (minibuffer . nil)
                                    (width . 12)
                                    (height . 4)
                                    (alpha-background . 50)
                                    (blur-background . t))))
          (pwayl-tests--pump-frame parent)
          (pwayl-tests--pump-frame child)
          (pwayl-tests--check-blur-region child t)
          (set-frame-size child 16 6)
          (pwayl-tests--pump-frame child)
          (pwayl-tests--check-blur-region child t)
          (modify-frame-parameters child '((parent-frame . nil)))
          (pwayl-tests--pump-frame child)
          (pwayl-tests--check-blur-region child t))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/alpha-background-readback ()
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-surface-test-state))
         (window (selected-window))
         (old-buffer (window-buffer window))
         (old-start (window-start window))
         (old-alpha (frame-parameter frame 'alpha-background))
         (old-bg (face-attribute 'default :background frame))
         (old-fg (face-attribute 'default :foreground frame))
         (buffer (generate-new-buffer " *pwayl-tests-alpha*")))
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t)
            (dotimes (_ 40)
              (insert (make-string 100 ?\s) "\n")))
          (set-window-buffer window buffer)
          (set-window-start window (point-min))
          (set-face-attribute 'default frame
                              :background "#00ff00"
                              :foreground "#ff0000")
          (modify-frame-parameters frame '((alpha-background . 50)))
          (pwayl-tests--pump-frame frame)
          (let ((state (pwayl-surface-test-state frame))
                (body (window-body-pixel-edges window)))
            (should (plist-get state :render-alpha))
            (should (pwayl-tests--has-translucent-green-p
                     frame
                     (list (nth 0 body) (nth 1 body)
                           (- (nth 2 body) (nth 0 body))
                           (min 80 (- (nth 3 body) (nth 1 body)))))))
          (modify-frame-parameters frame '((alpha-background . nil)))
          (pwayl-tests--pump-frame frame)
          (should-not (plist-get (pwayl-surface-test-state frame)
                                 :render-alpha)))
      (modify-frame-parameters frame `((alpha-background . ,old-alpha)))
      (set-face-attribute 'default frame
                          :background old-bg
                          :foreground old-fg)
      (when (window-live-p window)
        (set-window-buffer window old-buffer)
        (set-window-start window old-start)
        (pwayl-tests--pump-frame frame))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/platform-state-hooks ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-selection-test-state
                'pwayl-selection-test-dnd-frame-clear
                'pwayl-selection-test-dnd-local-source
                'pwayl-skia-test-cursor-state
                'pwayl-skia-test-mouse-absolute-position
                'pwayl-skia-test-pointer-focus-clear
                'pwayl-skia-test-set-cursor
                'pwayl-surface-test-state
                'pwayl-text-input-test-state)))
    (let ((surface (pwayl-surface-test-state frame)))
      (pwayl-tests--plist-shape
       surface
       '(:surface :toplevel :scale :render-dirty :monitor-count :configured))
      (should (plist-get surface :surface))
      (should (numberp (plist-get surface :scale)))
      (should (> (plist-get surface :scale) 0))
      (should (integerp (plist-get surface :monitor-count))))
    (let ((selection (pwayl-selection-test-state)))
      (pwayl-tests--plist-shape
       selection
       '(:clipboard-device :clipboard-owner :primary-device :dnd-drop-count))
      (should (integerp (plist-get selection :dnd-drop-count))))
    (should (pwayl-selection-test-dnd-frame-clear frame))
    (let ((text-input (pwayl-text-input-test-state frame)))
      (pwayl-tests--plist-shape
       text-input
       '(:manager :text-input :active :focus :commit-count :done-count))
      (should (integerp (plist-get text-input :commit-count)))
      (should (integerp (plist-get text-input :done-count))))
    (unwind-protect
        (progn
          (pwayl-tests--plist-shape
           (pwayl-skia-test-cursor-state frame)
           '(:current :default :hourglass-visible :pointer-invisible
             :text-cursor-kind))
          (should (plist-get (pwayl-skia-test-set-cursor frame 'invisible)
                             :pointer-invisible))
          (should-not (plist-get (pwayl-skia-test-set-cursor frame 'visible)
                                 :pointer-invisible))
          (should (pwayl-skia-test-pointer-focus-clear frame))
          (should (pwayl-selection-test-dnd-local-source frame))
          (should (pwayl-skia-test-mouse-absolute-position frame))
          (cl-letf (((symbol-function 'pwayl-mouse-absolute-pixel-position)
                     (lambda () '(23 . 37))))
            (should (equal (mouse-absolute-pixel-position) '(23 . 37)))))
      (ignore-errors (pwayl-skia-test-set-cursor frame 'visible)))))

(ert-deftest pwayl-tests/keyboard-focus-ownership ()
  (let ((frame (pwayl-tests--live-frame 'pwayl-surface-test-state
                                        'pwayl-skia-test-focus-ownership)))
    (pwayl-tests--skip-unless
     (plist-get (pwayl-surface-test-state frame) :keyboard)
     "The seat has no keyboard")
    (should (pwayl-skia-test-focus-ownership frame))))

(ert-deftest pwayl-tests/key-event-shift-tab-is-iso-lefttab ()
  (let ((frame (pwayl-tests--live-frame 'pwayl-skia-test-key-event)))
    ;; KEY_TAB is 15 and KEY_LEFTSHIFT is 42.  Tab is the <tab> function
    ;; key, as under X; Shift selects the ISO_Left_Tab keysym.
    (should (equal (pwayl-skia-test-key-event 15 nil nil frame)
                   '(:kind non-ascii-keystroke :code #xff09
                     :modifiers nil)))
    (should (equal (pwayl-skia-test-key-event 15 '(42) nil frame)
                   '(:kind non-ascii-keystroke :code #xfe20
                     :modifiers (shift))))
    ;; common-win.el turns the S-iso-lefttab keyboard.c makes of it into
    ;; the backtab key that terminals send for Shift+Tab.
    (should (equal (with-selected-frame frame
                     (lookup-key local-function-key-map [S-iso-lefttab]))
                   [backtab]))))

(ert-deftest pwayl-tests/key-event-without-character-is-a-function-key ()
  (let ((frame (pwayl-tests--live-frame 'pwayl-skia-test-key-event)))
    ;; KEY_HENKAN is 92, Henkan in every layout.
    (should (equal (pwayl-skia-test-key-event 92 nil nil frame)
                   '(:kind non-ascii-keystroke :code #xff23
                     :modifiers nil)))))

(ert-deftest pwayl-tests/key-event-iso-level-shift-is-a-modifier ()
  (let ((frame (pwayl-tests--live-frame 'pwayl-skia-test-key-event)))
    ;; KEY_RIGHTALT is 100; the de layout gives it ISO_Level3_Shift,
    ;; which queues nothing itself and selects @ on KEY_Q (16).
    (should-not (pwayl-skia-test-key-event 100 nil "de" frame))
    (should (equal (pwayl-skia-test-key-event 16 '(100) "de" frame)
                   '(:kind ascii-keystroke :code ?@ :modifiers nil)))))

(ert-deftest pwayl-tests/selection-write-timeout ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-selection-test-write-timeout)
   "pwayl-selection-test-write-timeout is not available")
  (should (pwayl-selection-test-write-timeout)))

(ert-deftest pwayl-tests/selection-dnd-timeouts ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-selection-test-dnd-timeouts)
   "pwayl-selection-test-dnd-timeouts is not available")
  (should (pwayl-selection-test-dnd-timeouts)))

(ert-deftest pwayl-tests/selection-media-offer ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-selection-test-media-offer)
   "pwayl-selection-test-media-offer is not available")
  (let* ((state (pwayl-selection-test-media-offer))
         (targets (append (plist-get state :targets) nil)))
    (pwayl-tests--plist-shape
     state
     '(:targets :best-mime :deduplicated :has-image-png :missing-svg
       :raw-bytes :raw-bytes-ok))
    (should (memq 'image/png targets))
    (should (memq 'text/html targets))
    (should (memq 'text/plain\;charset=utf-8 targets))
    (should (equal (plist-get state :best-mime)
                   "text/plain;charset=utf-8"))
    (should (plist-get state :deduplicated))
    (should (plist-get state :has-image-png))
    (should (plist-get state :missing-svg))
    (should-not (multibyte-string-p (plist-get state :raw-bytes)))
    (should (equal (plist-get state :raw-bytes)
                   (unibyte-string #x89 ?P ?N ?G ?\r ?\n #x1a ?\n)))
    (should (plist-get state :raw-bytes-ok))))

(ert-deftest pwayl-tests/selection-media-source ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-selection-test-media-source)
   "pwayl-selection-test-media-source is not available")
  (let* ((state (pwayl-selection-test-media-source))
         (targets (append (plist-get state :targets) nil)))
    (pwayl-tests--plist-shape
     state
     '(:targets :has-image-png :has-text :raw-bytes :raw-bytes-ok
       :local-bytes-ok :text-bytes :text-bytes-ok))
    (should (memq 'image/png targets))
    (should (memq 'text/plain\;charset=utf-8 targets))
    (should (plist-get state :has-image-png))
    (should (plist-get state :has-text))
    (should-not (multibyte-string-p (plist-get state :raw-bytes)))
    (should (equal (plist-get state :raw-bytes)
                   (unibyte-string #x89 ?P ?N ?G ?\r ?\n #x1a ?\n)))
    (should (plist-get state :raw-bytes-ok))
    (should (plist-get state :local-bytes-ok))
    (should (equal (plist-get state :text-bytes) "abc"))
    (should (plist-get state :text-bytes-ok))))

(ert-deftest pwayl-tests/text-input-commit-events ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-text-input-test-commit
                'pwayl-text-input-test-state)))
    (let* ((before (pwayl-text-input-test-state frame))
           (events (pwayl-text-input-test-commit "abc" frame))
           (after (pwayl-text-input-test-state frame)))
      (should (equal events '(97 98 99)))
      (should (= (1+ (plist-get before :commit-count))
                 (plist-get after :commit-count)))
      (should (= (1+ (plist-get before :done-count))
                 (plist-get after :done-count))))))

(ert-deftest pwayl-tests/text-input-pending-target-survives-focus-change ()
  (let ((frame (pwayl-tests--live-frame
                'pwayl-text-input-test-pending-target)))
    (let ((result (pwayl-text-input-test-pending-target "abc" frame)))
      (should (equal (plist-get result :events) '(97 98 99)))
      (should (plist-get result :all-target-frame)))))

(ert-deftest pwayl-tests/text-input-cursor-rectangle-follows-box-cursor ()
  "The text-input rectangle is the box cursor, also while it blinks off."
  (let* ((frame (pwayl-tests--live-frame
                 'pwayl-text-input-test-cursor-rectangle))
         (window (frame-selected-window frame))
         (old-buffer (window-buffer window))
         (buffer (generate-new-buffer " *pwayl-cursor-rectangle*")))
    (unwind-protect
        (progn
          (set-window-buffer window buffer)
          (with-current-buffer buffer
            (setq cursor-type 'box)
            (insert "The quick brown fox\njumps over the lazy dog\n"))
          (dolist (point '(27 5))
            (set-window-point window point)
            (with-selected-window window (redisplay t))
            (let ((pos (window-absolute-pixel-position point window))
                  (rect (pwayl-text-input-test-cursor-rectangle frame)))
              (should (equal rect (list (car pos) (cdr pos)
                                        (frame-char-width frame)
                                        (frame-char-height frame))))
              (internal-show-cursor window nil)
              (with-selected-window window (redisplay t))
              (should (equal (pwayl-text-input-test-cursor-rectangle frame)
                             rect))
              (internal-show-cursor window t))))
      (internal-show-cursor window t)
      (set-window-buffer window old-buffer)
      (kill-buffer buffer))))

(ert-deftest pwayl-tests/text-input-surrounding-text-is-clamped ()
  (pwayl-tests--skip-unless
   (fboundp 'pwayl-text-input-test-encode-surrounding-text)
   "pwayl-text-input-test-encode-surrounding-text is not available")
  (let* ((text (make-string 5000 ?x))
         (state (pwayl-text-input-test-encode-surrounding-text text 2500 2500))
         (sent-text (plist-get state :text))
         (cursor (plist-get state :cursor))
         (anchor (plist-get state :anchor)))
    (should (stringp sent-text))
    (should (<= (string-bytes sent-text) 4000))
    (should (= cursor anchor))
    (should (<= 0 cursor))
    (should (<= cursor (string-bytes sent-text))))
  (should-not
   (pwayl-text-input-test-encode-surrounding-text (make-string 5001 ?x)
                                               0 5001))
  (let* ((tail (string #x20ac))
         (tail-bytes (encode-coding-string tail 'utf-8 t))
         (text (concat (make-string 3999 ?x) tail))
         (state (pwayl-text-input-test-encode-surrounding-text
                 text (length text) (length text)))
         (sent-text (plist-get state :text)))
    (should (stringp sent-text))
    (should (<= (string-bytes sent-text) 4000))
    (should (string-suffix-p tail-bytes sent-text))))

(ert-deftest pwayl-tests/tooltip-borrows-no-minibuffer ()
  (pwayl-tests--live-frame)
  (let (frame)
    (unwind-protect
        (progn
          (setq frame (make-frame))
          ;; Start from a fresh tooltip frame made while FRAME is the
          ;; default minibuffer frame.
          (when (frame-live-p pwayl--tip-frame)
            (delete-frame pwayl--tip-frame t))
          (let ((default-minibuffer-frame frame))
            (x-show-tip "tip" frame nil 60))
          (x-hide-tip)
          (should (frame-live-p pwayl--tip-frame))
          (should-not (minibuffer-window pwayl--tip-frame))
          (delete-frame frame t)
          (should-not (frame-live-p frame)))
      (when (frame-live-p frame)
        (delete-frame frame t)))))

(ert-deftest pwayl-tests/menu-frame-borrows-parent-minibuffer ()
  (let ((parent (pwayl-tests--live-frame))
        frame menu)
    (unwind-protect
        (progn
          (setq frame (make-frame))
          (let ((default-minibuffer-frame frame)
                (after-make-frame-functions nil))
            (setq menu (make-frame
                        (pwayl--menu-frame-parameters parent 0 0 10 2 nil))))
          (should (eq (minibuffer-window menu) (minibuffer-window parent)))
          (delete-frame frame t)
          (should-not (frame-live-p frame)))
      (when (frame-live-p menu)
        (delete-frame menu t))
      (when (frame-live-p frame)
        (delete-frame frame t)))))

(ert-deftest pwayl-tests/child-frame-invisibility-unmaps-surface ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-presentation-stats
                 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 10)
                   (top . 10)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (let ((state (pwayl-surface-test-state child)))
            (pwayl-tests--plist-shape
             state
             '(:surface :surface-mapped :surface-unmap-count
               :damage-history-count :subsurface :popup))
            (should (frame-visible-p child))
            (should (plist-get state :surface-mapped))
            (should (> (plist-get state :damage-history-count) 0))
            (should (plist-get state :subsurface))
            (should-not (plist-get state :popup)))
          (pwayl-skia-test-presentation-stats child t)
          (make-frame-invisible child t)
          (redisplay t)
          (let ((state (pwayl-surface-test-state child)))
            (should-not (frame-visible-p child))
            (should-not (plist-get state :surface-mapped))
            (should (= 1 (plist-get state :surface-unmap-count)))
            (should (= 0 (plist-get state :damage-history-count)))
            (should (plist-get state :render-dirty)))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (let ((stats (pwayl-skia-test-presentation-stats child nil)))
            (should (> (alist-get 'draw-full-clip-count stats) 0))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/toplevel-frame-first-present-uses-final-size ()
  (let ((_parent (pwayl-tests--live-frame
                  'pwayl-skia-test-present-buffer-size
                  'pwayl-skia-test-flush-frame
                  'pwayl-skia-test-framebuffer-size
                  'pwayl-surface-test-state))
        frame)
    (unwind-protect
        (progn
          (setq frame
                (make-frame
                 '((visibility . nil)
                   (minibuffer . nil)
                   (width . 48)
                   (height . 12)
                   (undecorated . t))))
          (make-frame-visible frame)
          (pwayl-tests--pump-frame frame)
          (let ((state (pwayl-surface-test-state frame))
                (size (pwayl-skia-test-framebuffer-size frame))
                (buffer-size (pwayl-skia-test-present-buffer-size frame)))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :toplevel))
            (should (eq 'toplevel (plist-get state :role)))
            (should (pwayl-tests--framebuffer-size-p size))
            (should (proper-list-p buffer-size))
            (should (= 4 (length buffer-size)))
            (should (= (nth 0 size) (nth 0 buffer-size)))
            (should (= (nth 1 size) (nth 1 buffer-size)))
            (should (= (nth 0 size) (nth 2 buffer-size)))
            (should (= (nth 1 size) (nth 3 buffer-size)))))
      (when (and (framep frame) (frame-live-p frame))
        (delete-frame frame t)))))

(ert-deftest pwayl-tests/popup-child-frame-hidden-resize-remaps-buffer ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-size
                 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (override-redirect . t)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 72)
                   (top . 80)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (let* ((state (pwayl-surface-test-state child))
                 (scale (nth 6 (pwayl-skia-test-framebuffer-size child)))
                 (logical-width (round (/ (frame-pixel-width child) scale)))
                 (logical-height (round (/ (frame-pixel-height child) scale))))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should-not (plist-get state :subsurface))
            (should (eq 'popup (plist-get state :role)))
            (should (= logical-width (plist-get state :requested-width)))
            (should (= logical-height (plist-get state :requested-height)))
            (should (= logical-width (plist-get state :applied-width)))
            (should (= logical-height (plist-get state :applied-height)))
            (should (= 0 (plist-get state :configured-width)))
            (should (= 0 (plist-get state :configured-height))))
          (let* ((initial-width (frame-pixel-width child))
                 (initial-height (frame-pixel-height child))
                 (scale (nth 6 (pwayl-skia-test-framebuffer-size child)))
                 (initial-logical-width (round (/ initial-width scale)))
                 (initial-logical-height (round (/ initial-height scale))))
            (make-frame-invisible child t)
            (redisplay t)
            (let ((state (pwayl-surface-test-state child)))
              (should-not (plist-get state :surface-mapped))
              (should-not (plist-get state :popup))
              (should (eq 'popup (plist-get state :role)))
              (should (= 0 (plist-get state :configured-width)))
              (should (= 0 (plist-get state :configured-height)))
              (should (= initial-logical-width
                         (plist-get state :requested-width)))
              (should (= initial-logical-height
                         (plist-get state :requested-height))))
            (set-frame-size child (+ initial-width 160) (+ initial-height 60)
                            t)
            (redisplay t)
            (should (> (frame-pixel-width child) initial-width))
            (should (> (frame-pixel-height child) initial-height)))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (let* ((state (pwayl-surface-test-state child))
                 (size (pwayl-skia-test-framebuffer-size child))
                 (physical-width (frame-pixel-width child))
                 (physical-height (frame-pixel-height child))
                 (scale (nth 6 size))
                 (logical-width (round (/ physical-width scale)))
                 (logical-height (round (/ physical-height scale))))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should (eq 'popup (plist-get state :role)))
            (should (= logical-width (plist-get state :requested-width)))
            (should (= logical-height (plist-get state :requested-height)))
            (should (= logical-width (plist-get state :applied-width)))
            (should (= logical-height (plist-get state :applied-height)))
            (should (= 0 (plist-get state :configured-width)))
            (should (= 0 (plist-get state :configured-height)))
            (should (= logical-width (plist-get state :popup-width)))
            (should (= logical-height (plist-get state :popup-height)))
            (should (= physical-width (nth 0 size)))
            (should (= physical-height (nth 1 size)))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/popup-child-frame-resize-keeps-requested-size ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-size
                 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (override-redirect . t)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 48)
                   (top . 72)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (set-frame-size child 360 96 t)
          (pwayl-tests--pump-frame child)
          (pwayl-tests--pump-frame child)
          (let* ((state (pwayl-surface-test-state child))
                 (size (pwayl-skia-test-framebuffer-size child))
                 (physical-width (frame-pixel-width child))
                 (physical-height (frame-pixel-height child))
                 (scale (nth 6 size))
                 (logical-width (round (/ physical-width scale)))
                 (logical-height (round (/ physical-height scale))))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should (eq 'popup (plist-get state :role)))
            (should (= logical-width (plist-get state :requested-width)))
            (should (= logical-height (plist-get state :requested-height)))
            (should (= logical-width (plist-get state :applied-width)))
            (should (= logical-height (plist-get state :applied-height)))
            (should (= 0 (plist-get state :configured-width)))
            (should (= 0 (plist-get state :configured-height)))
            (should (= physical-width (nth 0 size)))
            (should (= physical-height (nth 1 size)))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/popup-child-frame-first-present-uses-final-size ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-present-buffer-size
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-size
                 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (override-redirect . t)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 48)
                   (top . 72)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (set-frame-size child 360 96 t)
          (pwayl-tests--pump-frame child)
          (let* ((state (pwayl-surface-test-state child))
                 (size (pwayl-skia-test-framebuffer-size child))
                 (buffer-size (pwayl-skia-test-present-buffer-size child))
                 (physical-width (frame-pixel-width child))
                 (physical-height (frame-pixel-height child))
                 (scale (nth 6 size))
                 (logical-width (round (/ physical-width scale)))
                 (logical-height (round (/ physical-height scale))))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should (eq 'popup (plist-get state :role)))
            (should (= logical-width (plist-get state :requested-width)))
            (should (= logical-height (plist-get state :requested-height)))
            (should (= logical-width (plist-get state :applied-width)))
            (should (= logical-height (plist-get state :applied-height)))
            (should (= logical-width (plist-get state :popup-width)))
            (should (= logical-height (plist-get state :popup-height)))
            (should (= physical-width (nth 0 size)))
            (should (= physical-height (nth 1 size)))
            (should (proper-list-p buffer-size))
            (should (= 4 (length buffer-size)))
            (should (= physical-width (nth 0 buffer-size)))
            (should (= physical-height (nth 1 buffer-size)))
            (should (= physical-width (nth 2 buffer-size)))
            (should (= physical-height (nth 3 buffer-size)))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/popup-child-frame-visible-resize-presents-buffer ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-size
                 'pwayl-skia-test-presentation-stats
                 'pwayl-surface-test-state))
        child)
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (override-redirect . t)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 48)
                   (top . 72)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (pwayl-skia-test-presentation-stats child t)
          (set-frame-size child 360 96 t)
          (let* ((stats (pwayl-skia-test-presentation-stats child nil))
                 (state (pwayl-surface-test-state child))
                 (size (pwayl-skia-test-framebuffer-size child))
                 (present-rect (alist-get 'present-last-rect stats)))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should (= (plist-get state :applied-width)
                       (plist-get state :requested-width)))
            (should (= (plist-get state :applied-height)
                       (plist-get state :requested-height)))
            (should (> (alist-get 'present-count stats) 0))
            (should (> (alist-get 'draw-full-clip-count stats) 0))
            (should (equal present-rect
                           (list 0 0 (nth 0 size) (nth 1 size))))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t)))))

(ert-deftest pwayl-tests/popup-child-frame-visible-resize-preserves-contents ()
  (let ((parent (pwayl-tests--live-frame
                 'pwayl-skia-test-flush-frame
                 'pwayl-skia-test-framebuffer-color-counts
                 'pwayl-skia-test-presentation-stats
                 'pwayl-surface-test-state))
        child
        (buffer (generate-new-buffer
                 " *pwayl-tests-popup-resize-preserve*"))
        image-pos
        image-rect)
    (pwayl-tests--skip-unless (image-type-available-p 'xpm)
                                "XPM image support is not available")
    (unwind-protect
        (progn
          (setq child
                (make-frame
                 `((parent-frame . ,parent)
                   (override-redirect . t)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . 20)
                   (height . 3)
                   (left . 48)
                   (top . 72)
                   (undecorated . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t))))
          (set-face-attribute 'default child
                              :background "#000000"
                              :foreground "#0000ff")
          (with-current-buffer buffer
            (setq cursor-type nil
                  truncate-lines t
                  mode-line-format nil
                  header-line-format nil)
            (setq image-pos (point))
            (insert-image
             (create-image pwayl-tests--xpm-image 'xpm t
                           :ascent 'center :scale 1))
            (insert "\n"))
          (set-window-buffer (frame-root-window child) buffer)
          (make-frame-visible child)
          (pwayl-tests--pump-frame child)
          (let* ((window (frame-root-window child))
                 (pos (pos-visible-in-window-p image-pos window t))
                 (body (window-body-pixel-edges window)))
            (should (proper-list-p pos))
            (setq image-rect
                  (list (+ (nth 0 body) (nth 0 pos))
                        (+ (nth 1 body) (nth 1 pos))
                        16 16))
            (should (pwayl-tests--rect-p image-rect))
            (should (pwayl-tests--has-red-p child image-rect)))
          (pwayl-skia-test-presentation-stats child t)
          (set-frame-size child 360 96 t)
          (let ((stats (pwayl-skia-test-presentation-stats child nil))
                (state (pwayl-surface-test-state child)))
            (should (plist-get state :surface-mapped))
            (should (plist-get state :popup))
            (should (> (alist-get 'present-count stats) 0))
            (should (pwayl-tests--has-red-p child image-rect))))
      (when (and (framep child) (frame-live-p child))
        (delete-frame child t))
      (when (buffer-live-p buffer)
        (kill-buffer buffer)))))

(ert-deftest pwayl-tests/menu-c-model-roundtrip ()
  "The C menu bridge emits :indent, plain button symbols and enable
states, and resolves the selected id against its pre-Lisp snapshot."
  (let ((frame (pwayl-tests--live-frame))
        (map (make-sparse-keymap "Test menu"))
        (sub (make-sparse-keymap "Sub"))
        captured selection)
    (define-key sub [child] '(menu-item "Child" ignore))
    (define-key map [toggle-item]
                '(menu-item "Toggle" ignore :button (:toggle . t)))
    (define-key map [disabled-sub]
                (list 'menu-item "Disabled sub" sub :enable nil))
    (define-key map [enabled-sub] (list 'menu-item "Enabled sub" sub))
    (define-key map [plain] '(menu-item "Plain" ignore))
    (cl-letf (((symbol-function 'pwayl--menu-show)
               (lambda (_frame _x _y _title model _for-click _kbd)
                 (setq captured model)
                 ;; Select the "Toggle" entry by its model id.
                 (cl-loop for entry in model
                          when (equal (plist-get entry :label) "Toggle")
                          return (plist-get entry :id)))))
      (setq selection
            (x-popup-menu (list '(20 20) (frame-selected-window frame))
                          map)))
    ;; The id resolves through the snapshot taken before Lisp ran.
    (should (equal selection '(toggle-item)))
    (should (consp captured))
    (cl-flet ((entry (label)
                (cl-find-if (lambda (e)
                              (equal (plist-get e :label) label))
                            captured)))
      (let ((plain (entry "Plain"))
            (enabled-sub (entry "Enabled sub"))
            (disabled-sub (entry "Disabled sub"))
            (child (entry "Child"))
            (toggle (entry "Toggle")))
        ;; :indent reflects submenu nesting depth.
        (should (eq (plist-get plain :indent) 0))
        (should (eq (plist-get enabled-sub :indent) 0))
        (should (eq (plist-get child :indent) 1))
        ;; Buttons arrive as the plain symbols the renderer matches.
        (should (eq (plist-get toggle :button) 'toggle))
        (should (plist-get toggle :selected))
        ;; Submenu parents keep their real enable state; menu.c does
        ;; not descend into disabled submenus at all.
        (should (plist-get enabled-sub :enabled))
        (should-not (plist-get disabled-sub :enabled))))))

(ert-deftest pwayl-tests/visible-bell-recovery ()
  "The flash of the visible bell ends, and a second bell does not extend it."
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-visible-bell-active-p)))
    (let ((visible-bell t)
          (ring-bell-function nil))
      (ding)
      (pwayl-tests--skip-unless
       (pwayl-skia-test-visible-bell-active-p frame)
       "Visible bell did not arm before the recovery check")
      (ding)
      (should (pwayl-tests--wait-for
               (lambda ()
                 (not (pwayl-skia-test-visible-bell-active-p frame)))
               2)))))

(ert-deftest pwayl-tests/display-info-lookup ()
  "A frame, its terminal, its display name and nil name the same display."
  (let* ((frame (pwayl-tests--live-frame))
         (name (frame-parameter frame 'display))
         (terminal (frame-terminal frame))
         (displays (x-display-list)))
    (x-open-connection name)
    (should (equal (x-display-list) displays))
    (should (= (x-display-pixel-width frame)
               (x-display-pixel-width terminal)
               (x-display-pixel-width name)
               (with-selected-frame frame (x-display-pixel-width))))
    (should-error (x-display-pixel-width "pwayl-tests-no-such-display"))
    (when (daemonp)
      (should-error
       (x-display-pixel-width (frame-terminal terminal-frame))))))

(ert-deftest pwayl-tests/close-connection-refused-with-frames ()
  "`x-close-connection' refuses a display that still has frames."
  (let ((frame (pwayl-tests--live-frame)))
    (should (frame-live-p frame))
    (should-error (x-close-connection (frame-parameter frame 'display)))
    ;; A bad display name signals rather than terminating Emacs when
    ;; MUST-SUCCEED is nil.
    (should-error (x-open-connection "pwayl-tests-no-such-display"))))

(ert-deftest pwayl-tests/window-system-teardown-and-reconnect ()
  "Deleting the last frame closes the display; the next frame reopens it."
  (pwayl-tests--skip-unless
   (daemonp) "Only a daemon survives losing its last Wayland frame")
  (let* ((frame (pwayl-tests--live-frame))
         (name (frame-parameter frame 'display)))
    (delete-terminal (frame-terminal frame) t)
    (should-not (member name (x-display-list)))
    ;; Poll input with no Wayland terminal left.
    (sit-for 0.1)
    (let ((new (make-frame-on-display name)))
      ;; Leave a live frame selected for whatever runs next.
      (select-frame new)
      (should (member name (x-display-list)))
      (pwayl-tests--pump-frame new)
      (should (pwayl-skia-gl-enabled-p new)))))

(defun pwayl-tests--wait-for (predicate seconds)
  "Dispatch events until PREDICATE returns non-nil or SECONDS pass."
  (let ((deadline (+ (float-time) seconds)))
    (while (and (not (funcall predicate)) (< (float-time) deadline))
      (sit-for 0.05))
    (funcall predicate)))

(ert-deftest pwayl-tests/suspended-toplevel-skips-redisplay ()
  "A suspended toplevel stays visible to Lisp but is not redrawn."
  (let ((frame (pwayl-tests--live-frame
                'pwayl-skia-test-presentation-stats
                'pwayl-skia-test-set-toplevel-suspended))
        (buffer (get-buffer-create " *pwayl-suspended*")))
    (with-selected-frame frame
      (switch-to-buffer buffer))
    (pwayl-tests--pump-frame frame)
    (unwind-protect
        (progn
          (pwayl-skia-test-set-toplevel-suspended frame t)
          (pwayl-skia-test-presentation-stats frame t)
          (with-current-buffer buffer
            (insert "unseen"))
          (redisplay t)
          (should (frame-visible-p frame))
          (should (zerop (alist-get 'draw-count
                                    (pwayl-skia-test-presentation-stats
                                     frame)))))
      (pwayl-skia-test-set-toplevel-suspended frame nil))
    (redisplay t)
    (should (cl-plusp (alist-get 'draw-count
                                 (pwayl-skia-test-presentation-stats frame))))
    (kill-buffer buffer)))

(ert-deftest pwayl-tests/minimized-toplevel-is-suspended ()
  "The compositor's suspended state reaches a minimized frame."
  (pwayl-tests--live-frame 'pwayl-surface-test-state)
  ;; A compositor need not unminimize on request, so minimize a frame
  ;; of our own and leave the shared test frame drawing.
  (let* ((frame (make-frame '((width . 40) (height . 10))))
         (state (lambda () (pwayl-surface-test-state frame)))
         (suspended-p (lambda () (plist-get (funcall state)
                                            :toplevel-suspended))))
    (unwind-protect
        (progn
          (pwayl-tests--skip-unless
           (>= (or (plist-get (funcall state) :xdg-wm-base-version) 0) 6)
           "The compositor lacks xdg-shell v6")
          (should (pwayl-tests--wait-for
                   (lambda () (plist-get (funcall state) :surface-mapped))
                   10))
          (should-not (funcall suspended-p))
          (iconify-frame frame)
          (pwayl-tests--skip-unless
           (pwayl-tests--wait-for suspended-p 10)
           "The compositor does not suspend minimized windows"))
      (delete-frame frame))))


(provide 'pwaylterm-tests)
;;; pwaylterm-tests.el ends here
