;; -*- no-byte-compile: t; -*-
;;; lang/aura/packages.el

;; aura-lang is its own repository (MELPA-ready, #5725): the Elisp client
;; has exactly one copy there, and this module only pins where to fetch it.
;; The file set is the package files only, not the engine.  There is no :pin
;; commit on purpose: the Elisp client, the LSP handshake and the --fmt
;; version gate all have to match the aura binary you run, so lock the module
;; and the binary to the same release rather than freezing the Elisp side at
;; a commit.
(package! aura-lang
  :recipe (:host github
           :repo "cybrid-systems/aura-lang"
           :files ("*.el")))
