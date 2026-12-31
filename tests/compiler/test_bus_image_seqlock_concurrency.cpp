// @category: unit
// @reason: Issue #6350 — the shared-memory bus image committed_gen is a
// seqlock. Writers must publish odd via CAS+fence, write directory/data,
// then release an even generation; readers must verify the generation after
// payload reads. Directory/header/gen accesses use atomic_ref so concurrent
// peers never race or tear. Cross-process writer x reader must never return
// a mixed-generation entry or out-of-bounds slice.
//
// Lives in tests/compiler/ per src/compiler parity.

#include "test_harness.hpp"

#include "bus/channel.hh"
#include "bus/image.hh"
#include "bus/image_schema.hh"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace aura::bus;

constexpr std::size_t kImageBytes = 256u * 1024u;
constexpr std::uint64_t kMetricsSlots = 512;
constexpr std::uint64_t kAuditSlots = 512;
constexpr std::uint64_t kStringCapacity = 48u * 1024u;
constexpr std::uint64_t kConstraintCapacity = 4096;

std::uint64_t fnv_bytes(const std::byte* p, std::size_t n) {
    std::uint64_t h = 14695981039346656037ull;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i]));
        h *= 1099511628211ull;
    }
    return h;
}

template <typename T> void put(std::span<std::byte> img, std::uint64_t off, const T& v) {
    std::memcpy(img.data() + off, &v, sizeof(T));
}

// Build a small but fully valid four-section image (Metrics channel, Audit,
// StringTable, Constraints) in a shared mapping.
std::span<std::byte> build_image() {
    void* base =
        ::mmap(nullptr, kImageBytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return {};
    std::memset(base, 0, kImageBytes);
    std::span<std::byte> img(static_cast<std::byte*>(base), kImageBytes);

    constexpr std::uint32_t kSections = 4;
    const std::uint64_t dir = kImageHeaderSize;
    std::uint64_t off = dir + kSections * sizeof(SectionEntry);
    auto take = [&](std::uint64_t bytes) {
        const std::uint64_t at = off;
        off = (off + bytes + 7) & ~7ull;
        return at;
    };
    const std::uint64_t metrics = take(kMetricsSlots * sizeof(MetricRecord));
    const std::uint64_t audit = take(kAuditSlots * sizeof(AuditRecord));
    const std::uint64_t constraints = take(kConstraintCapacity);
    const std::uint64_t strings = take(kStringCapacity);
    const std::uint64_t committed = (off + 7) & ~7ull;

    ImageHeader h{};
    std::memcpy(h.magic, kImageMagic, sizeof(h.magic));
    h.abi_major = kImageAbiMajor;
    h.abi_minor = kImageAbiMinor;
    h.endianness = static_cast<std::uint32_t>(kImageEndianMarker);
    h.header_len = kImageHeaderSize;
    h.image_size = img.size();
    const SchemaId id = header_schema_id();
    std::memcpy(h.schema_id, &id.a, 8);
    std::memcpy(h.schema_id + 8, &id.b, 8);
    h.layout_version = kImageLayoutVersion;
    h.committed_bytes = committed;
    h.committed_gen = 2;
    h.section_dir_off = dir;
    h.section_count = kSections;
    put(img, 0, h);

    auto entry_at = [&](std::uint32_t i) {
        return dir + static_cast<std::uint64_t>(i) * sizeof(SectionEntry);
    };
    {
        SectionEntry e{};
        e.kind = static_cast<std::uint32_t>(SectionKind::Metrics);
        e.version = 1;
        e.offset = metrics;
        e.element_size = sizeof(MetricRecord);
        e.capacity = kMetricsSlots * sizeof(MetricRecord);
        e.generation = 2;
        e.fingerprint = section_layout_fingerprint(SectionKind::Metrics);
        e.digest = 14695981039346656037ull;
        put(img, entry_at(0), e);
    }
    {
        SectionEntry e{};
        e.kind = static_cast<std::uint32_t>(SectionKind::Audit);
        e.version = 1;
        e.offset = audit;
        e.element_size = sizeof(AuditRecord);
        e.capacity = kAuditSlots * sizeof(AuditRecord);
        e.generation = 2;
        e.fingerprint = section_layout_fingerprint(SectionKind::Audit);
        e.digest = 14695981039346656037ull;
        put(img, entry_at(1), e);
    }
    {
        ConstraintSetHeader ch{};
        ch.version = 1;
        ch.object_off = sizeof(ConstraintSetHeader);
        ch.object_len = 64;
        ch.schema = 1;
        put(img, constraints, ch);
        std::memset(img.data() + constraints + sizeof(ConstraintSetHeader), 1, 64);
        SectionEntry e{};
        e.kind = static_cast<std::uint32_t>(SectionKind::Constraints);
        e.version = 1;
        e.offset = constraints;
        e.element_size = sizeof(ConstraintSetHeader);
        e.capacity = kConstraintCapacity;
        e.length = sizeof(ConstraintSetHeader) + 64;
        e.generation = 2;
        e.fingerprint = section_layout_fingerprint(SectionKind::Constraints);
        e.digest = fnv_bytes(img.data() + constraints, e.length);
        put(img, entry_at(2), e);
    }
    {
        SectionEntry e{};
        e.kind = static_cast<std::uint32_t>(SectionKind::StringTable);
        e.version = 1;
        e.offset = strings;
        e.element_size = sizeof(StringTableEntry);
        e.capacity = kStringCapacity;
        e.length = string_table_reserved(kStringCapacity);
        e.generation = 2;
        e.fingerprint = section_layout_fingerprint(SectionKind::StringTable);
        e.digest = 14695981039346656037ull;
        put(img, entry_at(3), e);
    }
    return img;
}

void publish_metrics(std::span<std::byte> img, std::uint64_t value) {
    ChannelView view{};
    if (!channel_view(img, Channel::Metrics, &view))
        return;
    const std::uint64_t offset = view.offset + view.length;
    MetricRecord m{};
    m.key_sym = kImageNoIndex;
    m.kind = 1;
    m.value = value;
    std::memcpy(img.data() + offset, &m, sizeof(m));
    std::uint64_t gen = 0;
    std::string why;
    (void)channel_commit(img, Channel::Metrics, offset, sizeof(m), &gen, &why);
}

void write_blob(std::span<std::byte> img, std::uint64_t version) {
    std::vector<std::byte> blob(64, std::byte(static_cast<unsigned char>(version & 0xFFu)));
    std::string why;
    (void)constraint_write(img, version, blob, &why);
}

void append_string(std::span<std::byte> img, const char* prefix, std::uint64_t i) {
    const std::string text = std::string(prefix) + std::to_string(i);
    std::uint64_t index = 0;
    std::string why;
    (void)string_table_append(img, text, &index, &why);
}

void append_audit(std::span<std::byte> img, std::uint64_t seq) {
    AuditRecord rec{};
    rec.seq = seq;
    rec.kind = 1;
    rec.actor = 1;
    rec.value = seq;
    std::string why;
    (void)audit_append(img, &rec, &why);
}

// ── AC1: same-process multi-thread writer x reader (TSan clean) ──
void test_same_process_concurrency() {
    std::println("\n--- #6350 AC1: same-process writer x reader ---");
    auto img = build_image();
    CHECK(!img.empty(), "AC1: image mapping created");
    CHECK(validate_image(img).ok(), "AC1: initial image validates");

    // Writers publish this once every commit is done. Readers keep going
    // until they have made a pass after that point, so a reader that the
    // scheduler has not run yet still observes the committed image instead of
    // seeing a stop flag first (the AC1 observation check must not depend on
    // reader threads being scheduled while the writers run).
    std::atomic<bool> writers_done{false};
    std::atomic<std::uint64_t> bad{0};
    std::atomic<std::uint64_t> reads{0};

    std::thread channel_writer([&]() {
        for (std::uint64_t i = 1; i <= 180; ++i) {
            publish_metrics(img, i);
            append_audit(img, i);
            write_blob(img, i);
        }
    });
    std::thread string_writer([&]() {
        for (std::uint64_t i = 1; i <= 180; ++i)
            append_string(img, "a-", i);
    });

    std::vector<std::thread> readers;
    readers.reserve(2);
    for (int t = 0; t < 2; ++t) {
        readers.emplace_back([&, t]() {
            ChannelCursor cursor{};
            for (;;) {
                const bool final_pass = writers_done.load(std::memory_order_acquire);
                std::span<const std::byte> records;
                bool snapshot = false;
                std::string why;
                if (channel_read(img, Channel::Metrics, &cursor, &records, &snapshot, &why)) {
                    reads.fetch_add(1, std::memory_order_relaxed);
                    if (records.size() % sizeof(MetricRecord) != 0)
                        bad.fetch_add(1, std::memory_order_relaxed);
                    if ((cursor.generation & 1ull) != 0)
                        bad.fetch_add(1, std::memory_order_relaxed);
                }
                for (std::uint64_t k = 0; k < 4; ++k) {
                    const std::uint64_t idx = (reads.load(std::memory_order_relaxed) + k) % 80;
                    std::string_view text;
                    if (string_table_read(img, idx, &text)) {
                        reads.fetch_add(1, std::memory_order_relaxed);
                        if (!text.starts_with("a-") && !text.starts_with("b-"))
                            bad.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                const auto ac = audit_count(img);
                if (ac > kAuditSlots)
                    bad.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t version = 0;
                std::span<const std::byte> blob;
                if (constraint_read(img, &version, &blob)) {
                    reads.fetch_add(1, std::memory_order_relaxed);
                    if (version == 0 || blob.size() != 64)
                        bad.fetch_add(1, std::memory_order_relaxed);
                    else {
                        const auto fill = static_cast<std::byte>(version & 0xFFu);
                        for (std::size_t j = 0; j < blob.size(); ++j) {
                            if (blob[j] != fill) {
                                bad.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                        }
                    }
                }
                (void)t;
                if (final_pass)
                    break;
            }
        });
    }
    channel_writer.join();
    string_writer.join();
    writers_done.store(true, std::memory_order_release);
    for (auto& th : readers)
        th.join();

    const auto check = validate_image(img);
    CHECK(check.ok(), "AC1: final image validates after concurrent commits");
    CHECK(reads.load() > 0, "AC1: readers observed committed generations");
    CHECK(bad.load() == 0, "AC1: no torn entry / out-of-bounds slice / mixed constraint blob");

    ::munmap(img.data(), img.size());
}

// ── AC2: cross-process writer x reader over a shared mapping ──
void test_cross_process_concurrency() {
    std::println("\n--- #6350 AC2: fork writer x reader ---");
    auto img = build_image();
    CHECK(!img.empty(), "AC2: shared mapping created");
    CHECK(validate_image(img).ok(), "AC2: initial image validates");

    const pid_t writer_pid = ::fork();
    CHECK(writer_pid >= 0, "AC2: fork writer");
    if (writer_pid == 0) {
        for (std::uint64_t i = 1; i <= 180; ++i) {
            publish_metrics(img, i);
            append_string(img, "a-", i);
            append_audit(img, i);
            write_blob(img, i);
        }
        _exit(0);
    }
    const pid_t string_pid = ::fork();
    CHECK(string_pid >= 0, "AC2: fork second writer");
    if (string_pid == 0) {
        for (std::uint64_t i = 1; i <= 180; ++i)
            append_string(img, "b-", i);
        _exit(0);
    }

    ChannelCursor cursor{};
    std::uint64_t iterations = 0;
    std::atomic<std::uint64_t> bad{0};
    bool done1 = false;
    bool done2 = false;
    int status1 = 0;
    int status2 = 0;
    while (!done1 || !done2) {
        if (!done1) {
            const pid_t r = ::waitpid(writer_pid, &status1, WNOHANG);
            if (r == writer_pid)
                done1 = true;
        }
        if (!done2) {
            const pid_t r = ::waitpid(string_pid, &status2, WNOHANG);
            if (r == string_pid)
                done2 = true;
        }
        std::span<const std::byte> records;
        bool snapshot = false;
        std::string why;
        if (channel_read(img, Channel::Metrics, &cursor, &records, &snapshot, &why)) {
            if (records.size() % sizeof(MetricRecord) != 0 || (cursor.generation & 1ull) != 0)
                bad.fetch_add(1, std::memory_order_relaxed);
        }
        std::string_view text;
        if (string_table_read(img, iterations % 100, &text)) {
            if (!text.starts_with("a-") && !text.starts_with("b-"))
                bad.fetch_add(1, std::memory_order_relaxed);
        }
        if (audit_count(img) > kAuditSlots)
            bad.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t version = 0;
        std::span<const std::byte> blob;
        if (constraint_read(img, &version, &blob)) {
            if (version == 0 || blob.size() != 64)
                bad.fetch_add(1, std::memory_order_relaxed);
        }
        ++iterations;
    }
    CHECK(WIFEXITED(status1) && WEXITSTATUS(status1) == 0, "AC2: primary writer exited cleanly");
    CHECK(WIFEXITED(status2) && WEXITSTATUS(status2) == 0, "AC2: string writer exited cleanly");

    const auto check = validate_image(img);
    CHECK(check.ok(), "AC2: final image validates after cross-process commits");
    CHECK(bad.load() == 0, "AC2: reader saw no mixed-generation entry or bad slice");
    CHECK(cursor.generation >= 2 && (cursor.generation & 1ull) == 0,
          "AC2: reader cursor holds a stable even generation");

    ::munmap(img.data(), img.size());
}

} // namespace

int main() {
    std::println("=== Issue #6350: bus shared-memory image seqlock ===");
    test_same_process_concurrency();
    test_cross_process_concurrency();
    std::println("test_bus_image_seqlock_concurrency: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
