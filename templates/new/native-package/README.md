# {{name}}

An Aura package with a precompiled native part (`native/ext.c`).

    aura test                    # tests/*.aura against tests/*.golden
    aura pkg build --dest dist   # dist/{{name}}-0.1.0-<target>.tar.zst

An application that depends on it allows the native code explicitly:

```toml
[dependencies]
{{name}} = { version = "^0.1" }

[allow-native]
{{name}} = true
```

Native code runs outside the Aura sandbox. See the native package guide
(`docs/pkg/native.md` in the aura repository).
