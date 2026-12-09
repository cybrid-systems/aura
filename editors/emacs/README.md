# Aura editor integration

This directory holds the Aura-side editor assets: the Doom module and the
integration tests. The Emacs package itself (`aura-lang`, the
`aura-lang-mode` major mode, the REPL and the lsp-mode/eglot registration)
lives in its own repository,
[cybrid-systems/aura-lang](https://github.com/cybrid-systems/aura-lang), and
is what MELPA and the Doom module install. There is exactly one copy of it.

Doom Emacs is the supported editor. Install, keys, configuration, and
troubleshooting are in [docs/editor.md](../../docs/editor.md). The Doom module
is `editors/emacs/doom/lang/aura/`; its `packages.el` fetches `aura-lang`
from the package repository.

Keyword and definition lists come from
`editors/grammar/aura.tmLanguage.json`.

## Tests

```sh
cd editors/emacs
# AURA_LANG_TEST_LOAD_PATH points at a checkout of cybrid-systems/aura-lang.
emacs -Q --batch -L "$AURA_LANG_TEST_LOAD_PATH" -L . \
      -l test/aura-lang-test.el -f ert-run-tests-batch-and-exit
emacs -Q --batch -L "$AURA_LANG_TEST_LOAD_PATH" -L . \
      -l doom/test/aura-doom-test.el -f ert-run-tests-batch-and-exit
emacs -Q --batch -L "$AURA_LANG_TEST_LOAD_PATH" -L . \
      -l test/aura-lang-lsp-test.el -f ert-run-tests-batch-and-exit
```

Tests that need the `aura` binary are skipped when it is missing.
