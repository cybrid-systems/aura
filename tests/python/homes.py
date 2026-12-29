#!/usr/bin/env python3
"""Query homes and coverage for Aura tests (#5225).

`home` answers from the table in this module (the same rows as tests/HOMES.md).
`cover` answers by parsing suite sources. Neither command builds or runs Aura.
`match_homes` is the path map for the affected fast loop (#5232).
"""

from __future__ import annotations

import os
import re
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

_SKIP_REL = {
    "tests/python/homes.py",
    "tests/python/test_run_home_cover.py",
}
_SOURCE_SUFFIXES = {".aura", ".py", ".cpp", ".h", ".hpp"}
_HEADER_LINES = 15
_BANNER_LINES = 25

CREATE_RULE = """\
when the surface has no home yet:
  Do not guess a file.
  Aura: create tests/suite/<module>_<feature>.aura
        (module + feature words, no issue number) and append:
        (require "std/test" all:)
        (test-file "<module>_<feature>.aura")
        (test-case "<feature>" (hash "tags" (list "<module>"))
          (check= expected actual))
        (test-finish)
        An unclosed program cannot sit inside test-case. Give it its own
        tests/suite/<module>_<feature>.aura with ;; expect-status: and
        ;; expect-err:.
  C++: create tests/<src-module>/test_<module>_<feature>.cpp
       (no issue digits) and register it once with aura_add_domain_test.
       Schema-only rows go in tests/compiler/obs_schema_cases.hpp.
  Python process checks stay on the CLI / help, diagnostic-location,
  cross-mode, and sandbox / Restricted homes. Behavior assertions do not
  go there.
  Do not create test_issue_N.py, *_N.aura, test_issue_N.cpp, or test_*_NNNN.cpp.
  lib/std/tests/ is not a home.
"""


@dataclass(frozen=True)
class Home:
    surface: str
    language: str
    path: str
    keywords: tuple[str, ...]
    tag: str
    requires: tuple[str, ...]
    body: str
    note: str
    # Path stems the fast loop matches. A trailing slash is a directory.
    # A last component with "." is one file. Anything else is a stem
    # (the next character must be "/", ".", or "_"). Empty for homes
    # that match only `path`.
    roots: tuple[str, ...] = ()


def _h(
    surface: str,
    language: str,
    path: str,
    keywords: tuple[str, ...],
    *,
    tag: str = "",
    requires: tuple[str, ...] = (),
    body: str = "(check= expected actual)",
    roots: tuple[str, ...] = (),
    note: str,
) -> Home:
    return Home(surface, language, path, keywords, tag, requires, body, note, roots)


# One file per surface. Keywords are exact queries or token phrases, not a
# fuzzy search: a miss stays a miss.
HOMES: tuple[Home, ...] = (
    _h(
        "std/string",
        "aura",
        "tests/suite/string_join.aura",
        ("string-join", "string join", "std/string", "string", "string-ref", "string-split"),
        tag="string",
        requires=("std/string",),
        body='(check= "a b" (string-join (list "a" "b") " "))',
        roots=("lib/std/string.aura",),
        note="std/string behavior, including string-join.",
    ),
    _h(
        "std/list",
        "aura",
        "tests/suite/list_srfi.aura",
        ("iota", "std/list", "std/iter", "list", "iter"),
        tag="list",
        requires=("std/list",),
        body="(check= (list 0 1 2) (iota 3))",
        roots=("lib/std/list.aura", "lib/std/iter.aura"),
        note="std/list contract, including the std/iter re-export of the same names.",
    ),
    _h(
        "runtime/pair-scope-recycle",
        "aura",
        "tests/suite/pair_scope_recycle.aura",
        ("with-arena", "pair id", "pair-id", "cons", "gc", "recycle"),
        tag="gc",
        requires=(),
        body="(check= 3 (with-arena (+ (car (cons 1 2)) (cdr (cons 1 2)))))",
        roots=("src/compiler/runtime_ssot.cpp", "src/compiler/aura_jit_runtime.cpp"),
        note="Arena-scoped pair ids are recycled at scope pop (#5518).",
    ),
    _h(
        "std/vector",
        "aura",
        "tests/suite/vector_srfi.aura",
        ("std/vector", "vector-ref", "vector-map", "vector"),
        tag="vector",
        requires=("std/vector",),
        body="(check= 20 (vector-ref (vector 10 20 30) 1))",
        roots=("lib/std/vector.aura",),
        note="std/vector contract.",
    ),
    _h(
        "std/sort",
        "aura",
        "tests/suite/sort_srfi.aura",
        ("std/sort", "std/algorithm", "sorted?", "list-sort", "sort", "algorithm"),
        tag="sort",
        requires=("std/sort",),
        body="(check= (list 1 2 3) (sort (list 3 1 2)))",
        roots=("lib/std/sort.aura", "lib/std/algorithm.aura"),
        note="std/sort contract, including the std/algorithm re-export of the same names.",
    ),
    _h(
        "std/json",
        "aura",
        "tests/suite/json_reg_split.aura",
        ("std/json", "json-parse", "json-encode", "json"),
        tag="json",
        body='(check= #f (json-parse "false"))',
        roots=("lib/std/json.aura", "src/compiler/evaluator_primitives_json.cpp"),
        note="std/json parse and encode. json-parse of the JSON false literal is #f.",
    ),
    _h(
        "std/world-state",
        "aura",
        "tests/suite/world_state_facts.aura",
        ("std/world-state", "world-state", "ws:value", "ws:assert!", "ws:snapshot", "ws:path"),
        tag="world-state",
        requires=("std/world-state",),
        body='(check= "table" (ws:value (ws:assert! (ws:empty) "cup" "on" "table" (hash "ts" 0)) "cup" "on"))',
        roots=(
            "lib/std/world-state.aura",
            "lib/std/world-state.aura-type",
            "tests/suite/world_state_facts.aura",
        ),
        note="std/world-state facts, scene graph, TTL/confidence, delta, snapshots (#6217).",
    ),
    _h(
        "std/reasoner",
        "aura",
        "tests/suite/reasoner_derive.aura",
        ("std/reasoner", "reasoner", "reasoner:derive", "reasoner:rule!", "reasoner:incremental!", "reasoner:explain"),
        tag="reasoner",
        requires=("std/reasoner",),
        body="(check= 0 (length (reasoner:rules (reasoner:make (hash)))))",
        roots=(
            "lib/std/reasoner.aura",
            "lib/std/reasoner.aura-type",
            "tests/suite/reasoner_derive.aura",
        ),
        note="std/reasoner forward-chain rules over std/world-state, invariants and explanations (#6218).",
    ),
    _h(
        "std/temporal-guard",
        "aura",
        "tests/suite/temporal_guard_clock.aura",
        ("std/temporal-guard", "temporal-guard", "tg:fresh-within?", "tg:freshness", "tg:watchdog", "tg:history"),
        tag="temporal-guard",
        requires=("std/temporal-guard",),
        body="(check= #t (tg:fresh-within? 100 300 (tg:make-clock 350)))",
        roots=(
            "lib/std/temporal-guard.aura",
            "lib/std/temporal-guard.aura-type",
            "tests/suite/temporal_guard_clock.aura",
        ),
        note="std/temporal-guard mock-clock freshness, debounce, watchdog and bounded-history STL predicates (#6219).",
    ),
    _h(
        "std/spatial",
        "aura",
        "tests/suite/spatial_geometry.aura",
        ("std/spatial", "spatial", "sp:tf-lookup", "sp:se3-compose", "sp:inside?", "tf-tree"),
        tag="spatial",
        requires=("std/spatial",),
        body="(check= #t (sp:se3-near? (sp:se3-identity) (sp:se3-identity) 1e-9))",
        roots=(
            "lib/std/spatial.aura",
            "lib/std/spatial.aura-type",
            "tests/suite/spatial_geometry.aura",
        ),
        note="std/spatial Vec3/Quat/SE(3), tf-tree cache, collision envelopes and scalar limits (#6220).",
    ),
    _h(
        "std/behavior-tree",
        "aura",
        "tests/suite/behavior_tree_tick.aura",
        ("std/behavior-tree", "behavior tree", "bt:tick", "bt:sequence", "bt:selector", "bt:action"),
        tag="behavior-tree",
        requires=("std/behavior-tree",),
        body='(check= "success" (bt:last-status (bt:tick (bt:action "go" (lambda (ctx) #t)) (bt:make-state (hash)))))',
        roots=(
            "lib/std/behavior-tree.aura",
            "lib/std/behavior-tree.aura-type",
            "tests/suite/behavior_tree_tick.aura",
        ),
        note="std/behavior-tree composites/decorators, scoped blackboard, fiber ticks and exports (#6221).",
    ),
    _h(
        "std/action-contract",
        "aura",
        "tests/suite/action_contract_gate.aura",
        ("std/action-contract", "action contract", "ac:gate-action", "ac:execute", "ac:learn!", "ac:define!"),
        tag="action-contract",
        requires=("std/action-contract",),
        body='(check= #f (hash-ref (ac:gate-action (ac:make) "missing" (hash)) "accepted" #t))',
        roots=(
            "lib/std/action-contract.aura",
            "lib/std/action-contract.aura-type",
            "tests/suite/action_contract_gate.aura",
        ),
        note="std/action-contract PDDL-style contracts, safety gateway, fallbacks and replay-gated learning (#6222).",
    ),
    _h(
        "std/extract",
        "aura",
        "tests/suite/export_contracts.aura",
        ("extract-code", "llm:extract-code", "std/extract"),
        tag="extract",
        requires=("std/extract",),
        body='(check= "x" (extract-code "x"))',
        roots=("lib/std/extract.aura",),
        note=("Text extractor is extract-code. The agent extractor is llm:extract-code. Both belong in this home."),
    ),
    _h(
        "std/refactor",
        "aura",
        "tests/suite/refactor_rename_inline.aura",
        (
            "refactor:rename-var",
            "refactor:inline-function",
            "refactor:extract-function",
            "safe-refactor:replace-fn",
            "std/refactor",
            "std/safe-refactor",
        ),
        tag="refactor",
        requires=("std/refactor", "std/safe-refactor"),
        body='(check (refactor:rename-var "old" "new"))',
        roots=("lib/std/refactor.aura", "lib/std/safe-refactor.aura"),
        note=(
            "Refactor wrappers move the workspace through the registered "
            "mutate:* small steps: rename-symbol / inline-call / rebind."
        ),
    ),
    _h(
        "std/gate",
        "aura",
        "tests/suite/gate_unified.aura",
        (
            "gate:new",
            "gate:evaluate",
            "gate:install!",
            "gate:keep?",
            "gate:metric",
            "std/gate",
            "acceptance gate",
        ),
        tag="gate",
        requires=(
            "std/gate",
            "std/contract",
            "std/evo-core",
            "std/evo",
            "std/agent",
        ),
        body='(check (gate:keep? (gate:evaluate (gate:new (hash "potential" (lambda (fb) (list 1.0 0.0)))) (hash))))',
        roots=(
            "lib/std/gate.aura",
            "lib/std/evo-core.aura",
            "lib/std/agent.aura",
            "lib/std/safe-refactor.aura",
            "lib/std/hot-strategy.aura",
            "lib/std/rule.aura",
        ),
        note=(
            "One acceptance gate (#5255): a feedback record plus a potential "
            "and #5253 invariants decide KEEP/ROLLBACK; daily paths and "
            "evo:commit!/evo:trial share it; no gate records gate=none."
        ),
    ),
    _h(
        "std/validation",
        "aura",
        "tests/suite/validate_split.aura",
        (
            "val:split",
            "val:deflate",
            "val:evidence",
            "val:attach",
            "std/validation",
            "purge",
            "embargo",
            "deflated metric",
        ),
        tag="validation",
        requires=("std/validation", "std/gate", "std/hyper-heuristic"),
        body=('(check= 1 (val:split-count (val:split 100 (hash "train" 40 "test" 20))))'),
        roots=("lib/std/validation.aura", "lib/std/gate.aura", "lib/contrib/aura-evo-algos/hyper-heuristic.aura"),
        note=(
            "Time-ordered train/test splits with purge and embargo, the "
            "deflated metric (#5316), and the out-of-sample evidence a "
            "#5255 gate can require."
        ),
    ),
    _h(
        "std/mutate",
        "aura",
        "tests/suite/mutate_catalog.aura",
        (
            "mutate:catalog",
            "mutate:catalog-entry",
            "mutate:catalog-check",
            "mutate:catalog-count",
            "std/mutate",
        ),
        tag="mutate",
        requires=("std/mutate", "std/refactor", "std/gate"),
        body="(check= 30 (mutate:catalog-count))",
        roots=("lib/std/mutate.aura",),
        note=(
            "The operator catalog is data: 30 mutate:* rows checked against "
            "kMutateHygieneInventory; refactor paths route results to the "
            "#5255 gate."
        ),
    ),
    _h(
        "std/contract",
        "aura",
        "tests/suite/contracts_invariants.aura",
        (
            "contract:set",
            "contract:protect",
            "contract:invariant",
            "contract:invariant-on",
            "contract:detector-set",
            "contract:activate!",
            "contract:last-failure",
            "std/contract",
            "protection set",
        ),
        tag="contract",
        requires=(
            "std/contract",
            "std/agent",
            "std/safe-refactor",
            "std/refactor",
            "std/hot-strategy",
            "std/rule",
            "std/evo-meta",
        ),
        body='(check (contract:set? (contract:protect (contract:set) "gate")))',
        roots=("lib/std/contract.aura",),
        note=(
            "Executable invariants + protection sets (#5253). The daily paths "
            "(agent:round / safe-refactor / refactor:* / hot-strategy:swap! / "
            "rule:apply) consult the active set; evo-meta's protected reads it."
        ),
    ),
    _h(
        "std/contract (engine hard gate)",
        "aura",
        "tests/suite/contract_hard_gate.aura",
        (
            "contract-protected",
            "protected-no-operator",
            "contract:activate!",
            "mutate:rebind",
            "hard gate",
        ),
        tag="contract",
        requires=("std/contract", "std/evo"),
        body='(check (pair? (mutate :rebind "gate" "(lambda (x) 0)")))',
        roots=(
            "lib/std/contract.aura",
            "src/compiler/mutate_type_gate.hh",
            "src/compiler/evaluator_primitives_mutate.cpp",
            "src/compiler/evo_log.hh",
        ),
        note=(
            "The #5253 structural half mirrored into the #5317 engine hard "
            "gate: a direct mutate:* on a protected name is refused with a "
            "queryable reason and a ROLLBACK row in the #5251 trace."
        ),
    ),
    _h(
        "std/negative",
        "aura",
        "tests/suite/contracts_negative_selection.aura",
        (
            "negative:train",
            "negative:detect",
            "negative:register",
            "negative:evidence",
            "negative selection",
            "std/negative",
            "anomaly detector",
        ),
        tag="negative-selection",
        requires=("std/negative", "std/contract", "std/feedback", "std/workspace"),
        body='(check (negative:detector-set? (negative:train "t" (list (list 0.0 0.0)))))',
        roots=(
            "lib/contrib/aura-evo-algos/negative.aura",
            "lib/contrib/aura-evo-algos/qd.aura",
            "lib/contrib/aura-evo-algos/qd.aura-type",
            "lib/std/contract.aura",
        ),
        note=(
            "Negative selection over a candidate's behaviour vector (#5271): "
            "self = already-KEEP behaviour, V-detectors fire outside it, and "
            "the hit is one #5253 detector-set source (warn by default, "
            "reject refuses through the same gate; no evidence is skipped)."
        ),
    ),
    _h(
        "std/feedback",
        "aura",
        "tests/suite/feedback_record.aura",
        (
            "feedback:rebind",
            "feedback:transform",
            "feedback:record",
            "feedback:snapshot",
            "feedback:test-result",
            "feedback",
            "source-diff",
            "std/feedback",
            "std/source-diff",
            "ws:diff",
            "mutation:trace",
            "transform feedback record",
        ),
        tag="feedback",
        requires=("std/feedback", "std/workspace", "std/ast", "tools/ast-viz"),
        body='(check (hash? (feedback:rebind "f" "(lambda (x) (* x 2))")))',
        roots=(
            "lib/std/feedback.aura",
            "lib/std/source-diff.aura",
            "lib/std/workspace.aura",
            "lib/std/ast.aura",
            "tools/ast-viz.aura",
        ),
        note=(
            "One transformation's feedback record (#5254): identity, define-level "
            "source diff, type conclusion, contract result, selected test case, "
            "execution kind, metric delta. Also the three mutation readers "
            "(ws:state / mutation:trace / query :mutation-log) agreeing."
        ),
    ),
    _h(
        "std/search",
        "aura",
        "tests/suite/search_clonal.aura",
        ("search:init", "search:kinds", "std/search"),
        tag="search",
        requires=("std/search",),
        body='(check (member "clonal" (search:kinds)))',
        roots=("lib/std/search.aura",),
        note=("One search protocol over the program space. Every kind is a value; new kinds append a case here."),
    ),
    _h(
        "std/edit-search",
        "aura",
        "tests/suite/edit_search.aura",
        ("std/edit-search", "edit-search", "edit-search:run", "stage gate"),
        tag="edit-search",
        requires=("std/edit-search",),
        body=(
            '(check= (list "a") (map (lambda (e) (hash-ref e "name"))\n'
            '  (edit-search:legal (hash "stages" (list "s0" "s1")\n'
            '                         "edits" (list (hash "name" "a" "stage" "s0")\n'
            '                                       (hash "name" "b" "stage" "s1"))\n'
            '                         "evaluate" (lambda (seq) 0))\n'
            "                    (list))))"
        ),
        roots=("lib/std/edit-search.aura",),
        note=(
            "Stage-aware tree search over edit sequences (#5413): the stage gate, the budget, "
            "dead ends, and what each engine (prop:tree, std/search beam) finds."
        ),
    ),
    _h(
        "std/race",
        "aura",
        "tests/suite/fiber_race.aura",
        ("std/race", "race:halving", "race:bandit", "fiber race", "race"),
        tag="race",
        requires=("std/race",),
        body="(check (hash? (race:make (hash))))",
        roots=("lib/std/race.aura",),
        note=(
            "Racing fibers that already run (#5413): successive halving and bandit cancellation "
            "by intermediate score; budget rows in the std/portfolio shape."
        ),
    ),
    _h(
        "std/schedule",
        "aura",
        "tests/suite/schedule.aura",
        ("std/schedule", "schedule:after", "schedule:open", "schedule", "timer"),
        tag="schedule",
        requires=("std/schedule",),
        body="(check (hash? (schedule:make (hash))))",
        roots=("lib/std/schedule.aura",),
        note=(
            "Timers over (fiber:sleep ms) and a directory of alarm files that survives a "
            "restart (#5414): fire once, cancel, at-least-once recovery."
        ),
    ),
    _h(
        "std/webhook",
        "aura",
        "tests/suite/webhook.aura",
        ("std/webhook", "webhook:route!", "webhook:make", "webhook", "inbound http"),
        tag="webhook",
        requires=("std/webhook",),
        body="(check (hash? (webhook:make (hash))))",
        roots=("lib/std/webhook.aura",),
        note=(
            "The inbound HTTP/webhook server (#5415): routes, the authentication hook (writes "
            "refused by default), the body limit, concurrency, audit, and the boundary with "
            "the health listener."
        ),
    ),
    _h(
        "std/websocket",
        "aura",
        "tests/suite/websocket.aura",
        ("std/websocket", "ws:make", "ws:broadcast!", "websocket"),
        tag="websocket",
        requires=("std/websocket",),
        body="(check (hash? (ws:make (hash))))",
        roots=("lib/std/websocket.aura",),
        note=(
            "RFC 6455 WebSocket server (#5882): HTTP upgrade on tcp-listen, text and binary "
            "frames, ping/pong, close, fragmentation, per-connection fibers, and broadcast."
        ),
    ),
    _h(
        "std/portfolio",
        "aura",
        "tests/suite/portfolio_select.aura",
        ("std/portfolio", "portfolio:run", "portfolio"),
        tag="portfolio",
        requires=("std/portfolio",),
        body="(check (hash? (portfolio:make (hash))))",
        roots=("lib/contrib/aura-evo-algos/portfolio.aura",),
        note=(
            "Algorithm portfolios (#4945): registry, budgeted runs with a watchdog, "
            "equal / successive-halving / ucb / thompson allocation, performance matrix."
        ),
    ),
    _h(
        "lang/module",
        "aura",
        "tests/suite/module.aura",
        ("lang/module", "module-get", "overwrite warning", "module"),
        tag="module",
        body='(check (module? (use "std/list")))',
        roots=(
            "src/compiler/evaluator_module_loader.cpp",
            "src/compiler/evaluator_primitives_module.cpp",
            "src/core/module_boundary.ixx",
        ),
        note="export, require, and the overwrite warning.",
    ),
    _h(
        "lang/parser",
        "aura",
        "tests/suite/paren_semi_comment.aura",
        ("unclosed list", "unclosed-list", "(;", "lang/parser", "parser"),
        tag="parser",
        body="(check= expected actual)",
        note=(
            "Parser language face, including the unclosed-list diagnostic and "
            "the `(;` form. An unclosed program is its own file; it cannot sit "
            "inside test-case."
        ),
        roots=(
            "src/parser/",
            "src/compiler/diag.ixx",
            "src/compiler/evaluator_primitives_diagnostic.cpp",
        ),
    ),
    _h(
        "runtime/fiber",
        "aura",
        "tests/suite/fiber_cancel_text.aura",
        ("fiber cancel", "fiber:cancel", "runtime/fiber", "fiber:sleep", "fiber sleep"),
        tag="fiber",
        body=(
            '(define payload "fiber-cancelled: cancel requested via (fiber:cancel)")\n'
            "(define cf (fiber:spawn (lambda ()\n"
            "  (try (let loop ((i 0))\n"
            "         (fiber:yield)\n"
            "         (loop (+ i 1)))\n"
            '       (catch (e) (format "~a" e))))))\n'
            "(check= #t (fiber:cancel cf))\n"
            "(check= payload (fiber:join cf))"
        ),
        roots=(
            "src/serve/fiber",
            "src/serve/scheduler.cpp",
            "src/serve/scheduler.h",
            "src/core/fiber_context",
            "src/compiler/fiber",
            "src/compiler/evaluator_fiber",
            "src/compiler/evaluator_primitives_fiber",
            # fiber:spawn / cancel / yield / sleep are registered in the messaging TU
            "src/compiler/evaluator_primitives_messaging.cpp",
        ),
        note="runtime/fiber cancel payload. Cancellation is not a type error.",
    ),
    _h(
        "runtime/orch",
        "aura",
        "tests/suite/orchestrator.aura",
        ("runtime/orch", "orchestrator", "orch"),
        tag="orch",
        requires=("std/orch",),
        roots=("src/orch/", "lib/std/orch.aura"),
        note="runtime/orch behavior.",
    ),
    _h(
        "runtime/workspace",
        "aura",
        "tests/suite/workspace_source_ssot.aura",
        ("runtime/workspace", "workspace", "current-source"),
        tag="workspace",
        roots=(
            "src/core/workspace",
            "src/compiler/evaluator_workspace",
            "src/compiler/evaluator_primitives_workspace",
            "src/compiler/evaluator_primitives_query_workspace",
            "lib/std/query-workspace.aura",
        ),
        note="runtime/workspace source and require behavior.",
    ),
    _h(
        "typecheck oracle",
        "aura",
        "tests/suite/typecheck_three_paths.aura",
        ("typecheck-status", "typecheck-current", "typecheck", "--typecheck"),
        tag="typecheck",
        body="(check (string? (typecheck-current)))",
        roots=(
            "src/compiler/evaluator_primitives_eval",
            "src/compiler/evaluator_typecheck",
            "src/compiler/service_typecheck",
            "src/compiler/reg_split_parts_decl.inc",
        ),
        note=(
            "In-process typecheck oracle: one conclusion with the mutate gate and "
            "--typecheck, and the #5240 record list as a value."
        ),
    ),
    _h(
        "query / query: semantic view",
        "aura",
        "tests/suite/query_semantic_view.aura",
        (
            "query:defines",
            "query :defines :records",
            "query:define-records",
            "query:reaches",
            "query:help",
            "define-lookup",
        ),
        tag="query",
        requires=("std/test", "std/query"),
        body='(check (hash? (car (query:define-record "f"))))',
        roots=(
            "src/compiler/evaluator_primitives_query",
            "src/compiler/evaluator_defuse_index.cpp",
            "lib/std/query.aura",
        ),
        note="query: program semantic view: define records, spans, callers/callees, help coverage.",
    ),
    _h(
        "regex",
        "aura",
        "tests/suite/regex_codepoints.aura",
        ("regex-find", "regex-match?", "regex-replace", "regex-split", "std/regex"),
        tag="regex",
        requires=("std/regex",),
        body='(check= "陈" (regex-find "." "陈"))',
        roots=(
            "src/compiler/evaluator_primitives_math.cpp",
            "src/compiler/regex_utf8.hh",
            "lib/std/regex.aura",
        ),
        note="regex-find, regex-match?, regex-replace, and regex-split count Unicode code points.",
    ),
    _h(
        "cli/help",
        "python",
        "tests/python/process/test_cli_help.py",
        ("--help", "cli help", "help"),
        note="CLI / help process checks. Behavior assertions do not go in this file.",
    ),
    _h(
        "diagnostic-location",
        "python",
        "tests/python/process/test_diagnostic_location.py",
        ("--load", "oneshot", "file face", "diagnostic location"),
        note=("Process faces only: --load vs the file face vs oneshot. Behavior assertions do not go in this file."),
    ),
    _h(
        "cross-mode",
        "python",
        "tests/python/process/test_cross_mode.py",
        ("cross-mode", "cross mode"),
        note=("Cross-mode process gate (tests/cross_mode/). Behavior assertions do not go in this file."),
    ),
    _h(
        "sandbox",
        "python",
        "tests/python/process/test_sandbox.py",
        ("Restricted", "AURA_SANDBOX", "sandbox", "production sandbox"),
        note=("Production sandbox / Restricted process checks. Behavior assertions do not go in this file."),
    ),
    _h(
        "embodied commonsense pilot",
        "python",
        "tests/python/process/test_embodied_commonsense_pilot.py",
        ("std/embodied-commonsense", "embodied-commonsense", "embodied pilot", "pilot report"),
        roots=(
            "examples/embodied-commonsense/pilot.aura",
            "tests/python/process/test_embodied_commonsense_pilot.py",
            "docs/rfc-v0.3.17-embodied-commonsense-stdlib.md",
            "docs/stdlib/embodied-commonsense.md",
        ),
        note="No-hardware embodied commonsense end-to-end pilot process checks and deterministic report (#6223).",
    ),
    _h(
        "std retired",
        "python",
        "tests/python/process/test_std_retired.py",
        ("std/pipeline", "std/synthesize-v2", "std/compat", "retired std module"),
        roots=("src/compiler/std_retired.hh", "lib/std/synthesize.aura", "lib/contrib/aura-evo-algos/aura.toml"),
        note=(
            "lib/std modules retired from std: forwarded names warn once, removed names say where they "
            "went, moved modules load from lib/contrib as their package."
        ),
    ),
    _h(
        "package manifest",
        "python",
        "tests/python/process/test_package_manifest.py",
        ("aura.toml", "package manifest"),
        roots=("src/cli/package_manifest.cpp", "src/cli/package_manifest.hh"),
        note="aura.toml package manifest: git, path, and index dependencies are parsed, not fetched.",
    ),
    _h(
        "package lock",
        "python",
        "tests/python/process/test_package_lock.py",
        ("aura.lock", "minimal version selection"),
        roots=("src/cli/package_lock.cpp", "src/cli/package_lock.hh"),
        note="MVS resolver and aura.lock. Published tags come from a local catalog. No network fetch.",
    ),
    _h(
        "package cache",
        "python",
        "tests/python/process/test_package_fetch.py",
        ("package cache", "aura vendor"),
        roots=(
            "src/compiler/package_roots.cpp",
            "src/compiler/package_roots.hh",
            "src/compiler/package_tree.hh",
            "src/compiler/module_search.hh",
        ),
        note="Fetch locked git packages into the content-addressed cache and ./vendor. std/ stays the shipped library.",
    ),
    _h(
        "package index",
        "python",
        "tests/python/process/test_package_index.py",
        ("package index", "aura publish"),
        roots=(
            "src/cli/package_index.cpp",
            "src/cli/package_index.hh",
            "tools/pkg/check_index.py",
            "docs/pkg/index.md",
        ),
        note="Sparse package index: resolve a version constraint from a local directory and append one publish line.",
    ),
    _h(
        "package native",
        "python",
        "tests/python/process/test_package_native.py",
        ("package native", "aura pkg"),
        roots=(
            "src/compiler/package_native.cpp",
            "src/compiler/package_native.hh",
            "src/compiler/ed25519_verify.cpp",
            "src/compiler/ed25519_verify.hh",
            "docs/pkg/native.md",
        ),
        note="Precompiled native artifacts: build a tar.zst, verify ed25519, and call the host export.",
    ),
    _h(
        "package templates",
        "python",
        "tests/python/process/test_pkg_templates.py",
        ("package templates", "aura new package"),
        roots=(
            "templates/new/package",
            "templates/new/native-package",
            "docs/pkg/guide.md",
            "docs/pkg/authoring.md",
        ),
        note="aura new package / native-package: test, publish, resolve, vendor, yank, and call the native probe.",
    ),
    _h(
        "package commands",
        "python",
        "tests/python/process/test_pkg_commands.py",
        ("package commands", "aura add"),
        roots=(
            "src/cli/package_commands.cpp",
            "src/cli/package_commands.hh",
        ),
        note="aura add / remove / update / fetch / verify and publish --dry-run, end to end on a local index.",
    ),
    _h(
        "package capability",
        "python",
        "tests/python/process/test_package_caps.py",
        ("package capability", "pkg audit"),
        roots=(
            "src/compiler/package_caps.cpp",
            "src/compiler/package_caps.hh",
            "docs/pkg/capabilities.md",
        ),
        note="Per-package capability intersection and aura pkg audit. Native load still needs allow-native.",
    ),
    _h(
        "aura ext",
        "python",
        "tests/python/process/test_aura_ext.py",
        ("aura ext", "ext load"),
        roots=(
            "include/aura_ext.h",
            "lib/rt/ext.c",
            "docs/abi/aura-ext.md",
        ),
        note="Stable C ABI: one primitive table for a loaded .so, c-func, and AOT-C.",
    ),
    _h(
        "arena",
        "cpp",
        "tests/core/test_arena_batch.cpp",
        ("arena",),
        note="C++ arena theme batch. Extend this file.",
    ),
    _h(
        "FlatAST",
        "cpp",
        "tests/core/test_flatast_atomic_lock_batch.cpp",
        ("FlatAST",),
        note="C++ FlatAST lock / atomic batch. Extend this file.",
    ),
    _h(
        "mutation-boundary",
        "cpp",
        "tests/compiler/test_mutation_boundary_batch.cpp",
        ("mutation boundary", "mutation guard"),
        note="C++ mutation-boundary batch. Extend this file.",
    ),
    _h(
        "occurrence",
        "cpp",
        "tests/compiler/test_mutation_occurrence_dirty_batch.cpp",
        ("occurrence", "dirty-key"),
        note="C++ occurrence batch. Extend this file.",
    ),
    _h(
        "linear",
        "cpp",
        "tests/compiler/test_linear_cross_closure.cpp",
        ("linear ownership", "cross-closure", "linear"),
        note="C++ linear-ownership home. Extend this file.",
    ),
    _h(
        "dead-coercion",
        "cpp",
        "tests/compiler/test_dead_coercion_batch.cpp",
        ("dead coercion", "CastOp"),
        note="C++ dead-coercion batch. Extend this file.",
    ),
    _h(
        "aot-jit",
        "cpp",
        "tests/compiler/test_jit_aot_hot_update_unit_batch.cpp",
        ("SpecJIT", "relower", "aot"),
        note="C++ AOT / SpecJIT batch. Extend this file.",
    ),
    _h(
        "obs-schema",
        "cpp",
        "tests/compiler/obs_schema_cases.hpp",
        ("obs schema", "observability schema"),
        note="Schema-only rows go in this header. The matrix driver stays a separate TU.",
    ),
    _h(
        "capability",
        "cpp",
        "tests/core/test_capability_sandbox_batch.cpp",
        ("capability sandbox", "capability"),
        note="C++ capability batch. Process-level Restricted checks use the Python sandbox home.",
    ),
    _h(
        "hotpath",
        "cpp",
        "tests/core/test_hotpath_matrix_batch.cpp",
        ("hotpath", "hot-path"),
        note="C++ hot-path matrix. Extend this file.",
    ),
)


@dataclass(frozen=True)
class CaseRec:
    name: str
    kind: str
    hash_issues: tuple[int, ...]


@dataclass(frozen=True)
class FileRec:
    path: str
    filename_issues: tuple[int, ...]
    banner_issues: tuple[int, ...]
    text_issues: tuple[int, ...]
    cases: tuple[CaseRec, ...]
    header: str


def norm(text: str) -> str:
    folded = text.strip().casefold().replace("_", " ").replace(":", " ").replace("/", " ")
    folded = re.sub(r"(?<=[a-z0-9?])-(?=[a-z0-9])", " ", folded)
    folded = re.sub(r"[#]+", " ", folded)
    return re.sub(r"\s+", " ", folded).strip()


def tokens(text: str) -> tuple[str, ...]:
    folded = norm(text)
    if not folded:
        return ()
    if not re.search(r"[a-z0-9]", folded) or folded.startswith("--"):
        return (folded,)
    return tuple(folded.split())


def keyword_score(keyword: str, query: str) -> int:
    got = tokens(keyword)
    want = tokens(query)
    if not got or not want:
        return 0
    if got == want:
        return 1000 + len(got)
    if len(got) < len(want):
        span = len(got)
        for i in range(len(want) - span + 1):
            if want[i : i + span] == got:
                return 500 + span
    return 0


def _norm_rel(path: str) -> str:
    rel = path.replace("\\", "/").strip()
    if rel.startswith("./"):
        rel = rel[2:]
    return rel


def path_hits(path: str, root: str) -> bool:
    """True when a repo-relative path is this genealogy root.

    A root ending in ``/`` is a directory. A last component that contains
    ``.`` is one file. Any other root is a stem: the next character is the
    end, ``/``, ``.``, or ``_``.
    """
    rel = _norm_rel(path)
    needle = root.replace("\\", "/").strip()
    if not rel or not needle:
        return False
    if needle.endswith("/"):
        base = needle[:-1]
        return rel == base or rel.startswith(needle)
    if "." in Path(needle).name:
        return rel == needle
    if rel == needle:
        return True
    if not rel.startswith(needle):
        return False
    return rel[len(needle)] in {"/", ".", "_"}


def match_homes(path: str) -> tuple[Home, ...]:
    """Homes whose file or touched root is this path. Not a query search."""
    rel = _norm_rel(path)
    found: list[Home] = []
    for home in HOMES:
        if path_hits(rel, home.path) or any(path_hits(rel, root) for root in home.roots):
            found.append(home)
    return tuple(found)


def resolve_homes(query: str) -> tuple[Home, ...]:
    best = 0
    winners: list[Home] = []
    for home in HOMES:
        score = 0
        for keyword in home.keywords:
            score = max(score, keyword_score(keyword, query))
        if score > best:
            best = score
            winners = [home]
        elif score == best and score > 0:
            winners.append(home)
    return tuple(winners)


def query_issue(query: str) -> int | None:
    match = re.search(r"(?:#|\bissue\s+)(\d{3,5})\b", query, re.I)
    if not match:
        return None
    return int(match.group(1))


def case_slug(query: str) -> str:
    folded = query.strip().casefold()
    if folded in {"(;", "( ;"}:
        return "paren-semi"
    if folded.startswith("--") or folded in {"help", "cli help"}:
        slug_src = "help" if "help" in folded else folded
    else:
        slug_src = folded
    slug = re.sub(r"[^a-z0-9]+", "-", slug_src).strip("-")
    slug = re.sub(r"(?:^|-)(\d{3,5})$", "", slug).strip("-")
    return slug or "case"


def _indent_body(body: str) -> str:
    lines = body.split("\n")
    indented = ["  " + line for line in lines]
    indented[-1] = indented[-1] + ")"
    return "\n".join(indented)


def aura_snippet(home: Home, query: str) -> str:
    issue = query_issue(query)
    if issue is None:
        meta = f'(hash "tags" (list "{home.tag}"))'
    else:
        meta = f'(hash "issue" {issue} "tags" (list "{home.tag}"))'
    lines = ['(require "std/test" all:)']
    for mod in home.requires:
        lines.append(f'(require "{mod}" all:)')
    lines.append(f'(test-file "{Path(home.path).name}")')
    lines.append(f'(test-case "{case_slug(query)}" {meta}')
    lines.append(_indent_body(home.body))
    lines.append("(test-finish)")
    return "\n".join(lines)


def harness_note(path: str) -> str:
    file = ROOT / path
    try:
        text = file.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return "Home file is not in the tree. Do not invent a different path."
    if "(test-case" in text:
        return (
            "This file already uses test-case. Append another case. "
            "Keep a single (test-file ...) and a single (test-finish)."
        )
    return (
        "This file still uses an older harness. Append the new case in the "
        "std/test shape above. Do not add another failure counter."
    )


def _python_snippet(home: Home, query: str) -> str:
    name = case_slug(query).replace("-", "_")
    return (
        f"# Append a process check to {home.path}.\n"
        "# Behavior assertions do not go in this file.\n"
        f'# (0, "{name}", "part.Case.test_{name}")\n'
    )


def _cpp_snippet(home: Home) -> str:
    return (
        f"Append an AC function to {home.path} and call it from main / run_all.\n"
        "Put the issue number in a comment, not in the filename.\n"
        "Do not paste the Aura std/test form into this C++ file.\n"
    )


def _parser_diagnostic_snippet() -> str:
    return (
        "diagnostic file (the program itself is unclosed, so it is not inside test-case):\n"
        ";; expect-status: 1\n"
        ";; expect-err: unclosed list opened at line 1\n"
        "(;\n"
    )


def render_home(query: str) -> tuple[int, str]:
    query = query.strip()
    winners = resolve_homes(query)
    if not winners:
        text = f'not found: no home for "{query}".\nDo not guess a file.\n{CREATE_RULE}'
        return 1, text
    if len(winners) > 1:
        lines = [
            f'not found: "{query}" matches more than one home.',
            "Do not guess a file.",
        ]
        for home in winners:
            lines.append(f"- {home.surface} {home.path}")
        lines.append(CREATE_RULE.rstrip("\n"))
        return 1, "\n".join(lines) + "\n"
    home = winners[0]
    lines = [
        f"home: {home.path}",
        f"surface: {home.surface}",
        f"language: {home.language}",
        f"note: {home.note}",
        "",
        "append:",
    ]
    if home.language == "aura":
        lines.append(aura_snippet(home, query))
        lines.append(harness_note(home.path))
        if home.surface == "lang/parser":
            lines.append(_parser_diagnostic_snippet().rstrip("\n"))
    elif home.language == "python":
        lines.append(_python_snippet(home, query).rstrip("\n"))
    else:
        lines.append(_cpp_snippet(home).rstrip("\n"))
    lines.append(CREATE_RULE.rstrip("\n"))
    return 0, "\n".join(lines) + "\n"


_ISSUE_RE = re.compile(r"(?i)(?:issue\s*)?#(\d{3,5})\b")
_HASH_ISSUE_RE = re.compile(r'"issue"\s+(\d{3,5})\b')
_FILENAME_ISSUE_RE = re.compile(r"(?<![0-9])(\d{3,5})(?![0-9])")
_TEST_CASE_RE = re.compile(r'\(test-case\s+"([^"]+)"')
_TEST_SUITE_RE = re.compile(r'\(test-suite\s+"([^"]+)"')
_CHECK_RE = re.compile(r'\(check\s+"([^"]*)"')
_T_EQ_RE = re.compile(r'\(t=\s+"([^"]+)"')
_PY_TEST_RE = re.compile(r"^\s*def (test_[A-Za-z0-9_]+)\s*\(", re.M)


def _issues_in(text: str) -> tuple[int, ...]:
    return tuple(sorted({int(n) for n in _ISSUE_RE.findall(text)}))


def _hash_issues(text: str, open_at: int) -> tuple[int, ...]:
    depth = 0
    for i in range(open_at, len(text)):
        char = text[i]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                found = {int(n) for n in _HASH_ISSUE_RE.findall(text[open_at : i + 1])}
                return tuple(sorted(found))
    return ()


def _aura_cases(text: str) -> tuple[CaseRec, ...]:
    found: list[CaseRec] = []
    for match in _TEST_CASE_RE.finditer(text):
        cursor = match.end()
        while cursor < len(text) and text[cursor].isspace():
            cursor += 1
        hashed: tuple[int, ...] = ()
        if text.startswith("(hash", cursor):
            hashed = _hash_issues(text, cursor)
        found.append(CaseRec(match.group(1), "test-case", hashed))
    for pattern, kind in ((_TEST_SUITE_RE, "test-suite"), (_CHECK_RE, "check"), (_T_EQ_RE, "t=")):
        for match in pattern.finditer(text):
            found.append(CaseRec(match.group(1), kind, ()))
    return tuple(found)


def _py_cases(text: str) -> tuple[CaseRec, ...]:
    return tuple(CaseRec(name, "py", ()) for name in _PY_TEST_RE.findall(text))


def _read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def scan_tree(root: Path, *, rel_to: Path | None = None) -> tuple[FileRec, ...]:
    """Parse test sources under root. rel_to defaults to root."""
    root = root.resolve()
    base = (rel_to or root).resolve()
    found: list[FileRec] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [name for name in dirnames if name != "__pycache__" and not name.startswith(".")]
        for filename in filenames:
            path = Path(dirpath) / filename
            if path.suffix.lower() not in _SOURCE_SUFFIXES:
                continue
            rel = path.resolve().relative_to(base).as_posix()
            if rel in _SKIP_REL:
                continue
            text = _read(path)
            if not text:
                continue
            header_lines = text.splitlines()[:_HEADER_LINES]
            banner_lines = text.splitlines()[:_BANNER_LINES]
            suffix = path.suffix.lower()
            if suffix == ".aura":
                cases = _aura_cases(text)
            elif suffix == ".py":
                cases = _py_cases(text)
            else:
                cases = ()
            fname_issues = tuple(sorted({int(n) for n in _FILENAME_ISSUE_RE.findall(path.name)}))
            found.append(
                FileRec(
                    path=rel,
                    filename_issues=fname_issues,
                    banner_issues=_issues_in("\n".join(banner_lines)),
                    text_issues=_issues_in(text),
                    cases=cases,
                    header="\n".join(header_lines),
                )
            )
    found.sort(key=lambda rec: rec.path)
    return tuple(found)


_CACHE: tuple[FileRec, ...] | None = None


def default_files() -> tuple[FileRec, ...]:
    global _CACHE
    if _CACHE is None:
        _CACHE = scan_tree(ROOT / "tests", rel_to=ROOT)
    return _CACHE


def _fmt_issues(nums: set[int]) -> str:
    if not nums:
        return "-"
    return ",".join(f"#{n}" for n in sorted(nums))


def _strong_issues(rec: FileRec, case: CaseRec | None = None) -> set[int]:
    nums = set(rec.filename_issues) | set(rec.banner_issues)
    if case is not None:
        nums.update(case.hash_issues)
    return nums


def contains_symbol(text: str, query: str) -> bool:
    raw = query.strip()
    if not raw:
        return False
    if not re.search(r"[A-Za-z0-9]", raw) or raw.startswith("-"):
        return raw.casefold() in text.casefold()
    if re.search(r"[\s\-]", raw):
        parts = [part for part in re.split(r"[\s\-]+", raw) if part]
        pattern = r"[:\s\-]+".join(re.escape(part) for part in parts)
        return re.search(pattern, text, re.I) is not None
    ident = re.compile(
        r"(?<![A-Za-z0-9\-])" + re.escape(raw) + r"(?![A-Za-z0-9\-])",
        re.I,
    )
    for match in ident.finditer(text):
        before = text[max(0, match.start() - 5) : match.start()]
        if before.casefold() == "std::":
            continue
        return True
    return False


def _case_rows_for_issue(number: int, files: tuple[FileRec, ...]) -> list[tuple[str, str, str]]:
    rows: list[tuple[str, str, str]] = []
    for rec in files:
        strong = number in rec.filename_issues or number in rec.banner_issues
        hashed = [case for case in rec.cases if number in case.hash_issues]
        mentioned = number in rec.text_issues or number in rec.filename_issues
        if not mentioned and not hashed:
            continue
        if strong and rec.cases:
            for case in rec.cases:
                rows.append((rec.path, case.name, _fmt_issues(_strong_issues(rec, case))))
        elif hashed:
            for case in hashed:
                rows.append((rec.path, case.name, _fmt_issues(_strong_issues(rec, case))))
        else:
            rows.append((rec.path, "(file)", f"#{number}"))
    rows.sort(key=lambda row: (row[0], row[1]))
    return rows


def _case_rows_for_name(query: str, files: tuple[FileRec, ...]) -> list[tuple[str, str, str]]:
    rows: list[tuple[str, str, str]] = []
    seen: set[tuple[str, str]] = set()

    def add(path: str, case: str, issues: str) -> None:
        key = (path, case)
        if key in seen:
            return
        seen.add(key)
        rows.append((path, case, issues))

    by_path = {rec.path: rec for rec in files}
    for rec in files:
        for case in rec.cases:
            if contains_symbol(case.name, query):
                add(rec.path, case.name, _fmt_issues(_strong_issues(rec, case)))
    for rec in files:
        if any(path == rec.path for path, _, _ in rows):
            continue
        if contains_symbol(rec.header, query):
            add(rec.path, "(file)", _fmt_issues(_strong_issues(rec)))
    winners = resolve_homes(query)
    if len(winners) == 1:
        home = winners[0]
        if not any(path == home.path for path, _, _ in rows):
            rec = by_path.get(home.path)
            text = rec.header if rec is not None else ""
            if rec is None or not contains_symbol(text, query):
                text = _read(ROOT / home.path)
            if contains_symbol(text, query):
                issues = _fmt_issues(_strong_issues(rec)) if rec is not None else "-"
                add(home.path, f"({query})", issues)
    rows.sort(key=lambda row: (row[0], row[1]))
    return rows


def _format_rows(rows: list[tuple[str, str, str]], *, home_line: str = "") -> str:
    lines: list[str] = []
    if home_line:
        lines.append(home_line)
    for path, case, issues in rows:
        lines.append(f"{path}  {case}  {issues}")
    return "\n".join(lines) + ("\n" if lines else "")


def render_cover(
    *,
    issue: int | None = None,
    name: str | None = None,
    files: tuple[FileRec, ...] | None = None,
) -> tuple[int, str]:
    catalog = default_files() if files is None else files
    if issue is not None:
        rows = _case_rows_for_issue(issue, catalog)
        if not rows:
            return 1, f"no coverage for issue {issue}.\n"
        return 0, _format_rows(rows)
    query = (name or "").strip()
    if not query:
        return 1, 'no coverage for "".\n'
    winners = resolve_homes(query)
    home_line = ""
    if len(winners) == 1:
        home = winners[0]
        home_line = f"home  {home.surface}  {home.path}  {home.note}"
    rows = _case_rows_for_name(query, catalog)
    if not rows and not home_line:
        return 1, f'no coverage for "{query}".\n'
    return 0, _format_rows(rows, home_line=home_line)
