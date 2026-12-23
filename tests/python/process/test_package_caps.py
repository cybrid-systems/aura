"""Process checks for per-package capability intersection.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package capability"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (
        5700,
        "an undeclared network call is rejected",
        "PackageCaps.test_undeclared_network_is_rejected",
    ),
    (
        5700,
        "a declared capability still needs the application grant",
        "PackageCaps.test_declared_network_needs_the_grant",
    ),
    (
        5700,
        "application code keeps the process grant",
        "PackageCaps.test_application_code_keeps_the_process_grant",
    ),
    (
        5700,
        "a std frame is judged as the calling package",
        "PackageCaps.test_std_frame_uses_the_package_declaration",
    ),
    (
        5700,
        "ffi and native packages fail to load without allow-native",
        "PackageCaps.test_native_package_requires_allow_native",
    ),
    (
        5700,
        "a network package loads without allow-native",
        "PackageCaps.test_network_package_loads_without_allow_native",
    ),
    (
        5700,
        "pkg audit lists declared and allowed capabilities",
        "PackageCaps.test_pkg_audit_lists_declared_and_allowed",
    ),
    (
        5700,
        "evolved application code does not keep the package grant",
        "PackageCaps.test_evolved_code_is_root",
    ),
    (
        5815,
        "pkg lint names the primitive an under-declared package calls",
        "PackageCaps.test_lint_under_declared_names_the_primitive",
    ),
    (
        5815,
        "an unused capability declaration is a warning",
        "PackageCaps.test_lint_over_declared_warns",
    ),
    (
        5815,
        "a call through std/net infers network",
        "PackageCaps.test_lint_std_net_is_network",
    ),
    (
        5815,
        "a dynamic call is unknown and not a false error",
        "PackageCaps.test_lint_dynamic_call_is_unknown",
    ),
    (
        5815,
        "publish --dry-run rejects an under-declared package",
        "PackageCaps.test_publish_dry_run_rejects_under_declared",
    ),
    (
        5815,
        "the four contrib packages match their inferred effects",
        "PackageCaps.test_contrib_packages_match_inferred",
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

APP = 'name = "app"\nentry = "main.aura"\n\n[dependencies]\n{deps}'
URL = "http://127.0.0.1:1"


def invoke(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    for key in _DROP:
        env.pop(key, None)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(60),
    )


def package_toml(name: str, capabilities: str = "", native: bool = False) -> str:
    caps = f"capabilities = [{capabilities}]\n" if capabilities else ""
    body = f'[package]\nname = "{name}"\nversion = "0.1.0"\n{caps}'
    if native:
        body += "\n[native]\nabi = 1\n"
    return body


def write_project(root: Path, deps: str, main: str, packages: dict[str, tuple[str, dict[str, str]]]) -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "aura.toml").write_text(APP.format(deps=deps), encoding="utf-8")
    (root / "main.aura").write_text(main, encoding="utf-8")
    for name, (toml, files) in packages.items():
        dest = root / "vendor" / name
        dest.mkdir(parents=True, exist_ok=True)
        (dest / "aura.toml").write_text(toml, encoding="utf-8")
        for rel, text in files.items():
            path = dest / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")


def blob(proc: subprocess.CompletedProcess[str]) -> str:
    return proc.stdout + proc.stderr


def write_lint_pkg(root: Path, name: str, capabilities: str, source: str) -> Path:
    dest = root / name
    dest.mkdir(parents=True, exist_ok=True)
    caps = f"capabilities = [{capabilities}]\n" if capabilities else ""
    text = f'[package]\nname = "{name}"\nversion = "0.1.0"\n{caps}exports = ["{name}/mod"]\n'
    (dest / "aura.toml").write_text(text, encoding="utf-8")
    (dest / "mod.aura").write_text(source, encoding="utf-8")
    return dest


def assert_transport(test: unittest.TestCase, proc: subprocess.CompletedProcess[str]) -> None:
    text = blob(proc)
    test.assertNotIn("not declared by package", text, text)
    test.assertNotIn("not granted to package", text, text)
    test.assertTrue(
        any(token in text for token in ("libcurl", "refused", "connect", "timeout", "Couldn't connect")),
        text,
    )


class PackageCaps(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_undeclared_network_is_rejected(self) -> None:
        project = self.root / "undeclared"
        write_project(
            project,
            'netpkg = { path = "vendor/netpkg" }\n',
            '(require "netpkg/mod")\n(poke)\n',
            {
                "netpkg": (
                    package_toml("netpkg", '"fs"'),
                    {"mod.aura": (f'(export poke)\n(require "std/net")\n(define (poke)\n  (http-get "{URL}" 1))\n')},
                )
            },
        )
        ran = invoke(project, ["run", "--quiet", "--grant", "network"])
        text = blob(ran)
        self.assertNotEqual(ran.returncode, 0, text)
        self.assertIn("netpkg", text)
        self.assertIn("network", text)
        self.assertIn("not declared by package", text)
        self.assertIn("capabilities", text)
        self.assertNotIn("libcurl", text)

    def test_declared_network_needs_the_grant(self) -> None:
        project = self.root / "ungranted"
        write_project(
            project,
            'netpkg = { path = "vendor/netpkg" }\n',
            '(require "netpkg/mod")\n(poke)\n',
            {
                "netpkg": (
                    package_toml("netpkg", '"network"'),
                    {"mod.aura": (f'(export poke)\n(require "std/net")\n(define (poke)\n  (http-get "{URL}" 1))\n')},
                )
            },
        )
        ran = invoke(project, ["run", "--quiet", "--preset", "prod"])
        text = blob(ran)
        self.assertNotEqual(ran.returncode, 0, text)
        self.assertIn("netpkg", text)
        self.assertIn("not granted to package", text)
        self.assertIn("--grant", text)
        self.assertIn("aura.toml", text)
        self.assertNotIn("not declared", text)
        self.assertNotIn("libcurl", text)

    def test_application_code_keeps_the_process_grant(self) -> None:
        project = self.root / "app-net"
        project.mkdir()
        (project / "aura.toml").write_text('name = "app"\nentry = "main.aura"\n', encoding="utf-8")
        (project / "main.aura").write_text(
            f'(require "std/net")\n(http-get "{URL}" 1)\n',
            encoding="utf-8",
        )
        granted = invoke(project, ["run", "--quiet", "--preset", "dev", "--grant", "network"])
        assert_transport(self, granted)
        denied = invoke(project, ["run", "--quiet", "--preset", "prod"])
        text = blob(denied)
        self.assertNotEqual(denied.returncode, 0, text)
        self.assertIn("effect-denied: network not granted tenant=0 op=http-get", text)
        self.assertNotIn("by package", text)
        self.assertNotIn("to package", text)

    def test_std_frame_uses_the_package_declaration(self) -> None:
        passer = '(export pass-get)\n(require "std/net")\n(define (pass-get url)\n  (http-get url 1))\n'
        undeclared = self.root / "std-no"
        write_project(
            undeclared,
            'netpkg = { path = "vendor/netpkg" }\n',
            '(require "netpkg/mod")\n(poke)\n',
            {
                "netpkg": (
                    package_toml("netpkg"),
                    {
                        "lib/std/pass.aura": passer,
                        "mod.aura": (
                            f'(export poke)\n(require "netpkg/lib/std/pass")\n(define (poke)\n  (pass-get "{URL}"))\n'
                        ),
                    },
                )
            },
        )
        missing = invoke(undeclared, ["run", "--quiet", "--grant", "network"])
        text = blob(missing)
        self.assertNotEqual(missing.returncode, 0, text)
        self.assertIn("not declared by package netpkg", text)
        self.assertIn("capabilities", text)
        self.assertNotIn("libcurl", text)

        declared = self.root / "std-yes"
        write_project(
            declared,
            'netpkg = { path = "vendor/netpkg" }\n',
            '(require "netpkg/mod")\n(poke)\n',
            {
                "netpkg": (
                    package_toml("netpkg", '"network"'),
                    {
                        "lib/std/pass.aura": passer,
                        "mod.aura": (
                            f'(export poke)\n(require "netpkg/lib/std/pass")\n(define (poke)\n  (pass-get "{URL}"))\n'
                        ),
                    },
                )
            },
        )
        allowed = invoke(declared, ["run", "--quiet", "--grant", "network"])
        assert_transport(self, allowed)

    def test_native_package_requires_allow_native(self) -> None:
        body = {"mod.aura": "(export value)\n(define (value) 1)\n"}
        for name, native in (("ffipkg", False), ("natpkg", True)):
            project = self.root / name
            caps = '"ffi"' if not native else ""
            write_project(
                project,
                f'{name} = {{ path = "vendor/{name}" }}\n',
                f'(require "{name}/mod")\n(display (value))\n(newline)\n',
                {name: (package_toml(name, caps, native=native), body)},
            )
            refused = invoke(project, ["run", "--quiet", "--preset", "dev"])
            text = blob(refused)
            self.assertNotEqual(refused.returncode, 0, text)
            self.assertIn(name, text)
            self.assertIn("aura.toml", text)
            self.assertIn("full trust", text)
            self.assertNotIn("unsigned", text)

        allowed_root = self.root / "allowed"
        write_project(
            allowed_root,
            'ffipkg = { path = "vendor/ffipkg" }\n',
            '(require "ffipkg/mod")\n(display (value))\n(newline)\n',
            {"ffipkg": (package_toml("ffipkg", '"ffi"'), body)},
        )
        toml = (allowed_root / "aura.toml").read_text(encoding="utf-8")
        (allowed_root / "aura.toml").write_text(toml + "\n[allow-native]\nffipkg = true\n", encoding="utf-8")
        allowed = invoke(allowed_root, ["run", "--quiet", "--preset", "dev"])
        self.assertEqual(allowed.returncode, 0, blob(allowed))
        self.assertIn("1", allowed.stdout)

    def test_network_package_loads_without_allow_native(self) -> None:
        project = self.root / "loads"
        write_project(
            project,
            'netpkg = { path = "vendor/netpkg" }\n',
            '(require "netpkg/mod")\n(display (value))\n(newline)\n',
            {
                "netpkg": (
                    package_toml("netpkg", '"network"'),
                    {"mod.aura": "(export value)\n(define (value) 7)\n"},
                )
            },
        )
        ran = invoke(project, ["run", "--quiet", "--preset", "dev"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        self.assertEqual(ran.stdout, "7\n")
        self.assertNotIn("allow-native", blob(ran))

    def test_pkg_audit_lists_declared_and_allowed(self) -> None:
        project = self.root / "audit"
        multiline = '[package]\nname = "netpkg"\nversion = "0.1.0"\ncapabilities = [\n  "network",\n  "fs",\n]\n'
        write_project(
            project,
            'ffipkg = { path = "vendor/ffipkg" }\n'
            'natpkg = { path = "vendor/natpkg" }\n'
            'netpkg = { path = "vendor/netpkg" }\n',
            "(display 1)\n",
            {
                "ffipkg": (package_toml("ffipkg", '"ffi"'), {}),
                "natpkg": (package_toml("natpkg", native=True), {}),
                "netpkg": (multiline, {}),
            },
        )
        dev = invoke(project, ["pkg", "audit", "--preset", "dev", "--grant", "network"])
        self.assertEqual(dev.returncode, 0, dev.stderr)
        self.assertEqual(
            dev.stdout,
            "ffipkg declared: ffi allowed: (none) native: set [allow-native] ffipkg = true in aura.toml\n"
            "natpkg declared: (none) allowed: (none) native: set [allow-native] natpkg = true in aura.toml\n"
            "netpkg declared: network allowed: network\n",
        )
        self.assertNotIn("fs", dev.stdout)
        prod = invoke(project, ["pkg", "audit", "--preset=prod"])
        self.assertEqual(prod.returncode, 0, prod.stderr)
        self.assertIn("netpkg declared: network allowed: (none)\n", prod.stdout)
        self.assertNotIn("allowed: network", prod.stdout)
        toml = (project / "aura.toml").read_text(encoding="utf-8")
        (project / "aura.toml").write_text(
            toml + "\n[allow-native]\nffipkg = true\nnatpkg = true\n",
            encoding="utf-8",
        )
        granted = invoke(project, ["pkg", "audit", "--preset", "dev", "--grant", "network,ffi"])
        self.assertEqual(granted.returncode, 0, granted.stderr)
        self.assertIn("ffipkg declared: ffi allowed: ffi native: allowed\n", granted.stdout)
        self.assertIn("natpkg declared: (none) allowed: (none) native: allowed\n", granted.stdout)
        empty = self.root / "empty"
        empty.mkdir()
        (empty / "aura.toml").write_text('name = "app"\nentry = "main.aura"\n', encoding="utf-8")
        quiet = invoke(empty, ["pkg", "audit"])
        self.assertEqual(quiet.returncode, 0, quiet.stderr)
        self.assertEqual(quiet.stdout, "")
        prod_net = invoke(project, ["pkg", "audit", "--preset", "prod", "--grant", "network"])
        self.assertEqual(prod_net.returncode, 0, prod_net.stderr)
        self.assertIn("netpkg declared: network allowed: network\n", prod_net.stdout)
        prod_rebind = invoke(project, ["pkg", "audit", "--preset", "prod", "--grant", "mutate:rebind"])
        self.assertEqual(prod_rebind.returncode, 0, prod_rebind.stderr)
        self.assertIn("netpkg declared: network allowed: (none)\n", prod_rebind.stdout)
        # Issue #5904: ffi is a prod grant and a package bit.
        prod_ffi = invoke(project, ["pkg", "audit", "--preset", "prod", "--grant", "ffi"])
        self.assertEqual(prod_ffi.returncode, 0, prod_ffi.stderr)
        self.assertIn("ffipkg declared: ffi allowed: ffi native: allowed\n", prod_ffi.stdout)
        self.assertIn("netpkg declared: network allowed: (none)\n", prod_ffi.stdout)
        prod_ffi_net = invoke(project, ["pkg", "audit", "--preset", "prod", "--grant", "ffi,network"])
        self.assertEqual(prod_ffi_net.returncode, 0, prod_ffi_net.stderr)
        self.assertIn("ffipkg declared: ffi allowed: ffi native: allowed\n", prod_ffi_net.stdout)
        self.assertIn("netpkg declared: network allowed: network\n", prod_ffi_net.stdout)
        rejected = invoke(empty, ["pkg", "audit", "--preset", "prod", "--grant", "write"])
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("takes no --grant", rejected.stderr)
        rejected_mixed = invoke(empty, ["pkg", "audit", "--preset", "prod", "--grant", "ffi,write"])
        self.assertNotEqual(rejected_mixed.returncode, 0)
        self.assertIn("takes no --grant", rejected_mixed.stderr)
        self.assertIn("mutate:rebind, network|net, and ffi", rejected_mixed.stderr)
        unknown = invoke(empty, ["pkg", "audit", "--grant", "xyz"])
        self.assertNotEqual(unknown.returncode, 0)
        self.assertIn("unknown capability token", unknown.stderr)

    def test_evolved_code_is_root(self) -> None:
        project = self.root / "evo"
        source = f'(require \\"std/net\\")\\n(define (poke) (http-get \\"{URL}\\" 1))\\n'
        write_project(
            project,
            'evopkg = { path = "vendor/evopkg" }\n',
            '(require "evopkg/mod")\n(install)\n(poke)\n',
            {
                "evopkg": (
                    package_toml("evopkg", '"mutate"'),
                    {
                        "mod.aura": (
                            f'(export install)\n(define (install)\n  (set-code "{source}")\n  (eval-current))\n'
                        )
                    },
                )
            },
        )
        ran = invoke(project, ["run", "--quiet", "--preset", "dev", "--grant", "network"])
        text = blob(ran)
        self.assertNotIn("not declared by package", text, text)
        self.assertNotIn("not granted to package", text, text)
        self.assertNotIn("unbound variable: poke", text, text)
        assert_transport(self, ran)

    def test_lint_under_declared_names_the_primitive(self) -> None:
        source = '(export go)\n(define (go)\n  (http-get "http://127.0.0.1:1" 1))\n'
        project = write_lint_pkg(self.root, "under", '"io-read"', source)
        usage = invoke(self.root, ["pkg"])
        self.assertNotEqual(usage.returncode, 0)
        self.assertIn("aura pkg lint [DIR] [--json]", usage.stderr)
        ran = invoke(self.root, ["pkg", "lint", str(project)])
        self.assertNotEqual(ran.returncode, 0, blob(ran))
        self.assertIn("mod.aura:3:", ran.stderr)
        self.assertIn("http-get", ran.stderr)
        self.assertIn("needs network", ran.stderr)
        self.assertIn("fail: under inferred: network declared: io-read", ran.stdout)
        listed = invoke(self.root, ["pkg", "lint", "--json", str(project)])
        self.assertNotEqual(listed.returncode, 0, blob(listed))
        payload = json.loads(listed.stdout)
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["package"], "under")
        self.assertEqual(payload["declared"], ["io-read"])
        self.assertEqual(payload["inferred"], ["network"])
        self.assertEqual(payload["errors"][0]["primitive"], "http-get")
        self.assertEqual(payload["errors"][0]["capability"], "network")
        self.assertEqual(payload["errors"][0]["line"], 3)
        self.assertEqual(payload["warnings"], [{"capability": "io-read"}])

    def test_lint_over_declared_warns(self) -> None:
        project = write_lint_pkg(self.root, "over", '"network"', "(export go)\n(define (go) 1)\n")
        ran = invoke(project, ["pkg", "lint"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        self.assertIn("warning: network is declared and no call site uses it", ran.stderr)
        self.assertNotIn("error:", ran.stderr)
        self.assertIn("ok: over inferred: (none) declared: network", ran.stdout)
        unknown = invoke(project, ["pkg", "lint", "--nope"])
        self.assertNotEqual(unknown.returncode, 0)
        self.assertIn("aura pkg lint", unknown.stderr)

    def test_lint_std_net_is_network(self) -> None:
        source = '(export go)\n(require "std/net" all:)\n(define (go url)\n  (http-get-json url))\n'
        project = write_lint_pkg(self.root, "via", '"io-read"', source)
        ran = invoke(project, ["pkg", "lint"])
        self.assertNotEqual(ran.returncode, 0, blob(ran))
        self.assertIn("http-get", ran.stderr)
        self.assertIn("needs network", ran.stderr)
        self.assertIn("via http-get-json", ran.stderr)
        self.assertIn("mod.aura:4:", ran.stderr)

    def test_lint_dynamic_call_is_unknown(self) -> None:
        source = (
            "(export go)\n"
            "(define (go code)\n"
            "  (apply (pick) 1)\n"
            "  (eval code)\n"
            "  (set-code code)\n"
            '  \'(http-get "http://127.0.0.1:1"))\n'
        )
        project = write_lint_pkg(self.root, "dyn", "", source)
        ran = invoke(project, ["pkg", "lint", "--json"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        payload = json.loads(ran.stdout)
        self.assertTrue(payload["ok"])
        self.assertEqual(payload["errors"], [])
        self.assertEqual(payload["inferred"], [])
        reasons = {item["reason"] for item in payload["unknown"]}
        self.assertEqual(reasons, {"apply", "eval", "set-code"})
        self.assertNotIn("http-get", ran.stdout)

    def test_publish_dry_run_rejects_under_declared(self) -> None:
        source = '(export go)\n(define (go)\n  (http-get "http://127.0.0.1:1" 1))\n'
        project = write_lint_pkg(self.root, "pub", '"io-read"', source)
        ran = invoke(project, ["publish", "--dry-run"])
        self.assertNotEqual(ran.returncode, 0, blob(ran))
        self.assertIn("http-get", ran.stderr)
        self.assertIn("needs network", ran.stderr)
        self.assertNotIn("not a git checkout", ran.stderr)
        self.assertEqual(ran.stdout.strip(), "")

    def test_contrib_packages_match_inferred(self) -> None:
        for name in ("aura-evo-algos", "aura-kir", "aura-mcp", "aura-git"):
            project = ROOT / "lib" / "contrib" / name
            ran = invoke(self.root, ["pkg", "lint", str(project), "--json"])
            self.assertEqual(ran.returncode, 0, name + "\n" + blob(ran))
            payload = json.loads(ran.stdout)
            self.assertTrue(payload["ok"], payload)
            self.assertEqual(payload["errors"], [], payload)
            self.assertEqual(payload["warnings"], [], payload)
            self.assertEqual(payload["package"], name)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
