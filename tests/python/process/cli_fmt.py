#!/usr/bin/env python3
"""Process checks for the aura --fmt face.

The reader keeps no trivia: Lexer::skip_ws drops ';' and '#| |#' and the AST
has no spans. So --fmt used to answer by unparsing, which deleted every
comment (Chinese ones included), desugared (define (f x) ...) into
(define f (lambda ...)), wrapped multi-form files in (begin ...), and still
exited 0 while doing it in place.

--fmt is now a conservative reindent over the raw source: line-leading
whitespace only, every other byte copied. --unparse keeps the old AST
printer. These checks run the real binary and compare file bytes, and they
run the program before and after to prove the meaning did not move.
"""

from __future__ import annotations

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

# Badly indented on purpose. One line comment, one trailing comment, one
# two-line block comment with Chinese text, the define sugar, a lambda the
# source itself wrote, and several top-level forms.
MESSY = """; 文件头注释：保留
(define (f x)
(+ x
1)) ; 行尾注释
#| 块注释
   跨行：保留 |#
(define g (lambda (y) (* y 2)))
(display (f 41))(display "\n")
(display (g 21))(display "\n")
"""
COMMENT_LINES = ("; 文件头注释：保留", "; 行尾注释", "#| 块注释", "跨行：保留 |#")
# ';' inside a string, a character literal, and a |symbol| is not a comment.
LITERALS = '(display "; not a comment")\n(display #\\;)\n(display |a;b|)\n'
BROKEN = "(define (f x)\n  (+ x 1)\n"  # unclosed: the reader rejects it
PLAIN = "(define (f x) (+ x 1))\n(display (f 41))\n"
# #5348: a body head that ends the line has to indent its first subform like
# every later one (cond clauses one column past the open paren). Bad on purpose.
EOL_HEADS = """(define (f i)
(cond
((= i 0) 0.3)
((= i 1) 0.7)
(else 1.1)))
(when
#t
1)
(let
((a 1)
(b 2))
(+ a b))
"""
EOL_HEADS_FMT = """(define (f i)
  (cond
   ((= i 0) 0.3)
   ((= i 1) 0.7)
   (else 1.1)))
(when
    #t
  1)
(let
    ((a 1)
     (b 2))
  (+ a b))
"""


# Scheme indentation: cond, if, and, and or are ordinary calls.
SCHEME_CASES = [
    (
        "(cond ((= a 1)\n(display 1))\n(else\n(display 2)))\n",
        "(cond ((= a 1)\n       (display 1))\n      (else\n       (display 2)))\n",
    ),
    ("(cond\n((= a 1) 1)\n(else 2))\n", "(cond\n ((= a 1) 1)\n (else 2))\n"),
    ("(case x ((1) 1)\n((2) 2)\n(else 3))\n", "(case x ((1) 1)\n      ((2) 2)\n      (else 3))\n"),
    ("(case x\n((1) 1)\n(else 3))\n", "(case x\n  ((1) 1)\n  (else 3))\n"),
    ("(case\nx\n((1) 1)\n(else 3))\n", "(case\n    x\n  ((1) 1)\n  (else 3))\n"),
    ("(if #t 1\n2)\n", "(if #t 1\n    2)\n"),
    ("(if\n#t\n1\n2)\n", "(if\n #t\n 1\n 2)\n"),
    ("(and 1 2\n3)\n", "(and 1 2\n     3)\n"),
    ("(and\n1\n2)\n", "(and\n 1\n 2)\n"),
    ("(or 1 2\n3)\n", "(or 1 2\n    3)\n"),
    ("(or\n1\n2)\n", "(or\n 1\n 2)\n"),
    ("(do ((i 0))\n((= i 3))\n(display i))\n", "(do ((i 0))\n    ((= i 3))\n  (display i))\n"),
    ("(do\n((i 0))\n((= i 3))\n(display i))\n", "(do\n    ((i 0))\n    ((= i 3))\n  (display i))\n"),
    ("(parameterize ((p 1))\n(display 1))\n", "(parameterize ((p 1))\n  (display 1))\n"),
    ("(parameterize\n((p 1))\n(display 1))\n", "(parameterize\n    ((p 1))\n  (display 1))\n"),
    ("(begin 1\n2)\n", "(begin 1\n       2)\n"),
    ("(begin\n1\n2)\n", "(begin\n  1\n  2)\n"),
    ("(delay 1\n2)\n", "(delay 1\n       2)\n"),
    ("(delay\n1\n2)\n", "(delay\n  1\n  2)\n"),
    ("(delay-force 1\n2)\n", "(delay-force 1\n             2)\n"),
    ("(delay-force\n1)\n", "(delay-force\n 1)\n"),
    ("(dynamic-wind a\nb\nc)\n", "(dynamic-wind a\n    b\n    c)\n"),
    ("(dynamic-wind\na\nb\nc)\n", "(dynamic-wind\n    a\n    b\n    c)\n"),
    ("(let loop\n((i 0))\n(loop i))\n", "(let loop\n    ((i 0))\n  (loop i))\n"),
    ("(define\n(f x)\nx)\n", "(define\n  (f x)\n  x)\n"),
    ("(define-type\npoint\n(x y))\n", "(define-type\n  point\n  (x y))\n"),
    (
        "(call-with-values\n(lambda () 1)\n(lambda (x) x))\n",
        "(call-with-values\n    (lambda () 1)\n  (lambda (x) x))\n",
    ),
    (
        "(do ((i 0)) #| nested #| comment |# |#\n((b))\n3)\n",
        "(do ((i 0)) #| nested #| comment |# |#\n    ((b))\n  3)\n",
    ),
]


def run_aura(
    args: list[str],
    text: str = "",
    cwd: Path | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)

    def invoke(work: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AURA_BIN), *args],
            input=text,
            cwd=work,
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
            check=False,
        )

    if cwd is not None:
        return invoke(cwd)
    with tempfile.TemporaryDirectory() as tmp:
        return invoke(Path(tmp))


def skeleton(text: str) -> str:
    """Every line with its leading blanks removed: what --fmt may not change."""
    return "\n".join(line.lstrip(" \t") for line in text.split("\n"))


class Fmt(unittest.TestCase):
    def test_format_keeps_comments_and_sugar(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "messy.aura"
            path.write_text(MESSY, encoding="utf-8")
            before = run_aura(["messy.aura"], cwd=root)
            self.assertEqual(before.returncode, 0, before.stdout + before.stderr)

            res = run_aura(["--fmt", "-i", "messy.aura"], cwd=root)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            formatted = path.read_text(encoding="utf-8")

            for line in COMMENT_LINES:
                self.assertIn(line, formatted)
            self.assertIn("(define (f x)", formatted)
            self.assertNotIn("(define f (lambda", formatted)
            self.assertNotIn("(begin", formatted)
            self.assertEqual(skeleton(formatted), skeleton(MESSY))
            # Reindenting happened: the body of f moved two columns in.
            self.assertIn("\n  (+ x\n", formatted)

            after = run_aura(["messy.aura"], cwd=root)
            self.assertEqual(after.returncode, 0, after.stdout + after.stderr)
            self.assertEqual(after.stdout, before.stdout)

    def test_format_is_idempotent(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "messy.aura"
            path.write_text(MESSY, encoding="utf-8")
            first = run_aura(["--fmt", "-i", "messy.aura"], cwd=root)
            self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
            once = path.read_bytes()
            second = run_aura(["--fmt", "-i", "messy.aura"], cwd=root)
            self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
            self.assertEqual(path.read_bytes(), once)

    def test_check_tracks_the_reindent(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "messy.aura").write_text(MESSY, encoding="utf-8")
            (root / "plain.aura").write_text(PLAIN, encoding="utf-8")
            dirty = run_aura(["--fmt", "--check", "messy.aura"], cwd=root)
            self.assertEqual(dirty.returncode, 1, dirty.stderr)
            self.assertIn("needs formatting", dirty.stderr)
            clean = run_aura(["--fmt", "--check", "plain.aura"], cwd=root)
            self.assertEqual(clean.returncode, 0, clean.stderr)
            self.assertIn("formatted OK", clean.stderr)

    def test_unreadable_input_is_not_rewritten(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "broken.aura"
            path.write_text(BROKEN, encoding="utf-8")
            before = path.read_bytes()
            res = run_aura(["--fmt", "-i", "broken.aura"], cwd=root)
            self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("parse error", res.stderr)
            self.assertEqual(path.read_bytes(), before)

    def test_body_head_at_end_of_line_indents_its_subforms(self) -> None:
        # #5348: the head atom sits on the previous line, so the frame was
        # still open when the newline arrived; the first clause used the push
        # default (open_col + 1) while later ones took the body offset.
        res = run_aura(["--fmt"], text=EOL_HEADS)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual(res.stdout, EOL_HEADS_FMT)
        again = run_aura(["--fmt"], text=res.stdout)
        self.assertEqual(again.stdout, res.stdout)

    def test_scheme_indentation(self) -> None:
        for source, expected in SCHEME_CASES:
            with self.subTest(source=source):
                res = run_aura(["--fmt"], text=source)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertEqual(res.stdout, expected)
                again = run_aura(["--fmt"], text=res.stdout)
                self.assertEqual(again.stdout, res.stdout)

    def test_literals_are_not_comments(self) -> None:
        # A ';' in a string, a character literal or a |symbol| must not be
        # mistaken for a comment by the scanner (it would be stripped or the
        # file refused).
        res = run_aura(["--fmt"], text=LITERALS)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn('"; not a comment"', res.stdout)
        self.assertIn("#\\;", res.stdout)
        self.assertIn("|a;b|", res.stdout)

    def test_unparse_keeps_the_ast_contract(self) -> None:
        # --unparse is the AST printer: it still desugars and drops comments.
        # That is its documented job, and it is why --fmt stopped using it.
        res = run_aura(["--unparse"], text=MESSY)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertNotIn("; 文件头注释", res.stdout)
        self.assertIn("(lambda", res.stdout)

    def test_help_names_the_split(self) -> None:
        # The tool list with the fmt wording is in the long help.
        res = run_aura(["help", "--all"])
        blob = res.stdout + res.stderr
        self.assertEqual(res.returncode, 0, blob)
        self.assertIn("--fmt", blob)
        self.assertIn("reindent", blob)
        self.assertIn("--unparse", blob)


if __name__ == "__main__":
    unittest.main()
