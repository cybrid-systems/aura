"""Process checks for precompiled native artifacts.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
import io
import json
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package native"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (
        5698,
        "host and cross artifacts build, verify, and call",
        "PackageNative.test_host_and_cross_artifacts_call",
    ),
    (
        5698,
        "tamper, unsigned, and official natives are refused",
        "PackageNative.test_rejects_tampered_and_unsigned_artifacts",
    ),
    (
        5698,
        "a local build overrides the host artifact without rewriting the lock",
        "PackageNative.test_local_override_keeps_the_shared_lock",
    ),
)

_DROP = (
    "AURA_SANDBOX",
    "AURA_PRESET",
    "AURA_KEEP_GOING",
    "AURA_PATH",
    "AURA_MANIFEST_DUMP",
    "AURA_PKG_CATALOG",
    "AURA_PKG_OFFLINE",
    "AURA_PKG_FROZEN",
    "AURA_PKG_MIRROR",
    "AURA_PKG_PROJECT",
    "AURA_PKG_INDEX",
)
CHECKER = ROOT / "tools" / "pkg" / "check_index.py"
CALLER = """#include <dlfcn.h>
#include <stdio.h>
int main(int argc, char** argv) {
    if (argc < 3) return 2;
    void* handle = dlopen(argv[1], RTLD_NOW);
    if (handle == 0) { fprintf(stderr, "%s\\n", dlerror()); return 1; }
    int (*fn)(void) = dlsym(handle, argv[2]);
    if (fn == 0) { fprintf(stderr, "%s\\n", dlerror()); return 1; }
    printf("%d\\n", fn());
    return 0;
}
"""


def canonical_tree_hash(root: Path) -> str:
    files: list[tuple[str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(name for name in dirnames if name != ".git")
        for name in filenames:
            path = Path(dirpath) / name
            files.append((path.relative_to(root).as_posix(), path))
    files.sort()
    blob = bytearray()
    for rel, path in files:
        data = path.read_bytes()
        mode = 0o755 if stat.S_IMODE(path.stat().st_mode) & 0o111 else 0o644
        info = tarfile.TarInfo(name=rel)
        info.size = len(data)
        info.mtime = 0
        info.uid = 0
        info.gid = 0
        info.uname = ""
        info.gname = ""
        info.mode = mode
        info.type = tarfile.REGTYPE
        blob += info.tobuf(format=tarfile.USTAR_FORMAT, encoding="utf-8", errors="strict")
        blob += data
        if len(data) % 512:
            blob += b"\0" * (512 - (len(data) % 512))
    blob += b"\0" * 1024
    return "sha256:" + hashlib.sha256(blob).hexdigest()


def file_url(path: Path) -> str:
    return "file://" + path.resolve().as_posix()


def force_rmtree(path: Path) -> None:
    if not path.exists():
        return
    # os.chmod follows symlinks; never chmod a target outside the tree.
    for dirpath, dirnames, filenames in os.walk(path):
        os.chmod(dirpath, 0o755)
        for name in (*dirnames, *filenames):
            entry = Path(dirpath) / name
            if entry.is_symlink():
                continue
            os.chmod(entry, 0o755 if entry.is_dir() else 0o644)
    shutil.rmtree(path)


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


def snap(repo: Path, tag: str) -> tuple[str, str]:
    git(repo, "add", ".")
    git(repo, "commit", "-m", tag)
    git(repo, "tag", tag)
    return git(repo, "rev-parse", "HEAD"), canonical_tree_hash(repo)


def index_rel(name: str) -> str:
    if len(name) <= 3:
        raise AssertionError(name)
    return f"{name[0:2]}/{name[2:4]}/{name}"


def public_key(private: Ed25519PrivateKey) -> str:
    raw = private.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    return "ed25519:" + raw.hex()


def sign_line(obj: dict[str, object], private: Ed25519PrivateKey) -> dict[str, object]:
    payload = {key: value for key, value in obj.items() if key != "sig"}
    digest = hashlib.sha256(
        json.dumps(payload, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode()
    ).digest()
    signed = dict(obj)
    signed["sig"] = "ed25519:" + private.sign(digest).hex()
    return signed


def probe_of(package: str) -> str:
    return package.replace("-", "_") + "_probe"


def host_target() -> str:
    machine = os.uname().machine
    if machine in ("aarch64", "arm64"):
        return "linux-arm64-gnu"
    if machine in ("x86_64", "amd64"):
        return "linux-x86_64-gnu"
    raise AssertionError(machine)


def other_target() -> str:
    return "linux-x86_64-gnu" if host_target() == "linux-arm64-gnu" else "linux-arm64-gnu"


def ext_source(symbol: str, value: int) -> str:
    return f"int {symbol}(void) {{ return {value}; }}\n"


def manifest_text(probe: str, soname: str = "libc.so.6", minimum: str = "2.34") -> str:
    return (
        f'{{"abi":1,"value_abi":4,"link":"dynamic","probe":"{probe}",'
        f'"exports":[{{"name":"{probe}","sig":"i"}}],'
        f'"libs":[{{"soname":"{soname}","min":"{minimum}"}}]}}\n'
    )


def signed_native(path: Path, target: str, private: Ed25519PrivateKey) -> dict[str, str]:
    data = path.read_bytes()
    digest = hashlib.sha256(data).digest()
    return {
        "target": target,
        "url": file_url(path),
        "sha256": digest.hex(),
        "sig": "ed25519:" + private.sign(digest).hex(),
        "key": public_key(private),
    }


class PackageNative(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-native-"))
        self.home = self.root / "home"
        self.home.mkdir()

    def tearDown(self) -> None:
        force_rmtree(self.root)

    def invoke(self, cwd: Path, args: list[str], **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(90),
        )

    def check(self, index: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(CHECKER), str(index)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )

    def init_package(self, repo: Path, name: str, version: str, value: int, manifest: str) -> None:
        repo.mkdir(parents=True)
        probe = probe_of(name)
        (repo / "aura.toml").write_text(
            f'name = "app"\nentry = "greet.aura"\npreset = "dev"\n\n[package]\nname = "{name}"\nversion = "{version}"\n'
        )
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-native")\n')
        native = repo / "native"
        native.mkdir()
        (native / "ext.c").write_text(ext_source(probe, value))
        (native / "MANIFEST.json").write_text(manifest)
        git(repo, "init", "-b", "main")

    def build(self, repo: Path, target: str, dest: Path) -> dict[str, str]:
        ran = self.invoke(repo, ["pkg", "build", "--target", target, "--dest", str(dest)])
        self.assertEqual(ran.returncode, 0, ran.stderr)
        obj = json.loads(ran.stdout)
        self.assertEqual(set(obj), {"target", "url", "sha256"})
        self.assertEqual(obj["target"], target)
        path = Path(obj["url"].removeprefix("file://"))
        self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), obj["sha256"])
        return obj

    def write_index(self, index: Path, rows: dict[str, list[dict[str, object]]], keys: list[str]) -> None:
        index.mkdir(parents=True, exist_ok=True)
        (index / "config.json").write_text(json.dumps({"version": 1, "dl-mirror": [], "keys": keys}) + "\n")
        for name, body in rows.items():
            path = index / index_rel(name)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("".join(json.dumps(row, separators=(",", ":")) + "\n" for row in body))

    def app(self, name: str, dependency: str, version: str, allow: bool) -> Path:
        project = self.root / name
        project.mkdir()
        allow_text = f"\n[allow-native]\n{dependency} = true\n" if allow else ""
        (project / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n'
            f'[dependencies]\n{dependency} = {{ version = "={version}" }}\n{allow_text}'
        )
        (project / "main.aura").write_text(f'(require "{dependency}/greet" all:)\n(display (greet))\n(newline)\n')
        return project

    def line(
        self, name: str, version: str, repo: Path, commit: str, tree: str, native: list[object]
    ) -> dict[str, object]:
        return {
            "name": name,
            "vers": version,
            "git": file_url(repo),
            "commit": commit,
            "tree": tree,
            "aura": ">=0.3.9",
            "yanked": False,
            "native": native,
        }

    def qemu_probe(self, archive: Path, symbol: str, target: str) -> str:
        raw = subprocess.run(["zstd", "-d", "-c", str(archive)], check=True, capture_output=True).stdout
        dest = self.root / "qemu-root" / archive.stem
        dest.mkdir(parents=True)
        with tarfile.open(fileobj=io.BytesIO(raw), mode="r:") as bundle:
            bundle.extractall(dest, filter="data")
        objects = list(dest.glob("lib*_ext.so"))
        self.assertEqual(len(objects), 1, objects)
        caller_c = self.root / "caller.c"
        caller_c.write_text(CALLER)
        caller = self.root / "caller-probe"
        # The host artifact is a native .so. The other GNU target needs the
        # cross driver and qemu, which CI installs for that one arch.
        if target == host_target():
            cc = ["gcc", "-O2", "-o", str(caller), str(caller_c), "-ldl"]
            run = [str(caller), str(objects[0]), symbol]
        elif target == "linux-x86_64-gnu":
            cc = ["x86_64-linux-gnu-gcc", "-O2", "-o", str(caller), str(caller_c), "-ldl"]
            run = ["qemu-x86_64", "-L", "/usr/x86_64-linux-gnu", str(caller), str(objects[0]), symbol]
        else:
            cc = ["aarch64-linux-gnu-gcc", "-O2", "-o", str(caller), str(caller_c), "-ldl"]
            run = ["qemu-aarch64", "-L", "/usr/aarch64-linux-gnu", str(caller), str(objects[0]), symbol]
        compiled = subprocess.run(cc, capture_output=True, text=True, check=False)
        self.assertEqual(compiled.returncode, 0, compiled.stderr)
        ran = subprocess.run(run, capture_output=True, text=True, check=False, timeout=wait_utils.scaled_timeout(30))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        return ran.stdout

    def test_host_and_cross_artifacts_call(self) -> None:
        repo = self.root / "repos" / "leftpkg"
        self.init_package(repo, "leftpkg", "1.0.0", 5698, manifest_text(probe_of("leftpkg")))
        commit, tree = snap(repo, "v1.0.0")
        sentinel = b"version = 1\n# shared lock stays byte-for-byte\n"
        (repo / "aura.lock").write_bytes(sentinel)
        dest = self.root / "dist"
        host = host_target()
        other = other_target()
        arm = self.build(repo, host, dest)
        again = self.build(repo, host, dest)
        self.assertEqual(again["sha256"], arm["sha256"])
        self.assertEqual(len(list(dest.glob("*.tar.zst"))), 1)
        cross = self.build(repo, other, dest)
        self.assertEqual(len(list(dest.glob("*.tar.zst"))), 2)
        arm_bytes = Path(arm["url"].removeprefix("file://")).read_bytes()
        (repo / "native" / "ext.c").write_text(ext_source(probe_of("leftpkg"), 5700))
        refused = self.invoke(repo, ["pkg", "build", "--target", host, "--dest", str(dest)])
        self.assertNotEqual(refused.returncode, 0, refused.stdout)
        self.assertIn("error: artifact overwrite", refused.stderr)
        self.assertEqual(Path(arm["url"].removeprefix("file://")).read_bytes(), arm_bytes)
        self.assertEqual((repo / "aura.lock").read_bytes(), sentinel)
        (repo / "native" / "ext.c").write_text(ext_source(probe_of("leftpkg"), 5698))

        private = Ed25519PrivateKey.generate()
        arm_path = Path(arm["url"].removeprefix("file://"))
        cross_path = Path(cross["url"].removeprefix("file://"))
        native = [
            signed_native(arm_path, host, private),
            signed_native(cross_path, other, private),
        ]
        index = self.root / "index"
        self.write_index(
            index,
            {"leftpkg": [self.line("leftpkg", "1.0.0", repo, commit, tree, native)]},
            [public_key(private)],
        )
        checked = self.check(index)
        self.assertEqual(checked.returncode, 0, checked.stderr)
        project = self.app("app", "leftpkg", "1.0.0", False)
        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-native", ran.stdout)
        called = self.invoke(project, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertEqual(called.returncode, 0, called.stderr)
        self.assertEqual(called.stdout, "5698\n")
        lock = (project / "aura.lock").read_text()
        self.assertIn("git+" + file_url(repo), lock)
        self.assertIn(commit, lock)
        self.assertIn(tree, lock)
        self.assertIn(host, lock)
        self.assertIn(other, lock)
        self.assertIn(native[0]["sig"], lock)
        self.assertIn(native[0]["key"], lock)
        self.assertEqual(self.qemu_probe(cross_path, probe_of("leftpkg"), other), "5698\n")

        cached = [path for path in (self.home / ".aura" / "pkg" / "leftpkg").rglob(host) if path.is_file()]
        self.assertEqual(len(cached), 1)
        original = cached[0].read_bytes()
        cached[0].chmod(0o644)
        flipped = bytearray(original)
        flipped[0] ^= 0x01
        cached[0].write_bytes(flipped)
        mismatch = self.invoke(project, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertNotEqual(mismatch.returncode, 0)
        self.assertIn("artifact sha256 mismatch", mismatch.stderr)
        self.assertIn("expected", mismatch.stderr)
        self.assertIn("actual", mismatch.stderr)
        cached[0].write_bytes(original)
        text = (project / "aura.lock").read_text()
        marker = 'sig = "ed25519:'
        at = text.index(marker) + len(marker)
        nxt = "0" if text[at] != "0" else "1"
        (project / "aura.lock").write_text(text[:at] + nxt + text[at + 1 :])
        forged = self.invoke(project, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertNotEqual(forged.returncode, 0)
        self.assertIn("bad signature", forged.stderr)

    def test_rejects_tampered_and_unsigned_artifacts(self) -> None:
        repo = self.root / "repos" / "leftpkg"
        self.init_package(repo, "leftpkg", "1.0.0", 5698, manifest_text(probe_of("leftpkg")))
        commit, tree = snap(repo, "v1.0.0")
        dest = self.root / "dist"
        built = self.build(repo, host_target(), dest)
        path = Path(built["url"].removeprefix("file://"))
        unsigned = {
            "target": host_target(),
            "url": file_url(path),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        }
        index = self.root / "index-open"
        self.write_index(index, {"leftpkg": [self.line("leftpkg", "1.0.0", repo, commit, tree, [unsigned])]}, [])
        checked = self.check(index)
        self.assertEqual(checked.returncode, 0, checked.stderr)
        project = self.app("open-app", "leftpkg", "1.0.0", False)
        refused = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("allow-native", refused.stderr)
        self.assertIn("leftpkg", refused.stderr)
        self.assertTrue((project / "aura.lock").is_file())
        allowed = self.app("open-ok", "leftpkg", "1.0.0", True)
        called = self.invoke(allowed, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertNotEqual(called.returncode, 0)
        (allowed / "aura.lock").write_text((project / "aura.lock").read_text())
        called = self.invoke(allowed, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertEqual(called.returncode, 0, called.stderr)
        self.assertEqual(called.stdout, "5698\n")

        bad_repo = self.root / "repos" / "badlib"
        self.init_package(
            bad_repo,
            "badlib",
            "1.0.0",
            1,
            manifest_text(probe_of("badlib"), soname="libno-such-pkg.so.0", minimum="1"),
        )
        bad_commit, bad_tree = snap(bad_repo, "v1.0.0")
        bad_built = self.build(bad_repo, host_target(), self.root / "bad-dist")
        bad_path = Path(bad_built["url"].removeprefix("file://"))
        private = Ed25519PrivateKey.generate()
        bad_index = self.root / "index-bad"
        self.write_index(
            bad_index,
            {
                "badlib": [
                    self.line(
                        "badlib",
                        "1.0.0",
                        bad_repo,
                        bad_commit,
                        bad_tree,
                        [signed_native(bad_path, host_target(), private)],
                    )
                ]
            },
            [public_key(private)],
        )
        bad_app = self.app("bad-app", "badlib", "1.0.0", False)
        missing = self.invoke(bad_app, ["run", "--quiet"], AURA_PKG_INDEX=str(bad_index))
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("libno-such-pkg.so.0", missing.stderr)
        self.assertIn(">= 1", missing.stderr)

        official_repo = self.root / "repos" / "aura-pg"
        self.init_package(official_repo, "aura-pg", "0.1.0", 1, manifest_text(probe_of("aura-pg")))
        official_commit, official_tree = snap(official_repo, "v0.1.0")
        official_built = self.build(official_repo, host_target(), self.root / "official-dist")
        official_path = Path(official_built["url"].removeprefix("file://"))
        official_key = Ed25519PrivateKey.generate()
        attacker = Ed25519PrivateKey.generate()
        bare = {
            "target": host_target(),
            "url": file_url(official_path),
            "sha256": hashlib.sha256(official_path.read_bytes()).hexdigest(),
        }
        unsigned_row = self.line("aura-pg", "0.1.0", official_repo, official_commit, official_tree, [bare])
        unsigned_index = self.root / "index-official-open"
        self.write_index(
            unsigned_index,
            {"aura-pg": [sign_line(unsigned_row, official_key)]},
            [public_key(official_key)],
        )
        open_check = self.check(unsigned_index)
        self.assertNotEqual(open_check.returncode, 0)
        self.assertIn("error: native signature", open_check.stderr)
        official_app = self.app("official-app", "aura-pg", "0.1.0", True)
        official_run = self.invoke(official_app, ["run", "--quiet"], AURA_PKG_INDEX=str(unsigned_index))
        self.assertNotEqual(official_run.returncode, 0)
        self.assertIn("official artifacts must be signed", official_run.stderr)

        signed = signed_native(official_path, host_target(), attacker)
        impostor = self.line("aura-pg", "0.1.0", official_repo, official_commit, official_tree, [signed])
        impostor_index = self.root / "index-official-impostor"
        self.write_index(
            impostor_index,
            {"aura-pg": [sign_line(impostor, official_key)]},
            [public_key(official_key)],
        )
        impostor_check = self.check(impostor_index)
        self.assertNotEqual(impostor_check.returncode, 0)
        self.assertIn("error: reserved name", impostor_check.stderr)
        impostor_app = self.app("impostor-app", "aura-pg", "0.1.0", True)
        impostor_run = self.invoke(impostor_app, ["run", "--quiet"], AURA_PKG_INDEX=str(impostor_index))
        self.assertNotEqual(impostor_run.returncode, 0)
        self.assertIn("reserved name", impostor_run.stderr)

    def test_local_override_keeps_the_shared_lock(self) -> None:
        repo = self.root / "repos" / "leftpkg"
        self.init_package(repo, "leftpkg", "1.0.0", 5698, manifest_text(probe_of("leftpkg")))
        commit, tree = snap(repo, "v1.0.0")
        sentinel = b"version = 1\n# not rewritten by aura pkg build\n"
        (repo / "aura.lock").write_bytes(sentinel)
        published = self.build(repo, host_target(), self.root / "published")
        private = Ed25519PrivateKey.generate()
        path = Path(published["url"].removeprefix("file://"))
        index = self.root / "index-local"
        self.write_index(
            index,
            {
                "leftpkg": [
                    self.line(
                        "leftpkg",
                        "1.0.0",
                        repo,
                        commit,
                        tree,
                        [signed_native(path, host_target(), private)],
                    )
                ]
            },
            [public_key(private)],
        )
        project = self.app("local-app", "leftpkg", "1.0.0", False)
        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        lock_bytes = (project / "aura.lock").read_bytes()
        called = self.invoke(project, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertEqual(called.stdout, "5698\n")
        (repo / "native" / "ext.c").write_text(ext_source(probe_of("leftpkg"), 5700))
        rebuilt = self.build(repo, host_target(), self.root / "rebuilt")
        self.assertNotEqual(rebuilt["sha256"], published["sha256"])
        self.assertEqual((repo / "aura.lock").read_bytes(), sentinel)
        self.assertIn(rebuilt["sha256"], (repo / "aura.lock.local").read_text())
        (project / "aura.lock.local").write_text((repo / "aura.lock.local").read_text())
        overridden = self.invoke(project, ["pkg", "call", "leftpkg", probe_of("leftpkg")], AURA_PKG_INDEX=str(index))
        self.assertEqual(overridden.returncode, 0, overridden.stderr)
        self.assertEqual(overridden.stdout, "5700\n")
        self.assertEqual((project / "aura.lock").read_bytes(), lock_bytes)
        self.assertNotIn(rebuilt["sha256"], lock_bytes.decode())


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
