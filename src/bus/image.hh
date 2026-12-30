#include "core/scale_constants.hh"
// ──────────────────────────────────────────────────────────────
//  image.hh — relocatable bus image reader/validator (#5122)
//
//  Header + section directory + fixed-width record traversal. Every
//  read is bounds-checked; an image is untrusted input even from the
//  same uid. No allocation and no auto_serialize on the read path.
// ──────────────────────────────────────────────────────────────
#ifndef AURA_BUS_IMAGE_HH
#define AURA_BUS_IMAGE_HH

#include "bus/image_format.hh"

#include "core/atomic_fence_port.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <thread>

namespace aura::bus {

// Issue #6350: committed_gen is a shared-memory seqlock word. The header is
// written once at build time except committed_gen; directory entries are
// updated word-wise with atomic_ref so peers never race or tear. Odd =
// writer holds the commit section; even = stable.
inline std::uint64_t* committed_gen_ptr(std::span<const std::byte> image) noexcept {
    return reinterpret_cast<std::uint64_t*>(const_cast<std::byte*>(image.data()) +
                                            offsetof(ImageHeader, committed_gen));
}

inline std::uint64_t load_committed_gen(std::span<const std::byte> image,
                                        std::memory_order order) noexcept {
    if (image.size() < offsetof(ImageHeader, committed_gen) + sizeof(std::uint64_t))
        return 0;
    return std::atomic_ref<std::uint64_t>(*committed_gen_ptr(image)).load(order);
}

inline void store_committed_gen(std::span<std::byte> image, std::uint64_t gen,
                                std::memory_order order) noexcept {
    if (image.size() < offsetof(ImageHeader, committed_gen) + sizeof(std::uint64_t))
        return;
    std::atomic_ref<std::uint64_t>(*committed_gen_ptr(image)).store(gen, order);
}

static_assert(sizeof(SectionEntry) % sizeof(std::uint64_t) == 0);
inline constexpr std::size_t kSectionEntryWords = sizeof(SectionEntry) / sizeof(std::uint64_t);

inline SectionEntry load_section_entry_at(const std::byte* p) noexcept {
    SectionEntry e{};
    auto* dst = reinterpret_cast<std::byte*>(&e);
    for (std::size_t i = 0; i < kSectionEntryWords; ++i) {
        const auto* word = reinterpret_cast<const std::uint64_t*>(p) + i;
        const std::uint64_t v = std::atomic_ref<std::uint64_t>(*const_cast<std::uint64_t*>(word))
                                    .load(std::memory_order_relaxed);
        std::memcpy(dst + i * sizeof(std::uint64_t), &v, sizeof(v));
    }
    return e;
}

inline void store_section_entry_at(std::byte* p, const SectionEntry& e) noexcept {
    const auto* src = reinterpret_cast<const std::byte*>(&e);
    for (std::size_t i = 0; i < kSectionEntryWords; ++i) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + i * sizeof(std::uint64_t), sizeof(v));
        auto* word = reinterpret_cast<std::uint64_t*>(p) + i;
        std::atomic_ref<std::uint64_t>(*word).store(v, std::memory_order_relaxed);
    }
}

inline SectionEntry load_entry_at(std::span<const std::byte> image, std::uint64_t at) noexcept {
    if (at + sizeof(SectionEntry) > image.size())
        return {};
    return load_section_entry_at(image.data() + at);
}

inline void store_entry_at(std::span<std::byte> image, std::uint64_t at,
                           const SectionEntry& e) noexcept {
    if (at + sizeof(SectionEntry) > image.size())
        return;
    store_section_entry_at(image.data() + at, e);
}

inline bool verify_stable_gen(std::span<const std::byte> image, std::uint64_t g0) noexcept {
    aura::util::thread_fence(std::memory_order_acquire);
    return load_committed_gen(image, std::memory_order_relaxed) == g0;
}

// Issue #6350: odd-phase claim for multi-writer shared images. CAS even->odd
// serializes writers across threads/processes; the release fence orders all
// payload and directory writes after the odd marker; commit/rollback publish
// the closing even generation with release.
class ImageWriteGuard {
public:
    explicit ImageWriteGuard(std::span<std::byte> image) noexcept
        : image_(image) {
        if (image_.size() < sizeof(ImageHeader))
            return;
        auto gen = std::atomic_ref<std::uint64_t>(*committed_gen_ptr(image_));
        std::uint64_t s = gen.load(std::memory_order_relaxed);
        for (;;) {
            if ((s & 1u) != 0u) {
                std::this_thread::yield();
                s = gen.load(std::memory_order_relaxed);
                continue;
            }
            if (gen.compare_exchange_weak(s, s + 1u, std::memory_order_acq_rel,
                                          std::memory_order_relaxed))
                break;
        }
        gen_ = s;
        active_ = true;
        aura::util::thread_fence(std::memory_order_release);
    }
    ~ImageWriteGuard() { rollback(); }
    ImageWriteGuard(const ImageWriteGuard&) = delete;
    ImageWriteGuard& operator=(const ImageWriteGuard&) = delete;

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] std::uint64_t next_generation() const noexcept { return gen_ + 2u; }
    void commit() noexcept {
        if (!active_)
            return;
        store_committed_gen(image_, gen_ + 2u, std::memory_order_release);
        active_ = false;
    }
    void rollback() noexcept {
        if (!active_)
            return;
        store_committed_gen(image_, gen_, std::memory_order_release);
        active_ = false;
    }

private:
    std::span<std::byte> image_;
    std::uint64_t gen_ = 0;
    bool active_ = false;
};

enum class ImageStatus {
    Ok = 0,
    Truncated,
    BadMagic,
    BadEndian,
    BadHeader,
    BadSize,
    BadAbi,
    BadSchema,
    BadGeneration,
    BadDirectory,
    BadSection,
    BadBounds,
    BadAlignment,
    BadElementSize,
    BadFingerprint,
    BadImmediate,
    BadIndex,
    BadCycle,
    BadVisitLimit,
    BadDuplicateSection,
    BadDigest,
};

struct ImageCheck {
    ImageStatus status = ImageStatus::Ok;
    const char* detail = "";

    [[nodiscard]] bool ok() const noexcept { return status == ImageStatus::Ok; }
};

inline constexpr std::string_view image_status_name(ImageStatus s) {
    switch (s) {
        case ImageStatus::Ok:
            return "ok";
        case ImageStatus::Truncated:
            return "truncated";
        case ImageStatus::BadMagic:
            return "bad-magic";
        case ImageStatus::BadEndian:
            return "bad-endian";
        case ImageStatus::BadHeader:
            return "bad-header";
        case ImageStatus::BadSize:
            return "bad-size";
        case ImageStatus::BadAbi:
            return "bad-abi";
        case ImageStatus::BadSchema:
            return "bad-schema";
        case ImageStatus::BadGeneration:
            return "bad-generation";
        case ImageStatus::BadDirectory:
            return "bad-directory";
        case ImageStatus::BadSection:
            return "bad-section";
        case ImageStatus::BadBounds:
            return "bad-bounds";
        case ImageStatus::BadAlignment:
            return "bad-alignment";
        case ImageStatus::BadElementSize:
            return "bad-element-size";
        case ImageStatus::BadFingerprint:
            return "bad-fingerprint";
        case ImageStatus::BadImmediate:
            return "bad-immediate";
        case ImageStatus::BadIndex:
            return "bad-index";
        case ImageStatus::BadCycle:
            return "bad-cycle";
        case ImageStatus::BadVisitLimit:
            return "bad-visit-limit";
        case ImageStatus::BadDuplicateSection:
            return "bad-duplicate-section";
        case ImageStatus::BadDigest:
            return "bad-digest";
    }
    return "unknown";
}

inline ImageHeader load_header(std::span<const std::byte> image) {
    ImageHeader h{};
    if (image.size() >= sizeof(ImageHeader)) {
        constexpr std::size_t kGenOff = offsetof(ImageHeader, committed_gen);
        // Copy the immutable header fields around the atomically-updated
        // committed_gen word so concurrent commits cannot tear the header.
        std::memcpy(&h, image.data(), kGenOff);
        h.committed_gen = load_committed_gen(image, std::memory_order_acquire);
        std::memcpy(reinterpret_cast<std::byte*>(&h) + kGenOff + sizeof(std::uint64_t),
                    image.data() + kGenOff + sizeof(std::uint64_t),
                    sizeof(ImageHeader) - kGenOff - sizeof(std::uint64_t));
    }
    return h;
}

// Issue #5503: the section directory lives in shared, peer-writable memory.
// validate_image is authoritative at handshake/attach, but a writable peer
// can rewrite an entry afterwards; every lookup re-checks what it read.
inline bool section_entry_sane(std::span<const std::byte> image, const SectionEntry& e) {
    if (e.offset < kImageHeaderSize || e.offset % 8 != 0)
        return false;
    if (e.length > e.capacity)
        return false;
    if (e.offset > image.size() || e.capacity > image.size() - e.offset)
        return false;
    if (e.element_size == 0 || e.count > kImageMaxRecords)
        return false;
    // A count that needs more bytes than the committed length is a forged
    // entry: every walker indexes records by count.
    if (static_cast<std::uint64_t>(e.count) > e.length / e.element_size)
        return false;
    return true;
}

// The kind-specific half: the stride must at least cover the record type
// (a v1 worldline keeps the frozen 48-byte prefix), and a record section's
// count must be exactly its committed length over that stride.
inline bool section_entry_sane_for(std::span<const std::byte> image, SectionKind kind,
                                   const SectionEntry& e) {
    if (!section_entry_sane(image, e))
        return false;
    const std::uint64_t expected = expected_element_size(kind);
    const std::uint64_t min_size = kind == SectionKind::Worldlines ? kWorldlineV1Size : expected;
    if (expected != 0 && e.element_size < min_size)
        return false;
    if (is_record_section(kind)) {
        if (e.length % e.element_size != 0 || e.count != e.length / e.element_size)
            return false;
    }
    return true;
}

inline SectionEntry load_section_entry(std::span<const std::byte> image, std::uint64_t index) {
    SectionEntry e{};
    const ImageHeader h = load_header(image);
    // Issue #5503: the directory offset and count are peer-writable. A
    // wrapped at must never read the header back as a directory entry.
    if (h.section_count > ::aura::scale::kBits64 || h.section_dir_off < kImageHeaderSize ||
        h.section_dir_off % 8 != 0 || h.section_dir_off > image.size())
        return e;
    const std::uint64_t dir_bytes =
        static_cast<std::uint64_t>(h.section_count) * sizeof(SectionEntry);
    if (dir_bytes > image.size() - h.section_dir_off || index >= h.section_count)
        return e;
    const std::uint64_t at = h.section_dir_off + index * sizeof(SectionEntry);
    if (at + sizeof(SectionEntry) <= image.size())
        e = load_section_entry_at(image.data() + at);
    return e;
}

// Locate one known section kind. Returns false when absent or when any
// entry read on the way is not sane for its own declared kind.
inline bool find_section(std::span<const std::byte> image, SectionKind kind, SectionEntry* out) {
    const ImageHeader h = load_header(image);
    if (h.section_count > ::aura::scale::kBits64)
        return false;
    for (std::uint32_t i = 0; i < h.section_count; ++i) {
        const SectionEntry e = load_section_entry(image, i);
        if (e.kind <= static_cast<std::uint32_t>(SectionKind::Tasks)) {
            if (!section_entry_sane_for(image, static_cast<SectionKind>(e.kind), e))
                return false;
        } else if (!section_entry_sane(image, e)) {
            return false;
        }
        if (e.kind == static_cast<std::uint32_t>(kind)) {
            *out = e;
            return true;
        }
    }
    return false;
}

// Walk a record section without allocating. The callback receives the
// record pointer, the section's element size and the index. The caller
// must have validated the image first.
template <typename Fn>
ImageStatus visit_section(std::span<const std::byte> image, SectionKind kind, Fn&& fn) {
    SectionEntry e{};
    if (!find_section(image, kind, &e))
        return ImageStatus::BadSection;
    if (e.element_size == 0 || e.offset > image.size() || e.length > image.size() - e.offset)
        return ImageStatus::BadBounds;
    if (e.length % e.element_size != 0)
        return ImageStatus::BadElementSize;
    const std::uint64_t count = e.count;
    if (count > kImageMaxRecords)
        return ImageStatus::BadVisitLimit;
    const std::byte* base = image.data() + e.offset;
    for (std::uint64_t i = 0; i < count; ++i)
        fn(base + i * e.element_size, e.element_size, i);
    return ImageStatus::Ok;
}

// Read one record prefix without copying the whole image.
template <typename T>
bool read_record(const std::byte* record, std::uint64_t element_size, T* out) {
    if (element_size < sizeof(T))
        return false;
    std::memcpy(out, record, sizeof(T));
    return true;
}

// #5460: a per-image validation cursor. Sections are append-only and
// commit a new generation before their length advances, so a reader that
// already validated a section prefix can continue from its digest and
// record count instead of rehashing/re-walking the whole history on every
// attach. The cache holds only fields this reader itself verified.
struct ImageDigestCache {
    struct SectionPrefix {
        bool valid = false;
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
        std::uint64_t generation = 0;
        std::uint64_t digest = 0;
        std::uint64_t count = 0;
        std::uint32_t element_size = 0;
    };
    std::array<SectionPrefix, static_cast<std::size_t>(SectionKind::Tasks) + 1> sections{};
};

// Validate every header field, directory entry, known section and
// cross-section index. Safe on an untrusted mapping of any size. When
// cache is non-null, verified section prefixes are reused and only the
// appended bytes/records are checked.
ImageCheck validate_image(std::span<const std::byte> image, ImageDigestCache* cache = nullptr);

// FNV-1a 64 over the committed prefix, for golden comparisons.
std::uint64_t committed_digest(std::span<const std::byte> image);

// Coordinator-side audit append (#5122/#5126). The audit section is
// append-only: the record lands in the reserved tail, the section and the
// header advance to the next even committed generation, and the section
// digest is recomputed. Returns false when there is no audit section, no
// room, or the sequence does not increase.
bool audit_append(std::span<std::byte> image, AuditRecord* record, std::string* why);

// Committed audit-record count (0 when the builder reserved no section).
std::uint64_t audit_count(std::span<const std::byte> image);

// #5378: source-carrier string table. The coordinator appends a UTF-8
// source text into the reserved tail of the StringTable section and
// returns its entry index; a PatchRecord with field_offset
// kPatchSourceField carries that index as new_value. Append-only, the
// section and header advance to the next even committed generation.
// Returns false when there is no string section or no room.
bool string_table_append(std::span<std::byte> image, std::string_view text, std::uint64_t* index,
                         std::string* why);
// Read one string-table entry back (bounds-checked). False when absent.
bool string_table_read(std::span<const std::byte> image, std::uint64_t index,
                       std::string_view* text);
// The digest a string table commits chains its appends in order: each
// entry's 16 bytes, then its text with the padding that aligns the next
// one. The entry array sits before the byte region, so every append
// writes inside the committed range and a digest over the physical
// bytes would be rebuilt whole each time; on the chain an append adds
// only its own bytes, and a reader that trusts the first `from_count`
// entries replays the rest from their digest. `basis` is that digest
// (the FNV basis, 14695981039346656037, for none). The entries must be
// validated already.
std::uint64_t string_table_digest(std::span<const std::byte> image, const SectionEntry& entry,
                                  std::uint64_t from_count, std::uint64_t basis);
// Patch field_offset marker: new_value is a StringTable entry index
// holding the candidate define source, not an immediate field value.
inline constexpr std::uint32_t kPatchSourceField = 0xFFFFFFF0u;

// Versioned constraint object (#5126): the coordinator writes the current
// set (header + opaque EDSL object blob) into the constraints section and
// advances the committed generation. Readers get the version and the
// blob; decoding the blob is the caller's format.
bool constraint_write(std::span<std::byte> image, std::uint64_t version,
                      std::span<const std::byte> blob, std::string* why);
bool constraint_read(std::span<const std::byte> image, std::uint64_t* version,
                     std::span<const std::byte>* blob);

} // namespace aura::bus

#endif
