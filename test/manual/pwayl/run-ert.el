;;; run-ert.el --- run pwaylterm-tests.el under the current compositor  -*- lexical-binding: t; -*-

;; `pwayl-ert-selector' (an ERT selector regexp) and `pwayl-ert-out' (the
;; result file) drive the run, else PWAYL_ERT and PWAYL_ERT_OUT do; the
;; *Messages* dump goes to OUT.log.  Loaded with `emacs -Q -l run-ert.el'
;; it kills Emacs afterwards; loaded into a daemon it returns.

(require 'ert)

(defvar pwayl-ert-selector nil
  "The ERT selector regexp to run; nil means PWAYL_ERT.")
(defvar pwayl-ert-out nil
  "The file to write the result line to; nil means PWAYL_ERT_OUT.")

(setq debug-on-error nil)
(let* ((selector (or pwayl-ert-selector (getenv "PWAYL_ERT")))
       (out (or pwayl-ert-out (getenv "PWAYL_ERT_OUT")))
       (tests (expand-file-name "test/src/pwaylterm-tests.el"
                                invocation-directory))
       (tests (if (file-exists-p tests) tests
                (expand-file-name "../test/src/pwaylterm-tests.el"
                                  invocation-directory))))
  (load-file tests)
  (sit-for 1)
  (let ((stats (ert-run-tests-batch selector)))
    (with-temp-file out
      (insert (format "passed=%d failed=%d skipped=%d total=%d\n"
                      (ert-stats-completed-expected stats)
                      (ert-stats-completed-unexpected stats)
                      (ert-stats-skipped stats)
                      (ert-stats-total stats))))
    (with-temp-file (concat out ".log")
      (insert (with-current-buffer "*Messages*" (buffer-string))))
    (unless (daemonp)
      (kill-emacs 0))))
