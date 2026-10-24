;;; wl-skia-smoke-hooks.el --- test hooks for the Wayland smoke  -*- lexical-binding: t; -*-

;; Part of the droppable development tail: binds `wl-skia-smoke-hooks'
;; to the pwayl-*-test-* primitives of a build configured with
;; --enable-pwayl-skia-test-hooks, so that wl-skia-smoke.el runs in
;; hooks mode.  Load it after wl-skia-smoke.el; wl-skia-smoke.sh does
;; when this file is beside it.

;;; Code:

(defvar wl-skia-smoke-hooks)

(setq wl-skia-smoke-hooks
      '((surface-state . pwayl-surface-test-state)
        (framebuffer-size . pwayl-skia-test-framebuffer-size)
        (pixel-at . pwayl-skia-test-pixel-at)
        (color-counts . pwayl-skia-test-framebuffer-color-counts)
        (presentation-stats . pwayl-skia-test-presentation-stats)
        (flush-frame . pwayl-skia-test-flush-frame)
        (set-cursor . pwayl-skia-test-set-cursor)
        (cursor-state . pwayl-skia-test-cursor-state)
        (dump-png . pwayl-skia-test-dump-png)
        (selection-state . pwayl-selection-test-state)
        (text-input-state . pwayl-text-input-test-state)
        (text-input-commit . pwayl-text-input-test-commit)))

(provide 'wl-skia-smoke-hooks)
;;; wl-skia-smoke-hooks.el ends here
