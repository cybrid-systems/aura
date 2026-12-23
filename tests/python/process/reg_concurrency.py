#!/usr/bin/env python3
"""Issue #5476: lock order and the shared set-code error state.

Two fixes in this batch are structural:

- bind_define_value_in_env_at used to hold cells_storage_mutex across
  env.bind; bind seals a workspace value, whose hash branch takes
  hash_tables_mtx_, while release_unreachable_hash_tables takes the two
  in the opposite order (ABBA).
- the pending set-code/load parse error was two unguarded strings moved
  by eval-current on another fiber.

The source rows pin both shapes; the runtime row runs the #4709 stress
program so the bind/seal path is exercised under four rebind fibers.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROGRAM = r"""(set-code "(define (pol-0 x) (+ x 0))\n(define (pol-1 x) (+ x 1))\n(define (pol-2 x) (+ x 2))\n(define (pol-3 x) (+ x 3))")
(eval-current)
(define stats (make-hash))
(hash-set! stats "join-void" 0)
(define (worker w)
  (let loop ((i 0))
    (if (< i 30)
        (begin
          (hash-set! stats (string-append "join-void") (+ 1 (hash-ref stats "join-void" 0)))
          (mutate :rebind (string-append "pol-" (number->string w)) "(lambda (x) (+ x 1))" "p")
          (eval-current)
          (loop (+ i 1)))
        w)))
(define fs (list (fiber:spawn (lambda () (worker 0)))
                 (fiber:spawn (lambda () (worker 1)))
                 (fiber:spawn (lambda () (worker 2)))
                 (fiber:spawn (lambda () (worker 3)))))
(map fiber:join fs)
(list (map string-length (hash-keys stats)) (hash-ref stats "join-void" -1))
"""


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


class Concurrency5476(unittest.TestCase):
    def test_lock_order_and_set_code_error_state(self) -> None:
        service = read("src/compiler/service.ixx")
        pos = service.find("std::size_t bind_define_value_in_env_at(")
        self.assertGreaterEqual(pos, 0, "bind_define_value_in_env_at present")
        win = service[pos : pos + 2600]
        self.assertIn("if (fresh)", win, "the cell lock is scoped before env.bind")
        self.assertIn("env.bind(name, types::make_cell(ci));", win)
        self.assertNotIn(
            "cells().push_back(value);\n        env.bind(",
            win,
            "env.bind must not run while the cells lock is held (#5476)",
        )

        prim = read("src/compiler/evaluator_primitives_eval.cpp")
        self.assertIn("take_set_code_error", prim)
        self.assertNotIn("last_set_code_error_kind_", prim, "set-code kind must go through the accessor")
        self.assertNotIn("last_set_code_error_msg_", prim, "set-code message must go through the accessor")
        ast = read("src/compiler/evaluator_primitives_ast.cpp")
        self.assertIn("clear_set_code_error", ast)
        self.assertNotIn("last_set_code_error_kind_", ast)

        flat = read("src/compiler/evaluator_eval_flat.cpp")
        self.assertIn("Evaluator::take_set_code_error()", flat)
        self.assertIn("Evaluator::set_set_code_error(", flat)

        tc = read("src/compiler/type_checker.ixx")
        self.assertIn("std::atomic<bool> last_linear_synth_hard_fail_", tc)
        self.assertIn("std::atomic<std::uint64_t> last_uncovered_bidirectional_tag_count_", tc)

        boundary = read("src/compiler/evaluator_mutation_boundary.cpp")
        snap = boundary.find("mark_dirty_upward_call_count()")
        self.assertGreaterEqual(snap, 0)
        # The snapshot must run under the boundary's own workspace lock, not
        # a separate shared pin taken before the unique acquire: that pin
        # made the #4085 peer block before the boundary lock (and before the
        # MutationHold its mailbox/GC checks observe).
        flip = boundary.find("if (soft_only_below)\n            outermost = true;")
        self.assertGreaterEqual(flip, 0)
        lock = boundary.find("lock_.lock();", flip)
        self.assertGreaterEqual(lock, 0)
        self.assertGreater(snap, lock, "the dirty snapshot must follow the boundary lock")
        self.assertNotIn(
            "lock_workspace_shared();",
            boundary[flip:snap],
            "no pre-lock shared pin may precede the dirty snapshot",
        )

        # Issue #6028/#5476: the tier worker now submits jobs to the shared
        # offload pool. There is no shared mutable stats_ member to race:
        # enqueue captures this job's stats pointer and passes it to the pool
        # callback/run_job_ as a parameter. Pin that ownership shape (and the
        # absence of the old shared member) instead of the deleted run_ loop.
        service_ixx = read("src/compiler/service.ixx")
        self.assertNotIn("TierStats4682* stats_ = nullptr;", service_ixx)
        enqueue_pos = service_ixx.find("void enqueue(std::unique_ptr<TierJob4682> job, TierStats4682& stats)")
        self.assertGreaterEqual(enqueue_pos, 0, "TierWorker4682::enqueue present")
        enqueue_win = service_ixx[enqueue_pos : enqueue_pos + 1600]
        self.assertIn("TierStats4682* stats_ptr = &stats;", enqueue_win)
        self.assertIn("run_job_(std::move(job), stats_ptr);", enqueue_win)
        run_job_pos = service_ixx.find("void run_job_(std::shared_ptr<TierJob4682> job, TierStats4682* stats)")
        self.assertGreaterEqual(run_job_pos, 0, "TierWorker4682::run_job_ present")
        self.assertIn("if (stats)", service_ixx[run_job_pos : run_job_pos + 12000])

        heap = read("src/compiler/cell_heap.hh")
        self.assertIn("class CellHeap", heap)
        self.assertIn("std::array<std::atomic<Block*>, kMaxBlocks> blocks_", heap)
        self.assertIn("published_.store(i + 1, std::memory_order_release)", heap)
        ev = read("src/compiler/evaluator.ixx")
        self.assertIn("CellHeap cells_;", ev)
        self.assertIn("const CellHeap& cells() const", ev)

        ast = read("src/core/ast.ixx")
        self.assertIn("core/paged_column.hh", ast)
        self.assertIn("cow::AtomicPagedColumn<std::uint16_t> node_gen_;", ast)
        for col in ("dirty_", "ppa_dirty_", "verify_dirty_", "verification_dirty_", "macro_dirty_"):
            self.assertIn(f"cow::AtomicPagedColumn<std::uint8_t> {col};", ast)
        self.assertIn("cow::AtomicPagedColumn<NodeTag> tag_;", ast)
        for col in ("type_id_", "type_cache_gen_", "type_cache_binding_gen_", "schema_cache_"):
            self.assertIn(f"cow::AtomicPagedColumn<std::uint32_t> {col};", ast)
        paged = read("src/core/paged_column.hh")
        self.assertIn("class AtomicPagedColumn", paged)
        self.assertIn("concept AddressStableColumn", paged)
        self.assertNotIn("std::deque<std::atomic<T>> mirror_;", paged)
        self.assertIn("memory_order_acquire", paged)

        tcstate = read("src/compiler/evaluator_typecheck.cpp")
        self.assertIn("std::scoped_lock state_lock(typecheck_state_mtx_)", tcstate)

        ev = read("src/compiler/evaluator.ixx")
        # The commit pointer/flag are read by noexcept getters on the boundary
        # teardown path, so they are atomics rather than mutex-guarded reads.
        self.assertIn("std::atomic<void*> commit_type_checker_opaque_{nullptr};", ev)
        self.assertIn("std::atomic<bool> commit_cs_live_{false};", ev)
        self.assertIn("std::vector<std::string> keyword_table_snapshot() const", ev)
        self.assertIn("std::vector<std::string> symbol_table_snapshot() const", ev)
        main = read("src/main.cpp")
        self.assertIn("cs.evaluator().keyword_table_snapshot()", main)
        self.assertIn("cs.evaluator().symbol_table_snapshot()", main)

        # TSan then flagged selective_invalidate_bridge_for_impact assigning
        # pending_impact_func_indices_ while install_lowering_compiler_core_hooks
        # read it. The set is now published as an immutable shared_ptr snapshot.
        svc = read("src/compiler/service.ixx")
        self.assertIn(
            "std::shared_ptr<const std::unordered_set<std::size_t>> pending_impact_func_indices_;",
            svc,
        )
        self.assertIn("std::scoped_lock impact_lock(impact_func_mtx_)", svc)
        # An empty set is "no filter": publish nullptr, not an empty snapshot
        # (the lowering hook treats a non-null empty set as "lower nothing").
        self.assertIn(
            "pending_impact_func_indices_ && !pending_impact_func_indices_->empty()",
            svc,
        )
        low = read("src/compiler/lowering.ixx")
        self.assertIn(
            "std::shared_ptr<const std::unordered_set<std::size_t>> impact_func_indices;",
            low,
        )

        mem = read("src/compiler/evaluator_primitives_memory.cpp")
        self.assertIn("heap_sizes_snapshot", mem)
        self.assertIn("sizes.strings", mem)

        ws = read("src/compiler/evaluator_workspace_tree.cpp")
        ck = ws.find("bool Evaluator::save_panic_checkpoint()")
        self.assertGreaterEqual(ck, 0)
        ck_win = ws[ck : ck + 2500]
        lock_at = ck_win.find("std::scoped_lock alloc_lock(alloc_storage_lock_)")
        self.assertIn("env_frames_published_size_.load(std::memory_order_acquire)", ck_win)
        self.assertNotIn("panic_safe_env_frames_size_ = env_frames_.size()", ck_win)
        size_at = ck_win.find("panic_safe_cells_size_ = cells_.size()")
        self.assertGreaterEqual(lock_at, 0)
        self.assertGreater(
            size_at,
            lock_at,
            "panic-checkpoint size snapshots must sit under the alloc lock",
        )

        arena = read("src/core/arena.ixx")
        cpos = arena.find("LiveCompactResult live_compact(LiveCompactMode mode) noexcept {")
        self.assertGreaterEqual(cpos, 0)
        self.assertIn(
            "std::unique_lock<std::shared_mutex> lock(arenas_mtx_)",
            arena[cpos : cpos + 900],
            "group live_compact must exclude stats readers",
        )

        if not AURA_BIN.exists():
            self.skipTest(f"{AURA_BIN} not built")
        env = dict(os.environ)
        env["AURA_TIER_JIT"] = "0"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_SANDBOX"] = "off"
        with tempfile.TemporaryDirectory(prefix="aura-5476-") as td:
            script = Path(td) / "stress.aura"
            script.write_text(PROGRAM)
            for _attempt in range(2):
                proc = subprocess.run(
                    [str(AURA_BIN), str(script)],
                    cwd=td,
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(90),
                    env=env,
                )
                self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
                self.assertNotIn("unbound variable", proc.stderr, proc.stderr[-800:])
                self.assertNotIn("AURA CRASH", proc.stderr, proc.stderr[-800:])
                rows = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip().startswith("((9) ")]
                self.assertTrue(rows, proc.stdout[-800:])
                value = int(rows[-1][5:-1])
                self.assertGreaterEqual(value, 1, rows[-1])
                self.assertLessEqual(value, 120, rows[-1])


if __name__ == "__main__":
    unittest.main()
