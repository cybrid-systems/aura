// ir_reflect_serialize.cpp — P2996 IR serialize / inspect (aura-reflect)
//
// #2290: non-import-std + -freflection. Cannot `import aura.compiler.ir`
// here because that module graph pulls import std, which conflicts with
// <meta> in the same TU. POD mirrors live in ir_pod_reflect.hh.
// #5159: the IRModule mirror below must match the real layout. Offsets are
// pinned in reflect/ir_module_layout.hh and checked against both types.
// #2291 Phase 4: IRInstruction / IRFunctionHeader / OpcodeArity use only
// auto_serialize / auto_validate / to_json. Full IRModule uses bin_write.

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <array>
#include <cstring>
#include <memory>

#include "reflect/reflect.hh"
#include "reflect/opcode_reflect.hh"
#include "reflect/ir_pod_reflect.hh"
#include "compiler/ir_buffer_abi.h" // #4936 aura_ir_buffer_free

namespace aura::ir {

using IROpcode = aura::ir_pod::IROpcode;
using Region = aura::ir_pod::Region;
using IRInstruction = aura::ir_pod::IRInstruction;

struct BasicBlock {
    std::uint32_t id = 0;
    std::vector<IRInstruction> instructions;
    std::vector<std::uint32_t> successors;
};

struct IRFunction {
    std::uint32_t id = 0;
    std::string name;
    std::uint32_t entry_block = 0;
    std::vector<BasicBlock> blocks;
    std::vector<std::string> params;
    std::vector<std::string> free_vars;
    std::uint32_t local_count = 0;
    std::uint32_t arg_count = 0;
    bool variadic = false;
    Region region = Region::Default;
    std::uint8_t marker = 0;
    std::uint32_t specialized_for = 0;
    std::uint32_t generic_id = 0xFFFFFFFF;
    std::vector<std::uint8_t> escape_map;
    // Issue #5567: per-slot static type column (mirror of the real
    // IRFunction member; layout pinned by ir_module_layout.hh).
    std::vector<std::uint32_t> slot_types;
    // Issue #5569: per-slot TypeTag column.
    std::vector<std::uint8_t> slot_type_tags;
    // Issue #6025: hotness unit key provenance (mirror; not persisted).
    std::uint64_t hot_source_id = 0;
    std::uint32_t hot_define_sym = 0xffffffffu;
    std::uint32_t hot_source_node = 0xffffffffu;
    std::uint32_t hot_body_id = 0xffffffffu;
};

// 16-byte stand-in for std::shared_ptr (ptr + control block). The views are
// process-local and are not written to the cache. Layout must match the
// real shared_ptr so body_source is not read out of the control block.
struct BridgeView {
    const void* ptr = nullptr;
    const void* ctrl = nullptr;
};

struct ClosureBridgeData {
    BridgeView flat{};
    BridgeView pool{};
    std::uint32_t body_id = ~0u;
    std::string body_source;
    std::uint64_t bridge_epoch = 0;
    std::uint8_t source_marker = 0;
    std::uint32_t provenance = 0;
    // Owned source locations (#4931). Nested, same three uint32s as the real NodeLoc.
    struct NodeLoc {
        std::uint32_t node = 0;
        std::uint32_t line = 0;
        std::uint32_t col = 1;
    };
    std::vector<NodeLoc> node_locs;
};

struct IRModule {
    std::vector<IRFunction> functions;
    std::vector<ClosureBridgeData> closure_bridge;
    std::uint32_t entry_function_id = 0;
    std::vector<std::string> string_pool;
    // string_map_ on the real IRModule follows string_pool and is not
    // serialized. Do not append a member here: it would shift nothing
    // above, but the layout check expects string_pool to be last.
};

} // namespace aura::ir

#include "reflect/ir_module_layout.hh"

// ── Buffer ownership for the C ABI below (#4936) ──────────────
// Every buffer this file hands out is allocated by aura_ir_buffer_copy and
// must be released with aura_ir_buffer_free (callers hold it in
// aura::ir::IrBufferPtr). Allocation and release live in this TU only.

extern "C" {

char* aura_ir_buffer_copy(const char* src, size_t size) {
    auto buf = std::make_unique_for_overwrite<char[]>(size);
    std::memcpy(buf.get(), src, size);
    return buf.release();
}

void aura_ir_buffer_free(const char* data) noexcept {
    const std::unique_ptr<const char[]> owned{data};
}

} // extern "C"

// ── Phase 4 POD C ABI (auto_serialize only) ───────────────────

extern "C" {

void aura_ir_instr_serialize(const void* instr, const char** out_data, size_t* out_size) {
    const auto& i = *static_cast<const aura::ir_pod::IRInstruction*>(instr);
    auto vec = aura::ir_pod::pod_serialize(i);
    *out_size = vec.size();
    *out_data = aura_ir_buffer_copy(vec.data(), vec.size());
}

int aura_ir_instr_deserialize(const char* data, size_t size, void* out_instr) {
    std::vector<char> bytes(data, data + size);
    *static_cast<aura::ir_pod::IRInstruction*>(out_instr) =
        aura::ir_pod::pod_deserialize<aura::ir_pod::IRInstruction>(bytes);
    return 1;
}

int aura_ir_instr_validate(const void* instr) {
    const auto& i = *static_cast<const aura::ir_pod::IRInstruction*>(instr);
    return aura::ir_pod::validate_instruction(i) ? 0 : -1;
}

void aura_ir_fn_header_serialize(const void* hdr, const char** out_data, size_t* out_size) {
    const auto& h = *static_cast<const aura::ir_pod::IRFunctionHeader*>(hdr);
    auto vec = aura::ir_pod::pod_serialize(h);
    *out_size = vec.size();
    *out_data = aura_ir_buffer_copy(vec.data(), vec.size());
}

int aura_ir_fn_header_deserialize(const char* data, size_t size, void* out_hdr) {
    std::vector<char> bytes(data, data + size);
    *static_cast<aura::ir_pod::IRFunctionHeader*>(out_hdr) =
        aura::ir_pod::pod_deserialize<aura::ir_pod::IRFunctionHeader>(bytes);
    return 1;
}

int aura_ir_fn_header_validate(const void* hdr) {
    const auto& h = *static_cast<const aura::ir_pod::IRFunctionHeader*>(hdr);
    return aura::ir_pod::validate_function_header(h) ? 0 : -1;
}

void aura_opcode_arity_serialize(const void* ar, const char** out_data, size_t* out_size) {
    const auto& a = *static_cast<const aura::ir_pod::OpcodeArity*>(ar);
    auto vec = aura::ir_pod::pod_serialize(a);
    *out_size = vec.size();
    *out_data = aura_ir_buffer_copy(vec.data(), vec.size());
}

int aura_opcode_arity_deserialize(const char* data, size_t size, void* out_ar) {
    std::vector<char> bytes(data, data + size);
    *static_cast<aura::ir_pod::OpcodeArity*>(out_ar) =
        aura::ir_pod::pod_deserialize<aura::ir_pod::OpcodeArity>(bytes);
    return 1;
}

int aura_opcode_arity_validate(const void* ar) {
    const auto& a = *static_cast<const aura::ir_pod::OpcodeArity*>(ar);
    return aura::ir_pod::validate_opcode_arity(a) ? 0 : -1;
}

} // extern "C"

// ── Full IRModule C-linkage bridge (bin_write path) ───────────

extern "C" {

void aura_ir_serialize(const void* mod, const char** out_data, size_t* out_size) {
    const auto& module = *static_cast<const aura::ir::IRModule*>(mod);
    aura::reflect::Buffer buf;
    aura::reflect::bin_write(buf, module);
    auto vec = buf.take();
    *out_size = vec.size();
    *out_data = aura_ir_buffer_copy(vec.data(), vec.size());
}

void aura_ir_deserialize(const char* data, size_t size, void* out_mod) {
    auto* module = static_cast<aura::ir::IRModule*>(out_mod);
    aura::reflect::BufferReader reader(data, size);
    *module = aura::reflect::bin_read<aura::ir::IRModule>(reader);
    // A rejected vector count leaves a partial module. Drop it so the
    // caller treats the blob as a cache miss (#5213).
    if (reader.failed())
        *module = aura::ir::IRModule{};
}

} // extern "C"

// ── --inspect: auto_to_json dump ────────────────────────────

extern "C" {

char* aura_inspect_ir_json(const void* mod, size_t* out_size) {
    const auto& module = *static_cast<const aura::ir::IRModule*>(mod);
    auto json = aura::reflect::to_json(module);
    *out_size = json.size();
    // +1 copies the terminating NUL std::string keeps after its data.
    return aura_ir_buffer_copy(json.c_str(), json.size() + 1);
}

} // extern "C"
