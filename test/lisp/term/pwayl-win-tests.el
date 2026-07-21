;;; pwayl-win-tests.el --- Wayland display tests  -*- lexical-binding: t -*-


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

;; Tests for the Lisp side of the Wayland backend: menu layout,
;; scrolling and positioning, and tooltip geometry from
;; lisp/term/pwayl-win.el.  These are pure functions, so the tests
;; run in batch on any Emacs built with Wayland support and skip
;; elsewhere (pwayl-win.el refuses to load on other builds).

;;; Code:

(require 'cl-lib)
(require 'ert)

(when (featurep 'pwayl)
  (require 'term/pwayl-win))

(declare-function pwayl--menu-ancestor-menu-frame-p "term/pwayl-win"
                  (frame menu-frame))
(declare-function pwayl--menu-motion-on-parent-row-p "term/pwayl-win"
                  (event menu-frame parent-row))
(declare-function pwayl--menu-build-rows "term/pwayl-win"
                  (title model))
(declare-function pwayl--menu-bar-items "term/pwayl-win" ())
(declare-function pwayl--menu-bar-neighbor-position "term/pwayl-win"
                  (frame x delta))
(declare-function pwayl--menu-clamp-scroll "term/pwayl-win"
                  (rows visible-rows selected offset))
(declare-function pwayl--menu-display-help "term/pwayl-win"
                  (help previous-help))
(declare-function pwayl--menu-face-colors "term/pwayl-win"
                  (frame))
(declare-function pwayl--menu-fit-size "term/pwayl-win"
                  (parent cols rows))
(declare-function pwayl--menu-frame-parameters "term/pwayl-win"
                  (parent x y cols rows grab))
(declare-function pwayl--menu-normalize-model "term/pwayl-win"
                  (model))
(declare-function pwayl--menu-position "term/pwayl-win"
                  (parent x y cols rows &optional flip))
(declare-function pwayl--menu-render "term/pwayl-win"
                  (buffer rows width selected &optional offset visible-rows))
(declare-function pwayl--menu-row-enabled-p "term/pwayl-win"
                  (row))
(declare-function pwayl--menu-row-submenu "term/pwayl-win"
                  (rows selected))
(declare-function pwayl--tip-pointer-position "term/pwayl-win"
                  (parent))
(declare-function pwayl--menu-root-frame-position "term/pwayl-win"
                  (frame))

(defun pwayl-tests--skip-unless (condition reason)
  "Skip the current ERT test unless CONDITION is non-nil.
REASON describes the missing test prerequisite."
  (unless condition
    (ert-skip reason)))


(ert-deftest pwayl-tests/menu-text-layout ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let* ((menu
          (pwayl--menu-build-rows
           nil
           (list (list :kind 'item :id 1 :label "Copy"
                       :enabled t :key "M-w")
                 (list :kind 'separator)
                 (list :kind 'item :id 2 :label "Options"
                       :enabled t
                       :help "Open nested options"
                       :submenu (list (list :kind 'item :id 3
                                            :label "Nested"
                                            :enabled t)))
                 (list :kind 'item :id 4 :label "Checked"
                       :enabled t :button 'toggle :selected t))))
         (rows (car menu))
         (width (cadr menu))
         (texts (mapcar (lambda (row) (plist-get row :text))
                        (append rows nil))))
    (dolist (text texts)
      (should (= (string-width text) width)))
    (should-not (string-match-p "\\[x\\]\\|(o)\\| >\\|---"
                                (mapconcat #'identity texts "\n")))
    (should (string-match-p "✓" (nth 3 texts)))
    (should (string-match-p "›" (nth 2 texts)))
    (should (equal (plist-get (aref rows 2) :help)
                   "Open nested options"))
    (should (string-match-p "\\` *\\'" (nth 1 texts)))
    (with-temp-buffer
      (pwayl--menu-render (current-buffer) rows width 0)
      (goto-char (point-min))
      (forward-line 1)
      (should (equal (get-text-property (point) 'face)
                     '(:inherit shadow :strike-through t))))))

(ert-deftest pwayl-tests/menu-normalize-c-model ()
  "A flat pwaylmenu.c-style model with :indent levels nests correctly."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let* ((model
          ;; Mirrors pwayl_menu_build_model output: flat entries with
          ;; :indent depths, plain `toggle'/`radio' button symbols, and
          ;; a disabled submenu parent followed by its children.
          (list
           (list :kind 'item :id 4 :label "Open" :enabled t
                 :selected nil :button nil :key "C-x C-f" :help nil
                 :indent 0)
           (list :kind 'item :id 22 :label "More" :enabled nil
                 :selected nil :button nil :key nil :help nil
                 :indent 0)
           (list :kind 'item :id 40 :label "Toggle" :enabled t
                 :selected t :button 'toggle :key nil :help nil
                 :indent 1)
           (list :kind 'item :id 58 :label "Radio" :enabled t
                 :selected t :button 'radio :key nil :help nil
                 :indent 1)
           (list :kind 'separator :indent 0)
           (list :kind 'item :id 76 :label "Quit" :enabled t
                 :selected nil :button nil :key nil :help nil
                 :indent 0)))
         (nested (pwayl--menu-normalize-model model)))
    (should (= (length nested) 4))
    (pcase-let ((`(,open ,more ,separator ,quit) nested))
      (should (equal (plist-get open :label) "Open"))
      (should-not (plist-get open :submenu))
      (should (eq (plist-get separator :kind) 'separator))
      (should (equal (plist-get quit :label) "Quit"))
      ;; The deeper entries hang off their parent ...
      (let ((children (plist-get more :submenu)))
        (should (= (length children) 2))
        (should (equal (plist-get (car children) :label) "Toggle"))
        (should (eq (plist-get (car children) :button) 'toggle))
        (should (eq (plist-get (cadr children) :button) 'radio)))
      ;; ... and the parent's own enable state passes through: a
      ;; disabled submenu parent stays disabled and unopenable.
      (should-not (plist-get more :enabled))
      (pcase-let ((`(,rows ,_width) (pwayl--menu-build-rows nil nested)))
        (should-not (pwayl--menu-row-enabled-p (aref rows 1)))
        (should-not (pwayl--menu-row-submenu rows 1))
        (should (string-match-p "›" (plist-get (aref rows 1) :text))))
      ;; The check mark and radio indicators render from the plain
      ;; button symbols the C bridge emits.
      (pcase-let ((`(,rows ,_width)
                   (pwayl--menu-build-rows
                    nil (plist-get more :submenu))))
        (should (string-match-p "✓" (plist-get (aref rows 0) :text)))
        (should (string-match-p "•" (plist-get (aref rows 1) :text)))))))

(ert-deftest pwayl-tests/menu-render-selection-update ()
  "Selection-only re-renders take the two-line path with equal output."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let* ((menu (pwayl--menu-build-rows
                nil
                (cl-loop for index below 4
                         collect (list :kind 'item :id index
                                       :label (format "Item %d" index)
                                       :enabled t))))
         (rows (car menu))
         (width (cadr menu))
         (full (with-temp-buffer
                 (pwayl--menu-render (current-buffer) rows width 2 0 4)
                 (buffer-string))))
    (with-temp-buffer
      (pwayl--menu-render (current-buffer) rows width 0 0 4)
      (goto-char (point-min))
      (should (eq (get-text-property (point) 'face) 'highlight))
      ;; Only the selection changes: the partial update must produce
      ;; exactly what a full render of the new selection would.
      (pwayl--menu-render (current-buffer) rows width 2 0 4)
      (should (equal-including-properties (buffer-string) full))
      (goto-char (point-min))
      (should (eq (get-text-property (point) 'face) 'default))
      (forward-line 2)
      (should (eq (get-text-property (point) 'face) 'highlight)))))

(ert-deftest pwayl-tests/menu-scroll-rendering ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let* ((menu
          (pwayl--menu-build-rows
           nil
           (cl-loop for index from 0 below 6
                    collect (list :kind 'item :id index
                                  :label (format "Item %d" index)
                                  :enabled t))))
         (rows (car menu))
         (width (cadr menu))
         (offset (pwayl--menu-clamp-scroll rows 3 4 0)))
    (should (= offset 2))
    (with-temp-buffer
      (pwayl--menu-render (current-buffer) rows width 4 offset 3)
      (let ((text (buffer-string)))
        (should (string-match-p "Item 2" text))
        (should (string-match-p "Item 4" text))
        (should-not (string-match-p "Item 1" text)))
      (goto-char (point-min))
      (forward-line 2)
      (should (eq (get-text-property (point) 'pwayl-menu-row) 4))
      (should (eq (get-text-property (point) 'face) 'highlight)))))

(ert-deftest pwayl-tests/menu-help-display ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let (seen)
    (let ((show-help-function (lambda (help) (push help seen)))
          (tooltip-mode nil))
      (should (equal (pwayl--menu-display-help "Help text" nil)
                     "Help text"))
      (should (null (pwayl--menu-display-help nil "Help text"))))
    (should (equal seen '(nil "Help text")))))

(ert-deftest pwayl-tests/menu-colors-use-menu-face ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'face-attribute)
             (lambda (face attribute &optional _frame _inherit)
               (pcase (list face attribute)
                 (`(default :foreground) "white")
                 (`(default :background) "black")
                 (`(menu :inverse-video) t)
                 (_ 'unspecified)))))
    (should (equal (pwayl--menu-face-colors (selected-frame))
                   '("black" . "white")))
    (let ((params (pwayl--menu-frame-parameters
                   (selected-frame) 1 2 3 4 nil)))
      (should (equal (alist-get 'foreground-color params) "black"))
      (should (equal (alist-get 'background-color params) "white"))))
  (cl-letf (((symbol-function 'face-attribute)
             (lambda (face attribute &optional _frame _inherit)
               (pcase (list face attribute)
                 (`(default :foreground) "white")
                 (`(default :background) "black")
                 (`(menu :foreground) "gray10")
                 (`(menu :background) "gray95")
                 (`(menu :inverse-video) 'unspecified)
                 (_ 'unspecified)))))
    (should (equal (pwayl--menu-face-colors (selected-frame))
                   '("gray10" . "gray95")))))


(ert-deftest pwayl-tests/menu-bar-neighbor-position ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let ((map (make-sparse-keymap)))
    (define-key map [file] '(menu-item "File" ignore))
    (define-key map [edit] '(menu-item "Edit" ignore))
    (define-key map [help] '(menu-item "Help" ignore))
    (cl-letf (((symbol-function 'menu-bar-keymap)
               (lambda (&optional _keymap) map))
              ((symbol-function 'frame-char-width) (lambda (_frame) 10)))
      (should (equal (pwayl--menu-bar-neighbor-position
                      (selected-frame) 0 1)
                     '(50 . 0)))
      (should (equal (pwayl--menu-bar-neighbor-position
                      (selected-frame) 0 -1)
                     '(100 . 0))))))

(ert-deftest pwayl-tests/menu-bar-items-wide-and-dynamic-labels ()
  "The column mirror tracks display_menu_bar for wide-char labels.
Wide-character labels advance by their display width with no
trailing gap, exactly like display_string's field-width layout,
and dynamic (non-string) menu-item names are skipped instead of
signaling `wrong-type-argument'."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let ((map (make-sparse-keymap)))
    ;; `define-key' pushes to the front of a sparse keymap, so define
    ;; in reverse display order: the walk sees file, dyn, edit.
    (define-key map [edit] '(menu-item "Edit" ignore))
    ;; parse_menu_item evaluates dynamic name forms; the mirror
    ;; cannot, so it must skip them without erroring.
    (define-key map [dyn] '(menu-item (concat "D" "yn") ignore))
    ;; Display width 8, but only 4 characters: display_menu_bar
    ;; advances by max(8, 4 + 1) = 8, so "Edit" starts at column 8.
    (define-key map [file] '(menu-item "ファイル" ignore))
    (cl-letf (((symbol-function 'menu-bar-keymap)
               (lambda (&optional _keymap) map))
              ((symbol-function 'frame-char-width) (lambda (_frame) 10)))
      (should (equal (pwayl--menu-bar-items)
                     '((file 0 7) (edit 8 12))))
      (should (equal (pwayl--menu-bar-neighbor-position
                      (selected-frame) 0 1)
                     '(80 . 0)))
      (should (equal (pwayl--menu-bar-neighbor-position
                      (selected-frame) 80 -1)
                     '(0 . 0))))))

(ert-deftest pwayl-tests/menu-labels-sanitized ()
  "Control characters in labels never desync buffer lines from rows."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (pcase-let* ((`(,rows ,width)
                (pwayl--menu-build-rows
                 "Ti\ntle"
                 (list (list :kind 'item :id 1 :label "One\nTwo"
                             :enabled t :key "C-x\t1")
                       (list :kind 'pane :label "Pa\nne")
                       (list :kind 'item :id 2 :label "Plain"
                             :enabled t)))))
    (cl-loop for row across rows
             for text = (plist-get row :text)
             do (should-not (string-match-p "[\n\t]" text))
             do (should (= (string-width text) width)))
    (with-temp-buffer
      (pwayl--menu-render (current-buffer) rows width 0)
      ;; One buffer line per row: hit-testing and the two-line
      ;; selection re-render both address lines by row index.
      (should (= (count-lines (point-min) (point-max))
                 (length rows))))))

(ert-deftest pwayl-tests/menu-motion-on-parent-row ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-parameter)
             (lambda (frame parameter)
               (and (eq frame 'submenu) (eq parameter 'parent-frame)
                    'parent)))
            ((symbol-function 'pwayl--menu-event-frame)
             (lambda (event) (car event)))
            ((symbol-function 'event-start) (lambda (event) (cdr event)))
            ((symbol-function 'posn-col-row)
             (lambda (posn &optional _whole) posn)))
    ;; Motion over the parent's spawning row keeps the submenu open.
    (should (pwayl--menu-motion-on-parent-row-p
             (cons 'parent (cons 0 3)) 'submenu 3))
    ;; A different parent row does not.
    (should-not (pwayl--menu-motion-on-parent-row-p
                 (cons 'parent (cons 0 4)) 'submenu 3))
    ;; Motion over a non-parent (e.g. grandparent) frame does not.
    (should-not (pwayl--menu-motion-on-parent-row-p
                 (cons 'grandparent (cons 0 3)) 'submenu 3))
    ;; No parent row recorded (top-level menu) does not.
    (should-not (pwayl--menu-motion-on-parent-row-p
                 (cons 'parent (cons 0 3)) 'submenu nil))))

(ert-deftest pwayl-tests/menu-ancestor-walk-requires-menu-frames ()
  "Only frames marked `pwayl-menu' count as ancestor menu levels.
A posframe-style override-redirect parent frame is not a menu, so
motion over it must not read as \"pointer back over an ancestor
menu\", and its menus are not submenus."
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (should (eq (alist-get 'pwayl-menu
                         (pwayl--menu-frame-parameters
                          (selected-frame) 0 0 4 3 nil))
              t))
  (let ((frames '(root posframe parent-menu menu)))
    (cl-letf (((symbol-function 'framep)
               (lambda (frame) (memq frame frames)))
              ((symbol-function 'frame-live-p)
               (lambda (frame) (memq frame frames)))
              ((symbol-function 'frame-parameter)
               (lambda (frame parameter)
                 (pcase (list frame parameter)
                   ('(menu parent-frame) 'parent-menu)
                   ('(menu pwayl-menu) t)
                   ('(menu override-redirect) t)
                   ('(parent-menu parent-frame) 'posframe)
                   ('(parent-menu pwayl-menu) t)
                   ('(parent-menu override-redirect) t)
                   ('(posframe parent-frame) 'root)
                   ('(posframe override-redirect) t)
                   (_ nil)))))
      (should (pwayl--menu-ancestor-menu-frame-p 'parent-menu 'menu))
      ;; The override-redirect posframe above the menu chain is not
      ;; a menu ancestor, and neither is the root frame.
      (should-not (pwayl--menu-ancestor-menu-frame-p 'posframe 'menu))
      (should-not (pwayl--menu-ancestor-menu-frame-p 'root 'menu)))))

(ert-deftest pwayl-tests/menu-position-clamps-to-root-frame ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-char-width) (lambda (_frame) 10))
            ((symbol-function 'frame-char-height) (lambda (_frame) 10))
            ((symbol-function 'frame-pixel-width) (lambda (_frame) 100))
            ((symbol-function 'frame-pixel-height) (lambda (_frame) 100))
            ((symbol-function 'frame-parameter) (lambda (&rest _) nil)))
    (should (equal (pwayl--menu-fit-size (selected-frame) 20 20)
                   '(9 9)))
    (should (equal (pwayl--menu-position (selected-frame) 90 90 5 2)
                   '(44 . 74)))
    (should (equal (pwayl--menu-position (selected-frame) -10 -10 5 2)
                   '(0 . 0)))))

(ert-deftest pwayl-tests/menu-help-display-uses-show-help-function ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (let (shown)
    (cl-letf (((symbol-value 'show-help-function)
               (lambda (msg) (push msg shown))))
      (should (equal (pwayl--menu-display-help "Help" nil) "Help"))
      (should (equal (pwayl--menu-display-help "Help" "Help") "Help"))
      (should (null (pwayl--menu-display-help nil "Help")))
      (should (equal shown '(nil "Help"))))))

(ert-deftest pwayl-tests/tip-pointer-position-through-popups ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-live-p) (lambda (_frame) t))
            ((symbol-function 'mouse-pixel-position)
             (lambda () '(submenu 5 . 7)))
            ((symbol-function 'frame-parameter)
             (lambda (frame parameter)
               (pcase (list frame parameter)
                 ('(submenu parent-frame) 'menu)
                 ('(submenu left) '(+ -6))
                 ('(submenu top) 10)
                 ('(menu parent-frame) 'root)
                 ('(menu left) 100)
                 ('(menu top) 200)))))
    (should (equal (pwayl--tip-pointer-position 'root) '(99 . 217)))
    (should (equal (pwayl--tip-pointer-position 'menu) '(-1 . 17)))
    (should-not (pwayl--tip-pointer-position 'other))))

(ert-deftest pwayl-tests/menu-root-frame-position-negative-offsets ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-live-p) (lambda (_frame) t))
            ((symbol-function 'frame-parameter)
             (lambda (frame parameter)
               (and (eq frame 'popup)
                    (pcase parameter
                      ('override-redirect t)
                      ('parent-frame 'root)
                      ('left '(+ -6))
                      ('top 10))))))
    (should (equal (pwayl--menu-root-frame-position 'popup)
                   '(root -6 10)))))

(ert-deftest pwayl-tests/menu-position-flips-above-click ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-char-width) (lambda (_frame) 10))
            ((symbol-function 'frame-char-height) (lambda (_frame) 10))
            ((symbol-function 'frame-pixel-width) (lambda (_frame) 100))
            ((symbol-function 'frame-pixel-height) (lambda (_frame) 100))
            ((symbol-function 'frame-parameter) (lambda (&rest _) nil)))
    ;; No room below the click: the menu's bottom edge meets the click.
    (should (equal (pwayl--menu-position (selected-frame) 90 90 5 2 t)
                   '(44 . 64)))
    ;; Room below: the click stays at the menu's top-left corner.
    (should (equal (pwayl--menu-position (selected-frame) 10 10 5 2 t)
                   '(10 . 10)))
    ;; No room above either: fall back to clamping.
    (should (equal (pwayl--menu-position (selected-frame) 0 20 5 9 t)
                   '(0 . 4)))))

(ert-deftest pwayl-tests/menu-position-clamps-submenu-to-root-frame ()
  (pwayl-tests--skip-unless (featurep 'pwayl)
                              "Wayland support is not compiled in")
  (cl-letf (((symbol-function 'frame-live-p) (lambda (_frame) t))
            ((symbol-function 'frame-char-width) (lambda (_frame) 10))
            ((symbol-function 'frame-char-height) (lambda (_frame) 10))
            ((symbol-function 'frame-pixel-width) (lambda (_frame) 100))
            ((symbol-function 'frame-pixel-height) (lambda (_frame) 100))
            ((symbol-function 'frame-parameter)
             (lambda (frame parameter)
               (and (eq frame 'popup)
                    (pcase parameter
                      ('override-redirect t)
                      ('parent-frame 'root)
                      ('left 60)
                      ('top 20))))))
    (should (equal (pwayl--menu-position 'popup 50 10 4 2)
                   '(-6 . 10)))))


(provide 'pwayl-tests)
;;; pwayl-win-tests.el ends here
