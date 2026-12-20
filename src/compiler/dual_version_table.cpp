// dual_version_table.cpp - Issue #6105 (I7): BEAM-style Current/Old
// dual-version atomic function table implementation.
#include "compiler/dual_version_table.hh"

#include "compiler/adaptive_jit.hh"
#include "offload/offload_pool.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace aura::compiler::rebind_rt {

namespace {

    constexpr std::uint32_t kBgPoolMaxThreads = 2;
    constexpr std::uint32_t kBgPoolQueueCap = 128;
    constexpr std::uint32_t kBgDrainSpinSleepUs = 200;

    struct RespecJobPayload final : aura::offload::SnapshotInput {
        std::string name;
        std::uint64_t version = 0;
        std::uint64_t interface_hash = 0;
        bool interface_changed = false;
        std::vector<std::string> callers;
        std::atomic<std::uint64_t>* completed_counter = nullptr;
        std::atomic<std::uint64_t>* in_flight_counter = nullptr;
    };

    void update_peak(std::atomic<std::uint64_t>& peak, std::uint64_t value) noexcept {
        std::uint64_t prev = peak.load(std::memory_order_relaxed);
        while (value > prev && !peak.compare_exchange_weak(prev, value, std::memory_order_relaxed,
                                                           std::memory_order_relaxed)) {
        }
    }

} // namespace

bool fast_path_enabled() noexcept {
    const char* raw = std::getenv("AURA_REBIND_FAST_PATH");
    if (raw != nullptr && std::string_view(raw) == "0")
        return false;
    return true;
}

DualVersionTable::CallGuard::CallGuard(DualVersionTable* owner,
                                       std::shared_ptr<FunctionVersion> ver) noexcept
    : owner_(owner)
    , ver_(std::move(ver)) {
    if (ver_) {
        ver_->in_flight.fetch_add(1, std::memory_order_acq_rel);
        if (owner_ != nullptr)
            owner_->note_call_enter();
    }
}

DualVersionTable::CallGuard::~CallGuard() {
    release();
}

DualVersionTable::CallGuard::CallGuard(CallGuard&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , ver_(std::move(other.ver_)) {}

DualVersionTable::CallGuard& DualVersionTable::CallGuard::operator=(CallGuard&& other) noexcept {
    if (this != &other) {
        release();
        owner_ = std::exchange(other.owner_, nullptr);
        ver_ = std::move(other.ver_);
    }
    return *this;
}

void DualVersionTable::CallGuard::release() noexcept {
    if (!ver_)
        return;
    const std::uint64_t prev = ver_->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    const bool was_retired = ver_->retired.load(std::memory_order_acquire);
    DualVersionTable* const owner = std::exchange(owner_, nullptr);
    ver_.reset();
    if (owner != nullptr) {
        owner->note_call_leave();
        if (was_retired && prev == 1)
            (void)owner->reclaim_retired();
    }
}

DualVersionTable::DualVersionTable() = default;

DualVersionTable::~DualVersionTable() {
    drain_background_for_test();
    {
        const std::scoped_lock lock(pool_mtx_);
        pool_.reset();
    }
    (void)reclaim_retired();
}

DualVersionTable& DualVersionTable::global() {
    static DualVersionTable instance;
    return instance;
}

void DualVersionTable::note_call_enter() noexcept {
    in_flight_calls_total_.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t cur = in_flight_calls_active_.fetch_add(1, std::memory_order_relaxed) + 1;
    update_peak(in_flight_calls_peak_, cur);
}

void DualVersionTable::note_call_leave() noexcept {
    in_flight_calls_active_.fetch_sub(1, std::memory_order_relaxed);
}

std::shared_ptr<DualVersionTable::Slot>
DualVersionTable::get_or_create_slot(std::string_view name) {
    {
        const std::shared_lock<std::shared_mutex> rlock(slots_mtx_);
        const auto iter = slots_.find(std::string(name));
        if (iter != slots_.end())
            return iter->second;
    }
    const std::unique_lock<std::shared_mutex> wlock(slots_mtx_);
    auto& entry = slots_[std::string(name)];
    if (!entry)
        entry = std::make_shared<Slot>();
    return entry;
}

std::shared_ptr<DualVersionTable::Slot> DualVersionTable::find_slot(std::string_view name) const {
    const std::shared_lock<std::shared_mutex> rlock(slots_mtx_);
    const auto iter = slots_.find(std::string(name));
    if (iter == slots_.end())
        return nullptr;
    return iter->second;
}

void DualVersionTable::enqueue_retired(std::shared_ptr<FunctionVersion> ver) {
    if (!ver)
        return;
    ver->retired.store(true, std::memory_order_release);
    const std::scoped_lock lock(retired_mtx_);
    retired_.push_back(std::move(ver));
}

void DualVersionTable::ensure_offload_pool() {
    const std::scoped_lock lock(pool_mtx_);
    if (pool_)
        return;
    aura::offload::OffloadPool::Config cfg;
    cfg.threads = kBgPoolMaxThreads;
    cfg.queue_cap = kBgPoolQueueCap;
    cfg.class_queue_cap = kBgPoolQueueCap;
    pool_ = std::make_unique<aura::offload::OffloadPool>(cfg);
}

bool DualVersionTable::submit_background_respec(BgRespecTask task) {
    ensure_offload_pool();
    auto payload = std::make_shared<RespecJobPayload>();
    payload->name = std::move(task.name);
    payload->version = task.version;
    payload->interface_hash = task.interface_hash;
    payload->interface_changed = task.interface_changed;
    payload->callers = std::move(task.callers);
    payload->completed_counter = &bg_respec_completed_;
    payload->in_flight_counter = &bg_in_flight_;

    const auto ticket = std::make_shared<aura::offload::Ticket>();
    bg_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    aura::offload::SubmitStatus status = aura::offload::SubmitStatus::QueueFull;
    {
        const std::scoped_lock lock(pool_mtx_);
        if (pool_) {
            status = pool_->try_submit(
                [](const aura::offload::SnapshotInput& input,
                   const std::stop_token& stop) -> aura::offload::Result {
                    const auto& job_in = static_cast<const RespecJobPayload&>(input);
                    aura::offload::Result out;
                    if (!stop.stop_requested()) {
                        // Issue #6032: precise invalidation of affected JIT units in the
                        // background worker without blocking the main thread on LLVM.
                        aura::compiler::adaptive::InvalidateChanges changes;
                        changes.define_names.push_back(job_in.name);
                        if (job_in.interface_changed) {
                            for (const auto& caller : job_in.callers) {
                                if (!caller.empty() && caller != job_in.name)
                                    changes.define_names.push_back(caller);
                            }
                        }
                        (void)aura::compiler::adaptive::invalidate_units_for(
                            changes, aura::compiler::adaptive::InvalidateReason::Rebind);
                        aura::compiler::adaptive::trace_event(
                            "rebind.bg_respec",
                            job_in.interface_changed ? "interface-changed" : "fast-path");
                    }
                    if (job_in.completed_counter != nullptr)
                        job_in.completed_counter->fetch_add(1, std::memory_order_release);
                    if (job_in.in_flight_counter != nullptr)
                        job_in.in_flight_counter->fetch_sub(1, std::memory_order_acq_rel);
                    return out;
                },
                std::move(payload), ticket, nullptr, aura::offload::OffloadClass::Compile);
        }
    }
    if (status == aura::offload::SubmitStatus::Accepted) {
        bg_respec_submitted_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bg_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    bg_respec_dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

PublishResult DualVersionTable::publish(const PublishRequest& req) {
    PublishResult res;
    if (req.name.empty())
        return res;

    const auto slot = get_or_create_slot(req.name);
    std::shared_ptr<FunctionVersion> displaced_old;
    bool effective_interface_changed = req.interface_changed;

    {
        const std::unique_lock<std::shared_mutex> wlock(slot->mtx);
        if (slot->current && req.body_hash != 0 && slot->current->body_hash == req.body_hash &&
            slot->current->interface_hash == req.interface_hash) {
            res.version = slot->current->version;
            res.previous_version = slot->current->version;
            res.same_body_skipped = true;
            res.interface_changed = false;
            early_cutoff_same_body_total_.fetch_add(1, std::memory_order_relaxed);
            return res;
        }

        if (slot->current) {
            res.previous_version = slot->current->version;
            if (!effective_interface_changed && req.interface_hash != 0 &&
                slot->current->interface_hash != 0 &&
                slot->current->interface_hash != req.interface_hash) {
                effective_interface_changed = true;
            }
        }

        const std::uint64_t next_ver = slot->next_version++;
        auto fresh = std::make_shared<FunctionVersion>();
        fresh->version = next_ver;
        fresh->interface_hash = req.interface_hash;
        fresh->body_hash = req.body_hash;
        fresh->value_bits = req.value_bits;
        fresh->native_code_bytes = req.native_code_bytes;
        fresh->on_reclaim = req.on_reclaim;
        fresh->reclaim_ctx = req.reclaim_ctx;

        // BEAM Current/Old swap: previous old moves to deferred retirement,
        // previous current becomes old, fresh becomes current.
        displaced_old = std::move(slot->old);
        slot->old = std::move(slot->current);
        slot->current = std::move(fresh);
        res.version = next_ver;
        res.interface_changed = effective_interface_changed;
    }

    publishes_total_.fetch_add(1, std::memory_order_relaxed);
    if (effective_interface_changed)
        interface_changed_cascade_total_.fetch_add(1, std::memory_order_relaxed);
    else
        interface_unchanged_fast_path_total_.fetch_add(1, std::memory_order_relaxed);

    if (displaced_old)
        enqueue_retired(std::move(displaced_old));
    res.reclaimed_count = reclaim_retired();

    // Precise #6032 invalidation + non-blocking offload:* background
    // re-specialization (main thread never waits on LLVM compilation).
    if (req.trigger_background_respec) {
        BgRespecTask task;
        task.name = req.name;
        task.version = res.version;
        task.interface_hash = req.interface_hash;
        task.interface_changed = effective_interface_changed;
        if (effective_interface_changed)
            task.callers = req.callers;
        res.bg_respec_enqueued = submit_background_respec(std::move(task));
    }

    return res;
}

void DualVersionTable::note_same_body_cutoff() noexcept {
    early_cutoff_same_body_total_.fetch_add(1, std::memory_order_relaxed);
}

DualVersionTable::CallGuard DualVersionTable::enter_call(std::string_view name) {
    const auto slot = find_slot(name);
    if (!slot)
        return {};
    std::shared_ptr<FunctionVersion> ver;
    {
        const std::shared_lock<std::shared_mutex> rlock(slot->mtx);
        ver = slot->current;
    }
    if (!ver)
        return {};
    return {this, std::move(ver)};
}

std::shared_ptr<const FunctionVersion>
DualVersionTable::current_version(std::string_view name) const {
    const auto slot = find_slot(name);
    if (!slot)
        return nullptr;
    const std::shared_lock<std::shared_mutex> rlock(slot->mtx);
    return slot->current;
}

std::shared_ptr<const FunctionVersion> DualVersionTable::old_version(std::string_view name) const {
    const auto slot = find_slot(name);
    if (!slot)
        return nullptr;
    const std::shared_lock<std::shared_mutex> rlock(slot->mtx);
    return slot->old;
}

bool DualVersionTable::matches_cached_body_hash(std::string_view name,
                                                std::uint64_t body_hash) const {
    if (body_hash == 0)
        return false;
    const auto cur = current_version(name);
    return cur != nullptr && cur->body_hash == body_hash;
}

std::size_t DualVersionTable::reclaim_retired() {
    std::vector<std::shared_ptr<FunctionVersion>> ready;
    {
        const std::scoped_lock lock(retired_mtx_);
        std::size_t write_idx = 0;
        for (std::size_t idx = 0; idx < retired_.size(); ++idx) {
            auto& entry = retired_[idx];
            if (entry && entry->in_flight.load(std::memory_order_acquire) == 0) {
                ready.push_back(std::move(entry));
            } else {
                if (write_idx != idx)
                    retired_[write_idx] = std::move(entry);
                ++write_idx;
            }
        }
        retired_.resize(write_idx);
    }

    std::uint64_t freed_bytes = 0;
    for (const auto& entry : ready) {
        freed_bytes += entry->native_code_bytes;
        if (entry->on_reclaim != nullptr)
            entry->on_reclaim(entry->version, entry->native_code_bytes, entry->reclaim_ctx);
    }
    if (!ready.empty()) {
        reclaimed_total_.fetch_add(static_cast<std::uint64_t>(ready.size()),
                                   std::memory_order_relaxed);
        reclaimed_code_bytes_.fetch_add(freed_bytes, std::memory_order_relaxed);
    }
    return ready.size();
}

void DualVersionTable::drain_background_for_test() {
    while (bg_in_flight_.load(std::memory_order_acquire) > 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(kBgDrainSpinSleepUs));
    }
}

void DualVersionTable::reset_for_test() {
    drain_background_for_test();
    {
        const std::unique_lock<std::shared_mutex> wlock(slots_mtx_);
        slots_.clear();
    }
    {
        const std::scoped_lock lock(retired_mtx_);
        retired_.clear();
    }
    publishes_total_.store(0, std::memory_order_relaxed);
    early_cutoff_same_body_total_.store(0, std::memory_order_relaxed);
    interface_unchanged_fast_path_total_.store(0, std::memory_order_relaxed);
    interface_changed_cascade_total_.store(0, std::memory_order_relaxed);
    reclaimed_total_.store(0, std::memory_order_relaxed);
    reclaimed_code_bytes_.store(0, std::memory_order_relaxed);
    bg_respec_submitted_.store(0, std::memory_order_relaxed);
    bg_respec_completed_.store(0, std::memory_order_relaxed);
    bg_respec_dropped_.store(0, std::memory_order_relaxed);
    in_flight_calls_active_.store(0, std::memory_order_relaxed);
    in_flight_calls_total_.store(0, std::memory_order_relaxed);
    in_flight_calls_peak_.store(0, std::memory_order_relaxed);
}

DualVersionStats DualVersionTable::stats() const noexcept {
    DualVersionStats out;
    out.publishes_total = publishes_total_.load(std::memory_order_relaxed);
    out.early_cutoff_same_body_total =
        early_cutoff_same_body_total_.load(std::memory_order_relaxed);
    out.interface_unchanged_fast_path_total =
        interface_unchanged_fast_path_total_.load(std::memory_order_relaxed);
    out.interface_changed_cascade_total =
        interface_changed_cascade_total_.load(std::memory_order_relaxed);
    {
        const std::shared_lock<std::shared_mutex> rlock(slots_mtx_);
        out.active_slots = static_cast<std::uint64_t>(slots_.size());
    }
    {
        const std::scoped_lock lock(retired_mtx_);
        out.retired_pending = static_cast<std::uint64_t>(retired_.size());
    }
    out.reclaimed_total = reclaimed_total_.load(std::memory_order_relaxed);
    out.reclaimed_code_bytes = reclaimed_code_bytes_.load(std::memory_order_relaxed);
    out.bg_respec_submitted = bg_respec_submitted_.load(std::memory_order_relaxed);
    out.bg_respec_completed = bg_respec_completed_.load(std::memory_order_relaxed);
    out.bg_respec_dropped = bg_respec_dropped_.load(std::memory_order_relaxed);
    out.in_flight_calls_total = in_flight_calls_total_.load(std::memory_order_relaxed);
    out.in_flight_calls_peak = in_flight_calls_peak_.load(std::memory_order_relaxed);
    return out;
}

} // namespace aura::compiler::rebind_rt
