#include "core/scale_constants.hh"
// adaptive_jit.cpp - Issue #6027: compiled-unit registry and reverse graph.
#include "compiler/adaptive_jit.hh"

#include "compiler/jit_assumptions.hh"
#include "compiler/lock_order_audit.h"
#include "compiler/type_feedback.h"
#include "core/address_bits.hh"
#include "core/runtime_config.hh"
#include "offload/offload_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <functional>
#include <memory>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#include <vector>
#include <utility>

namespace aura::compiler::adaptive {

const char* state_name(UnitState state) noexcept {
    switch (state) {
        case UnitState::Queued:
            return "Queued";
        case UnitState::Compiling:
            return "Compiling";
        case UnitState::Live:
            return "Live";
        case UnitState::Invalidated:
            return "Invalidated";
        case UnitState::Retired:
            return "Retired";
        case UnitState::Blacklisted:
            return "Blacklisted";
        default:
            return "Unknown";
    }
}

const char* invalidate_reason_name(InvalidateReason reason) noexcept {
    switch (reason) {
        case InvalidateReason::None:
            return "none";
        case InvalidateReason::Rebind:
            return "rebind";
        case InvalidateReason::SetCode:
            return "set-code";
        case InvalidateReason::Rollback:
            return "rollback";
        case InvalidateReason::Shape:
            return "shape";
        case InvalidateReason::Layout:
            return "layout";
        case InvalidateReason::Deopt:
            return "deopt";
        case InvalidateReason::Storm:
            return "storm";
        case InvalidateReason::Evict:
            return "evict";
        case InvalidateReason::Torn:
            return "torn";
        case InvalidateReason::Manual:
            return "manual";
        default:
            return "unknown";
    }
}

namespace {
    using Lock = ::aura::compiler::lock_order::OrderedUniqueLock<std::mutex>;
    using ::aura::compiler::lock_order::Level;
} // namespace

UnitGraph& units() {
    static UnitGraph graph;
    return graph;
}

UnitId UnitGraph::intern(const UnitKey& key) {
    Lock const lock(mu_, Level::DepGraph);
    if (index_.empty()) {
        index_.max_load_factor(2.0f);
        dep_head_.max_load_factor(2.0f);
    }
    if (auto const entry = index_.find(key); entry != index_.end())
        return entry->second;
    const auto unit_id = static_cast<UnitId>(units_.size());
    units_.emplace_back(key);
    index_.emplace(key, unit_id);
    return unit_id;
}

UnitId UnitGraph::find(const UnitKey& key) const {
    Lock const lock(mu_, Level::DepGraph);
    auto const entry = index_.find(key);
    return entry == index_.end() ? kInvalidUnit : entry->second;
}

bool UnitGraph::publish(const PublishSpec& spec) {
    Lock const lock(mu_, Level::DepGraph);
    if (spec.unit_id >= units_.size())
        return false;
    if (publish_hook_)
        publish_hook_();
    bool torn = false;
    for (const auto& dep : spec.deps) {
        if (!dep_is_define(dep.key))
            continue;
        const auto* cell =
            ::aura::core::pointer_from_address_bits<const std::atomic<std::uint64_t>*>(
                dep.key & kDepPayloadMask);
        if (cell == nullptr)
            continue;
        if (cell->load(std::memory_order_acquire) != dep.version) {
            torn = true;
            break;
        }
    }
    Unit& unit = units_[spec.unit_id];
    if (torn) {
        ++publish_failed_;
        ++publish_torn_;
        unit.state.store(static_cast<std::uint8_t>(UnitState::Invalidated),
                         std::memory_order_release);
        unit.last_reason.store(static_cast<std::uint8_t>(InvalidateReason::Torn),
                               std::memory_order_release);
        return false;
    }
    unit.code_ptr.store(spec.code_ptr, std::memory_order_release);
    unit.profile_hash = spec.profile_hash;
    unit.ast_hash = spec.ast_hash;
    unit.code_bytes = spec.code_bytes;
    unit.data_bytes = spec.data_bytes;
    unit.deps_begin = static_cast<std::uint32_t>(edges_.size());
    unit.deps_count = static_cast<std::uint32_t>(std::min<std::size_t>(spec.deps.size(), 0xffffu));
    for (std::size_t index = 0; index < unit.deps_count; ++index) {
        const auto& dep = spec.deps[index];
        const auto head = dep_head_.find(dep.key);
        const auto next = head == dep_head_.end() ? 0xffffffffu : head->second;
        const auto edge_idx = static_cast<std::uint32_t>(edges_.size());
        edges_.push_back(Edge{dep.key, dep.version, spec.unit_id, next});
        dep_head_[dep.key] = edge_idx;
    }
    unit.last_used.store(++next_tick_, std::memory_order_relaxed);
    unit.state.store(static_cast<std::uint8_t>(UnitState::Live), std::memory_order_release);
    unit.last_reason.store(static_cast<std::uint8_t>(InvalidateReason::None),
                           std::memory_order_release);
    ++published_;
    return true;
}

bool UnitGraph::publish_new(const UnitKey& key, PublishSpec spec) {
    spec.unit_id = intern(key);
    return publish(spec);
}

void UnitGraph::set_state(UnitId unit_id, UnitState state) {
    Lock const lock(mu_, Level::DepGraph);
    if (unit_id < units_.size())
        units_[unit_id].state.store(static_cast<std::uint8_t>(state), std::memory_order_release);
}

void UnitGraph::note_heat(UnitId unit_id, std::uint32_t delta) noexcept {
    // Atomic load via mutex-free id indexing is safe for the deque storage.
    // Callers use valid ids from intern().
    Lock const lock(mu_, Level::DepGraph);
    if (unit_id < units_.size())
        units_[unit_id].heat.fetch_add(delta, std::memory_order_relaxed);
}

void UnitGraph::note_compile_attempt(bool success) noexcept {
    Lock const lock(mu_, Level::DepGraph);
    ++compile_attempts_;
    if (!success)
        ++compile_failures_;
}

void UnitGraph::note_dropped_stale() noexcept {
    Lock const lock(mu_, Level::DepGraph);
    ++dropped_stale_;
}

void UnitGraph::retire(UnitId unit_id, InvalidateReason reason) {
    Lock const lock(mu_, Level::DepGraph);
    if (unit_id >= units_.size())
        return;
    Unit& unit = units_[unit_id];
    const auto cur = static_cast<UnitState>(unit.state.load(std::memory_order_acquire));
    if (cur != UnitState::Retired) {
        unit.state.store(static_cast<std::uint8_t>(UnitState::Retired), std::memory_order_release);
        unit.last_reason.store(static_cast<std::uint8_t>(reason), std::memory_order_release);
        unit.invalidations.fetch_add(1, std::memory_order_relaxed);
        ++invalidations_;
    }
}

std::size_t UnitGraph::invalidate_dep(std::uint64_t dep_key, InvalidateReason reason) {
    Lock const lock(mu_, Level::DepGraph);
    std::size_t hit = 0;
    auto const entry = dep_head_.find(dep_key);
    if (entry == dep_head_.end())
        return 0;
    std::uint32_t edge_idx = entry->second;
    while (edge_idx != 0xffffffffu && edge_idx < edges_.size()) {
        const Edge& edge = edges_[edge_idx];
        if (edge.unit < units_.size()) {
            Unit& unit = units_[edge.unit];
            const auto state = static_cast<UnitState>(unit.state.load(std::memory_order_acquire));
            if (state == UnitState::Live || state == UnitState::Queued ||
                state == UnitState::Compiling) {
                unit.state.store(static_cast<std::uint8_t>(UnitState::Invalidated),
                                 std::memory_order_release);
                unit.last_reason.store(static_cast<std::uint8_t>(reason),
                                       std::memory_order_release);
                unit.invalidations.fetch_add(1, std::memory_order_relaxed);
                // Issue #6032: keep half the observed heat so an invalidated
                // hot unit re-promotes quickly without a full cold start.
                const auto old_heat = unit.heat.load(std::memory_order_relaxed);
                unit.heat.store(old_heat / 2, std::memory_order_relaxed);
                trace_event("invalidate", invalidate_reason_name(reason));
                ++hit;
                ++invalidations_;
            }
        }
        edge_idx = edge.next;
    }
    return hit;
}

std::size_t UnitGraph::invalidate_define_cell(const std::atomic<std::uint64_t>* cell,
                                              InvalidateReason reason) {
    if (cell == nullptr)
        return 0;
    return invalidate_dep(dep_define_key(cell), reason);
}

std::size_t UnitGraph::invalidate_define_name(std::string_view name, InvalidateReason reason) {
    if (name.empty())
        return 0;
    auto const* word = ::aura::compiler::jit_assume::DefineVersions::instance().word(name);
    return invalidate_define_cell(&word->v, reason);
}

UnitSnapshot UnitGraph::snapshot(UnitId unit_id) const {
    Lock const lock(mu_, Level::DepGraph);
    UnitSnapshot snap;
    if (unit_id >= units_.size())
        return snap;
    const Unit& unit = units_[unit_id];
    snap.id = unit_id;
    snap.key = unit.key;
    snap.state = static_cast<UnitState>(unit.state.load(std::memory_order_acquire));
    snap.tier = unit.key.tier;
    snap.code_ptr = unit.code_ptr.load(std::memory_order_acquire);
    snap.last_used = unit.last_used.load(std::memory_order_relaxed);
    snap.profile_hash = unit.profile_hash;
    snap.ast_hash = unit.ast_hash;
    snap.code_bytes = unit.code_bytes;
    snap.data_bytes = unit.data_bytes;
    snap.heat = unit.heat.load(std::memory_order_relaxed);
    snap.invalidations = unit.invalidations.load(std::memory_order_relaxed);
    snap.last_reason =
        static_cast<InvalidateReason>(unit.last_reason.load(std::memory_order_acquire));
    snap.deps.reserve(unit.deps_count);
    for (std::uint32_t index = 0; index < unit.deps_count; ++index) {
        const auto idx = unit.deps_begin + index;
        if (idx < edges_.size())
            snap.deps.push_back(DepView{edges_[idx].dep_key, edges_[idx].version});
    }
    return snap;
}

std::vector<UnitSnapshot> UnitGraph::snapshot_all(std::size_t max_units) const {
    Lock const lock(mu_, Level::DepGraph);
    std::vector<UnitSnapshot> out;
    const std::size_t count = std::min(max_units, units_.size());
    out.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const Unit& unit = units_[index];
        UnitSnapshot snap;
        snap.id = static_cast<UnitId>(index);
        snap.key = unit.key;
        snap.state = static_cast<UnitState>(unit.state.load(std::memory_order_acquire));
        snap.tier = unit.key.tier;
        snap.code_ptr = unit.code_ptr.load(std::memory_order_acquire);
        snap.last_used = unit.last_used.load(std::memory_order_relaxed);
        snap.profile_hash = unit.profile_hash;
        snap.ast_hash = unit.ast_hash;
        snap.code_bytes = unit.code_bytes;
        snap.data_bytes = unit.data_bytes;
        snap.heat = unit.heat.load(std::memory_order_relaxed);
        snap.invalidations = unit.invalidations.load(std::memory_order_relaxed);
        snap.last_reason =
            static_cast<InvalidateReason>(unit.last_reason.load(std::memory_order_acquire));
        snap.deps.reserve(unit.deps_count);
        for (std::uint32_t dep_index = 0; dep_index < unit.deps_count; ++dep_index) {
            const auto idx = unit.deps_begin + dep_index;
            if (idx < edges_.size())
                snap.deps.push_back(DepView{edges_[idx].dep_key, edges_[idx].version});
        }
        out.push_back(std::move(snap));
    }
    return out;
}

std::string UnitGraph::render_units(std::size_t max_units) const {
    const auto all = snapshot_all(max_units);
    std::string out;
    out.reserve(all.size() * ::aura::scale::kOneTwentyEight + ::aura::scale::kBits64);
    out += "units=";
    out += std::to_string(units_.size());
    out += " shown=";
    out += std::to_string(all.size());
    out += '\n';
    for (const auto& snapshot : all) {
        out += std::format(
            "unit={} src={} def={} node={} body={} tier={} state={} heat={} code={} bytes={} "
            "deps={} reason={}\n",
            snapshot.id, snapshot.key.source_id, snapshot.key.define_sym, snapshot.key.source_node,
            snapshot.key.body_id, static_cast<unsigned>(snapshot.key.tier),
            state_name(snapshot.state), snapshot.heat, snapshot.code_ptr,
            snapshot.code_bytes + snapshot.data_bytes, snapshot.deps.size(),
            invalidate_reason_name(snapshot.last_reason));
        if (!snapshot.deps.empty()) {
            out += "  deps=";
            for (std::size_t index = 0; index < snapshot.deps.size(); ++index) {
                if (index != 0)
                    out += ',';
                out +=
                    std::format("{:x}:{}", snapshot.deps[index].key, snapshot.deps[index].version);
            }
            out += '\n';
        }
    }
    return out;
}

UnitStats UnitGraph::stats() const {
    Lock const lock(mu_, Level::DepGraph);
    UnitStats out;
    out.units = units_.size();
    for (const auto& unit : units_) {
        const auto state = static_cast<UnitState>(unit.state.load(std::memory_order_relaxed));
        switch (state) {
            case UnitState::Live:
                ++out.live;
                out.code_bytes += unit.code_bytes;
                out.data_bytes += unit.data_bytes;
                break;
            case UnitState::Queued:
                ++out.queued;
                break;
            case UnitState::Compiling:
                ++out.compiling;
                break;
            case UnitState::Invalidated:
                ++out.invalidated;
                break;
            case UnitState::Retired:
                ++out.retired;
                break;
            case UnitState::Blacklisted:
                ++out.blacklisted;
                break;
            default:
                break;
        }
    }
    out.published = published_;
    out.publish_failed = publish_failed_;
    out.publish_torn = publish_torn_;
    out.invalidations = invalidations_;
    out.evictions = evictions_;
    out.dropped_stale = dropped_stale_;
    out.compile_attempts = compile_attempts_;
    out.compile_failures = compile_failures_;
    out.code_budget_bytes = code_budget_bytes_;
    out.graph_memory_bytes = memory_bytes();
    return out;
}

std::size_t UnitGraph::memory_bytes() const noexcept {
    // Account for the graph-owned containers and their element storage.
    // Used by the P3 10k-unit <= 2 MB acceptance test and P11 stats.
    std::size_t bytes = units_.size() * sizeof(Unit);
    bytes += edges_.size() * sizeof(Edge);
    bytes += dep_store_.size() * sizeof(DepSpec);
    bytes += index_.size() * (sizeof(UnitKey) + sizeof(UnitId) + ::aura::scale::kBits16);
    bytes += index_.bucket_count() * sizeof(void*);
    bytes +=
        dep_head_.size() * (sizeof(std::uint64_t) + sizeof(std::uint32_t) + ::aura::scale::kBits16);
    bytes += dep_head_.bucket_count() * sizeof(void*);
    return bytes;
}

bool UnitGraph::code_budget_exceeded() const noexcept {
    Lock const lock(mu_, Level::DepGraph);
    if (code_budget_bytes_ == 0)
        return false;
    std::uint64_t total = 0;
    for (const auto& unit : units_) {
        if (static_cast<UnitState>(unit.state.load(std::memory_order_relaxed)) == UnitState::Live)
            total += static_cast<std::uint64_t>(unit.code_bytes) + unit.data_bytes;
    }
    return total >= code_budget_bytes_;
}

void UnitGraph::set_code_budget_for_test(std::uint64_t bytes) noexcept {
    Lock const lock(mu_, Level::DepGraph);
    code_budget_bytes_ = bytes;
}

void UnitGraph::set_publish_hook_for_test(std::function<void()> hook) {
    Lock const lock(mu_, Level::DepGraph);
    publish_hook_ = std::move(hook);
}

void UnitGraph::clear_for_test() {
    Lock const lock(mu_, Level::DepGraph);
    units_.clear();
    index_.clear();
    edges_.clear();
    dep_head_.clear();
    dep_store_.clear();
    next_tick_ = 0;
    published_ = publish_failed_ = publish_torn_ = invalidations_ = evictions_ = 0;
    dropped_stale_ = compile_attempts_ = compile_failures_ = 0;
    publish_hook_ = nullptr;
}

std::uint64_t define_version_of(const char* name) noexcept {
    if (name == nullptr || *name == '\0')
        return 0;
    auto const* word = ::aura::compiler::jit_assume::DefineVersions::instance().word(name);
    return word->v.load(std::memory_order_acquire);
}

void invalidate_define_name(std::string_view name, InvalidateReason reason) {
    (void)units().invalidate_define_name(name, reason);
    if (!name.empty())
        ::aura::compiler::feedback::reset_name(name);
}

std::size_t invalidate_units_for(const InvalidateChanges& changes, InvalidateReason reason) {
    std::size_t hit = 0;
    for (std::string_view const name : changes.define_names) {
        if (name.empty())
            continue;
        hit += units().invalidate_define_name(name, reason);
        ::aura::compiler::feedback::reset_name(name);
    }
    for (std::uint64_t shape_id : changes.shape_ids)
        hit += units().invalidate_dep(dep_shape_key(shape_id), reason);
    return hit;
}

// ---- P4: offload-backed compile queue -------------------------------------
namespace {

    std::size_t adaptive_compile_threads() noexcept {
        std::size_t hardware = std::thread::hardware_concurrency();
        if (hardware == 0)
            hardware = 2;
        std::size_t threads = std::max<std::size_t>(2, hardware / 4);
        const long pages = ::sysconf(_SC_AVPHYS_PAGES);
        const long page_bytes = ::sysconf(_SC_PAGESIZE);
        if (pages > 0 && page_bytes > 0) {
            const std::uint64_t avail_gib = static_cast<std::uint64_t>(pages) *
                                            static_cast<std::uint64_t>(page_bytes) /
                                            (1024ull * 1024ull * 1024ull);
            // One compile job peaks ~hundreds of MB in LLVM; keep at least 1 GiB
            // of headroom per pool thread.
            const std::size_t mem_threads =
                static_cast<std::size_t>(std::max<std::uint64_t>(2, avail_gib));
            threads = std::min(threads, mem_threads);
        }
        return std::clamp<std::size_t>(threads, 2, 8);
    }

} // namespace

class CompileQueue::Impl final : public offload::CompletionSink {
public:
    Impl() {
        input_ = std::make_shared<offload::SnapshotInput>();
        offload::OffloadPool::Config cfg;
        threads_configured_ = static_cast<std::uint32_t>(adaptive_compile_threads());
        cfg.threads = threads_configured_;
        cfg.queue_cap = ::aura::scale::kFiveTwelve;
        cfg.class_queue_cap = ::aura::scale::kFiveTwelve;
        pool_ = std::make_unique<offload::OffloadPool>(cfg);
    }
    ~Impl() override {
        if (pool_)
            pool_->shutdown();
    }
    void on_complete(std::shared_ptr<offload::Ticket> ticket) noexcept override {
        completed_.fetch_add(1, std::memory_order_relaxed);
        if (ticket && ticket->status.load(std::memory_order_acquire) == offload::Status::Failed)
            failed_.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock const lock(mu_);
            if (in_flight_ > 0)
                --in_flight_;
        }
        cv_.notify_all();
    }

private:
    friend class CompileQueue;
    std::shared_ptr<const offload::SnapshotInput> input_;
    std::unique_ptr<offload::OffloadPool> pool_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::uint64_t in_flight_ = 0;
    std::unordered_set<std::thread::id> seen_threads_;
    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> completed_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> queued_now_{0};
    std::atomic<std::uint64_t> queue_peak_{0};
    std::atomic<std::uint64_t> enqueue_peak_ns_{0};
    std::uint32_t threads_configured_ = 2;
};

CompileQueue::CompileQueue()
    : impl_(std::make_unique<Impl>()) {}
CompileQueue::~CompileQueue() = default;

bool CompileQueue::submit(std::function<void()> task, int priority) noexcept {
    (void)priority;
    if (!task || !impl_)
        return false;
    const auto start_time = std::chrono::steady_clock::now();
    try {
        impl_->submitted_.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock const lock(impl_->mu_);
            ++impl_->in_flight_;
        }
        const auto qnow = impl_->queued_now_.fetch_add(1, std::memory_order_relaxed) + 1;
        auto peak = impl_->queue_peak_.load(std::memory_order_relaxed);
        while (qnow > peak &&
               !impl_->queue_peak_.compare_exchange_weak(peak, qnow, std::memory_order_relaxed)) {
        }
        auto const ticket = std::make_shared<offload::Ticket>();
        auto* self = impl_.get();
        offload::Job job = [self, task = std::move(task)](const offload::SnapshotInput&,
                                                          const std::stop_token& stop) mutable {
            {
                std::scoped_lock const lock(self->mu_);
                self->seen_threads_.insert(std::this_thread::get_id());
            }
            if (stop.stop_requested())
                return offload::Result{};
            task();
            return offload::Result{};
        };
        const auto status = impl_->pool_->try_submit(std::move(job), impl_->input_, ticket,
                                                     impl_.get(), offload::OffloadClass::Compile);
        impl_->queued_now_.fetch_sub(1, std::memory_order_relaxed);
        if (status != offload::SubmitStatus::Accepted) {
            impl_->rejected_.fetch_add(1, std::memory_order_relaxed);
            {
                std::scoped_lock const lock(impl_->mu_);
                if (impl_->in_flight_ > 0)
                    --impl_->in_flight_;
            }
            impl_->cv_.notify_all();
            return false;
        }
        const auto elapsed_ns =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - start_time)
                                           .count());
        auto old = impl_->enqueue_peak_ns_.load(std::memory_order_relaxed);
        while (elapsed_ns > old && !impl_->enqueue_peak_ns_.compare_exchange_weak(
                                       old, elapsed_ns, std::memory_order_relaxed)) {
        }
        return true;
    } catch (...) {
        // [SILENCE-PRIM-#6028] allocation failure while enqueueing a
        // compile task is reported to the caller as rejection (fail-closed).
        impl_->rejected_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

std::size_t CompileQueue::queued() const noexcept {
    return impl_ ? static_cast<std::size_t>(impl_->queued_now_.load(std::memory_order_relaxed)) : 0;
}

void CompileQueue::wait_idle() {
    if (!impl_)
        return;
    std::unique_lock lock(impl_->mu_);
    impl_->cv_.wait(lock, [this] { return impl_->in_flight_ == 0; });
}

CompileQueueStats CompileQueue::stats() const noexcept {
    CompileQueueStats out;
    if (!impl_)
        return out;
    out.submitted = impl_->submitted_.load(std::memory_order_relaxed);
    out.completed = impl_->completed_.load(std::memory_order_relaxed);
    out.failed = impl_->failed_.load(std::memory_order_relaxed);
    out.rejected = impl_->rejected_.load(std::memory_order_relaxed);
    out.max_queue_depth =
        static_cast<std::uint32_t>(impl_->queue_peak_.load(std::memory_order_relaxed));
    out.worker_threads = impl_->threads_configured_;
    out.max_scheduler_enqueue_ns = impl_->enqueue_peak_ns_.load(std::memory_order_relaxed);
    {
        std::scoped_lock const lock(impl_->mu_);
        out.worker_threads_used = static_cast<std::uint32_t>(impl_->seen_threads_.size());
    }
    return out;
}

CompileQueue& compile_queue() {
    static CompileQueue queue;
    return queue;
}

// ---- P8/P9/P10/P11: runtime state shared by tier/JIT paths ---------------
namespace {

    std::atomic<std::uint64_t> g_deopts{0};
    std::atomic<std::uint64_t> g_guard_failures{0};
    std::atomic<std::uint64_t> g_storm_blacklists{0};
    std::atomic<std::uint64_t> g_storm_downgrades{0};
    std::atomic<std::uint64_t> g_code_evictions{0};
    std::atomic<std::uint64_t> g_trace_events{0};
    std::atomic<std::uint64_t> g_disk_hits{0};
    std::atomic<std::uint64_t> g_disk_misses{0};
    std::atomic<std::uint64_t> g_disk_corrupt{0};
    std::atomic<std::uint64_t> g_budget_override{0};

    struct StormState {
        std::deque<std::uint64_t> failures;
        std::deque<std::uint64_t> rebinds;
        std::uint32_t level = 0;
        std::uint64_t until_ms = 0;
    };
    std::mutex g_storm_mu;
    std::unordered_map<UnitKey, StormState, UnitKeyHash> g_storm;

    std::mutex g_trace_mu;
    std::deque<std::string>& trace_ring() {
        static std::deque<std::string> ring;
        return ring;
    }
    constexpr std::size_t kTraceRingCap = 256;

} // namespace

std::uint64_t adaptive_now_ms() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool adaptive_enabled() noexcept {
    static const bool enabled = [] {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_JIT_ADAPTIVE);
        return raw == nullptr || *raw != '0';
    }();
    return enabled;
}

bool trace_enabled() noexcept {
    static const bool enabled = [] {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_JIT_ADAPTIVE_TRACE);
        return raw != nullptr && *raw != '\0' && *raw != '0';
    }();
    return enabled;
}

void trace_event(std::string_view event, std::string_view detail) noexcept {
    g_trace_events.fetch_add(1, std::memory_order_relaxed);
    if (!trace_enabled())
        return;
    try {
        std::string line;
        line.reserve(event.size() + detail.size() + ::aura::scale::kTwentyFour);
        line += "[adaptive] ";
        line.append(event);
        if (!detail.empty()) {
            line += ' ';
            line.append(detail);
        }
        std::scoped_lock const lock(g_trace_mu);
        (void)std::fputs(line.c_str(), stderr);
        (void)std::fputc('\n', stderr);
        auto& ring = trace_ring();
        if (ring.size() >= kTraceRingCap)
            ring.pop_front();
        ring.push_back(std::move(line));
    } catch (...) {
        // [SILENCE-PRIM-#6035] trace is best-effort observability only.
    }
}

std::vector<std::string> trace_recent(std::size_t max_events) noexcept {
    std::scoped_lock const lock(g_trace_mu);
    std::vector<std::string> out;
    const auto& ring = trace_ring();
    const std::size_t count = std::min(max_events, ring.size());
    out.reserve(count);
    const auto begin = ring.size() - count;
    for (std::size_t index = begin; index < ring.size(); ++index)
        out.push_back(ring[index]);
    return out;
}

void trace_reset_for_test() noexcept {
    std::scoped_lock const lock(g_trace_mu);
    trace_ring().clear();
    g_trace_events.store(0, std::memory_order_relaxed);
}

void storm_note_guard_failure(const UnitKey& key, std::uint64_t now_ms) noexcept {
    g_deopts.fetch_add(1, std::memory_order_relaxed);
    g_guard_failures.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock const lock(g_storm_mu);
    auto& state = g_storm[key];
    constexpr std::uint64_t kWindowMs = 5000;
    while (!state.failures.empty() && now_ms > state.failures.front() + kWindowMs)
        state.failures.pop_front();
    state.failures.push_back(now_ms);
    if (state.failures.size() >= 3 && state.failures.size() % 3 == 0) {
        state.level = std::min<std::uint32_t>(state.level + 1, 5);
        trace_event("storm-downgrade", "guard-failure window");
        const std::uint64_t backoff = 1000ull << (state.level - 1);
        if (state.until_ms <= now_ms)
            g_storm_blacklists.fetch_add(1, std::memory_order_relaxed);
        state.until_ms = now_ms + backoff;
        g_storm_downgrades.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_storm.size() > ::aura::scale::kFourK) {
        for (auto it = g_storm.begin(); it != g_storm.end() && g_storm.size() > 2048;)
            it = g_storm.erase(it);
    }
}

void storm_note_rebind(const UnitKey& key, std::uint64_t now_ms) noexcept {
    std::scoped_lock const lock(g_storm_mu);
    auto& state = g_storm[key];
    constexpr std::uint64_t kWindowMs = 5000;
    while (!state.rebinds.empty() && now_ms > state.rebinds.front() + kWindowMs)
        state.rebinds.pop_front();
    state.rebinds.push_back(now_ms);
    if (state.rebinds.size() >= 3) {
        state.until_ms = std::max(state.until_ms, now_ms + ::aura::scale::kTwoThousand);
        g_storm_downgrades.fetch_add(1, std::memory_order_relaxed);
        trace_event("storm-rebind", "rebind churn backoff");
    }
}

void storm_note_compile_ok(const UnitKey& key) noexcept {
    std::scoped_lock const lock(g_storm_mu);
    auto const entry = g_storm.find(key);
    if (entry == g_storm.end())
        return;
    entry->second.failures.clear();
    entry->second.level = 0;
    entry->second.until_ms = 0;
}

StormDecision storm_check(const UnitKey& key, std::uint64_t now_ms) noexcept {
    StormDecision decision;
    std::scoped_lock const lock(g_storm_mu);
    auto const entry = g_storm.find(key);
    if (entry == g_storm.end())
        return decision;
    decision.recent_failures = static_cast<std::uint32_t>(entry->second.failures.size());
    if (entry->second.until_ms > now_ms) {
        decision.allow = false;
        decision.retry_after_ms = entry->second.until_ms - now_ms;
    }
    return decision;
}

void storm_reset_for_test() noexcept {
    std::scoped_lock const lock(g_storm_mu);
    g_storm.clear();
    g_deopts.store(0, std::memory_order_relaxed);
    g_guard_failures.store(0, std::memory_order_relaxed);
    g_storm_blacklists.store(0, std::memory_order_relaxed);
    g_storm_downgrades.store(0, std::memory_order_relaxed);
}

std::uint64_t code_budget_limit() noexcept {
    const auto override = g_budget_override.load(std::memory_order_relaxed);
    if (override != 0)
        return override;
    static const std::uint64_t limit = [] {
        const char* raw_mb = ::aura::config::raw(::aura::config::Key::AURA_JIT_CODE_CACHE_MB);
        if (raw_mb != nullptr && *raw_mb != '\0') {
            char* end = nullptr;
            const long long megabytes = std::strtoll(raw_mb, &end, 10);
            if (end != raw_mb && *end == '\0' && megabytes > 0)
                return static_cast<std::uint64_t>(static_cast<std::uint64_t>(megabytes) * 1024ull *
                                                  1024ull);
        }
        const long pages = ::sysconf(_SC_PHYS_PAGES);
        const long page_bytes = ::sysconf(_SC_PAGESIZE);
        std::uint64_t mem = 4ull * 1024ull * 1024ull * 1024ull;
        if (pages > 0 && page_bytes > 0)
            mem = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page_bytes);
        const std::uint64_t two_pct = mem / ::aura::scale::kFifty;
        const auto max_bytes = static_cast<std::uint64_t>(256ull * 1024ull * 1024ull);
        return std::min<std::uint64_t>(two_pct, max_bytes);
    }();
    return limit;
}

std::uint64_t code_budget_used() noexcept {
    return units().stats().code_bytes;
}

bool code_budget_admit(std::uint64_t bytes) noexcept {
    const auto limit = code_budget_limit();
    if (limit == 0)
        return true;
    const auto used = code_budget_used();
    return used + bytes <= limit;
}

bool code_budget_evict_one(std::uint64_t* freed_bytes) noexcept {
    UnitId evicted = kInvalidUnit;
    const bool success = units().evict_coldest(&evicted);
    if (success) {
        g_code_evictions.fetch_add(1, std::memory_order_relaxed);
        if (freed_bytes != nullptr)
            *freed_bytes = evicted == kInvalidUnit ? 0 : ::aura::scale::kFiveTwelve;
        trace_event("evict", "coldest live unit");
    }
    return success;
}

void set_code_budget_for_test(std::uint64_t bytes) noexcept {
    g_budget_override.store(bytes, std::memory_order_relaxed);
}

void note_disk_hit() noexcept {
    g_disk_hits.fetch_add(1, std::memory_order_relaxed);
}
void note_disk_miss() noexcept {
    g_disk_misses.fetch_add(1, std::memory_order_relaxed);
}
void note_disk_corrupt() noexcept {
    g_disk_corrupt.fetch_add(1, std::memory_order_relaxed);
}

AdaptiveStats adaptive_stats() noexcept {
    AdaptiveStats out;
    const auto unit_stats = units().stats();
    out.units_total = unit_stats.units;
    out.units_live = unit_stats.live;
    out.units_invalidated = unit_stats.invalidated;
    const auto snaps = units().snapshot_all(1'000'000);
    for (const auto& snap : snaps) {
        if (snap.state != UnitState::Live)
            continue;
        if (snap.key.tier >= 2)
            ++out.units_tier2;
        else
            ++out.units_tier1;
    }
    out.compiles = unit_stats.compile_attempts;
    out.compile_failures = unit_stats.compile_failures;
    out.dropped_stale = unit_stats.dropped_stale;
    out.publish_torn = unit_stats.publish_torn;
    out.invalidations = unit_stats.invalidations;
    out.evictions = unit_stats.evictions;
    out.deopts = g_deopts.load(std::memory_order_relaxed);
    out.guard_failures = g_guard_failures.load(std::memory_order_relaxed);
    out.storm_blacklist_events = g_storm_blacklists.load(std::memory_order_relaxed);
    out.storm_downgrades = g_storm_downgrades.load(std::memory_order_relaxed);
    out.code_bytes = unit_stats.code_bytes;
    out.code_budget = code_budget_limit();
    out.code_evictions = g_code_evictions.load(std::memory_order_relaxed);
    const auto queue_stats = compile_queue().stats();
    out.compile_queue_depth = compile_queue().queued();
    out.compile_workers = queue_stats.worker_threads;
    out.compile_workers_used = queue_stats.worker_threads_used;
    out.compile_max_enqueue_ns = queue_stats.max_scheduler_enqueue_ns;
    out.trace_events = g_trace_events.load(std::memory_order_relaxed);
    out.disk_hits = g_disk_hits.load(std::memory_order_relaxed);
    out.disk_misses = g_disk_misses.load(std::memory_order_relaxed);
    out.disk_corrupt = g_disk_corrupt.load(std::memory_order_relaxed);
    return out;
}

bool UnitGraph::evict_coldest(UnitId* evicted) noexcept {
    Lock const lock(mu_, Level::DepGraph);
    UnitId best = kInvalidUnit;
    std::uint64_t best_score = UINT64_MAX;
    for (std::size_t index = 0; index < units_.size(); ++index) {
        Unit const& unit = units_[index];
        if (static_cast<UnitState>(unit.state.load(std::memory_order_acquire)) != UnitState::Live)
            continue;
        const auto heat = unit.heat.load(std::memory_order_relaxed);
        const auto score = heat == 0 ? 0
                                     : static_cast<std::uint64_t>(heat) * ::aura::scale::kOneK /
                                           std::max<std::uint32_t>(unit.code_bytes, 1);
        if (score < best_score) {
            best_score = score;
            best = static_cast<UnitId>(index);
        }
    }
    if (best == kInvalidUnit)
        return false;
    Unit& unit = units_[best];
    unit.state.store(static_cast<std::uint8_t>(UnitState::Retired), std::memory_order_release);
    unit.last_reason.store(static_cast<std::uint8_t>(InvalidateReason::Evict),
                           std::memory_order_release);
    ++evictions_;
    if (evicted != nullptr)
        *evicted = best;
    return true;
}

} // namespace aura::compiler::adaptive
