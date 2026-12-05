# {{name}}

An Aura package. Its module is `{{name}}/greet`.

    aura test        # runs tests/*.aura and compares stdout with tests/*.golden
    aura run         # runs main.aura

Use it from another project:

```toml
[dependencies]
{{name}} = { path = "../{{name}}" }
```

```lisp
(require "{{name}}/greet" all:)
```

Publish: commit, tag `v0.1.0`, and run `aura publish`; see the package author
guide (`docs/pkg/authoring.md` in the aura repository).
