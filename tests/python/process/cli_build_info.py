"""#5067: BUILD-INFO commit resolution must not silently become "unknown".

Does not build a release tarball or touch tags, Releases, or images.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
RESOLVE = ROOT / "scripts" / "tools" / "resolve_git_sha.sh"
GENERATE = ROOT / "cmake" / "AuraBuildInfo.cmake"
GIT = ["git", "-c", "safe.directory=*"]


class ResolveGitSha(unittest.TestCase):
    def test_env_wins_over_git(self) -> None:
        full = "cf7353373ea276bc03e8364592814382ebd62539"
        r = subprocess.run(
            [str(RESOLVE), str(ROOT)],
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "AURA_GIT_SHA": full},
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), full)

    def test_checkout_sha_is_full(self) -> None:
        r = subprocess.run(
            [str(RESOLVE), str(ROOT)],
            capture_output=True,
            text=True,
            check=False,
            env={k: v for k, v in os.environ.items() if k != "AURA_GIT_SHA"},
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout.strip(), r"^[0-9a-f]{40}$")

    def test_required_sha_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            r = subprocess.run(
                [str(RESOLVE), tmp],
                capture_output=True,
                text=True,
                check=False,
                env={k: v for k, v in os.environ.items() if k not in ("AURA_GIT_SHA", "GIT_DIR")}
                | {"AURA_REQUIRE_GIT_SHA": "1"},
            )
            self.assertNotEqual(r.returncode, 0)
            self.assertNotIn("unknown", r.stdout)

    def test_scripts_pass_sha_and_image_label(self) -> None:
        bundle = (ROOT / "scripts" / "tools" / "bundle.sh").read_text()
        docker = (ROOT / "scripts" / "docker" / "Dockerfile").read_text()
        dist = (ROOT / ".github" / "workflows" / "dist.yml").read_text()
        release = (ROOT / ".github" / "workflows" / "release.yml").read_text()
        self.assertIn("resolve_git_sha.sh", bundle)
        self.assertIn("org.opencontainers.image.version", docker)
        self.assertIn("AURA_VERSION", docker)
        self.assertIn("AURA_BUILD_GIT_SHA", dist)
        self.assertIn("AURA_REVISION", dist)
        self.assertIn("AURA_GIT_SHA", release)
        self.assertIn("safe.directory", release)


def _clean_env(**extra: str) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if k not in ("AURA_GIT_SHA", "AURA_REQUIRE_GIT_SHA", "GIT_DIR", "GIT_WORK_TREE")
    }
    env.update(extra)
    return env


def _git(repo: Path, *args: str) -> str:
    r = subprocess.run(
        [*GIT, *args],
        cwd=repo,
        capture_output=True,
        text=True,
        check=True,
        env=_clean_env(),
    )
    return r.stdout.strip()


def _install_resolve(repo: Path) -> None:
    tool_dir = repo / "scripts" / "tools"
    tool_dir.mkdir(parents=True, exist_ok=True)
    target = tool_dir / "resolve_git_sha.sh"
    shutil.copy2(RESOLVE, target)
    target.chmod(0o755)


def _make_repo(repo: Path) -> str:
    _install_resolve(repo)
    _git(repo, "init", "-q")
    _git(repo, "config", "user.email", "test@example.invalid")
    _git(repo, "config", "user.name", "test")
    (repo / "seed.txt").write_text("one\n")
    _git(repo, "add", "seed.txt")
    _git(repo, "commit", "-q", "-m", "c1")
    return _git(repo, "rev-parse", "HEAD")


def _generate(repo: Path, output: Path, **kwargs: str) -> subprocess.CompletedProcess[str]:
    cmd = [
        "cmake",
        f"-DAURA_SOURCE_DIR={repo}",
        f"-DAURA_OUTPUT_FILE={output}",
        *[f"-D{k}={v}" for k, v in kwargs.items()],
        "-P",
        str(GENERATE),
    ]
    return subprocess.run(cmd, capture_output=True, text=True, check=False, env=_clean_env())


def _header_sha(header: Path) -> str:
    text = header.read_text()
    for line in text.splitlines():
        if line.startswith("#define AURA_BUILD_GIT_SHA "):
            return line.split('"', 2)[1]
    raise AssertionError(f"missing AURA_BUILD_GIT_SHA in {header}:\n{text}")


class BuildInfoHeader(unittest.TestCase):
    """#6159: build-time sha header tracks HEAD and rewrite rules."""

    def test_resolution_priority_and_no_rewrite(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            first = _make_repo(repo)
            header = Path(tmp) / "out" / "aura_build_info.h"
            r = _generate(repo, header)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(_header_sha(header), first)
            before = header.stat().st_mtime_ns

            (repo / "seed.txt").write_text("two\n")
            _git(repo, "add", "seed.txt")
            _git(repo, "commit", "-q", "-m", "c2")
            second = _git(repo, "rev-parse", "HEAD")
            wait_utils.pause_for(0.01)
            r = _generate(repo, header)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(_header_sha(header), second)
            self.assertNotEqual(header.stat().st_mtime_ns, before)

            # Same sha -> content unchanged -> header not rewritten.
            after_second = header.stat().st_mtime_ns
            r = _generate(repo, header)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(header.stat().st_mtime_ns, after_second)

            # env AURA_GIT_SHA beats git; explicit -D beats env.
            env_sha = "cf7353373ea276bc03e8364592814382ebd62539"
            explicit_sha = "1111111111111111111111111111111111111111"
            env = _clean_env(AURA_GIT_SHA=env_sha)
            base = [
                "cmake",
                f"-DAURA_SOURCE_DIR={repo}",
                f"-DAURA_OUTPUT_FILE={header}",
            ]
            r = subprocess.run(
                [*base, "-P", str(GENERATE)],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(_header_sha(header), env_sha)
            r = subprocess.run(
                [*base, f"-DAURA_BUILD_GIT_SHA_EXPLICIT={explicit_sha}", "-P", str(GENERATE)],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(_header_sha(header), explicit_sha)

    def test_non_git_unknown_and_required_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            _install_resolve(repo)
            header = Path(tmp) / "aura_build_info.h"
            r = _generate(repo, header)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(_header_sha(header), "unknown")
            env = _clean_env(AURA_REQUIRE_GIT_SHA="1")
            r = subprocess.run(
                [
                    "cmake",
                    f"-DAURA_SOURCE_DIR={repo}",
                    f"-DAURA_OUTPUT_FILE={header}",
                    "-P",
                    str(GENERATE),
                ],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("resolve_git_sha", r.stderr)

    def test_incremental_rebuild_tracks_head(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            first = _make_repo(repo)
            (repo / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 4.5)\n"
                "project(sha_probe LANGUAGES CXX)\n"
                f'include("{ROOT / "cmake" / "AuraBuildInfoTarget.cmake"}")\n'
                "aura_setup_build_info()\n"
                "add_executable(probe main.cpp)\n"
                "add_dependencies(probe aura_build_info)\n"
                "target_include_directories(probe PRIVATE ${AURA_BUILD_INFO_DIR})\n"
            )
            (repo / "main.cpp").write_text(
                '#include <cstdio>\n#include "aura_build_info.h"\n'
                "int main() { std::puts(AURA_BUILD_GIT_SHA); return 0; }\n"
            )
            _git(repo, "add", "CMakeLists.txt", "main.cpp", "scripts/tools/resolve_git_sha.sh")
            _git(repo, "commit", "-q", "-m", "project")
            first = _git(repo, "rev-parse", "HEAD")

            build = Path(tmp) / "build"
            generator = ["-G", "Ninja"] if shutil.which("ninja") else []
            cfg = subprocess.run(
                ["cmake", "-S", str(repo), "-B", str(build), *generator],
                capture_output=True,
                text=True,
                check=False,
                env=_clean_env(),
            )
            self.assertEqual(cfg.returncode, 0, cfg.stderr)

            def build_and_run() -> tuple[str, Path]:
                r = subprocess.run(
                    ["cmake", "--build", str(build)],
                    capture_output=True,
                    text=True,
                    check=False,
                    env=_clean_env(),
                )
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                exe = build / "probe"
                out = subprocess.run([str(exe)], capture_output=True, text=True, check=False, env=_clean_env())
                self.assertEqual(out.returncode, 0, out.stderr)
                obj = build / "CMakeFiles" / "probe.dir" / "main.cpp.o"
                return out.stdout.strip(), obj

            sha, obj = build_and_run()
            self.assertEqual(sha, first)
            obj_mtime = obj.stat().st_mtime_ns

            # Unrelated commit -> incremental build refreshes the header and
            # recompiles the TU, so --version-style output shows new HEAD.
            (repo / "unrelated.txt").write_text("change\n")
            _git(repo, "add", "unrelated.txt")
            _git(repo, "commit", "-q", "-m", "c2")
            second = _git(repo, "rev-parse", "HEAD")
            sha, obj = build_and_run()
            self.assertEqual(sha, second)
            self.assertNotEqual(obj.stat().st_mtime_ns, obj_mtime)
            obj_mtime = obj.stat().st_mtime_ns
            wait_utils.pause_for(0.01)
            sha, obj = build_and_run()
            self.assertEqual(sha, second)
            self.assertEqual(obj.stat().st_mtime_ns, obj_mtime)

            # Explicit -D wins for this configure/build but does not stick in
            # CMakeCache: a plain reconfigure returns to tracking HEAD.
            fixed = "a" * 40
            cfg = subprocess.run(
                [
                    "cmake",
                    "-S",
                    str(repo),
                    "-B",
                    str(build),
                    f"-DAURA_BUILD_GIT_SHA={fixed}",
                ],
                capture_output=True,
                text=True,
                check=False,
                env=_clean_env(),
            )
            self.assertEqual(cfg.returncode, 0, cfg.stderr)
            self.assertNotIn("AURA_BUILD_GIT_SHA", (build / "CMakeCache.txt").read_text())
            sha, _ = build_and_run()
            self.assertEqual(sha, fixed)
            cfg = subprocess.run(
                ["cmake", "-S", str(repo), "-B", str(build)],
                capture_output=True,
                text=True,
                check=False,
                env=_clean_env(),
            )
            self.assertEqual(cfg.returncode, 0, cfg.stderr)
            sha, _ = build_and_run()
            self.assertEqual(sha, second)


if __name__ == "__main__":
    unittest.main()
