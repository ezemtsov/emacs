;;; frame-tests.el --- Tests for frame.el  -*- lexical-binding: t; -*-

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

;;; Code:

(require 'ert)
(eval-when-compile (require 'cl-lib))

(ert-deftest frame-tests-pwayl-display-capabilities ()
  "Test the display capability predicates on a `pwayl' display."
  (cl-letf (((symbol-function 'framep-on-display)
             (lambda (&optional _display) 'pwayl)))
    (should (display-graphic-p))
    (should (display-mouse-p))
    (should (display-popup-menus-p))
    (should (display-selections-p))
    (should (display-symbol-keys-p))))

;;; frame-tests.el ends here
