module;
#include <cstddef>
#include <cstdint>

export module aura.compiler.cache;

import std;
import aura.core;
import aura.compiler.ir;

using namespace aura::ast;

namespace aura::compiler::cache {

export class MappedCache; // forward decl for friend
// setup_pointers defined in cache_impl.cpp (helper, internal linkage)

// ── File header (72 bytes) ────────────────────────────────────
export struct CacheHeader {
    std::uint64_t node_offset;   // 8
    std::uint64_t string_offset; // 8
    std::uint64_t ir_offset;     // 8
    std::uint64_t source_mtime;  // 8
    std::uint64_t content_hash;  // 8
    char magic[8];               // 8
    std::uint32_t version;       // 4
    std::uint32_t num_nodes;     // 4
    std::uint32_t num_strings;   // 4
    std::uint32_t num_functions; // 4
    std::uint32_t sig_offset;    // 4
    std::uint32_t sig_size;      // 4
};
static_assert(sizeof(CacheHeader) == 72, "CacheHeader must be 72 bytes");

// Issue #6100 (I2): optional metadata for .abfc v7 writes (expanded AST +
// macro dependency fingerprint).
export struct CacheWriteOptions {
    NodeId expanded_root = NULL_NODE;
    bool is_expanded = false;
    bool has_macro_defs = false;
    std::uint64_t macro_fingerprint = 0;
    // Issue #6103 (I5): Salsa Red-Green interface and body fingerprints.
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
};

// ── Mapped cache — mmap'd read-only FlatAST + StringPool ─────
export class MappedCache {
public:
    MappedCache() = default;
    MappedCache(const MappedCache&) = delete;
    MappedCache& operator=(const MappedCache&) = delete;
    MappedCache(MappedCache&&) noexcept;
    MappedCache& operator=(MappedCache&&) noexcept;
    ~MappedCache();

    bool valid() const { return data_ != nullptr; }
    [[nodiscard]] std::uint32_t version() const { return header_ ? header_->version : 0; }

    // FlatAST node access (compatible with NodeView)
    NodeView get(NodeId id) const;
    NodeId root() const { return root_; }
    std::size_t size() const { return num_nodes_; }

    // StringPool access (O(1) via offset array)
    std::string_view resolve(SymId id) const;

    // Issue #73 Phase 2: per-node TypeId accessor. 0 means DYNAMIC /
    // unknown (or no type_ids column in this cache file). Cheap,
    // bounds-checked.
    std::uint32_t type_id(NodeId id) const {
        if (id >= num_nodes_ || !type_ids_)
            return 0;
        return type_ids_[id];
    }

    // Issue #6100 (I2): restore full FlatAST + StringPool from v7 columns,
    // skipping parse_to_flat. When pin holds this MappedCache alive and
    // pool is fresh, binds SoA columns + StringPool as zero-copy read-only
    // views over the mmapped .abfc.
    bool restore_to_flat_ast(FlatAST& flat, StringPool& pool,
                             std::shared_ptr<const void> pin = {}) const;

    struct IrBundleEntry {
        std::string bare_name;
        std::uint32_t func_count = 0;
        std::uint32_t data_offset = 0;
        std::uint32_t data_size = 0;
    };

    [[nodiscard]] bool has_v7_ast() const { return has_v7_ext_; }
    [[nodiscard]] bool is_expanded_ast() const { return v7_is_expanded_; }
    [[nodiscard]] bool has_macro_defs() const { return v7_has_macro_defs_; }
    [[nodiscard]] NodeId expanded_root() const { return v7_expanded_root_; }
    [[nodiscard]] std::uint64_t macro_fingerprint() const { return v7_macro_fingerprint_; }
    [[nodiscard]] std::uint64_t interface_hash() const { return v7_interface_hash_; }
    [[nodiscard]] std::uint64_t body_hash() const { return v7_body_hash_; }

private:
    friend MappedCache open_cache(const std::string& path, bool load_ir);
    friend MappedCache open_cache_from_memory(const void* data, std::size_t size,
                                              std::shared_ptr<const void> backing_pin,
                                              bool load_ir);
    friend bool setup_pointers(MappedCache& cache);
    friend bool init_mapped_cache_from_buffer(MappedCache& cache, void* data, std::size_t size,
                                              bool load_ir_now);

    void copy_pointers(const MappedCache& other);

    void* data_ = nullptr; // mmap base or slice base inside backing_pin_
    std::size_t file_size_ = 0;
    // Issue #6104 (I6): when non-null, data_ is a read-only slice inside a
    // shared .abfb super-bundle mapping; destructor releases pin instead of munmap.
    std::shared_ptr<const void> backing_pin_;

    // Pointers into mmap region (set by open_cache)
    const CacheHeader* header_ = nullptr;

    // Column pointers (from node_offset)
    const std::uint8_t* tags_ = nullptr;
    const std::int64_t* int_vals_ = nullptr;
    const SymId* sym_ids_ = nullptr;
    const std::uint32_t* child_count_per_node_ = nullptr;
    const NodeId* child_data_ = nullptr;
    std::uint64_t total_children_ = 0;
    std::vector<std::uint32_t> cum_begins_;
    const std::uint32_t* param_begins_ = nullptr;
    const std::uint32_t* param_counts_ = nullptr;
    const SymId* param_data_ = nullptr;
    std::uint64_t total_params_ = 0;
    const std::uint32_t* type_ids_ = nullptr;
    const std::uint32_t* lines_ = nullptr;
    const std::uint32_t* cols_ = nullptr;
    const std::uint8_t* markers_ = nullptr;

    // Issue #6100 (I2): v7 extended FlatAST columns (from V7AstExtHeader)
    bool has_v7_ext_ = false;
    bool v7_is_expanded_ = false;
    bool v7_has_macro_defs_ = false;
    NodeId v7_expanded_root_ = NULL_NODE;
    std::uint64_t v7_macro_fingerprint_ = 0;
    std::uint64_t v7_interface_hash_ = 0;
    std::uint64_t v7_body_hash_ = 0;
    const double* float_vals_ = nullptr;
    const NodeId* parents_ = nullptr;
    const NodeId* param_annot_data_ = nullptr;
    const std::uint32_t* cap_require_counts_ = nullptr;
    const std::uint32_t* name_lines_ = nullptr;
    const std::uint32_t* name_cols_ = nullptr;
    const std::uint32_t* provenances_ = nullptr;
    const std::uint8_t* match_info_ptr_ = nullptr;
    std::size_t match_info_bytes_ = 0;
    std::uint32_t match_info_count_ = 0;
    const std::uint32_t* tags_u32_ = nullptr;
    const std::uint32_t* child_offsets_ = nullptr;
    const SymId* direct_sym_ids_ = nullptr;
    const SymId* direct_param_data_ = nullptr;
    const char* raw_string_buf_ptr_ = nullptr;
    std::size_t raw_string_buf_bytes_ = 0;

    // String pool pointers (from string_offset)
    // Layout: [num_strings:u32, offsets[num_strings]:u32, [len:u32,data:char[]]...]
    const std::uint32_t* str_offsets_ = nullptr;
    const std::uint8_t* str_data_base_ = nullptr;
    // Exclusive end of the string section (absolute file offset).
    std::uint64_t string_section_end_ = 0;

    // IR module cache (loaded from ir_offset)
    std::vector<aura::ir::IRFunction> ir_functions_;
    std::vector<IrBundleEntry> ir_bundle_index_;
    std::uint32_t ir_entry_function_id_ = 0;
    std::uint32_t ir_total_functions_ = 0;
    std::uint32_t ir_strings_offset_ = 0;
    std::uint32_t ir_num_strings_ = 0;
    const std::uint8_t* ir_section_data_ = nullptr;
    std::size_t ir_section_size_ = 0;
    std::shared_ptr<const std::vector<std::string>> ir_string_pool_;
    bool has_ir_cache_ = false;
    bool ir_loaded_ = false;
    bool ir_index_loaded_ = false;
    bool ir_strings_loaded_ = false;

    NodeId root_ = NULL_NODE;
    std::size_t num_nodes_ = 0;

public:
    // IR module access
    // Issue #6100 (I2): lazy IR section decode — load_ir_index() reads only
    // the compact bundle index table (<0.1 ms), and load_ir_bundle() decodes
    // one bare define bundle on demand. load_ir() decodes all bundles eagerly.
    bool load_ir_index();
    bool load_ir_bundle(std::size_t bundle_idx, std::vector<aura::ir::IRFunction>& out);
    bool load_ir();
    bool has_ir() const { return has_ir_cache_; }
    const std::vector<IrBundleEntry>& ir_bundles() const { return ir_bundle_index_; }
    const std::vector<aura::ir::IRFunction>& ir_functions() const { return ir_functions_; }
    std::uint32_t ir_entry() const { return ir_entry_function_id_; }
    const std::vector<std::string>& ir_strings() const {
        static const std::vector<std::string> kEmpty;
        return ir_string_pool_ ? *ir_string_pool_ : kEmpty;
    }
    [[nodiscard]] std::shared_ptr<const std::vector<std::string>> ir_strings_shared() const {
        return ir_string_pool_;
    }
    // Signature data access (embedded .aura-type)
    bool has_sig() const { return header_ && header_->sig_offset > 0 && header_->sig_size > 0; }
    std::string_view sig_data() const {
        if (!has_sig() || !data_)
            return {};
        const auto off = static_cast<std::uint64_t>(header_->sig_offset);
        const auto span = static_cast<std::uint64_t>(header_->sig_size) + 4;
        if (off > file_size_ || span > file_size_ - off)
            return {};
        // 跳过 4 字节的 size 前缀
        return {static_cast<const char*>(data_) + off + 4, header_->sig_size};
    }
};

// ── Public API ────────────────────────────────────────────────

// Write FlatAST + StringPool to a cache file.
export bool write_cache(const std::string& path, const FlatAST& flat, const StringPool& pool,
                        NodeId root, std::uint64_t source_mtime = 0,
                        const aura::ir::IRModule* ir_mod = nullptr,
                        const std::string* sig_data = nullptr,
                        const CacheWriteOptions* opts = nullptr);

// Open a cache file via mmap (zero-copy read).
export MappedCache open_cache(const std::string& path, bool load_ir = true);

// Issue #6104 (I6): Open a MappedCache directly from a read-only memory slice
// inside a shared .abfb super-bundle mapping (zero extra open/stat/mmap).
export MappedCache open_cache_from_memory(const void* data, std::size_t size,
                                          std::shared_ptr<const void> backing_pin,
                                          bool load_ir = true);

// Delete a cache file.
export bool remove_cache(const std::string& path);

} // namespace aura::compiler::cache
