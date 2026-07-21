;;; pwayl-win.el --- Wayland (native, Skia) window-system startup  -*- lexical-binding:t -*-

;; Copyright (C) 2026 Free Software Foundation, Inc.

;; This file is part of GNU Emacs.

;; GNU Emacs is free software: you can redistribute it and/or modify
;; it under the terms of the GNU General Public License as published by
;; the Free Software Foundation, either version 3 of the License, or (at
;; your option) any later version.

;; GNU Emacs is distributed in the hope that it will be useful,
;; but WITHOUT ANY WARRANTY; without even the implied warranty of
;; MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
;; GNU General Public License for more details.

;; You should have received a copy of the GNU General Public License
;; along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.

;;; Commentary:

;; Startup glue for the native Wayland + Skia backend (no GTK/X), the
;; analogue of term/pgtk-win.el.  Minimal for M0: connect and create a
;; frame.

;;; Code:

(eval-when-compile (require 'cl-lib))
(unless (featurep 'pwayl)
  (error "%s: Loading pwayl-win.el but we don't have Wayland"
         invocation-name))

(require 'frame)
(require 'fontset)
(require 'dnd)
(require 'term/common-win)

(defvar x-display-name)
(defvar x-command-line-resources)

(declare-function x-open-connection "pwaylfns.c"
                  (display &optional xrm-string must-succeed))
(declare-function x-create-frame-with-faces "frame.el" (&optional parameters))
(declare-function lookup-key-ignore-too-long "menu-bar" (map key))
(declare-function menu-bar-menu-at-x-y "menu.c" (x y &optional frame))
(declare-function menu-bar-keymap "menu-bar" (&optional keymap))
(declare-function face-inverse-video-p "faces"
                  (face &optional frame inherit))

(defvar show-help-function)

(defvar pwayl-initialized nil
  "Non-nil if the Wayland window system has been initialized.")

(cl-defmethod window-system-initialization (&context (window-system pwayl)
                                            &optional display)
  "Initialize the native Wayland window system.
WINDOW-SYSTEM is `wayland'.  DISPLAY is the Wayland display to connect to."
  (cl-assert (not pwayl-initialized))

  (setq command-line-args (x-handle-args command-line-args))

  ;; Set up the default fontset.
  (create-default-fontset)
  (condition-case err
      (create-fontset-from-fontset-spec standard-fontset-spec t)
    (error (display-warning
            'initialization
            (format "Creation of the standard fontset failed: %s" err)
            :error)))

  (x-open-connection (or display x-display-name (getenv "WAYLAND_DISPLAY")
                         "wayland-0")
                     x-command-line-resources
                     ;; Exit with a fatal error if this is the initial
                     ;; display and the connection fails.
                     (eq initial-window-system 'pwayl))

  (setq pwayl-initialized t))

;; Any display name is acceptable.
(add-to-list 'display-format-alist '(".*" . pwayl))

(cl-defmethod handle-args-function (args &context (window-system pwayl))
  (x-handle-args args))

(cl-defmethod frame-creation-function (params &context (window-system pwayl))
  (x-create-frame-with-faces params))

;;;; Selection (CLIPBOARD) support, backed by wl_data_device.

(declare-function pwayl-own-selection-internal "pwaylselect.c"
		  (selection value &optional frame))
(declare-function pwayl-disown-selection-internal "pwaylselect.c"
		  (selection &optional time-object terminal))
(declare-function pwayl-selection-owner-p "pwaylselect.c"
		  (&optional selection terminal))
(declare-function pwayl-selection-exists-p "pwaylselect.c"
		  (&optional selection terminal))
(declare-function pwayl-get-selection-internal "pwaylselect.c"
		  (selection-symbol target-type &optional time-stamp terminal))
(declare-function pwayl-begin-drag "pwaylselect.c"
		  (targets &optional action frame return-frame
			   allow-current-frame follow-tooltip))

(cl-defmethod gui-backend-set-selection (selection value
					 &context (window-system pwayl))
  (if value (pwayl-own-selection-internal selection value)
    (pwayl-disown-selection-internal selection)))

(cl-defmethod gui-backend-selection-owner-p (selection
					     &context (window-system pwayl))
  (pwayl-selection-owner-p selection))

(cl-defmethod gui-backend-selection-exists-p (selection
					      &context (window-system pwayl))
  (pwayl-selection-exists-p selection))

(cl-defmethod gui-backend-get-selection (selection-symbol target-type
					 &context (window-system pwayl))
  (pwayl-get-selection-internal selection-symbol target-type))

;;;; Drag-and-drop.

(defun x-begin-drag (targets &optional action frame return-frame
                             allow-current-frame follow-tooltip)
  "SKIP: real doc in xfns.c."
  (pwayl-begin-drag targets action frame return-frame
                      allow-current-frame follow-tooltip))

(defun pwayl-drag-n-drop (event)
  "Handle a Wayland drag-and-drop EVENT."
  (interactive "e")
  (let* ((message (caddr event))
         (posn (event-start event))
         (window (posn-window posn))
         ;; Like `x-dnd-drop-data': only ordinary windows take drops
         ;; directly; anything else needs a fallback, or the drop is
         ;; lost to a Lisp error.
         (usable (and (window-live-p window)
                      (not (window-minibuffer-p window))
                      (not (window-dedicated-p window)))))
    (cond
     ((and (consp message) (eq (car message) 'text))
      (if (not usable)
          ;; A nil window makes `dnd-insert-text' save the text in the
          ;; kill ring instead of inserting it.
          (dnd-insert-text nil 'copy (cdr message))
        (with-selected-window window
          (when (and (not mouse-yank-at-point)
                     ;; Mode line and scroll bar drops have no buffer
                     ;; position; insert at point instead.
                     (posn-point posn))
            (goto-char (posn-point posn)))
          (dnd-insert-text window 'copy (cdr message)))))
     ((and (consp message) (eq (car message) 'uri))
      (let ((uris (split-string (cdr message) "[\0\r\n]" t)))
        (if (not usable)
            ;; Display dropped files in some other window rather than
            ;; failing on windows that cannot display them.
            (let ((dnd-open-file-other-window t)
                  (frame (cond ((framep window) window)
                               ((windowp window) (window-frame window)))))
              (when (frame-live-p frame)
                (select-frame frame))
              (dnd-handle-multiple-urls (selected-window) uris 'copy))
          (with-selected-window window
            (when (and (not mouse-yank-at-point)
                       (posn-point posn))
              (goto-char (posn-point posn)))
            (dnd-handle-multiple-urls window uris 'copy))))))))

(define-key special-event-map [drag-n-drop] #'pwayl-drag-n-drop)

;;;; Input method preedit display.

(defvar pwayl-preedit-overlay nil
  "The overlay currently used to display Wayland input-method preedit text.")

(defun pwayl-clear-preedit-text ()
  "Clear the Wayland preedit overlay and remove its command hook."
  (when pwayl-preedit-overlay
    (delete-overlay pwayl-preedit-overlay)
    (setq pwayl-preedit-overlay nil))
  (remove-hook 'pre-command-hook #'pwayl-clear-preedit-text))

(defun pwayl-preedit-text (event)
  "Display preedit text from Wayland input method EVENT.
The event argument is nil to clear the preedit, a string, or a cons
\(STRING . CURSOR) where CURSOR is a character position in STRING at
which the input method wants the caret displayed."
  (interactive "e")
  (pwayl-clear-preedit-text)
  (let* ((arg (nth 1 event))
         (text (cond ((stringp arg) arg)
                     ((consp arg) (car arg))))
         (cursor (and (consp arg) (cdr arg))))
    (when text
      (let ((string (propertize text 'face '(:underline t)))
            (cursor (and (integerp cursor)
                         (min (max cursor 0) (length text)))))
        (setq pwayl-preedit-overlay (make-overlay (point) (point)))
        (add-hook 'pre-command-hook #'pwayl-clear-preedit-text)
        (overlay-put pwayl-preedit-overlay 'window (selected-window))
        (if (and cursor (< cursor (length string)))
            ;; Split the preedit around the input method's cursor; the
            ;; `cursor' property anchors the caret on the first
            ;; character after the split.
            (progn
              (overlay-put pwayl-preedit-overlay 'before-string
                           (substring string 0 cursor))
              (overlay-put pwayl-preedit-overlay 'after-string
                           (let ((after (substring string cursor)))
                             (put-text-property 0 1 'cursor t after)
                             after)))
          (overlay-put pwayl-preedit-overlay 'before-string string))))))

(define-key special-event-map [preedit-text] #'pwayl-preedit-text)

;;;; Menu bar.

(defun pwayl-menu-bar-open (&optional frame initial-x)
  "Open the menu bar as a Wayland popup menu.
If FRAME has no visible menu bar, use `popup-menu' with the menu-bar map.
INITIAL-X is a text column, as in `menu-bar-open' for ttys."
  (interactive "i")
  (setq frame (or frame (selected-frame)))
  (if (zerop (or (frame-parameter frame 'menu-bar-lines) 0))
      (with-selected-frame frame
        (popup-menu (mouse-menu-bar-map) last-nonmenu-event))
    (with-selected-frame frame
      (force-mode-line-update)
      (redisplay)
      (let* ((x (* (max 0 (or initial-x 0)) (frame-char-width frame)))
             (menu (menu-bar-menu-at-x-y x 0 frame)))
        (popup-menu (or
                     (lookup-key-ignore-too-long
                      global-map (vector 'menu-bar menu))
                     (lookup-key-ignore-too-long
                      (current-local-map) (vector 'menu-bar menu))
                     (cdar (minor-mode-key-binding (vector 'menu-bar menu)))
                     (mouse-menu-bar-map))
                    (posn-at-x-y x 0 frame t) nil t)))))

;;;; Tooltips.

(declare-function pwayl-mark-tooltip-frame "pwaylfns.c" (frame))

(defvar tooltip-hide-delay)
(defvar tooltip-frame-parameters)
(defvar tooltip-mode)

(defvar x-max-tooltip-size nil
  "Maximum size for Wayland tooltip frames.
The value, if non-nil, should be a cons (COLUMNS . ROWS).")

(defvar pwayl-tip-frame nil
  "The current Wayland tooltip frame, or nil.
The frame is kept (invisible) across tooltips and reused as long as
its parent frame and creation parameters do not change.")

(defvar pwayl-tip--last-parent nil
  "The parent frame `pwayl-tip-frame' was created for.")

(defvar pwayl-tip--last-parms nil
  "The position-independent parameters `pwayl-tip-frame' was created with.")

(defvar pwayl-tip--last-font nil
  "The parent frame font `pwayl-tip-frame' inherited at creation.
`pwayl--tip-frame-parameters' injects the parent's realized font
unless the caller supplies one, so the reuse key must cover it: a
reused tooltip frame would otherwise keep a stale font after the
parent frame's font changes.")

(defvar pwayl-tip-timer nil
  "Timer used to hide the current Wayland tooltip.")

(defconst pwayl--tip-anchor-gap 8
  "Pixels between an anchored tooltip and the rectangle it describes.")

(defconst pwayl--tip-window-padding 6
  "Minimum pixels kept between an anchored tooltip and frame edges.")

(defun pwayl--frame-font-object (frame)
  "Return FRAME's realized default font object, or nil."
  (when (frame-live-p frame)
    (let ((window (frame-root-window frame)))
      (when (window-live-p window)
        (condition-case nil
            (let ((font (font-at 0 window "x")))
              (and (fontp font 'font-object) font))
          (error nil))))))

(defun pwayl--tip-buffer (string)
  "Return the Wayland tooltip buffer containing STRING."
  (with-current-buffer (get-buffer-create " *pwayl-tip*")
    (dolist (var '((mode-line-format . nil)
                   (header-line-format . nil)
                   (tab-line-format . nil)
                   (tab-bar-format . nil)
                   (frame-title-format . "")
                   (truncate-lines . nil)
                   (cursor-in-non-selected-windows . nil)
                   (cursor-type . nil)
                   (show-trailing-whitespace . nil)
                   (display-line-numbers . nil)
                   (left-fringe-width . 0)
                   (right-fringe-width . 0)
                   (left-margin-width . 0)
                   (right-margin-width . 0)
                   (fringes-outside-margins . nil)
                   (buffer-read-only . t)))
      (set (make-local-variable (car var)) (cdr var)))
    (use-local-map (make-keymap))
    (let ((inhibit-read-only t)
          (inhibit-modification-hooks t))
      (erase-buffer)
      (insert string)
      (goto-char (point-min)))
    (current-buffer)))

(defun pwayl--tip-max-size ()
  "Return the maximum Wayland tooltip size as (COLUMNS . ROWS)."
  (if (and (consp x-max-tooltip-size)
           (integerp (car x-max-tooltip-size))
           (integerp (cdr x-max-tooltip-size))
           (> (car x-max-tooltip-size) 0)
           (> (cdr x-max-tooltip-size) 0))
      x-max-tooltip-size
    '(80 . 40)))

(defun pwayl--tip-text-size (string parms)
  "Return a cons (COLUMNS . ROWS) for tooltip STRING and PARMS."
  (let* ((max-size (pwayl--tip-max-size))
         (max-cols (car max-size))
         (max-rows (cdr max-size))
         (lines (string-lines string))
         (longest (max 1 (apply #'max (mapcar #'string-width lines))))
         (explicit-cols (cdr (assq 'width parms)))
         (explicit-rows (cdr (assq 'height parms)))
         (cols (if (and (integerp explicit-cols) (> explicit-cols 0))
                   explicit-cols
                 (min max-cols (1+ longest))))
         (rows (if (and (integerp explicit-rows) (> explicit-rows 0))
                   explicit-rows
                 (min max-rows
                      (apply #'+
                             (mapcar
                              (lambda (line)
                                (max 1 (ceiling (string-width line)
                                                (max 1 cols))))
                              lines))))))
    (cons (max 1 cols) (max 1 rows))))

(defun pwayl--tip-put (key value alist)
  "Set KEY to VALUE in ALIST and return ALIST."
  (setf (alist-get key alist) value)
  alist)

(defun pwayl--tip-delete (keys alist)
  "Delete all KEYS from ALIST and return ALIST."
  (dolist (key keys alist)
    (setq alist (assq-delete-all key alist))))

(defun pwayl--tip-position (parent parms cols rows dx dy)
  "Return parent-relative tooltip position for PARENT.
PARMS is the original frame parameter list, COLS and ROWS are the
tooltip's character dimensions, and DX/DY are default mouse offsets."
  (let* ((left (cdr (assq 'left parms)))
         (top (cdr (assq 'top parms)))
         (right (cdr (assq 'right parms)))
         (bottom (cdr (assq 'bottom parms)))
         (mouse (mouse-pixel-position))
         (mouse-frame (car mouse))
         (mouse-x (if (and (eq mouse-frame parent)
                           (integerp (cadr mouse)))
                      (cadr mouse)
                    0))
         (mouse-y (if (and (eq mouse-frame parent)
                           (integerp (cddr mouse)))
                      (cddr mouse)
                    0))
         (tip-width (* cols (frame-char-width parent)))
         (tip-height (* rows (frame-char-height parent)))
         (parent-width (frame-pixel-width parent))
         (parent-height (frame-pixel-height parent))
         (x (cond ((integerp left) left)
                  ((integerp right) (- right tip-width))
                  (t (+ mouse-x dx))))
         (y (cond ((integerp top) top)
                  ((integerp bottom) (- bottom tip-height))
                  (t (+ mouse-y dy)))))
    (unless (or (integerp left) (integerp right))
      (when (> (+ x tip-width) parent-width)
        (setq x (max 0 (- mouse-x dx tip-width)))))
    (unless (or (integerp top) (integerp bottom))
      (when (> (+ y tip-height) parent-height)
        (setq y (max 0 (- mouse-y dy tip-height)))))
    (cons (max 0 x) (max 0 y))))

(defun pwayl--tip-position-near-rect (parent cols rows rect)
  "Return a tooltip position near RECT in PARENT.
RECT is (LEFT TOP RIGHT BOTTOM), in PARENT-relative pixels."
  (pcase-let* ((`(,left ,top ,right ,bottom) rect)
               (tip-width (* cols (frame-char-width parent)))
               (tip-height (* rows (frame-char-height parent)))
               (parent-width (frame-pixel-width parent))
               (parent-height (frame-pixel-height parent))
               (gap pwayl--tip-anchor-gap)
               (pad pwayl--tip-window-padding)
               (center-x (/ (+ left right) 2))
               (candidates
                (list (cons (+ right gap) top)
                      (cons (- left gap tip-width) top)
                      (cons (- center-x (/ tip-width 2)) (+ bottom gap))
                      (cons (- center-x (/ tip-width 2))
                            (- top gap tip-height)))))
    (catch 'position
      (dolist (pos candidates)
        (when (and (>= (car pos) pad)
                   (>= (cdr pos) pad)
                   (<= (+ (car pos) tip-width) (- parent-width pad))
                   (<= (+ (cdr pos) tip-height) (- parent-height pad)))
          (throw 'position pos)))
      (let* ((fallback (car candidates))
             (max-x (max pad (- parent-width pad tip-width)))
             (max-y (max pad (- parent-height pad tip-height))))
        (cons (max pad (min (car fallback) max-x))
              (max pad (min (cdr fallback) max-y)))))))

(defun pwayl--tip-frame-parameters (parent parms cols rows x y)
  "Return complete frame parameters for a Wayland tooltip."
  (let ((params (copy-sequence parms)))
    (setq params (pwayl--tip-delete
                  '(left top right bottom width height parent-frame
                    override-redirect visibility minibuffer)
                  params))
    (dolist (default `((name . "tooltip")
                       (internal-border-width . 2)
                       (border-width . 1)
                       (border-color . "lightyellow")
                       (background-color . "lightyellow")
                       (foreground-color . "black")
                       (left-fringe . 0)
                       (right-fringe . 0)
                       (vertical-scroll-bars . nil)
                       (horizontal-scroll-bars . nil)
                       (menu-bar-lines . 0)
                       (tool-bar-lines . 0)
                       (tab-bar-lines . 0)
                       (min-width . t)
                       (min-height . t)
                       (no-accept-focus . t)
                       (no-focus-on-map . t)
                       (no-other-frame . t)
                       (no-other-window . t)
                       (no-delete-other-windows . t)
                       (unsplittable . t)
                       (undecorated . t)
                       (cursor-type . nil)
                       (no-special-glyphs . t)
                       (desktop-dont-save . t)
                       (tooltip . t)))
      (unless (assq (car default) params)
        (push default params)))
    (setq params (pwayl--tip-put 'parent-frame parent params))
    (setq params (pwayl--tip-put 'override-redirect t params))
    (setq params (pwayl--tip-put 'visibility nil params))
    (setq params (pwayl--tip-put 'minibuffer nil params))
    (setq params (pwayl--tip-put 'width cols params))
    (setq params (pwayl--tip-put 'height rows params))
    (setq params (pwayl--tip-put 'left x params))
    (setq params (pwayl--tip-put 'top y params))
    (unless (assq 'font params)
      (let ((font (pwayl--frame-font-object parent)))
        (when font
          (push (cons 'font font) params))))
    params))

(defun x-hide-tip ()
  "Hide the current Wayland tooltip frame, if any.
Value is t if a tooltip was open, nil otherwise.  The tooltip frame
is made invisible rather than deleted, so the next `x-show-tip' can
reuse it."
  (when pwayl-tip-timer
    (cancel-timer pwayl-tip-timer)
    (setq pwayl-tip-timer nil))
  (if (and (framep pwayl-tip-frame) (frame-live-p pwayl-tip-frame))
      (when (frame-visible-p pwayl-tip-frame)
        (make-frame-invisible pwayl-tip-frame)
        t)
    (setq pwayl-tip-frame nil
          pwayl-tip--last-parent nil
          pwayl-tip--last-parms nil
          pwayl-tip--last-font nil)
    nil))

(defun x-show-tip (string &optional frame parms timeout dx dy)
  "Show STRING in a Wayland tooltip popup on FRAME.
This is an internal function; Lisp code should call `tooltip-show'."
  (unless (stringp string)
    (signal 'wrong-type-argument (list 'stringp string)))
  (when (= (length string) 0)
    (setq string " "))
  (setq frame (or frame (selected-frame)))
  (unless (and (frame-live-p frame)
               (eq (window-system frame) 'pwayl))
    (error "Not a live Wayland frame"))
  (setq parms (copy-sequence parms))
  (setq timeout (or timeout
                    (and (boundp 'tooltip-hide-delay)
                         tooltip-hide-delay)
                    10))
  (setq dx (or dx 5))
  (setq dy (or dy -10))
  (unless (and (numberp timeout) (>= timeout 0))
    (signal 'wrong-type-argument (list 'natnump timeout)))
  (unless (integerp dx)
    (signal 'wrong-type-argument (list 'integerp dx)))
  (unless (integerp dy)
    (signal 'wrong-type-argument (list 'integerp dy)))
  (x-hide-tip)
  (let* ((size (pwayl--tip-text-size string parms))
         (cols (car size))
         (rows (cdr size))
         (pos (pwayl--tip-position frame parms cols rows dx dy))
         (buffer (pwayl--tip-buffer string))
         (window-min-height 1)
         (window-min-width 1)
         after-make-frame-functions
         (saved-frame (selected-frame))
         (saved-window (selected-window))
         ;; Position and size changes never invalidate a cached
         ;; tooltip frame; other parameter, parent, or parent font
         ;; changes do.
         (compare-parms (pwayl--tip-delete
                         '(left top right bottom width height)
                         (copy-sequence parms)))
         ;; When the caller gives no font, the tooltip frame inherits
         ;; the parent's realized font, so that font is part of the
         ;; reuse key; an explicit font parameter is already covered
         ;; by COMPARE-PARMS.
         (font (and (not (assq 'font parms))
                    (pwayl--frame-font-object frame))))
    (if (and (framep pwayl-tip-frame)
             (frame-live-p pwayl-tip-frame)
             (eq frame pwayl-tip--last-parent)
             (equal compare-parms pwayl-tip--last-parms)
             (equal font pwayl-tip--last-font))
        ;; Reuse the cached tooltip frame; resizing and moving an
        ;; invisible frame is much cheaper than a fresh frame with its
        ;; own surface, GL context and configure round-trip.
        (modify-frame-parameters pwayl-tip-frame
                                 `((width . ,cols)
                                   (height . ,rows)
                                   (left . ,(car pos))
                                   (top . ,(cdr pos))))
      (when (and (framep pwayl-tip-frame) (frame-live-p pwayl-tip-frame))
        (delete-frame pwayl-tip-frame t))
      ;; Create the frame directly rather than via `make-frame': the
      ;; frame is marked as a tooltip from birth (the `tooltip'
      ;; parameter), and `make-frame's command-level setup would
      ;; select it, which is an error for tooltip frames.
      (setq pwayl-tip-frame
            (x-create-frame-with-faces
             (pwayl--tip-frame-parameters
              frame parms cols rows (car pos) (cdr pos))))
      (pwayl-mark-tooltip-frame pwayl-tip-frame)
      (setq pwayl-tip--last-parent frame
            pwayl-tip--last-parms compare-parms
            pwayl-tip--last-font font))
    (let ((window (frame-root-window pwayl-tip-frame)))
      (set-window-buffer window buffer)
      (set-window-dedicated-p window t))
    (make-frame-visible pwayl-tip-frame)
    (when (frame-live-p saved-frame)
      (select-frame saved-frame)
      (when (window-live-p saved-window)
        (select-window saved-window t)))
    (setq pwayl-tip-timer
          (run-with-timer timeout nil #'x-hide-tip))
    nil))

;;;; Popup menus and dialogs.

(defvar pwayl--menu-active nil
  "Non-nil while a Wayland popup menu or dialog is active.")

(unless (fboundp 'menu-or-popup-active-p)
  (defun menu-or-popup-active-p ()
    "Return non-nil if a Wayland popup menu or dialog is active."
    pwayl--menu-active))

(defun pwayl--menu-buffer ()
  "Return a new internal Wayland popup menu buffer.
Each menu level needs its own buffer; cascading submenus display
concurrently with their parents.  The caller kills the buffer."
  (with-current-buffer (generate-new-buffer " *pwayl-menu*")
    (dolist (var '((mode-line-format . nil)
                   (header-line-format . nil)
                   (tab-line-format . nil)
                   (tab-bar-format . nil)
                   (frame-title-format . "")
                   (truncate-lines . t)
                   (cursor-in-non-selected-windows . nil)
                   (cursor-type . nil)
                   (show-trailing-whitespace . nil)
                   (display-line-numbers . nil)
                   (left-fringe-width . 0)
                   (right-fringe-width . 0)
                   (left-margin-width . 0)
                   (right-margin-width . 0)
                   (fringes-outside-margins . nil)
                   (buffer-read-only . t)))
      (set (make-local-variable (car var)) (cdr var)))
    (use-local-map (make-sparse-keymap))
    (current-buffer)))

(defun pwayl--menu-row-enabled-p (row)
  "Return non-nil if ROW is an enabled selectable menu row."
  (and (eq (plist-get row :kind) 'item)
       (plist-get row :enabled)
       (integerp (plist-get row :id))))

(defconst pwayl--menu-max-width 120)

(defconst pwayl--menu-horizontal-padding 2)

(defconst pwayl--menu-indicator-column-width 2)

(defconst pwayl--menu-submenu-column-width 2)

(defconst pwayl--menu-max-key-width 32)

(defconst pwayl--menu-internal-border-width 2)

(defconst pwayl--menu-child-frame-border-width 2)

(defconst pwayl--menu-border-width 1)

(defconst pwayl--menu-submenu-cancel (make-symbol "pwayl-menu-cancel")
  "Internal marker for a submenu dismissed without a selection.")

(defun pwayl--menu-pad-string (string width)
  "Return STRING truncated or padded to display WIDTH."
  (truncate-string-to-width (or string "") width 0 ?\s))

(defun pwayl--menu-sanitize-label (string)
  "Return STRING with control characters replaced by spaces.
Return nil if STRING is not a string.  A newline in a label would
produce two buffer lines for one menu row, desynchronizing the
line-based hit-testing and partial re-rendering; a TAB would throw
off the column-based padding."
  (when (stringp string)
    (if (string-match-p "[\0-\37\177]" string)
        (replace-regexp-in-string "[\0-\37\177]" " " string)
      string)))

(defun pwayl--menu-entry-label (entry)
  "Return ENTRY's display label, including submenu indentation."
  (concat (make-string (* 2 (max 0 (or (plist-get entry :indent) 0))) ?\s)
          (or (plist-get entry :label) "")))

(defun pwayl--menu-indicator (row)
  "Return the check/radio indicator for ROW."
  (pcase (plist-get row :button)
    ('toggle (if (plist-get row :selected) "✓" ""))
    ('radio (if (plist-get row :selected) "•" ""))
    (_ "")))

(defun pwayl--menu-format-item (row width label-width key-width)
  "Return formatted menu ROW at WIDTH.
LABEL-WIDTH and KEY-WIDTH are display-column widths."
  (let* ((padding (make-string pwayl--menu-horizontal-padding ?\s))
         (indicator
          (pwayl--menu-pad-string
           (pwayl--menu-indicator row)
           pwayl--menu-indicator-column-width))
         (label (pwayl--menu-pad-string (plist-get row :label)
                                          label-width))
         (key (and (> key-width 0)
                   (pwayl--menu-pad-string (plist-get row :key)
                                             key-width)))
         (submenu (pwayl--menu-pad-string
                   (if (plist-get row :submenu) "›" "")
                   (1- pwayl--menu-submenu-column-width)))
         (text (concat padding
                       indicator
                       label
                       (and key (concat "  " key))
                       " "
                       submenu
                       padding)))
    (pwayl--menu-pad-string text width)))

(defun pwayl--menu-format-caption (row width)
  "Return formatted title or pane ROW at WIDTH."
  (pwayl--menu-pad-string
   (concat (make-string pwayl--menu-horizontal-padding ?\s)
           (or (plist-get row :text) ""))
   width))

(defun pwayl--menu-entry-indent (entry)
  "Return ENTRY's model indentation depth."
  (max 0 (or (plist-get entry :indent) 0)))

(defun pwayl--menu-copy-entry-for-depth (entry depth)
  "Return a copy of ENTRY with indentation relative to DEPTH."
  (let ((copy (copy-sequence entry)))
    (plist-put copy :indent
               (max 0 (- (pwayl--menu-entry-indent entry) depth)))
    copy))

(defun pwayl--menu-parse-level (entries depth)
  "Parse menu ENTRIES at indentation DEPTH.
Return (NODES . REST), where REST starts at the first entry outside
this level."
  (let (nodes)
    (while (and entries
                (>= (pwayl--menu-entry-indent (car entries)) depth))
      (if (> (pwayl--menu-entry-indent (car entries)) depth)
          (setq entries (cdr (pwayl--menu-parse-level
                              entries
                              (pwayl--menu-entry-indent (car entries)))))
        (let* ((entry (car entries))
               (node (pwayl--menu-copy-entry-for-depth entry depth))
               (rest (cdr entries)))
          (when (and rest
                     (> (pwayl--menu-entry-indent (car rest)) depth))
            (let* ((parsed (pwayl--menu-parse-level
                            rest (pwayl--menu-entry-indent (car rest))))
                   (children (car parsed)))
              (setq rest (cdr parsed))
              ;; Keep the entry's own enable state: a disabled submenu
              ;; parent must stay disabled and unopenable.
              (when children
                (plist-put node :submenu children))))
          (push node nodes)
          (setq entries rest))))
    (cons (nreverse nodes) entries)))

(defun pwayl--menu-normalize-model (model)
  "Return MODEL as a nested menu model."
  (if (catch 'found
        (dolist (entry model)
          (when (plist-member entry :submenu)
            (throw 'found t))))
      model
    (car (pwayl--menu-parse-level model 0))))

(defun pwayl--menu-build-rows (title model)
  "Return (ROWS WIDTH) for Wayland popup menu TITLE and MODEL.
ROWS is a vector of row plists.  WIDTH is the clipped display width."
  (let ((rows nil))
    (when (and (stringp title) (> (length title) 0))
      (push (list :kind 'title :text (pwayl--menu-sanitize-label title)
                  :enabled nil)
            rows)
      (push (list :kind 'separator :text "-" :enabled nil) rows))
    (dolist (entry model)
      (pcase (plist-get entry :kind)
        ('pane
         (let ((label (plist-get entry :label)))
           (when (and (stringp label) (> (length label) 0))
             (push (list :kind 'pane
                         :text (pwayl--menu-sanitize-label label)
                         :enabled nil)
                   rows))))
        ('separator
         (push (list :kind 'separator :text "-" :enabled nil) rows))
        ('item
         (let ((submenu (plist-get entry :submenu)))
           (push (list :kind 'item
                       :id (plist-get entry :id)
                       :label (pwayl--menu-sanitize-label
                               (pwayl--menu-entry-label entry))
                       :key (pwayl--menu-sanitize-label
                             (plist-get entry :key))
                       :help (plist-get entry :help)
                       :button (plist-get entry :button)
                       :selected (plist-get entry :selected)
                       :enabled (plist-get entry :enabled)
                       :submenu submenu)
                 rows)))))
    (setq rows (nreverse rows))
    (let* ((labels (delq nil
                         (mapcar (lambda (row)
                                   (and (eq (plist-get row :kind) 'item)
                                        (string-width
                                         (plist-get row :label))))
                                 rows)))
           (keys (delq nil
                       (mapcar (lambda (row)
                                 (let ((key (plist-get row :key)))
                                   (and (eq (plist-get row :kind) 'item)
                                        (stringp key)
                                        (> (length key) 0)
                                        (string-width key))))
                               rows)))
           (captions (delq nil
                           (mapcar (lambda (row)
                                     (and (memq (plist-get row :kind)
                                                '(title pane))
                                          (+ (* 2 pwayl--menu-horizontal-padding)
                                             (string-width
                                              (plist-get row :text)))))
                                   rows)))
           (key-width (min pwayl--menu-max-key-width
                           (if keys (apply #'max keys) 0)))
           (key-column-width (if (> key-width 0) (+ 2 key-width) 0))
           (fixed-width (+ (* 2 pwayl--menu-horizontal-padding)
                           pwayl--menu-indicator-column-width
                           key-column-width
                           pwayl--menu-submenu-column-width))
           (label-width (max 1 (min (if labels (apply #'max labels) 1)
                                    (- pwayl--menu-max-width
                                       fixed-width))))
           (item-width (+ fixed-width label-width))
           (caption-width (if captions (apply #'max captions) 1))
           (width (max 1 (min pwayl--menu-max-width
                              (max item-width caption-width)))))
      (setq rows
            (mapcar (lambda (row)
                      (setq row (copy-sequence row))
                      (plist-put
                       row :text
                       (pcase (plist-get row :kind)
                         ('item (pwayl--menu-format-item
                                 row width label-width key-width))
                         ((or 'title 'pane)
                          (pwayl--menu-format-caption row width))
                         ('separator (make-string width ?\s))
                         (_ (pwayl--menu-pad-string
                             (plist-get row :text) width)))))
                    rows))
      (list (vconcat rows) width))))

(defvar-local pwayl--menu-render-state nil
  "The (ROWS WIDTH OFFSET VISIBLE-ROWS SELECTED) last rendered here.")

(defun pwayl--menu-row-string (rows index width selected)
  "Return the rendered menu line for ROWS at INDEX.
WIDTH is the display width; SELECTED is the highlighted row index."
  (let* ((row (aref rows index))
         (enabled (pwayl--menu-row-enabled-p row))
         (kind (plist-get row :kind))
         (face (cond ((and enabled (eq index selected))
                      'highlight)
                     ((eq kind 'title)
                      'bold)
                     ((eq kind 'pane)
                      'bold)
                     ((eq kind 'separator)
                      '(:inherit shadow :strike-through t))
                     ((not enabled)
                      'shadow)
                     (t
                      'default))))
    (propertize
     (truncate-string-to-width (plist-get row :text) width 0 ?\s)
     'face face
     'pwayl-menu-row index
     'pwayl-menu-id (plist-get row :id))))

(defun pwayl--menu-render (buffer rows width selected
                                    &optional offset visible-rows)
  "Render ROWS into BUFFER, highlighting SELECTED.
OFFSET is the first row to display.  VISIBLE-ROWS is the number
of rows to display.  When only the selection changed since the
last render into BUFFER, re-render just the two affected lines."
  (with-current-buffer buffer
    (let* ((offset (or offset 0))
           (visible-rows (or visible-rows (length rows)))
           (inhibit-read-only t)
           (inhibit-modification-hooks t)
           (state pwayl--menu-render-state))
      (if (and state
               (eq (nth 0 state) rows)
               (equal (nth 1 state) width)
               (equal (nth 2 state) offset)
               (equal (nth 3 state) visible-rows))
          ;; Same rows and viewport: restyle the previously selected
          ;; and the newly selected lines only.
          (dolist (index (list (nth 4 state) selected))
            (when (and (integerp index)
                       (<= offset index)
                       (< index (+ offset visible-rows)))
              (goto-char (point-min))
              (forward-line (- index offset))
              (delete-region (point) (line-end-position))
              (insert (pwayl--menu-row-string rows index width selected))))
        (erase-buffer)
        (cl-loop for index from offset below (+ offset visible-rows)
                 do (insert (pwayl--menu-row-string rows index width
                                                      selected))
                 do (insert "\n")))
      (setq pwayl--menu-render-state
            (list rows width offset visible-rows selected))
      (goto-char (point-min))
      (set-buffer-modified-p nil))))

(defun pwayl--menu-first-enabled (rows)
  "Return the first enabled row index in ROWS, or nil."
  (cl-loop for row across rows
           for index from 0
           when (pwayl--menu-row-enabled-p row)
           return index))

(defun pwayl--menu-next-enabled (rows selected delta)
  "Return the next enabled ROWS index after SELECTED moving DELTA."
  (let* ((len (length rows))
         (index (if (integerp selected)
                    selected
                  (if (> delta 0) -1 len))))
    (when (> len 0)
      (catch 'found
        (dotimes (_ len)
          (setq index (mod (+ index delta) len))
          (when (pwayl--menu-row-enabled-p (aref rows index))
            (throw 'found index)))
        selected))))

(defun pwayl--menu-first-enabled-from (rows selected delta)
  "Return the first enabled row from SELECTED moving DELTA.
The search includes SELECTED."
  (let ((len (length rows))
        (index selected))
    (when (and (integerp selected) (> len 0))
      (catch 'found
        (dotimes (_ len)
          (when (and (<= 0 index) (< index len)
                     (pwayl--menu-row-enabled-p (aref rows index)))
            (throw 'found index))
          (setq index (+ index delta)))
        selected))))

(defun pwayl--menu-clamp-scroll (rows visible-rows selected offset)
  "Return a scroll OFFSET that keeps SELECTED visible in ROWS."
  (let* ((max-offset (max 0 (- (length rows) visible-rows)))
         (offset (max 0 (min (or offset 0) max-offset))))
    (cond
     ((not (integerp selected))
      offset)
     ((< selected offset)
      (max 0 (min selected max-offset)))
     ((>= selected (+ offset visible-rows))
      (max 0 (min (1+ (- selected visible-rows)) max-offset)))
     (t offset))))

(defun pwayl--menu-row-help (rows selected)
  "Return help text for ROWS at SELECTED, or nil."
  (when (and (integerp selected)
             (<= 0 selected)
             (< selected (length rows)))
    (let ((help (plist-get (aref rows selected) :help)))
      (and (stringp help)
           (> (length help) 0)
           help))))

(defun pwayl--menu-row-anchor (menu-frame selected offset visible-rows)
  "Return a root-frame anchor rectangle for SELECTED in MENU-FRAME.
The return value is (ROOT LEFT TOP RIGHT BOTTOM), or nil."
  (when (and (integerp selected)
             (integerp offset)
             (<= offset selected)
             (< selected (+ offset visible-rows)))
    (pcase-let* ((`(,root ,menu-x ,menu-y)
                  (pwayl--menu-root-frame-position menu-frame))
                 (visible-row (- selected offset))
                 (top (+ menu-y (* visible-row
                                   (frame-char-height menu-frame))))
                 (bottom (+ top (frame-char-height menu-frame))))
      (list root
            menu-x
            top
            (+ menu-x (frame-pixel-width menu-frame))
            bottom))))

(defun pwayl--menu-tooltip-parameters ()
  "Return frame parameters for a Wayland menu help tooltip."
  (let ((params (if (boundp 'tooltip-frame-parameters)
                    (copy-sequence tooltip-frame-parameters)
                  nil))
        (fg (ignore-errors (face-attribute 'tooltip :foreground)))
        (bg (ignore-errors (face-attribute 'tooltip :background))))
    (when (stringp fg)
      (setq params (pwayl--tip-put 'foreground-color fg params))
      (setq params (pwayl--tip-put 'border-color fg params)))
    (when (stringp bg)
      (setq params (pwayl--tip-put 'background-color bg params)))
    params))

(defun pwayl--menu-show-help-tooltip (help anchor)
  "Show HELP in a tooltip anchored to ANCHOR."
  (pcase-let* ((`(,root ,left ,top ,right ,bottom) anchor)
               (text (substitute-command-keys help))
               (params (pwayl--menu-tooltip-parameters))
               (size (pwayl--tip-text-size text params))
               (pos (pwayl--tip-position-near-rect
                     root (car size) (cdr size)
                     (list left top right bottom))))
    (add-face-text-property 0 (length text) 'tooltip t text)
    (setq params (pwayl--tip-put 'left (car pos) params))
    (setq params (pwayl--tip-put 'top (cdr pos) params))
    (x-show-tip text root params
                (or (and (boundp 'tooltip-hide-delay)
                         tooltip-hide-delay)
                    10)
                0 0)))

(defun pwayl--menu-display-help (help previous-help &optional anchor)
  "Display HELP if it differs from PREVIOUS-HELP.
Return HELP."
  (unless (equal help previous-help)
    (when (and (bound-and-true-p tooltip-mode)
               (or (not help) (not anchor)))
      (x-hide-tip))
    (cond
     ((and help anchor (bound-and-true-p tooltip-mode))
      (pwayl--menu-show-help-tooltip help anchor))
     ((and (boundp 'show-help-function) show-help-function)
      (funcall show-help-function help))
     (t
      (let ((message-log-max nil))
        (if help
            (message "%s" (substitute-command-keys help))
          (message nil))))))
  help)

(defun pwayl--menu-bar-items ()
  "Return visible menu-bar items as (KEY START END) entries.
START and END are in text columns."
  (let ((column 0)
        keys-seen
        items)
    (dolist (entry (cdr (menu-bar-keymap)))
      (let ((key (car-safe entry))
            (binding (cdr-safe entry)))
        (unless (memq key keys-seen)
          (push key keys-seen)
          (pcase binding
            ;; Entries with a dynamic (non-string) item name are
            ;; skipped: `parse_menu_item' evaluates those, which this
            ;; mirror cannot safely do.
            ((or `(,(and (pred stringp) name) . ,_)
                 `(menu-item ,(and (pred stringp) name) ,_cmd
                             . ,(and props
                                     (guard (let ((visible
                                                   (plist-get props :visible)))
                                              (or (null visible)
                                                  (eval visible)))))))
             ;; Mirror display_menu_bar's layout: `display_string'
             ;; advances each item by a field width of SCHARS + 1
             ;; columns, or by the label's display width when that is
             ;; wider, i.e. wide-character labels get no trailing gap.
             (let ((start column)
                   (advance (max (string-width name) (1+ (length name)))))
               (setq column (+ column advance))
               (push (list key start (1- column)) items)))))))
    (nreverse items)))

(defun pwayl--menu-bar-neighbor-position (frame x delta)
  "Return the menu-bar position next to X in FRAME by DELTA.
The return value is a cons of frame-relative pixel coordinates."
  (let* ((char-width (max 1 (frame-char-width frame)))
         (column (/ (max 0 x) char-width))
         (items (pwayl--menu-bar-items))
         (len (length items)))
    (when (> len 0)
      (let ((index 0)
            found)
        (while (and (< index len) (not found))
          (pcase-let ((`(,_key ,start ,end) (nth index items)))
            (when (and (<= start column) (<= column end))
              (setq found t)))
          (unless found
            (setq index (1+ index))))
        (unless found
          (setq index 0))
        (let ((target (nth (mod (+ index delta) len) items)))
          (cons (* (cadr target) char-width) 0))))))

(defun pwayl--menu-row-id (rows selected)
  "Return the menu item id for ROWS at SELECTED, or nil."
  (when (and (integerp selected)
             (<= 0 selected)
             (< selected (length rows)))
    (let ((row (aref rows selected)))
      (and (pwayl--menu-row-enabled-p row)
           (not (plist-get row :submenu))
           (plist-get row :id)))))

(defun pwayl--menu-row-submenu (rows selected)
  "Return the submenu model for ROWS at SELECTED, or nil.
Disabled rows never open their submenus."
  (when (and (integerp selected)
             (<= 0 selected)
             (< selected (length rows)))
    (let ((row (aref rows selected)))
      (and (pwayl--menu-row-enabled-p row)
           (plist-get row :submenu)))))

(defconst pwayl--menu-button-events
  '(mouse-1 mouse-2 mouse-3)
  "Basic mouse button event types tracked by Wayland popup menus.
`event-basic-type' strips the down/drag/click modifiers, so both
presses and releases of these buttons report one of these types;
`event-modifiers' tells them apart.")

(defconst pwayl--menu-release-activation-delay 0.3
  "Seconds before the menu-opening press's release can select.
The button release that ends the gesture that opened the menu tree
selects the enabled row it lands on only when at least this much
time has passed since the first menu was shown (a deliberate
press-hold-drag-release); an earlier release is the second half of
a simple click and is consumed, as in GTK's menu shell.")

(defvar pwayl--menu-open-time nil
  "The time the outermost live Wayland popup menu was shown, or nil.
Submenu levels inherit the outer menu's time: the release
activation delay is measured from the start of the whole gesture.")

(defconst pwayl--menu-posn-area-prefixes
  '(menu-bar tab-bar tool-bar tab-line header-line mode-line
    vertical-line left-fringe right-fringe left-margin right-margin
    vertical-scroll-bar horizontal-scroll-bar right-divider
    bottom-divider)
  "Posn-area symbols `read-event' yields before a special-area click.
A mouse event whose position lies in one of these frame areas is
delivered as two reads: the area symbol first, then the mouse event
itself.  The menu loop must not mistake the prefix for dismissing
keyboard input; the mouse event that follows is dispatched
normally.")

(defconst pwayl--menu-wheel-events
  '(wheel-up wheel-down)
  "Mouse wheel events tracked by Wayland popup menus.")

(defun pwayl--menu-event-frame (event)
  "Return the frame EVENT occurred on, or nil."
  (let* ((pos (event-start event))
         (window (and (consp pos) (posn-window pos))))
    (cond ((windowp window) (window-frame window))
          ((framep window) window))))

(defun pwayl--menu-ancestor-menu-frame-p (frame menu-frame)
  "Return non-nil if FRAME is an ancestor popup menu frame of MENU-FRAME.
Only frames marked with the `pwayl-menu' parameter count: other
override-redirect frames (tooltips, posframe-style child frames)
are not menu levels, even when they are ancestors of MENU-FRAME."
  (and (framep frame)
       (let ((parent (frame-parameter menu-frame 'parent-frame))
             found)
         (while (and (framep parent) (frame-live-p parent)
                     (frame-parameter parent 'pwayl-menu)
                     (not found))
           (if (eq parent frame)
               (setq found t)
             (setq parent (frame-parameter parent 'parent-frame))))
         found)))

(defun pwayl--menu-event-row (event menu-frame rows &optional end-position
                                      offset visible-rows)
  "Return the menu row in ROWS targeted by EVENT on MENU-FRAME."
  (let* ((pos (if end-position (event-end event) (event-start event)))
         (window (and (consp pos) (posn-window pos)))
         (frame (cond ((windowp window) (window-frame window))
                      ((framep window) window)))
         (visible-row (and (eq frame menu-frame)
                           (cdr (posn-col-row pos t))))
         (row (and (integerp visible-row)
                   (+ (or offset 0) visible-row))))
    (and (integerp row)
         (<= 0 visible-row)
         (< visible-row (or visible-rows (length rows)))
         (< row (length rows))
         row)))

(defun pwayl--menu-color (face attribute frame fallback)
  "Return FACE ATTRIBUTE on FRAME, or FALLBACK."
  (let ((color (face-attribute face attribute frame t)))
    (if (stringp color) color fallback)))

(defun pwayl--menu-face-colors (frame)
  "Return effective menu face colors for FRAME as (FOREGROUND . BACKGROUND)."
  (let* ((default-fg (pwayl--menu-color
                      'default :foreground frame "black"))
         (default-bg (pwayl--menu-color
                      'default :background frame "white"))
         (menu-fg (pwayl--menu-color
                   'menu :foreground frame default-fg))
         (menu-bg (pwayl--menu-color
                   'menu :background frame default-bg)))
    (if (face-inverse-video-p 'menu frame t)
        (cons menu-bg menu-fg)
      (cons menu-fg menu-bg))))

(defun pwayl--menu-root-frame-position (frame)
  "Return (ROOT X Y) for FRAME relative to ROOT.
ROOT is the nearest non-popup parent frame.  X and Y are FRAME's
origin in ROOT coordinates."
  (let ((root frame)
        (x 0)
        (y 0)
        parent)
    (while (and (frame-parameter root 'override-redirect)
                (setq parent (frame-parameter root 'parent-frame))
                (frame-live-p parent))
      (setq x (+ x (or (frame-parameter root 'left) 0))
            y (+ y (or (frame-parameter root 'top) 0))
            root parent))
    (list root x y)))

(defun pwayl--menu-frame-extra-pixels ()
  "Return the extra pixels around a Wayland popup menu frame."
  (* 2 (+ pwayl--menu-child-frame-border-width
          pwayl--menu-border-width)))

(defun pwayl--menu-border-color (frame)
  "Return a high-contrast border color for a menu on FRAME."
  (pwayl--menu-color 'default :foreground frame "black"))

(defun pwayl--menu-frame-pixel-size (parent cols rows)
  "Return the menu frame pixel size for COLS and ROWS under PARENT."
  (let ((extra (pwayl--menu-frame-extra-pixels)))
    (cons (+ (* cols (frame-char-width parent)) extra)
          (+ (* rows (frame-char-height parent)) extra))))

(defun pwayl--menu-fit-size (parent cols rows)
  "Return (COLS ROWS) capped to the root frame containing PARENT."
  (pcase-let* ((`(,root . ,_) (pwayl--menu-root-frame-position parent))
               (extra (pwayl--menu-frame-extra-pixels))
               (max-cols (max 1 (/ (max 1 (- (frame-pixel-width root) extra))
                                    (frame-char-width parent))))
               (max-rows (max 1 (/ (max 1 (- (frame-pixel-height root) extra))
                                    (frame-char-height parent)))))
    (list (min cols max-cols) (min rows max-rows))))

(defun pwayl--menu-position (parent x y cols rows)
  "Return a parent-relative menu position for PARENT.
X and Y are requested pixels."
  (pcase-let* ((`(,root ,parent-x ,parent-y)
                (pwayl--menu-root-frame-position parent))
               (`(,popup-width . ,popup-height)
                (pwayl--menu-frame-pixel-size parent cols rows))
               (max-x (max 0 (- (frame-pixel-width root) popup-width)))
               (max-y (max 0 (- (frame-pixel-height root) popup-height)))
               (absolute-x (+ parent-x x))
               (absolute-y (+ parent-y y)))
    (cons (- (max 0 (min absolute-x max-x)) parent-x)
          (- (max 0 (min absolute-y max-y)) parent-y))))

(defun pwayl--menu-frame-parameters (parent x y cols rows grab)
  "Return frame parameters for a Wayland popup menu.
GRAB non-nil means request an explicit xdg-popup grab."
  (let* ((colors (pwayl--menu-face-colors parent))
         (menu-fg (car colors))
         (menu-bg (cdr colors))
         (params `((name . "menu")
                   (parent-frame . ,parent)
                   (override-redirect . t)
                   ;; Marks this frame as a popup menu level for
                   ;; `pwayl--menu-ancestor-menu-frame-p'; a plain
                   ;; override-redirect parent is not a menu.
                   (pwayl-menu . t)
                   (pwayl-popup-grab . ,grab)
                   (visibility . nil)
                   (minibuffer . nil)
                   (width . ,cols)
                   (height . ,rows)
                   (left . ,x)
                   (top . ,y)
                   (internal-border-width
                    . ,pwayl--menu-internal-border-width)
                   (child-frame-border-width
                    . ,pwayl--menu-child-frame-border-width)
                   (border-width . ,pwayl--menu-border-width)
                   (border-color . ,(pwayl--menu-border-color parent))
                   (background-color . ,menu-bg)
                   (foreground-color . ,menu-fg)
                   ,@(let ((font (pwayl--frame-font-object parent)))
                       (and font `((font . ,font))))
                   (left-fringe . 0)
                   (right-fringe . 0)
                   (vertical-scroll-bars . nil)
                   (horizontal-scroll-bars . nil)
                   (menu-bar-lines . 0)
                   (tool-bar-lines . 0)
                   (tab-bar-lines . 0)
                   (min-width . t)
                   (min-height . t)
                   (no-accept-focus . t)
                   (no-focus-on-map . t)
                   (no-other-frame . t)
                   (no-other-window . t)
                   (no-delete-other-windows . t)
                   (unsplittable . t)
                   (undecorated . t)
                   (cursor-type . nil)
                   (no-special-glyphs . t)
                   (desktop-dont-save . t))))
    params))

(defun pwayl--menu-open-submenu (menu-frame rows selected for-click
                                              &optional offset)
  "Open ROWS' SELECTED submenu next to MENU-FRAME.
Return the selected leaf item id, `pwayl--menu-submenu-cancel',
or nil if SELECTED has no submenu."
  (let ((submenu (pwayl--menu-row-submenu rows selected)))
    (when submenu
      (or (pwayl--menu-show
           menu-frame
           (frame-pixel-width menu-frame)
           (* (- selected (or offset 0)) (frame-char-height menu-frame))
           nil submenu for-click nil t)
          pwayl--menu-submenu-cancel))))

(defun pwayl--menu-read-selection (menu-frame buffer rows width selected
                                                visible-rows
                                                &optional for-click
                                                kbd-navigation menu-bar-frame
                                                menu-bar-x submenu-p)
  "Read a menu selection from MENU-FRAME.
BUFFER contains ROWS rendered at WIDTH.  SELECTED is the initial row."
  (let ((ignore-button-release for-click)
        (offset 0)
        last-help)
    (cl-labels
        ((render
          ()
          (setq offset (pwayl--menu-clamp-scroll rows visible-rows
                                                   selected offset))
          (pwayl--menu-render buffer rows width selected offset visible-rows)
          (setq last-help
                (pwayl--menu-display-help
                 (pwayl--menu-row-help rows selected)
                 last-help
                 (pwayl--menu-row-anchor menu-frame selected
                                           offset visible-rows))))
         (menu-bar-neighbor
          (delta)
          (and menu-bar-frame
               (pwayl--menu-bar-neighbor-position
                menu-bar-frame menu-bar-x delta)))
         (select-next
          (delta)
          (setq selected (pwayl--menu-next-enabled rows selected delta))
          (render))
         (select-page
          (delta)
          ;; Clamp at the menu edges instead of wrapping around:
          ;; `pwayl--menu-next-enabled' wraps, so stop as soon as a
          ;; step moves against DELTA's direction.
          (cl-loop repeat visible-rows
                   for next = (pwayl--menu-next-enabled rows selected delta)
                   while (and (integerp next)
                              (if (> delta 0)
                                  (> next (or selected -1))
                                (< next (or selected (length rows)))))
                   do (setq selected next))
          (render))
         (open-submenu
          (row)
          (let ((choice (pwayl--menu-open-submenu
                         menu-frame rows row for-click offset)))
            (cond
             ((eq choice pwayl--menu-submenu-cancel)
              (render)
              choice)
             (choice
              choice)
             (t nil)))))
      (unwind-protect
          (progn
            (render)
            (track-mouse
              (catch 'done
                (while t
                  ;; The menu frame can die at any time (xdg_popup
                  ;; popup_done handling deletes it inside read-event);
                  ;; never keep polling a dead frame.
                  (unless (frame-live-p menu-frame)
                    (throw 'done nil))
                  (let* ((event (read-event))
                         (basic (event-basic-type event))
                         (modifiers (event-modifiers event)))
                    (unless (frame-live-p menu-frame)
                      (throw 'done nil))
                    (cond
                     ((and kbd-navigation
                           (or (eq basic 'left) (eq event ?\C-b)))
                      (throw 'done (menu-bar-neighbor -1)))
                     ((and kbd-navigation
                           (or (eq basic 'right) (eq event ?\C-f)))
                      (throw 'done (menu-bar-neighbor 1)))
                     ((or (eq basic 'left) (eq event ?\C-b))
                      (if submenu-p
                          (throw 'done nil)
                        (select-next -1)))
                     ((or (eq basic 'up) (eq event ?\C-p))
                      (select-next -1))
                     ((or (eq basic 'right) (eq event ?\C-f))
                      (let ((choice (open-submenu selected)))
                        (cond
                         ((eq choice pwayl--menu-submenu-cancel)
                          nil)
                         (choice
                          (throw 'done choice))
                         (t
                          (select-next 1)))))
                     ((or (memq basic '(down tab)) (eq event ?\C-n))
                      (select-next 1))
                     ((eq basic 'prior)
                      (select-page -1))
                     ((eq basic 'next)
                      (select-page 1))
                     ((eq basic 'home)
                      (setq selected (pwayl--menu-first-enabled-from
                                      rows 0 1))
                      (render))
                     ((eq basic 'end)
                      (setq selected (pwayl--menu-first-enabled-from
                                      rows (1- (length rows)) -1))
                      (render))
                     ((memq basic pwayl--menu-wheel-events)
                      (select-next (if (eq basic 'wheel-up) -1 1)))
                     ((or (memq basic '(return kp-enter))
                          (memq event '(?\r ?\n)))
                      (let ((choice (open-submenu selected)))
                        (cond
                         ((eq choice pwayl--menu-submenu-cancel)
                          nil)
                         ((or choice
                              (setq choice (pwayl--menu-row-id
                                            rows selected)))
                          (throw 'done choice)))))
                     ((or (eq basic 'escape) (memq event '(?\e ?\C-g)))
                      (throw 'done nil))
                     ((and (memq basic pwayl--menu-button-events)
                           (memq 'down modifiers))
                      ;; Button press: highlight the pressed row; the
                      ;; matching release does the selecting.
                      (setq ignore-button-release nil)
                      (let ((row (pwayl--menu-event-row
                                  event menu-frame rows nil
                                  offset visible-rows)))
                        (when (and row (pwayl--menu-row-enabled-p
                                        (aref rows row))
                                   (not (eq row selected)))
                          (setq selected row)
                          (render))))
                     ((memq basic pwayl--menu-button-events)
                      ;; Button release; a drag reports the button-up
                      ;; position in `event-end'.
                      (let* ((row (pwayl--menu-event-row
                                   event menu-frame rows
                                   (memq 'drag modifiers)
                                   offset visible-rows))
                             (enabled (and row (pwayl--menu-row-enabled-p
                                               (aref rows row))))
                             ;; The release ending the gesture that
                             ;; opened the menu selects the enabled row
                             ;; it lands on only after the activation
                             ;; delay (press-hold-drag-release); an
                             ;; earlier release is the second half of
                             ;; the opening click and is consumed
                             ;; without selecting or dismissing.
                             (swallow
                              (and ignore-button-release
                                   (or (not enabled)
                                       (not (time-less-p
                                             pwayl--menu-release-activation-delay
                                             (time-subtract
                                              nil pwayl--menu-open-time)))))))
                        (setq ignore-button-release nil)
                        (cond
                         (swallow nil)
                         (row
                          (when enabled
                            (let ((choice (open-submenu row)))
                              (cond
                               ((eq choice pwayl--menu-submenu-cancel)
                                nil)
                               ((or choice
                                    (setq choice (pwayl--menu-row-id
                                                  rows row)))
                                (throw 'done choice))))))
                         (t
                          ;; Release outside the menu: dismiss it.
                          ;; Submenus re-post the event so every
                          ;; ancestor level dismisses too, like the
                          ;; motion cascade below; the outermost level
                          ;; consumes the event.
                          (when submenu-p
                            (push event unread-command-events))
                          (throw 'done nil)))))
                     ((and submenu-p
                           (mouse-movement-p event)
                           (pwayl--menu-ancestor-menu-frame-p
                            (pwayl--menu-event-frame event) menu-frame))
                      ;; The pointer moved back over an ancestor menu:
                      ;; close this submenu and let the ancestor's loop
                      ;; handle the motion event.  The nil return is
                      ;; mapped to `pwayl--menu-submenu-cancel' by
                      ;; `pwayl--menu-open-submenu'.
                      (push event unread-command-events)
                      (throw 'done nil))
                     ((mouse-movement-p event)
                      (let ((row (pwayl--menu-event-row
                                  event menu-frame rows nil
                                  offset visible-rows)))
                        (when (and row (pwayl--menu-row-enabled-p
                                        (aref rows row))
                                   (not (eq row selected)))
                          (setq selected row)
                          (render)
                          (let ((choice (open-submenu selected)))
                            (when (and choice
                                       (not (eq choice
                                                pwayl--menu-submenu-cancel)))
                              (throw 'done choice))))))
                     ((eq basic 'switch-frame)
                      ;; The user switched frames: dismiss the menu and
                      ;; let the command loop see the event.
                      (push event unread-command-events)
                      (throw 'done nil))
                     ((or (integerp event)
                          (and event (symbolp event)
                               (not (memq event
                                          pwayl--menu-posn-area-prefixes))))
                      ;; Any other keyboard input dismisses the menu,
                      ;; like the tty menu driver: `x-popup-menu'
                      ;; documents that getting rid of the menu with
                      ;; keyboard input normally results in a quit,
                      ;; which the C caller signals for non-click
                      ;; menus.  Submenus re-post the event so the
                      ;; whole tree dismisses; the outermost level
                      ;; consumes the key.
                      (when submenu-p
                        (push event unread-command-events))
                      (throw 'done nil))))))))
        (setq last-help (pwayl--menu-display-help nil last-help))))))

(defun pwayl--menu-show (frame x y title model for-click
                                 &optional kbd-navigation submenu-p)
  "Show a Wayland popup menu on FRAME at X/Y using MODEL.
Return the selected model id, or nil.  FOR-CLICK is non-nil when
the popup originated from a mouse click.  KBD-NAVIGATION non-nil
means left/right should switch between menu-bar menus.  SUBMENU-P
non-nil means this level is a cascaded submenu of the popup menu
FRAME; only `pwayl--menu-open-submenu' passes it."
  (unless (and (frame-live-p frame)
               (eq (window-system frame) 'pwayl))
    (error "Not a live Wayland frame"))
  (let* ((model (pwayl--menu-normalize-model model))
         (menu (pwayl--menu-build-rows title model))
         (rows (car menu))
         (width (cadr menu))
         ;; SELECTED stays nil when every row is disabled; the menu is
         ;; still displayed so the user can see it and dismiss it.
         (selected (pwayl--menu-first-enabled rows)))
    (if (zerop (length rows))
        nil
      (pcase-let* ((visible-rows (max 1 (min 40 (length rows))))
                   (`(,fit-width ,fit-visible-rows)
                    (pwayl--menu-fit-size frame width visible-rows))
                   (width fit-width)
                   (visible-rows fit-visible-rows)
                   (pos (pwayl--menu-position frame x y width visible-rows))
                   (buffer (pwayl--menu-buffer))
                   (border-color (pwayl--menu-border-color frame))
                   (window-min-height 1)
                   (window-min-width 1)
                   (pwayl--menu-active t)
                   ;; The release activation delay is measured from
                   ;; the start of the whole gesture: submenu levels
                   ;; inherit the outermost menu's open time.
                   (pwayl--menu-open-time
                    (or (and submenu-p pwayl--menu-open-time)
                        (current-time)))
                   (after-make-frame-functions nil)
                   (saved-frame (selected-frame))
                   (saved-window (selected-window))
                   (menu-frame nil))
        (unwind-protect
            (progn
              (setq menu-frame
                    (make-frame
                     (pwayl--menu-frame-parameters
                      frame (car pos) (cdr pos) width visible-rows
                      for-click)))
              (set-face-attribute 'child-frame-border menu-frame
                                  :background border-color)
              (let ((window (frame-root-window menu-frame)))
                (set-window-buffer window buffer)
                (set-window-dedicated-p window t))
              (make-frame-visible menu-frame)
              (when (frame-live-p saved-frame)
                (select-frame saved-frame)
                (when (window-live-p saved-window)
                  (select-window saved-window t)))
              (pwayl--menu-read-selection menu-frame buffer rows width
                                            selected visible-rows
                                            for-click kbd-navigation
                                            frame x submenu-p))
          (when (and (framep menu-frame) (frame-live-p menu-frame))
            (delete-frame menu-frame t))
          (when (buffer-live-p buffer)
            (kill-buffer buffer))
          (when (frame-live-p saved-frame)
            (select-frame saved-frame)
            (when (window-live-p saved-window)
              (select-window saved-window t))))))))

(provide 'pwayl-win)
(provide 'term/pwayl-win)

;;; pwayl-win.el ends here
