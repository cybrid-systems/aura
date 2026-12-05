/* {{name}} native part. aura pkg build compiles this file with
 * cc -shared -fPIC -O2; the probe symbol named in MANIFEST.json is what
 * `aura pkg call {{name}} {{ident}}_probe` calls. A library that exports the
 * stable extension ABI (aura_ext.h) is loaded with ext:load instead; see
 * docs/abi/aura-ext.md in the aura repository. */
int {{ident}}_probe(void) { return 42; }
