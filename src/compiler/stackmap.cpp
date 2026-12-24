// stackmap.cpp - Issue #6172/#6173: LLVM StackMap v3 parser, ELF section
// extraction, JIT layout registry and zero-allocation root walking.
#include "compiler/stackmap.hh"
#include "compiler/gc_roots.hh"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" void aura_pair_roots_push(const std::int64_t*, std::uint32_t) __attribute__((weak));
extern "C" void aura_pair_roots_pop() __attribute__((weak));

namespace aura::compiler::stackmap {
namespace {

    constexpr std::uint8_t kStackMapVersion3 = 3;
    constexpr std::size_t kHeaderBytes = 16;
    constexpr std::size_t kFunctionEntryBytes = 24;
    constexpr std::size_t kRecordHeaderBytes = 16;
    constexpr std::size_t kLocationBytes = 12;
    constexpr std::size_t kRecordTailPad = 8;

    [[nodiscard]] std::uint16_t get_u16(std::span<const std::uint8_t> bytes, std::size_t offset) {
        if (offset + 2 > bytes.size())
            return 0;
        return static_cast<std::uint16_t>(bytes[offset]) |
               static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1]) << 8U);
    }
    [[nodiscard]] std::uint32_t get_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
        if (offset + 4 > bytes.size())
            return 0;
        return static_cast<std::uint32_t>(bytes[offset]) |
               (static_cast<std::uint32_t>(bytes[offset + 1]) << 8U) |
               (static_cast<std::uint32_t>(bytes[offset + 2]) << 16U) |
               (static_cast<std::uint32_t>(bytes[offset + 3]) << 24U);
    }
    [[nodiscard]] std::uint64_t get_u64(std::span<const std::uint8_t> bytes, std::size_t offset) {
        const std::uint64_t low_word = get_u32(bytes, offset);
        const std::uint64_t high_word = get_u32(bytes, offset + 4);
        return low_word | (high_word << 32U);
    }
    [[nodiscard]] std::int32_t get_i32(std::span<const std::uint8_t> bytes, std::size_t offset) {
        return static_cast<std::int32_t>(get_u32(bytes, offset));
    }

    [[nodiscard]] bool fail(std::string* error, const char* reason) {
        if (error != nullptr)
            *error = reason;
        return false;
    }

    std::atomic<std::uint64_t> g_push_count{0};
    std::atomic<std::uint64_t> g_fallback_push_count{0};
    std::atomic<std::uint64_t> g_scan_root_count{0};
    std::atomic<std::uint64_t> g_layout_count{0};
    std::mutex g_layout_mu;
    struct LayoutEntry {
        std::string name;
        JitLayout layout;
    };
    std::vector<LayoutEntry> g_layouts;

    std::mutex g_frame_reg_mu;
    std::array<FrameStack*, 64> g_frame_regs{};
    std::size_t g_frame_reg_count = 0;
    std::atomic<std::uint64_t> g_stackmap_frame_depth{0};
    thread_local FrameStack* t_active_frame_stack = nullptr;

    [[nodiscard]] std::span<FrameStack*> frame_reg_view() noexcept {
        return {g_frame_regs};
    }

    void register_current_stack(FrameStack* const stack) noexcept;
    void unregister_current_stack(const FrameStack* stack) noexcept;

    class ThreadStackRegistrar {
    public:
        explicit ThreadStackRegistrar(FrameStack* value) noexcept
            : stack_(value) {
            register_current_stack(stack_);
        }
        ~ThreadStackRegistrar() { unregister_current_stack(stack_); }
        ThreadStackRegistrar(const ThreadStackRegistrar&) = delete;
        ThreadStackRegistrar& operator=(const ThreadStackRegistrar&) = delete;
        ThreadStackRegistrar(ThreadStackRegistrar&&) = delete;
        ThreadStackRegistrar& operator=(ThreadStackRegistrar&&) = delete;

    private:
        FrameStack* stack_ = nullptr;
    };

    void register_current_stack(FrameStack* const stack) noexcept {
        if (stack == nullptr)
            return;
        const std::scoped_lock lock(g_frame_reg_mu);
        const auto registry = frame_reg_view();
        for (std::size_t idx = 0; idx < g_frame_reg_count; ++idx) {
            if (registry[idx] == stack)
                return;
        }
        if (g_frame_reg_count < registry.size()) {
            registry[g_frame_reg_count] = stack;
            ++g_frame_reg_count;
        }
    }

    void unregister_current_stack(const FrameStack* stack) noexcept {
        if (stack == nullptr)
            return;
        const std::scoped_lock lock(g_frame_reg_mu);
        const auto registry = frame_reg_view();
        for (std::size_t idx = 0; idx < g_frame_reg_count; ++idx) {
            if (registry[idx] != stack)
                continue;
            for (std::size_t next = idx + 1; next < g_frame_reg_count; ++next)
                registry[next - 1] = registry[next];
            --g_frame_reg_count;
            registry[g_frame_reg_count] = nullptr;
            return;
        }
    }

} // namespace

bool parse_stackmap(std::span<const std::uint8_t> bytes, Table& out, std::string* error) {
    out = Table{};
    if (bytes.size() < kHeaderBytes)
        return fail(error, "stackmap section shorter than header");
    out.version = bytes[0];
    if (out.version != kStackMapVersion3)
        return fail(error, "unsupported stackmap version");
    out.function_count = get_u32(bytes, 4);
    out.constant_count = get_u32(bytes, 8);
    out.record_count = get_u32(bytes, 12);
    std::size_t pos = kHeaderBytes;
    if (out.function_count > (bytes.size() / kFunctionEntryBytes))
        return fail(error, "function count exceeds section");
    pos += static_cast<std::size_t>(out.function_count) * kFunctionEntryBytes;
    const std::size_t constants_bytes = static_cast<std::size_t>(out.constant_count) * 8U;
    if (pos + constants_bytes > bytes.size())
        return fail(error, "constants exceed section");
    out.constants.reserve(out.constant_count);
    for (std::uint32_t idx = 0; idx < out.constant_count; ++idx) {
        out.constants.push_back(get_u64(bytes, pos));
        pos += 8U;
    }
    out.records.reserve(out.record_count);
    for (std::uint32_t rec_idx = 0; rec_idx < out.record_count; ++rec_idx) {
        if (pos + kRecordHeaderBytes > bytes.size())
            return fail(error, "truncated stackmap record header");
        Record record;
        record.patchpoint_id = get_u64(bytes, pos);
        record.instruction_offset = get_u32(bytes, pos + 8U);
        const std::uint16_t location_count = get_u16(bytes, pos + 14U);
        pos += kRecordHeaderBytes;
        const std::size_t locations_bytes =
            static_cast<std::size_t>(location_count) * kLocationBytes;
        if (pos + locations_bytes > bytes.size())
            return fail(error, "truncated stackmap locations");
        record.locations.reserve(location_count);
        for (std::uint16_t loc_idx = 0; loc_idx < location_count; ++loc_idx) {
            Location location;
            location.kind = bytes[pos];
            location.size = get_u16(bytes, pos + 2U);
            location.reg = get_u16(bytes, pos + 4U);
            location.offset = get_i32(bytes, pos + 8U);
            location.constant_index = get_u32(bytes, pos + 8U);
            record.locations.push_back(location);
            pos += kLocationBytes;
        }
        if (pos + kRecordTailPad > bytes.size())
            return fail(error, "truncated stackmap record tail");
        pos += kRecordTailPad;
        pos = (pos + 7U) & ~static_cast<std::size_t>(7U);
        if (pos > bytes.size())
            return fail(error, "stackmap record alignment overruns section");
        out.records.push_back(std::move(record));
    }
    return true;
}

bool extract_elf_stackmap_section(std::span<const std::uint8_t> object_bytes,
                                  std::span<const std::uint8_t>& section) {
    section = {};
    if (object_bytes.size() < 64U || object_bytes[0] != 0x7F || object_bytes[1] != 'E' ||
        object_bytes[2] != 'L' || object_bytes[3] != 'F') {
        return false;
    }
    if (object_bytes[4] != 2U || object_bytes[5] != 1U)
        return false;
    const std::uint64_t shoff = get_u64(object_bytes, 40U);
    const std::uint16_t shentsize = get_u16(object_bytes, 58U);
    const std::uint16_t shnum = get_u16(object_bytes, 60U);
    const std::uint16_t shstrndx = get_u16(object_bytes, 62U);
    if (shentsize != 64U || shnum == 0 || shstrndx >= shnum)
        return false;
    const std::uint64_t shstr_off = shoff + static_cast<std::uint64_t>(shstrndx) * shentsize;
    if (shstr_off + 64U > object_bytes.size())
        return false;
    const std::uint64_t shstr_file_off = get_u64(object_bytes, shstr_off + 24U);
    const std::uint64_t shstr_file_size = get_u64(object_bytes, shstr_off + 32U);
    if (shstr_file_off + shstr_file_size > object_bytes.size())
        return false;
    const auto shstr = object_bytes.subspan(static_cast<std::size_t>(shstr_file_off),
                                            static_cast<std::size_t>(shstr_file_size));
    for (std::uint16_t idx = 0; idx < shnum; ++idx) {
        const std::uint64_t entry_off = shoff + static_cast<std::uint64_t>(idx) * shentsize;
        if (entry_off + 64U > object_bytes.size())
            return false;
        const std::uint32_t name_off = get_u32(object_bytes, entry_off);
        if (name_off >= shstr.size())
            continue;
        std::string_view name;
        name = std::string_view(reinterpret_cast<const char*>(shstr.data()), shstr.size());
        if (name_off > name.size())
            continue;
        name.remove_prefix(name_off);
        const auto nul = name.find('\0');
        if (nul != std::string_view::npos)
            name = name.substr(0, nul);
        if (name != ".llvm_stackmaps" && name != "__LLVM_StackMaps")
            continue;
        const std::uint64_t file_off = get_u64(object_bytes, entry_off + 24U);
        const std::uint64_t file_size = get_u64(object_bytes, entry_off + 32U);
        if (file_off + file_size > object_bytes.size())
            return false;
        section = object_bytes.subspan(static_cast<std::size_t>(file_off),
                                       static_cast<std::size_t>(file_size));
        return !section.empty();
    }
    return false;
}

std::uint16_t expected_frame_register() noexcept {
#if defined(__aarch64__)
    return 29U;
#else
    return 6U;
#endif
}

bool register_jit_stackmap(const char* function_name, std::span<const std::uint8_t> object_bytes,
                           std::uint32_t root_count) {
    if (function_name == nullptr || *function_name == '\0')
        return false;
    std::span<const std::uint8_t> section;
    if (!extract_elf_stackmap_section(object_bytes, section))
        return false;
    Table table;
    if (!parse_stackmap(section, table, nullptr))
        return false;
    JitLayout layout;
    layout.root_count = root_count;
    for (const auto& record : table.records) {
        for (const auto& location : record.locations) {
            if ((location.kind == static_cast<std::uint8_t>(LocationKind::Direct) ||
                 location.kind == static_cast<std::uint8_t>(LocationKind::Indirect)) &&
                location.size == 8U) {
                layout.fp_offset = location.offset;
                layout.fp_register = location.reg;
                layout.indirect =
                    location.kind == static_cast<std::uint8_t>(LocationKind::Indirect);
                layout.usable = location.reg == expected_frame_register();
                break;
            }
        }
        if (layout.usable)
            break;
    }
    {
        const std::scoped_lock lock(g_layout_mu);
        bool updated = false;
        for (auto& entry : g_layouts) {
            if (entry.name == function_name) {
                entry.layout = layout;
                updated = true;
                break;
            }
        }
        if (!updated)
            g_layouts.push_back({std::string(function_name), layout});
    }
    g_layout_count.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool lookup_jit_layout(std::string_view function_name, JitLayout& out) {
    const std::scoped_lock lock(g_layout_mu);
    for (const auto& entry : g_layouts) {
        if (entry.name == function_name) {
            out = entry.layout;
            return true;
        }
    }
    return false;
}

std::uint64_t registered_jit_layout_count() noexcept {
    return g_layout_count.load(std::memory_order_relaxed);
}
std::uint64_t stackmap_push_count() noexcept {
    return g_push_count.load(std::memory_order_relaxed);
}
std::uint64_t stackmap_fallback_push_count() noexcept {
    return g_fallback_push_count.load(std::memory_order_relaxed);
}
std::uint64_t stackmap_scan_root_count() noexcept {
    return g_scan_root_count.load(std::memory_order_relaxed);
}
void reset_stackmap_stats_for_test() noexcept {
    g_push_count.store(0, std::memory_order_relaxed);
    g_fallback_push_count.store(0, std::memory_order_relaxed);
    g_scan_root_count.store(0, std::memory_order_relaxed);
}

bool stackmap_roots_enabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("AURA_JIT_STACKMAP_ROOTS");
        return env == nullptr || std::string_view(env) != "0";
    }();
    return enabled;
}

bool FrameStack::push(std::string_view function_name, const void* frame_base,
                      const std::int64_t* fallback_slots, std::uint32_t fallback_count) {
    const std::uint32_t current = depth_.load(std::memory_order_relaxed);
    if (current >= kMaxFrames)
        return false;
    JitLayout layout;
    const bool found = lookup_jit_layout(function_name, layout);
    const bool use_stackmap =
        stackmap_roots_enabled() && found && layout.usable && fallback_count == layout.root_count;
    const std::span<Frame> frame_view(frames_);
    Frame& frame = frame_view[current];
    frame = Frame{};
    frame.frame_base = frame_base;
    frame.using_stackmap = use_stackmap;
    if (use_stackmap) {
        frame.layout = layout;
        stackmap_depth_.fetch_add(1, std::memory_order_relaxed);
        g_stackmap_frame_depth.fetch_add(1, std::memory_order_release);
        g_push_count.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_fallback_push_count.fetch_add(1, std::memory_order_relaxed);
        if (aura_pair_roots_push != nullptr && fallback_slots != nullptr)
            aura_pair_roots_push(fallback_slots, fallback_count);
    }
    depth_.store(current + 1U, std::memory_order_release);
    return true;
}

void FrameStack::pop() noexcept {
    const std::uint32_t current = depth_.load(std::memory_order_acquire);
    if (current == 0)
        return;
    const std::span<Frame> frame_view(frames_);
    const Frame& frame = frame_view[current - 1U];
    if (frame.using_stackmap) {
        stackmap_depth_.fetch_sub(1, std::memory_order_relaxed);
        g_stackmap_frame_depth.fetch_sub(1, std::memory_order_release);
    } else if (aura_pair_roots_pop != nullptr) {
        aura_pair_roots_pop();
    }
    frame_view[current - 1U] = Frame{};
    depth_.store(current - 1U, std::memory_order_release);
}

void FrameStack::scan_all(void (*callback)(std::int64_t, void*), void* user_data) const {
    if (callback == nullptr)
        return;
    const std::uint32_t current = depth_.load(std::memory_order_acquire);
    const std::span<const Frame> frame_view(frames_);
    for (std::uint32_t idx = 0; idx < current; ++idx) {
        const Frame& frame = frame_view[idx];
        if (!frame.using_stackmap || frame.frame_base == nullptr)
            continue;
        const auto base_bits = std::bit_cast<std::uintptr_t>(frame.frame_base);
        auto base_addr = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(base_bits) +
                                                     frame.layout.fp_offset);
        if (frame.layout.indirect) {
            std::uintptr_t pointed = 0;
            const auto* const pointer_slot = std::bit_cast<const void*>(base_addr);
            std::memcpy(&pointed, pointer_slot, sizeof(pointed));
            base_addr = pointed;
        }
        for (std::uint32_t slot = 0; slot < frame.layout.root_count; ++slot) {
            const std::uintptr_t address =
                base_addr + static_cast<std::uintptr_t>(slot) * sizeof(std::int64_t);
            const auto* const slot_ptr = std::bit_cast<const void*>(address);
            std::int64_t raw = 0;
            std::memcpy(&raw, slot_ptr, sizeof(raw));
            callback(raw, user_data);
            g_scan_root_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void FrameStack::enumerate_roots(gc_roots::RootVisitor& visitor) const {
    scan_all([](std::int64_t raw,
                void* ctx) { static_cast<gc_roots::RootVisitor*>(ctx)->visit_raw(raw); },
             &visitor);
}

std::size_t FrameStack::depth() const noexcept {
    return depth_.load(std::memory_order_acquire);
}
std::uint64_t FrameStack::stackmap_frames() const noexcept {
    return stackmap_depth_.load(std::memory_order_relaxed);
}

FrameStack& current_thread_frames() noexcept {
    thread_local FrameStack stack;
    thread_local const ThreadStackRegistrar registrar(&stack);
    if (t_active_frame_stack != nullptr)
        return *t_active_frame_stack;
    return stack;
}

FrameStack* current_active_frame_stack() noexcept {
    return t_active_frame_stack;
}

void set_current_frame_stack(FrameStack* stack) noexcept {
    t_active_frame_stack = stack;
}

void register_frame_stack(FrameStack* stack) noexcept {
    register_current_stack(stack);
}
void unregister_frame_stack(const FrameStack* stack) noexcept {
    unregister_current_stack(stack);
}

void scan_registered_frame_stacks(void (*callback)(std::int64_t, void*), void* user_data) {
    if (callback == nullptr)
        return;
    std::array<FrameStack*, 64> snapshot{};
    const std::span<FrameStack*> snapshot_view(snapshot);
    std::size_t count = 0;
    {
        const std::scoped_lock lock(g_frame_reg_mu);
        count = g_frame_reg_count;
        const auto registry = frame_reg_view();
        for (std::size_t idx = 0; idx < count; ++idx)
            snapshot_view[idx] = registry[idx];
    }
    for (std::size_t idx = 0; idx < count; ++idx) {
        if (snapshot_view[idx] != nullptr)
            snapshot_view[idx]->scan_all(callback, user_data);
    }
}

std::uint64_t registered_frame_stack_count() noexcept {
    const std::scoped_lock lock(g_frame_reg_mu);
    return static_cast<std::uint64_t>(g_frame_reg_count);
}

extern "C" std::uint64_t aura_stackmap_roots_stackmap_depth() noexcept {
    return g_stackmap_frame_depth.load(std::memory_order_acquire);
}

} // namespace aura::compiler::stackmap

extern "C" void aura_stackmap_roots_push(const char* function_name, const void* frame_base,
                                         const std::int64_t* fallback_slots,
                                         std::uint32_t fallback_count) {
    (void)aura::compiler::stackmap::current_thread_frames().push(
        function_name != nullptr ? std::string_view(function_name) : std::string_view(), frame_base,
        fallback_slots, fallback_count);
}

extern "C" void aura_stackmap_roots_pop() {
    aura::compiler::stackmap::current_thread_frames().pop();
}

extern "C" void aura_stackmap_roots_scan_cb(void (*callback)(std::int64_t, void*),
                                            void* user_data) {
    aura::compiler::stackmap::scan_registered_frame_stacks(callback, user_data);
}
