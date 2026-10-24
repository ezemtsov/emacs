;;; wl-skia-smoke.el --- live smoke checks for the Wayland+Skia backend  -*- lexical-binding: t; -*-

;; Smoke test for the native Wayland (pwayl) backend.  It runs on a live
;; frame of a daemon, driven by wl-skia-smoke.sh, or by hand against a
;; running daemon that has a GUI frame:
;;
;;   emacsclient -s NAME --eval \
;;     "(progn (load \"…/wl-skia-smoke.el\") (wl-skia-smoke))"
;;
;; The value is a report: one "PASS <check> — <detail>", "FAIL …" or
;; "SKIP …" line per check and a summary line.
;;
;; Two modes.  The checks observe from the outside: pixels through the
;; compositor's screencopy (`grim' of the output the frame covers
;; fullscreen, as a PPM parsed here), the clipboard through `wl-paste',
;; frame metrics through standard Lisp, and frame moves and output scale
;; changes through EWM's own commands when `ewm' is loaded, or swaymsg
;; under sway.  A build with test hooks can provide them through
;; `wl-skia-smoke-hooks' (see that variable); the checks then read the
;; frame's own framebuffer and protocol state instead (white box), and
;; the checks that only hooks can make (presentation counters,
;; render-target alpha, surface roles, text-input internals) run instead
;; of reporting SKIP.  `wl-skia-smoke-no-hooks' forces the hook-free
;; mode.  The pixel checks also SKIP when the compositor has no
;; screencopy grim can use (mutter).
;;
;; Checks are grouped; `wl-skia-smoke-groups' or the GROUPS argument (a
;; list of strings) selects groups, "all" by default (the runner maps its
;; WL_SKIA_SMOKE_GROUPS and WL_SKIA_SMOKE_NO_HOOKS onto the variables):
;;
;;   render      framebuffer size, text and background pixels, solid fill
;;   alpha       alpha-background and alpha frame parameters
;;   present     presentation counters, partial present, flush-frame
;;   selection   clipboard, primary and select-all
;;   cursor      pointer cursor shapes, text cursor parameters
;;   text-input  text-input-v3 state and commits
;;   surface     toplevel role, monitors, decoration, activation
;;   children    child frames, popups, tooltips
;;   menu        popup menu model and renderer
;;   scale       one layout scale per display: every frame shares the
;;               display's character cell, fringes and scale; image
;;               slices sized on one frame render gap-free and identically
;;               on another (telega's striped photos); a frame moved to an
;;               output of another scale keeps its metrics; an output's
;;               scale changed at runtime re-lays frames, child frames and
;;               tooltips out and is restored.


;;; Code:

(require 'cl-lib)
(require 'json)
(require 'seq)

(defvar wl-skia-smoke-groups nil
  "Groups to run, a list of strings; nil means all.")
(defvar wl-skia-smoke-no-hooks nil
  "Non-nil runs the hook-free mode even when the test hooks are available.")
(defvar wl-skia-smoke-own-frame nil
  "Non-nil makes the smoke create and later delete its own frame.")
(defvar wl-skia-smoke-expect-display-scale nil
  "The display scale the runner configured the compositor for, or nil.")
(defvar wl-skia-smoke-expect-tier nil
  "The device-scale tier the runner's compositor is in, or nil.
It is `integer' or `ratio' when the runner made a promise.")
(defvar wl-skia-smoke--abort nil
  "Set from outside (emacsclient --eval) to stop the run at the next wait.")

(defvar wl-skia-smoke--log nil)
(defvar wl-skia-smoke--pass 0)
(defvar wl-skia-smoke--fail 0)
(defvar wl-skia-smoke--skip 0)
(defvar wl-skia-smoke--groups '("all"))
(defvar wl-skia-smoke-hooks nil
  "Test hooks a build provides, an alist of (NAME . FUNCTION).
NAME is one of `surface-state' (FRAME -> plist of the surface's state),
`framebuffer-size' (FRAME -> list, see `wl-skia-smoke--metrics'),
`pixel-at' (FRAME X Y -> (R G B A) of the render target),
`color-counts' (FRAME RECT -> counts of the colors in RECT),
`presentation-stats' (FRAME &optional RESET -> alist),
`flush-frame' (FRAME), `set-cursor' (FRAME KIND -> plist),
`cursor-state' (FRAME -> plist), `dump-png' (FILE FRAME),
`selection-state' (-> plist), `text-input-state' (FRAME -> plist) and
`text-input-commit' (TEXT FRAME -> events).  The first four make the
hooks mode; the others each enable the checks that need them.  Nil, the
default, is the hook-free mode.")
(defvar wl-skia-smoke--hooks nil
  "Non-nil while the current run uses the test hooks.")

(defun wl-skia-smoke--hook-fn (name)
  "The function providing test hook NAME, nil without one or in hook-free mode."
  (let ((fn (cdr (assq name wl-skia-smoke-hooks))))
    (and (not wl-skia-smoke-no-hooks) fn (fboundp fn) fn)))

(defun wl-skia-smoke--call (name &rest args)
  "Call test hook NAME with ARGS."
  (apply (or (wl-skia-smoke--hook-fn name)
             (error "No %s test hook" name))
         args))
(defvar wl-skia-smoke--no-pixels nil
  "Why the hook-free run has no pixel source, or nil while it has one.
The compositor's screencopy through grim is the only one.")
(defvar wl-skia-smoke--compositor nil
  "The compositor driver of the current run: (KIND . OUTPUTS) or nil.
KIND is `ewm' when this Emacs hosts EWM, `sway' when swaymsg controls the
sway showing the frame; OUTPUTS lists the outputs as plists.")
(defvar wl-skia-smoke--font-render-events 0
  "Number of `font-render' config-changed events seen since load.")

(defun wl-skia-smoke--note-config-changed (event)
  "Count EVENT, a `config-changed-event', when it is a `font-render' one."
  (when (eq (nth 1 event) 'font-render)
    (cl-incf wl-skia-smoke--font-render-events)))

(when (fboundp 'dynamic-setting-handle-config-changed-event)
  (advice-add 'dynamic-setting-handle-config-changed-event :before
              #'wl-skia-smoke--note-config-changed))

(declare-function ewm-configure-output "ewm-frame" (name &rest args))
(declare-function ewm-frame-move-to-next-output "ewm-commands" ())
(declare-function ewm-frame-new "ewm-commands" ())
(declare-function ewm--frame-output "ewm-frame" (frame))
(defvar ewm--output-info)
(defvar pwayl--tip-frame)
(defvar pwayl--menu-active)
(defvar pwayl-partial-present)

;;;; report

(defun wl-skia-smoke--say (fmt &rest args)
  "Add FMT formatted with ARGS to the report."
  (push (apply #'format fmt args) wl-skia-smoke--log))

(defun wl-skia-smoke--check (name ok detail)
  "Record check NAME as passed when OK is non-nil, with DETAIL.  Return OK."
  (if ok (cl-incf wl-skia-smoke--pass) (cl-incf wl-skia-smoke--fail))
  (wl-skia-smoke--say "%s %s — %s" (if ok "PASS" "FAIL") name detail)
  ok)

(defun wl-skia-smoke--skip (name reason)
  "Record check NAME as skipped for REASON."
  (cl-incf wl-skia-smoke--skip)
  (wl-skia-smoke--say "SKIP %s — %s" name reason))

(defun wl-skia-smoke--hook (name &rest hooks)
  "Non-nil when every hook in HOOKS is usable; else SKIP check NAME."
  (cond
   ((not wl-skia-smoke--hooks)
    (wl-skia-smoke--skip name "hook-free mode")
    nil)
   ((cl-every #'wl-skia-smoke--hook-fn hooks)
    t)
   (t
    (wl-skia-smoke--skip name (format "%s hook missing"
                                      (seq-find (lambda (h)
                                                  (not (wl-skia-smoke--hook-fn h)))
                                                hooks)))
    nil)))

(defmacro wl-skia-smoke--with-hooks (names &rest body)
  "Run BODY, which makes checks through the test hooks.
In hook-free mode SKIP the checks called NAMES instead."
  (declare (indent 1))
  `(if wl-skia-smoke--hooks
       (progn ,@body)
     (dolist (name ,names)
       (wl-skia-smoke--skip name "hook-free mode"))))

(defmacro wl-skia-smoke--with-pixels (names &rest body)
  "Run BODY, which makes the checks called NAMES from captured pixels.
Without a pixel source SKIP them instead, with the reason."
  (declare (indent 1))
  `(if wl-skia-smoke--no-pixels
       (dolist (name ,names)
         (wl-skia-smoke--skip name (format "no pixel source: %s"
                                           wl-skia-smoke--no-pixels)))
     ,@body))

(defun wl-skia-smoke--group-selected-p (group)
  "Whether the run includes GROUP, a group name."
  (or (member "all" wl-skia-smoke--groups)
      (member group wl-skia-smoke--groups)))

;;;; small helpers

(defun wl-skia-smoke--sit-for (seconds)
  "Dispatch events and redisplay for SECONDS.
`sit-for' reads nothing while input is pending, so a queued
`switch-frame' (a frame gaining focus) or a special event such as the
`config-changed-event' the checks wait for would leave every wait
spinning.  Read events instead: special events run their handlers
inside `read-event', the others are dropped (the checks select frames
explicitly)."
  (when wl-skia-smoke--abort
    (error "Smoke aborted"))
  (let ((deadline (+ (float-time) seconds)))
    (redisplay)
    (while (< (float-time) deadline)
      (let ((unread-command-events nil))
        (read-event nil t (max 0.01 (- deadline (float-time))))))))

(defun wl-skia-smoke--settle (&optional n)
  "Force N (default 3) redisplay cycles so the screen reflects the buffer."
  (dotimes (_ (or n 3))
    (redraw-display)
    (redisplay t)
    (wl-skia-smoke--sit-for 0.05)))

(defun wl-skia-smoke--wait-for (pred seconds)
  "Redisplay until PRED returns non-nil or SECONDS pass; return PRED's value."
  (let ((deadline (+ (float-time) seconds)))
    (while (and (not (funcall pred)) (< (float-time) deadline))
      (wl-skia-smoke--sit-for 0.1))
    (funcall pred)))

(defun wl-skia-smoke--half-up (x)
  "Round X half up, as pwayl converts between logical and device pixels."
  (floor (+ x 0.5)))

(defun wl-skia-smoke--near (a b &optional tolerance)
  "Whether numbers A and B differ by at most TOLERANCE (default 1e-6)."
  (and (numberp a) (numberp b) (<= (abs (- a b)) (or tolerance 1e-6))))

(defun wl-skia-smoke--ratio (count total)
  "COUNT over TOTAL as a float, 0.0 when TOTAL is not positive."
  (if (and (integerp total) (> total 0))
      (/ (float count) total)
    0.0))

(defun wl-skia-smoke--plist (plist key)
  "KEY's value in PLIST."
  (plist-get plist key))

(defun wl-skia-smoke--stat (stats key)
  "KEY's value in the presentation statistics alist STATS."
  (cdr (assq key stats)))

(defun wl-skia-smoke--state (frame)
  "FRAME's surface state from the hook, nil in hook-free mode."
  (and wl-skia-smoke--hooks (wl-skia-smoke--call 'surface-state frame)))

(defun wl-skia-smoke--wait-for-monitor (frame)
  "Wait up to 5 s for FRAME to be on an output.
Return FRAME's surface state in hooks mode, nil in hook-free mode."
  (wl-skia-smoke--wait-for
   (lambda ()
     (if wl-skia-smoke--hooks
         (wl-skia-smoke--plist (wl-skia-smoke--call 'surface-state frame) :monitor)
       (wl-skia-smoke--output-name frame)))
   5)
  (wl-skia-smoke--state frame))

(defun wl-skia-smoke--output-name (frame &optional state)
  "The name of the output FRAME is on; STATE is its surface state, if known."
  (or (wl-skia-smoke--plist (or state (wl-skia-smoke--state frame)) :monitor-name)
      (frame-monitor-attribute 'name frame)))

(defun wl-skia-smoke--display-scale (frame &optional state)
  "The display scale FRAME lays out at; STATE is its surface state, if known."
  (or (wl-skia-smoke--plist (or state (wl-skia-smoke--state frame)) :display-scale)
      (frame-monitor-attribute 'scale-factor frame)))

(defun wl-skia-smoke--all-monitors-at-p (frame scale)
  "Whether every monitor of FRAME's display reports SCALE as scale-factor."
  (cl-every (lambda (m) (wl-skia-smoke--near (cdr (assq 'scale-factor m)) scale))
            (display-monitor-attributes-list frame)))

(defun wl-skia-smoke--font-px (frame)
  "Pixel size of FRAME's default font."
  (aref (font-info (face-font 'default frame) frame) 2))

(defun wl-skia-smoke--metrics (frame)
  "The layout metrics of FRAME that must not depend on its output.
The :scale, :fb-scale, :display-resx, :render, :logical and
:monitor-device-scale entries are nil in hook-free mode."
  (let ((state (wl-skia-smoke--state frame))
        (fb (and wl-skia-smoke--hooks (wl-skia-smoke--call 'framebuffer-size frame))))
    (list :char-height (frame-char-height frame)
          :char-width (frame-char-width frame)
          :font-px (wl-skia-smoke--font-px frame)
          :fringes (list (frame-parameter frame 'left-fringe)
                         (frame-parameter frame 'right-fringe))
          :scale (wl-skia-smoke--plist state :scale)
          :fb-scale (nth 6 fb)
          :display-scale (wl-skia-smoke--display-scale frame state)
          :display-resx (wl-skia-smoke--plist state :display-resx)
          :monitor (wl-skia-smoke--output-name frame state)
          :monitor-device-scale
          (wl-skia-smoke--plist state :monitor-device-scale)
          :render (and fb (list (nth 0 fb) (nth 1 fb)))
          :logical (and state
                        (list (wl-skia-smoke--plist state :applied-width)
                              (wl-skia-smoke--plist state :applied-height)))
          :frame-pixel (list (frame-pixel-width frame)
                             (frame-pixel-height frame)))))

(defun wl-skia-smoke--same-cell-p (a b)
  "Metrics A and B share the character cell, font, fringes and scale."
  (and (= (plist-get a :char-height) (plist-get b :char-height))
       (= (plist-get a :char-width) (plist-get b :char-width))
       (= (plist-get a :font-px) (plist-get b :font-px))
       (equal (plist-get a :fringes) (plist-get b :fringes))
       (if (and (plist-get a :scale) (plist-get b :scale))
           (wl-skia-smoke--near (plist-get a :scale) (plist-get b :scale))
         (wl-skia-smoke--near (plist-get a :display-scale)
                              (plist-get b :display-scale)))))

(defun wl-skia-smoke--render-matches-p (m scale)
  "Metrics M render at logical size times SCALE, and the frame is that size."
  (let ((render (plist-get m :render))
        (logical (plist-get m :logical)))
    (and render (nth 0 logical) (nth 1 logical)
         (wl-skia-smoke--near (nth 0 render)
                              (round (* (nth 0 logical) scale)) 1)
         (wl-skia-smoke--near (nth 1 render)
                              (round (* (nth 1 logical) scale)) 1)
         (equal render (plist-get m :frame-pixel)))))

(defun wl-skia-smoke--smoke-buffer ()
  "The buffer the checks show."
  (get-buffer-create "*pwayl-smoke*"))

(defun wl-skia-smoke--green-screen (f &optional text)
  "Show an empty buffer, or one holding TEXT, in F's root window: red on green."
  (set-face-attribute 'default f :background "#00ff00" :foreground "#ff0000")
  (let ((buf (wl-skia-smoke--smoke-buffer)))
    (select-frame f)
    (select-window (frame-root-window f))
    (delete-other-windows (frame-root-window f))
    (set-window-buffer (frame-root-window f) buf)
    (with-current-buffer buf
      (setq mode-line-format nil
            header-line-format nil
            tab-line-format nil)
      (erase-buffer)
      (when text
        (insert text))
      (goto-char (point-min))))
  (wl-skia-smoke--settle))

;;;; compositor-side tools: sway, ewm, grim, wl-paste

(defun wl-skia-smoke--swaymsg (&rest args)
  "Run swaymsg -- ARGS; log and return the exit code."
  (with-temp-buffer
    (let ((code (apply #'call-process "swaymsg" nil t nil "--" args)))
      (wl-skia-smoke--say "NOTE swaymsg %s -> %s %s" args code
                          (string-trim (replace-regexp-in-string
                                        "[ \n]+" " " (buffer-string))))
      code)))

(defun wl-skia-smoke--sway-outputs ()
  "The active sway outputs as plists, from `swaymsg -t get_outputs'."
  (with-temp-buffer
    (unless (eq (call-process "swaymsg" nil t nil "-t" "get_outputs") 0)
      (error "Command swaymsg -t get_outputs failed: %s"
             (string-trim (buffer-string))))
    (goto-char (point-min))
    (let (outputs)
      (dolist (output (json-parse-buffer :object-type 'alist
                                         :array-type 'list
                                         :null-object nil
                                         :false-object nil))
        (when (alist-get 'active output)
          (let ((rect (alist-get 'rect output))
                (mode (alist-get 'current_mode output)))
            (push (list :name (alist-get 'name output)
                        :scale (float (alist-get 'scale output))
                        :x (alist-get 'x rect) :y (alist-get 'y rect)
                        :width (alist-get 'width rect)
                        :height (alist-get 'height rect)
                        :mode-width (alist-get 'width mode)
                        :mode-height (alist-get 'height mode)
                        :focused (alist-get 'focused output))
                  outputs))))
      (nreverse outputs))))

(defun wl-skia-smoke--ewm-outputs ()
  "The outputs EWM knows, as plists like `wl-skia-smoke--sway-outputs'."
  (mapcar (lambda (entry)
            (let ((info (cdr entry)))
              (list :name (alist-get 'name info)
                    :scale (float (or (alist-get 'scale info) 1.0))
                    :x (or (alist-get 'x info) 0)
                    :y (or (alist-get 'y info) 0))))
          ewm--output-info))

(defun wl-skia-smoke--find-compositor (frame)
  "The compositor driver for FRAME's display, see `wl-skia-smoke--compositor'."
  (let ((name (wl-skia-smoke--output-name frame))
        (sock (getenv "SWAYSOCK")))
    (cond
     ((and (featurep 'ewm) (boundp 'ewm--output-info) ewm--output-info
           (fboundp 'ewm-configure-output))
      (let ((outputs (wl-skia-smoke--ewm-outputs)))
        (and (wl-skia-smoke--output-plist outputs name)
             (cons 'ewm outputs))))
     ((and (executable-find "swaymsg") sock (file-exists-p sock))
      (let ((outputs (ignore-errors (wl-skia-smoke--sway-outputs))))
        (and outputs name
             (wl-skia-smoke--output-plist outputs name)
             (cons 'sway outputs)))))))

(defun wl-skia-smoke--output-plist (outputs name)
  "The plist of the output called NAME in OUTPUTS."
  (seq-find (lambda (output) (equal (plist-get output :name) name)) outputs))

(defun wl-skia-smoke--move-frame-to (compositor frame output)
  "Ask COMPOSITOR to move FRAME to OUTPUT (a name); wait for it.  Return non-nil."
  (pcase (car compositor)
    ('sway
     (wl-skia-smoke--swaymsg (format "[title=\"^%s$\"]" (frame-parameter frame 'name))
                             "move" "output" output))
    ('ewm
     (wl-skia-smoke--say "NOTE ewm-frame-move-to-next-output on %S"
                         (frame-parameter frame 'name))
     (with-selected-frame frame
       (ewm-frame-move-to-next-output))))
  (wl-skia-smoke--wait-for
   (lambda () (equal (wl-skia-smoke--output-name frame) output))
   10))

(defun wl-skia-smoke--set-output-scale (compositor output scale)
  "Ask COMPOSITOR to set OUTPUT's scale to SCALE."
  (pcase (car compositor)
    ('sway
     (wl-skia-smoke--swaymsg "output" output "scale" (number-to-string scale)))
    ('ewm
     (wl-skia-smoke--say "NOTE ewm-configure-output %S :scale %s" output scale)
     (ewm-configure-output output :scale scale))))

(defun wl-skia-smoke--grim-ppm (&rest args)
  "Screenshot with `grim ARGS' as a binary PPM: (WIDTH HEIGHT DATA)."
  (with-temp-buffer
    (set-buffer-multibyte nil)
    (let ((coding-system-for-read 'binary))
      (unless (eq (apply #'call-process "grim" nil t nil "-t" "ppm"
                         (append args '("-")))
                  0)
        (error "Command grim %s failed: %s" (string-join args " ")
               (string-trim (buffer-substring (point-min)
                                              (min (point-max) 400))))))
    (goto-char (point-min))
    (unless (looking-at "P6\n\\([0-9]+\\) \\([0-9]+\\)\n255\n")
      (error "Unexpected PPM header from grim"))
    (list (string-to-number (match-string 1))
          (string-to-number (match-string 2))
          (buffer-substring (match-end 0) (point-max)))))

(defun wl-skia-smoke--fullscreen (frame on)
  "Put FRAME fullscreen (ON non-nil) or back; wait for its size to follow."
  (set-frame-parameter frame 'fullscreen (and on 'fullboth))
  (let ((geometry (frame-monitor-geometry frame)))
    (wl-skia-smoke--wait-for
     (lambda ()
       (redisplay t)
       (if on
           (and (= (frame-pixel-width frame) (nth 2 geometry))
                (= (frame-pixel-height frame) (nth 3 geometry)))
         (< (frame-pixel-height frame) (nth 3 geometry))))
     5))
  (wl-skia-smoke--settle 4))

(defun wl-skia-smoke--with-fullscreen (frame thunk)
  "Call THUNK with FRAME fullscreen in hook-free mode, then put it back.
Frames fullscreen at once on one output hide each other, so frames that
share an output are captured one at a time."
  (if wl-skia-smoke--hooks
      (funcall thunk)
    (let ((was (frame-parameter frame 'fullscreen)))
      (wl-skia-smoke--fullscreen frame t)
      (unwind-protect
          (funcall thunk)
        (unless (eq was 'fullboth)
          (wl-skia-smoke--fullscreen frame nil))))))

(defun wl-skia-smoke--probe-pixels (frame)
  "Why FRAME's display has no pixel source for the hook-free checks, or nil.
The compositor's screencopy through grim is the only one; a 1x1 capture
at the origin of FRAME's output (the layout's when no driver knows it)
tells whether the compositor offers it."
  (let ((output (wl-skia-smoke--output-plist (cdr wl-skia-smoke--compositor)
                                             (wl-skia-smoke--output-name frame))))
    (condition-case err
        (progn
          (wl-skia-smoke--grim-ppm "-g" (format "%d,%d 1x1"
                                                (or (plist-get output :x) 0)
                                                (or (plist-get output :y) 0)))
          nil)
      (error (error-message-string err)))))

(defun wl-skia-smoke--capture (frame)
  "A pixel source for FRAME: the hook, or a screenshot of its output.
In hook-free mode FRAME is fullscreen on its output (the driver, or
`wl-skia-smoke--with-fullscreen', puts it there) so the output's
screencopy is the frame; frame pixels map onto it by the size ratio, which
is 1 where the output's scale is the display's."
  (if wl-skia-smoke--hooks
      (list :hook frame)
    (pcase-let ((`(,w ,h ,data) (wl-skia-smoke--grim-ppm
                                 "-o" (wl-skia-smoke--output-name frame))))
      (list :ppm w h data
            (/ (float w) (frame-pixel-width frame))
            (/ (float h) (frame-pixel-height frame))))))

(defun wl-skia-smoke--sample (capture x y)
  "The (R G B) of CAPTURE at frame pixel X, Y, nil outside."
  (pcase capture
    (`(:hook ,frame)
     (let ((px (wl-skia-smoke--call 'pixel-at frame x y)))
       (and px (butlast px))))
    (`(:ppm ,w ,h ,data ,sx ,sy)
     (let ((px (floor (* (+ x 0.5) sx)))
           (py (floor (* (+ y 0.5) sy))))
       (and (<= 0 px) (< px w) (<= 0 py) (< py h)
            (let ((i (* 3 (+ (* py w) px))))
              (list (aref data i) (aref data (1+ i)) (aref data (+ i 2)))))))))

(defmacro wl-skia-smoke--rgb-red-p (r g b)
  "Whether the color R G B is the smoke's red, the text color."
  `(and (> ,r 200) (< ,g 60) (< ,b 60)))

(defmacro wl-skia-smoke--rgb-green-p (r g b)
  "Whether the color R G B is the smoke's pure green, the background."
  `(and (< ,r 60) (> ,g 200) (< ,b 60)))

(defmacro wl-skia-smoke--rgb-greenish-p (r g b)
  "Whether the color R G B is green blended with something: green dominates."
  `(and (> ,g (+ 40 ,r)) (> ,g (+ 40 ,b))))

(defun wl-skia-smoke--red-p (sample)
  "Whether SAMPLE, an (R G B) list, is the smoke's red."
  (and sample
       (wl-skia-smoke--rgb-red-p (nth 0 sample) (nth 1 sample) (nth 2 sample))))

(defun wl-skia-smoke--count-colors (capture rect)
  "Count red, pure green and greenish pixels of CAPTURE in RECT (X Y W H).
RECT is in frame pixels.  Return (RED GREEN GREENISH TOTAL), TOTAL the
pixels counted: of the frame for the hook, of the screenshot for a PPM."
  (pcase capture
    (`(:hook ,frame)
     (let ((c (wl-skia-smoke--call 'color-counts frame rect)))
       (list (nth 2 c) (nth 3 c) (+ (nth 3 c) (nth 4 c))
             (* (nth 2 rect) (nth 3 rect)))))
    (`(:ppm ,w ,h ,data ,sx ,sy)
     (let* ((px0 (max 0 (floor (* (nth 0 rect) sx))))
            (px1 (min w (floor (* (+ (nth 0 rect) (nth 2 rect)) sx))))
            (py0 (max 0 (floor (* (nth 1 rect) sy))))
            (py1 (min h (floor (* (+ (nth 1 rect) (nth 3 rect)) sy))))
            (py py0)
            (red 0) (green 0) (greenish 0))
       (while (< py py1)
         (let ((i (* 3 (+ (* py w) px0)))
               (end (* 3 (+ (* py w) px1))))
           (while (< i end)
             (let ((r (aref data i))
                   (g (aref data (1+ i)))
                   (b (aref data (+ i 2))))
               (cond ((wl-skia-smoke--rgb-red-p r g b)
                      (setq red (1+ red)))
                     ((wl-skia-smoke--rgb-green-p r g b)
                      (setq green (1+ green) greenish (1+ greenish)))
                     ((wl-skia-smoke--rgb-greenish-p r g b)
                      (setq greenish (1+ greenish)))))
             (setq i (+ i 3))))
         (setq py (1+ py)))
       (list red green greenish
             (* (max 0 (- px1 px0)) (max 0 (- py1 py0))))))))

(defun wl-skia-smoke--interior-rect (f)
  "A generous interior rectangle of F, in frame pixels, away from the edges."
  (let ((lw (frame-pixel-width f))
        (lh (frame-pixel-height f)))
    (list (/ lw 8) (/ lh 8) (/ lw 2) (/ lh 2))))

(defun wl-skia-smoke--wl-paste (&rest args)
  "What `wl-paste ARGS' reads: (:ok . TEXT), or (:error . MESSAGE).
The data wl-paste asks the compositor for comes from this Emacs, so it
is served while Emacs dispatches Wayland events, which only the
`sit-for' path does; a synchronous `call-process' would deadlock
against the selection it owns."
  (with-temp-buffer
    (let* ((process (make-process :name "wl-skia-smoke-wl-paste"
                                  :buffer (current-buffer)
                                  :command (append '("wl-paste" "-n") args)
                                  :connection-type 'pipe
                                  :noquery t
                                  :sentinel #'ignore))
           (deadline (+ (float-time) 10)))
      (while (and (process-live-p process) (< (float-time) deadline))
        (wl-skia-smoke--sit-for 0.1))
      (cond
       ((process-live-p process)
        (delete-process process)
        (cons :error (format "no answer within 10s: %s"
                             (string-trim (buffer-string)))))
       ((eq (process-exit-status process) 0)
        (cons :ok (buffer-string)))
       (t
        (cons :error (format "exit %s: %s" (process-exit-status process)
                             (string-trim (buffer-string)))))))))

(defun wl-skia-smoke--seat-has-keyboard-p (frame)
  "Whether the seat showing FRAME has a keyboard, as far as can be told.
Without one no input event ever reaches the client, and the selection it
sets carries no serial the compositor accepts.  Unknown counts as yes;
wl-paste reports a keyboardless seat itself."
  (cond
   (wl-skia-smoke--hooks
    (wl-skia-smoke--plist (wl-skia-smoke--call 'surface-state frame) :keyboard))
   ((eq (car wl-skia-smoke--compositor) 'sway)
    (with-temp-buffer
      (and (eq (call-process "swaymsg" nil t nil "-t" "get_inputs") 0)
           (progn (goto-char (point-min))
                  (search-forward "\"type\": \"keyboard\"" nil t)))))
   (t t)))

(defun wl-skia-smoke--check-other-client-reads (frame name expected &rest args)
  "Check NAME: `wl-paste ARGS' in another client reads EXPECTED.
FRAME tells whether the seat has a keyboard when wl-paste reads nothing."
  (pcase (apply #'wl-skia-smoke--wl-paste args)
    (`(:ok . ,text)
     (wl-skia-smoke--check name (equal text expected)
                           (format "wl-paste %s -> %S" args text)))
    (`(:error . ,message)
     (if (or (string-match-p "no keyboard" message)
             (and (string-match-p "Nothing is copied" message)
                  (not (wl-skia-smoke--seat-has-keyboard-p frame))))
         (wl-skia-smoke--skip
          name (format "wl-paste %s: %s; keyboardless seat, no input serial"
                       args message))
       (wl-skia-smoke--check name nil (format "wl-paste %s: %s" args message))))))

;;;; render

(defun wl-skia-smoke--group-render (f)
  "Check what frame F renders."
  (wl-skia-smoke--settle)
  (when (wl-skia-smoke--hook "framebuffer size invariants"
                             'framebuffer-size
                             'surface-state)
    (let* ((s (wl-skia-smoke--call 'framebuffer-size f))
           (rw (nth 0 s)) (rh (nth 1 s))
           (tw (nth 2 s)) (th (nth 3 s))
           (scale (nth 6 s))
           (state (wl-skia-smoke--call 'surface-state f))
           (aw (wl-skia-smoke--plist state :applied-width))
           (ah (wl-skia-smoke--plist state :applied-height))
           ;; Frames lay out in device pixels: the render target is the
           ;; frame's pixel size, the applied logical size times the scale.
           (ew (frame-pixel-width f))
           (eh (frame-pixel-height f)))
      ;; The color attachment is allocated at grow-only capacity (256px
      ;; steps, kept across shrinks), so it must contain the render
      ;; size, not equal it.
      (wl-skia-smoke--check "texture>=render" (and (>= tw rw) (>= th rh))
                            (format "render=%dx%d texture=%dx%d" rw rh tw th))
      (wl-skia-smoke--check "render==frame-pixels" (and (= rw ew) (= rh eh))
                            (format "render=%dx%d frame=%dx%d" rw rh ew eh))
      (wl-skia-smoke--check "render==applied*scale"
                            (and aw ah
                                 (= rw (wl-skia-smoke--half-up (* aw scale)))
                                 (= rh (wl-skia-smoke--half-up (* ah scale))))
                            (format "render=%dx%d applied=%Sx%S scale=%s"
                                    rw rh aw ah scale))))
  ;; Red text on green background.  Hook-free, the same screenshot shows
  ;; that the fullscreen frame covers its output: the screencopy is the
  ;; frame at the output's scale over the display's.
  (wl-skia-smoke--green-screen f (make-string 4000 ?H))
  (wl-skia-smoke--with-pixels (append (unless wl-skia-smoke--hooks
                                        '("fullscreen frame covers its output"
                                          "frame shown at output scale over display scale"))
                                      '("red text present" "green background present"))
    (let ((capture (wl-skia-smoke--capture f)))
      (unless wl-skia-smoke--hooks
        (pcase-let ((`(:ppm ,w ,h ,_ ,sx ,sy) capture)
                    (output-scale (plist-get
                                   (wl-skia-smoke--output-plist
                                    (cdr wl-skia-smoke--compositor)
                                    (wl-skia-smoke--output-name f))
                                   :scale))
                    (display-scale (wl-skia-smoke--display-scale f)))
          (wl-skia-smoke--check "fullscreen frame covers its output"
                                (and (> w 0) (> h 0)
                                     (wl-skia-smoke--near sx sy 0.01))
                                (format "screenshot=%dx%d frame=%dx%d" w h
                                        (frame-pixel-width f) (frame-pixel-height f)))
          (if (and output-scale display-scale)
              (wl-skia-smoke--check "frame shown at output scale over display scale"
                                    (wl-skia-smoke--near sx (/ output-scale display-scale)
                                                         0.01)
                                    (format "ratio=%.4f output=%s display=%s"
                                            sx output-scale display-scale))
            (wl-skia-smoke--skip "frame shown at output scale over display scale"
                                 "no compositor driver to ask for the output scale"))))
      (pcase-let ((`(,red ,green ,_ ,total)
                   (wl-skia-smoke--count-colors
                    capture (list 0 0 (frame-pixel-width f) (frame-pixel-height f)))))
        (wl-skia-smoke--check "red text present" (> red 1000)
                              (format "red=%d of %d" red total))
        (wl-skia-smoke--check "green background present" (> green 5000)
                              (format "green=%d of %d" green total)))))
  ;; Solid-fill uniformity (artifact detector).  Empty buffer on a green
  ;; background: the whole interior must be solid green.  Any black/other
  ;; pixel from a fractional-scale coverage gap (or a failure to repaint)
  ;; lowers the ratio.  fg red so stray glyphs show up as red, not green.
  (wl-skia-smoke--green-screen f)
  (wl-skia-smoke--check "solid-green buffer is empty"
                        (= (buffer-size (wl-skia-smoke--smoke-buffer)) 0)
                        (format "size=%d"
                                (buffer-size (wl-skia-smoke--smoke-buffer))))
  (redraw-frame f)
  (wl-skia-smoke--settle 4)
  (wl-skia-smoke--with-pixels '("solid-green interior uniform (>=0.999)")
    (pcase-let* ((rect (wl-skia-smoke--interior-rect f))
                 (capture (wl-skia-smoke--capture f))
                 (`(,red ,green ,_ ,total) (wl-skia-smoke--count-colors capture rect))
                 (ratio (wl-skia-smoke--ratio green total)))
      (when (and (< ratio 0.999)
                 wl-skia-smoke--hooks
                 (wl-skia-smoke--hook-fn 'dump-png))
        (wl-skia-smoke--call 'dump-png
                             (expand-file-name "pwayl-smoke-solid-fail.png"
                                               temporary-file-directory)
                             f))
      (wl-skia-smoke--check
       "solid-green interior uniform (>=0.999)" (>= ratio 0.999)
       (format "green=%d red=%d other=%d of %d px = %.4f (rect %S)"
               green red (- total green red) total ratio rect)))))

;;;; alpha

(defun wl-skia-smoke--group-alpha (f)
  "Check the alpha-background and alpha parameters on frame F."
  (let ((rect (wl-skia-smoke--interior-rect f)))
    (unwind-protect
        (progn
          (modify-frame-parameters f '((alpha-background . 50)))
          (wl-skia-smoke--green-screen f)
          (redraw-frame f)
          (wl-skia-smoke--settle 4)
          (wl-skia-smoke--with-hooks '("alpha-background switches render target to RGBA")
            (pcase-let* ((state (wl-skia-smoke--call 'surface-state f))
                         (c (wl-skia-smoke--call 'color-counts f rect))
                         (green (nth 3 c))
                         (translucent (nth 4 c))
                         (total (* (nth 2 rect) (nth 3 rect)))
                         (ratio (wl-skia-smoke--ratio translucent total)))
              (wl-skia-smoke--check "alpha-background switches render target to RGBA"
                                    (wl-skia-smoke--plist state :render-alpha)
                                    (format "%S" state))
              (wl-skia-smoke--check "alpha-background framebuffer is translucent green"
                                    (>= ratio 0.999)
                                    (format "green=%d translucent=%d of %d device px = %.4f"
                                            green translucent total ratio))))
          ;; Hook-free: the compositor blends the frame with what is
          ;; behind it, so the interior is green-dominated but no
          ;; longer pure green.
          (unless wl-skia-smoke--hooks
            (wl-skia-smoke--with-pixels '("alpha-background composites as blended green")
              (pcase-let* ((`(,_ ,green ,greenish ,total)
                            (wl-skia-smoke--count-colors (wl-skia-smoke--capture f) rect)))
                (wl-skia-smoke--check "alpha-background composites as blended green"
                                      (and (>= (wl-skia-smoke--ratio greenish total) 0.99)
                                           (< green (/ total 2)))
                                      (format "pure=%d greenish=%d of %d"
                                              green greenish total))))))
      (modify-frame-parameters f '((alpha-background . nil)))
      (redraw-frame f)
      (wl-skia-smoke--settle 4))
    (wl-skia-smoke--with-pixels '("alpha-background reset restores opaque pixels")
      (pcase-let* ((capture (wl-skia-smoke--capture f))
                   (`(,_ ,green ,greenish ,total)
                    (wl-skia-smoke--count-colors capture rect)))
        (wl-skia-smoke--check "alpha-background reset restores opaque pixels"
                              (and (> green 0) (= green greenish))
                              (format "pure=%d greenish=%d of %d" green greenish total))))
    (wl-skia-smoke--with-hooks '("alpha-background reset returns render target to RGB")
      (let ((state (wl-skia-smoke--call 'surface-state f)))
        (wl-skia-smoke--check "alpha-background reset returns render target to RGB"
                              (not (wl-skia-smoke--plist state :render-alpha))
                              (format "%S" state))))
    (unwind-protect
        (progn
          (modify-frame-parameters f '((alpha . 50)))
          (wl-skia-smoke--settle 4)
          (if wl-skia-smoke--hooks
              (let* ((state (wl-skia-smoke--call 'surface-state f))
                     (alpha (wl-skia-smoke--plist state :frame-alpha)))
                (wl-skia-smoke--check "alpha frame parameter state"
                                      (and (floatp alpha) (< (abs (- alpha 0.5)) 0.01))
                                      (format "%S" state)))
            (wl-skia-smoke--check "alpha frame parameter accepted"
                                  (equal (frame-parameter f 'alpha) 50)
                                  (format "%S" (frame-parameter f 'alpha)))))
      (modify-frame-parameters f '((alpha . nil)))
      (wl-skia-smoke--settle 4))))

;;;; present

(defun wl-skia-smoke--group-present (f)
  "Check how frame F presents."
  (wl-skia-smoke--green-screen f)
  (when (wl-skia-smoke--hook "presentation counters"
                             'presentation-stats
                             'framebuffer-size)
    (wl-skia-smoke--call 'presentation-stats f t)
    (wl-skia-smoke--settle 4)
    (let* ((stats (wl-skia-smoke--call 'presentation-stats f))
           (queued (wl-skia-smoke--stat stats 'queue-area-count))
           (queued-full (wl-skia-smoke--stat stats 'queue-full-count))
           (drawn (wl-skia-smoke--stat stats 'draw-count))
           (presented (wl-skia-smoke--stat stats 'present-count))
           (pixels (wl-skia-smoke--stat stats 'present-pixels))
           (feedback-supported (wl-skia-smoke--stat stats 'feedback-supported))
           (feedback-clock (wl-skia-smoke--stat stats 'feedback-clock-id))
           (feedback-requested (wl-skia-smoke--stat stats 'feedback-request-count))
           (feedback-presented
            (wl-skia-smoke--stat stats 'feedback-presented-count))
           (feedback-discarded
            (wl-skia-smoke--stat stats 'feedback-discarded-count))
           (feedback-sync-output
            (wl-skia-smoke--stat stats 'feedback-sync-output-count)))
      (wl-skia-smoke--check "presentation queue tracked"
                            (and (integerp queued)
                                 (integerp queued-full)
                                 (> (+ queued queued-full) 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation draw tracked"
                            (and (integerp drawn) (> drawn 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation swap tracked"
                            (and (integerp presented) (> presented 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation pixels tracked"
                            (and (integerp pixels) (> pixels 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation feedback protocol present"
                            feedback-supported
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation clock tracked"
                            (integerp feedback-clock)
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation feedback requested"
                            (and (integerp feedback-requested)
                                 (> feedback-requested 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation feedback delivered"
                            (and (integerp feedback-presented)
                                 (integerp feedback-discarded)
                                 (> (+ feedback-presented feedback-discarded) 0))
                            (format "%S" stats))
      (wl-skia-smoke--check "presentation feedback output tracked"
                            (and (integerp feedback-sync-output)
                                 (or (= feedback-presented 0)
                                     (> feedback-sync-output 0)))
                            (format "%S" stats)))
    ;; Partial present is opt-in: a Lisp variable on current builds,
    ;; the WL_SKIA_PARTIAL_PRESENT env var on older ones.
    (when (boundp 'pwayl-partial-present)
      (setq pwayl-partial-present t))
    (wl-skia-smoke--call 'presentation-stats f t)
    (with-current-buffer (wl-skia-smoke--smoke-buffer)
      (goto-char (point-max))
      (dotimes (i 6)
        (insert (char-to-string (+ ?a i)))
        (redisplay t)
        (wl-skia-smoke--sit-for 0.05)))
    (let* ((stats (wl-skia-smoke--call 'presentation-stats f))
           (queued (wl-skia-smoke--stat stats 'queue-area-count))
           (queued-full (wl-skia-smoke--stat stats 'queue-full-count))
           (last-rect (wl-skia-smoke--stat stats 'present-last-rect))
           (s (wl-skia-smoke--call 'framebuffer-size f))
           (rw (nth 0 s))
           (rh (nth 1 s)))
      ;; Frame-callback timeouts (compositor withholding callbacks
      ;; from an occluded window) legitimately force occasional
      ;; full presents, so only require that area damage flows.
      (wl-skia-smoke--check "presentation area damage tracked"
                            (and (integerp queued) (> queued 0)
                                 (integerp queued-full)
                                 (> queued queued-full))
                            (format "%S" stats))
      ;; A frame-callback timeout forces a full present (buffer age
      ;; lost), so tolerate a full last rect when the watchdog fired.
      (wl-skia-smoke--check "presentation last damage is partial"
                            (or (> (or (wl-skia-smoke--stat
                                        stats 'frame-callback-timeout-count)
                                       0)
                                   0)
                                (and (consp last-rect)
                                     (< (* (nth 2 last-rect) (nth 3 last-rect))
                                        (* rw rh))))
                            (format "%S" stats)))
    (when (boundp 'pwayl-partial-present)
      (setq pwayl-partial-present nil)))
  (when (wl-skia-smoke--hook "flush-frame presents dirty render target"
                             'presentation-stats
                             'flush-frame
                             'surface-state)
    (unwind-protect
        (progn
          (wl-skia-smoke--call 'presentation-stats f t)
          (redraw-frame f)
          (let ((state (wl-skia-smoke--call 'surface-state f)))
            (wl-skia-smoke--check "redraw-frame marks render target dirty"
                                  (wl-skia-smoke--plist state :render-dirty)
                                  (format "%S" state)))
          (wl-skia-smoke--call 'flush-frame f)
          (let* ((state (wl-skia-smoke--call 'surface-state f))
                 (stats (wl-skia-smoke--call 'presentation-stats f))
                 (presented (wl-skia-smoke--stat stats 'present-count)))
            (wl-skia-smoke--check "flush-frame presents dirty render target"
                                  (and (not (wl-skia-smoke--plist state :render-dirty))
                                       (integerp presented)
                                       (> presented 0))
                                  (format "state=%S stats=%S" state stats))))
      (redraw-display)
      (wl-skia-smoke--settle 4)))
  (unless wl-skia-smoke--hooks
    ;; Hook-free: an edit reaches the screen.
    (wl-skia-smoke--with-pixels '("edit reaches the screen")
      (pcase-let* ((before (wl-skia-smoke--capture f))
                   (_ (with-current-buffer (wl-skia-smoke--smoke-buffer)
                        (erase-buffer)
                        (insert (make-string 200 ?H))))
                   (_ (wl-skia-smoke--settle 4))
                   (after (wl-skia-smoke--capture f))
                   (rect (list 0 0 (frame-pixel-width f) (/ (frame-pixel-height f) 4)))
                   (`(,red-before . ,_) (wl-skia-smoke--count-colors before rect))
                   (`(,red-after . ,_) (wl-skia-smoke--count-colors after rect)))
        (wl-skia-smoke--check "edit reaches the screen"
                              (> red-after (+ red-before 500))
                              (format "red before=%d after=%d" red-before red-after))))))

;;;; selection

(defun wl-skia-smoke--group-selection (f)
  "Check the selections from frame F."
  (when (wl-skia-smoke--hook "selection state" 'selection-state)
    (let ((state (wl-skia-smoke--call 'selection-state)))
      (wl-skia-smoke--check "clipboard data device present"
                            (wl-skia-smoke--plist state :clipboard-device)
                            (format "%S" state))
      (wl-skia-smoke--check "primary selection device present"
                            (wl-skia-smoke--plist state :primary-device)
                            (format "%S" state))
      (wl-skia-smoke--check "dnd state tracked"
                            (integerp (wl-skia-smoke--plist state :dnd-drop-count))
                            (format "%S" state))))
  (let ((value (format "pwayl-smoke-clipboard-%d-%d" (emacs-pid) (floor (float-time))))
        (primary (format "pwayl-smoke-primary-%d-%d" (emacs-pid) (floor (float-time)))))
    (gui-backend-set-selection 'CLIPBOARD value)
    (wl-skia-smoke--settle 1)
    (wl-skia-smoke--check "clipboard owner"
                          (gui-backend-selection-owner-p 'CLIPBOARD)
                          "self-owned CLIPBOARD")
    (wl-skia-smoke--check "clipboard roundtrip"
                          (equal (gui-backend-get-selection 'CLIPBOARD 'UTF8_STRING)
                                 value)
                          value)
    (gui-backend-set-selection 'PRIMARY primary)
    (wl-skia-smoke--settle 1)
    (wl-skia-smoke--check "primary owner"
                          (gui-backend-selection-owner-p 'PRIMARY)
                          "self-owned PRIMARY")
    (wl-skia-smoke--check "primary roundtrip"
                          (equal (gui-backend-get-selection 'PRIMARY 'UTF8_STRING)
                                 primary)
                          primary)
    ;; A second client reads what this one offers.
    (if (not (executable-find "wl-paste"))
        (wl-skia-smoke--skip "clipboard readable by another client"
                             "wl-paste is not installed")
      (wl-skia-smoke--check-other-client-reads f "clipboard readable by another client"
                                               value)
      (wl-skia-smoke--check "clipboard still owned after the read"
                            (gui-backend-selection-owner-p 'CLIPBOARD)
                            "another client (a clipboard manager?) took CLIPBOARD")
      (wl-skia-smoke--check-other-client-reads f "primary readable by another client"
                                               primary "-p")
      (wl-skia-smoke--check "primary still owned after the read"
                            (gui-backend-selection-owner-p 'PRIMARY)
                            "another client (a clipboard manager?) took PRIMARY")))
  (let ((buf (get-buffer-create "*pwayl-smoke-select-all*")))
    (with-current-buffer buf
      (erase-buffer)
      (dotimes (i 200)
        (insert (format "selection smoke line %03d\n" i)))
      (goto-char (point-min)))
    (select-frame f)
    (set-window-buffer (frame-root-window f) buf)
    (select-window (frame-root-window f))
    (setq select-active-regions t)
    (execute-kbd-macro (kbd "C-x h"))
    (wl-skia-smoke--settle 2)
    (with-current-buffer buf
      (wl-skia-smoke--check "mark-whole-buffer activates region"
                            (and (region-active-p)
                                 (= (region-beginning) (point-min))
                                 (= (region-end) (point-max)))
                            (format "active=%S beg=%S end=%S size=%d"
                                    (region-active-p)
                                    (and (region-active-p) (region-beginning))
                                    (and (region-active-p) (region-end))
                                    (buffer-size)))
      (wl-skia-smoke--check "mark-whole-buffer primary owner"
                            (gui-backend-selection-owner-p 'PRIMARY)
                            "PRIMARY remains owned after select-all")
      (wl-skia-smoke--check "mark-whole-buffer primary contents"
                            (equal (gui-backend-get-selection 'PRIMARY 'UTF8_STRING)
                                   (buffer-string))
                            (format "selection-bytes=%d buffer-bytes=%d"
                                    (string-bytes (or (gui-backend-get-selection
                                                       'PRIMARY 'UTF8_STRING)
                                                      ""))
                                    (buffer-size))))))

;;;; cursor

(defun wl-skia-smoke--group-cursor (f)
  "Check the pointer and text cursors of frame F."
  (when (wl-skia-smoke--hook "pointer cursor shapes"
                             'cursor-state
                             'set-cursor)
    (let ((state (wl-skia-smoke--call 'cursor-state f)))
      (wl-skia-smoke--check "cursor theme loaded"
                            (wl-skia-smoke--plist state :theme)
                            (format "%S" state))
      (wl-skia-smoke--check "default cursor named"
                            (stringp (wl-skia-smoke--plist state :default))
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'text))
      (wl-skia-smoke--check "text cursor selected"
                            (equal (wl-skia-smoke--plist state :current)
                                   (wl-skia-smoke--plist state :text))
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'default))
      (wl-skia-smoke--check "default cursor selected"
                            (equal (wl-skia-smoke--plist state :current)
                                   (wl-skia-smoke--plist state :default))
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'hourglass))
      (wl-skia-smoke--check "hourglass cursor active"
                            (wl-skia-smoke--plist state :hourglass-visible)
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'hide-hourglass))
      (wl-skia-smoke--check "hourglass cursor hidden"
                            (not (wl-skia-smoke--plist state :hourglass-visible))
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'visible))
      (wl-skia-smoke--check "pointer invisible hook visible baseline"
                            (not (wl-skia-smoke--plist state :pointer-invisible))
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'invisible))
      (wl-skia-smoke--check "pointer invisible hook hides cursor"
                            (wl-skia-smoke--plist state :pointer-invisible)
                            (format "%S" state))
      (setq state (wl-skia-smoke--call 'set-cursor f 'visible))
      (wl-skia-smoke--check "pointer invisible hook restores cursor"
                            (not (wl-skia-smoke--plist state :pointer-invisible))
                            (format "%S" state)))
    (unwind-protect
        (progn
          (modify-frame-parameters f '((cursor-color . "#ff0000")
                                       (cursor-type . (bar . 5))))
          (wl-skia-smoke--settle 2)
          (let ((state (wl-skia-smoke--call 'cursor-state f)))
            (wl-skia-smoke--check "text cursor color parameter reaches backend"
                                  (let ((color (wl-skia-smoke--plist
                                                state :text-cursor-color)))
                                    (and (integerp color) (/= color 0)))
                                  (format "%S" state))
            (wl-skia-smoke--check "text cursor type parameter reaches backend"
                                  (and (eq (wl-skia-smoke--plist state
                                                                  :text-cursor-kind)
                                           'bar)
                                       (= (or (wl-skia-smoke--plist
                                               state :text-cursor-width)
                                              -1)
                                          5))
                                  (format "%S" state))))
      (modify-frame-parameters f '((cursor-color . "black")
                                   (cursor-type . box)))
      (wl-skia-smoke--settle 2))))

;;;; text-input

(defun wl-skia-smoke--group-text-input (f)
  "Check text input on frame F."
  (when (wl-skia-smoke--hook "text-input state" 'text-input-state)
    (let ((state (wl-skia-smoke--call 'text-input-state f)))
      (wl-skia-smoke--check "text-input manager present"
                            (wl-skia-smoke--plist state :manager)
                            (format "%S" state))
      (wl-skia-smoke--check "text-input object present"
                            (wl-skia-smoke--plist state :text-input)
                            (format "%S" state))
      (wl-skia-smoke--check "text-input counters tracked"
                            (and (integerp (wl-skia-smoke--plist state :request-serial))
                                 (integerp (wl-skia-smoke--plist state :done-serial))
                                 (integerp (wl-skia-smoke--plist state :enter-count))
                                 (integerp (wl-skia-smoke--plist state :commit-count)))
                            (format "%S" state))))
  (when (wl-skia-smoke--hook "text-input commit" 'text-input-commit)
    (with-current-buffer (window-buffer (frame-selected-window f))
      (let ((before (buffer-string))
            (events (wl-skia-smoke--call 'text-input-commit "az" f)))
        (wl-skia-smoke--check "text-input commit queues character input"
                              (equal events (list ?a ?z))
                              (format "%S" events))
        (wl-skia-smoke--check "text-input commit does not edit buffer directly"
                              (equal (buffer-string) before)
                              (format "before %S after %S" before (buffer-string)))))))

;;;; surface

(defun wl-skia-smoke--group-surface (f)
  "Check the surface, monitor and decoration state of frame F."
  (when (wl-skia-smoke--hook "toplevel surface role" 'surface-state)
    (let ((state (wl-skia-smoke--wait-for-monitor f)))
      (wl-skia-smoke--check "top-level surface role"
                            (and (wl-skia-smoke--plist state :toplevel)
                                 (not (wl-skia-smoke--plist state :subsurface))
                                 (not (wl-skia-smoke--plist state :popup))
                                 (not (wl-skia-smoke--plist state :tooltip)))
                            (format "%S" state))
      (wl-skia-smoke--check "surface entered monitor"
                            (wl-skia-smoke--plist state :monitor)
                            (format "%S" state))
      (modify-frame-parameters f '((title . "pwayl-smoke-title")))
      (wl-skia-smoke--settle 1)
      (setq state (wl-skia-smoke--call 'surface-state f))
      (wl-skia-smoke--check "toplevel title parameter reaches Wayland state"
                            (equal (wl-skia-smoke--plist state :title)
                                   "pwayl-smoke-title")
                            (format "%S" state))
      (modify-frame-parameters f '((title . nil)
                                   (name . "pwayl-smoke-name")))
      (wl-skia-smoke--settle 1)
      (setq state (wl-skia-smoke--call 'surface-state f))
      (wl-skia-smoke--check "toplevel name parameter reaches Wayland title"
                            (equal (wl-skia-smoke--plist state :title)
                                   "pwayl-smoke-name")
                            (format "%S" state))
      (modify-frame-parameters f '((name . "wl-skia-smoke")))))
  (let ((old-lines (frame-parameter f 'tab-bar-lines)))
    (unwind-protect
        (progn
          (modify-frame-parameters f '((tab-bar-lines . 1)))
          (wl-skia-smoke--settle 2)
          (let* ((geometry (frame-geometry f))
                 (tab-size (cdr (assq 'tab-bar-size geometry))))
            (wl-skia-smoke--check "tab bar lines parameter updates"
                                  (= (or (frame-parameter f 'tab-bar-lines) 0) 1)
                                  (format "%S" geometry))
            (wl-skia-smoke--check "tab bar height becomes visible"
                                  (and (consp tab-size) (> (cdr tab-size) 0))
                                  (format "%S" geometry))))
      (modify-frame-parameters
       f `((tab-bar-lines . ,(or old-lines 0))))
      (wl-skia-smoke--settle 2)))
  (let ((old-lines (frame-parameter f 'menu-bar-lines)))
    (unwind-protect
        (progn
          (modify-frame-parameters f '((menu-bar-lines . 1)))
          (wl-skia-smoke--settle 2)
          (let* ((geometry (frame-geometry f))
                 (menu-size (cdr (assq 'menu-bar-size geometry))))
            (wl-skia-smoke--check "menu bar lines parameter updates"
                                  (= (or (frame-parameter f 'menu-bar-lines) 0) 1)
                                  (format "%S" geometry))
            (wl-skia-smoke--check "menu bar height becomes visible"
                                  (and (consp menu-size) (> (cdr menu-size) 0))
                                  (format "%S" geometry))))
      (modify-frame-parameters
       f `((menu-bar-lines . ,(or old-lines 0))))
      (wl-skia-smoke--settle 2)))
  (when (wl-skia-smoke--hook "monitor protocol state" 'surface-state)
    (let ((state (wl-skia-smoke--wait-for-monitor f)))
      (wl-skia-smoke--check "monitor dimensions tracked"
                            (and (> (or (wl-skia-smoke--plist state :monitor-width) 0) 0)
                                 (> (or (wl-skia-smoke--plist state :monitor-height) 0) 0)
                                 (> (or (wl-skia-smoke--plist state :monitor-scale) 0) 0))
                            (format "%S" state))
      (wl-skia-smoke--check "xdg-output manager present"
                            (wl-skia-smoke--plist state :xdg-output-manager)
                            (format "%S" state))
      (wl-skia-smoke--check "monitor xdg-output created"
                            (wl-skia-smoke--plist state :monitor-xdg-output)
                            (format "%S" state))
      (wl-skia-smoke--check "monitor logical geometry tracked"
                            (and (wl-skia-smoke--plist state :monitor-logical-position)
                                 (wl-skia-smoke--plist state :monitor-logical-size)
                                 (> (or (wl-skia-smoke--plist state :monitor-logical-width)
                                        0)
                                    0)
                                 (> (or (wl-skia-smoke--plist state :monitor-logical-height)
                                        0)
                                    0))
                            (format "%S" state))
      (wl-skia-smoke--check "subcompositor present"
                            (wl-skia-smoke--plist state :subcompositor)
                            (format "%S" state))))
  (let* ((state (wl-skia-smoke--wait-for-monitor f))
         (monitors (display-monitor-attributes-list f))
         (mine (frame-monitor-attributes f)))
    (wl-skia-smoke--check "display monitor attributes present"
                          (and (consp monitors)
                               (assq 'geometry (car monitors))
                               (assq 'workarea (car monitors))
                               (assq 'mm-size (car monitors)))
                          (format "%S" monitors))
    (wl-skia-smoke--check "display monitor source is Wayland"
                          (equal (cdr (assq 'source (car monitors))) "Wayland")
                          (format "%S" monitors))
    (wl-skia-smoke--check "display monitor scale tracked"
                          (cl-every (lambda (m) (numberp (cdr (assq 'scale-factor m))))
                                    monitors)
                          (format "%S" monitors))
    (wl-skia-smoke--check "frame's monitor lists the frame"
                          (memq f (cdr (assq 'frames mine)))
                          (format "%S" mine))
    (wl-skia-smoke--check "display pixel size covers every monitor"
                          (cl-every (lambda (m)
                                      (let ((geometry (cdr (assq 'geometry m))))
                                        (and (>= (display-pixel-width f)
                                                 (+ (nth 0 geometry) (nth 2 geometry)))
                                             (>= (display-pixel-height f)
                                                 (+ (nth 1 geometry) (nth 3 geometry))))))
                                    monitors)
                          (format "display=%dx%d monitors=%S"
                                  (display-pixel-width f)
                                  (display-pixel-height f)
                                  monitors))
    (wl-skia-smoke--with-hooks '("frame's monitor geometry is its logical size times scale-factor")
      (wl-skia-smoke--check "frame's monitor geometry is its logical size times scale-factor"
                            (let* ((geometry (cdr (assq 'geometry mine)))
                                   (factor (cdr (assq 'scale-factor mine)))
                                   ;; A physical layout reports the mode
                                   ;; as the logical size.
                                   (per-unit (if (wl-skia-smoke--physical-layout-p state)
                                                 (/ 1.0 (wl-skia-smoke--plist state :monitor-scale))
                                               1.0)))
                              (and (wl-skia-smoke--plist state :monitor-logical-size)
                                   (numberp factor)
                                   (= (nth 2 geometry)
                                      (wl-skia-smoke--half-up
                                       (* factor per-unit
                                          (wl-skia-smoke--plist state :monitor-logical-width))))
                                   (= (nth 3 geometry)
                                      (wl-skia-smoke--half-up
                                       (* factor per-unit
                                          (wl-skia-smoke--plist state :monitor-logical-height))))))
                            (format "state=%S monitor=%S" state mine))))
  (when (wl-skia-smoke--hook "decoration and activation" 'surface-state)
    (let ((state (wl-skia-smoke--call 'surface-state f)))
      (if (not (wl-skia-smoke--plist state :decoration-manager))
          (dolist (name '("decoration manager present"
                          "toplevel decoration created"
                          "toplevel decoration configured"
                          "server-side decoration negotiated"))
            (wl-skia-smoke--skip name "the compositor offers no zxdg_decoration_manager_v1"))
        (wl-skia-smoke--check "decoration manager present"
                              (wl-skia-smoke--plist state :decoration-manager)
                              (format "%S" state))
        (wl-skia-smoke--check "toplevel decoration created"
                              (wl-skia-smoke--plist state :decoration)
                              (format "%S" state))
        (wl-skia-smoke--check "toplevel decoration configured"
                              (> (or (wl-skia-smoke--plist state :decoration-configure-count)
                                     0)
                                 0)
                              (format "%S" state))
        (wl-skia-smoke--check "server-side decoration negotiated"
                              (wl-skia-smoke--plist state :decoration-server-side)
                              (format "%S" state))))
    (let* ((state (wl-skia-smoke--call 'surface-state f))
           (request-before
            (wl-skia-smoke--plist state :activation-request-count))
           (done-before
            (wl-skia-smoke--plist state :activation-done-count))
           (activate-before
            (wl-skia-smoke--plist state :activation-activate-count)))
      (wl-skia-smoke--check "activation manager present"
                            (wl-skia-smoke--plist state :activation-manager)
                            (format "%S" state))
      (x-focus-frame f)
      (wl-skia-smoke--settle 4)
      (setq state (wl-skia-smoke--call 'surface-state f))
      (wl-skia-smoke--check "activation request issued"
                            (> (wl-skia-smoke--plist state :activation-request-count)
                               request-before)
                            (format "%S" state))
      (wl-skia-smoke--check "activation token completed"
                            (> (wl-skia-smoke--plist state :activation-done-count)
                               done-before)
                            (format "%S" state))
      (wl-skia-smoke--check "activation applied"
                            (> (wl-skia-smoke--plist state :activation-activate-count)
                               activate-before)
                            (format "%S" state))
      (wl-skia-smoke--check "activation tokens drained"
                            (= (wl-skia-smoke--plist state :activation-pending-count) 0)
                            (format "%S" state)))))

;;;; children

(defun wl-skia-smoke--group-children (f)
  "Check child, popup and tooltip frames of frame F."
  (let ((parent-scale (wl-skia-smoke--display-scale f))
        child)
    (condition-case err
        (unwind-protect
            (progn
              (setq child
                    (make-frame `((parent-frame . ,f)
                                  (width . 24)
                                  (height . 4)
                                  (left . 24)
                                  (top . 32)
                                  (minibuffer . nil)
                                  (undecorated . t)
                                  (visibility . t))))
              (wl-skia-smoke--settle 2)
              (wl-skia-smoke--check "child frame created"
                                    (and (frame-live-p child)
                                         (eq (frame-parent child) f))
                                    (format "parent=%S" (frame-parent child)))
              (when (wl-skia-smoke--hook "child frame subsurface" 'surface-state)
                (let ((state (wl-skia-smoke--call 'surface-state child)))
                  (wl-skia-smoke--check "child frame is subsurface"
                                        (and (wl-skia-smoke--plist state :parent)
                                             (wl-skia-smoke--plist state :subsurface)
                                             (not (wl-skia-smoke--plist state :popup))
                                             (not (wl-skia-smoke--plist state :tooltip))
                                             (not (wl-skia-smoke--plist state :toplevel)))
                                        (format "%S" state))
                  (wl-skia-smoke--check "child frame inherits scale"
                                        (< (abs (- (wl-skia-smoke--plist state :scale)
                                                   parent-scale))
                                           0.001)
                                        (format "%S parent-scale=%S"
                                                state parent-scale))
                  ;; Subsurface positions are logical; frame
                  ;; positions are device pixels.
                  (wl-skia-smoke--check "child frame initial position"
                                        (let ((sc (wl-skia-smoke--plist state :scale)))
                                          (and (= (wl-skia-smoke--plist state :x)
                                                  (wl-skia-smoke--half-up (/ 24 sc)))
                                               (= (wl-skia-smoke--plist state :y)
                                                  (wl-skia-smoke--half-up (/ 32 sc)))))
                                        (format "%S" state)))
                (set-frame-position child 48 56)
                (wl-skia-smoke--settle 2)
                (let ((state (wl-skia-smoke--call 'surface-state child)))
                  (wl-skia-smoke--check "child frame moves subsurface"
                                        (let ((sc (wl-skia-smoke--plist state :scale)))
                                          (and (= (wl-skia-smoke--plist state :x)
                                                  (wl-skia-smoke--half-up (/ 48 sc)))
                                               (= (wl-skia-smoke--plist state :y)
                                                  (wl-skia-smoke--half-up (/ 56 sc)))))
                                        (format "%S" state))))
              (wl-skia-smoke--check "child frame shares the parent's font"
                                    (= (wl-skia-smoke--font-px child)
                                       (wl-skia-smoke--font-px f))
                                    (format "child=%d parent=%d"
                                            (wl-skia-smoke--font-px child)
                                            (wl-skia-smoke--font-px f))))
          (when (and child (frame-live-p child))
            (delete-frame child t)))
      (error
       (wl-skia-smoke--check "child frame subsurface create" nil
                             (error-message-string err)))))
  (let ((parent-scale (wl-skia-smoke--display-scale f))
        popup)
    (condition-case err
        (unwind-protect
            (progn
              (setq popup
                    (make-frame `((parent-frame . ,f)
                                  (override-redirect . t)
                                  (width . 20)
                                  (height . 3)
                                  (left . 72)
                                  (top . 80)
                                  (minibuffer . nil)
                                  (undecorated . t)
                                  (visibility . t))))
              (wl-skia-smoke--settle 2)
              (wl-skia-smoke--check "popup frame created"
                                    (and (frame-live-p popup)
                                         (frame-visible-p popup))
                                    (format "%S" popup))
              (when (wl-skia-smoke--hook "popup frame xdg-popup" 'surface-state)
                (let ((state (wl-skia-smoke--call 'surface-state popup)))
                  (wl-skia-smoke--check "popup frame is xdg-popup"
                                        (and (wl-skia-smoke--plist state :parent)
                                             (wl-skia-smoke--plist state :popup)
                                             (not (wl-skia-smoke--plist state :tooltip))
                                             (not (wl-skia-smoke--plist state :toplevel))
                                             (not (wl-skia-smoke--plist state :subsurface)))
                                        (format "%S" state))
                  (wl-skia-smoke--check "popup frame inherits scale"
                                        (< (abs (- (wl-skia-smoke--plist state :scale)
                                                   parent-scale))
                                           0.001)
                                        (format "%S parent-scale=%S"
                                                state parent-scale))
                  (wl-skia-smoke--check "popup frame configured"
                                        (and (wl-skia-smoke--plist state :configured)
                                             (> (wl-skia-smoke--plist state :popup-width) 0)
                                             (> (wl-skia-smoke--plist state :popup-height) 0))
                                        (format "%S" state)))))
          (when (and popup (frame-live-p popup))
            (delete-frame popup t)))
      (error
       (wl-skia-smoke--check "popup frame xdg-popup create" nil
                             (error-message-string err)))))
  (wl-skia-smoke--check "tooltip functions present"
                        (and (fboundp 'x-show-tip) (fboundp 'x-hide-tip))
                        "x-show-tip x-hide-tip")
  (when (and (fboundp 'x-show-tip) (fboundp 'x-hide-tip))
    (condition-case err
        (progn
          (x-show-tip "Wayland tooltip smoke" f
                      '((left . 96)
                        (top . 104)
                        (background-color . "lightyellow")
                        (foreground-color . "black"))
                      1000 5 20)
          (wl-skia-smoke--settle 2)
          (let ((tip pwayl--tip-frame))
            (wl-skia-smoke--check "tooltip frame created"
                                  (and (framep tip) (frame-live-p tip)
                                       (frame-visible-p tip))
                                  (format "%S" tip))
            (when (and (framep tip) (frame-live-p tip))
              (wl-skia-smoke--check "tooltip frame marked internal"
                                    (not (memq tip (frame-list)))
                                    (format "frame-list=%S" (frame-list)))
              (when (wl-skia-smoke--hook "tooltip frame xdg-popup" 'surface-state)
                (let ((state (wl-skia-smoke--call 'surface-state tip)))
                  (wl-skia-smoke--check "tooltip frame is xdg-popup"
                                        (and (wl-skia-smoke--plist state :parent)
                                             (wl-skia-smoke--plist state :popup)
                                             (wl-skia-smoke--plist state :tooltip)
                                             (not (wl-skia-smoke--plist state :toplevel))
                                             (not (wl-skia-smoke--plist state :subsurface)))
                                        (format "%S" state))))))
          (let ((first-tip pwayl--tip-frame))
            (wl-skia-smoke--check "tooltip frame hidden" (x-hide-tip) "x-hide-tip")
            (wl-skia-smoke--check "tooltip frame cached invisible"
                                  (and (framep pwayl--tip-frame)
                                       (frame-live-p pwayl--tip-frame)
                                       (not (frame-visible-p pwayl--tip-frame)))
                                  (format "%S" pwayl--tip-frame))
            ;; Same parent and parameters: the cached frame must be
            ;; reused instead of created from scratch.
            (x-show-tip "Wayland tooltip smoke again" f
                        '((left . 96)
                          (top . 104)
                          (background-color . "lightyellow")
                          (foreground-color . "black"))
                        1000 5 20)
            (wl-skia-smoke--settle 2)
            (wl-skia-smoke--check "tooltip frame reused"
                                  (and (framep pwayl--tip-frame)
                                       (frame-live-p pwayl--tip-frame)
                                       (eq pwayl--tip-frame first-tip)
                                       (frame-visible-p pwayl--tip-frame))
                                  (format "first=%S now=%S" first-tip pwayl--tip-frame))
            (wl-skia-smoke--check "tooltip frame hidden again" (x-hide-tip)
                                  "x-hide-tip")))
      (error
       (ignore-errors (x-hide-tip))
       (wl-skia-smoke--check "tooltip frame xdg-popup create" nil
                             (error-message-string err))))))

;;;; menu

(defun wl-skia-smoke--group-menu (_f)
  "Check the menu model and renderer."
  (wl-skia-smoke--check "menu renderer present" (fboundp 'pwayl--menu-show)
                        "pwayl--menu-show")
  (wl-skia-smoke--check "menu row builder present" (fboundp 'pwayl--menu-build-rows)
                        "pwayl--menu-build-rows")
  (wl-skia-smoke--check "menu renderer active predicate present"
                        (fboundp 'menu-or-popup-active-p)
                        "menu-or-popup-active-p")
  (when (and (fboundp 'pwayl--menu-build-rows)
             (fboundp 'pwayl--menu-first-enabled)
             (fboundp 'pwayl--menu-row-id)
             (fboundp 'pwayl--menu-render))
    (let* ((menu (pwayl--menu-build-rows
                  "Smoke"
                  '((:kind pane :label "Pane")
                    (:kind item :id 7 :label "Open" :enabled t
                     :key "C-o")
                    (:kind item :id 8 :label "Disabled" :enabled nil)
                    (:kind separator)
                    (:kind item :id 9 :label "Toggle" :enabled t
                     :selected t :button toggle :indent 1))))
           (rows (car menu))
           (width (cadr menu))
           (selected (pwayl--menu-first-enabled rows))
           (buf (generate-new-buffer " *pwayl-menu-smoke*")))
      (unwind-protect
          (progn
            (wl-skia-smoke--check "menu rows built"
                                  (and (vectorp rows) (>= (length rows) 6)
                                       (integerp width) (> width 0))
                                  (format "rows=%S width=%S" rows width))
            (wl-skia-smoke--check "menu first enabled row selected"
                                  (equal (pwayl--menu-row-id rows selected) 7)
                                  (format "selected=%S rows=%S" selected rows))
            (pwayl--menu-render buf rows width selected)
            (with-current-buffer buf
              (goto-char (point-min))
              (forward-line selected)
              (wl-skia-smoke--check "menu render annotates selected row"
                                    (and (equal (get-text-property (point)
                                                                   'pwayl-menu-id)
                                                7)
                                         (eq (get-text-property (point) 'face)
                                             'highlight))
                                    (buffer-string))))
        (when (buffer-live-p buf)
          (kill-buffer buf)))))
  (when (boundp 'pwayl--menu-active)
    (let ((pwayl--menu-active t))
      (wl-skia-smoke--check "menu active predicate tracks active menu"
                            (and (fboundp 'menu-or-popup-active-p)
                                 (menu-or-popup-active-p))
                            "pwayl--menu-active")))
  (when (fboundp 'x-popup-menu)
    (condition-case err
        (let* ((gc-cons-threshold 0)
               (unread-command-events (list ?\r))
               (selection
                (x-popup-menu
                 t
                 '("Smoke popup"
                   ("Pane"
                    ("One" . one)
                    ("Two" . two))))))
          (wl-skia-smoke--check "x-popup-menu selects first item under GC pressure"
                                (eq selection 'one)
                                (format "%S" selection)))
      (error
       (wl-skia-smoke--check "x-popup-menu selects first item under GC pressure"
                             nil
                             (error-message-string err))))))

;;;; scale

(defconst wl-skia-smoke--slices 12
  "Rows of the sliced image: telega slices a photo into one row per line.")

(defun wl-skia-smoke--slice-buffer (ch)
  "A buffer showing a solid red photo as `wl-skia-smoke--slices' one-line slices.
The slices are cut at CH pixels, the line height of the frame they were
measured on, while the image itself is sized by the frame that displays
it (:height in `ch' units), as telega does."
  (let* ((width 60)
         (height (* 10 wl-skia-smoke--slices))
         (buf (get-buffer-create "*pwayl-smoke-slices*"))
         (spec (list 'image :type 'pbm
                     :data (concat (format "P6\n%d %d\n255\n" width height)
                                   (apply #'concat
                                          (make-list (* width height) "\377\0\0")))
                     :height (cons wl-skia-smoke--slices 'ch)
                     :ascent 'center)))
    (with-current-buffer buf
      (erase-buffer)
      (setq cursor-type nil
            truncate-lines t
            mode-line-format nil
            header-line-format nil
            tab-line-format nil
            line-spacing nil)
      (dotimes (i wl-skia-smoke--slices)
        (insert (propertize " " 'display
                            (list (list 'slice 0 (* i ch) 1.0 ch) spec))
                "\n"))
      (goto-char (point-min)))
    buf))

(defun wl-skia-smoke--show-buffer (frame buf)
  "Show BUF from its beginning in FRAME's selected window; return the window."
  (let ((w (frame-selected-window frame)))
    (set-window-buffer w buf)
    (set-window-start w (point-min))
    (set-window-point w (point-min))
    (force-window-update frame)
    (redraw-frame frame)
    (redisplay t)
    (wl-skia-smoke--sit-for 0.3)
    (redisplay t)
    (when wl-skia-smoke--hooks
      (wl-skia-smoke--call 'flush-frame frame))
    w))

(defun wl-skia-smoke--band-samples (capture window ch)
  "One (R G B) sample of CAPTURE per frame-pixel row down the image in WINDOW.
The image is 6 CH wide and `wl-skia-smoke--slices' CH tall; sample the
column through its middle, from the top of WINDOW's body."
  (let* ((body (window-body-pixel-edges window))
         (x (+ (nth 0 body) (* 3 ch) -1))
         (y0 (nth 1 body))
         samples)
    (dotimes (i (* wl-skia-smoke--slices ch))
      (push (wl-skia-smoke--sample capture x (+ y0 i)) samples))
    (nreverse samples)))

(defun wl-skia-smoke--band-gaps (samples)
  "Indices of the rows in SAMPLES that are not the image colour."
  (let ((i -1) gaps)
    (dolist (sample samples)
      (cl-incf i)
      (unless (wl-skia-smoke--red-p sample)
        (push i gaps)))
    (nreverse gaps)))

(defun wl-skia-smoke--capture-margin (capture)
  "Rows at each end of a band that a resampled CAPTURE blends with the rest.
One screenshot row integrates 1/ratio frame rows; 0 for the hook, which
reads the frame's own pixels."
  (pcase capture
    (`(:ppm ,_ ,_ ,_ ,sx ,_) (ceiling (/ 1.0 (min sx 1.0))))
    (_ 0)))

(defun wl-skia-smoke--band-and-below (frame window ch)
  "Capture FRAME and return (SAMPLES BELOW MARGIN) of the band in WINDOW.
SAMPLES is the band column cut at CH pixels with MARGIN edge rows
trimmed, BELOW the pixel just under the band."
  ;; A compositor that shows one frame at a time sends no frame
  ;; callbacks to the others, which then keep their old pixels.
  (select-frame-set-input-focus frame)
  (wl-skia-smoke--settle 4)
  (let* ((capture (wl-skia-smoke--capture frame))
         (margin (wl-skia-smoke--capture-margin capture))
         (samples (wl-skia-smoke--band-samples capture window ch))
         (body (window-body-pixel-edges window)))
    (list (seq-subseq samples margin (- (length samples) margin))
          (wl-skia-smoke--sample capture (+ (nth 0 body) (* 3 ch) -1)
                                 (+ (nth 1 body) (* wl-skia-smoke--slices ch)
                                    2 (* 2 margin)))
          margin)))

(defun wl-skia-smoke--check-sliced-image (f g)
  "Slices cut at F's line height render gap-free and identically on F and G."
  (let* ((ch (frame-char-height f))
         (buf (wl-skia-smoke--slice-buffer ch)))
    (unwind-protect
        (progn
          (wl-skia-smoke--check "sliced image: both frames share the line height"
                                (= ch (frame-char-height g))
                                (format "first=%d second=%d" ch (frame-char-height g)))
          (let ((wf (wl-skia-smoke--show-buffer f buf))
                (wg (wl-skia-smoke--show-buffer g buf)))
            (message nil)
            ;; One frame at a time: fullscreen frames on one output hide
            ;; each other.
            (wl-skia-smoke--with-pixels
                (list (format "sliced image gap-free on the first frame (%d slices of %d px)"
                              wl-skia-smoke--slices ch)
                      (format "sliced image gap-free on the second frame (%d slices of %d px)"
                              wl-skia-smoke--slices ch)
                      "sliced image band identical on both frames"
                      "row below the sliced image is background")
            (pcase-let* ((`(,sf ,_ ,mf)
                          (wl-skia-smoke--with-fullscreen
                           f (lambda () (wl-skia-smoke--band-and-below f wf ch))))
                         (`(,sg ,below ,mg)
                          (wl-skia-smoke--with-fullscreen
                           g (lambda () (wl-skia-smoke--band-and-below g wg ch))))
                         (margin (max mf mg))
                         (sf (seq-subseq sf (- margin mf) (- (length sf) (- margin mf))))
                         (sg (seq-subseq sg (- margin mg) (- (length sg) (- margin mg))))
                         (gaps-f (wl-skia-smoke--band-gaps sf))
                         (gaps-g (wl-skia-smoke--band-gaps sg)))
              (wl-skia-smoke--check
               (format "sliced image gap-free on the first frame (%d slices of %d px)"
                       wl-skia-smoke--slices ch)
               (and sf (null gaps-f))
               (format "rows=%d edge-margin=%d background-rows=%S first=%S last=%S"
                       (length sf) margin (seq-take gaps-f 8) (car sf) (car (last sf))))
              (wl-skia-smoke--check
               (format "sliced image gap-free on the second frame (%d slices of %d px)"
                       wl-skia-smoke--slices ch)
               (and sg (null gaps-g))
               (format "rows=%d edge-margin=%d background-rows=%S first=%S last=%S"
                       (length sg) margin (seq-take gaps-g 8) (car sg) (car (last sg))))
              (wl-skia-smoke--check "sliced image band identical on both frames"
                                    (and sf (equal (mapcar #'wl-skia-smoke--red-p sf)
                                                   (mapcar #'wl-skia-smoke--red-p sg)))
                                    (format "first=%S second=%S"
                                            (seq-take sf 3) (seq-take sg 3)))
              (wl-skia-smoke--check "row below the sliced image is background"
                                    (and below (not (wl-skia-smoke--red-p below)))
                                    (format "%S" below))))))
      (when (buffer-live-p buf)
        (kill-buffer buf)))))

(defun wl-skia-smoke--check-moved-frame (g compositor)
  "Move frame G through COMPOSITOR to an output of another scale.
Its metrics must not change."
  (let* ((outputs (cdr compositor))
         (here (wl-skia-smoke--output-plist outputs (wl-skia-smoke--output-name g)))
         (other (and here
                     (seq-find (lambda (o)
                                 (and (not (equal (plist-get o :name)
                                                  (plist-get here :name)))
                                      (not (wl-skia-smoke--near (plist-get o :scale)
                                                                (plist-get here :scale)))))
                               outputs))))
    (if (not other)
        (wl-skia-smoke--skip "frame moved to an output of another scale"
                             (format "%s outputs: %S" (car compositor)
                                     (mapcar (lambda (o) (list (plist-get o :name)
                                                               (plist-get o :scale)))
                                             outputs)))
      (let ((before (wl-skia-smoke--metrics g))
            (events wl-skia-smoke--font-render-events))
        (wl-skia-smoke--check "second frame reaches the other output"
                              (wl-skia-smoke--move-frame-to compositor g
                                                            (plist-get other :name))
                              (format "%s (scale %s) -> %s (scale %s), now on %S"
                                      (plist-get here :name) (plist-get here :scale)
                                      (plist-get other :name) (plist-get other :scale)
                                      (wl-skia-smoke--output-name g)))
        (wl-skia-smoke--settle 6)
        (let ((after (wl-skia-smoke--metrics g)))
          (wl-skia-smoke--check "move keeps the character cell, font, fringes and scale"
                                (wl-skia-smoke--same-cell-p before after)
                                (format "before=%S after=%S" before after))
          (wl-skia-smoke--check "move reloads no fonts"
                                (= events wl-skia-smoke--font-render-events)
                                (format "font-render events %d -> %d"
                                        events wl-skia-smoke--font-render-events))
          (wl-skia-smoke--with-hooks '("other output's device scale differs from the display's"
                                       "frame on the other output renders at the display scale")
            (if (plist-get after :monitor-device-scale)
                (wl-skia-smoke--check "other output's device scale differs from the display's"
                                      (not (wl-skia-smoke--near
                                            (plist-get after :monitor-device-scale)
                                            (plist-get after :display-scale)))
                                      (format "%S" after))
              (wl-skia-smoke--skip "other output's device scale differs from the display's"
                                   "the hooks predate :monitor-device-scale"))
            (wl-skia-smoke--check "frame on the other output renders at the display scale"
                                  (wl-skia-smoke--render-matches-p
                                   after (plist-get after :display-scale))
                                  (format "%S" after)))
          ;; Hook-free: the compositor shows the frame resampled, so the
          ;; output's screencopy is the frame at the other scale's ratio.
          (unless wl-skia-smoke--hooks
            (wl-skia-smoke--with-pixels
                '("frame on the other output is resampled by the compositor")
              (let* ((now (wl-skia-smoke--output-plist
                           outputs (wl-skia-smoke--output-name g)))
                     (shot (wl-skia-smoke--with-fullscreen
                            g (lambda ()
                                (append (wl-skia-smoke--capture g)
                                        (list (frame-pixel-width g)
                                              (frame-pixel-height g)))))))
                (pcase-let ((`(:ppm ,w ,h ,_ ,sx ,sy ,fw ,fh) shot))
                  (wl-skia-smoke--check
                   "frame on the other output is resampled by the compositor"
                   (and now (wl-skia-smoke--near sx sy 0.01)
                        (wl-skia-smoke--near
                         sx (/ (plist-get now :scale)
                               (plist-get after :display-scale))
                         0.01))
                   (format "screenshot=%dx%d frame=%dx%d ratio=%.4f output %s display %s"
                           w h fw fh sx (plist-get now :scale)
                           (plist-get after :display-scale))))))))))))

(defun wl-skia-smoke--check-output-scale-change (f compositor)
  "Change the scale of F's output through COMPOSITOR, check, and restore it."
  (let* ((name (wl-skia-smoke--output-name f))
         (outputs (cdr compositor))
         (output (wl-skia-smoke--output-plist outputs name))
         (old (plist-get output :scale))
         (new (if (< old 2.0) 2.0 1.0))
         (others (mapcar (lambda (o) (plist-get o :scale)) (remove output outputs)))
         (ds-old (apply #'max old others))
         (ds-new (apply #'max new others))
         (m0 (wl-skia-smoke--metrics f))
         child)
    (unwind-protect
        (progn
          (setq child (make-frame `((parent-frame . ,f)
                                    (width . 20) (height . 4)
                                    (left . 40) (top . 40)
                                    (minibuffer . nil)
                                    (undecorated . t)
                                    (no-accept-focus . t)
                                    (visibility . t))))
          (wl-skia-smoke--settle 2)
          (let ((events wl-skia-smoke--font-render-events))
            (wl-skia-smoke--set-output-scale compositor name new)
            (wl-skia-smoke--check
             (format "output scale %s -> %s: display scale becomes %s" old new ds-new)
             (wl-skia-smoke--wait-for
              (lambda () (wl-skia-smoke--near (wl-skia-smoke--display-scale f) ds-new))
              10)
             (format "display scale %S" (wl-skia-smoke--display-scale f)))
            (if (wl-skia-smoke--near ds-old ds-new)
                (wl-skia-smoke--skip "scale change re-lays frames out"
                                     "another output keeps the display scale")
              (wl-skia-smoke--check "scale change reloads fonts once"
                                    (wl-skia-smoke--wait-for
                                     (lambda () (>= wl-skia-smoke--font-render-events
                                                    (1+ events)))
                                     10)
                                    (format "font-render events %d -> %d"
                                            events wl-skia-smoke--font-render-events))
              (wl-skia-smoke--settle 6)
              (let ((m1 (wl-skia-smoke--metrics f))
                    (mc (wl-skia-smoke--metrics child)))
                (wl-skia-smoke--with-hooks '("frame re-laid out at the new scale"
                                             "render = logical * new scale")
                  (wl-skia-smoke--check "frame re-laid out at the new scale"
                                        (and (wl-skia-smoke--near (plist-get m1 :scale) ds-new)
                                             (wl-skia-smoke--near (plist-get m1 :fb-scale) ds-new)
                                             (or (null (plist-get m1 :display-resx))
                                                 (wl-skia-smoke--near (plist-get m1 :display-resx)
                                                                      (* 96 ds-new) 1e-3)))
                                        (format "%S" m1))
                  (wl-skia-smoke--check "render = logical * new scale"
                                        (wl-skia-smoke--render-matches-p m1 ds-new)
                                        (format "%S" m1)))
                (wl-skia-smoke--check "character cell scaled with the display"
                                      (wl-skia-smoke--near
                                       (plist-get m1 :char-height)
                                       (round (* (plist-get m0 :char-height)
                                                 (/ ds-new ds-old)))
                                       1)
                                      (format "%d -> %d" (plist-get m0 :char-height)
                                              (plist-get m1 :char-height)))
                (wl-skia-smoke--check "default fringes follow the scale"
                                      (equal (plist-get m1 :fringes)
                                             (list (round (* 8 ds-new))
                                                   (round (* 8 ds-new))))
                                      (format "%S" (plist-get m1 :fringes)))
                (wl-skia-smoke--check "child frame follows the display scale"
                                      (and (wl-skia-smoke--near (plist-get mc :display-scale)
                                                                ds-new)
                                           (or (null (plist-get mc :scale))
                                               (wl-skia-smoke--near (plist-get mc :scale) ds-new))
                                           (= (plist-get mc :font-px)
                                              (plist-get m1 :font-px)))
                                      (format "child=%S parent=%S" mc m1))
                (wl-skia-smoke--check "every monitor reports the new display scale"
                                      (wl-skia-smoke--all-monitors-at-p f ds-new)
                                      (format "%S" (display-monitor-attributes-list f)))
                (when (fboundp 'x-show-tip)
                  (unwind-protect
                      (progn
                        (x-show-tip "scale smoke" f nil 3)
                        (wl-skia-smoke--sit-for 0.4)
                        (let ((tip pwayl--tip-frame))
                          (wl-skia-smoke--check "tooltip follows the display scale"
                                                (and (framep tip) (frame-live-p tip)
                                                     (or (not wl-skia-smoke--hooks)
                                                         (wl-skia-smoke--near
                                                          (wl-skia-smoke--plist
                                                           (wl-skia-smoke--call
                                                            'surface-state tip)
                                                           :scale)
                                                          ds-new))
                                                     (= (wl-skia-smoke--font-px tip)
                                                        (plist-get m1 :font-px)))
                                                (format "tip font %S parent font %S"
                                                        (and (framep tip) (frame-live-p tip)
                                                             (wl-skia-smoke--font-px tip))
                                                        (plist-get m1 :font-px)))))
                    (ignore-errors (x-hide-tip)))))))
          (let ((events wl-skia-smoke--font-render-events))
            (wl-skia-smoke--set-output-scale compositor name old)
            (wl-skia-smoke--check
             (format "output scale restored to %s: display scale back to %s" old ds-old)
             (wl-skia-smoke--wait-for
              (lambda () (wl-skia-smoke--near (wl-skia-smoke--display-scale f) ds-old))
              10)
             (format "display scale %S" (wl-skia-smoke--display-scale f)))
            (unless (wl-skia-smoke--near ds-old ds-new)
              (wl-skia-smoke--check "restore reloads fonts once"
                                    (wl-skia-smoke--wait-for
                                     (lambda () (>= wl-skia-smoke--font-render-events
                                                    (1+ events)))
                                     10)
                                    (format "font-render events %d -> %d"
                                            events wl-skia-smoke--font-render-events))
              (wl-skia-smoke--settle 6)
              (let ((m2 (wl-skia-smoke--metrics f)))
                (wl-skia-smoke--check "character cell, font and fringes restored"
                                      (wl-skia-smoke--same-cell-p m0 m2)
                                      (format "before=%S after=%S" m0 m2))
                (wl-skia-smoke--with-hooks '("frame laid out at the restored scale")
                  (wl-skia-smoke--check "frame laid out at the restored scale"
                                        (wl-skia-smoke--render-matches-p m2 ds-old)
                                        (format "%S" m2)))))))
      (ignore-errors (x-hide-tip))
      (when (and child (frame-live-p child))
        (delete-frame child t))
      (wl-skia-smoke--set-output-scale compositor name old))))

(defun wl-skia-smoke--physical-layout-p (state)
  "Whether STATE's monitor is laid out in physical pixels, as pwayl decides.
Its logical size then equals its mode, the axes possibly swapped by a
transform, and its wl_output scale is above 1 (at 1 both layouts
coincide and the ratio rule applies)."
  (let ((w (wl-skia-smoke--plist state :monitor-width))
        (h (wl-skia-smoke--plist state :monitor-height))
        (lw (wl-skia-smoke--plist state :monitor-logical-width))
        (lh (wl-skia-smoke--plist state :monitor-logical-height))
        (s (wl-skia-smoke--plist state :monitor-scale)))
    (and (numberp s) (> s 1)
         (or (and (eql w lw) (eql h lh))
             (and (eql w lh) (eql h lw))))))

(defun wl-skia-smoke--expected-device-scale (state)
  "The device scale pwayl's rule derives from STATE's raw monitor fields.
In a physical layout the integer wl_output scale applies; else the mode
over the logical size on the longer axis, snapped to 1/120."
  (let ((w (wl-skia-smoke--plist state :monitor-width))
        (h (wl-skia-smoke--plist state :monitor-height))
        (lw (wl-skia-smoke--plist state :monitor-logical-width))
        (lh (wl-skia-smoke--plist state :monitor-logical-height))
        (s (wl-skia-smoke--plist state :monitor-scale)))
    (cond
     ((not (and (integerp w) (integerp h) (integerp lw) (integerp lh)
                (> w 0) (> h 0) (> lw 0) (> lh 0)))
      nil)
     ((wl-skia-smoke--physical-layout-p state)
      (float s))
     (t
      (/ (round (* 120.0 (/ (float (max w h)) (max lw lh)))) 120.0)))))

(defun wl-skia-smoke--check-device-scale-tier (f ds compositor)
  "Check F's monitor device scale and the display scale DS against the tier.
Both must follow the tier pwayl's rule picks for the raw wl_output and
xdg_output fields, DS only on a one-monitor display.  Those fields are
pwayl's own copies, so when COMPOSITOR is sway they are also held
against what swaymsg
reports for F's output, and when the runner promised a tier through
`wl-skia-smoke-expect-tier' the tier and scale are held against that."
  (let* ((state (wl-skia-smoke--wait-for-monitor f))
         (expected (wl-skia-smoke--expected-device-scale state))
         (device (wl-skia-smoke--plist state :monitor-device-scale))
         (count (wl-skia-smoke--plist state :monitor-count))
         (tier (if (wl-skia-smoke--physical-layout-p state) 'integer 'ratio))
         (detail (format (concat "%s tier: mode=%Sx%S logical=%Sx%S "
                                 "wl_output.scale=%S -> expected %S, device %S, "
                                 "display %S over %S monitor(s)")
                         tier
                         (wl-skia-smoke--plist state :monitor-width)
                         (wl-skia-smoke--plist state :monitor-height)
                         (wl-skia-smoke--plist state :monitor-logical-width)
                         (wl-skia-smoke--plist state :monitor-logical-height)
                         (wl-skia-smoke--plist state :monitor-scale)
                         expected device ds count))
         (output (and (eq (car compositor) 'sway)
                      (wl-skia-smoke--output-plist
                       (cdr compositor) (wl-skia-smoke--plist state :monitor-name)))))
    (wl-skia-smoke--check "monitor device scale follows the tier rule"
                          (and expected
                               (wl-skia-smoke--near device expected 1e-3)
                               (or (not (eql count 1))
                                   (wl-skia-smoke--near ds expected 1e-3)))
                          detail)
    (if output
        (wl-skia-smoke--check "monitor device scale and geometry match swaymsg"
                              (and (wl-skia-smoke--near device (plist-get output :scale) 1e-3)
                                   (eql (wl-skia-smoke--plist state :monitor-width)
                                        (plist-get output :mode-width))
                                   (eql (wl-skia-smoke--plist state :monitor-logical-width)
                                        (plist-get output :width)))
                              (format "swaymsg %s: scale %S mode-width %S width %S; %s"
                                      (plist-get output :name) (plist-get output :scale)
                                      (plist-get output :mode-width) (plist-get output :width)
                                      detail))
      (wl-skia-smoke--skip "monitor device scale and geometry match swaymsg"
                           "no sway driver for the frame's output"))
    (if wl-skia-smoke-expect-tier
        (wl-skia-smoke--check (format "device scale tier is the runner's %s"
                                      wl-skia-smoke-expect-tier)
                              (and (eq tier wl-skia-smoke-expect-tier)
                                   (or (null wl-skia-smoke-expect-display-scale)
                                       (not (eql count 1))
                                       (wl-skia-smoke--near
                                        device wl-skia-smoke-expect-display-scale
                                        1e-3)))
                              detail)
      (wl-skia-smoke--skip "device scale tier is the runner's"
                           "the runner promised no tier"))))

(defun wl-skia-smoke--group-scale (f)
  "Check the display scale from frame F."
  (let* ((m (wl-skia-smoke--metrics f))
         (ds (plist-get m :display-scale))
         (compositor wl-skia-smoke--compositor)
         (outputs (mapcar (lambda (o) (list (plist-get o :name) (plist-get o :scale)))
                          (cdr compositor)))
         (buffer (window-buffer (frame-selected-window f)))
         g)
    (unwind-protect
        (progn
          ;; A fullscreen frame hides the frames created or moved next.
          (unless wl-skia-smoke--hooks
            (wl-skia-smoke--fullscreen f nil))
          (wl-skia-smoke--check "display scale known"
                                (and (numberp ds) (> ds 0))
                                (format "%S" m))
          (if wl-skia-smoke-expect-display-scale
              (wl-skia-smoke--check (format "display scale is the runner's %s"
                                            wl-skia-smoke-expect-display-scale)
                                    (and (numberp ds)
                                         (wl-skia-smoke--near
                                          ds wl-skia-smoke-expect-display-scale
                                          1e-3))
                                    (format "display scale %S, the runner configured %S"
                                            ds wl-skia-smoke-expect-display-scale))
            (wl-skia-smoke--skip "display scale is the runner's"
                                 "the runner promised no display scale"))
          (if compositor
              (wl-skia-smoke--check "display scale is the maximum over the compositor's outputs"
                                    (and (numberp ds)
                                         (wl-skia-smoke--near
                                          ds (apply #'max (mapcar #'cadr outputs)) 1e-3))
                                    (format "display scale %S, %s outputs %S"
                                            ds (car compositor) outputs))
            (wl-skia-smoke--skip "display scale is the maximum over the compositor's outputs"
                                 "no compositor driver: neither EWM nor swaymsg"))
          (wl-skia-smoke--with-hooks '("display resolution is 96 dpi at the display scale"
                                       "frame laid out at the display scale"
                                       "render = logical * display scale"
                                       "monitor device scale follows the tier rule"
                                       "monitor device scale and geometry match swaymsg"
                                       "device scale tier is the runner's")
            (if (plist-get m :display-resx)
                (wl-skia-smoke--check "display resolution is 96 dpi at the display scale"
                                      (wl-skia-smoke--near (plist-get m :display-resx)
                                                           (* 96 ds) 1e-3)
                                      (format "resx=%S scale=%S" (plist-get m :display-resx) ds))
              (wl-skia-smoke--skip "display resolution is 96 dpi at the display scale"
                                   "the hooks predate :display-resx"))
            (wl-skia-smoke--check "frame laid out at the display scale"
                                  (and (wl-skia-smoke--near (plist-get m :scale) ds)
                                       (wl-skia-smoke--near (plist-get m :fb-scale) ds))
                                  (format "%S" m))
            (wl-skia-smoke--check "render = logical * display scale"
                                  (wl-skia-smoke--render-matches-p m ds)
                                  (format "%S" m))
            (wl-skia-smoke--check-device-scale-tier f ds compositor))
          (wl-skia-smoke--check "default fringes are 8 px at the display scale"
                                (equal (plist-get m :fringes)
                                       (list (round (* 8 ds)) (round (* 8 ds))))
                                (format "%S" (plist-get m :fringes)))
          (wl-skia-smoke--check "every monitor reports the display scale"
                                (wl-skia-smoke--all-monitors-at-p f ds)
                                (format "%S" (display-monitor-attributes-list f)))
          (setq g (wl-skia-smoke--make-toplevel "wl-skia-smoke-second"))
          (wl-skia-smoke--wait-for-monitor g)
          (wl-skia-smoke--settle 4)
          (let ((mg (wl-skia-smoke--metrics g)))
            (wl-skia-smoke--check "second frame shares the character cell, font, fringes and scale"
                                  (wl-skia-smoke--same-cell-p m mg)
                                  (format "first=%S second=%S" m mg))
            (wl-skia-smoke--with-hooks '("second frame renders at the display scale")
              (wl-skia-smoke--check "second frame renders at the display scale"
                                    (wl-skia-smoke--render-matches-p mg ds)
                                    (format "%S" mg))))
          (if compositor
              (wl-skia-smoke--check-moved-frame g compositor)
            (wl-skia-smoke--skip "frame moved to an output of another scale"
                                 "no compositor driver: neither EWM nor swaymsg"))
          (wl-skia-smoke--check-sliced-image f g)
          (if compositor
              (wl-skia-smoke--check-output-scale-change f compositor)
            (wl-skia-smoke--skip "runtime output scale change"
                                 "no compositor driver: neither EWM nor swaymsg")))
      (when (and g (frame-live-p g))
        (delete-frame g t))
      (when (buffer-live-p buffer)
        (set-window-buffer (frame-selected-window f) buffer))
      (wl-skia-smoke--settle 2))))

;;;; driver

(defconst wl-skia-smoke--group-order
  '(("render" . wl-skia-smoke--group-render)
    ("alpha" . wl-skia-smoke--group-alpha)
    ("present" . wl-skia-smoke--group-present)
    ("selection" . wl-skia-smoke--group-selection)
    ("cursor" . wl-skia-smoke--group-cursor)
    ("text-input" . wl-skia-smoke--group-text-input)
    ("surface" . wl-skia-smoke--group-surface)
    ("children" . wl-skia-smoke--group-children)
    ("menu" . wl-skia-smoke--group-menu)
    ("scale" . wl-skia-smoke--group-scale)))

(defun wl-skia-smoke--make-toplevel (name)
  "A new toplevel frame called NAME, through EWM when it hosts this Emacs.
EWM deletes toplevel frames it did not place; `ewm-frame-new' opens one
after the selected frame on the same output."
  (let ((frame (if (and (featurep 'ewm) (fboundp 'ewm-frame-new))
                   (ewm-frame-new)
                 (make-frame (list (cons 'name name))))))
    (modify-frame-parameters frame (list (cons 'name name)))
    frame))

(defun wl-skia-smoke--pick-frame ()
  "The frame to test.
A new one when `wl-skia-smoke-own-frame', else the selected pwayl frame,
else the first graphical one."
  (if wl-skia-smoke-own-frame
      (let ((f (wl-skia-smoke--make-toplevel "wl-skia-smoke")))
        (wl-skia-smoke--wait-for-monitor f)
        (select-frame-set-input-focus f)
        (wl-skia-smoke--settle 4)
        f)
    (or (and (eq (framep (selected-frame)) 'pwayl) (selected-frame))
        (cl-find-if (lambda (frame) (eq (framep frame) 'pwayl)) (frame-list))
        (cl-find-if #'display-graphic-p (frame-list))
        (error "No graphical Wayland frame found"))))

(defun wl-skia-smoke (&optional groups)
  "Run the Wayland Skia smoke checks on a live pwayl frame.
GROUPS is a list of group names, else `wl-skia-smoke-groups', else all.
Return the report string."
  (setq wl-skia-smoke--log nil
        wl-skia-smoke--abort nil
        wl-skia-smoke--pass 0
        wl-skia-smoke--fail 0
        wl-skia-smoke--skip 0
        wl-skia-smoke--groups (or groups wl-skia-smoke-groups '("all"))
        wl-skia-smoke--hooks (and (wl-skia-smoke--hook-fn 'surface-state)
                                  (wl-skia-smoke--hook-fn 'framebuffer-size)
                                  (wl-skia-smoke--hook-fn 'pixel-at)
                                  (wl-skia-smoke--hook-fn 'color-counts)
                                  t))
  (let* ((f (wl-skia-smoke--pick-frame))
         (background (face-attribute 'default :background f))
         (foreground (face-attribute 'default :foreground f))
         (buffer (window-buffer (frame-root-window f)))
         (fullscreen (frame-parameter f 'fullscreen)))
    (wl-skia-smoke--wait-for-monitor f)
    (setq wl-skia-smoke--compositor (wl-skia-smoke--find-compositor f)
          wl-skia-smoke--no-pixels (and (not wl-skia-smoke--hooks)
                                        (wl-skia-smoke--probe-pixels f)))
    (wl-skia-smoke--say "NOTE %s mode, frame %S on %S, groups %S, compositor %s %S%s"
                        (if wl-skia-smoke--hooks "hooks" "hook-free")
                        (frame-parameter f 'name)
                        (wl-skia-smoke--output-name f)
                        wl-skia-smoke--groups
                        (car wl-skia-smoke--compositor)
                        (mapcar (lambda (o) (list (plist-get o :name) (plist-get o :scale)))
                                (cdr wl-skia-smoke--compositor))
                        (if wl-skia-smoke--no-pixels
                            (format ", no pixel source: %s" wl-skia-smoke--no-pixels)
                          ""))
    (unwind-protect
        (progn
          ;; Hook-free pixels are the screencopy of the output the frame
          ;; covers; the scale group lifts this before it creates and
          ;; moves frames, and captures those one at a time.
          (unless (or wl-skia-smoke--hooks wl-skia-smoke--no-pixels)
            (wl-skia-smoke--fullscreen f t))
          (catch 'wl-skia-smoke--frame-lost
            (dolist (group wl-skia-smoke--group-order)
              (when (wl-skia-smoke--group-selected-p (car group))
                (wl-skia-smoke--say "---- %s ----" (car group))
                (condition-case err
                    (funcall (cdr group) f)
                  (error
                   (wl-skia-smoke--check (format "%s group completes" (car group)) nil
                                         (error-message-string err))))
                (when wl-skia-smoke--abort
                  (wl-skia-smoke--check
                   "run completes" nil
                   (format (concat "aborted by the runner during the %s group; "
                                   "the remaining groups were not run")
                           (car group)))
                  (throw 'wl-skia-smoke--frame-lost nil))
                (unless (frame-live-p f)
                  (wl-skia-smoke--check
                   "frame survives the run" nil
                   (format (concat "the frame died during the %s group: the "
                                   "compositor closed the connection (a protocol "
                                   "error, see its log); the remaining groups "
                                   "were not run")
                           (car group)))
                  (throw 'wl-skia-smoke--frame-lost nil))))))
      (ignore-errors
        (set-face-attribute 'default f
                            :background background :foreground foreground))
      (ignore-errors
        (when (buffer-live-p buffer)
          (set-window-buffer (frame-root-window f) buffer)))
      (ignore-errors
        (unless wl-skia-smoke--hooks
          (set-frame-parameter f 'fullscreen fullscreen)))
      (when (and wl-skia-smoke-own-frame (frame-live-p f)
                 (> (length (frame-list)) 1))
        (ignore-errors (delete-frame f t))))
    (wl-skia-smoke--say "---- %d passed, %d failed, %d skipped ----"
                        wl-skia-smoke--pass wl-skia-smoke--fail wl-skia-smoke--skip)
    (mapconcat #'identity (nreverse wl-skia-smoke--log) "\n")))

(provide 'wl-skia-smoke)
;;; wl-skia-smoke.el ends here
