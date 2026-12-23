#include "core/scale_constants.hh"
// mutation_audit_wal.hh — Issue #1567: append-only mutation audit WAL
// + crash recovery replay into the in-memory ring.
// Header form for evaluator TUs + tests. Does not change ring layout.

#ifndef AURA_CORE_MUTATION_AUDIT_WAL_HH
#define AURA_CORE_MUTATION_AUDIT_WAL_HH

#include "core/runtime_config.hh"
#include "core/ownership.hh"    // #4936 unique_file
#include "core/parse_number.hh" // #4936 exception-free parse
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h> // geteuid: per-user default WAL dir (#4907)

#include "core/wal_append_fail_slo.h" // #3056 shared append-fail SLO

namespace aura::core::audit_wal {

inline constexpr int kAuditWalPhase = 2;
inline constexpr int kAuditWalIssue = 1567;
inline constexpr char kAuditWalMagic[8] = {'A', 'U', 'R', 'A', 'W', 'A', 'L', '1'};
inline constexpr std::uint32_t kAuditWalVersion = 1;
// Default rotate after ~1 MiB of records (keeps segments small).
inline constexpr std::uint64_t kDefaultRotateBytes = 1ull << 20;
// Issue #4641: stdio buffer size of one live segment. The enable swap
// opens the new segment while the old one is still live, so each stream
// needs its own buffer (two live FILE* must never share one).
inline constexpr std::size_t kSegmentBufferBytes = 64uz * 1024;

// Issue #3465: v1 body (pre-reason tail). Readers of old segments
// consume this many bytes and leave reason[] empty → wal-replay-legacy.
// reserved0 stays 0 on those records. New writers stamp
// kAuditWalReasonTailMarker so mixed-size files never happen (open
// rotates off a v1 body before appending the tail-bearing layout).
inline constexpr std::size_t kAuditWalRecordV1Size =
    8 + 8 + 8 + 4 + 4 + 4 + ::aura::scale::kFortyEight + 2 + 2 + 8 + 8 + 8 + 1 + 7;
inline constexpr std::size_t kAuditWalReserved0Offset =
    8 + 8 + 8 + 4 + 4 + 4 + ::aura::scale::kFortyEight + 2; // seq..op + effect_bits
inline constexpr std::uint16_t kAuditWalReasonTailMarker = 0x3465;
inline constexpr std::size_t kAuditWalReasonSize = 64;

// On-disk / replay record — POD, fixed size for O(1) append + mmap-friendly layout.
// Mirrors MutationAuditEntry fields + epoch for full provenance chain.
// Issue #3465: reason[64] is an additive tail only (version stays 1).
#pragma pack(push, 1)
struct AuditWalRecord {
    std::uint64_t seq = 0;
    std::uint64_t timestamp_ms = 0;
    std::int64_t fiber_id = 0;
    std::uint32_t nodes_changed = 0;
    std::uint32_t epoch_delta = 0;
    std::uint32_t target_node = 0;
    char op[48]{};
    std::uint16_t effect_bits = 0;
    std::uint16_t reserved0 = 0;
    std::uint64_t tenant_id = 0;
    std::uint64_t provenance_mutation_id = 0;
    std::uint64_t epoch = 0; // Mutation epoch at emit (#3335; was Bridge)
    std::uint8_t effect_denied = 0;
    std::uint8_t reserved1[7]{};
    char reason[kAuditWalReasonSize]{}; // #3465 additive tail
};
#pragma pack(pop)

static_assert(kAuditWalRecordV1Size ==
                  8 + 8 + 8 + 4 + 4 + 4 + ::aura::scale::kFortyEight + 2 + 2 + 8 + 8 + 8 + 1 + 7,
              "v1 prefix size stable for old-segment replay");
static_assert(sizeof(AuditWalRecord) == kAuditWalRecordV1Size + kAuditWalReasonSize,
              "AuditWalRecord v1 prefix + reason[64] tail (#3465)");
static_assert(offsetof(AuditWalRecord, reason) == kAuditWalRecordV1Size,
              "reason tail must append at struct end only");

// Issue #3242: additive typed-summary sidecar. Own magic/version so
// AuditWalRecord replay (kAuditWalMagic / version 1) ignores these files.
// Old readers never open typed-summary-N.wal.
inline constexpr char kTypedSummaryWalMagic[8] = {'A', 'U', 'R', 'A', 'T', 'Y', 'S', '1'};
inline constexpr std::uint32_t kTypedSummaryWalVersion = 1;
inline constexpr int kTypedSummaryWalIssue = 3242;

#pragma pack(push, 1)
struct TypedSummaryWalRecord {
    std::uint64_t mutation_id = 0;
    std::uint64_t seq = 0;
    std::uint64_t timestamp_ms = 0;
    std::uint32_t nodes_changed = 0;
    std::uint32_t target_node = 0;
    std::uint32_t name_hash = 0; // FNV-1a of trail name (stable reason hash)
    std::uint8_t outcome = 0;    // AuditOutcome
    std::uint8_t kind = 0;       // MutationKind
    std::uint8_t reserved[2]{};
};
#pragma pack(pop)

static_assert(sizeof(TypedSummaryWalRecord) == 8 + 8 + 8 + 4 + 4 + 4 + 1 + 1 + 2,
              "TypedSummaryWalRecord size stable for sidecar format");

struct AuditWalMetrics {
    std::atomic<std::uint64_t> audit_record_persisted_total{0};
    std::atomic<std::uint64_t> audit_wal_replay_count{0};
    std::atomic<std::uint64_t> audit_crash_recovery_success{0};
    std::atomic<std::uint64_t> audit_wal_append_fail_total{0};
    std::atomic<std::uint64_t> audit_wal_rotate_total{0};
    std::atomic<std::uint64_t> audit_wal_bytes_written{0};
    std::atomic<std::uint64_t> audit_wal_enabled{0};
    std::atomic<std::uint64_t> audit_wal_segments{0};
    // Issue #2150: WAL force-enabled under multi-tenant / Strict production.
    std::atomic<std::uint64_t> audit_wal_forced_by_multi_tenant_total{0};
    // Issue #2492: Restricted-only force counter (single-tenant Restricted
    // commercial deploys — distinct from multi-tenant/Strict so dashboards
    // can break out single-tenant vs multi-tenant WAL pressure).
    std::atomic<std::uint64_t> audit_wal_forced_by_restricted_total{0};
    std::atomic<std::uint64_t> audit_wal_using_default_dir{0};
    // Issue #3242: typed-summary sidecar persist (additive; struct end).
    std::atomic<std::uint64_t> typed_summary_wal_persisted_total{0};
    // Issue #3338: segments unlinked under AURA_WAL_MAX_SEGMENTS
    // (audit-N.wal + typed-summary-N.wal lockstep). Struct END (#2906).
    std::atomic<std::uint64_t> audit_wal_segment_prune_total{0};
    // Issue #4005: force_wal pair enable-miss (mut && se). Struct END.
    std::atomic<std::uint64_t> force_wal_enable_fail_total{0};
};

// Issue #2150 stamp (schema key on query:audit-wal-stats / capability-effect).
inline constexpr int kAuditWalForceMultiTenantIssue = 2150;

inline AuditWalMetrics& g_audit_wal_metrics() noexcept {
    static AuditWalMetrics m;
    return m;
}

// Process-wide WAL controller (optional persist).
struct MutationAuditWal : ::aura::core::NoCopy {
    mutable std::mutex mtx;
    bool enabled = false;
    std::string dir;
    // Issue #5212: >= 0 means this WAL owns a tenant-root directory fd and
    // creates, reads, and unlinks segment files with openat / unlinkat.
    // -1 is the path open (byte-identical to the pre-anchor WAL).
    int anchor_fd_ = -1;
    std::string current_path;
    // Issue #4641: stdio buffer owned by `fp` when the segment was opened
    // by the enable swap (open_segment_at). The rotate / retry path keeps
    // the shared static buffer. Two live segments must never share one
    // stdio buffer (undefined behaviour) — the enable swap briefly has the
    // old segment and the new one open at the same time.
    // #4936: declared before `fp` so the stream is closed before its buffer
    // is freed, also on implicit destruction.
    std::unique_ptr<char[]> fp_buf_;
    unique_file fp;
    std::uint64_t current_bytes = 0;
    std::uint64_t rotate_bytes = kDefaultRotateBytes;
    std::uint32_t segment_index = 0;
    std::uint64_t last_seq_persisted = 0;
    std::uint32_t unflushed = 0;
    // Issue #4446: last rotate could not open the next segment. fp is
    // null while enabled stays true. Not a metric and not a query key.
    bool rotate_open_fail_ = false;
    // Issue #4520: prune high-water mark. Retention is on by default now,
    // so prune_old_segments_unlocked runs on every rotate; indices below
    // this were already unlinked in this dir session (enable resets it).
    std::uint32_t pruned_upto_ = 0;
    // Issue #3242: typed-summary sidecar (paired segment index; own FILE*).
    unique_file typed_fp;
    std::string typed_path;
    std::uint64_t typed_bytes = 0;
    std::uint32_t typed_unflushed = 0;
    // Batch fflush every N appends for <5% hot-path overhead (still
    // fflush on rotate/disable for crash recovery of recent batch).
    static constexpr std::uint32_t kFlushEvery = 32;

    ~MutationAuditWal() {
        close_unlocked();
        if (anchor_fd_ >= 0)
            ::close(anchor_fd_);
    }

    void close_typed_unlocked() noexcept {
        if (typed_fp) {
            std::fflush(typed_fp.get());
            typed_fp.reset();
        }
        typed_unflushed = 0;
    }

    void close_unlocked() noexcept {
        if (fp) {
            std::fflush(fp.get());
            fp.reset();
        }
        // Issue #4641: release the swap-owned stdio buffer with the stream.
        fp_buf_.reset();
        unflushed = 0;
        close_typed_unlocked();
    }

    [[nodiscard]] bool open_segment_unlocked(std::uint32_t seg) noexcept {
        close_unlocked();
        namespace fs = std::filesystem;
        const std::string leaf = "audit-" + std::to_string(seg) + ".wal";
        current_path = (fs::path(dir) / leaf).string();
        if (anchor_fd_ < 0) {
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec)
                return false;
            // Append mode for crash-safe continue; create if missing.
            fp = open_file(current_path.c_str(), "ab+");
        } else {
            fp = ::aura::core::open_file_at(anchor_fd_, leaf.c_str(), "ab+");
        }
        if (!fp)
            return false;
        // Larger stdio buffer for hot-path append amortization (#1567 AC6).
        static char sbuf[kSegmentBufferBytes];
        std::setvbuf(fp.get(), sbuf, _IOFBF, sizeof(sbuf));
        // Measure current size
        if (std::fseek(fp.get(), 0, SEEK_END) != 0) {
            close_unlocked();
            return false;
        }
        const auto pos = std::ftell(fp.get());
        current_bytes = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
        // Write magic header on fresh file
        if (current_bytes == 0) {
            if (std::fwrite(kAuditWalMagic, 1, 8, fp.get()) != 8) {
                close_unlocked();
                return false;
            }
            const std::uint32_t ver = kAuditWalVersion;
            if (std::fwrite(&ver, sizeof(ver), 1, fp.get()) != 1) {
                close_unlocked();
                return false;
            }
            current_bytes = 8 + sizeof(ver);
            std::fflush(fp.get());
        }
        // Issue #3465: never append tail-bearing records into a v1 body.
        // Old segments keep reserved0==0; new writers stamp the marker.
        if (current_bytes > 8 + sizeof(std::uint32_t)) {
            std::uint16_t marker = 0;
            const long off =
                static_cast<long>(8 + sizeof(std::uint32_t) + kAuditWalReserved0Offset);
            if (std::fseek(fp.get(), off, SEEK_SET) == 0)
                (void)!std::fread(&marker, sizeof(marker), 1,
                                  fp.get()); // short read OK; marker stays 0
            (void)std::fseek(fp.get(), 0, SEEK_END);
            if (marker != kAuditWalReasonTailMarker) {
                close_unlocked();
                return open_segment_unlocked(seg + 1);
            }
        }
        segment_index = seg;
        g_audit_wal_metrics().audit_wal_segments.store(seg + 1, std::memory_order_relaxed);
        return true;
    }

    // Issue #4641: open a segment under `dir_in` into caller-owned locals.
    // The live segment is NOT touched, so a failed open leaves the previous
    // WAL enabled, on its old directory and still writable — the old
    // close-first enable() returned false with the WAL already closed, so a
    // directory that could not be created silently dropped the audit trail
    // (and the WAL-off !enabled short-circuit swallowed the appends with no
    // append_fail accounting).
    // The opened stream owns its own stdio buffer (`out_buf`): the swap
    // briefly has the old segment and the new one live at the same time and
    // two live FILE* must never share one buffer.
    [[nodiscard]] bool open_segment_at(const std::string& dir_in, std::uint32_t seg,
                                       unique_file& out_fp, std::unique_ptr<char[]>& out_buf,
                                       std::string& out_path, std::uint64_t& out_bytes,
                                       std::uint32_t& out_index, int dirfd = -1) noexcept {
        namespace fs = std::filesystem;
        const std::string leaf = "audit-" + std::to_string(seg) + ".wal";
        const auto path = (fs::path(dir_in) / leaf).string();
        if (dirfd < 0) {
            std::error_code ec;
            fs::create_directories(dir_in, ec);
            if (ec)
                return false;
        }
        // Larger stdio buffer for hot-path append amortization (#1567 AC6).
        // #4936: `buf` is declared before `f`, so on every early return the
        // stream is closed (and flushed) before its buffer is freed.
        std::unique_ptr<char[]> buf{new (std::nothrow) char[kSegmentBufferBytes]};
        if (!buf) {
            return false;
        }
        unique_file f = dirfd < 0 ? open_file(path.c_str(), "ab+")
                                  : ::aura::core::open_file_at(dirfd, leaf.c_str(), "ab+");
        if (!f)
            return false;
        std::setvbuf(f.get(), buf.get(), _IOFBF, kSegmentBufferBytes);
        // Measure current size
        std::uint64_t bytes = 0;
        if (std::fseek(f.get(), 0, SEEK_END) != 0) {
            return false;
        }
        const auto pos = std::ftell(f.get());
        bytes = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
        // Write magic header on fresh file
        if (bytes == 0) {
            if (std::fwrite(kAuditWalMagic, 1, 8, f.get()) != 8) {
                return false;
            }
            const std::uint32_t ver = kAuditWalVersion;
            if (std::fwrite(&ver, sizeof(ver), 1, f.get()) != 1) {
                return false;
            }
            bytes = 8 + sizeof(ver);
            std::fflush(f.get());
        }
        // Issue #3465: never append tail-bearing records into a v1 body.
        if (bytes > 8 + sizeof(std::uint32_t)) {
            std::uint16_t marker = 0;
            const long off =
                static_cast<long>(8 + sizeof(std::uint32_t) + kAuditWalReserved0Offset);
            if (std::fseek(f.get(), off, SEEK_SET) == 0)
                (void)!std::fread(&marker, sizeof(marker), 1, f.get()); // short read OK
            (void)std::fseek(f.get(), 0, SEEK_END);
            if (marker != kAuditWalReasonTailMarker) {
                return open_segment_at(dir_in, seg + 1, out_fp, out_buf, out_path, out_bytes,
                                       out_index, dirfd);
            }
        }
        // Buffer first: the stream that uses it must never outlive it.
        out_buf = std::move(buf);
        out_fp = std::move(f);
        out_path = path;
        out_bytes = bytes;
        out_index = seg;
        return true;
    }

    // Issue #3242: sidecar segment paired with audit-N.wal. Failure is
    // non-fatal (mutation WAL still serves crash recovery).
    [[nodiscard]] bool open_typed_segment_unlocked(std::uint32_t seg) noexcept {
        close_typed_unlocked();
        namespace fs = std::filesystem;
        const std::string leaf = "typed-summary-" + std::to_string(seg) + ".wal";
        typed_path = (fs::path(dir) / leaf).string();
        if (anchor_fd_ < 0) {
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec)
                return false;
            typed_fp = open_file(typed_path.c_str(), "ab+");
        } else {
            typed_fp = ::aura::core::open_file_at(anchor_fd_, leaf.c_str(), "ab+");
        }
        if (!typed_fp)
            return false;
        static char tbuf[::aura::scale::kBits16 * ::aura::scale::kOneK];
        std::setvbuf(typed_fp.get(), tbuf, _IOFBF, sizeof(tbuf));
        if (std::fseek(typed_fp.get(), 0, SEEK_END) != 0) {
            close_typed_unlocked();
            return false;
        }
        const auto pos = std::ftell(typed_fp.get());
        typed_bytes = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
        if (typed_bytes == 0) {
            if (std::fwrite(kTypedSummaryWalMagic, 1, 8, typed_fp.get()) != 8) {
                close_typed_unlocked();
                return false;
            }
            const std::uint32_t ver = kTypedSummaryWalVersion;
            if (std::fwrite(&ver, sizeof(ver), 1, typed_fp.get()) != 1) {
                close_typed_unlocked();
                return false;
            }
            typed_bytes = 8 + sizeof(ver);
            std::fflush(typed_fp.get());
        }
        return true;
    }

    void prune_old_segments_unlocked() noexcept {
        const auto cap = ::aura::core::wal_slo::wal_max_segments_retention();
        if (cap == 0)
            return;
        const std::uint64_t total = static_cast<std::uint64_t>(segment_index) + 1;
        if (total <= cap)
            return;
        const std::uint32_t first_keep = static_cast<std::uint32_t>(total - cap);
        // Issue #4520: high-water start — this runs on every rotate now
        // that retention is default-on; never re-stat pruned indices
        // (amortized O(1) per rotate instead of O(segment_index)).
        if (first_keep <= pruned_upto_)
            return;
        const std::uint32_t first = pruned_upto_;
        pruned_upto_ = first_keep;
        namespace fs = std::filesystem;
        std::error_code ec;
        for (std::uint32_t i = first; i < first_keep; ++i) {
            bool any = false;
            const std::string audit_leaf = "audit-" + std::to_string(i) + ".wal";
            const auto audit_p = (fs::path(dir) / audit_leaf).string();
            const std::string typed_leaf = "typed-summary-" + std::to_string(i) + ".wal";
            const auto typed_p = (fs::path(dir) / typed_leaf).string();
            if (anchor_fd_ >= 0) {
                if (::unlinkat(anchor_fd_, audit_leaf.c_str(), 0) == 0)
                    any = true;
                if (::unlinkat(anchor_fd_, typed_leaf.c_str(), 0) == 0)
                    any = true;
            } else {
                if (fs::remove(audit_p, ec))
                    any = true;
                ec.clear();
                if (fs::remove(typed_p, ec))
                    any = true;
                ec.clear();
            }
            if (any) {
                g_audit_wal_metrics().audit_wal_segment_prune_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
    }

    void rotate_unlocked() noexcept {
        ++segment_index;
        g_audit_wal_metrics().audit_wal_rotate_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #4446: keep the open result. A null fp with enabled still
        // true used to drop later appends with no fail accounting.
        rotate_open_fail_ = !open_segment_unlocked(segment_index);
        (void)open_typed_segment_unlocked(segment_index);
        // Issue #3338: opt-in retention. Unset AURA_WAL_MAX_SEGMENTS → no-op.
        prune_old_segments_unlocked();
    }

    // Issue #4446: enabled but no segment file. Same counters as this
    // WAL's fwrite-miss path (append_fail + SLO). The overflow ring lives
    // on the SE WAL; mutation fwrite-miss does not push it. WAL-off
    // (`!enabled`) never calls this.
    [[nodiscard]] bool note_rotate_open_fail_unlocked() noexcept {
        rotate_open_fail_ = true;
        g_audit_wal_metrics().audit_wal_append_fail_total.fetch_add(1, std::memory_order_relaxed);
        ::aura::core::wal_slo::note_wal_append_fail();
        return false;
    }

    // Enable persist under `persist_dir`. Replays existing WAL into `out_records`
    // (last `max_replay` records, oldest→newest). Returns true if enabled.
    bool enable(std::string_view persist_dir, std::vector<AuditWalRecord>* out_replay = nullptr,
                std::size_t max_replay = ::aura::scale::kBits64, int anchor_fd = -1) noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        // Issue #4641: the live segment survives a failed enable. The new
        // segment is opened FIRST and only a successful open closes the live
        // segment and swaps the state in. The old close-first order returned
        // false with the WAL already closed, so a directory that could not be
        // created dropped the audit trail silently (the WAL-off !enabled
        // short-circuit then swallowed the appends with no append_fail
        // accounting).
        namespace fs = std::filesystem;
        std::error_code ec;
        const std::string new_dir(persist_dir);
        if (new_dir.empty()) {
            // Legacy empty-dir contract: no directory means no WAL.
            close_unlocked();
            if (anchor_fd_ >= 0)
                ::close(anchor_fd_);
            if (anchor_fd >= 0 && anchor_fd != anchor_fd_)
                ::close(anchor_fd);
            anchor_fd_ = -1;
            dir.clear();
            enabled = false;
            pruned_upto_ = 0;
            g_audit_wal_metrics().audit_wal_enabled.store(0, std::memory_order_relaxed);
            return false;
        }
        // Discover highest segment index for append continuity.
        std::uint32_t max_seg = 0;
        bool any = false;
        // Issue #4520: collected indices double as the enable-time upgrade
        // prune list (exact, hole-tolerant) — no extra directory pass.
        std::vector<std::uint32_t> seg_indices;
        if (anchor_fd >= 0) {
            std::vector<std::string> names;
            if (!::aura::core::list_regular_dirfd(anchor_fd, names)) {
                if (anchor_fd != anchor_fd_)
                    ::close(anchor_fd);
                g_audit_wal_metrics().audit_wal_enabled.store(enabled ? 1 : 0,
                                                              std::memory_order_relaxed);
                return false;
            }
            for (const auto& name : names) {
                if (name.rfind("audit-", 0) != 0 || !name.ends_with(".wal"))
                    continue;
                const auto mid = name.substr(6, name.size() - 6 - 4);
                if (const auto parsed = aura::core::parse_leading_int<std::uint32_t>(mid)) {
                    const auto seg_no = *parsed;
                    seg_indices.push_back(seg_no);
                    if (!any || seg_no > max_seg) {
                        max_seg = seg_no;
                        any = true;
                    }
                }
            }
        } else if (fs::exists(new_dir, ec)) {
            for (auto& ent : fs::directory_iterator(new_dir, ec)) {
                if (!ent.is_regular_file(ec))
                    continue;
                const auto name = ent.path().filename().string();
                // audit-N.wal
                if (name.rfind("audit-", 0) != 0 || !name.ends_with(".wal"))
                    continue;
                const auto mid = name.substr(6, name.size() - 6 - 4);
                if (const auto parsed = aura::core::parse_leading_int<std::uint32_t>(mid)) {
                    const auto seg_no = *parsed;
                    seg_indices.push_back(seg_no);
                    if (!any || seg_no > max_seg) {
                        max_seg = seg_no;
                        any = true;
                    }
                }
            }
        }
        // Issue #4641: flush (do NOT close) the live segment before the
        // replay so a re-enable of the same directory still sees the records
        // that are still buffered.
        if (fp) {
            (void)std::fflush(fp.get());
            unflushed = 0;
        }
        // Replay segments newest→oldest (#4520 bounded startup replay):
        // stop once max_replay records are collected — never read the
        // whole directory.
        if (out_replay) {
            out_replay->clear();
            std::vector<AuditWalRecord> newest_first;
            // Issue #4921: the loop index is hoisted so the post-loop value
            // marks the first UNREAD segment: after the scan stops, indices
            // seg_end-1 .. 0 were never read (seg_end==0 means every segment was read).
            std::uint32_t seg_end = max_seg + 1;
            for (; any && newest_first.size() < max_replay && seg_end > 0; --seg_end) {
                const std::string leaf = "audit-" + std::to_string(seg_end - 1) + ".wal";
                const auto path = (fs::path(new_dir) / leaf).string();
                auto part = anchor_fd >= 0 ? read_segment_anchored(anchor_fd, leaf)
                                           : read_segment_file(path);
                newest_first.insert(newest_first.end(), part.rbegin(), part.rend());
            }
            // Issue #4921: replay-window truncation marker, mirroring the
            // SecurityEventWal fix (#4660 / #4695). The window did not reach
            // the oldest record on disk when the cap dropped records from the
            // last-read segment, or when the scan hit max_replay with an
            // existing segment still unread (seg_indices is the exact dirent
            // list, so retention holes do not count).
            bool replay_truncated = newest_first.size() > max_replay;
            if (!replay_truncated && newest_first.size() >= max_replay) {
                for (const auto seg_no : seg_indices) {
                    if (seg_no < seg_end) {
                        replay_truncated = true;
                        break;
                    }
                }
            }
            // Keep last max_replay (oldest→newest).
            if (newest_first.size() > max_replay)
                newest_first.resize(max_replay);
            std::reverse(newest_first.begin(), newest_first.end());
            *out_replay = std::move(newest_first);
            g_audit_wal_metrics().audit_wal_replay_count.fetch_add(1, std::memory_order_relaxed);
            // Issue #4921: a non-empty window is not crash recovery when it
            // dropped records — the success counter is the completeness
            // signal blame / replay consumers read, so a partial window must
            // not publish it. Records outside the window still join by mid
            // through find_by_provenance_mutation_id_scan_all_segments.
            if (!out_replay->empty() && !replay_truncated)
                g_audit_wal_metrics().audit_crash_recovery_success.fetch_add(
                    1, std::memory_order_relaxed);
        }
        // Issue #4641: open the NEW segment before the live one is closed.
        // A failed open leaves the previous WAL enabled, on its previous
        // directory and still writable.
        unique_file new_fp;
        std::unique_ptr<char[]> new_buf;
        std::string new_path;
        std::uint64_t new_bytes = 0;
        std::uint32_t new_index = 0;
        if (!open_segment_at(new_dir, any ? max_seg : 0, new_fp, new_buf, new_path, new_bytes,
                             new_index, anchor_fd)) {
            if (anchor_fd >= 0 && anchor_fd != anchor_fd_)
                ::close(anchor_fd);
            g_audit_wal_metrics().audit_wal_enabled.store(enabled ? 1 : 0,
                                                          std::memory_order_relaxed);
            return false;
        }
        // Commit: close the live segment, install the new one.
        // A failed open above left the previous anchor and the live WAL.
        close_unlocked();
        if (anchor_fd_ >= 0 && anchor_fd_ != anchor_fd)
            ::close(anchor_fd_);
        anchor_fd_ = anchor_fd;
        dir = new_dir;
        fp_buf_ = std::move(new_buf);
        fp = std::move(new_fp);
        current_path = new_path;
        current_bytes = new_bytes;
        segment_index = new_index;
        pruned_upto_ = 0;
        g_audit_wal_metrics().audit_wal_segments.store(new_index + 1, std::memory_order_relaxed);
        (void)open_typed_segment_unlocked(new_index);
        // Issue #4520: upgrade path — a dir oversized by older versions
        // (retention defaulted to 0) is pruned to the cap on first
        // enable, from the dirent list collected above (exact indices,
        // tolerates holes) instead of being fully scanned by replay.
        {
            const auto cap = ::aura::core::wal_slo::wal_max_segments_retention();
            if (cap > 0 && seg_indices.size() > cap) {
                const std::uint64_t total = static_cast<std::uint64_t>(max_seg) + 1;
                const std::uint64_t floor64 = total > cap ? total - cap : 0;
                for (const auto seg_no : seg_indices) {
                    if (static_cast<std::uint64_t>(seg_no) >= floor64)
                        continue;
                    bool any_removed = false;
                    const std::string audit_leaf = "audit-" + std::to_string(seg_no) + ".wal";
                    const auto audit_p = (fs::path(dir) / audit_leaf).string();
                    const std::string typed_leaf =
                        "typed-summary-" + std::to_string(seg_no) + ".wal";
                    const auto typed_p = (fs::path(dir) / typed_leaf).string();
                    if (anchor_fd_ >= 0) {
                        if (::unlinkat(anchor_fd_, audit_leaf.c_str(), 0) == 0)
                            any_removed = true;
                        if (::unlinkat(anchor_fd_, typed_leaf.c_str(), 0) == 0)
                            any_removed = true;
                    } else {
                        if (fs::remove(audit_p, ec))
                            any_removed = true;
                        ec.clear();
                        if (fs::remove(typed_p, ec))
                            any_removed = true;
                        ec.clear();
                    }
                    if (any_removed) {
                        g_audit_wal_metrics().audit_wal_segment_prune_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
            const std::uint64_t total_now = static_cast<std::uint64_t>(segment_index) + 1;
            pruned_upto_ =
                cap > 0 && total_now > cap ? static_cast<std::uint32_t>(total_now - cap) : 0;
        }
        enabled = true;
        rotate_open_fail_ = false;
        g_audit_wal_metrics().audit_wal_enabled.store(1, std::memory_order_relaxed);
        return true;
    }

    void disable() noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        close_unlocked();
        if (anchor_fd_ >= 0) {
            ::close(anchor_fd_);
            anchor_fd_ = -1;
        }
        enabled = false;
        rotate_open_fail_ = false;
        pruned_upto_ = 0;
        dir.clear();
        g_audit_wal_metrics().audit_wal_enabled.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] bool is_enabled() const noexcept { return enabled; }

    // Issue #2150: path used by enable() so Evaluator attach / Agents can
    // re-open the same directory without re-parsing env.
    [[nodiscard]] std::string directory() const noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        return dir;
    }

    // Issue #3970: live retained files (segment_index + 1). 0 when disabled.
    [[nodiscard]] std::uint32_t retained_segment_count() const noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        return enabled ? (segment_index + 1) : 0;
    }

    bool append(const AuditWalRecord& rec) noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        // Issue #3056 AC1: WAL-off (`!enabled`) stays silent. Issue #4446:
        // enabled + null fp retries the segment once, then the same
        // append_fail + SLO accounting as fwrite-miss.
        if (!enabled || !fp) {
            if (!enabled)
                return false;
            if (!open_segment_unlocked(segment_index))
                return note_rotate_open_fail_unlocked();
            rotate_open_fail_ = false;
        }
        if (current_bytes >= rotate_bytes)
            rotate_unlocked();
        if (!fp)
            return note_rotate_open_fail_unlocked();
        // Issue #3056: inject + fwrite miss share one fail path. WAL-off
        // never reaches here (AC1: `!enabled || !fp` above).
        if (::aura::core::wal_slo::consume_wal_inject_append_fail()) {
            g_audit_wal_metrics().audit_wal_append_fail_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            ::aura::core::wal_slo::note_wal_append_fail();
            return false;
        }
        // Issue #3465: stamp the tail marker so readers pick the new size
        // even when callers zero-init AuditWalRecord and skip make_record.
        AuditWalRecord out = rec;
        out.reserved0 = kAuditWalReasonTailMarker;
        const auto n = std::fwrite(&out, 1, sizeof(out), fp.get());
        if (n != sizeof(out)) {
            g_audit_wal_metrics().audit_wal_append_fail_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            ::aura::core::wal_slo::note_wal_append_fail();
            return false;
        }
        ::aura::core::wal_slo::note_wal_append_ok();
        current_bytes += sizeof(rec);
        last_seq_persisted = rec.seq;
        ++unflushed;
        // Batched flush: amortize syscall cost; full flush on rotate/close.
        if (unflushed >= kFlushEvery) {
            std::fflush(fp.get());
            unflushed = 0;
        }
        g_audit_wal_metrics().audit_record_persisted_total.fetch_add(1, std::memory_order_relaxed);
        g_audit_wal_metrics().audit_wal_bytes_written.fetch_add(sizeof(rec),
                                                                std::memory_order_relaxed);
        return true;
    }

    // Issue #3242: persist compact typed summary. Same mtx + batched
    // fflush as mutation append (AC4). Soft / WAL-off never reaches a
    // live typed_fp (caller also gates production_defaults_active).
    bool append_typed_summary(const TypedSummaryWalRecord& rec) noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        if (!enabled || !typed_fp)
            return false;
        if (rec.mutation_id == 0)
            return false;
        // Sidecar is additive: do not consume mutation-WAL inject fails
        // or the append-fail SLO (those stay mutation-record only).
        const auto n = std::fwrite(&rec, 1, sizeof(rec), typed_fp.get());
        if (n != sizeof(rec))
            return false;
        typed_bytes += sizeof(rec);
        ++typed_unflushed;
        if (typed_unflushed >= kFlushEvery) {
            std::fflush(typed_fp.get());
            typed_unflushed = 0;
        }
        g_audit_wal_metrics().typed_summary_wal_persisted_total.fetch_add(
            1, std::memory_order_relaxed);
        g_audit_wal_metrics().audit_wal_bytes_written.fetch_add(sizeof(rec),
                                                                std::memory_order_relaxed);
        return true;
    }

    static std::vector<TypedSummaryWalRecord> read_typed_segment_fp(std::FILE* fp) noexcept {
        std::vector<TypedSummaryWalRecord> out;
        if (fp == nullptr)
            return out;
        char magic[8]{};
        if (std::fread(magic, 1, 8, fp) != 8 || std::memcmp(magic, kTypedSummaryWalMagic, 8) != 0) {
            return out;
        }
        std::uint32_t ver = 0;
        if (std::fread(&ver, sizeof(ver), 1, fp) != 1 || ver != kTypedSummaryWalVersion) {
            return out;
        }
        TypedSummaryWalRecord rec{};
        while (std::fread(&rec, 1, sizeof(rec), fp) == sizeof(rec))
            out.push_back(rec);
        return out;
    }

    static std::vector<TypedSummaryWalRecord>
    read_typed_segment_file(const std::string& path) noexcept {
        const unique_file f = open_file(path.c_str(), "rb");
        return read_typed_segment_fp(f.get());
    }

    [[nodiscard]] std::vector<TypedSummaryWalRecord>
    read_typed_segment_anchored(int dirfd, const std::string& leaf) noexcept {
        const unique_file f = ::aura::core::open_file_at(dirfd, leaf.c_str(), "rb");
        return read_typed_segment_fp(f.get());
    }

    // Issue #3242: current + prior rotate segments. Disabled / mid==0 → nullopt.
    // Issue #3338: production durable callers pass wal_mid_lookup_segments().
    // Explicit max_segments=2 stays #3205/#3242-compatible.
    [[nodiscard]] std::optional<TypedSummaryWalRecord>
    find_recent_typed_summary_by_mid(std::uint64_t mid, std::uint32_t max_segments = 2) noexcept {
        if (mid == 0 || !enabled || max_segments == 0)
            return std::nullopt;
        std::scoped_lock<std::mutex> lock(mtx);
        if (!enabled || dir.empty())
            return std::nullopt;
        if (typed_fp)
            std::fflush(typed_fp.get());
        namespace fs = std::filesystem;
        const std::uint32_t n = std::min(max_segments, segment_index + 1);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto seg = segment_index - i;
            const std::string leaf = "typed-summary-" + std::to_string(seg) + ".wal";
            const auto path = (fs::path(dir) / leaf).string();
            auto recs = anchor_fd_ >= 0 ? read_typed_segment_anchored(anchor_fd_, leaf)
                                        : read_typed_segment_file(path);
            for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
                if (it->mutation_id == mid)
                    return *it;
            }
        }
        return std::nullopt;
    }

    // Issue #3205: fallback mid point-query (SE WAL preferred). Current
    // segment + prior rotate segments. Disabled / mid==0 → nullopt.
    // Issue #3338: production durable callers pass wal_mid_lookup_segments().
    [[nodiscard]] std::optional<AuditWalRecord>
    find_recent_by_provenance_mutation_id(std::uint64_t mid,
                                          std::uint32_t max_segments = 2) noexcept {
        if (mid == 0 || !enabled || max_segments == 0)
            return std::nullopt;
        std::scoped_lock<std::mutex> lock(mtx);
        if (!enabled || dir.empty())
            return std::nullopt;
        if (fp)
            std::fflush(fp.get());
        namespace fs = std::filesystem;
        const std::uint32_t n = std::min(max_segments, segment_index + 1);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto seg = segment_index - i;
            const std::string leaf = "audit-" + std::to_string(seg) + ".wal";
            const auto path = (fs::path(dir) / leaf).string();
            auto recs =
                anchor_fd_ >= 0 ? read_segment_anchored(anchor_fd_, leaf) : read_segment_file(path);
            for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
                if (it->provenance_mutation_id == mid)
                    return *it;
            }
        }
        return std::nullopt;
    }

    // Issue #3970: production/Full explicit-mid continuation past the
    // cheap wal_mid_lookup_segments() window. Wrappers call find_recent_*
    // with kWalFullScanAllSegments and do not hold mtx (find_recent_*
    // takes it). Disabled / mid==0 → nullopt, no I/O.
    [[nodiscard]] std::optional<TypedSummaryWalRecord>
    find_typed_summary_by_mid_scan_all_segments(std::uint64_t mid) noexcept {
        return find_recent_typed_summary_by_mid(mid,
                                                ::aura::core::wal_slo::kWalFullScanAllSegments);
    }

    [[nodiscard]] std::optional<AuditWalRecord>
    find_by_provenance_mutation_id_scan_all_segments(std::uint64_t mid) noexcept {
        return find_recent_by_provenance_mutation_id(
            mid, ::aura::core::wal_slo::kWalFullScanAllSegments);
    }

    static std::vector<AuditWalRecord> read_segment_fp(std::FILE* fp) noexcept {
        std::vector<AuditWalRecord> out;
        if (fp == nullptr)
            return out;
        char magic[8]{};
        if (std::fread(magic, 1, 8, fp) != 8 || std::memcmp(magic, kAuditWalMagic, 8) != 0) {
            return out;
        }
        std::uint32_t ver = 0;
        if (std::fread(&ver, sizeof(ver), 1, fp) != 1 || ver != kAuditWalVersion) {
            return out;
        }
        // Issue #3465: version stays 1. Size is selected from reserved0 of
        // the first record — marker means reason tail is present; missing
        // tail (old segments) is left empty → wal-replay-legacy.
        std::uint16_t marker = 0;
        const auto data_start = std::ftell(fp);
        if (data_start >= 0 &&
            std::fseek(fp, data_start + static_cast<long>(kAuditWalReserved0Offset), SEEK_SET) == 0)
            (void)!std::fread(&marker, sizeof(marker), 1, fp); // short read OK; marker stays 0
        if (data_start >= 0)
            (void)std::fseek(fp, data_start, SEEK_SET);
        const bool has_reason_tail = marker == kAuditWalReasonTailMarker;
        const std::size_t rec_size =
            has_reason_tail ? sizeof(AuditWalRecord) : kAuditWalRecordV1Size;
        AuditWalRecord rec{};
        while (std::fread(&rec, 1, rec_size, fp) == rec_size) {
            if (!has_reason_tail)
                rec.reason[0] = '\0';
            out.push_back(rec);
            rec = AuditWalRecord{};
        }
        return out;
    }

    static std::vector<AuditWalRecord> read_segment_file(const std::string& path) noexcept {
        const unique_file f = open_file(path.c_str(), "rb");
        return read_segment_fp(f.get());
    }

    [[nodiscard]] std::vector<AuditWalRecord>
    read_segment_anchored(int dirfd, const std::string& leaf) noexcept {
        const unique_file f = ::aura::core::open_file_at(dirfd, leaf.c_str(), "rb");
        return read_segment_fp(f.get());
    }

    void set_rotate_bytes(std::uint64_t n) noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        if (n >= sizeof(AuditWalRecord) * 4)
            rotate_bytes = n;
    }

    void clear_for_test() noexcept {
        disable();
        auto& m = g_audit_wal_metrics();
        m.audit_record_persisted_total.store(0, std::memory_order_relaxed);
        m.audit_wal_replay_count.store(0, std::memory_order_relaxed);
        m.audit_crash_recovery_success.store(0, std::memory_order_relaxed);
        m.audit_wal_append_fail_total.store(0, std::memory_order_relaxed);
        m.audit_wal_rotate_total.store(0, std::memory_order_relaxed);
        m.audit_wal_bytes_written.store(0, std::memory_order_relaxed);
        m.audit_wal_enabled.store(0, std::memory_order_relaxed);
        m.audit_wal_segments.store(0, std::memory_order_relaxed);
        m.audit_wal_forced_by_multi_tenant_total.store(0, std::memory_order_relaxed);
        m.audit_wal_forced_by_restricted_total.store(0, std::memory_order_relaxed);
        m.audit_wal_using_default_dir.store(0, std::memory_order_relaxed);
        m.typed_summary_wal_persisted_total.store(0, std::memory_order_relaxed);
        m.audit_wal_segment_prune_total.store(0, std::memory_order_relaxed);
        m.force_wal_enable_fail_total.store(0, std::memory_order_relaxed);
        ::aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
        last_seq_persisted = 0;
        segment_index = 0;
        current_bytes = 0;
        rotate_open_fail_ = false;
        // Issue #4520: reset the full writer state — a stale tiny
        // rotate_bytes from a prior test used to leak into the next one,
        // which now also drags default retention pruning along.
        rotate_bytes = kDefaultRotateBytes;
        typed_bytes = 0;
        pruned_upto_ = 0;
    }
};

// Issue #2150: resolve WAL directory.
//   AURA_MUTATION_AUDIT_WAL → AURA_PERSIST_DIR → $TMPDIR/aura-audit-<euid> (default, #4907).
// Explicit env always wins over the default dir (AC4).
[[nodiscard]] inline std::string
resolve_mutation_audit_wal_dir(bool* used_default = nullptr) noexcept {
    if (used_default)
        *used_default = false;
    const char* wal = ::aura::config::raw(::aura::config::Key::AURA_MUTATION_AUDIT_WAL);
    if (wal && *wal)
        return std::string(wal);
    const char* persist = ::aura::config::raw(::aura::config::Key::AURA_PERSIST_DIR);
    if (persist && *persist)
        return std::string(persist);
    const char* tmp = std::getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = std::getenv("TMP");
    if (!tmp || !*tmp)
        tmp = "/tmp";
    if (used_default)
        *used_default = true;
    // Issue #4907: per-user default. A shared $TMPDIR/aura-audit owned by
    // another user (or an earlier root container) made every mutation of a
    // fresh install fail closed with security-schedule:wal-enable-failed.
    return std::string(tmp) + "/aura-audit-" + std::to_string(::geteuid());
}

inline MutationAuditWal& g_mutation_audit_wal() noexcept {
    static MutationAuditWal w;
    return w;
}

inline void reset_audit_wal_for_test() noexcept {
    g_mutation_audit_wal().clear_for_test();
}

struct AuditWalStatsSnapshot {
    std::uint64_t persisted = 0;
    std::uint64_t replay_count = 0;
    std::uint64_t crash_recovery_success = 0;
    std::uint64_t append_fail = 0;
    std::uint64_t rotate_total = 0;
    std::uint64_t bytes_written = 0;
    std::uint64_t enabled = 0;
    std::uint64_t segments = 0;
    std::uint64_t last_seq = 0;
    int phase = kAuditWalPhase;
    int issue = kAuditWalIssue;
    // Issue #2150
    std::uint64_t forced_by_multi_tenant = 0;
    std::uint64_t forced_by_restricted = 0;
    std::uint64_t using_default_dir = 0;
    // Issue #3242: sidecar persist (struct end).
    std::uint64_t typed_summary_persisted = 0;
    // Issue #3338: prune count (struct end).
    std::uint64_t segment_prune_total = 0;
    // Issue #4005: force_wal pair enable-miss (struct end).
    std::uint64_t force_wal_enable_fail_total = 0;
};

[[nodiscard]] inline AuditWalStatsSnapshot snapshot_audit_wal_stats() noexcept {
    auto& m = g_audit_wal_metrics();
    auto& w = g_mutation_audit_wal();
    return AuditWalStatsSnapshot{
        m.audit_record_persisted_total.load(std::memory_order_relaxed),
        m.audit_wal_replay_count.load(std::memory_order_relaxed),
        m.audit_crash_recovery_success.load(std::memory_order_relaxed),
        m.audit_wal_append_fail_total.load(std::memory_order_relaxed),
        m.audit_wal_rotate_total.load(std::memory_order_relaxed),
        m.audit_wal_bytes_written.load(std::memory_order_relaxed),
        m.audit_wal_enabled.load(std::memory_order_relaxed),
        m.audit_wal_segments.load(std::memory_order_relaxed),
        w.last_seq_persisted,
        kAuditWalPhase,
        kAuditWalIssue,
        m.audit_wal_forced_by_multi_tenant_total.load(std::memory_order_relaxed),
        m.audit_wal_forced_by_restricted_total.load(std::memory_order_relaxed),
        m.audit_wal_using_default_dir.load(std::memory_order_relaxed),
        m.typed_summary_wal_persisted_total.load(std::memory_order_relaxed),
        m.audit_wal_segment_prune_total.load(std::memory_order_relaxed),
        m.force_wal_enable_fail_total.load(std::memory_order_relaxed),
    };
}

// Helper: fill disk record from ring-like fields.
inline AuditWalRecord make_record(std::uint64_t seq, std::uint64_t timestamp_ms,
                                  std::int64_t fiber_id, std::uint32_t nodes_changed,
                                  std::uint32_t epoch_delta, std::uint32_t target_node,
                                  std::string_view op, std::uint16_t effect_bits,
                                  std::uint64_t tenant_id, std::uint64_t provenance_mutation_id,
                                  std::uint64_t epoch, bool effect_denied,
                                  std::string_view reason = {}) noexcept {
    AuditWalRecord r{};
    r.seq = seq;
    r.timestamp_ms = timestamp_ms;
    r.fiber_id = fiber_id;
    r.nodes_changed = nodes_changed;
    r.epoch_delta = epoch_delta;
    r.target_node = target_node;
    const auto n = std::min(op.size(), sizeof(r.op) - 1);
    std::memcpy(r.op, op.data(), n);
    r.op[n] = '\0';
    r.effect_bits = effect_bits;
    r.reserved0 = kAuditWalReasonTailMarker;
    r.tenant_id = tenant_id;
    r.provenance_mutation_id = provenance_mutation_id;
    r.epoch = epoch;
    r.effect_denied = effect_denied ? 1 : 0;
    if (!reason.empty()) {
        const auto rn = std::min(reason.size(), sizeof(r.reason) - 1);
        std::memcpy(r.reason, reason.data(), rn);
        r.reason[rn] = '\0';
    }
    return r;
}

} // namespace aura::core::audit_wal

#endif // AURA_CORE_MUTATION_AUDIT_WAL_HH
