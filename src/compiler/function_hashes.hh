// function_hashes.hh — Issue #6168: function-level two-level incremental
// hashes (interface vs body) shared by the JIT compile cache, the adaptive
// tier worker and the persistent mmap code cache.
//
// interface_hash covers the callable contract: base name, arity, env prefix,
// variadic flag, linear ownership contract and constant-folding constants.
// body_hash covers the complete codegen input (blocks, instructions, shape /
// escape / const metadata and string pool). A body-only change recompiles the
// target function without invalidating downstream callers.
#ifndef AURA_COMPILER_FUNCTION_HASHES_HH
#define AURA_COMPILER_FUNCTION_HASHES_HH

#include "aura_jit.h"
#include "hash_meta.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aura::compiler::jit_hash {

struct FunctionHashPair {
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
};

enum class FunctionChangeKind : std::uint8_t {
    Unchanged = 0,
    BodyOnly = 1,
    InterfaceChanged = 2,
};

[[nodiscard]] inline FunctionChangeKind classify_function_change(FunctionHashPair before,
                                                                 FunctionHashPair after) noexcept {
    if (before.interface_hash == after.interface_hash) {
        if (before.body_hash == after.body_hash)
            return FunctionChangeKind::Unchanged;
        return FunctionChangeKind::BodyOnly;
    }
    return FunctionChangeKind::InterfaceChanged;
}

inline constexpr std::uint32_t kByteMask = 0xffu;
inline constexpr std::uint32_t kU32Mask = 0xffffffffu;
inline constexpr std::uint32_t kOpConstI64 = 1;
inline constexpr std::uint32_t kOpConstF64 = 2;
inline constexpr std::uint32_t kOpConstString = 29;
inline constexpr std::uint32_t kOpConstBool = 32;
inline constexpr std::uint32_t kOpConstVoid = 33;
inline constexpr std::uint32_t kOpConstStringPoolIndex = 1;
inline constexpr unsigned kShift8 = 8;
inline constexpr unsigned kShift16 = 16;
inline constexpr unsigned kShift24 = 24;
inline constexpr unsigned kShift32 = 32;

namespace detail {
    inline void mix_bytes(std::uint64_t& hash, std::string_view bytes) noexcept {
        for (const unsigned char byte : bytes) {
            hash ^= byte;
            hash *= ::aura::compiler::hash::kFnvPrime;
        }
    }

    inline void mix_u32(std::uint64_t& hash, std::uint32_t value) noexcept {
        const unsigned char bytes[4] = {
            static_cast<unsigned char>(value & kByteMask),
            static_cast<unsigned char>((value >> kShift8) & kByteMask),
            static_cast<unsigned char>((value >> kShift16) & kByteMask),
            static_cast<unsigned char>((value >> kShift24) & kByteMask),
        };
        mix_bytes(hash, std::string_view(reinterpret_cast<const char*>(bytes), sizeof(bytes)));
    }

    inline void mix_u64(std::uint64_t& hash, std::uint64_t value) noexcept {
        mix_u32(hash, static_cast<std::uint32_t>(value & kU32Mask));
        mix_u32(hash, static_cast<std::uint32_t>(value >> kShift32));
    }

    inline std::string_view base_name(std::string_view name) noexcept {
        const auto hash_pos = name.find('#');
        return hash_pos == std::string_view::npos ? name : name.substr(0, hash_pos);
    }
} // namespace detail

[[nodiscard]] inline FunctionHashPair
compute_flat_function_hashes(const aura::jit::FlatFunction& flat_fn,
                             const std::vector<std::string>* string_pool = nullptr) noexcept {
    using ::aura::compiler::hash::kFnvOffsetBasis;
    FunctionHashPair out;
    const std::string_view raw_name =
        flat_fn.name != nullptr ? std::string_view(flat_fn.name) : std::string_view();
    const std::string_view base = detail::base_name(raw_name);
    const std::span<const aura::jit::FlatBlock> blocks(flat_fn.blocks, flat_fn.num_blocks);

    // ── interface_hash: signature + ownership contract + const summary ──
    std::uint64_t iface = kFnvOffsetBasis;
    detail::mix_bytes(iface, "AURA-FN-IFACE-v1");
    detail::mix_bytes(iface, base);
    detail::mix_u32(iface, flat_fn.arg_count);
    detail::mix_u32(iface, flat_fn.env_count);
    detail::mix_u32(iface, flat_fn.variadic ? 1u : 0u);
    detail::mix_u32(iface, flat_fn.linear_ownership_state);
    // Constant-folding summary: constant opcodes and their immediate
    // operands are visible to callers / interface consumers.
    for (const auto& blk : blocks) {
        if (blk.instructions == nullptr)
            continue;
        const std::span<const aura::jit::FlatInstruction> insts(blk.instructions,
                                                                blk.num_instructions);
        for (const auto& inst : insts) {
            switch (inst.opcode) {
                case kOpConstI64:
                case kOpConstF64:
                case kOpConstString:
                case kOpConstBool:
                case kOpConstVoid:
                    detail::mix_u32(iface, inst.opcode);
                    detail::mix_u32(iface, inst.ops[0]);
                    detail::mix_u32(iface, inst.ops[1]);
                    detail::mix_u32(iface, inst.ops[2]);
                    detail::mix_u32(iface, inst.ops[3]);
                    if (inst.opcode == kOpConstString && string_pool != nullptr &&
                        inst.ops[kOpConstStringPoolIndex] < string_pool->size()) {
                        detail::mix_bytes(iface, (*string_pool)[inst.ops[kOpConstStringPoolIndex]]);
                    }
                    break;
                default:
                    break;
            }
        }
    }
    out.interface_hash = iface == 0 ? 1u : iface;

    // ── body_hash: complete codegen input ─────────────────────────────
    std::uint64_t body = kFnvOffsetBasis;
    detail::mix_bytes(body, "AURA-FN-BODY-v1");
    detail::mix_u32(body, flat_fn.entry_block);
    detail::mix_u32(body, flat_fn.local_count);
    detail::mix_u32(body, flat_fn.arg_count);
    detail::mix_u32(body, flat_fn.num_blocks);
    detail::mix_u32(body, flat_fn.num_callees);
    detail::mix_u32(body, flat_fn.region);
    detail::mix_u32(body, flat_fn.linear_ownership_state);
    detail::mix_u32(body, flat_fn.source_marker);
    detail::mix_u32(body, flat_fn.env_count);
    detail::mix_u32(body, flat_fn.func_id_map != nullptr ? 1u : 0u);
    detail::mix_u32(body, flat_fn.const_tags != nullptr ? 1u : 0u);
    detail::mix_u32(body, flat_fn.shape_map != nullptr ? 1u : 0u);
    detail::mix_u32(body, flat_fn.escape_map != nullptr ? 1u : 0u);
    detail::mix_u32(body, flat_fn.variadic ? 1u : 0u);
    detail::mix_u32(body, flat_fn.relocatable_code ? 1u : 0u);
    detail::mix_u32(body, flat_fn.adaptive_state != nullptr ? 1u : 0u);
    detail::mix_u64(body, flat_fn.hotness_source_id);
    detail::mix_u32(body, flat_fn.hotness_define_sym);
    detail::mix_u32(body, flat_fn.hotness_source_node);
    detail::mix_u32(body, flat_fn.hotness_body_id);
    if (flat_fn.func_id_map != nullptr) {
        const std::span<const std::uint32_t> callees(flat_fn.func_id_map, flat_fn.num_callees);
        for (const auto callee : callees)
            detail::mix_u32(body, callee);
    }
    const std::span<const std::uint8_t> tags(flat_fn.const_tags, flat_fn.local_count);
    const std::span<const std::uint8_t> shapes(flat_fn.shape_map, flat_fn.local_count);
    const std::span<const std::uint8_t> escapes(flat_fn.escape_map, flat_fn.local_count);
    for (std::uint32_t i = 0; i < flat_fn.local_count; ++i) {
        const std::uint32_t raw =
            (flat_fn.const_tags != nullptr ? tags[i] : 0u) |
            (flat_fn.shape_map != nullptr ? std::uint32_t{shapes[i]} << kShift8 : 0u) |
            (flat_fn.escape_map != nullptr ? std::uint32_t{escapes[i]} << kShift16 : 0u);
        detail::mix_u32(body, raw);
    }
    for (const auto& blk : blocks) {
        detail::mix_u32(body, blk.id);
        detail::mix_u32(body, blk.num_instructions);
        if (blk.instructions == nullptr)
            continue;
        const std::span<const aura::jit::FlatInstruction> insts(blk.instructions,
                                                                blk.num_instructions);
        for (const auto& inst : insts) {
            detail::mix_u32(body, inst.opcode);
            detail::mix_u32(body, inst.ops[0]);
            detail::mix_u32(body, inst.ops[1]);
            detail::mix_u32(body, inst.ops[2]);
            detail::mix_u32(body, inst.ops[3]);
            detail::mix_u32(body, inst.shape_id);
            detail::mix_u32(body, inst.narrow_evidence);
            detail::mix_u32(body, inst.type_id);
            const std::uint32_t flags = std::uint32_t{inst.linear_ownership_state} |
                                        (std::uint32_t{inst.dirty} << kShift8) |
                                        (std::uint32_t{inst.source_marker} << kShift16);
            detail::mix_u32(body, flags);
        }
    }
    if (string_pool != nullptr) {
        detail::mix_u32(body, static_cast<std::uint32_t>(string_pool->size()));
        for (const auto& entry : *string_pool) {
            detail::mix_u32(body, static_cast<std::uint32_t>(entry.size()));
            detail::mix_bytes(body, entry);
        }
    } else {
        detail::mix_u32(body, 0u);
    }
    out.body_hash = body == 0 ? 1u : body;
    return out;
}

} // namespace aura::compiler::jit_hash

#endif // AURA_COMPILER_FUNCTION_HASHES_HH
