#!/usr/bin/env bash
# Official contrib packages: aura test, exports match the module files,
# and aura publish --dry-run. publish requires the package directory to be
# the git toplevel, and this monorepo's toplevel is aura, so the dry-run
# uses a temporary repository copied from the package. The case count is
# the "N passed, 0 failed" line aura test prints.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
aura=${AURA:-$root/build/aura}

if [[ ! -x $aura ]]; then
  echo "error: aura binary not found at $aura" >&2
  exit 1
fi
unset AURA_PKG_INDEX || true

fail=0

check_exports() {
  python3 - "$1" << 'PY'
import re
import sys
from pathlib import Path

package = Path(sys.argv[1])
text = (package / "aura.toml").read_text(encoding="utf-8")
names = re.findall(r'(?m)^name\s*=\s*"([^"]+)"', text)
versions = re.findall(r'(?m)^version\s*=\s*"([^"]+)"', text)
if len(names) != 1 or len(versions) != 1:
    print(f"error: {package.name}: expected one name and one version", file=sys.stderr)
    raise SystemExit(1)
pkg, version = names[0], versions[0]
match = re.search(r"(?m)^exports\s*=\s*\[(.*?)\]", text, re.S)
if match is None:
    print(f"error: {pkg}: no exports array", file=sys.stderr)
    raise SystemExit(1)
exported = re.findall(r'"([^"]+)"', match.group(1))
stems = []
for item in exported:
    prefix, slash, stem = item.partition("/")
    if not slash or "/" in stem or prefix != pkg or not stem:
        print(f"error: {pkg}: export {item} is not {pkg}/<module>", file=sys.stderr)
        raise SystemExit(1)
    stems.append(stem)
files = sorted(path.stem for path in package.glob("*.aura"))
if len(stems) != len(set(stems)) or sorted(stems) != files:
    print(f"error: {pkg}: exports {sorted(stems)} != files {files}", file=sys.stderr)
    raise SystemExit(1)
print(f"{pkg}: {len(files)} exports match module files")
print(version)
PY
}

publish_copy() {
  local dir=$1
  local version=$2
  local work
  work=$(mktemp -d)
  cp -a "$dir/." "$work/"
  rm -rf "$work/.git"
  git -C "$work" init -q -b main
  git -C "$work" config user.email aura-ci@example.invalid
  git -C "$work" config user.name aura-ci
  git -C "$work" add -A
  git -C "$work" commit -q -m "package $(basename "$dir")"
  git -C "$work" tag "v$version"
  local line
  line=$(cd "$work" && "$aura" publish --dry-run)
  rm -rf "$work"
  printf '%s\n' "$line"
  if [[ $line != *"\"name\":\"$(basename "$dir")\""* ]]; then
    echo "error: $(basename "$dir"): publish --dry-run did not print an index line" >&2
    return 1
  fi
}

shopt -s nullglob
for dir in "$root"/lib/contrib/*/; do
  name=$(basename "$dir")
  echo "== $name =="
  set +e
  out=$(cd "$dir" && "$aura" test)
  rc=$?
  set -e
  printf '%s\n' "$out"
  if [[ $rc -ne 0 ]]; then
    echo "error: $name: aura test failed" >&2
    fail=1
    continue
  fi
  if ! grep -q 'passed, 0 failed' <<<"$out"; then
    echo "error: $name: aura test did not report a passing case count" >&2
    fail=1
    continue
  fi
  info=$(check_exports "$dir") || {
    fail=1
    continue
  }
  printf '%s\n' "$info" | head -n 1
  version=$(printf '%s\n' "$info" | tail -n 1)
  if ! publish_copy "$dir" "$version"; then
    fail=1
  fi
done

exit "$fail"
