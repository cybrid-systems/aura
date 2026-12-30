#include "core/scale_constants.hh"
// ──────────────────────────────────────────────────────────────
//  channel.cpp — incremental channel commit/read (#5125)
// ──────────────────────────────────────────────────────────────
#include "bus/channel.hh"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace aura::bus {
namespace {

    constexpr std::uint64_t kNoEntry = ~0ull;

    // Issue #5503: the directory is peer-writable. Every entry read on the
    // way must be sane for its own declared kind, and the target entry too;
    // otherwise a peer could repoint a channel outside the mapping.
    std::uint64_t find_entry_offset(std::span<const std::byte> image, SectionKind kind) {
        const ImageHeader h = load_header(image);
        if (h.section_count > ::aura::scale::kBits64 || h.section_dir_off < kImageHeaderSize ||
            h.section_dir_off % 8 != 0 || h.section_dir_off > image.size())
            return kNoEntry;
        const std::uint64_t dir_bytes =
            static_cast<std::uint64_t>(h.section_count) * sizeof(SectionEntry);
        if (dir_bytes > image.size() - h.section_dir_off)
            return kNoEntry;
        for (std::uint32_t i = 0; i < h.section_count; ++i) {
            const std::uint64_t at =
                h.section_dir_off + static_cast<std::uint64_t>(i) * sizeof(SectionEntry);
            if (at + sizeof(SectionEntry) > image.size())
                return kNoEntry;
            const SectionEntry e = load_entry_at(image, at);
            if (e.kind <= static_cast<std::uint32_t>(SectionKind::Tasks)) {
                if (!section_entry_sane_for(image, static_cast<SectionKind>(e.kind), e))
                    return kNoEntry;
            } else if (!section_entry_sane(image, e)) {
                return kNoEntry;
            }
            if (e.kind == static_cast<std::uint32_t>(kind))
                return at;
        }
        return kNoEntry;
    }

    std::uint64_t fnv_bytes(std::span<const std::byte> image, std::uint64_t off,
                            std::uint64_t len) {
        std::uint64_t hash = 14695981039346656037ull;
        for (std::uint64_t i = 0; i < len; ++i) {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(image[off + i]));
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // #5425: continue an FNV-1a state over the appended bytes. FNV-1a is
    // a streaming hash: fnv(prefix||suffix) == continue(suffix, fnv(prefix)),
    // so a channel commit touches only the new records instead of the
    // whole section.
    std::uint64_t fnv_continue(std::span<const std::byte> image, std::uint64_t off,
                               std::uint64_t len, std::uint64_t hash) {
        for (std::uint64_t i = 0; i < len; ++i) {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(image[off + i]));
            hash *= 1099511628211ull;
        }
        return hash;
    }

    template <typename T> T load_at(std::span<const std::byte> image, std::uint64_t off) {
        T v{};
        std::memcpy(&v, image.data() + off, sizeof(T));
        return v;
    }

    bool validate_records(std::span<const std::byte> image, Channel channel, std::uint64_t offset,
                          std::uint64_t bytes, std::uint64_t prior_count, std::string* why) {
        const auto fail = [&](const char* text) {
            if (why)
                *why = text;
            return false;
        };
        // The section's element size governs the stride: a v1 image
        // (48-byte worldlines) stays readable after the #5379 tail was
        // appended to the record type; the prefix is all a v1 record has.
        std::uint64_t element = expected_element_size(section_for(channel));
        const std::uint64_t entry_at = find_entry_offset(image, section_for(channel));
        if (entry_at != kNoEntry) {
            const SectionEntry se = load_entry_at(image, entry_at);
            if (se.element_size != 0)
                element = se.element_size;
        }
        if (element == 0 || bytes % element != 0)
            return fail("channel payload is not a whole number of records");
        const std::uint64_t records = bytes / element;
        for (std::uint64_t i = 0; i < records; ++i) {
            const std::uint64_t at = offset + i * element;
            switch (channel) {
                case Channel::Metrics: {
                    const MetricRecord m = load_at<MetricRecord>(image, at);
                    if ((m.value >> ::aura::scale::kSixtyThree) != 0)
                        return fail("metric value carries bit 63");
                    if (m.key_sym != kImageNoIndex &&
                        (m.key_sym >> ::aura::scale::kSixtyThree) != 0)
                        return fail("metric key carries bit 63");
                    break;
                }
                case Channel::Cct: {
                    const CctRecord c = load_at<CctRecord>(image, at);
                    if ((c.mid_lo >> ::aura::scale::kSixtyTwo) != 0)
                        return fail("CCT mid carries bits above the low 62");
                    if (c.parent != kImageNoParent && c.parent >= prior_count + i)
                        return fail("CCT parent does not point backwards");
                    break;
                }
                case Channel::Patches: {
                    const PatchRecord p = load_at<PatchRecord>(image, at);
                    if ((p.new_value >> ::aura::scale::kSixtyThree) != 0)
                        return fail("patch value carries bit 63");
                    // The index invariant validate_image enforces on attach:
                    // reject at publish, never commit a record that would
                    // fail the next peer's validation (#5128 persistent image).
                    if (p.node != kImageNoIndex) {
                        const std::uint64_t nat = find_entry_offset(image, SectionKind::Nodes);
                        if (nat == kNoEntry)
                            return fail("patch node outside the node section");
                        const SectionEntry ne = load_entry_at(image, nat);
                        if (p.node >= ne.count)
                            return fail("patch node outside the node section");
                    }
                    break;
                }
                case Channel::Worldlines: {
                    WorldlineRecord w{};
                    std::memcpy(&w, image.data() + at, std::min<std::uint64_t>(element, sizeof(w)));
                    if (w.state > static_cast<std::uint8_t>(WorldlineState::Canary))
                        return fail("worldline state outside the domain");
                    if (w.constraint_result > static_cast<std::uint8_t>(ConstraintResult::Fail))
                        return fail("worldline constraint result outside the domain");
                    if (w.parent != kImageNoParent && w.parent >= prior_count + i)
                        return fail("worldline parent does not point backwards");
                    break;
                }
                case Channel::Nodes:
                    // Children/siblings may be committed in the same batch;
                    // attach validates bounds, the producer bounds the batch.
                    break;
                case Channel::Tasks: {
                    TaskRecord t{};
                    std::memcpy(&t, image.data() + at, std::min<std::uint64_t>(element, sizeof(t)));
                    if (t.task_id == 0)
                        return fail("task record has no task id");
                    if (t.kind > static_cast<std::uint64_t>(TaskEventKind::Update))
                        return fail("task event kind outside the domain");
                    if (t.parent != 0 && t.parent >= t.task_id)
                        return fail("task parent does not point to an earlier task");
                    break;
                }
            }
        }
        return true;
    }

} // namespace

SectionKind section_for(Channel channel) {
    switch (channel) {
        case Channel::Metrics:
            return SectionKind::Metrics;
        case Channel::Cct:
            return SectionKind::Cct;
        case Channel::Patches:
            return SectionKind::Patches;
        case Channel::Worldlines:
            return SectionKind::Worldlines;
        case Channel::Nodes:
            return SectionKind::Nodes;
        case Channel::Tasks:
            return SectionKind::Tasks;
    }
    return SectionKind::Metrics;
}

bool channel_view(std::span<const std::byte> image, Channel channel, ChannelView* out) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto g0 = load_committed_gen(image, std::memory_order_acquire);
        if ((g0 & 1u) != 0u)
            continue;
        const std::uint64_t at = find_entry_offset(image, section_for(channel));
        if (at == kNoEntry)
            return false;
        const SectionEntry e = load_entry_at(image, at);
        // Issue #5503: re-check right before publishing the view - a writable
        // peer can rewrite the entry between the directory walk and this copy.
        if (!section_entry_sane_for(image, section_for(channel), e))
            return false;
        if (!verify_stable_gen(image, g0))
            continue;
        out->generation = e.generation;
        out->count = e.count;
        out->offset = e.offset;
        out->length = e.length;
        out->element_size = e.element_size;
        return true;
    }
    return false;
}

bool channel_reserve(std::span<std::byte> image, Channel channel, std::uint64_t bytes,
                     std::uint64_t* offset, std::string* why) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto g0 = load_committed_gen(image, std::memory_order_acquire);
        if ((g0 & 1u) != 0u)
            continue;
        const std::uint64_t at = find_entry_offset(image, section_for(channel));
        if (at == kNoEntry) {
            if (why)
                *why = "channel section is missing";
            return false;
        }
        const SectionEntry e = load_entry_at(image, at);
        if (!section_entry_sane_for(image, section_for(channel), e)) {
            if (why)
                *why = "corrupt channel directory";
            return false;
        }
        if (bytes == 0) {
            if (why)
                *why = "empty reservation";
            return false;
        }
        if (e.length > e.capacity || bytes > e.capacity - e.length) {
            if (why)
                *why = "channel capacity exhausted";
            return false;
        }
        if (!verify_stable_gen(image, g0))
            continue;
        *offset = e.offset + e.length;
        return true;
    }
    if (why)
        *why = "generation changed while reserving";
    return false;
}

bool channel_commit(std::span<std::byte> image, Channel channel, std::uint64_t offset,
                    std::uint64_t bytes, std::uint64_t* generation, std::string* why) {
    ImageWriteGuard guard(image);
    if (!guard.active()) {
        if (why)
            *why = "image header is missing";
        return false;
    }
    const std::uint64_t at = find_entry_offset(image, section_for(channel));
    if (at == kNoEntry) {
        if (why)
            *why = "channel section is missing";
        return false;
    }
    SectionEntry e = load_entry_at(image, at);
    if (!section_entry_sane_for(image, section_for(channel), e)) {
        if (why)
            *why = "corrupt channel directory";
        return false;
    }
    if (offset != e.offset + e.length) {
        if (why)
            *why = "publish offset is not the committed tail";
        return false;
    }
    // Stride follows the section (v1 images keep 48-byte worldlines).
    const std::uint64_t element =
        e.element_size != 0 ? e.element_size : expected_element_size(section_for(channel));
    if (bytes == 0 || element == 0 || bytes % element != 0) {
        if (why)
            *why = "publish length is not whole records";
        return false;
    }
    if (e.length > e.capacity || bytes > e.capacity - e.length) {
        if (why)
            *why = "publish exceeds the reserved capacity";
        return false;
    }
    if (!validate_records(image, channel, offset, bytes, e.count, why))
        return false;

    const std::uint64_t next_gen = guard.next_generation();
    const std::uint64_t old_length = e.length;
    e.length += bytes;
    e.count += static_cast<std::uint32_t>(bytes / element);
    // #5425: commit is append-only, so the section digest continues from
    // the previous state over the newly appended bytes. A zero digest on
    // a non-empty section (a legacy/foreign builder) falls back to one
    // full recompute; the steady state is O(bytes) per commit, not O(N).
    const std::uint64_t prefix_digest =
        (old_length == 0 || e.digest == 0) ? fnv_bytes(image, e.offset, old_length) : e.digest;
    e.digest = fnv_continue(image, offset, bytes, prefix_digest);
    e.generation = next_gen;
    store_entry_at(image, at, e);
    guard.commit();
    *generation = next_gen;
    return true;
}

bool channel_read(std::span<const std::byte> image, Channel channel, ChannelCursor* cursor,
                  std::span<const std::byte>* records, bool* snapshot, std::string* why) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto g0 = load_committed_gen(image, std::memory_order_acquire);
        if ((g0 & 1u) != 0u)
            continue;
        const std::uint64_t at = find_entry_offset(image, section_for(channel));
        if (at == kNoEntry) {
            if (why)
                *why = "channel section is missing";
            return false;
        }
        const SectionEntry e = load_entry_at(image, at);
        if (!section_entry_sane_for(image, section_for(channel), e)) {
            if (why)
                *why = "corrupt channel directory";
            return false;
        }
        if (e.generation > g0)
            continue;
        // #5385: same rule as the CatchUp control path — generations are
        // image-global, so a cursor at or below the section generation with
        // a fitting count slices the append-only channel; ahead of either
        // forces the full snapshot.
        const bool rebuild = (cursor->generation == 0 && cursor->count == 0) ||
                             cursor->generation > e.generation || cursor->count > e.count;
        const std::uint64_t from_count = rebuild ? 0 : cursor->count;
        const std::uint64_t from = e.offset + from_count * e.element_size;
        const std::uint64_t len = (e.count - from_count) * e.element_size;
        if (!verify_stable_gen(image, g0))
            continue;
        *records = {static_cast<const std::byte*>(image.data()) + from,
                    static_cast<std::size_t>(len)};
        *snapshot = rebuild;
        cursor->generation = e.generation;
        cursor->count = e.count;
        return true;
    }
    if (why)
        *why = "generation changed while reading";
    return false;
}

} // namespace aura::bus
