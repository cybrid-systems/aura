module;
#include "core/scale_constants.hh"

#include <cerrno>
#include <fcntl.h>
#include <stdio.h>  // rename
#include <stdlib.h> // mkstemp
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "../reflect/cache_format.h"
#include "../compiler/hash_meta.h"

module aura.compiler.cache;
import std;
import aura.compiler.ir;

#include "reflect/ir_module_layout.hh"

namespace aura::compiler::cache {

using namespace aura::ast;

namespace {

    constexpr std::uint32_t kCacheVersionV7 = 7;
    constexpr std::uint32_t kCacheVersionV8 = 8; // Issue #6138: trailing checksum
    constexpr std::size_t kAbFcChecksumSize = sizeof(std::uint64_t);
    constexpr std::uint32_t kV7AstExtMagic = 0x39545341u; // "AST9" (#6103 fingerprints)
    constexpr std::uint32_t kV7IrMagic = 0x38565249u;     // "IRV8"
    constexpr std::uint32_t kV7FlagExpandedAst = 1u << 0;
    constexpr std::uint32_t kV7FlagHasMacroDefs = 1u << 1;

    struct V7AstExtHeader {
        std::uint32_t ext_magic = kV7AstExtMagic;
        std::uint32_t flags = 0;
        std::uint32_t expanded_root = NULL_NODE;
        std::uint32_t total_params = 0;
        std::uint32_t match_info_count = 0;
        std::uint32_t match_info_bytes = 0;
        std::uint64_t macro_fingerprint = 0;
        std::uint64_t ext_total_bytes = 0;
        std::uint32_t raw_string_buf_bytes = 0;
        std::uint32_t reserved = 0;
        std::uint64_t interface_hash = 0;
        std::uint64_t body_hash = 0;
    };
    static_assert(sizeof(V7AstExtHeader) == ::aura::scale::kBits64);

    struct V7IrHeader {
        std::uint32_t ir_magic = kV7IrMagic;
        std::uint32_t flags = 0;
        std::uint32_t entry_function_id = 0;
        std::uint32_t num_functions = 0;
        std::uint32_t num_strings = 0;
        std::uint32_t num_bundles = 0;
        std::uint32_t index_offset = 0;
        std::uint32_t strings_offset = 0;
    };
    static_assert(sizeof(V7IrHeader) == ::aura::scale::kBits32);

    struct V7IrFuncHeader {
        std::uint32_t id = 0;
        std::uint32_t entry_block = 0;
        std::uint32_t local_count = 0;
        std::uint32_t arg_count = 0;
        std::uint32_t specialized_for = 0;
        std::uint32_t generic_id = 0xFFFFFFFFu;
        std::uint32_t name_len = 0;
        std::uint32_t num_blocks = 0;
        std::uint32_t num_params = 0;
        std::uint32_t num_free_vars = 0;
        std::uint32_t escape_len = 0;
        std::uint32_t slot_types_len = 0;
        std::uint32_t slot_type_tags_len = 0;
        std::uint8_t variadic = 0;
        std::uint8_t region = 0;
        std::uint8_t marker = 0;
        std::uint8_t pad = 0;
    };
    static_assert(sizeof(V7IrFuncHeader) == ::aura::scale::kFiftySix);

    struct V7IrBlockHeader {
        std::uint32_t id = 0;
        std::uint32_t num_instrs = 0;
        std::uint32_t num_succs = 0;
    };
    static_assert(sizeof(V7IrBlockHeader) == 12);

    struct V7IrInstr {
        std::uint32_t op0 = 0;
        std::uint32_t op1 = 0;
        std::uint32_t op2 = 0;
        std::uint32_t op3 = 0;
        std::uint32_t source_ast_node_id = 0;
        std::uint32_t type_id = 0;
        std::uint32_t shape_id = 0;
        std::uint32_t adt_variant_id = 0;
        std::uint32_t narrow_evidence = 0;
        std::uint32_t provenance = 0;
        std::uint16_t opcode = 0;
        std::uint8_t linear_ownership_state = 0;
        std::uint8_t source_marker = 0;
    };
    static_assert(sizeof(V7IrInstr) == 44);

    inline void append_bytes(std::vector<std::uint8_t>& out, const void* src, std::size_t n) {
        if (n == 0)
            return;
        const auto at = out.size();
        out.resize(at + n);
        std::memcpy(out.data() + at, src, n);
    }

    template <typename T> inline void append_pod(std::vector<std::uint8_t>& out, const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        append_bytes(out, &v, sizeof(T));
    }

    // Issue #6138: content checksum over the full .abfc payload (header +
    // all sections + padding). The trailer stores it as the final 8 bytes.
    // Four independent lanes process 32 bytes per iteration so the warm-load
    // scan is a single sequential pass at memory bandwidth; it catches bit
    // flips, truncation and overwrite of any byte before the trailer.
    class AbFcHasher {
    public:
        static constexpr std::uint64_t kPrime0 = 0x9E3779B185EBCA87ull;
        static constexpr std::uint64_t kPrime1 = 0xC2B2AE3D27D4EB4Full;
        static constexpr std::uint64_t kPrime2 = 0x165667B19E3779F9ull;
        static constexpr std::uint64_t kPrime3 = 0x85EBCA77C2B2AE63ull;
        static constexpr std::uint64_t kFinal0 = 0xFF51AFD7ED558CCDull;
        static constexpr std::uint64_t kFinal1 = 0xC4CEB9FE1A85EC53ull;

        void update(const std::uint8_t* data, std::size_t len) noexcept {
            while (tail_len_ != 0 && len != 0) {
                tail_[tail_len_++] = *data++;
                --len;
                if (tail_len_ == sizeof(tail_)) {
                    process_block(tail_.data());
                    tail_len_ = 0;
                }
            }
            while (len >= ::aura::scale::kBits32) {
                process_block(data);
                data += ::aura::scale::kBits32;
                len -= ::aura::scale::kBits32;
            }
            while (len != 0) {
                tail_[tail_len_++] = *data++;
                --len;
            }
        }

        [[nodiscard]] std::uint64_t finish() noexcept {
            if (tail_len_ != 0) {
                for (std::size_t i = 0; i < tail_len_; ++i) {
                    lane0_ ^= tail_[i];
                    lane0_ *= kPrime0;
                }
            }
            std::uint64_t hash = lane0_ ^ ((lane1_ << 13u) | (lane1_ >> 51u)) ^
                                 ((lane2_ << 29u) | (lane2_ >> 35u)) ^
                                 ((lane3_ << 47u) | (lane3_ >> 17u));
            hash ^= hash >> 33u;
            hash *= kFinal0;
            hash ^= hash >> 33u;
            hash *= kFinal1;
            hash ^= hash >> 29u;
            return hash;
        }

    private:
        void process_block(const std::uint8_t* block) noexcept {
            std::uint64_t w0 = 0;
            std::uint64_t w1 = 0;
            std::uint64_t w2 = 0;
            std::uint64_t w3 = 0;
            std::memcpy(&w0, block, 8);
            std::memcpy(&w1, block + 8, 8);
            std::memcpy(&w2, block + ::aura::scale::kBits16, 8);
            std::memcpy(&w3, block + ::aura::scale::kTwentyFour, 8);
            lane0_ = (lane0_ ^ w0) * kPrime0;
            lane1_ = (lane1_ ^ w1) * kPrime1;
            lane2_ = (lane2_ ^ w2) * kPrime2;
            lane3_ = (lane3_ ^ w3) * kPrime3;
        }

        std::uint64_t lane0_ = 0x243F6A8885A308D3ull;
        std::uint64_t lane1_ = 0x13198A2E03707344ull;
        std::uint64_t lane2_ = 0xA4093822299F31D0ull;
        std::uint64_t lane3_ = 0x082EFA98EC4E6C89ull;
        std::array<std::uint8_t, ::aura::scale::kBits32> tail_{};
        std::size_t tail_len_ = 0;
    };

    bool verify_abfc_checksum(const void* data, std::size_t size) noexcept {
        if (data == nullptr || size < sizeof(CacheHeader) + kAbFcChecksumSize)
            return false;
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        const std::size_t content_size = size - kAbFcChecksumSize;
        std::uint64_t stored = 0;
        std::memcpy(&stored, bytes + content_size, sizeof(stored));
        AbFcHasher hasher;
        hasher.update(bytes, content_size);
        return stored == hasher.finish();
    }

    bool write_abfc_checksum(int fd, std::uint64_t content_size) {
        AbFcHasher hasher;
        std::array<std::uint8_t, std::size_t{::aura::scale::kBits64} * ::aura::scale::kOneK> buf{};
        std::uint64_t off = 0;
        while (off < content_size) {
            const auto want =
                static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), content_size - off));
            std::size_t done = 0;
            while (done < want) {
                const ssize_t got =
                    ::pread(fd, buf.data() + done, want - done, static_cast<off_t>(off + done));
                if (got < 0) {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if (got == 0)
                    return false;
                done += static_cast<std::size_t>(got);
            }
            hasher.update(buf.data(), want);
            off += want;
        }
        const std::uint64_t hash = hasher.finish();
        std::size_t done = 0;
        while (done < sizeof(hash)) {
            const auto w = ::pwrite(fd, reinterpret_cast<const char*>(&hash) + done,
                                    sizeof(hash) - done, static_cast<off_t>(content_size + done));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (w == 0)
                return false;
            done += static_cast<std::size_t>(w);
        }
        return true;
    }

    inline void append_string(std::vector<std::uint8_t>& out, std::string_view s) {
        const auto len = static_cast<std::uint32_t>(s.size());
        append_pod(out, len);
        append_bytes(out, s.data(), s.size());
    }

    void serialize_ir_func_v7(const aura::ir::IRFunction& fn, std::vector<std::uint8_t>& out) {
        V7IrFuncHeader fh;
        fh.id = fn.id;
        fh.entry_block = fn.entry_block;
        fh.local_count = fn.local_count;
        fh.arg_count = fn.arg_count;
        fh.specialized_for = fn.specialized_for;
        fh.generic_id = fn.generic_id;
        fh.name_len = static_cast<std::uint32_t>(fn.name.size());
        fh.num_blocks = static_cast<std::uint32_t>(fn.blocks.size());
        fh.num_params = static_cast<std::uint32_t>(fn.params.size());
        fh.num_free_vars = static_cast<std::uint32_t>(fn.free_vars.size());
        fh.escape_len = static_cast<std::uint32_t>(fn.escape_map.size());
        fh.slot_types_len = static_cast<std::uint32_t>(fn.slot_types.size());
        fh.slot_type_tags_len = static_cast<std::uint32_t>(fn.slot_type_tags.size());
        fh.variadic = fn.variadic ? 1u : 0u;
        fh.region = static_cast<std::uint8_t>(fn.region);
        fh.marker = fn.marker;
        append_pod(out, fh);

        append_bytes(out, fn.name.data(), fn.name.size());
        for (const auto& p : fn.params)
            append_string(out, p);
        for (const auto& fv : fn.free_vars)
            append_string(out, fv);
        append_bytes(out, fn.escape_map.data(), fn.escape_map.size());
        append_bytes(out, fn.slot_types.data(), fn.slot_types.size() * sizeof(std::uint32_t));
        append_bytes(out, fn.slot_type_tags.data(), fn.slot_type_tags.size());

        for (const auto& blk : fn.blocks) {
            V7IrBlockHeader bh;
            bh.id = blk.id;
            bh.num_instrs = static_cast<std::uint32_t>(blk.instructions.size());
            bh.num_succs = static_cast<std::uint32_t>(blk.successors.size());
            append_pod(out, bh);

            for (const auto& inst : blk.instructions) {
                V7IrInstr wi;
                wi.op0 = inst.operands[0];
                wi.op1 = inst.operands[1];
                wi.op2 = inst.operands[2];
                wi.op3 = inst.operands[3];
                wi.source_ast_node_id = inst.source_ast_node_id;
                wi.type_id = inst.type_id;
                wi.shape_id = inst.shape_id;
                wi.adt_variant_id = inst.adt_variant_id;
                wi.narrow_evidence = inst.narrow_evidence;
                wi.provenance = inst.provenance;
                contract_assert(static_cast<std::uint64_t>(inst.opcode) <= 0xFFFFu);
                wi.opcode = static_cast<std::uint16_t>(inst.opcode);
                wi.linear_ownership_state = inst.linear_ownership_state;
                wi.source_marker = inst.source_marker;
                append_pod(out, wi);
            }
            append_bytes(out, blk.successors.data(), blk.successors.size() * sizeof(std::uint32_t));
        }
    }

    bool serialize_ir_v7(const aura::ir::IRModule& mod, std::vector<std::uint8_t>& out) {
        out.clear();
        out.reserve(::aura::scale::kFourK);

        // Group functions by bare define name (prefix before last '#') so
        // warm startup can read only the bundle index and decode on demand.
        struct BundleGroup {
            std::string bare;
            std::vector<const aura::ir::IRFunction*> funcs;
        };
        std::vector<BundleGroup> groups;
        std::unordered_map<std::string, std::size_t> group_idx;
        for (const auto& fn : mod.functions) {
            const auto hash = fn.name.rfind('#');
            const std::string bare =
                (hash == std::string::npos) ? fn.name : fn.name.substr(0, hash);
            auto [it, inserted] = group_idx.emplace(bare, groups.size());
            if (inserted)
                groups.push_back(BundleGroup{bare, {}});
            groups[it->second].funcs.push_back(&fn);
        }

        V7IrHeader hdr;
        hdr.entry_function_id = mod.entry_function_id;
        hdr.num_functions = static_cast<std::uint32_t>(mod.functions.size());
        hdr.num_strings = static_cast<std::uint32_t>(mod.string_pool.size());
        hdr.num_bundles = static_cast<std::uint32_t>(groups.size());
        append_pod(out, hdr);

        // Shared string pool
        hdr.strings_offset = static_cast<std::uint32_t>(out.size());
        for (const auto& s : mod.string_pool)
            append_string(out, s);

        // Per-bundle serialized function payloads
        struct WrittenBundle {
            std::string_view bare;
            std::uint32_t func_count = 0;
            std::uint32_t data_offset = 0;
            std::uint32_t data_size = 0;
        };
        std::vector<WrittenBundle> written;
        written.reserve(groups.size());
        for (const auto& grp : groups) {
            const auto off = out.size();
            for (const auto* fn : grp.funcs)
                serialize_ir_func_v7(*fn, out);
            const auto sz = out.size() - off;
            if (off > std::numeric_limits<std::uint32_t>::max() ||
                sz > std::numeric_limits<std::uint32_t>::max()) {
                return false;
            }
            written.push_back(WrittenBundle{grp.bare, static_cast<std::uint32_t>(grp.funcs.size()),
                                            static_cast<std::uint32_t>(off),
                                            static_cast<std::uint32_t>(sz)});
        }

        // Bundle index table at end
        if (out.size() > std::numeric_limits<std::uint32_t>::max())
            return false;
        hdr.index_offset = static_cast<std::uint32_t>(out.size());
        for (const auto& wb : written) {
            append_string(out, wb.bare);
            append_pod(out, wb.func_count);
            append_pod(out, wb.data_offset);
            append_pod(out, wb.data_size);
        }

        if (out.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
            return false;
        std::memcpy(out.data(), &hdr, sizeof(hdr));
        return true;
    }

    bool deserialize_ir_func_v7(const std::uint8_t* data, std::size_t size, std::size_t& pos,
                                aura::ir::IRFunction& fn) {
        const auto take = [data, size, &pos](std::size_t n) -> const std::uint8_t* {
            if (n > size || pos > size - n)
                return nullptr;
            const auto* p = data + pos;
            pos += n;
            return p;
        };
        const auto read_pod = [&take](auto& dst) -> bool {
            const auto* p = take(sizeof(dst));
            if (!p)
                return false;
            std::memcpy(&dst, p, sizeof(dst));
            return true;
        };
        const auto read_str = [&take, &read_pod](std::string& dst) -> bool {
            std::uint32_t len = 0;
            if (!read_pod(len))
                return false;
            const auto* p = take(len);
            if (!p)
                return false;
            dst.assign(reinterpret_cast<const char*>(p), len);
            return true;
        };

        V7IrFuncHeader fh;
        if (!read_pod(fh))
            return false;
        if (fh.num_blocks > 1000000u || fh.num_params > 65536u || fh.num_free_vars > 65536u)
            return false;
        fn.id = fh.id;
        fn.entry_block = fh.entry_block;
        fn.local_count = fh.local_count;
        fn.arg_count = fh.arg_count;
        fn.specialized_for = fh.specialized_for;
        fn.generic_id = fh.generic_id;
        fn.variadic = fh.variadic != 0;
        fn.region = static_cast<aura::ir::Region>(fh.region);
        fn.marker = fh.marker;

        if (fh.name_len > 0) {
            const auto* np = take(fh.name_len);
            if (!np)
                return false;
            fn.name.assign(reinterpret_cast<const char*>(np), fh.name_len);
        }
        fn.params.resize(fh.num_params);
        for (std::uint32_t i = 0; i < fh.num_params; ++i) {
            if (!read_str(fn.params[i]))
                return false;
        }
        fn.free_vars.resize(fh.num_free_vars);
        for (std::uint32_t i = 0; i < fh.num_free_vars; ++i) {
            if (!read_str(fn.free_vars[i]))
                return false;
        }
        if (fh.escape_len > 0) {
            const auto* ep = take(fh.escape_len);
            if (!ep)
                return false;
            fn.escape_map.resize(fh.escape_len);
            std::memcpy(fn.escape_map.data(), ep, fh.escape_len);
        }
        if (fh.slot_types_len > 0) {
            if (fh.slot_types_len > size / sizeof(std::uint32_t))
                return false;
            const auto* sp = take(static_cast<std::size_t>(fh.slot_types_len) * 4);
            if (!sp)
                return false;
            fn.slot_types.resize(fh.slot_types_len);
            std::memcpy(fn.slot_types.data(), sp, static_cast<std::size_t>(fh.slot_types_len) * 4);
        }
        if (fh.slot_type_tags_len > 0) {
            const auto* tp = take(fh.slot_type_tags_len);
            if (!tp)
                return false;
            fn.slot_type_tags.resize(fh.slot_type_tags_len);
            std::memcpy(fn.slot_type_tags.data(), tp, fh.slot_type_tags_len);
        }

        fn.blocks.resize(fh.num_blocks);
        for (std::uint32_t bi = 0; bi < fh.num_blocks; ++bi) {
            V7IrBlockHeader bh;
            if (!read_pod(bh))
                return false;
            if (bh.num_instrs > size / sizeof(V7IrInstr) ||
                bh.num_succs > size / sizeof(std::uint32_t))
                return false;
            auto& blk = fn.blocks[bi];
            blk.id = bh.id;
            if (bh.num_instrs > 0) {
                const auto* ip = take(static_cast<std::size_t>(bh.num_instrs) * sizeof(V7IrInstr));
                if (!ip)
                    return false;
                blk.instructions.resize(bh.num_instrs);
                for (std::uint32_t ii = 0; ii < bh.num_instrs; ++ii) {
                    V7IrInstr wi;
                    std::memcpy(&wi, ip + static_cast<std::size_t>(ii) * sizeof(V7IrInstr),
                                sizeof(V7IrInstr));
                    auto& dst = blk.instructions[ii];
                    dst.opcode = static_cast<aura::ir::IROpcode>(wi.opcode);
                    dst.operands = {wi.op0, wi.op1, wi.op2, wi.op3};
                    dst.source_ast_node_id = wi.source_ast_node_id;
                    dst.type_id = wi.type_id;
                    dst.shape_id = wi.shape_id;
                    dst.linear_ownership_state = wi.linear_ownership_state;
                    dst.adt_variant_id = wi.adt_variant_id;
                    dst.narrow_evidence = wi.narrow_evidence;
                    dst.source_marker = wi.source_marker;
                    dst.provenance = wi.provenance;
                }
            }
            if (bh.num_succs > 0) {
                const auto* sp = take(static_cast<std::size_t>(bh.num_succs) * 4);
                if (!sp)
                    return false;
                blk.successors.resize(bh.num_succs);
                std::memcpy(blk.successors.data(), sp, static_cast<std::size_t>(bh.num_succs) * 4);
            }
        }
        return true;
    }

} // namespace

// Issue #5213: a cache directory is trusted only when it is a real
// directory (not a symlink), owned by this euid, and not group- or
// other-writable. Failure is a miss; never chmod a directory we did
// not just create.
static bool cache_dir_trusted_path(const std::string& dir_path) {
    if (dir_path.empty())
        return false;
    struct stat st;
    if (::lstat(dir_path.c_str(), &st) != 0)
        return false;
    if (!S_ISDIR(st.st_mode))
        return false;
    if (st.st_uid != static_cast<uid_t>(::geteuid()))
        return false;
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0)
        return false;
    return true;
}

static bool cache_parent_trusted(const std::string& path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return cache_dir_trusted_path(".");
    if (slash == 0)
        return cache_dir_trusted_path("/");
    return cache_dir_trusted_path(path.substr(0, slash));
}

// ═══════════════════════════════════════════════════════════════
// Write — column-wise FlatAST dump + string table + optional IR
// ═══════════════════════════════════════════════════════════════

struct StringTable {
    std::vector<std::string> strings; // index → string
    std::vector<SymId> node_syms;     // per-node remapped sym_id
    std::vector<SymId> param_syms;    // flat remapped param_data
    std::vector<std::uint8_t> match_info_blob;
    std::uint32_t match_info_count = 0;
};

static StringTable build_string_table(const FlatAST& flat, const StringPool& pool) {
    StringTable tbl;
    const auto n = flat.size();
    tbl.node_syms.assign(n, INVALID_SYM);
    std::unordered_map<SymId, SymId> sym_to_idx;
    sym_to_idx.reserve(n / 2 + ::aura::scale::kBits16);

    const auto remap_sym = [&](SymId sid) -> SymId {
        if (sid == INVALID_SYM)
            return INVALID_SYM;
        auto [it, inserted] = sym_to_idx.emplace(sid, static_cast<SymId>(tbl.strings.size()));
        if (inserted)
            tbl.strings.emplace_back(pool.resolve(sid));
        return it->second;
    };

    for (NodeId id = 0; id < n; ++id) {
        auto v = flat.get(id);
        tbl.node_syms[id] = remap_sym(v.sym_id);
        for (SymId ps : v.params)
            tbl.param_syms.push_back(remap_sym(ps));
    }

    const auto mi_ext = flat.match_info_extent();
    for (NodeId id = 0; id < mi_ext && id < n; ++id) {
        const auto* mi = flat.get_match_info(id);
        if (!mi)
            continue;
        if (mi->used_constructors.empty() && mi->candidate_constructors.empty() &&
            !mi->has_wildcard)
            continue;
        ++tbl.match_info_count;
        append_pod(tbl.match_info_blob, id);
        const std::uint8_t wc = mi->has_wildcard ? 1u : 0u;
        const std::uint8_t pad3[3] = {0, 0, 0};
        append_pod(tbl.match_info_blob, wc);
        append_bytes(tbl.match_info_blob, pad3, 3);
        const auto ucnt = static_cast<std::uint32_t>(mi->used_constructors.size());
        const auto ccnt = static_cast<std::uint32_t>(mi->candidate_constructors.size());
        append_pod(tbl.match_info_blob, ucnt);
        append_pod(tbl.match_info_blob, ccnt);
        for (SymId s : mi->used_constructors) {
            const SymId rs = remap_sym(s);
            append_pod(tbl.match_info_blob, rs);
        }
        for (SymId s : mi->candidate_constructors) {
            const SymId rs = remap_sym(s);
            append_pod(tbl.match_info_blob, rs);
        }
    }
    return tbl;
}

bool write_cache(const std::string& path, const FlatAST& flat, const StringPool& pool, NodeId root,
                 std::uint64_t source_mtime, const aura::ir::IRModule* ir_mod,
                 const std::string* sig_data, const CacheWriteOptions* opts) {

    const auto n = flat.size();
    if (n == 0)
        return false;

    const bool has_ir = ir_mod != nullptr && !ir_mod->functions.empty();
    std::vector<std::uint8_t> ir_buf;
    if (has_ir && !serialize_ir_v7(*ir_mod, ir_buf))
        return false;

    // Refuse to create a cache in a shared or foreign directory (#5213).
    if (!cache_parent_trusted(path))
        return false;

    std::string tmp_name = path + ".XXXXXX";
    int fd = ::mkstemp(tmp_name.data());
    if (fd < 0)
        return false;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (::fchmod(fd, 0600) != 0) {
        ::close(fd);
        ::unlink(tmp_name.c_str());
        return false;
    }
    struct TmpFile {
        int fd = -1;
        std::string path;
        bool published = false;
        ~TmpFile() {
            if (fd >= 0)
                ::close(fd);
            if (!published && !path.empty())
                ::unlink(path.c_str());
        }
    } tmp{fd, std::move(tmp_name), false};

    auto stbl = build_string_table(flat, pool);

    // Base v6-compatible columns + v7 extended columns
    std::vector<std::uint8_t> tags(n);
    std::vector<std::uint32_t> tags_u32(n, 0);
    std::vector<std::int64_t> int_vals(n, 0);
    std::vector<double> float_vals(n, 0.0);
    std::vector<std::uint32_t> child_count_per_node(n, 0);
    std::vector<std::uint32_t> child_offsets(n, 0);
    std::vector<NodeId> child_data;
    std::vector<SymId> direct_sym_ids(n, INVALID_SYM);
    std::vector<SymId> direct_param_data;
    const auto raw_str_buf = pool.raw_buf_view();
    std::vector<NodeId> parents(n, NULL_NODE);
    std::vector<std::uint32_t> param_begins(n, 0);
    std::vector<std::uint32_t> param_counts(n, 0);
    std::vector<NodeId> param_annot_data;
    std::vector<std::uint32_t> cap_require_counts(n, 0);
    std::vector<std::uint32_t> lines(n, 0);
    std::vector<std::uint32_t> cols(n, 0);
    std::vector<std::uint32_t> name_lines(n, 0);
    std::vector<std::uint32_t> name_cols(n, 0);
    std::vector<std::uint8_t> markers(n, 0);
    std::vector<std::uint32_t> provenances(n, 0);
    std::vector<std::uint32_t> type_ids(n, 0);

    bool detected_macro_defs = false;
    std::uint32_t param_cursor = 0;
    for (NodeId id = 0; id < n; ++id) {
        auto v = flat.get(id);
        tags[id] = static_cast<std::uint8_t>(v.tag);
        tags_u32[id] = static_cast<std::uint32_t>(v.tag);
        if (v.tag == NodeTag::MacroDef)
            detected_macro_defs = true;
        int_vals[id] = v.int_value;
        float_vals[id] = v.float_value;
        parents[id] = flat.parent_of(id);
        cap_require_counts[id] = flat.cap_require_count_at(id);
        lines[id] = v.line;
        cols[id] = v.col;
        name_lines[id] = flat.name_line(id);
        name_cols[id] = flat.name_col(id);
        markers[id] = static_cast<std::uint8_t>(flat.marker(id));
        provenances[id] = flat.provenance(id);
        type_ids[id] = flat.type_id(id);

        child_offsets[id] = static_cast<std::uint32_t>(child_data.size());
        child_count_per_node[id] = static_cast<std::uint32_t>(v.children.size());
        child_data.insert(child_data.end(), v.children.begin(), v.children.end());
        direct_sym_ids[id] = v.sym_id;

        param_begins[id] = param_cursor;
        param_counts[id] = static_cast<std::uint32_t>(v.params.size());
        param_cursor += param_counts[id];
        direct_param_data.insert(direct_param_data.end(), v.params.begin(), v.params.end());
        if (v.param_annotations.size() == v.params.size()) {
            param_annot_data.insert(param_annot_data.end(), v.param_annotations.begin(),
                                    v.param_annotations.end());
        } else {
            for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                param_annot_data.push_back(pi < v.param_annotations.size() ? v.param_annotations[pi]
                                                                           : NULL_NODE);
            }
        }
    }

    auto pad64 = [](std::uint64_t v) { return (v + 7) & ~7ull; };

    std::uint64_t off = sizeof(CacheHeader);
    const std::uint64_t tags_off = off;
    off += pad64(n);
    const std::uint64_t ints_off = off;
    off += pad64(n * 8);
    const std::uint64_t syms_off = off;
    off += pad64(n * 4);
    const std::uint64_t ccpn_off = off;
    off += pad64(n * 4);
    const std::uint64_t cd_off = off;
    off += pad64(child_data.size() * 4);
    const std::uint64_t pb_off = off;
    off += pad64(n * 4);
    const std::uint64_t pc_off = off;
    off += pad64(n * 4);
    const std::uint64_t pd_off = off;
    off += pad64(stbl.param_syms.size() * 4);
    const std::uint64_t li_off = off;
    off += pad64(n * 4);
    const std::uint64_t co_off = off;
    off += pad64(n * 4);
    const std::uint64_t ti_off = off;
    off += pad64(n * 4);

    // ── v7 Extended AST section (8-byte aligned) ──────────────
    const std::uint64_t ext_start = off;
    off += pad64(sizeof(V7AstExtHeader));
    const std::uint64_t flt_off = off;
    off += pad64(n * 8);
    const std::uint64_t par_off = off;
    off += pad64(n * 4);
    const std::uint64_t pa_off = off;
    off += pad64(param_annot_data.size() * 4);
    const std::uint64_t cap_off = off;
    off += pad64(n * 4);
    const std::uint64_t nl_off = off;
    off += pad64(n * 4);
    const std::uint64_t nc_off = off;
    off += pad64(n * 4);
    const std::uint64_t mk_off = off;
    off += pad64(n);
    const std::uint64_t pr_off = off;
    off += pad64(n * 4);
    const std::uint64_t mi_off = off;
    off += pad64(stbl.match_info_blob.size());
    const std::uint64_t tu32_off = off;
    off += pad64(n * 4);
    const std::uint64_t coff_off = off;
    off += pad64(n * 4);
    const std::uint64_t dsym_off = off;
    off += pad64(n * 4);
    const std::uint64_t dpd_off = off;
    off += pad64(direct_param_data.size() * 4);
    const std::uint64_t rsb_off = off;
    off += pad64(raw_str_buf.size());
    const std::uint64_t ext_end = off;

    V7AstExtHeader ext_hdr;
    ext_hdr.ext_magic = kV7AstExtMagic;
    ext_hdr.flags = 0;
    if (opts && opts->is_expanded)
        ext_hdr.flags |= kV7FlagExpandedAst;
    if ((opts && opts->has_macro_defs) || detected_macro_defs)
        ext_hdr.flags |= kV7FlagHasMacroDefs;
    ext_hdr.expanded_root = (opts && opts->expanded_root != NULL_NODE) ? opts->expanded_root : root;
    ext_hdr.total_params = static_cast<std::uint32_t>(param_annot_data.size());
    ext_hdr.match_info_count = stbl.match_info_count;
    ext_hdr.match_info_bytes = static_cast<std::uint32_t>(stbl.match_info_blob.size());
    ext_hdr.macro_fingerprint = opts ? opts->macro_fingerprint : 0;
    ext_hdr.ext_total_bytes = ext_end - ext_start;
    ext_hdr.raw_string_buf_bytes = static_cast<std::uint32_t>(raw_str_buf.size());
    ext_hdr.interface_hash = opts ? opts->interface_hash : 0;
    ext_hdr.body_hash = opts ? opts->body_hash : 0;

    // ── String table layout ───────────────────────────────────
    const std::uint64_t str_off = off;
    const auto offsets_size = static_cast<std::uint64_t>(stbl.strings.size()) * 4;
    const std::uint64_t str_data_start = 4 + offsets_size;
    std::vector<std::uint32_t> str_offsets;
    str_offsets.reserve(stbl.strings.size());
    {
        std::uint32_t cur = static_cast<std::uint32_t>(str_data_start);
        for (const auto& s : stbl.strings) {
            str_offsets.push_back(cur);
            cur += 4 + static_cast<std::uint32_t>(s.size());
        }
    }

    CacheHeader header = {};
    std::memcpy(header.magic, "AURACACHE", 8);
    header.version = kCacheVersionV8;
    header.num_nodes = static_cast<std::uint32_t>(n);
    header.num_strings = static_cast<std::uint32_t>(stbl.strings.size());
    header.content_hash = static_cast<std::uint64_t>(root);
    header.node_offset = sizeof(CacheHeader);
    header.string_offset = str_off;
    header.source_mtime = source_mtime;

    unsigned char hdr_buf[128];
    size_t hdr_size = 0;
    cache_serialize_header(&header, hdr_buf, &hdr_size);

    std::uint64_t cursor = 0;
    bool io_ok = true;
    const auto put_at = [&tmp, &cursor, &io_ok](std::uint64_t target_off, const void* p,
                                                std::size_t bytes) {
        if (!io_ok)
            return;
        if (bytes == 0) {
            cursor = target_off;
            return;
        }
        const auto* raw = static_cast<const char*>(p);
        std::size_t done = 0;
        while (done < bytes) {
            const auto w =
                ::pwrite(tmp.fd, raw + done, bytes - done, static_cast<off_t>(target_off + done));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                io_ok = false;
                return;
            }
            if (w == 0) {
                io_ok = false;
                return;
            }
            done += static_cast<std::size_t>(w);
        }
        cursor = target_off + static_cast<std::uint64_t>(bytes);
    };
    const auto put_bytes = [&put_at, &cursor](const void* p, std::size_t bytes) {
        put_at(cursor, p, bytes);
    };

    put_at(0, hdr_buf, hdr_size);

    // Base columns
    put_at(tags_off, tags.data(), n);
    put_at(ints_off, int_vals.data(), n * 8);
    put_at(syms_off, stbl.node_syms.data(), n * 4);
    put_at(ccpn_off, child_count_per_node.data(), n * 4);
    put_at(cd_off, child_data.data(), child_data.size() * 4);
    put_at(pb_off, param_begins.data(), n * 4);
    put_at(pc_off, param_counts.data(), n * 4);
    put_at(pd_off, stbl.param_syms.data(), stbl.param_syms.size() * 4);
    put_at(li_off, lines.data(), n * 4);
    put_at(co_off, cols.data(), n * 4);
    put_at(ti_off, type_ids.data(), n * 4);

    // v7 extended columns
    put_at(ext_start, &ext_hdr, sizeof(ext_hdr));
    put_at(flt_off, float_vals.data(), n * 8);
    put_at(par_off, parents.data(), n * 4);
    put_at(pa_off, param_annot_data.data(), param_annot_data.size() * 4);
    put_at(cap_off, cap_require_counts.data(), n * 4);
    put_at(nl_off, name_lines.data(), n * 4);
    put_at(nc_off, name_cols.data(), n * 4);
    put_at(mk_off, markers.data(), n);
    put_at(pr_off, provenances.data(), n * 4);
    put_at(mi_off, stbl.match_info_blob.data(), stbl.match_info_blob.size());
    put_at(tu32_off, tags_u32.data(), n * 4);
    put_at(coff_off, child_offsets.data(), n * 4);
    put_at(dsym_off, direct_sym_ids.data(), n * 4);
    put_at(dpd_off, direct_param_data.data(), direct_param_data.size() * 4);
    put_at(rsb_off, raw_str_buf.data(), raw_str_buf.size());

    // String table
    const std::uint32_t num_strs = static_cast<std::uint32_t>(stbl.strings.size());
    put_at(str_off, &num_strs, 4);
    put_bytes(str_offsets.data(), offsets_size);
    for (const auto& s : stbl.strings) {
        const std::uint32_t len = static_cast<std::uint32_t>(s.size());
        put_bytes(&len, 4);
        put_bytes(s.data(), len);
    }

    // Compact binary IR section (8-byte aligned)
    const std::uint64_t ir_start = pad64(cursor);
    if (ir_start > cursor) {
        const std::uint64_t zero_pad = 0;
        put_bytes(&zero_pad, static_cast<std::size_t>(ir_start - cursor));
    }
    if (has_ir) {
        const auto ir_size = static_cast<std::uint32_t>(ir_buf.size());
        put_at(ir_start, &ir_size, sizeof(ir_size));
        if (!ir_buf.empty())
            put_bytes(ir_buf.data(), ir_buf.size());
    }

    // Type sig section (embedded .aura-type)
    header.sig_offset = 0;
    header.sig_size = 0;
    if (sig_data && !sig_data->empty()) {
        const auto sig_start = cursor;
        const auto sig_len = static_cast<std::uint32_t>(sig_data->size());
        put_bytes(&sig_len, sizeof(sig_len));
        put_bytes(sig_data->data(), sig_data->size());
        header.sig_offset = static_cast<std::uint32_t>(sig_start);
        header.sig_size = sig_len;
    }

    // Rewrite header with IR + sig offsets. The checksum covers this final
    // header too, so it is computed only after the rewrite.
    const std::uint64_t content_end = cursor;
    header.ir_offset = ir_start;
    header.num_functions = has_ir ? 1u : 0u;
    put_at(0, &header, sizeof(header));
    if (!io_ok)
        return false;
    if (!write_abfc_checksum(tmp.fd, content_end))
        return false;

    if (::fsync(tmp.fd) != 0)
        return false;
    if (::close(tmp.fd) != 0) {
        tmp.fd = -1;
        return false;
    }
    tmp.fd = -1;
    if (::rename(tmp.path.c_str(), path.c_str()) != 0)
        return false;
    tmp.published = true;
    return true;
}

// ═══════════════════════════════════════════════════════════════
// Read — zero-copy mmap + column pointers
// ═══════════════════════════════════════════════════════════════

bool setup_pointers(MappedCache& cache) {
    auto clear = [&cache]() {
        cache.tags_ = nullptr;
        cache.int_vals_ = nullptr;
        cache.sym_ids_ = nullptr;
        cache.child_count_per_node_ = nullptr;
        cache.child_data_ = nullptr;
        cache.total_children_ = 0;
        cache.cum_begins_.clear();
        cache.param_begins_ = nullptr;
        cache.param_counts_ = nullptr;
        cache.param_data_ = nullptr;
        cache.total_params_ = 0;
        cache.type_ids_ = nullptr;
        cache.lines_ = nullptr;
        cache.cols_ = nullptr;
        cache.markers_ = nullptr;
        cache.has_v7_ext_ = false;
        cache.v7_is_expanded_ = false;
        cache.v7_has_macro_defs_ = false;
        cache.v7_expanded_root_ = NULL_NODE;
        cache.v7_macro_fingerprint_ = 0;
        cache.v7_interface_hash_ = 0;
        cache.v7_body_hash_ = 0;
        cache.float_vals_ = nullptr;
        cache.parents_ = nullptr;
        cache.param_annot_data_ = nullptr;
        cache.cap_require_counts_ = nullptr;
        cache.name_lines_ = nullptr;
        cache.name_cols_ = nullptr;
        cache.provenances_ = nullptr;
        cache.match_info_ptr_ = nullptr;
        cache.match_info_bytes_ = 0;
        cache.match_info_count_ = 0;
        return false;
    };
    if (!cache.header_ || !cache.data_ ||
        cache.file_size_ < sizeof(CacheHeader) + kAbFcChecksumSize)
        return clear();
    const std::uint64_t payload_end = cache.file_size_ - kAbFcChecksumSize;
    if (cache.header_->node_offset > payload_end)
        return clear();

    const std::uint64_t n = cache.num_nodes_;
    const std::uint64_t node_off = cache.header_->node_offset;
    std::uint64_t limit = payload_end;
    const auto str_off = cache.header_->string_offset;
    if (str_off > node_off && str_off <= payload_end)
        limit = str_off;
    if (n > (UINT64_MAX / 8))
        return clear();

    const auto* base = static_cast<const std::uint8_t*>(cache.data_);
    std::uint64_t pos = node_off;
    const auto take = [&](std::uint64_t nbytes) -> const std::uint8_t* {
        if (nbytes > limit || pos > limit - nbytes)
            return nullptr;
        const auto* p = base + pos;
        if (nbytes > UINT64_MAX - 7)
            return nullptr;
        const auto padded = (nbytes + 7) & ~std::uint64_t{7};
        if (pos > UINT64_MAX - padded)
            return nullptr;
        pos += padded;
        return p;
    };

    const auto* tags = take(n);
    const auto* ints = take(n * 8);
    const auto* syms = take(n * 4);
    const auto* child_counts = take(n * 4);
    if (!tags || !ints || !syms || !child_counts)
        return clear();
    cache.tags_ = tags;
    cache.int_vals_ = reinterpret_cast<const std::int64_t*>(ints);
    cache.sym_ids_ = reinterpret_cast<const SymId*>(syms);
    cache.child_count_per_node_ = reinterpret_cast<const std::uint32_t*>(child_counts);

    std::uint64_t total_children = 0;
    cache.cum_begins_.resize(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) {
        const auto c = cache.child_count_per_node_[i];
        if (total_children > UINT32_MAX || c > UINT32_MAX - total_children)
            return clear();
        cache.cum_begins_[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(total_children);
        total_children += c;
    }
    if (total_children > UINT64_MAX / 4)
        return clear();
    const auto* child_data = take(total_children * 4);
    const auto* param_begins = take(n * 4);
    const auto* param_counts = take(n * 4);
    if (!child_data || !param_begins || !param_counts)
        return clear();
    cache.child_data_ = reinterpret_cast<const NodeId*>(child_data);
    cache.total_children_ = total_children;
    cache.param_begins_ = reinterpret_cast<const std::uint32_t*>(param_begins);
    cache.param_counts_ = reinterpret_cast<const std::uint32_t*>(param_counts);

    std::uint64_t total_params = 0;
    for (std::uint64_t i = 0; i < n; ++i) {
        const auto c = cache.param_counts_[i];
        if (total_params > UINT32_MAX || c > UINT32_MAX - total_params)
            return clear();
        total_params += c;
    }
    for (std::uint64_t i = 0; i < n; ++i) {
        const auto begin = cache.param_begins_[i];
        const auto count = cache.param_counts_[i];
        if (count > total_params || begin > total_params - count)
            return clear();
    }
    if (total_params > UINT64_MAX / 4)
        return clear();
    const auto* param_data = take(total_params * 4);
    const auto* lines = take(n * 4);
    const auto* cols = take(n * 4);
    const auto* type_ids = take(n * 4);
    if (!param_data || !lines || !cols || !type_ids)
        return clear();
    cache.param_data_ = reinterpret_cast<const SymId*>(param_data);
    cache.total_params_ = total_params;
    cache.lines_ = reinterpret_cast<const std::uint32_t*>(lines);
    cache.cols_ = reinterpret_cast<const std::uint32_t*>(cols);
    cache.type_ids_ = reinterpret_cast<const std::uint32_t*>(type_ids);

    // ── v7 Extended AST section ───────────────────────────────
    if (cache.header_->version >= kCacheVersionV7) {
        const std::uint64_t ext_start = pos;
        const auto* ext_raw = take(sizeof(V7AstExtHeader));
        if (!ext_raw)
            return clear();
        V7AstExtHeader eh;
        std::memcpy(&eh, ext_raw, sizeof(eh));
        if (eh.ext_magic != kV7AstExtMagic || eh.total_params != total_params)
            return clear();
        if (eh.ext_total_bytes > limit || ext_start > limit - eh.ext_total_bytes)
            return clear();

        const auto* flts = take(n * 8);
        const auto* pars = take(n * 4);
        const auto* pa = take(total_params * 4);
        const auto* caps = take(n * 4);
        const auto* nls = take(n * 4);
        const auto* ncs = take(n * 4);
        const auto* mks = take(n);
        const auto* provs = take(n * 4);
        const auto* mi = take(eh.match_info_bytes);
        const auto* tu32 = take(n * 4);
        const auto* coffs = take(n * 4);
        const auto* dsyms = take(n * 4);
        const auto* dpd = take(total_params * 4);
        const auto* rsb = take(eh.raw_string_buf_bytes);
        if (!flts || !pars || !pa || !caps || !nls || !ncs || !mks || !provs || !mi || !tu32 ||
            !coffs || !dsyms || !dpd || !rsb ||
            eh.raw_string_buf_bytes < StringPool::kEntryHeader + 1)
            return clear();

        const auto* coff_u32 = reinterpret_cast<const std::uint32_t*>(coffs);
        for (std::uint64_t i = 0; i < n; ++i) {
            const auto off_i = coff_u32[i];
            const auto cnt_i = cache.child_count_per_node_[i];
            if (cnt_i > total_children || off_i > total_children - cnt_i)
                return clear();
        }

        cache.has_v7_ext_ = true;
        cache.v7_is_expanded_ = (eh.flags & kV7FlagExpandedAst) != 0;
        cache.v7_has_macro_defs_ = (eh.flags & kV7FlagHasMacroDefs) != 0;
        cache.v7_expanded_root_ = eh.expanded_root;
        cache.v7_macro_fingerprint_ = eh.macro_fingerprint;
        cache.v7_interface_hash_ = eh.interface_hash;
        cache.v7_body_hash_ = eh.body_hash;
        cache.float_vals_ = reinterpret_cast<const double*>(flts);
        cache.parents_ = reinterpret_cast<const NodeId*>(pars);
        cache.param_annot_data_ = reinterpret_cast<const NodeId*>(pa);
        cache.cap_require_counts_ = reinterpret_cast<const std::uint32_t*>(caps);
        cache.name_lines_ = reinterpret_cast<const std::uint32_t*>(nls);
        cache.name_cols_ = reinterpret_cast<const std::uint32_t*>(ncs);
        cache.markers_ = mks;
        cache.provenances_ = reinterpret_cast<const std::uint32_t*>(provs);
        cache.match_info_ptr_ = mi;
        cache.match_info_bytes_ = eh.match_info_bytes;
        cache.match_info_count_ = eh.match_info_count;
        cache.tags_u32_ = reinterpret_cast<const std::uint32_t*>(tu32);
        cache.child_offsets_ = coff_u32;
        cache.direct_sym_ids_ = reinterpret_cast<const SymId*>(dsyms);
        cache.direct_param_data_ = reinterpret_cast<const SymId*>(dpd);
        cache.raw_string_buf_ptr_ = reinterpret_cast<const char*>(rsb);
        cache.raw_string_buf_bytes_ = eh.raw_string_buf_bytes;
    }

    return true;
}

MappedCache::MappedCache(MappedCache&& other) noexcept
    : data_(other.data_)
    , file_size_(other.file_size_)
    , backing_pin_(std::move(other.backing_pin_))
    , header_(other.header_)
    , ir_functions_(std::move(other.ir_functions_))
    , ir_bundle_index_(std::move(other.ir_bundle_index_))
    , ir_entry_function_id_(other.ir_entry_function_id_)
    , ir_total_functions_(other.ir_total_functions_)
    , ir_strings_offset_(other.ir_strings_offset_)
    , ir_num_strings_(other.ir_num_strings_)
    , ir_section_data_(other.ir_section_data_)
    , ir_section_size_(other.ir_section_size_)
    , ir_string_pool_(std::move(other.ir_string_pool_))
    , has_ir_cache_(other.has_ir_cache_)
    , ir_loaded_(other.ir_loaded_)
    , ir_index_loaded_(other.ir_index_loaded_)
    , ir_strings_loaded_(other.ir_strings_loaded_)
    , root_(other.root_)
    , num_nodes_(other.num_nodes_) {
    copy_pointers(other);
    other.data_ = nullptr;
    other.file_size_ = 0;
    other.header_ = nullptr;
    other.has_ir_cache_ = false;
    other.ir_loaded_ = false;
    other.ir_entry_function_id_ = 0;
    other.ir_total_functions_ = 0;
    other.root_ = NULL_NODE;
    other.num_nodes_ = 0;
}

MappedCache& MappedCache::operator=(MappedCache&& other) noexcept {
    if (this != &other) {
        if (valid() && !backing_pin_)
            munmap(data_, file_size_);
        data_ = other.data_;
        file_size_ = other.file_size_;
        backing_pin_ = std::move(other.backing_pin_);
        header_ = other.header_;
        num_nodes_ = other.num_nodes_;
        copy_pointers(other);
        ir_functions_ = std::move(other.ir_functions_);
        ir_bundle_index_ = std::move(other.ir_bundle_index_);
        ir_entry_function_id_ = other.ir_entry_function_id_;
        ir_total_functions_ = other.ir_total_functions_;
        ir_strings_offset_ = other.ir_strings_offset_;
        ir_num_strings_ = other.ir_num_strings_;
        ir_section_data_ = other.ir_section_data_;
        ir_section_size_ = other.ir_section_size_;
        ir_string_pool_ = std::move(other.ir_string_pool_);
        has_ir_cache_ = other.has_ir_cache_;
        ir_loaded_ = other.ir_loaded_;
        ir_index_loaded_ = other.ir_index_loaded_;
        ir_strings_loaded_ = other.ir_strings_loaded_;
        root_ = other.root_;
        other.data_ = nullptr;
        other.file_size_ = 0;
        other.header_ = nullptr;
        other.has_ir_cache_ = false;
        other.ir_loaded_ = false;
        other.ir_entry_function_id_ = 0;
        other.ir_total_functions_ = 0;
        other.root_ = NULL_NODE;
        other.num_nodes_ = 0;
    }
    return *this;
}

void MappedCache::copy_pointers(const MappedCache& o) {
    tags_ = o.tags_;
    int_vals_ = o.int_vals_;
    sym_ids_ = o.sym_ids_;
    child_count_per_node_ = o.child_count_per_node_;
    child_data_ = o.child_data_;
    total_children_ = o.total_children_;
    cum_begins_ = o.cum_begins_;
    param_begins_ = o.param_begins_;
    param_counts_ = o.param_counts_;
    param_data_ = o.param_data_;
    total_params_ = o.total_params_;
    str_offsets_ = o.str_offsets_;
    str_data_base_ = o.str_data_base_;
    string_section_end_ = o.string_section_end_;
    lines_ = o.lines_;
    cols_ = o.cols_;
    type_ids_ = o.type_ids_;
    markers_ = o.markers_;
    has_v7_ext_ = o.has_v7_ext_;
    v7_is_expanded_ = o.v7_is_expanded_;
    v7_has_macro_defs_ = o.v7_has_macro_defs_;
    v7_expanded_root_ = o.v7_expanded_root_;
    v7_macro_fingerprint_ = o.v7_macro_fingerprint_;
    v7_interface_hash_ = o.v7_interface_hash_;
    v7_body_hash_ = o.v7_body_hash_;
    float_vals_ = o.float_vals_;
    parents_ = o.parents_;
    param_annot_data_ = o.param_annot_data_;
    cap_require_counts_ = o.cap_require_counts_;
    name_lines_ = o.name_lines_;
    name_cols_ = o.name_cols_;
    provenances_ = o.provenances_;
    match_info_ptr_ = o.match_info_ptr_;
    match_info_bytes_ = o.match_info_bytes_;
    match_info_count_ = o.match_info_count_;
    tags_u32_ = o.tags_u32_;
    child_offsets_ = o.child_offsets_;
    direct_sym_ids_ = o.direct_sym_ids_;
    direct_param_data_ = o.direct_param_data_;
    raw_string_buf_ptr_ = o.raw_string_buf_ptr_;
    raw_string_buf_bytes_ = o.raw_string_buf_bytes_;
}

MappedCache::~MappedCache() {
    if (valid() && !backing_pin_) {
        munmap(data_, file_size_);
    }
}

NodeView MappedCache::get(NodeId id) const {
    if (id >= num_nodes_)
        return {};
    auto child_begin = cum_begins_[id];
    auto child_cnt = child_count_per_node_[id];
    return NodeView{
        .id = id,
        .tag = static_cast<NodeTag>(tags_[id]),
        .int_value = int_vals_[id],
        .float_value = float_vals_ ? float_vals_[id] : 0.0,
        .sym_id = sym_ids_[id],
        .line = lines_[id],
        .col = cols_[id],
        .name_line = name_lines_ ? name_lines_[id] : 0,
        .name_col = name_cols_ ? name_cols_[id] : 0,
        .type_id = type_ids_ ? type_ids_[id] : 0,
        .children = std::span(child_data_ + child_begin, child_cnt),
        .params = std::span(param_data_ + param_begins_[id], param_counts_[id]),
        .param_annotations =
            param_annot_data_ ? std::span(param_annot_data_ + param_begins_[id], param_counts_[id])
                              : std::span<const NodeId>{},
        .marker = markers_ ? static_cast<SyntaxMarker>(markers_[id]) : SyntaxMarker::User,
    };
}

std::string_view MappedCache::resolve(SymId id) const {
    if (!header_ || id >= header_->num_strings || !str_offsets_ || !str_data_base_)
        return "";
    const auto str_off = static_cast<std::uint64_t>(header_->string_offset);
    if (string_section_end_ <= str_off || string_section_end_ > file_size_)
        return "";
    const std::uint64_t section_len = string_section_end_ - str_off;
    const auto off = static_cast<std::uint64_t>(str_offsets_[id]);
    if (off > section_len || section_len - off < 4)
        return "";
    std::uint32_t len = 0;
    std::memcpy(&len, str_data_base_ + off, 4);
    if (static_cast<std::uint64_t>(len) > section_len - off - 4)
        return "";
    return std::string_view(reinterpret_cast<const char*>(str_data_base_ + off + 4), len);
}

bool MappedCache::restore_to_flat_ast(FlatAST& flat, StringPool& pool,
                                      std::shared_ptr<const void> pin) const {
    if (!valid() || !has_v7_ext_ || num_nodes_ == 0 || root_ >= num_nodes_)
        return false;

    const bool use_zero_copy =
        (pin != nullptr && pool.empty_for_readonly_bind() && raw_string_buf_ptr_ != nullptr &&
         child_offsets_ != nullptr && direct_sym_ids_ != nullptr);
    if (use_zero_copy && match_info_count_ == 0) {
        if (!pool.bind_readonly_buf(raw_string_buf_ptr_, raw_string_buf_bytes_, pin))
            return false;
        FlatAST::CacheBulkData bulk;
        bulk.num_nodes = static_cast<std::uint32_t>(num_nodes_);
        bulk.root = root_;
        bulk.tags = tags_;
        bulk.int_vals = int_vals_;
        bulk.float_vals = float_vals_;
        bulk.sym_ids = direct_sym_ids_;
        bulk.child_counts = child_count_per_node_;
        bulk.child_data = child_data_;
        bulk.total_children = static_cast<std::size_t>(total_children_);
        bulk.parents = parents_;
        bulk.param_begins = param_begins_;
        bulk.param_counts = param_counts_;
        bulk.param_data = total_params_ > 0 ? direct_param_data_ : nullptr;
        bulk.param_annot_data = param_annot_data_;
        bulk.total_params = static_cast<std::size_t>(total_params_);
        bulk.cap_require_counts = cap_require_counts_;
        bulk.lines = lines_;
        bulk.cols = cols_;
        bulk.name_lines = name_lines_;
        bulk.name_cols = name_cols_;
        bulk.markers = markers_;
        bulk.provenances = provenances_;
        bulk.type_ids = type_ids_;
        bulk.tags_u32 = tags_u32_;
        bulk.child_offsets = child_offsets_;
        bulk.cache_pin = std::move(pin);
        flat.bulk_load_from_cache(bulk);
        return true;
    }

    const std::uint32_t nstr = header_->num_strings;
    const auto sym_map = pool.bulk_intern([this](std::uint32_t i) { return resolve(i); }, nstr);

    const auto map_sym = [&](SymId raw) -> SymId {
        if (raw == INVALID_SYM)
            return INVALID_SYM;
        return raw < nstr ? sym_map[raw] : INVALID_SYM;
    };

    std::vector<SymId> mapped_syms(num_nodes_, INVALID_SYM);
    for (std::size_t i = 0; i < num_nodes_; ++i) {
        const SymId raw = sym_ids_[i];
        if (raw != INVALID_SYM) {
            if (raw >= nstr)
                return false;
            mapped_syms[i] = sym_map[raw];
        }
    }

    std::vector<SymId> mapped_params(static_cast<std::size_t>(total_params_), INVALID_SYM);
    for (std::size_t i = 0; i < static_cast<std::size_t>(total_params_); ++i) {
        const SymId raw = param_data_[i];
        if (raw != INVALID_SYM) {
            if (raw >= nstr)
                return false;
            mapped_params[i] = sym_map[raw];
        }
    }

    std::vector<FlatAST::CacheBulkMatchEntry> match_entries;
    if (match_info_count_ > 0 && match_info_ptr_ != nullptr) {
        match_entries.reserve(match_info_count_);
        std::size_t pos = 0;
        const auto take_mi = [&](std::size_t bytes) -> const std::uint8_t* {
            if (bytes > match_info_bytes_ || pos > match_info_bytes_ - bytes)
                return nullptr;
            const auto* p = match_info_ptr_ + pos;
            pos += bytes;
            return p;
        };
        for (std::uint32_t i = 0; i < match_info_count_; ++i) {
            const auto* hdr_p = take_mi(::aura::scale::kBits16);
            if (!hdr_p)
                return false;
            FlatAST::CacheBulkMatchEntry entry;
            std::memcpy(&entry.node_id, hdr_p, 4);
            entry.has_wildcard = hdr_p[4] != 0;
            std::uint32_t ucnt = 0;
            std::uint32_t ccnt = 0;
            std::memcpy(&ucnt, hdr_p + 8, 4);
            std::memcpy(&ccnt, hdr_p + 12, 4);
            if (ucnt > match_info_bytes_ / 4 || ccnt > match_info_bytes_ / 4)
                return false;
            const auto* up = take_mi(static_cast<std::size_t>(ucnt) * 4);
            const auto* cp = take_mi(static_cast<std::size_t>(ccnt) * 4);
            if (!up || !cp)
                return false;
            entry.used_constructors.resize(ucnt);
            for (std::uint32_t j = 0; j < ucnt; ++j) {
                SymId rs = INVALID_SYM;
                std::memcpy(&rs, up + static_cast<std::size_t>(j) * 4, 4);
                entry.used_constructors[j] = map_sym(rs);
            }
            entry.candidate_constructors.resize(ccnt);
            for (std::uint32_t j = 0; j < ccnt; ++j) {
                SymId rs = INVALID_SYM;
                std::memcpy(&rs, cp + static_cast<std::size_t>(j) * 4, 4);
                entry.candidate_constructors[j] = map_sym(rs);
            }
            match_entries.push_back(std::move(entry));
        }
    }

    FlatAST::CacheBulkData bulk;
    bulk.num_nodes = static_cast<std::uint32_t>(num_nodes_);
    bulk.root = root_;
    bulk.tags = tags_;
    bulk.int_vals = int_vals_;
    bulk.float_vals = float_vals_;
    bulk.sym_ids = mapped_syms.data();
    bulk.child_counts = child_count_per_node_;
    bulk.child_data = child_data_;
    bulk.total_children = static_cast<std::size_t>(total_children_);
    bulk.parents = parents_;
    bulk.param_begins = param_begins_;
    bulk.param_counts = param_counts_;
    bulk.param_data = mapped_params.empty() ? nullptr : mapped_params.data();
    bulk.param_annot_data = param_annot_data_;
    bulk.total_params = static_cast<std::size_t>(total_params_);
    bulk.cap_require_counts = cap_require_counts_;
    bulk.lines = lines_;
    bulk.cols = cols_;
    bulk.name_lines = name_lines_;
    bulk.name_cols = name_cols_;
    bulk.markers = markers_;
    bulk.provenances = provenances_;
    bulk.type_ids = type_ids_;
    bulk.match_entries = match_entries.empty() ? nullptr : &match_entries;

    flat.bulk_load_from_cache(bulk);
    return true;
}

bool MappedCache::load_ir_index() {
    if (ir_index_loaded_)
        return true;
    ir_index_loaded_ = true;
    ir_bundle_index_.clear();
    ir_entry_function_id_ = 0;
    ir_total_functions_ = 0;
    ir_strings_offset_ = 0;
    ir_num_strings_ = 0;
    ir_section_data_ = nullptr;
    ir_section_size_ = 0;
    has_ir_cache_ = false;
    if (!valid() || !header_)
        return false;
    if (header_->num_functions == 0)
        return true;

    if (file_size_ < kAbFcChecksumSize)
        return false;
    const std::uint64_t payload_size = file_size_ - kAbFcChecksumSize;
    const auto off = static_cast<std::uint64_t>(header_->ir_offset);
    const bool fits = off <= payload_size && payload_size - off >= 4;
    std::uint32_t ir_size = 0;
    if (fits)
        std::memcpy(&ir_size, static_cast<const char*>(data_) + off, 4);
    if (!fits || ir_size < sizeof(V7IrHeader) || payload_size - off - 4 < ir_size)
        return false;

    const auto* ir_data = static_cast<const std::uint8_t*>(data_) + off + 4;
    V7IrHeader hdr;
    std::memcpy(&hdr, ir_data, sizeof(hdr));
    if (hdr.ir_magic != kV7IrMagic || hdr.num_functions > 1000000u || hdr.num_strings > 10000000u ||
        hdr.num_bundles > 1000000u || hdr.strings_offset > ir_size || hdr.index_offset > ir_size) {
        return false;
    }

    std::size_t pos = hdr.index_offset;
    const auto take = [ir_data, ir_size, &pos](std::size_t n) -> const std::uint8_t* {
        if (n > ir_size || pos > ir_size - n)
            return nullptr;
        const auto* p = ir_data + pos;
        pos += n;
        return p;
    };
    const auto read_u32 = [&take](std::uint32_t& dst) -> bool {
        const auto* p = take(4);
        if (!p)
            return false;
        std::memcpy(&dst, p, 4);
        return true;
    };

    ir_bundle_index_.reserve(hdr.num_bundles);
    for (std::uint32_t i = 0; i < hdr.num_bundles; ++i) {
        std::uint32_t name_len = 0;
        if (!read_u32(name_len))
            return false;
        const auto* np = take(name_len);
        if (!np)
            return false;
        IrBundleEntry ent;
        ent.bare_name.assign(reinterpret_cast<const char*>(np), name_len);
        if (!read_u32(ent.func_count) || !read_u32(ent.data_offset) || !read_u32(ent.data_size))
            return false;
        if (ent.data_offset > ir_size || ent.data_size > ir_size - ent.data_offset)
            return false;
        ir_bundle_index_.push_back(std::move(ent));
    }
    if (pos != ir_size)
        return false;

    ir_entry_function_id_ = hdr.entry_function_id;
    ir_total_functions_ = hdr.num_functions;
    ir_strings_offset_ = hdr.strings_offset;
    ir_num_strings_ = hdr.num_strings;
    ir_section_data_ = ir_data;
    ir_section_size_ = ir_size;
    has_ir_cache_ = !ir_bundle_index_.empty();
    return true;
}

bool MappedCache::load_ir_bundle(std::size_t bundle_idx, std::vector<aura::ir::IRFunction>& out) {
    out.clear();
    if (!ir_index_loaded_ && !load_ir_index())
        return false;
    if (bundle_idx >= ir_bundle_index_.size() || ir_section_data_ == nullptr)
        return false;

    if (!ir_strings_loaded_) {
        std::vector<std::string> strs(ir_num_strings_);
        std::size_t spos = ir_strings_offset_;
        for (std::uint32_t i = 0; i < ir_num_strings_; ++i) {
            if (spos + 4 > ir_section_size_)
                return false;
            std::uint32_t len = 0;
            std::memcpy(&len, ir_section_data_ + spos, 4);
            spos += 4;
            if (len > ir_section_size_ - spos)
                return false;
            strs[i].assign(reinterpret_cast<const char*>(ir_section_data_ + spos), len);
            spos += len;
        }
        ir_string_pool_ = std::make_shared<const std::vector<std::string>>(std::move(strs));
        ir_strings_loaded_ = true;
    }

    const auto& ent = ir_bundle_index_[bundle_idx];
    const auto* bdata = ir_section_data_ + ent.data_offset;
    const std::size_t bsize = ent.data_size;
    std::size_t pos = 0;
    aura::ir::IRModule tmp_mod;
    tmp_mod.entry_function_id = ir_entry_function_id_;
    if (ir_string_pool_)
        tmp_mod.string_pool = *ir_string_pool_;
    tmp_mod.functions.resize(ent.func_count);
    for (std::uint32_t fi = 0; fi < ent.func_count; ++fi) {
        if (!deserialize_ir_func_v7(bdata, bsize, pos, tmp_mod.functions[fi]))
            return false;
    }
    if (pos != bsize || !aura::ir::validate_ir_module(tmp_mod, ir_total_functions_))
        return false;

    out = std::move(tmp_mod.functions);
    return true;
}

bool MappedCache::load_ir() {
    if (ir_loaded_)
        return true;
    ir_loaded_ = true;
    ir_functions_.clear();
    if (!load_ir_index()) {
        has_ir_cache_ = false;
        return false;
    }
    if (ir_bundle_index_.empty())
        return true;
    for (std::size_t bi = 0; bi < ir_bundle_index_.size(); ++bi) {
        std::vector<aura::ir::IRFunction> bfuncs;
        if (!load_ir_bundle(bi, bfuncs)) {
            ir_functions_.clear();
            has_ir_cache_ = false;
            return false;
        }
        for (auto& fn : bfuncs)
            ir_functions_.push_back(std::move(fn));
    }
    return true;
}

bool init_mapped_cache_from_buffer(MappedCache& cache, void* data, std::size_t size,
                                   bool load_ir_now) {
    if (data == nullptr || size < sizeof(CacheHeader) + kAbFcChecksumSize)
        return false;
    auto* hdr = static_cast<const CacheHeader*>(data);
    // Version gate + content checksum run BEFORE section/structure validation
    // (Issue #6138). Older v7 .abfc files invalidate and rebuild from source.
    if (hdr->version != kCacheVersionV8)
        return false;
    if (!verify_abfc_checksum(data, size))
        return false;
    cache.data_ = data;
    cache.file_size_ = size;
    const std::uint64_t payload_size = cache.file_size_ - kAbFcChecksumSize;
    if (cache_validate_header(hdr, payload_size) != 0) {
        cache.data_ = nullptr;
        cache.file_size_ = 0;
        return false;
    }

    cache.header_ = hdr;
    cache.num_nodes_ = hdr->num_nodes;
    cache.root_ = static_cast<NodeId>(hdr->content_hash);
    if (!setup_pointers(cache)) {
        cache.data_ = nullptr;
        cache.file_size_ = 0;
        cache.header_ = nullptr;
        return false;
    }

    // Wire up string table
    std::uint64_t str_end = payload_size;
    if (hdr->ir_offset > hdr->string_offset && hdr->ir_offset <= payload_size)
        str_end = hdr->ir_offset;
    cache.string_section_end_ = str_end;
    if (hdr->num_strings > 0) {
        const auto str_off = static_cast<std::uint64_t>(hdr->string_offset);
        const auto table = 4 + static_cast<std::uint64_t>(hdr->num_strings) * 4;
        if (str_off > cache.file_size_ || table > cache.file_size_ - str_off) {
            cache.data_ = nullptr;
            cache.file_size_ = 0;
            cache.header_ = nullptr;
            return false;
        }
        auto* sp = static_cast<const std::uint8_t*>(data) + str_off;
        cache.str_offsets_ = reinterpret_cast<const std::uint32_t*>(sp + 4);
        cache.str_data_base_ = sp;
    }

    if (load_ir_now) {
        if (!cache.load_ir()) {
            cache.data_ = nullptr;
            cache.file_size_ = 0;
            cache.header_ = nullptr;
            return false;
        }
    }

    return true;
}

MappedCache open_cache(const std::string& path, bool load_ir_now) {
    MappedCache cache;
    if (path.empty() || !cache_parent_trusted(path))
        return cache;

    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return cache;

    struct stat st;
    if (::fstat(fd, &st) < 0) {
        ::close(fd);
        return cache;
    }
    const bool regular = S_ISREG(st.st_mode);
    const bool owned = st.st_uid == static_cast<uid_t>(::geteuid());
    const bool priv = (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
    const bool sized = st.st_size >= static_cast<off_t>(sizeof(CacheHeader) + kAbFcChecksumSize);
    if (!regular || !owned || !priv || !sized) {
        ::close(fd);
        return cache;
    }
    const auto fsize = static_cast<std::size_t>(st.st_size);

    void* data = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (data == MAP_FAILED) {
        return cache;
    }

    if (!init_mapped_cache_from_buffer(cache, data, fsize, load_ir_now)) {
        ::munmap(data, fsize);
        return MappedCache{};
    }

    return cache;
}

extern "C" int aura_open_readonly_nofollow(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0')
        return -1;
    return ::open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
}

MappedCache open_cache_from_memory(const void* data, std::size_t size,
                                   std::shared_ptr<const void> backing_pin, bool load_ir_now) {
    MappedCache cache;
    if (data == nullptr || size < sizeof(CacheHeader) + kAbFcChecksumSize || !backing_pin)
        return cache;
    cache.backing_pin_ = std::move(backing_pin);
    if (!init_mapped_cache_from_buffer(cache, const_cast<void*>(data), size, load_ir_now)) {
        cache.backing_pin_.reset();
        return MappedCache{};
    }
    return cache;
}

bool remove_cache(const std::string& path) {
    return std::filesystem::remove(path);
}

} // namespace aura::compiler::cache
