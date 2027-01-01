// gc_marker.cpp — Issue #6138: GC marking module partition (+ full collection
// mark/sweep entry points moved out of evaluator_gc.cpp). Hot per-value mark
// helpers stay inline in gc_marker.hh; the full collectors below share one
// mark engine with the incremental slices in evaluator_gc.cpp.
//
// aura.compiler.evaluator module partition.
module;
#include "core/scale_constants.hh"
#include "runtime_shared.h"
#include "hash_meta.h"        // Issue #4612: kTombstoneSlot (deleted hash slot)
#include "channel_id.hh"      // Issue #4854: tagged channel ids
#include <cstdlib>            // Issue #6129: liveness verify fail-closed exit
#include <cstring>            // Issue #4854: queue datum id scan
#include "prim_heap_quota.hh" // Issue #4459: mint_pair / mint_vector grow-path quota
#include <array>
#include <ctime> // Issue #5732/#5754: CPU time for the GC pacer
#include <limits>
#include "observability_metrics.h"
#include "messaging_bridge.h"
#include "serve/gc_coordinator.h"
#include "serve/fiber.h" // Issue #3438: scoped linear drain (g_current_fiber)
#include "core/gc_hooks.h"
#include "core/gc_pause_trace.hh"          // Issue #5713: runtime STW & >1 ms grow pause trace
#include "core/gc_slo_pacer.hh"            // Issue #6091: SLO-driven adaptive GC pacer
#include "core/heap_budget.hh"             // Issue #6091: RSS/heap-budget watermark
#include "core/gc_watchdog.hh"             // Issue #6139: GC progress watchdog
#include "core/request_arena.hh"           // Issue #5714: request-level bump arena
#include "core/startup_arena.hh"           // Issue #6107: startup persistent bump arena
#include "compiler/gc_work_packet.hh"      // Issue #5740: work-packet parallel mark
#include "compiler/gc_heap_registry.hh"    // Issue #6134: HeapKind / GcHeapTraits / Mark
#include "compiler/gc_mark_table.hh"       // Review R1: MarkTable concept / ByteMarkTable
#include "compiler/value_tags.h"           // Issue #4532: is_ffi_closure_id
#include "compiler/worker_tlab_context.hh" // Issue #6112: unified worker TLAB context
#include "compiler/hotness.hh"             // Issue #6025: lazy decay tick
#include "core/provenance_tracker.hh"      // Issue #2026 / #2197: validate_linear_provenance
#include "coercion_provenance_policy.hh"   // Issue #2197: note_provenance_miss force-audit
#include "lock_order_audit.h"              // Issue #2354: Closures rank
#include "fiber_result_roots.hh"           // Issue #4710: fiber:join result roots
#include "fiber_overlay_roots.hh"          // Issue #4849: pending COW overlay roots
#include "metrics_intern_roots.hh"         // #5065: interned engine:metrics key strings
#include "codec_inflight_roots.hh"         // #5294: channel codec values under construction
#include "compiler/gc_roots.hh"            // #6135: RootProvider registry & RAII roots
#include "typed_mutation_audit.h"          // Issue #2984: compact vs proof linear_root_count
module aura.compiler.evaluator;
import std;
import aura.compiler.value;
import aura.core.envframe_lifetime;
import aura.core.lifetime_pin;
extern "C" std::uint32_t aura_pair_roots_overflowed();
extern "C" std::uint64_t aura_pair_roots_total_depth();
extern "C" std::uint32_t aura_pair_gc_armed();
extern "C" std::uint32_t aura_pair_roots_depth();
extern "C" std::uint64_t aura_pair_jit_high_water();
extern "C" int aura_fiber_bodies_running_other() noexcept;
extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" int aura_tw_blocked_wait_collect_active() noexcept;
extern "C" int aura_tw_blocked_wait_keep_pairs_active() noexcept;
extern "C" bool aura_host_gc_begin(void);
extern "C" void aura_host_gc_end(void);
extern "C" void aura_host_gc_for_each_snapshot(void (*cb)(std::int64_t, void*), void* ud);
extern "C" void aura_host_gc_visit_slots(void (*cb)(std::int64_t*, void*), void* ud);
extern "C" std::uint64_t aura_gc_sweep_published_closure_hi() noexcept;
#include "compiler/gc_marker.hh"
namespace aura::compiler {
void FileModeMarkContext::init_fast_ptrs(const std::vector<std::uint8_t>& vec_layout) noexcept {
    seen_pair_v = seen_pair.fast_view(pairs.size());
    seen_string_v = seen_string.fast_view();
    seen_float_v = seen_float.fast_view();
    if (seen_jit_string != nullptr)
        seen_jit_string_v = seen_jit_string->fast_view();
    seen_vec_v = seen_vec.fast_view(vector_heap.size());
    vector_layout_ptr = vec_layout.data();
    vector_layout_n = vec_layout.size();
    jit_base = aura_pair_jit_base();
}
PendingClosurePins::PendingClosurePins(const Evaluator& ev) {
    // Issue #4704: acquire the effective watermark on the sweep thread
    // so a worker's pending-body release happens-before this mark.
    (void)ev.gc_safe_closure_id();
    freeze = ev.gc_freeze_floor();
    std::vector<std::uint64_t> raw;
    aura_collect_pending_body_closures(&ev, raw);
    ids.insert(raw.begin(), raw.end());
}
bool PendingClosurePins::operator()(std::uint64_t id) const {
    return id < freeze || ids.contains(id);
}
std::mutex g_channel_queue_memo_mu;
std::unordered_map<const void*, ChannelQueueMemo> g_channel_queue_memo;
extern "C" void aura_channel_note_queue_mutated(const void* channel) {
    if (!channel)
        return;
    std::scoped_lock lk(g_channel_queue_memo_mu);
    g_channel_queue_memo[channel].mutation_gen += 1;
}
// The channel deleter calls this while holding ch.mtx. Sweep also erases
// before the slot is recycled; this covers close and evaluator teardown,
// where the object dies without that sweep.
extern "C" void aura_channel_queue_memo_erase(const void* channel) {
    if (!channel)
        return;
    std::scoped_lock lk(g_channel_queue_memo_mu);
    g_channel_queue_memo.erase(channel);
}
// Issue #4854: a channel id delivered through a channel is still a
// reference. `kImmediate` carries the raw EvalValue word; a deep-copied
// list/vector/hash datum encodes each immediate as 'I' + u64 raw. A false
// positive here can only over-retain for one collection.
bool note_message_channel_ids(const ChannelMessage& msg, std::unordered_set<std::int64_t>& live,
                              std::vector<std::int64_t>* found) {
    bool changed = false;
    auto note_raw = [&](std::int64_t raw) {
        const EvalValue v{raw};
        if (!is_int(v))
            return;
        const auto id = as_int(v);
        std::size_t slot = 0;
        if (!channel_id::decode(id, slot))
            return;
        // Remember the id even when this collection already had it: the next
        // collection may reach the channel only through this queue.
        if (found)
            found->push_back(id);
        if (live.insert(id).second)
            changed = true;
    };
    if (msg.kind == ChannelMessage::Kind::kImmediate) {
        note_raw(msg.raw);
    } else if (msg.kind != ChannelMessage::Kind::kString) {
        const auto& s = msg.text;
        g_aura_gc_channel_backlog_bytes.fetch_add(s.size(), std::memory_order_relaxed);
        for (std::size_t p = 0; p + 8 < s.size(); ++p) {
            if (s[p] != 'I')
                continue;
            std::int64_t raw = 0;
            std::memcpy(&raw, s.data() + p + 1, sizeof(raw));
            note_raw(raw);
        }
    }
    return changed;
}
// #4473: trim_pair_tail drops the pair freelist, so the next window
// allocates fresh slots up to the trigger. #4525's double then makes
// pairs_.size() track that trigger (a 20000-list loop ended at 13696
// while the same cons loop ended at 1920). mint_pair already reuses a
// pair nursery, so report no burst mints and skip the double. The scaled
// window still sees dead_high_water (#5292). A cell burst keeps its mints.
std::uint64_t mints_for_burst_double(std::uint64_t mints_since_mark, std::size_t dead_pairs,
                                     std::size_t dead_high_water) noexcept {
    if (dead_pairs > 0 && dead_pairs * 2 >= dead_high_water)
        return 0;
    return mints_since_mark;
}
// Issue #5740: parallel WorkPacket pair-chain pre-mark for large heaps.
// Processes pure RefPair items across bounded worker threads using atomic
// seen_pair / seen_string / seen_float flags and feeds non-pair children
// back into `work` so complex objects (vectors, hashes, closures) stay on
// the exact main mark path.
std::uint64_t parallel_mark_pair_packets(std::vector<EvalValue>& work, const PairHeap& pairs,
                                         const CellHeap& cells, const std::vector<EvalVector>& vecs,
                                         GcMarkArray& seen_pair, GcMarkArray& seen_ev_cell,
                                         GcMarkArray& seen_vec, GcMarkArray& seen_string,
                                         GcMarkArray& seen_float, GcMarkArray* seen_jit_string,
                                         std::uint64_t jit_base, std::size_t& out_marked_count,
                                         std::uint64_t deadline_us,
                                         std::atomic<bool>* out_budget_hit) {
    const std::size_t pair_n = std::min(seen_pair.size(), pairs.size());
    const std::size_t cell_n = std::min(seen_ev_cell.size(), cells.size());
    const std::size_t vec_n = std::min(seen_vec.size(), vecs.size());
    const std::size_t str_n = seen_string.size();
    const std::size_t flt_n = seen_float.size();
    auto mark_jit_str = [&](std::size_t idx) {
        if (seen_jit_string != nullptr && idx < seen_jit_string->size()) {
            std::atomic_ref<Mark> bit(seen_jit_string->data()[idx]);
            bit.store(Mark::Old, std::memory_order_relaxed);
        }
    };
    // Issue #6019/#6021: an incremental slice (deadline_us != 0) must
    // stay inside its micro-budget. Spawning helper threads and joining
    // them costs more than the serial mark for a 250us slice, and under
    // HTTP load these per-park slices serialized every request on thread
    // creation. Full collections keep the parallel pre-mark.
    if (deadline_us != 0)
        return 0;
    const unsigned int hw = std::thread::hardware_concurrency();
    const std::size_t num_workers = hw >= 4 ? std::min<std::size_t>(hw / 2, 4) : 1;
    if (num_workers <= 1 || work.size() < 4 || pair_n < ::aura::scale::kSixtyFourK)
        return 0;
    std::vector<std::int64_t> pair_roots;
    pair_roots.reserve(work.size());
    std::vector<EvalValue> non_pairs;
    non_pairs.reserve(work.size());
    auto classify_val = [&](EvalValue val) {
        const std::int64_t raw = val.val;
        if ((raw & 3) == 1) {
            const auto u = static_cast<std::uint64_t>(raw);
            const auto rtype = (u >> 2) & 0xFULL;
            const auto idx = static_cast<std::size_t>(u >> 6);
            if (rtype == aura::compiler::types::RefPair && idx < jit_base && idx < pair_n) {
                pair_roots.push_back(raw);
                return;
            }
        }
        non_pairs.push_back(val);
    };
    std::vector<EvalValue> expanded_cells;
    expanded_cells.reserve(work.size());
    for (const EvalValue val : work) {
        const std::int64_t raw = val.val;
        if ((raw & 3) == 1) {
            const auto u = static_cast<std::uint64_t>(raw);
            const auto rtype = (u >> 2) & 0xFULL;
            const auto idx = static_cast<std::size_t>(u >> 6);
            if (rtype == aura::compiler::types::RefCell && idx < cell_n) {
                if (seen_ev_cell.is_dead(idx)) {
                    seen_ev_cell.mark_old(idx, GcMarkStage::Marking);
                    expanded_cells.push_back(cells[idx]);
                }
                continue;
            }
        }
        expanded_cells.push_back(val);
    }
    for (const EvalValue val : expanded_cells) {
        const std::int64_t raw = val.val;
        if ((raw & 3) == 1) {
            const auto u = static_cast<std::uint64_t>(raw);
            const auto rtype = (u >> 2) & 0xFULL;
            const auto idx = static_cast<std::size_t>(u >> 6);
            if (rtype == aura::compiler::types::RefVector && idx < vec_n &&
                vecs[idx].size() >= ::aura::scale::kBits64) {
                if (seen_vec.is_dead(idx)) {
                    seen_vec.mark_old(idx, GcMarkStage::Marking);
                    for (const EvalValue elem : vecs[idx])
                        classify_val(elem);
                }
                continue;
            }
        }
        classify_val(val);
    }
    if (pair_roots.size() < 2) {
        non_pairs.reserve(non_pairs.size() + pair_roots.size());
        for (const std::int64_t raw : pair_roots)
            non_pairs.push_back(EvalValue(raw));
        work.swap(non_pairs);
        return 0;
    }
    const std::size_t target_per_pkt = std::clamp<std::size_t>(
        pair_roots.size() / (num_workers * 2), 1, gc_packets::WorkPacket::kCapacity);
    gc_packets::WorkPacketQueue queue;
    // Issue #6290: Green Tea style block queueing. A large grey pair batch is
    // sorted by slot and folded into MarkBlock packets (one item per 64-slot
    // block); the worker scans each block in slot order and expands only the
    // grey slots recorded in `grey_pair`. Small batches keep MarkSpan.
    std::vector<std::uint8_t> grey_pair;
    bool use_mark_blocks = false;
    if (gc_packets::prefer_mark_block(pair_roots.size())) {
        std::vector<std::uint64_t> slots;
        slots.reserve(pair_roots.size());
        for (const std::int64_t raw : pair_roots)
            slots.push_back(static_cast<std::uint64_t>(raw) >> 6);
        std::sort(slots.begin(), slots.end());
        grey_pair.assign(pair_n, 0);
        for (const auto slot : slots) {
            if (slot < pair_n)
                grey_pair[slot] = 1;
        }
        const std::size_t blocks_per_pkt = std::max<std::size_t>(
            1, target_per_pkt / (std::size_t{1} << gc_packets::kDefaultBlockShift));
        use_mark_blocks =
            gc_packets::enqueue_mark_blocks_chunked(queue, slots, /*family=*/0, blocks_per_pkt) > 0;
    }
    if (!use_mark_blocks) {
        gc_packets::WorkPacket cur_pkt;
        for (const std::int64_t raw : pair_roots) {
            cur_pkt.push(raw);
            if (cur_pkt.count >= target_per_pkt) {
                queue.push(gc_packets::WorkPacket(cur_pkt));
                cur_pkt.clear();
            }
        }
        if (!cur_pkt.empty())
            queue.push(gc_packets::WorkPacket(cur_pkt));
    }
    if (queue.approx_size() < 2)
        return 0;
    work.swap(non_pairs);
    std::mutex spill_mu;
    std::vector<EvalValue> spilled;
    std::atomic<std::size_t> total_marked{0};
    // Review R1: one bounds-checked view per bitmap instead of raw
    // pointers with a hand-written limit check at every store. A wrong
    // vector/limit pairing is now a contract violation, not corruption.
    const ByteMarkTable seen_pair_t{seen_pair, Mark::Old};
    const ByteMarkTable seen_str_t{seen_string, Mark::Old};
    const ByteMarkTable seen_flt_t{seen_float, Mark::Old};
    const std::uint64_t packets_done = gc_packets::run_parallel_packets(
        queue, num_workers, [&](gc_packets::WorkPacket& pkt, gc_packets::WorkPacketQueue& q) {
            // Review R3: the loop below decodes every item as a pair id.
            // A packet tagged for another kernel would be silently
            // reinterpreted, so the tag is checked at the worker edge.
            contract_assert(pkt.kernel == gc_packets::Kernel::MarkSpan ||
                            pkt.kernel == gc_packets::Kernel::MarkBlock);
            std::vector<EvalValue> local_spill;
            gc_packets::WorkPacket out_pkt;
            std::size_t local_marked = 0;
            // Issue #5739 follow-up: the incremental slice passes its
            // pause deadline; an expired budget stops this packet and
            // hands its unmarked items back through the spill list.
            if (deadline_us != 0 && aura::gc_trace::now_steady_us() >= deadline_us) {
                if (out_budget_hit)
                    out_budget_hit->store(true, std::memory_order_relaxed);
                if (pkt.kernel == gc_packets::Kernel::MarkBlock) {
                    const std::uint64_t block_slots = std::uint64_t{1}
                                                      << gc_packets::kDefaultBlockShift;
                    std::vector<std::int64_t> spill_raw;
                    for (std::uint16_t i = 0; i < pkt.count; ++i) {
                        const std::uint64_t nb =
                            gc_packets::decode_block_index(pkt.items[i]) * block_slots;
                        (void)gc_packets::spill_grey_slots(grey_pair, nb, nb + block_slots,
                                                           spill_raw);
                    }
                    for (const auto raw : spill_raw)
                        local_spill.push_back(EvalValue(raw));
                } else {
                    for (std::uint16_t i = 0; i < pkt.count; ++i)
                        local_spill.push_back(EvalValue(pkt.items[i]));
                }
                const std::scoped_lock lock(spill_mu);
                spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                return;
            }
            auto handle_child = [&](std::int64_t child_raw) {
                if ((child_raw & 1) == 0) {
                    if ((child_raw >> 1) >= aura::compiler::channel_id::kBase)
                        local_spill.push_back(EvalValue(child_raw));
                    return;
                }
                if ((child_raw & 3) == 3) {
                    const auto low8 = child_raw & ::aura::scale::kMaskFF;
                    if (low8 == aura::compiler::types::kStringLow8) {
                        const auto idx =
                            static_cast<std::size_t>(static_cast<std::uint64_t>(child_raw) >> 8);
                        if (idx < str_n)
                            seen_str_t.mark(idx);
                        mark_jit_str(idx);
                        return;
                    }
                    if (low8 == aura::compiler::types::kFloatLow8) {
                        const auto idx =
                            static_cast<std::size_t>(static_cast<std::uint64_t>(child_raw) >> 8);
                        if (idx < flt_n)
                            seen_flt_t.mark(idx);
                        return;
                    }
                    return;
                }
                if ((child_raw & ::aura::scale::kMask3F) ==
                    static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                    const auto cpid =
                        static_cast<std::size_t>(static_cast<std::uint64_t>(child_raw) >> 6);
                    if (cpid < jit_base && cpid < pair_n) {
                        if (!seen_pair_t.is_marked(cpid)) {
                            out_pkt.push(child_raw);
                            if (out_pkt.full()) {
                                q.push(gc_packets::WorkPacket(out_pkt));
                                out_pkt.clear();
                            }
                        }
                        return;
                    }
                }
                local_spill.push_back(EvalValue(child_raw));
            };
            if (pkt.kernel == gc_packets::Kernel::MarkBlock) {
                // Issue #6290: scan each block's slots in address order and
                // expand the grey ones exactly as MarkSpan would.
                const std::uint64_t block_slots = std::uint64_t{1}
                                                  << gc_packets::kDefaultBlockShift;
                bool block_budget_hit = false;
                for (std::uint16_t bi = 0; bi < pkt.count && !block_budget_hit; ++bi) {
                    const std::uint64_t block = gc_packets::decode_block_index(pkt.items[bi]);
                    const std::uint64_t block_begin = block * block_slots;
                    const std::uint64_t block_end =
                        std::min<std::uint64_t>(block_begin + block_slots, pair_n);
                    for (std::uint64_t slot = block_begin; slot < block_end; ++slot) {
                        if (grey_pair[slot] == 0)
                            continue;
                        if (deadline_us != 0 && aura::gc_trace::now_steady_us() >= deadline_us) {
                            if (out_budget_hit)
                                out_budget_hit->store(true, std::memory_order_relaxed);
                            std::vector<std::int64_t> spill_raw;
                            (void)gc_packets::spill_grey_slots(grey_pair, slot, block_end,
                                                               spill_raw);
                            for (std::uint16_t bj = bi + 1; bj < pkt.count; ++bj) {
                                const std::uint64_t nb =
                                    gc_packets::decode_block_index(pkt.items[bj]) * block_slots;
                                (void)gc_packets::spill_grey_slots(grey_pair, nb, nb + block_slots,
                                                                   spill_raw);
                            }
                            for (const auto raw : spill_raw)
                                local_spill.push_back(EvalValue(raw));
                            block_budget_hit = true;
                            break;
                        }
                        std::size_t pid = static_cast<std::size_t>(slot);
                        for (std::size_t step = 0; step < ::aura::scale::kTwoHundredFiftySix;
                             ++step) {
                            if (pid >= pair_n)
                                break;
                            if (!seen_pair_t.test_and_set(pid))
                                break;
                            pairs.set_slot_mark(pid, Mark::Old);
                            ++local_marked;
                            const Pair pair_ref = pairs.load_slot(PairSlotId::from_size(pid));
                            handle_child(pair_ref.car.val);
                            const std::int64_t cdr_raw = pair_ref.cdr.val;
                            if ((cdr_raw & ::aura::scale::kMask3F) ==
                                static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                                const auto next_pid = static_cast<std::size_t>(
                                    static_cast<std::uint64_t>(cdr_raw) >> 6);
                                if (next_pid < jit_base && next_pid < pair_n) {
                                    if (step + 1 < ::aura::scale::kTwoHundredFiftySix) {
                                        pid = next_pid;
                                        continue;
                                    }
                                    out_pkt.push(cdr_raw);
                                    if (out_pkt.full()) {
                                        q.push(gc_packets::WorkPacket(out_pkt));
                                        out_pkt.clear();
                                    }
                                    break;
                                }
                            }
                            handle_child(cdr_raw);
                            break;
                        }
                    }
                }
                if (!out_pkt.empty())
                    q.push(gc_packets::WorkPacket(out_pkt));
                if (!local_spill.empty()) {
                    const std::scoped_lock lock(spill_mu);
                    spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                }
                total_marked.fetch_add(local_marked, std::memory_order_relaxed);
                return;
            }
            for (std::uint16_t idx = 0; idx < pkt.count; ++idx) {
                if ((idx & 31u) == 0 && deadline_us != 0 &&
                    aura::gc_trace::now_steady_us() >= deadline_us) {
                    if (out_budget_hit)
                        out_budget_hit->store(true, std::memory_order_relaxed);
                    if (!out_pkt.empty()) {
                        // WorkPacket is trivially copyable, so std::move
                        // is a no-op the linter rejects; pass a copy.
                        q.push(gc_packets::WorkPacket(out_pkt));
                        out_pkt.clear();
                    }
                    for (std::uint16_t j = idx; j < pkt.count; ++j)
                        local_spill.push_back(EvalValue(pkt.items[j]));
                    const std::scoped_lock lock(spill_mu);
                    spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                    return;
                }
                std::size_t pid =
                    static_cast<std::size_t>(static_cast<std::uint64_t>(pkt.items[idx]) >> 6);
                for (std::size_t step = 0; step < ::aura::scale::kTwoHundredFiftySix; ++step) {
                    if (pid >= pair_n)
                        break;
                    if (!seen_pair_t.test_and_set(pid))
                        break;
                    pairs.set_slot_mark(pid, Mark::Old);
                    ++local_marked;
                    const Pair pair_ref = pairs.load_slot(PairSlotId::from_size(pid));
                    handle_child(pair_ref.car.val);
                    const std::int64_t cdr_raw = pair_ref.cdr.val;
                    if ((cdr_raw & ::aura::scale::kMask3F) ==
                        static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                        const auto next_pid =
                            static_cast<std::size_t>(static_cast<std::uint64_t>(cdr_raw) >> 6);
                        if (next_pid < jit_base && next_pid < pair_n) {
                            if (step + 1 < ::aura::scale::kTwoHundredFiftySix) {
                                pid = next_pid;
                                continue;
                            }
                            out_pkt.push(cdr_raw);
                            if (out_pkt.full()) {
                                q.push(gc_packets::WorkPacket(out_pkt));
                                out_pkt.clear();
                            }
                            break;
                        }
                    }
                    handle_child(cdr_raw);
                    break;
                }
            }
            if (!out_pkt.empty())
                q.push(gc_packets::WorkPacket(out_pkt));
            if (!local_spill.empty()) {
                const std::scoped_lock lock(spill_mu);
                spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
            }
            total_marked.fetch_add(local_marked, std::memory_order_relaxed);
        });
    if (!spilled.empty())
        work.insert(work.end(), spilled.begin(), spilled.end());
    out_marked_count += total_marked.load(std::memory_order_relaxed);
    return packets_done;
}
bool Evaluator::reclaim_file_mode_unreachable(FileModeReclaimView& view) {
    if (post_stw_sweep_pending_.load(std::memory_order_acquire))
        (void)tw_post_stw_sweep_drain(0, /*flush_all=*/true);
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return false;
        end_startup_phase();
    }
    if (startup_phase_touched_.load(std::memory_order_acquire) &&
        !startup_phase_promoted_.load(std::memory_order_acquire))
        promote_startup_phase_();
    // Same destructive-GC predicate as compact_sweep. Do not also skip on
    // mutation_boundary_depth: a boundary held across cs.eval would disable
    // file-mode reclaim for the whole program.
    if (aura::gc_hooks::should_defer_destructive_gc())
        (void)aura::gc_hooks::reconcile_stale_gc_defer_bits();
    if (file_reclaim_active_ || aura::gc_hooks::should_defer_destructive_gc() ||
        has_panic_checkpoint() || codec_inflight_roots::collection_blocked())
        return false;
    inc_gc_abort();
    struct Active {
        bool& flag;
        explicit Active(bool& f)
            : flag(f) {
            flag = true;
        }
        Active(const Active&) = delete;
        Active& operator=(const Active&) = delete;
        Active(Active&&) = delete;
        Active& operator=(Active&&) = delete;
        ~Active() { flag = false; }
    } active(file_reclaim_active_);
    // Issue #5561: quiesce host frames and snapshot their slots before any
    // alloc lock. A nested or foreign pause stands the sweep down and does
    // not clear the outer flag.
    if (!aura_host_gc_begin())
        return false;
    struct HostGcEnd {
        HostGcEnd() = default;
        HostGcEnd(const HostGcEnd&) = delete;
        HostGcEnd& operator=(const HostGcEnd&) = delete;
        HostGcEnd(HostGcEnd&&) = delete;
        HostGcEnd& operator=(HostGcEnd&&) = delete;
        ~HostGcEnd() { aura_host_gc_end(); }
    } host_gc_end;
    (void)host_gc_end;
    const std::uint64_t trace_fm_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_start_ms = aura::gc_trace::now_wall_ms();
    // Issue #4854: snapshot the channel slots the mark may settle. A slot
    // closed and recycled after this point has a different Channel* and is
    // kept; a channel created in a new slot is outside the snapshot bound.
    std::unordered_set<std::int64_t> live_channel_ids;
    std::vector<const void*> channels_at_mark;
    {
        std::scoped_lock lk(channels_mtx_);
        channels_at_mark.reserve(channels_.size());
        for (const auto& c : channels_)
            channels_at_mark.push_back(c.get());
    }
    // Issue #4768: keep every closure minted after the caller's stand-down
    // check (newborn). See aura_gc_sweep_publish_closure_hi.
    const std::uint64_t closure_hi_at_mark = aura_gc_sweep_published_closure_hi() != 0
                                                 ? aura_gc_sweep_published_closure_hi()
                                                 : closure_id_watermark();
    const PendingClosurePins pending_pins(*this);
    if (view.live_ir)
        view.live_ir->clear();
    if (view.live_ir_cells)
        view.live_ir_cells->assign(view.ir_cells.size(), 0);
    std::vector<EvalValue> roots;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        roots.reserve(cells_.size() + ::aura::scale::kFourK);
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            if (!cells_.slot_on_freelist(i))
                roots.push_back(cells_.load_slot(CellSlotId::from_size(i)));
        }
    }
    // Issue #6101: 去重扫描所有活跃 ExportTable，确保视图引用的模块导出值 100% GC 可达。
    std::unordered_set<const ExportTable*> visited_export_tables;
    auto push_export_table = [&](const std::shared_ptr<const ExportTable>& tbl) {
        if (!tbl || tbl->detached.load(std::memory_order_acquire))
            return;
        if (!visited_export_tables.insert(tbl.get()).second)
            return;
        for (const auto& entry : tbl->entries)
            roots.push_back(entry.value);
        for (const auto& tv : tbl->transitive_views) {
            if (tv.table && !tv.table->detached.load(std::memory_order_acquire) &&
                visited_export_tables.insert(tv.table.get()).second) {
                for (const auto& te : tv.table->entries)
                    roots.push_back(te.value);
            }
        }
    };
    auto push_export_views = [&](const std::vector<ExportTableView>& views) {
        for (const auto& v : views)
            push_export_table(v.table);
    };
    auto push_env = [&](const Env& e) {
        // Issue #4717: e may be the shared top env, appended by another body.
        auto bind_guard = e.lock_bindings_shared();
        // Issue #5433: bindings_ and bindings_symid_ mirror each other;
        // mark one array when the lengths agree, both only on a desync.
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                roots.push_back(b.second);
        } else {
            for (const auto& b : named)
                roots.push_back(b.second);
            for (const auto& b : sym)
                roots.push_back(b.second);
        }
        push_export_views(e.export_views());
    };
    for (const auto& [env_ptr, tbl] : module_export_tables_) {
        (void)env_ptr;
        push_export_table(tbl);
    }
    push_env(top_env());
    if (require_inject_env_)
        push_env(*require_inject_env_);
    for (Env* m : modules_) {
        if (m)
            push_env(*m);
    }
    // Issue #5057 AC3: FILE mode marks capture frames exactly like the
    // tree-walker sweep instead of rooting every frame. #4790 item 3 rooted
    // all frames because this path had no EnvId root set, which made a dead
    // capture frame survive until compact/truncate: the arena's budget was
    // cumulative allocation, not live frames. The root set here is:
    //   * frame 0 and the top / module / require-inject parent chains,
    //   * every live tree-walker Env on this thread (tw_frames: current,
    //     tail, pinned) plus its cap-snapshot source frames - the same
    //     hand-off #4481 / #4617 use for VALUES, now carrying EnvIds,
    //   * the env ids of the closures the mark reaches (absorbed below).
    // Foreign fiber bodies stand this sweep down before it starts, so the
    // frame snapshot cannot be raced by another allocator.
    std::size_t n_frames = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        n_frames = env_frames_.size();
    }
    std::vector<std::uint8_t> live_frame(n_frames, 0);
    std::vector<std::uint8_t> frame_scanned(n_frames, 0);
    std::vector<EnvId> pending_frames;
    auto note_frame = [&](EnvId id) {
        if (id != NULL_ENV_ID)
            pending_frames.push_back(id);
    };
    std::unordered_set<const Env*> visited_envs;
    auto note_env_chain = [&](const Env* root) {
        const Env* cur = root;
        int hops = 0;
        while (cur && hops < ::aura::scale::kBits64) {
            if (!visited_envs.insert(cur).second)
                break;
            ++hops;
            // Issue #5784: parameters live on the stack Env (a top-level
            // lambda's capture frame is empty). Noting only parent_id left
            // that string unmarked; the sweep then swapped it to length 0
            // while string-ref was still walking it.
            push_env(*cur);
            note_frame(cur->parent_id());
            if (const auto& snap = cur->cap_snapshot()) {
                int sh = 0;
                for (auto sp = snap; sp && sh < ::aura::scale::kBits32; sp = sp->parent, ++sh) {
                    // A snapshot outlives its source frame: the frame may be
                    // past n_frames, or reused and cleared, while the copy
                    // still holds the string.
                    if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                        for (const auto& b : sp->bindings_symid_)
                            roots.push_back(b.second);
                    } else {
                        for (const auto& b : sp->bindings_)
                            roots.push_back(b.second);
                        for (const auto& b : sp->bindings_symid_)
                            roots.push_back(b.second);
                    }
                    note_frame(sp->source_frame);
                    note_frame(sp->parent_id);
                }
            }
            cur = cur->parent();
        }
    };
    if (n_frames > 0)
        note_frame(static_cast<EnvId>(0));
    note_env_chain(&top_);
    if (require_inject_env_)
        note_env_chain(require_inject_env_);
    for (Env* m : modules_)
        if (m)
            note_env_chain(m);
    for (const Env* e : view.live_envs)
        if (e)
            note_env_chain(e);
    // Issue #4790 / #5784:
    // the capture-snapshot cache is NOT an additional root here.
    // note_env_chain already pushed the bindings of live stack
    // envs and the values of the snapshots those envs hold. Rooting the
    // whole cache resurrected every dead capture frame (#4787). A snapshot
    // is not always an exact copy of a frame this sweep will scan: the
    // source can be a newborn (id >= n_frames) or a reused slot whose
    // bindings were cleared after the copy.
    // Issue #4608: the intern caches hold string indices (symbol
    // names, quote literals, keywords). They are roots: a cached
    // index must never be released under the cache.
    {
        std::scoped_lock lock(alloc_storage_lock_);
        if (!error_values_.empty())
            roots.push_back(error_values_[0]);
        for (const auto& entry : short_str_cache_)
            roots.push_back(entry.second);
        for_each_string_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        for_each_keyword_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        // The float-literal intern holds boxed float-pool indices; root them
        // here too (the file-mode mark releases float slots the same way).
        for_each_float_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        if (last_eval_current_result_)
            roots.push_back(*last_eval_current_result_);
    }
    // Issue #4632: a workspace that is not current keeps its define
    // closures only in the switch snapshot. The shared cells hold the
    // other workspace. Without this root the reclaim erases them and
    // the next switch reinstalls a dead closure id.
    for (const auto& snap : switch_define_snaps_) {
        for (const auto& e : snap.entries)
            roots.push_back(e.value);
    }
    // Issue #5294: read the hash mint serial BEFORE the codec roots are
    // collected. A table minted after this point has no root yet (the codec
    // is still building it), so the release must not judge it.
    std::uint64_t hash_mint_limit = 0;
    // Issue #4710: fiber:join result roots (finished-but-unjoined
    // fibers), the mirror of the tree-walker reclaim's hook. The
    // messaging partition installs the provider once its primitives are
    // registered; a program with no fibers pays one empty vector.
    {
        std::vector<std::int64_t> fiber_results;
        if (fiber_result_roots::collect(fiber_results) > 0) {
            roots.reserve(roots.size() + fiber_results.size());
            for (const auto raw : fiber_results)
                roots.push_back(EvalValue(raw));
        }
        // Issue #4849: uncommitted overlay writes live only in the COW
        // registry until commit. Without this root a pending list is
        // reclaimed and reused while the overlay still owns it, and the
        // commit publishes (()) or another object's data.
        std::vector<std::int64_t> overlay_pending;
        if (fiber_overlay_roots::collect(overlay_pending) > 0) {
            roots.reserve(roots.size() + overlay_pending.size());
            for (const auto raw : overlay_pending)
                roots.push_back(EvalValue(raw));
        }
        std::vector<std::int64_t> metrics_keys;
        if (metrics_intern_roots::collect(metrics_keys) > 0) {
            roots.reserve(roots.size() + metrics_keys.size());
            for (const auto raw : metrics_keys)
                roots.push_back(EvalValue(raw));
        }
    }
    // Issue #5294: collect the codec roots and sample the pair/string heaps
    // under one hold of the codec registry. A decode mints under that same
    // mutex (CreationGuard) before it publishes the slot. Releasing the mutex
    // between the collect and the size read let the inner cons land inside
    // the wipe limit without being a root: the outer list arrived as (1 ())
    // and the key string was swapped to empty (hash-ref missed, hash-length
    // stayed 1). A slot below the sample is already in the roots; a slot
    // minted after the sample is past it and is left alone. The serial limit
    // is read BEFORE the roots: a table minted after it is skipped by the
    // release. free_slot_snapshot locks the alloc mutex itself — do not hold
    // alloc_storage_lock_ across that call.
    std::size_t n_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_strings = 0;
    std::vector<std::uint8_t> free_at_mark;
    // Float-pool mark snapshot: high-water bounds the release to slots that
    // existed at the mark; the free-slot snapshot and mint limit tell the
    // release which slots were already reusable / re-minted / newborn.
    std::size_t n_floats = 0;
    std::vector<std::uint8_t> float_free_at_mark;
    std::uint64_t float_mint_limit = 0;
    std::size_t n_jit_strings = 0;
    std::vector<std::uint8_t> jit_string_free_at_mark;
    std::uint64_t jit_string_mint_limit = 0;
    {
        codec_inflight_roots::RegistryLock codec_registry;
        hash_mint_limit = hash_mint_serial_next_.load(std::memory_order_acquire);
        std::vector<std::int64_t> codec_values;
        if (codec_inflight_roots::collect(codec_values) > 0) {
            roots.reserve(roots.size() + codec_values.size());
            for (const auto raw : codec_values)
                roots.push_back(EvalValue(raw));
        }
        // Issue #4608: the size snapshot bounds the release to the slots that
        // existed when the mark started (a slot minted after is newborn and
        // stays live); the free-slot snapshot tells the release which slots
        // were already reusable (or re-minted since the mark).
        n_strings = string_heap_.size();
        string_mint_limit_at_mark_ = string_heap_.mint_serial_limit();
        free_at_mark = string_heap_.free_slot_snapshot();
        n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        aura_float_pool_free_snapshot(float_free_at_mark);
        float_mint_limit = aura_float_pool_mint_limit();
        n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        aura_jit_string_pool_free_snapshot(jit_string_free_at_mark);
        jit_string_mint_limit = aura_jit_string_pool_mint_limit();
        {
            std::scoped_lock lock(alloc_storage_lock_);
            drain_all_pair_tlabs_locked();
            n_pairs = pairs_.size();
            n_vecs = vector_heap_.size();
        }
    }
    // Issue #5924: sample the free flags with the slot bound; a cause minted
    // after the snapshot is newborn and never freed below.
    std::size_t n_errs_file_mode = 0;
    const auto err_free_at_mark_file_mode = primitive_error_free_snapshot(n_errs_file_mode);
    std::unordered_set<std::uint64_t> seen_ir;
    std::unordered_set<std::uint64_t> live_tw;
    std::vector<EvalValue> work;
    work.reserve(roots.size() + view.extra_roots.size());
    for (const auto& r : roots)
        work.push_back(r);
    for (const auto& r : view.extra_roots)
        work.push_back(r);
    // Issue #4597: snapshot the opaque heap before the walk. Slots minted
    // after this are newborn and must not be finalized. The walk does not mint.
    std::vector<std::uint32_t> opaque_gen;
    std::vector<std::uint8_t> opaque_free_at_mark;
    std::size_t n_opaque_file_mode = 0;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto gens = ffi_runtime_.opaque_generations();
        opaque_gen.assign(gens.begin(), gens.end());
        const auto frees = ffi_runtime_.opaque_free_flags();
        opaque_free_at_mark.assign(frees.begin(), frees.end());
        n_opaque_file_mode = opaque_heap_.size();
    }
    // Issue #4613: the hash-table slot snapshot (the table pointer per
    // slot) taken under the mark's own hash lock. The release compares
    // the slot's table against it, so a table re-minted (or grown)
    // between the mark and the release is left alone.
    // Issue #5057 AC3: fixed point over values, frame bindings and closure
    // env ids - the same loop reclaim_tw_unreachable runs. A frame marked
    // here keeps its bindings; a closure the mark reaches contributes its
    // env_id, whose frame and parent chain become live.
    std::vector<FlatHashTable*> hash_at_mark;
    std::unordered_set<std::uint64_t> expanded;
    std::size_t n_hashes_file_mode = 0;
    {
        std::scoped_lock hash_lock(hash_tables_mtx_);
        n_hashes_file_mode = g_hash_tables.size();
        hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
    }
    // Issue #6134: unified GcMarkRegistry sized via AllHeapKinds.
    GcMarkRegistry marks;
    marks.reset_all_exact(GcHeapBoundsProvider{
        .n_pairs = n_pairs,
        .n_jit_pairs = static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base()),
        .n_vecs = n_vecs,
        .n_cells = cells_.size(),
        .n_errs = n_errs_file_mode,
        .n_strings = n_strings,
        .n_floats = n_floats,
        .n_jit_strings = n_jit_strings,
        .n_hashes = n_hashes_file_mode,
        .n_opaque = n_opaque_file_mode,
    });
    auto& seen_pair = marks.marks<HeapKind::Pair>();
    auto& seen_jit_pair = marks.marks<HeapKind::JitPair>();
    auto& seen_vec = marks.marks<HeapKind::Vector>();
    auto& seen_hash = marks.marks<HeapKind::Hash>();
    auto& seen_ev_cell = marks.marks<HeapKind::Cell>();
    auto& seen_err = marks.marks<HeapKind::Error>();
    auto& seen_string = marks.marks<HeapKind::String>();
    auto& seen_float = marks.marks<HeapKind::Float>();
    auto& seen_jit_string = marks.marks<HeapKind::JitString>();
    auto& seen_opaque = marks.marks<HeapKind::Opaque>();
    auto absorb = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        // Issue #5784: a frame minted after the snapshot is past n_frames.
        // Sweep keeps that range (newborn). Scanning it marks an old string
        // stored only in the new frame; skipping it freed the slot.
        if (live_frame.size() < env_frames_.size()) {
            const std::size_t grown = env_frames_.size();
            live_frame.resize(grown, 0);
            frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= live_frame.size())
                continue;
            if (frame_scanned[id])
                continue;
            frame_scanned[id] = 1;
            live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            // Issue #5433: aligned mirrors need one walk, not two.
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < live_frame.size() &&
                !frame_scanned[parent])
                queue.push_back(parent);
        }
    };
    absorb(pending_frames);
    FileModeMarkContext mark_ctx{work,        seen_pair,     seen_jit_pair,   seen_vec,
                                 seen_hash,   seen_ev_cell,  seen_err,        seen_ir,
                                 live_tw,     view,          pairs_,          vector_heap_,
                                 cells_,      error_values_, seen_opaque,     opaque_gen,
                                 seen_string, seen_float,    live_channel_ids};
    mark_ctx.seen_jit_string = &seen_jit_string;
    mark_ctx.init_fast_ptrs(vector_layout_);
    if (gc_verify_enabled()) {
        mark_ctx.verify_counter = &gc_verify_shared_to_private_;
        mark_ctx.pair_owner = &pairs_;
        mark_ctx.vec_owner = &vector_arena_owner_;
        mark_ctx.cell_owner = &cells_;
        mark_ctx.string_owner = &string_arena_owner_;
    }
    std::vector<std::uint64_t> pending_closures;
    mark_ctx.pending_closures = &pending_closures;
    seed_pinned_closures(closures_shards_, pending_pins, pending_closures);
    // Issue #5518 phase 2: every registered execution context (parked fibers
    // and thread fallbacks) exposes its slot mirrors; fold them into the same
    // mark so a pair only a frame holds survives. Captureless lambda -> the
    // C callback the runtime expects.
    scan_jit_and_raii_roots(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_jit_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
        const std::size_t n_cons = std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
        for (std::size_t ci = 0; ci < n_cons; ++ci) {
            if (!mark_ctx.pairs.slot_on_freelist(ci))
                file_reclaim_mark_child(types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)},
                                        mark_ctx);
        }
    }
    aura_host_gc_for_each_snapshot(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_child(types::EvalValue{raw}, *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    {
        std::size_t traced = 0;
        for (int guard = 0; guard < ::aura::scale::kOneMillion; ++guard) {
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                while (traced < work.size()) {
                    file_reclaim_mark_value(work[traced++], mark_ctx);
                }
            }
            std::vector<EnvId> more;
            // Issue #5535: expand the closures this pass made live. The
            // registry walk that frees the dead set stays in the sweep below.
            expand_pending_closures(closures_shards_, pending_closures, expanded, pending_pins,
                                    live_tw, seen_ir, more,
                                    [](std::uint64_t id) { return closures_shard_index(id); });
            if (more.empty() && pending_closures.empty())
                break;
            const auto work_mark = work.size();
            absorb(more);
            if (work.size() == work_mark && pending_closures.empty())
                break;
        }
    }
    const std::uint64_t trace_fm_mark_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_mark_wall_end_ms = aura::gc_trace::now_wall_ms();
    aura::gc_trace::record_stw_phase("mark", "ir_reclaim", trace_fm_start_us, trace_fm_mark_end_us,
                                     trace_fm_wall_start_ms, trace_fm_mark_wall_end_ms,
                                     static_cast<std::uint64_t>(work.size()), 0);
    // Issue #4891: owner stamps of the closures swept below are dropped when
    // this goes out of scope — after the shard locks (never nested).
    SweptClosureStamps swept_stamps(*this);
    {
        aura::compiler::lock_order::AuditScope lo_closures(
            aura::compiler::lock_order::Level::Closures);
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch();
        for (auto& cl_sh : closures_shards_) {
            for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                const auto id = it->first;
                if (pending_pins(id) || id >= closure_hi_at_mark || live_tw.contains(id) ||
                    seen_ir.contains(id) || it->second.arena_frame_id != 0) {
                    ++it;
                    continue;
                }
                invalidate_closure_lifetime(it->second);
                swept_stamps.note(it->first);
                cl_sh.param_tags.erase(it->first);
                it = cl_sh.map.erase(it);
            }
        }
    }
    // Issue #5057 AC3: reclaim the frames the mark did not reach. Same
    // snapshot rule as the tree-walker sweep: a frame allocated after the
    // mark (>= n_frames) is another fiber's newborn and is kept.
    std::vector<EnvId> dead_snaps;
    {
        std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
        std::unique_lock<std::shared_mutex> wlock(env_frames_mtx_);
        if (env_frame_on_freelist_.size() < env_frames_.size())
            env_frame_on_freelist_.resize(env_frames_.size(), 0);
        std::vector<EnvId> rebuilt;
        rebuilt.reserve(env_frames_.size());
        std::size_t newly = 0;
        for (std::size_t i = 0; i < env_frames_.size(); ++i) {
            const bool live = i < live_frame.size() && live_frame[i] != 0;
            const bool newborn = i >= n_frames;
            if (live || newborn) {
                env_frame_on_freelist_[i] = 0;
                continue;
            }
            if (!env_frame_on_freelist_[i]) {
                EnvFrame& fr = env_frames_[i];
                if (fr.is_tlab_spare()) {
                    fr.set_tlab_spare(false);
                } else {
                    fr.invalidate_lookup_index();
                    fr.bindings_.clear();
                    fr.bindings_symid_.clear();
                    fr.bindings_linear_ownership_state_.clear();
                    fr.pool_ = nullptr;
                    fr.live_safe_top_ = false; // Issue #5059
                    fr.version_ = INVALID_VERSION;
                    ++newly;
                }
            }
            env_frame_on_freelist_[i] = 1;
            const auto id = static_cast<EnvId>(i);
            rebuilt.push_back(id);
            dead_snaps.push_back(id);
        }
        // Issue #5100: a frame already on the freelist is not reclaimed again.
        // Counting the whole dead set on every pass made the counter grow
        // with (sweeps × live slots) during fiber churn.
        env_frame_reclaimed_total_.fetch_add(newly, std::memory_order_relaxed);
        env_frame_reuse_ = std::move(rebuilt);
        env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
    }
    if (!dead_snaps.empty()) {
        for (const EnvId id : dead_snaps) {
            auto& cs = cap_snap_shard(id);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            cs.cap_snap_cache_.erase(id);
        }
        cap_snap_epoch.fetch_add(1, std::memory_order_release);
    }
    // Issue #4608: release the string slots the mark found
    // unreachable. They go on the heap's free list, so the next mint
    // reuses a slot instead of growing the heap — a loop that mints
    // and drops strings keeps a flat heap (and a flat RSS) instead of
    // one slot per minted string.
    const auto live_strings = release_unreachable_string_slots(seen_string, free_at_mark);
    // Issue #4613: release the hash tables the mark found unreachable.
    // The table's block is freed and the slot goes on the hash free
    // list, so the next (hash) mint reuses the slot instead of leaking
    // the block (a 32-slot table is ~560 bytes). A table this
    // evaluator did not mint is left alone.
    std::uint64_t live_hash_bytes = 0;
    const auto live_hash_units =
        release_unreachable_hash_tables(seen_hash, hash_at_mark, hash_mint_limit, &live_hash_bytes);
    // Release the float-pool slots the mark found unreachable. Only slots
    // this Evaluator owns are freed (a second serve session's boxes stay).
    // The dead slots go on the pool free list, so the next aura_alloc_float
    // reuses a slot instead of growing the pool — a general-path float loop
    // keeps a flat pool (and a flat RSS) instead of one slot per op.
    const auto live_floats = aura_float_pool_release_unmarked(
        seen_float, float_free_at_mark,
        AuraPoolSweepWindow{.mint_limit = float_mint_limit, .owner_tenant = capability_tenant_id_});
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto voidv = types::make_void();
        pair_reuse_freelist_.clear();
        const auto pair_n = std::min(n_pairs, pairs_.size());
        // Issue #4474: reachable counts drive the dynamic reclaim triggers.
        std::size_t live_pairs = 0;
        for (std::size_t i = 0; i < pair_n; ++i) {
            if (seen_pair.is_live(i) || pairs_.owner_at(i) != 0) {
                seen_pair.force_old_in_sweep(i, GcMarkStage::Sweeping);
                pairs_.clear_slot_freelist(i);
                ++live_pairs;
                continue;
            }
            if (!pairs_.slot_on_freelist(i)) {
                (void)pairs_.store_slot(PairSlotId::from_size(i), Pair{voidv, voidv});
                if (i < g_pair_slots.size() && g_pair_slots[i]) {
                    static const bool trace_void = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (trace_void)
                        std::fprintf(stderr, "[5518] pairs-void id=%zu\n", i);
                    detach_eval_pair_mirror(i, voidv.val);
                }
            }
            pairs_.set_slot_freelist(i);
            pair_reuse_freelist_.push_back(static_cast<std::uint32_t>(i));
        }
        trim_pair_tail_after_reclaim(seen_pair.span(), n_pairs);
        // Issue #5518 phase 2: reclaim JIT heap pairs. Armed only in root
        // mode, and only when every active native frame is rooted in THIS
        // thread (global count == this thread's root depth); another
        // thread's frame would have roots this mark cannot see. Unmarked
        // ids above the evaluator index space are dead: clear the cell,
        // hand the slot to the thread free list, recycle the id.
        // Issue #5518: global gate now that every context is registered:
        // every live native frame must have pushed its mirror somewhere.
        if (aura_pair_gc_armed() && aura_jit_frames_active() == aura_pair_roots_total_depth()) {
            const std::uint64_t jit_base = aura_pair_jit_base();
            const std::size_t jit_n = std::min<std::size_t>(
                static_cast<std::size_t>(aura_pair_jit_high_water() - jit_base),
                seen_jit_pair.size());
            std::uint64_t highest_live_jit_id = 0;
            std::size_t jit_freed = 0;
            for (std::size_t jx = 0; jx < jit_n; ++jx) {
                const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
                if (seen_jit_pair.is_live(jx)) {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                    continue;
                }
                PairSlot* jit_slot = g_pair_slots[id];
                if (!jit_slot)
                    continue;
                if (g_pair_slots.load_tenant(id) != capability_tenant_id_) {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                    continue;
                }
                if (g_pair_slots.release(id, jit_slot)) {
                    static const bool pair_gc_trace = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (pair_gc_trace)
                        std::fprintf(
                            stderr, "[5518] jit-sweep free id=%zu frames=%llu roots=%llu\n", id,
                            static_cast<unsigned long long>(aura_jit_frames_active()),
                            static_cast<unsigned long long>(aura_pair_roots_total_depth()));
                    aura_pair_slot_free(jit_slot);
                    aura_pair_id_recycle(id);
                    ++jit_freed;
                } else {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                }
            }
            if (jit_freed >= ::aura::scale::kOneK || jit_n >= ::aura::scale::kFourK) {
                aura_pair_scavenge_jit_segments(highest_live_jit_id);
                aura_pair_slot_pool_scavenge();
            }
            (void)aura_jit_string_pool_release_unmarked_range(
                seen_jit_string, jit_string_free_at_mark,
                AuraPoolSweepWindow{
                    .mint_limit = jit_string_mint_limit, .begin_idx = 0, .end_idx = n_jit_strings},
                nullptr);
        }
        if (vector_on_freelist_.size() < n_vecs)
            vector_on_freelist_.resize(n_vecs, 0);
        vector_reuse_freelist_.clear();
        const auto vec_n = std::min(n_vecs, vector_heap_.size());
        std::size_t live_vecs = 0;
        for (std::size_t i = 0; i < vec_n; ++i) {
            if (seen_vec.is_live(i) ||
                (i < vector_arena_owner_.size() && vector_arena_owner_[i] != 0)) {
                vector_on_freelist_[i] = 0;
                ++live_vecs;
                continue;
            }
            if (!vector_on_freelist_[i]) {
                if (vector_slot(VectorSlotId::from_size(i)).capacity() > ::aura::scale::kBits64)
                    vector_slot(VectorSlotId::from_size(i)).clear_and_release();
                else
                    vector_slot(VectorSlotId::from_size(i)).clear();
            }
            vector_on_freelist_[i] = 1;
            vector_reuse_freelist_.push_back(i);
        }
        trim_vector_tail_after_reclaim(seen_vec.span(), n_vecs);
        // Issue #4525: capture the burst rate the mark fired on before
        // the reset — note_live_set uses it to detect allocation bursts.
        const auto mints_at_mark = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
        // Issue #4474: the mark just walked the heap — scale the next
        // reclaim triggers from the reachable set (live/8, clamped).
        // Issue #4608: the live string slots count too — the string
        // heap is part of the walked heap now.
        // Issue #4613: the live hash tables count too - the hash table
        // walk is part of the mark.
        // Issue #5292: free slots are still scanned. A fiber exit mark
        // sees them with a reset mint counter, so count them here.
        // Issue #5924: free unmarked error causes (slot 0 never).
        (void)sweep_primitive_error_store(seen_err, n_errs_file_mode, err_free_at_mark_file_mode);
        std::size_t live_cells_mark = 0;
        for (const Mark m : seen_ev_cell.span())
            live_cells_mark += is_live(m) ? 1 : 0;
        const std::size_t dead_pairs = reclaim_dead_slots(n_pairs, live_pairs);
        const std::size_t dead_high_water =
            dead_pairs + reclaim_dead_slots(n_vecs, live_vecs) +
            reclaim_dead_slots(n_strings, live_strings) +
            reclaim_dead_slots(n_floats, static_cast<std::size_t>(live_floats)) +
            reclaim_dead_slots(seen_ev_cell.size(), live_cells_mark);
        note_live_set_for_reclaim_trigger(
            live_pairs + live_vecs + live_strings + live_hash_units +
                static_cast<std::size_t>(live_floats),
            mints_for_burst_double(mints_at_mark, dead_pairs, dead_high_water), dead_high_water);
        // Keep the closure-churn flag per-cycle for the next window, matching
        // the tree-walker finalize arms.
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
    }
    // Issue #4597: finalize unreachable handles once, after every lock is
    // dropped. file_reclaim_active_ stays set until this function returns,
    // so a finalizer that re-enters Aura does not re-enter reclaim.
    std::vector<std::pair<void*, void*>> native_fins;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        ffi_runtime_.keep_newborn_opaques(seen_opaque.mut_span(), opaque_gen, opaque_free_at_mark);
        ffi_runtime_.mark_live_view_owners(seen_opaque.mut_span());
        native_fins = ffi_runtime_.take_unreachable_handles(opaque_heap_, seen_opaque.span());
        // Issue #5711: dead views (std/bytes slices) give their slot back.
        (void)ffi_runtime_.recycle_unreachable_views(opaque_heap_, seen_opaque.span());
    }
    for (const auto& fp : native_fins)
        FFIRuntime::run_native_finalizer(fp.first, fp.second);
    // Issue #4854: settle channels whose tagged id no live value names.
    (void)sweep_unreachable_channels(channels_, channels_free_, channels_mtx_, channels_at_mark,
                                     std::move(live_channel_ids));
    const std::uint64_t trace_fm_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_end_ms = aura::gc_trace::now_wall_ms();
    aura::gc_trace::record_stw_phase("sweep", "ir_reclaim", trace_fm_mark_end_us, trace_fm_end_us,
                                     trace_fm_mark_wall_end_ms, trace_fm_wall_end_ms);
    aura::gc_trace::record_stw_phase("total", "ir_reclaim", trace_fm_start_us, trace_fm_end_us,
                                     trace_fm_wall_start_ms, trace_fm_wall_end_ms);
    return true;
}
bool Evaluator::reclaim_tw_unreachable(std::span<const Env* const> stack_envs,
                                       std::span<const types::EvalValue> held,
                                       TwSweepDeferred* deferred) {
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return false;
        end_startup_phase();
    }
    if (startup_phase_touched_.load(std::memory_order_acquire) &&
        !startup_phase_promoted_.load(std::memory_order_acquire))
        promote_startup_phase_();
    // Issue #5923: aborting the incremental cycle before the stand-down
    // checks discarded a viable cycle whenever a full reclaim was then
    // refused (defer/codec roots). Abort only after the full cycle commits.
    // Issue #4768: newborn-closure bound published at the caller's stand-down
    // check (see aura_gc_sweep_publish_closure_hi).
    const std::uint64_t closure_hi_at_mark = aura_gc_sweep_published_closure_hi() != 0
                                                 ? aura_gc_sweep_published_closure_hi()
                                                 : closure_id_watermark();
    PendingClosurePins pending_pins(*this);
    // Same destructive-GC predicate as compact_sweep, plus an
    // EnvFrameLifetimeGuard: freelist reuse would alias a held index.
    // A whole-eval mutation boundary is NOT a skip — file mode holds
    // none on this path, and treating one as fatal would disable reclaim.
    if (aura::gc_hooks::should_defer_destructive_gc())
        (void)aura::gc_hooks::reconcile_stale_gc_defer_bits();
    if (file_reclaim_active_ || aura::gc_hooks::should_defer_destructive_gc() ||
        has_panic_checkpoint() || codec_inflight_roots::collection_blocked() ||
        aura::core::envframe_lifetime::should_block_compact_for_guards()) {
        note_deferred_reclaim_window();
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
        reset_file_heap_allocs_since_reclaim();
        // Issue #4474: nothing was learned about the heap — back to the
        // floor so a deferred/guarded window keeps the #4459 cadence.
        tw_closure_allocs_trigger_ = kReclaimTriggerFloor;
        file_heap_allocs_trigger_ = kReclaimTriggerFloor;
        tw_cooldown_alloc_cap_.store(0, std::memory_order_relaxed);
        tw_cooldown_bytes_cap_.store(0, std::memory_order_relaxed);
        return false;
    }
    struct Active {
        bool& flag;
        explicit Active(bool& f)
            : flag(f) {
            flag = true;
        }
        Active(const Active&) = delete;
        Active& operator=(const Active&) = delete;
        Active(Active&&) = delete;
        Active& operator=(Active&&) = delete;
        ~Active() { flag = false; }
    } active(file_reclaim_active_);
    // Issue #5561: same host-frame pause as file reclaim. Nested entry
    // stands down without ending the outer pause.
    if (!aura_host_gc_begin())
        return false;
    struct HostGcEnd {
        HostGcEnd() = default;
        HostGcEnd(const HostGcEnd&) = delete;
        HostGcEnd& operator=(const HostGcEnd&) = delete;
        HostGcEnd(HostGcEnd&&) = delete;
        HostGcEnd& operator=(HostGcEnd&&) = delete;
        ~HostGcEnd() { aura_host_gc_end(); }
    } host_gc_end;
    (void)host_gc_end;
    // Issue #5744: a full STW reclaim rebuilds freelists directly outside
    // IncGcState, so invalidate sticky old marks before collecting.
    inc_gc_abort();
    const std::uint64_t trace_fm_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_start_ms = aura::gc_trace::now_wall_ms();
    // Issue #4854: snapshot the channel slots the mark may settle (see the
    // file-mode reclaim for the snapshot-bound argument; this function runs
    // inside the caller's stop-the-world epoch).
    std::unordered_set<std::int64_t> live_channel_ids;
    std::vector<const void*> channels_at_mark;
    {
        std::scoped_lock lk(channels_mtx_);
        channels_at_mark.reserve(channels_.size());
        for (const auto& c : channels_)
            channels_at_mark.push_back(c.get());
    }
    // Issue #5294: pair, vector and string bounds are sampled with the codec
    // roots below. An earlier snapshot let a parked channel:recv publish an
    // inner cons into the wipe window before the outer cons existed.
    std::size_t n_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_cells = 0;
    std::size_t n_errs = 0;
    std::size_t n_strings = 0;
    std::vector<std::uint8_t> free_at_mark;
    // Float-pool mark snapshot (same contract as the file-mode reclaim).
    std::size_t n_floats = 0;
    std::vector<std::uint8_t> float_free_at_mark;
    std::uint64_t float_mint_limit = 0;
    std::size_t n_jit_strings = 0;
    std::vector<std::uint8_t> jit_string_free_at_mark;
    std::uint64_t jit_string_mint_limit = 0;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        n_cells = cells_.size();
    }
    // Issue #5924: sample the error store bound and its free flags together;
    // causes minted after this are newborn and stay live.
    std::vector<std::uint8_t> err_free_at_mark = primitive_error_free_snapshot(n_errs);
    std::size_t n_frames = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        n_frames = env_frames_.size();
    }
    // Issue #6134: unified GcMarkRegistry sized via AllHeapKinds.
    GcMarkRegistry marks;
    auto& seen_pair = marks.marks<HeapKind::Pair>();
    auto& seen_jit_pair = marks.marks<HeapKind::JitPair>();
    auto& seen_vec = marks.marks<HeapKind::Vector>();
    auto& seen_hash = marks.marks<HeapKind::Hash>();
    auto& seen_ev_cell = marks.marks<HeapKind::Cell>();
    auto& seen_err = marks.marks<HeapKind::Error>();
    auto& seen_string = marks.marks<HeapKind::String>();
    auto& seen_float = marks.marks<HeapKind::Float>();
    auto& seen_jit_string = marks.marks<HeapKind::JitString>();
    auto& seen_opaque = marks.marks<HeapKind::Opaque>();
    std::vector<std::uint8_t> live_frame(n_frames, 0);
    std::vector<std::uint8_t> frame_scanned(n_frames, 0);
    std::unordered_set<std::uint64_t> seen_ir;
    std::unordered_set<std::uint64_t> live_tw;
    std::vector<EvalValue> work;
    work.reserve(held.size() + ::aura::scale::kFourK);
    auto push_env = [&](const Env& e) {
        // Issue #4717: e may be the shared top env, appended by another body.
        auto bind_guard = e.lock_bindings_shared();
        // Issue #5433: mirror arrays; one walk when aligned.
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                work.push_back(b.second);
        } else {
            for (const auto& b : named)
                work.push_back(b.second);
            for (const auto& b : sym)
                work.push_back(b.second);
        }
    };
    std::vector<EnvId> pending;
    auto note_frame = [&](EnvId id) {
        if (id != NULL_ENV_ID)
            pending.push_back(id);
    };
    // Frame 0 is the SoA root walk (parent_id 0 means "live top_").
    // top_'s parent frame stays even when no closure names it (#4448).
    if (n_frames > 0)
        note_frame(static_cast<EnvId>(0));
    note_frame(top_.parent_id());
    std::unordered_set<const Env*> visited_envs;
    visited_envs.reserve(
        std::min<std::size_t>(stack_envs.size() + ::aura::scale::kBits16, ::aura::scale::kFourK));
    for (const Env* root : stack_envs) {
        const Env* cur = root;
        int hops = 0;
        while (cur && hops < ::aura::scale::kBits64) {
            if (!visited_envs.insert(cur).second)
                break;
            ++hops;
            push_env(*cur);
            note_frame(cur->parent_id());
            if (const auto& snap = cur->cap_snapshot()) {
                int sh = 0;
                for (auto sp = snap; sp && sh < ::aura::scale::kBits32; sp = sp->parent, ++sh) {
                    if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    } else {
                        for (const auto& b : sp->bindings_)
                            work.push_back(b.second);
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    }
                    note_frame(sp->source_frame);
                    note_frame(sp->parent_id);
                }
            }
            cur = cur->parent();
        }
    }
    if (visited_envs.insert(&top_env()).second)
        push_env(top_env());
    if (require_inject_env_ && visited_envs.insert(require_inject_env_).second)
        push_env(*require_inject_env_);
    for (Env* m : modules_) {
        if (m && visited_envs.insert(m).second)
            push_env(*m);
    }
    for (const auto& h : held)
        work.push_back(h);
    // Issue #5294: see the file-mode reclaim — the serial limit is read
    // before the codec roots below.
    std::uint64_t hash_mint_limit = 0;
    // Issue #4710: a finished-but-unjoined fiber's result lives ONLY in
    // the messaging partition's fiber:join registry (s_fiber_results),
    // which this walk cannot name. Without it the mark proved the
    // result's (hash) table unreachable, freed it, and the next mint
    // reused the slot before the joiner read it: an empty table (-1) or
    // another fiber's table (alias). The provider appears once the
    // messaging primitives are registered.
    {
        std::vector<std::int64_t> fiber_results;
        if (fiber_result_roots::collect(fiber_results) > 0) {
            work.reserve(work.size() + fiber_results.size());
            for (const auto raw : fiber_results)
                work.push_back(EvalValue(raw));
        }
        // Issue #4849: same root set for the tree-walker reclaim — a
        // pending overlay define / set! value is reachable by the program
        // through fiber:overlay-get and the eventual commit.
        std::vector<std::int64_t> overlay_pending;
        if (fiber_overlay_roots::collect(overlay_pending) > 0) {
            work.reserve(work.size() + overlay_pending.size());
            for (const auto raw : overlay_pending)
                work.push_back(EvalValue(raw));
        }
        std::vector<std::int64_t> metrics_keys;
        if (metrics_intern_roots::collect(metrics_keys) > 0) {
            work.reserve(work.size() + metrics_keys.size());
            for (const auto raw : metrics_keys)
                work.push_back(EvalValue(raw));
        }
    }
    // Issue #5294: same critical section as the file-mode reclaim. The size
    // sample stays WITH the collect: moving it after this lock, or leaving
    // the early snapshot in front of a later collect, is the window that
    // wiped the inner cons.
    {
        codec_inflight_roots::RegistryLock codec_registry;
        hash_mint_limit = hash_mint_serial_next_.load(std::memory_order_acquire);
        std::vector<std::int64_t> codec_values;
        if (codec_inflight_roots::collect(codec_values) > 0) {
            work.reserve(work.size() + codec_values.size());
            for (const auto raw : codec_values)
                work.push_back(EvalValue(raw));
        }
        n_strings = string_heap_.size();
        string_mint_limit_at_mark_ = string_heap_.mint_serial_limit();
        free_at_mark = string_heap_.free_slot_snapshot();
        n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        aura_float_pool_free_snapshot(float_free_at_mark);
        float_mint_limit = aura_float_pool_mint_limit();
        n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        aura_jit_string_pool_free_snapshot(jit_string_free_at_mark);
        jit_string_mint_limit = aura_jit_string_pool_mint_limit();
        {
            std::scoped_lock lock(alloc_storage_lock_);
            drain_all_pair_tlabs_locked();
            n_pairs = pairs_.size();
            n_vecs = vector_heap_.size();
        }
    }
    marks.reset_all_exact(
        GcHeapBoundsProvider{
            .n_pairs = n_pairs,
            .n_jit_pairs =
                static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base()),
            .n_vecs = n_vecs,
            .n_cells = n_cells,
            .n_errs = n_errs,
            .n_strings = n_strings,
            .n_floats = n_floats,
            .n_jit_strings = n_jit_strings,
            .n_hashes = 0,
            .n_opaque = 0,
        },
        /*include_hash=*/false);
    // Issue #4608: the intern caches hold string indices (symbol
    // names, quote literals, keywords). They are roots: a cached
    // index must never be released under the cache.
    {
        std::scoped_lock lock(alloc_storage_lock_);
        if (!error_values_.empty())
            work.push_back(error_values_[0]);
        for (const auto& entry : short_str_cache_)
            work.push_back(entry.second);
        for_each_string_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        for_each_keyword_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        // The float-literal intern holds boxed float-pool indices (per node,
        // bit-exact). Like the string intern, a cached box is a root: it must
        // never be released under the cache, or the next literal eval serves
        // a reused slot holding another value.
        for_each_float_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        if (last_eval_current_result_)
            work.push_back(*last_eval_current_result_);
    }
    // Issue #4787: the capture-snapshot cache is NOT a root set.
    //
    // #4608 made every cached CapSnapshot a root so that a snapshot's
    // bindings (and their string/hash slots) could not be released under
    // the cache. That is unnecessary for the tree walker: a snapshot is an
    // exact copy of its source frame's bindings (cap_snap_for_frame copies
    // bindings_ / bindings_symid_ under the frame's shard lock, and frames
    // are immutable after fill), so every value a live snapshot holds is
    // already marked through the frame it was built from - and that frame
    // is marked because the live Env holding the snapshot is walked below
    // (push_env + note_frame(snapshot->source_frame)).
    //
    // Worse, it made the GC defeat itself: the cache is keyed per capture
    // frame and only evicted on reuse / truncate / compact, so every call
    // that materialises a closure leaves one entry behind. Rooting those
    // bindings resurrected each dead capture frame's cell -> closure ->
    // capture-frame chain, so live_frame marked every frame the sweep was
    // supposed to free (measured: live=3 of 40017 before the cache roots,
    // live=40016 after). EnvFrame slots were then never recycled and the
    // arena filled to kMaxSlots; at that point alloc_env_frame returns
    // NULL_ENV_ID and a closure is built with no capture, so its free
    // variables read unbound far from the cause ("8:32: unbound variable:
    // cap" inside an inner named let, #4787).
    //
    // Entries for frames the sweep does NOT mark live are dropped below
    // with the frame (dead_snaps), which also bounds the cache to the live
    // capture frames instead of growing one entry per call.
    // Issue #4632: inactive workspace define closures live in the
    // switch snapshot, not in the shared cells. Mark them so a
    // reclaim between switches does not erase the closure the next
    // switch will reinstall.
    for (const auto& snap : switch_define_snaps_) {
        for (const auto& e : snap.entries)
            work.push_back(e.value);
    }
    auto absorb = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        // Issue #5784: a frame minted after the snapshot is past n_frames.
        // Sweep keeps that range (newborn). Scanning it marks an old string
        // stored only in the new frame; skipping it freed the slot.
        if (live_frame.size() < env_frames_.size()) {
            const std::size_t grown = env_frames_.size();
            live_frame.resize(grown, 0);
            frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= live_frame.size())
                continue;
            if (frame_scanned[id])
                continue;
            frame_scanned[id] = 1;
            live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            // Issue #5433: aligned mirrors need one walk, not two.
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < live_frame.size() &&
                !frame_scanned[parent])
                queue.push_back(parent);
        }
    };
    absorb(pending);
    // Issue #4597: snapshot before the walk. Newborn slots stay unmarked
    // and are not finalized.
    std::vector<std::uint32_t> opaque_gen;
    std::vector<std::uint8_t> opaque_free_at_mark;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto gens = ffi_runtime_.opaque_generations();
        opaque_gen.assign(gens.begin(), gens.end());
        const auto frees = ffi_runtime_.opaque_free_flags();
        opaque_free_at_mark.assign(frees.begin(), frees.end());
        GcHeapTraits<HeapKind::Opaque>::reset(seen_opaque, opaque_heap_.size());
    }
    FileModeReclaimView view;
    FileModeMarkContext mark_ctx{work,        seen_pair,     seen_jit_pair,   seen_vec,
                                 seen_hash,   seen_ev_cell,  seen_err,        seen_ir,
                                 live_tw,     view,          pairs_,          vector_heap_,
                                 cells_,      error_values_, seen_opaque,     opaque_gen,
                                 seen_string, seen_float,    live_channel_ids};
    mark_ctx.seen_jit_string = &seen_jit_string;
    mark_ctx.init_fast_ptrs(vector_layout_);
    if (gc_verify_enabled()) {
        mark_ctx.verify_counter = &gc_verify_shared_to_private_;
        mark_ctx.pair_owner = &pairs_;
        mark_ctx.vec_owner = &vector_arena_owner_;
        mark_ctx.cell_owner = &cells_;
        mark_ctx.string_owner = &string_arena_owner_;
    }
    std::vector<std::uint64_t> pending_closures;
    mark_ctx.pending_closures = &pending_closures;
    seed_pinned_closures(closures_shards_, pending_pins, pending_closures);
    // Issue #5518 phase 2: every registered execution context (parked fibers
    // and thread fallbacks) exposes its slot mirrors; fold them into the same
    // mark so a pair only a frame holds survives. Captureless lambda -> the
    // C callback the runtime expects.
    scan_jit_and_raii_roots(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_jit_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
        const std::size_t n_cons = std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
        for (std::size_t ci = 0; ci < n_cons; ++ci) {
            if (!mark_ctx.pairs.slot_on_freelist(ci))
                file_reclaim_mark_child(types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)},
                                        mark_ctx);
        }
    }
    aura_host_gc_for_each_snapshot(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_child(types::EvalValue{raw}, *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    std::unordered_set<std::uint64_t> expanded;
    std::size_t marked_count = 0;
    // Issue #4613: the hash-table slot snapshot (the table pointer per
    // slot) taken under the mark's own hash lock. The release compares
    // the slot's table against it, so a table re-minted (or grown)
    // between the mark and the release is left alone.
    std::vector<FlatHashTable*> hash_at_mark;
    bool hash_snapshot_taken = false;
    if (gc_concurrent_mark_enabled() && !gc_verify_enabled() &&
        pairs_.size() >= ::aura::scale::kSixtyFourK) {
        std::size_t parallel_marked = 0;
        const auto pkts = parallel_mark_pair_packets(
            work, pairs_, cells_, vector_heap_, seen_pair, seen_ev_cell, seen_vec, seen_string,
            seen_float, &seen_jit_string, mark_ctx.jit_base, parallel_marked);
        if (pkts > 0) {
            gc_parallel_mark_packets_total_.fetch_add(pkts, std::memory_order_relaxed);
            marked_count += parallel_marked;
        }
    }
    for (int guard = 0; guard < ::aura::scale::kOneMillion; ++guard) {
        {
            std::scoped_lock hash_lock(hash_tables_mtx_);
            GcHeapTraits<HeapKind::Hash>::grow(seen_hash, g_hash_tables.size());
            if (!hash_snapshot_taken) {
                hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
                hash_snapshot_taken = true;
            }
            while (!work.empty()) {
                const EvalValue cur_v = work.back();
                work.pop_back();
                ++marked_count;
                file_reclaim_mark_value(cur_v, mark_ctx);
            }
        }
        std::vector<EnvId> more;
        // Issue #5535: same pending-closure expansion as file-mode reclaim.
        expand_pending_closures(closures_shards_, pending_closures, expanded, pending_pins, live_tw,
                                seen_ir, more,
                                [](std::uint64_t id) { return closures_shard_index(id); });
        if (more.empty() && pending_closures.empty())
            break;
        absorb(more);
        if (work.empty() && pending_closures.empty())
            break;
    }
    const std::uint64_t trace_tw_mark_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_tw_mark_wall_end_ms = aura::gc_trace::now_wall_ms();
    gc_nopointers_vecs_skipped_.fetch_add(mark_ctx.nopointers_vecs_skipped,
                                          std::memory_order_relaxed);
    gc_nopointers_hashes_skipped_.fetch_add(mark_ctx.nopointers_hashes_skipped,
                                            std::memory_order_relaxed);
    gc_immkey_hashes_scanned_.fetch_add(mark_ctx.immkey_hashes_scanned, std::memory_order_relaxed);
    gc_pair_chain_fast_marked_.fetch_add(mark_ctx.pair_chain_fast_marked,
                                         std::memory_order_relaxed);
    aura::gc_trace::record_stw_phase(
        "mark", "tw_reclaim", trace_fm_start_us, trace_tw_mark_end_us, trace_fm_wall_start_ms,
        trace_tw_mark_wall_end_ms,
        static_cast<std::uint64_t>(marked_count + mark_ctx.pair_chain_fast_marked), 0);
    if (deferred != nullptr) {
        // Issue #5761: the caller sweeps the closure registry after the
        // parked threads run again (tw_closure_sweep_lock / _run). The
        // verdict below is the whole input of that sweep.
        auto& job = deferred->closure_sweep;
        job.hi = closure_hi_at_mark;
        job.pin_freeze = pending_pins.freeze;
        job.pinned = std::move(pending_pins.ids);
        job.live_tw = std::move(live_tw);
        job.seen_ir = std::move(seen_ir);
        job.armed = true;
    } else {
        // Issue #4891: owner stamps of the closures swept below are dropped
        // when this goes out of scope — after the shard locks (never nested).
        SweptClosureStamps swept_stamps(*this);
        {
            aura::compiler::lock_order::AuditScope lo_closures(
                aura::compiler::lock_order::Level::Closures);
            std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
            for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
                cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
            bump_closures_apply_epoch();
            drop_apply_closure_tls();
            for (auto& cl_sh : closures_shards_) {
                for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                    const auto id = it->first;
                    if (pending_pins(id) || id >= closure_hi_at_mark || live_tw.contains(id) ||
                        seen_ir.contains(id) || it->second.arena_frame_id != 0) {
                        ++it;
                        continue;
                    }
                    invalidate_closure_lifetime(it->second);
                    swept_stamps.note(it->first);
                    cl_sh.param_tags.erase(it->first);
                    it = cl_sh.map.erase(it);
                }
            }
        }
        // Issue #5662 P1-3: drop owner stamps whose closure left the map
        // through a path that did not carry the SweptClosureStamps batch.
        if (should_prune_closure_stamps_gc())
            (void)prune_closure_tenant_stamps();
    }
    std::vector<EnvId> dead_snaps;
    {
        std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
        std::unique_lock<std::shared_mutex> wlock(env_frames_mtx_);
        if (env_frame_on_freelist_.size() < env_frames_.size())
            env_frame_on_freelist_.resize(env_frames_.size(), 0);
        std::vector<EnvId> rebuilt;
        rebuilt.reserve(env_frames_.size());
        std::size_t newly = 0;
        for (std::size_t i = 0; i < env_frames_.size(); ++i) {
            const bool live = i < live_frame.size() && live_frame[i] != 0;
            // Allocated after the snapshot: another fiber's frame. Keep it.
            const bool newborn = i >= n_frames;
            if (live || newborn) {
                env_frame_on_freelist_[i] = 0;
                continue;
            }
            bool withheld_for_deferred_clear = false;
            if (!env_frame_on_freelist_[i]) {
                if (env_frames_[i].is_tlab_spare()) {
                    env_frames_[i].set_tlab_spare(false);
                } else {
                    if (deferred != nullptr) {
                        // Issue #6087 (G3): keep off env_frame_reuse_ until
                        // tw_frame_sweep_run clears it in bounded batches.
                        deferred->frame_sweep.dead.push_back(static_cast<EnvId>(i));
                        withheld_for_deferred_clear = true;
                    } else {
                        EnvFrame& fr = env_frames_[i];
                        fr.invalidate_lookup_index();
                        fr.bindings_.clear();
                        fr.bindings_symid_.clear();
                        fr.bindings_linear_ownership_state_.clear();
                        fr.pool_ = nullptr;
                        fr.live_safe_top_ = false; // Issue #5059
                        fr.version_ = INVALID_VERSION;
                    }
                    ++newly;
                }
            }
            env_frame_on_freelist_[i] = 1;
            const auto id = static_cast<EnvId>(i);
            if (!withheld_for_deferred_clear)
                rebuilt.push_back(id);
            dead_snaps.push_back(id);
        }
        // Issue #5057 AC4 / #5100: count frames newly handed back, not the
        // frames that were already on the freelist.
        env_frame_reclaimed_total_.fetch_add(newly, std::memory_order_relaxed);
        env_frame_reuse_ = std::move(rebuilt);
        env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
        if (deferred != nullptr)
            deferred->frame_sweep.armed = !deferred->frame_sweep.dead.empty();
    }
    if (deferred != nullptr) {
        // Issue #5761: unlinked after the release (tw_cap_snap_sweep_run).
        deferred->snap_ids = std::move(dead_snaps);
        dead_snaps.clear();
    }
    if (!dead_snaps.empty()) {
        bool erased = false;
        for (const EnvId id : dead_snaps) {
            auto& cs = cap_snap_shard(id);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            if (deferred == nullptr) {
                erased = cs.cap_snap_cache_.erase(id) > 0 || erased;
                continue;
            }
            // Issue #5761: unlink now, free after the epoch.
            if (auto node = cs.cap_snap_cache_.extract(id); !node.empty()) {
                deferred->snaps.push_back(std::move(node));
                erased = true;
            }
        }
        if (erased)
            cap_snap_epoch.fetch_add(1, std::memory_order_release);
    }
    // Issue #4608: release the string slots the mark found
    // unreachable. They go on the heap's free list, so the next mint
    // reuses a slot instead of growing the heap — a loop that mints
    // and drops strings keeps a flat heap (and a flat RSS) instead of
    // one slot per minted string.
    const auto live_strings = release_unreachable_string_slots(seen_string, free_at_mark);
    // Issue #4613: release the hash tables the mark found unreachable.
    // The table's block is freed and the slot goes on the hash free
    // list, so the next (hash) mint reuses the slot instead of leaking
    // the block (a 32-slot table is ~560 bytes). A table this
    // evaluator did not mint is left alone.
    std::uint64_t live_hash_bytes = 0;
    const auto live_hash_units =
        release_unreachable_hash_tables(seen_hash, hash_at_mark, hash_mint_limit, &live_hash_bytes);
    // Release the float-pool slots the mark found unreachable (this owner
    // only). The dead slots go on the pool free list for aura_alloc_float to
    // reuse, so a general-path float loop keeps a flat pool instead of one
    // slot per op — the float-pool face of the string slot reclaim above.
    const auto live_floats = aura_float_pool_release_unmarked(
        seen_float, float_free_at_mark,
        AuraPoolSweepWindow{.mint_limit = float_mint_limit, .owner_tenant = capability_tenant_id_});
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto voidv = types::make_void();
        cell_reuse_eval_.clear();
        cell_reuse_eval_.reserve(std::min<std::size_t>(n_cells, 1uz << ::aura::scale::kTwenty));
        const auto cell_n = std::min(n_cells, cells_.size());
        cell_tlab_epoch_.fetch_add(1, std::memory_order_release);
        // Issue #4474: reachable counts drive the dynamic reclaim triggers.
        std::size_t live_cells = 0;
        std::size_t live_pairs = 0;
        std::size_t live_vecs = 0;
        live_cells = cells_.reclaim_unmarked_cells(
            seen_ev_cell.data(), cell_n, cell_reuse_eval_, [&](std::size_t i) {
                // Issue #5909: a pinned slot is never put on the freelist.
                return gc_pin_registry_->pinned.get(i) || cells_.slot_pinned(i);
            });
        cells_.reclaim_empty_blocks();
        tw_cell_freelist_at_sweep_.store(cell_reuse_eval_.size(), std::memory_order_relaxed);
        // A plain parent waiting in fiber:join takes a blocked-wait
        // collection while the body keeps allocating (#5761). Keep pair
        // slots in place for that mid-body sweep so the running body's pair
        // high-water survives until its exit mark (#4758/#5292); other
        // object classes still reclaim.
        const bool defer_pair_sweep = aura_tw_blocked_wait_collect_active() != 0 &&
                                      aura_tw_blocked_wait_keep_pairs_active() != 0;
        const auto pair_n = std::min(n_pairs, pairs_.size());
        if (defer_pair_sweep) {
            note_inc_gc_pair_sweep_deferred();
            live_pairs = pair_n;
            for (std::size_t i = 0; i < pair_n; ++i) {
                if (seen_pair.is_live(i) || pairs_.owner_at(i) != 0) {
                    seen_pair.force_old_in_sweep(i, GcMarkStage::Sweeping);
                    pairs_.clear_slot_freelist(i);
                }
            }
        } else {
            pair_reuse_freelist_.clear();
            pair_reuse_freelist_.reserve(
                std::min<std::size_t>(pair_n, 1uz << ::aura::scale::kTwenty));
            std::size_t trim_keep = std::size_t{0};
            live_pairs = pairs_.reclaim_unmarked_pairs(
                seen_pair.data(), pair_n, pair_reuse_freelist_,
                [&](std::size_t i) {
                    static const bool trace_void = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (i < g_pair_slots.size() && g_pair_slots[i]) {
                        if (trace_void)
                            std::fprintf(stderr, "[5518] pairs-void id=%zu\n", i);
                        detach_eval_pair_mirror(i, voidv.val);
                    }
                },
                &trim_keep);
            trim_pair_tail_after_reclaim(seen_pair.span(), n_pairs, trim_keep);
        }
        pairs_.refresh_live_counts();
        pairs_.reclaim_empty_blocks();
        // Issue #5518 phase 2: reclaim JIT heap pairs. Armed only in root
        // mode, and only when every active native frame is rooted in THIS
        // thread (global count == this thread's root depth); another
        // thread's frame would have roots this mark cannot see. Unmarked
        // ids above the evaluator index space are dead: clear the cell,
        // hand the slot to the thread free list, recycle the id.
        // Issue #5518: global gate now that every context is registered:
        // every live native frame must have pushed its mirror somewhere.
        if (aura_pair_gc_armed() && aura_jit_frames_active() == aura_pair_roots_total_depth()) {
            const std::uint64_t jit_base = aura_pair_jit_base();
            const std::size_t jit_n = std::min<std::size_t>(
                static_cast<std::size_t>(aura_pair_jit_high_water() - jit_base),
                seen_jit_pair.size());
            std::uint64_t highest_live_jit_id = 0;
            std::size_t jit_freed = 0;
            for (std::size_t jx = 0; jx < jit_n; ++jx) {
                const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
                if (seen_jit_pair.is_live(jx)) {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                    continue;
                }
                PairSlot* jit_slot = g_pair_slots[id];
                if (!jit_slot)
                    continue;
                if (g_pair_slots.load_tenant(id) != capability_tenant_id_) {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                    continue;
                }
                if (g_pair_slots.release(id, jit_slot)) {
                    static const bool pair_gc_trace = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (pair_gc_trace)
                        std::fprintf(
                            stderr, "[5518] jit-sweep free id=%zu frames=%llu roots=%llu\n", id,
                            static_cast<unsigned long long>(aura_jit_frames_active()),
                            static_cast<unsigned long long>(aura_pair_roots_total_depth()));
                    aura_pair_slot_free(jit_slot);
                    aura_pair_id_recycle(id);
                    ++jit_freed;
                } else {
                    highest_live_jit_id = static_cast<std::uint64_t>(id) + 1;
                }
            }
            if (jit_freed >= ::aura::scale::kOneK || jit_n >= ::aura::scale::kFourK) {
                aura_pair_scavenge_jit_segments(highest_live_jit_id);
                if (deferred != nullptr)
                    deferred->scavenge_jit_slot_pool = true;
                else
                    aura_pair_slot_pool_scavenge();
            }
            (void)aura_jit_string_pool_release_unmarked_range(
                seen_jit_string, jit_string_free_at_mark,
                AuraPoolSweepWindow{
                    .mint_limit = jit_string_mint_limit, .begin_idx = 0, .end_idx = n_jit_strings},
                nullptr);
        }
        if (vector_on_freelist_.size() < n_vecs)
            vector_on_freelist_.resize(n_vecs, 0);
        vector_reuse_freelist_.clear();
        const auto vec_n = std::min(n_vecs, vector_heap_.size());
        std::uint64_t live_vec_bytes = 0;
        for (std::size_t i = 0; i < vec_n; ++i) {
            if (seen_vec.is_live(i) ||
                (i < vector_arena_owner_.size() && vector_arena_owner_[i] != 0)) {
                vector_on_freelist_[i] = 0;
                ++live_vecs;
                live_vec_bytes +=
                    sizeof(std::vector<EvalValue>) +
                    vector_slot(VectorSlotId::from_size(i)).size() * sizeof(EvalValue);
                continue;
            }
            if (!vector_on_freelist_[i]) {
                if (vector_slot(VectorSlotId::from_size(i)).capacity() > ::aura::scale::kBits64)
                    vector_slot(VectorSlotId::from_size(i)).clear_and_release();
                else
                    vector_slot(VectorSlotId::from_size(i)).clear();
            }
            vector_on_freelist_[i] = 1;
            vector_reuse_freelist_.push_back(i);
        }
        trim_vector_tail_after_reclaim(seen_vec.span(), n_vecs);
        // Issue #4525: capture the burst rate the mark fired on before
        // the reset — note_live_set uses it to detect allocation bursts.
        const auto mints_at_mark = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
        file_heap_bytes_since_reclaim_.store(0, std::memory_order_relaxed);
        // Issue #5924: full mark -> every reachable error was visited.
        (void)sweep_primitive_error_store(seen_err, n_errs, err_free_at_mark);
        const std::size_t dead_pairs = reclaim_dead_slots(n_pairs, live_pairs);
        const std::size_t dead_high_water =
            dead_pairs + reclaim_dead_slots(n_vecs, live_vecs) +
            reclaim_dead_slots(n_strings, live_strings) + reclaim_dead_slots(n_cells, live_cells) +
            reclaim_dead_slots(n_floats, static_cast<std::size_t>(live_floats));
        const std::size_t live_mark = live_pairs + live_vecs + live_cells + live_strings +
                                      live_hash_units + static_cast<std::size_t>(live_floats);
        tw_last_live_.store(live_mark, std::memory_order_relaxed);
        tw_last_freed_.store(dead_high_water, std::memory_order_relaxed);
        note_live_set_for_reclaim_trigger(
            live_mark, mints_for_burst_double(mints_at_mark, dead_pairs, dead_high_water),
            dead_high_water);
        const std::uint64_t live_bytes =
            static_cast<std::uint64_t>(live_pairs) * sizeof(Pair) +
            static_cast<std::uint64_t>(live_strings) * sizeof(std::string) + live_vec_bytes +
            static_cast<std::uint64_t>(live_cells) * sizeof(EvalValue) + live_hash_bytes;
        const std::uint64_t next_bytes_trigger =
            std::max<std::uint64_t>(kReclaimBytesFloor, live_bytes / 4);
        file_heap_bytes_trigger_.store(next_bytes_trigger, std::memory_order_relaxed);
    }
    tw_closure_allocs_.store(0, std::memory_order_relaxed);
    // Issue #4525: benchmark observability — a full whole-heap mark ran.
    ++file_heap_reclaim_runs_;
    // Issue #4597: same finalizer pass as file-mode reclaim. The suite's
    // tree walker hits this function, not reclaim_file_mode_unreachable.
    std::vector<std::pair<void*, void*>> native_fins;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        ffi_runtime_.keep_newborn_opaques(seen_opaque.mut_span(), opaque_gen, opaque_free_at_mark);
        ffi_runtime_.mark_live_view_owners(seen_opaque.mut_span());
        native_fins = ffi_runtime_.take_unreachable_handles(opaque_heap_, seen_opaque.span());
        // Issue #5711: dead views (std/bytes slices) give their slot back.
        (void)ffi_runtime_.recycle_unreachable_views(opaque_heap_, seen_opaque.span());
    }
    for (const auto& fp : native_fins)
        FFIRuntime::run_native_finalizer(fp.first, fp.second);
    // Issue #4854: settle channels whose tagged id no live value names.
    (void)sweep_unreachable_channels(channels_, channels_free_, channels_mtx_, channels_at_mark,
                                     std::move(live_channel_ids));
    // Issue #5738: trim dead trailing string blocks, shrink oversized
    // incremental scratch buffers if a sync (gc-heap) reclaimed a spike,
    // run bounded sparse-region evacuation if fragmentation > 25%, and
    // scavenge empty regions to OS.
    (void)string_heap_.trim_dead_tail_blocks(n_strings, &string_slot_tenants_);
    trim_inc_gc_scratch_after_full_reclaim();
    {
        const auto rsnap = aura::region_heap::global_heap().snapshot();
        if (rsnap.fragmentation_pct > ::aura::scale::kTwentyFive && rsnap.occ_hist[0] > 0) {
            std::scoped_lock hlock(hash_tables_mtx_);
            (void)aura_gc_evacuate_sparse_hash_tables(::aura::scale::kOneK);
        }
        (void)aura::region_heap::global_heap().scavenge_free_regions(/*force_all=*/false);
    }
    aura::gc_trace::record_stw_phase("sweep", "tw_reclaim", trace_tw_mark_end_us,
                                     aura::gc_trace::now_steady_us(), trace_tw_mark_wall_end_ms,
                                     aura::gc_trace::now_wall_ms());
    return true;
}
} // namespace aura::compiler
