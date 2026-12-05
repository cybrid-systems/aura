#!/usr/bin/env bash
# Extract lib/contrib/<package> into <target-dir> as its own repository.
# History of that directory is kept (git subtree split). The target gains
# the package-template CI workflow, a commit, and a v<version> tag so
# `aura test` and `aura publish --dry-run` can run there. This script does
# not push, and it does not leave a branch in the source repository.
set -euo pipefail

if [[ $# -ne 2 ]]; then
  echo "usage: scripts/pkg/split_contrib.sh <package> <target-dir>" >&2
  exit 1
fi

pkg=$1
target=$2
if [[ ! $pkg =~ ^[a-z0-9-]+$ ]]; then
  echo "error: package name must be a single directory name" >&2
  exit 1
fi

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
src=$root/lib/contrib/$pkg
if [[ ! -f $src/aura.toml ]]; then
  echo "error: $src/aura.toml does not exist" >&2
  exit 1
fi

parent=$(dirname "$target")
mkdir -p "$parent"
parent=$(cd "$parent" && pwd)
target=$parent/$(basename "$target")
if [[ -e $target ]] && [[ -n $(ls -A "$target" 2>/dev/null || true) ]]; then
  echo "error: $target exists and is not empty" >&2
  exit 1
fi
mkdir -p "$target"

ref=refs/split-contrib/$pkg
cleanup() {
  git -C "$root" update-ref -d "$ref" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "splitting lib/contrib/$pkg"
split=$(git -C "$root" subtree split --prefix="lib/contrib/$pkg")
split=${split//[[:space:]]/}
if [[ ! $split =~ ^[0-9a-f]{40}$ ]]; then
  echo "error: subtree split did not return a commit" >&2
  exit 1
fi
git -C "$root" update-ref "$ref" "$split"

rm -rf "$target"
mkdir -p "$target"
git -C "$target" init -q -b main
# Fetching straight into refs/heads/main is refused: init already checked
# that branch out. Land the split commit on FETCH_HEAD, then move main.
git -C "$target" fetch --no-tags "$root" "$ref"
git -C "$target" reset -q --hard FETCH_HEAD

version=$(python3 - "$src/aura.toml" << 'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
match = re.search(r'(?m)^version\s*=\s*"([^"]+)"', text)
if match is None:
    raise SystemExit("aura.toml has no version")
print(match.group(1))
PY
)

mkdir -p "$target/.github/workflows"
# Same workflow `aura new package` writes. A non-release build's channel
# is nightly (project_channel_4913).
cat > "$target/.github/workflows/ci.yml" << 'EOF'
name: ci
on: [push, pull_request]
jobs:
  test:
    runs-on: ubuntu-latest
    container:
      image: ghcr.io/cybrid-systems/aura:nightly
    steps:
      - uses: actions/checkout@v4
        with:
          fetch-depth: 0
      - run: git config --global --add safe.directory "$GITHUB_WORKSPACE"
      - run: aura test
      - if: startsWith(github.ref, 'refs/tags/v')
        run: aura publish
EOF

git -C "$target" config user.email ani@aura.local
git -C "$target" config user.name "Ani"
git -C "$target" add .github/workflows/ci.yml
git -C "$target" commit -q -m "add the package CI workflow"
git -C "$target" tag "v$version"
echo "split $pkg at $target (v$version)"
