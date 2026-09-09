;;; pwayl-win.el --- native Wayland support  -*- lexical-binding: t -*-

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

;; Startup code for the native Wayland window system, and the Lisp side
;; of its selection, drag-and-drop, input method, menu and tooltip
;; support.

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
(declare-function face-inverse-video-p "faces"
                  (face &optional frame inherit))

(defvar pwayl-initialized nil
  "Non-nil if the Wayland window system has been initialized.")

(defun pwayl-suspend-error ()
  "Don't allow suspending if any of the frames are Wayland frames."
  (if (memq 'pwayl (mapcar #'window-system (frame-list)))
      (error "Cannot suspend Emacs while a Wayland GUI frame exists")))

(cl-defmethod window-system-initialization (&context (window-system pwayl)
                                            &optional display)
  "Initialize the native Wayland window system.
WINDOW-SYSTEM is `pwayl'.  DISPLAY is the Wayland display to connect to."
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

  (add-hook 'suspend-hook #'pwayl-suspend-error)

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

;;;; Tooltips.

(defvar pwayl--tip-frame nil
  "The current Wayland tooltip frame, or nil.
The frame is kept (invisible) across tooltips, whatever the value of
`tooltip-reuse-hidden-frame', and reused as long as `pwayl--tip-key'
does not change.")

(defvar pwayl--tip-key nil
  "The (PARENT PARMS FONT SCALE) `pwayl--tip-frame' was created for.
PARMS are the position-independent parameters.  FONT is the font the
frame inherited from PARENT, or nil if PARMS name one.  SCALE is the
display scale the frame was laid out at; `reconsider-frame-fonts'
never reaches a tooltip frame, so a changed scale means a new frame.")

(defvar pwayl--tip-timer nil
  "Timer used to hide the current Wayland tooltip.")

(defun pwayl--frame-font-object (frame)
  "Return the font object of FRAME's default face, or nil."
  (when (frame-live-p frame)
    (let ((font (face-attribute 'default :font frame)))
      (and (fontp font 'font-object) font))))

(defun pwayl--popup-buffer-setup (truncate)
  "Make the current buffer fit for a tooltip or popup menu frame.
TRUNCATE is the value for `truncate-lines'."
  (dolist (var `((mode-line-format . nil)
                 (header-line-format . nil)
                 (tab-line-format . nil)
                 (tab-bar-format . nil)
                 (frame-title-format . "")
                 (truncate-lines . ,truncate)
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
    (set (make-local-variable (car var)) (cdr var))))

(defconst pwayl--popup-frame-parameters
  '((left-fringe . 0)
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
    (desktop-dont-save . t))
  "Frame parameters shared by tooltip and popup menu frames.")

(defun pwayl--restore-selection (frame window)
  "Select FRAME and WINDOW again if they are still live."
  (when (frame-live-p frame)
    (select-frame frame)
    (when (window-live-p window)
      (select-window window t))))

(defun pwayl--tip-buffer (string)
  "Return the Wayland tooltip buffer containing STRING."
  (with-current-buffer (get-buffer-create " *pwayl-tip*")
    (pwayl--popup-buffer-setup nil)
    (use-local-map (make-keymap))
    (let ((inhibit-read-only t)
          (inhibit-modification-hooks t))
      (erase-buffer)
      (insert string)
      (goto-char (point-min)))
    (current-buffer)))

(defun pwayl--tip-parameter-size (parms parameter)
  "Return the positive integer PARAMETER of PARMS, or nil."
  (let ((value (cdr (assq parameter parms))))
    (and (integerp value) (> value 0) value)))

(defun pwayl--tip-max-size (parms)
  "Return the maximum size of a tooltip for PARMS as (COLUMNS . ROWS).
A `width' or `height' in PARMS overrides `x-max-tooltip-size'."
  (let ((max-size (if (and (consp x-max-tooltip-size)
                           (integerp (car x-max-tooltip-size))
                           (integerp (cdr x-max-tooltip-size))
                           (> (car x-max-tooltip-size) 0)
                           (> (cdr x-max-tooltip-size) 0))
                      x-max-tooltip-size
                    '(80 . 40))))
    (cons (or (pwayl--tip-parameter-size parms 'width) (car max-size))
          (or (pwayl--tip-parameter-size parms 'height) (cdr max-size)))))

(defun pwayl--tip-fit (tip parms)
  "Resize the tooltip frame TIP to the text its root window displays.
TIP must have its maximum size, so that the text wraps where it will
be displayed.  A `width' or `height' in PARMS stays as it is."
  (let* ((window (frame-root-window tip))
         (size (window-text-pixel-size window nil nil nil
                                       (window-body-height window t))))
    (set-frame-size tip
                    (if (pwayl--tip-parameter-size parms 'width)
                        (window-body-width window t)
                      (car size))
                    (if (pwayl--tip-parameter-size parms 'height)
                        (window-body-height window t)
                      (cdr size))
                    t)))

(defun pwayl--frame-offset (frame parameter)
  "Return FRAME's `left' or `top' PARAMETER as an integer.
Emacs reports negative positions as (+ N) and right- or bottom-relative
ones as (- N)."
  (pcase (frame-parameter frame parameter)
    ((and (pred integerp) value) value)
    (`(+ ,value) value)
    (`(- ,value) (- value))
    (_ 0)))

(defun pwayl--tip-pointer-position (parent)
  "Return the pointer position in PARENT-relative pixels, or nil.
Like the root coordinates X11 uses to place a tooltip, this also
covers a pointer over a popup child of PARENT, such as a menu."
  (pcase-let ((`(,frame ,x . ,y) (mouse-pixel-position)))
    (when (and (integerp x) (integerp y))
      (catch 'outside
        (while (not (eq frame parent))
          (unless (and (frame-live-p frame)
                       (frame-parameter frame 'parent-frame))
            (throw 'outside nil))
          (setq x (+ x (pwayl--frame-offset frame 'left))
                y (+ y (pwayl--frame-offset frame 'top))
                frame (frame-parameter frame 'parent-frame)))
        (cons x y)))))

(defun pwayl--tip-position (parent parms tip-width tip-height dx dy)
  "Return parent-relative tooltip position for PARENT.
PARMS is the original frame parameter list, TIP-WIDTH and TIP-HEIGHT
are the tooltip's pixel dimensions, and DX/DY are default mouse
offsets."
  (let* ((left (cdr (assq 'left parms)))
         (top (cdr (assq 'top parms)))
         (right (cdr (assq 'right parms)))
         (bottom (cdr (assq 'bottom parms)))
         (pointer (pwayl--tip-pointer-position parent))
         (mouse-x (if pointer (car pointer) 0))
         (mouse-y (if pointer (cdr pointer) 0))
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

(defconst pwayl--tip-default-parameters
  `((name . "tooltip")
    (internal-border-width . 2)
    (border-width . 1)
    (border-color . "lightyellow")
    (background-color . "lightyellow")
    (foreground-color . "black")
    ,@pwayl--popup-frame-parameters
    (tooltip . t))
  "Frame parameters of a tooltip frame that its caller can override.")

(defun pwayl--tip-frame-parameters (parent parms cols rows)
  "Return frame parameters for a tooltip of PARENT.
PARMS are the parameters the caller asked for, and COLS and ROWS the
size of the frame."
  (let* ((parms (seq-remove
                 (lambda (parm)
                   (memq (car parm)
                         '(left top right bottom width height parent-frame
                           override-redirect visibility)))
                 parms))
         (font (and (not (assq 'font parms))
                    (pwayl--frame-font-object parent))))
    `((parent-frame . ,parent)
      (override-redirect . t)
      (visibility . nil)
      (width . ,cols)
      (height . ,rows)
      ,@parms
      ,@(and font `((font . ,font)))
      ,@(seq-remove (lambda (parm) (assq (car parm) parms))
                    pwayl--tip-default-parameters))))

(defun pwayl--hide-tip ()
  "Hide the current Wayland tooltip frame, if any, for `x-hide-tip'.
Value is t if a tooltip was open, nil otherwise.  The tooltip frame
is made invisible rather than deleted, so the next `x-show-tip' can
reuse it."
  (when pwayl--tip-timer
    (cancel-timer pwayl--tip-timer)
    (setq pwayl--tip-timer nil))
  (if (and (framep pwayl--tip-frame) (frame-live-p pwayl--tip-frame))
      (when (frame-visible-p pwayl--tip-frame)
        (make-frame-invisible pwayl--tip-frame)
        t)
    (setq pwayl--tip-frame nil
          pwayl--tip-key nil)
    nil))

(defun pwayl--show-tip (string frame parms timeout dx dy)
  "Show STRING in a Wayland tooltip frame, for `x-show-tip'.
FRAME, PARMS, TIMEOUT, DX and DY are as for `x-show-tip'."
  (unless (stringp string)
    (signal 'wrong-type-argument (list 'stringp string)))
  (when (= (length string) 0)
    (setq string " "))
  (setq frame (or frame (selected-frame)))
  (unless (and (frame-live-p frame)
               (eq (window-system frame) 'pwayl))
    (error "Not a live Wayland frame"))
  (setq timeout (or timeout x-show-tooltip-timeout))
  (setq dx (or dx 5))
  (setq dy (or dy -10))
  (unless (and (numberp timeout) (>= timeout 0))
    (signal 'wrong-type-argument (list 'natnump timeout)))
  (unless (integerp dx)
    (signal 'wrong-type-argument (list 'integerp dx)))
  (unless (integerp dy)
    (signal 'wrong-type-argument (list 'integerp dy)))
  (x-hide-tip)
  (let* ((max-size (pwayl--tip-max-size parms))
         (buffer (pwayl--tip-buffer string))
         (window-min-height 1)
         (window-min-width 1)
         (saved-frame (selected-frame))
         (saved-window (selected-window))
         ;; Position and size changes never invalidate a cached
         ;; tooltip frame; other parameter, parent, or parent font
         ;; changes do.
         (compare-parms (seq-remove
                         (lambda (parm)
                           (memq (car parm)
                                 '(left top right bottom width height)))
                         parms))
         ;; When the caller gives no font, the tooltip frame inherits
         ;; the parent's realized font, so that font is part of the
         ;; reuse key; an explicit font parameter is already covered
         ;; by COMPARE-PARMS.
         (font (and (not (assq 'font parms))
                    (pwayl--frame-font-object frame)))
         (key (list frame compare-parms font
                    (frame-monitor-attribute 'scale-factor frame))))
    (if (and (framep pwayl--tip-frame)
             (frame-live-p pwayl--tip-frame)
             (equal key pwayl--tip-key))
        ;; Reuse the cached tooltip frame; resizing and moving an
        ;; invisible frame is much cheaper than a fresh frame with its
        ;; own surface, GL context and configure round-trip.
        (modify-frame-parameters pwayl--tip-frame
                                 `((width . ,(car max-size))
                                   (height . ,(cdr max-size))))
      (when (and (framep pwayl--tip-frame) (frame-live-p pwayl--tip-frame))
        (delete-frame pwayl--tip-frame t))
      ;; Create the frame directly rather than via `make-frame': the
      ;; frame is marked as a tooltip from birth (the `tooltip'
      ;; parameter), and `make-frame's command-level setup would
      ;; select it, which is an error for tooltip frames.
      (setq pwayl--tip-frame
            (x-create-frame-with-faces
             (pwayl--tip-frame-parameters
              frame parms (car max-size) (cdr max-size))))
      (setq pwayl--tip-key key))
    (let ((window (frame-root-window pwayl--tip-frame)))
      (set-window-buffer window buffer)
      (set-window-dedicated-p window t))
    (pwayl--tip-fit pwayl--tip-frame parms)
    (let ((pos (pwayl--tip-position
                frame parms (frame-pixel-width pwayl--tip-frame)
                (frame-pixel-height pwayl--tip-frame) dx dy)))
      (modify-frame-parameters pwayl--tip-frame
                               `((left . ,(car pos))
                                 (top . ,(cdr pos)))))
    (make-frame-visible pwayl--tip-frame)
    (pwayl--restore-selection saved-frame saved-window)
    (setq pwayl--tip-timer
          (run-with-timer timeout nil #'x-hide-tip))
    nil))

;;;; Popup menus and dialogs.

(defvar pwayl--menu-active nil
  "Non-nil while a Wayland popup menu or dialog is active.")

(defun menu-or-popup-active-p ()
  "SKIP: real doc in xmenu.c."
  pwayl--menu-active)

(defun pwayl--menu-buffer ()
  "Return a new internal Wayland popup menu buffer.
Each menu level needs its own buffer; cascading submenus display
concurrently with their parents.  The caller kills the buffer."
  (with-current-buffer (generate-new-buffer " *pwayl-menu*")
    (pwayl--popup-buffer-setup t)
    (use-local-map (make-sparse-keymap))
    (current-buffer)))

(defun pwayl--menu-row-enabled-p (row)
  "Return non-nil if ROW is an enabled selectable menu row."
  (and (eq (plist-get row :kind) 'item)
       (plist-get row :enabled)
       (integerp (plist-get row :id))))

(defconst pwayl--menu-max-width 120
  "Maximum width of a popup menu, in columns.")

(defconst pwayl--menu-max-rows 40
  "Maximum number of rows a popup menu displays at once.")

(defconst pwayl--menu-horizontal-padding 2
  "Columns of padding on each side of a menu row.")

(defconst pwayl--menu-indicator-column-width 2
  "Width in columns of the check mark and radio button column.")

(defconst pwayl--menu-submenu-column-width 2
  "Width in columns of the submenu marker column.")

(defconst pwayl--menu-max-key-width 32
  "Maximum width in columns of the key binding column.")

(defconst pwayl--menu-key-gap 2
  "Columns between a menu item's label and its key binding.")

(defconst pwayl--menu-child-frame-border-width 2
  "Width in pixels of a popup menu frame's child frame border.")

(defconst pwayl--menu-border-width 1
  "Width in pixels of a popup menu frame's outer border.")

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

(defun pwayl--menu-markers ()
  "Return the (TOGGLE RADIO SUBMENU) marker strings of a menu.
Each is an ASCII substitute if the selected frame cannot display the
character meant for it."
  (mapcar (lambda (marker)
            (if (char-displayable-p (car marker))
                (string (car marker))
              (cdr marker)))
          '((?✓ . "*")
            (?• . "*")
            (?› . ">"))))

(defun pwayl--menu-indicator (row markers)
  "Return the check/radio indicator for ROW, one of MARKERS."
  (pcase (plist-get row :button)
    ('toggle (if (plist-get row :selected) (nth 0 markers) ""))
    ('radio (if (plist-get row :selected) (nth 1 markers) ""))
    (_ "")))

(defun pwayl--menu-format-item (row width label-width key-width markers)
  "Return formatted menu ROW at WIDTH.
LABEL-WIDTH and KEY-WIDTH are display-column widths.  MARKERS is the
value of `pwayl--menu-markers'."
  (let* ((padding (make-string pwayl--menu-horizontal-padding ?\s))
         (indicator
          (pwayl--menu-pad-string
           (pwayl--menu-indicator row markers)
           pwayl--menu-indicator-column-width))
         (label (pwayl--menu-pad-string (plist-get row :label)
                                        label-width))
         (key (and (> key-width 0)
                   (pwayl--menu-pad-string (plist-get row :key)
                                           key-width)))
         (submenu (pwayl--menu-pad-string
                   (if (plist-get row :submenu) (nth 2 markers) "")
                   (1- pwayl--menu-submenu-column-width)))
         (text (concat padding
                       indicator
                       label
                       (and key
                            (concat (make-string pwayl--menu-key-gap ?\s)
                                    key))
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
               (node (copy-sequence entry))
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

(defun pwayl--menu-build-rows (title model)
  "Return (ROWS WIDTH) for Wayland popup menu TITLE and MODEL.
ROWS is a vector of row plists.  WIDTH is the clipped display width."
  (let ((rows nil))
    (when (and (stringp title) (> (length title) 0))
      (push (list :kind 'title :text (pwayl--menu-sanitize-label title)
                  :enabled nil)
            rows)
      (push (list :kind 'separator :enabled nil) rows))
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
         (push (list :kind 'separator :enabled nil) rows))
        ('item
         (let ((submenu (plist-get entry :submenu)))
           (push (list :kind 'item
                       :id (plist-get entry :id)
                       :label (pwayl--menu-sanitize-label
                               (plist-get entry :label))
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
           (captions
            (delq nil
                  (mapcar (lambda (row)
                            (and (memq (plist-get row :kind) '(title pane))
                                 (+ (* 2 pwayl--menu-horizontal-padding)
                                    (string-width (plist-get row :text)))))
                          rows)))
           (key-width (min pwayl--menu-max-key-width
                           (if keys (apply #'max keys) 0)))
           (key-column-width (if (> key-width 0)
                                 (+ pwayl--menu-key-gap key-width)
                               0))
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
                              (max item-width caption-width))))
           (markers (pwayl--menu-markers)))
      (setq rows
            (mapcar (lambda (row)
                      (setq row (copy-sequence row))
                      (plist-put
                       row :text
                       (pcase (plist-get row :kind)
                         ('item (pwayl--menu-format-item
                                 row width label-width key-width markers))
                         ((or 'title 'pane)
                          (pwayl--menu-format-caption row width))
                         ('separator (make-string width ?\s)))))
                    rows))
      (list (vconcat rows) width))))

(defvar-local pwayl--menu-render-state nil
  "The (ROWS WIDTH OFFSET VISIBLE-ROWS SELECTED) last rendered here.")

(defun pwayl--menu-row-string (rows index selected)
  "Return the rendered menu line for ROWS at INDEX.
SELECTED is the highlighted row index."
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
     (plist-get row :text)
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
              (insert (pwayl--menu-row-string rows index selected))))
        (erase-buffer)
        (cl-loop for index from offset below (+ offset visible-rows)
                 do (insert (pwayl--menu-row-string rows index selected))
                 do (insert "\n")))
      (setq pwayl--menu-render-state
            (list rows width offset visible-rows selected))
      (goto-char (point-min))
      (set-buffer-modified-p nil))))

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

(defun pwayl--menu-clamp-scroll (rows visible-rows selected offset)
  "Return a scroll offset that keeps SELECTED visible in ROWS.
VISIBLE-ROWS rows fit in the menu, and OFFSET is the current offset."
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

(defun pwayl--menu-row (rows index)
  "Return the row of ROWS at INDEX, or nil if there is none."
  (and (integerp index)
       (<= 0 index)
       (< index (length rows))
       (aref rows index)))

(defun pwayl--menu-row-help (rows selected)
  "Return help text for ROWS at SELECTED, or nil."
  (let ((help (plist-get (pwayl--menu-row rows selected) :help)))
    (and (stringp help)
         (> (length help) 0)
         help)))

(defun pwayl--menu-display-help (help previous-help)
  "Display HELP for the selected menu row unless it equals PREVIOUS-HELP.
Return HELP.  Like `show_help_echo' on other window systems, hand the
help to `show-help-function', which shows it near the pointer."
  (unless (equal help previous-help)
    (if show-help-function
        (funcall show-help-function help)
      (let ((message-log-max nil))
        (if help
            (message "%s" (substitute-command-keys help))
          (message nil)))))
  help)

(defun pwayl--menu-row-id (rows selected)
  "Return the menu item id for ROWS at SELECTED, or nil."
  (let ((row (pwayl--menu-row rows selected)))
    (and (pwayl--menu-row-enabled-p row)
         (not (plist-get row :submenu))
         (plist-get row :id))))

(defun pwayl--menu-row-submenu (rows selected)
  "Return the submenu model for ROWS at SELECTED, or nil.
Disabled rows never open their submenus."
  (let ((row (pwayl--menu-row rows selected)))
    (and (pwayl--menu-row-enabled-p row)
         (plist-get row :submenu))))

(defconst pwayl--menu-button-events
  '(mouse-1 mouse-2 mouse-3)
  "Basic mouse button event types tracked by Wayland popup menus.
`event-basic-type' strips the down/drag/click modifiers, so both
presses and releases of these buttons report one of these types;
`event-modifiers' tells them apart.")

(defconst pwayl--menu-release-delay 0.3
  "Seconds before the menu-opening press's release can select.
The button release that ends the gesture that opened the menu tree
selects the enabled row it lands on only when at least this much
time has passed since the first menu was shown (a deliberate
press-hold-drag-release); an earlier release is the second half of
a simple click and is consumed.")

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
Only frames marked with the `pwayl--menu' parameter count: other
override-redirect frames (tooltips, posframe-style child frames)
are not menu levels, even when they are ancestors of MENU-FRAME."
  (and (framep frame)
       (let ((parent (frame-parameter menu-frame 'parent-frame))
             found)
         (while (and (framep parent) (frame-live-p parent)
                     (frame-parameter parent 'pwayl--menu)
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
      (setq x (+ x (pwayl--frame-offset root 'left))
            y (+ y (pwayl--frame-offset root 'top))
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

(defun pwayl--menu-position (parent x y cols rows &optional flip)
  "Return a parent-relative position for a menu of COLS x ROWS on PARENT.
X and Y are requested pixels.  If FLIP is non-nil and the menu does
not fit below Y within the root frame, place it above Y instead; the
result is clamped to the root frame."
  (pcase-let* ((`(,root ,parent-x ,parent-y)
                (pwayl--menu-root-frame-position parent))
               (`(,popup-width . ,popup-height)
                (pwayl--menu-frame-pixel-size parent cols rows))
               (max-x (max 0 (- (frame-pixel-width root) popup-width)))
               (max-y (max 0 (- (frame-pixel-height root) popup-height)))
               (absolute-x (+ parent-x x))
               (absolute-y (+ parent-y y)))
    (when (and flip (> absolute-y max-y) (>= absolute-y popup-height))
      (setq absolute-y (- absolute-y popup-height)))
    (cons (- (max 0 (min absolute-x max-x)) parent-x)
          (- (max 0 (min absolute-y max-y)) parent-y))))

(defun pwayl--menu-frame-parameters (parent x y cols rows grab)
  "Return frame parameters for a popup menu of COLS x ROWS on PARENT.
X and Y are its position.  GRAB non-nil means request an explicit
xdg-popup grab."
  (let* ((colors (pwayl--menu-face-colors parent))
         (menu-fg (car colors))
         (menu-bg (cdr colors))
         (params `((name . "menu")
                   (parent-frame . ,parent)
                   (override-redirect . t)
                   ;; Marks this frame as a popup menu level for
                   ;; `pwayl--menu-ancestor-menu-frame-p'; a plain
                   ;; override-redirect parent is not a menu.
                   (pwayl--menu . t)
                   (pwayl--popup-grab . ,grab)
                   (visibility . nil)
                   ;; Borrowing the default minibuffer frame's would keep
                   ;; that frame from being deleted while the menu is up.
                   (minibuffer . ,(minibuffer-window parent))
                   (width . ,cols)
                   (height . ,rows)
                   (left . ,x)
                   (top . ,y)
                   (child-frame-border-width
                    . ,pwayl--menu-child-frame-border-width)
                   (border-width . ,pwayl--menu-border-width)
                   (border-color . ,(pwayl--menu-border-color parent))
                   (background-color . ,menu-bg)
                   (foreground-color . ,menu-fg)
                   ,@(let ((font (pwayl--frame-font-object parent)))
                       (and font `((font . ,font))))
                   ,@pwayl--popup-frame-parameters)))
    params))

(defun pwayl--menu-open-submenu (menu-frame rows selected for-click
                                            &optional offset)
  "Open ROWS' SELECTED submenu next to MENU-FRAME.
Return the selected leaf item id, `pwayl--menu-submenu-cancel',
or nil if SELECTED has no submenu."
  (let ((submenu (pwayl--menu-row-submenu rows selected)))
    (when submenu
      (or (pwayl--menu-show-level
           menu-frame
           (frame-pixel-width menu-frame)
           (* (- selected (or offset 0)) (frame-char-height menu-frame))
           nil submenu for-click nil (- selected (or offset 0)))
          pwayl--menu-submenu-cancel))))

(defun pwayl--menu-motion-on-parent-row-p (event menu-frame parent-row)
  "Return non-nil if EVENT is motion over MENU-FRAME's spawning parent row.
PARENT-ROW is the visible row index, in the immediate parent menu, of
the item that opened MENU-FRAME as a submenu.  Hovering that item keeps
MENU-FRAME open."
  (and (integerp parent-row)
       (eq (pwayl--menu-event-frame event)
           (frame-parameter menu-frame 'parent-frame))
       (eql parent-row (cdr (posn-col-row (event-start event) t)))))

(defun pwayl--menu-read-selection (menu-frame buffer rows width selected
                                              visible-rows for-click
                                              kbd-navigation parent-row)
  "Read a menu selection from MENU-FRAME.
BUFFER contains ROWS rendered at WIDTH, VISIBLE-ROWS of which fit in
the frame.  SELECTED is the initial row.  The other arguments are
those of `pwayl--menu-show-level'."
  (let ((ignore-button-release for-click)
        ;; Like read_menu_command: the click's key sequence is still
        ;; being read, and its echo would flicker under the menu.
        (echo-keystrokes 0)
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
                 last-help)))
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
            (when (eq choice pwayl--menu-submenu-cancel)
              (render))
            choice))
         (activate
          (row)
          (let ((choice (open-submenu row)))
            (unless (eq choice pwayl--menu-submenu-cancel)
              (when (setq choice (or choice (pwayl--menu-row-id rows row)))
                (throw 'done choice))))))
      (unwind-protect
          (progn
            ;; Clear the opening click's key-sequence echo, which the
            ;; menu's redisplays would otherwise keep repainting.
            (unless parent-row (message nil))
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
                      (throw 'done 'left))
                     ((and kbd-navigation
                           (or (eq basic 'right) (eq event ?\C-f)))
                      (throw 'done 'right))
                     ((or (eq basic 'left) (eq event ?\C-b))
                      (if parent-row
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
                      (setq selected (pwayl--menu-next-enabled rows nil 1))
                      (render))
                     ((eq basic 'end)
                      (setq selected (pwayl--menu-next-enabled rows nil -1))
                      (render))
                     ((memq basic pwayl--menu-wheel-events)
                      (select-next (if (eq basic 'wheel-up) -1 1)))
                     ((or (memq basic '(return kp-enter))
                          (memq event '(?\r ?\n)))
                      (activate selected))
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
                             ;; See `pwayl--menu-release-delay'.
                             (swallow
                              (and ignore-button-release
                                   (or (not enabled)
                                       (not (time-less-p
                                             pwayl--menu-release-delay
                                             (time-subtract
                                              nil pwayl--menu-open-time)))))))
                        (setq ignore-button-release nil)
                        (cond
                         (swallow nil)
                         (row
                          (when enabled
                            (activate row)))
                         (t
                          ;; Release outside the menu: dismiss it.
                          ;; Submenus re-post the event so every
                          ;; ancestor level dismisses too, like the
                          ;; motion cascade below; the outermost level
                          ;; consumes the event.
                          (when parent-row
                            (push event unread-command-events))
                          (throw 'done nil)))))
                     ((and parent-row
                           (mouse-movement-p event)
                           (pwayl--menu-ancestor-menu-frame-p
                            (pwayl--menu-event-frame event) menu-frame)
                           (not (pwayl--menu-motion-on-parent-row-p
                                 event menu-frame parent-row)))
                      ;; The pointer moved to a different ancestor row:
                      ;; close this submenu and let the ancestor's loop
                      ;; handle the motion.  (Hovering the parent row
                      ;; that owns the submenu keeps it open.)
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
                      ;; let the command loop see the event.  A switch
                      ;; within the menu's root frame is Lisp selecting
                      ;; a window inside `read-event', not the user.
                      (unless (eq (frame-root-frame (cadr event))
                                  (frame-root-frame menu-frame))
                        (push event unread-command-events)
                        (throw 'done nil)))
                     ((or (integerp event)
                          (and event (symbolp event)
                               (not (memq event
                                          pwayl--menu-posn-area-prefixes))))
                      ;; Any other keyboard input dismisses the menu, as
                      ;; `x-popup-menu' documents; submenus re-post the
                      ;; event so that the whole tree is dismissed.
                      (when parent-row
                        (push event unread-command-events))
                      (throw 'done nil))))))))
        (setq last-help (pwayl--menu-display-help nil last-help))))))

(defun pwayl--menu-show-level (frame x y title model for-click
                                     &optional kbd-navigation parent-row)
  "Show one level of a popup menu titled TITLE on FRAME at X/Y.
MODEL is a nested menu model.  Return the selected model id, or nil.
FOR-CLICK and KBD-NAVIGATION are as for `pwayl--menu-show'.
PARENT-ROW non-nil means this level is a cascaded submenu of the
popup menu FRAME, and is the visible row in FRAME that opened it."
  (unless (and (frame-live-p frame)
               (eq (window-system frame) 'pwayl))
    (error "Not a live Wayland frame"))
  (let* ((menu (with-selected-frame frame
                 (pwayl--menu-build-rows title model)))
         (rows (car menu))
         ;; SELECTED stays nil when every row is disabled; the menu is
         ;; still displayed so the user can see it and dismiss it.
         (selected (pwayl--menu-next-enabled rows nil 1)))
    (unless (zerop (length rows))
      (let* ((fit (pwayl--menu-fit-size
                   frame (cadr menu)
                   (min pwayl--menu-max-rows (length rows))))
             (width (car fit))
             (visible-rows (cadr fit))
             (pos (pwayl--menu-position frame x y width visible-rows
                                        (not parent-row)))
             (buffer (pwayl--menu-buffer))
             (window-min-height 1)
             (window-min-width 1)
             (pwayl--menu-active t)
             ;; The release activation delay is measured from the
             ;; start of the whole gesture: submenu levels inherit the
             ;; outermost menu's open time.
             (pwayl--menu-open-time
              (or (and parent-row pwayl--menu-open-time)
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
                                  :background
                                  (pwayl--menu-border-color frame))
              (let ((window (frame-root-window menu-frame)))
                (set-window-buffer window buffer)
                (set-window-dedicated-p window t))
              (make-frame-visible menu-frame)
              (pwayl--restore-selection saved-frame saved-window)
              (pwayl--menu-read-selection menu-frame buffer rows width
                                          selected visible-rows
                                          for-click kbd-navigation
                                          parent-row))
          (when (and (framep menu-frame) (frame-live-p menu-frame))
            (delete-frame menu-frame t))
          (when (buffer-live-p buffer)
            (kill-buffer buffer))
          (pwayl--restore-selection saved-frame saved-window))))))

(defun pwayl--menu-show (frame x y title model for-click
                               &optional kbd-navigation)
  "Show a popup menu titled TITLE on FRAME at X/Y using MODEL.
MODEL is the flat menu model that pwaylmenu.c builds.  Return the
selected model id, or nil.  FOR-CLICK is non-nil when a pointer button
is held as the menu opens, so the release that ends the opening click
keeps the menu up instead of dismissing it.  KBD-NAVIGATION non-nil
means left and right return the symbol `left' or `right' instead,
for pwaylmenu.c to switch to the neighboring menu-bar menu."
  (pwayl--menu-show-level frame x y title
                          (car (pwayl--menu-parse-level model 0))
                          for-click
                          kbd-navigation))

(provide 'pwayl-win)
(provide 'term/pwayl-win)

;;; pwayl-win.el ends here
