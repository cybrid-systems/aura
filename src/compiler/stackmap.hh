// stackmap.hh - Issue #6172/#6173: LLVM StackMap v3 parser, ELF section
// extractor, JIT layout registry and zero-allocation frame root traversal.
#ifndef AURA_COMPILER_STACKMAP_HH
#define AURA_COMPILER_STACKMAP_HH

#include "compiler/gc_roots.hh"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(__clang__)
#ifndef contract_assert
#define contract_assert(expr) ((void)0)
#endif
#endif

namespace aura::compiler::stackmap {

enum class LocationKind : std::uint8_t {
    Register = 1,
    Direct = 2,
    Indirect = 3,
    Constant = 4,
    ConstantIndex = 5,
};

struct Location {
    std::uint8_t kind = 0;
    std::uint16_t size = 0;
    std::uint16_t reg = 0;
    std::int32_t offset = 0;
    std::uint32_t constant_index = 0;
};

struct Record {
    std::uint64_t patchpoint_id = 0;
    std::uint32_t instruction_offset = 0;
    std::vector<Location> locations;
};

struct Table {
    std::uint8_t version = 0;
    std::uint32_t function_count = 0;
    std::uint32_t constant_count = 0;
    std::uint32_t record_count = 0;
    std::vector<Record> records;
    std::vector<std::uint64_t> constants;
};

[[nodiscard]] bool parse_stackmap(std::span<const std::uint8_t> bytes, Table& out,
                                  std::string* error = nullptr);
[[nodiscard]] bool extract_elf_stackmap_section(std::span<const std::uint8_t> object_bytes,
                                                std::span<const std::uint8_t>& section);

struct JitLayout {
    std::uint32_t root_count = 0;
    std::int32_t fp_offset = 0;
    std::uint16_t fp_register = 0;
    bool indirect = false;
    bool usable = false;
};

[[nodiscard]] std::uint16_t expected_frame_register() noexcept;

// Issue #6231: two-phase parse (lock-free, parallel) and publish (under
// compile_mtx_ after generation validation) so stale compiles cannot overwrite
// a newer live function's GC stackmap layout.
[[nodiscard]] bool parse_jit_stackmap_layout(std::span<const std::uint8_t> object_bytes,
                                             std::uint32_t root_count, JitLayout& out)
    __attribute__((weak));
[[nodiscard]] bool publish_jit_stackmap_layout(const char* function_name, const JitLayout& layout)
    __attribute__((weak));
void unregister_jit_stackmap(std::string_view function_name) __attribute__((weak));
void unregister_jit_stackmap_prefix(std::string_view prefix) __attribute__((weak));

[[nodiscard]] bool register_jit_stackmap(const char* function_name,
                                         std::span<const std::uint8_t> object_bytes,
                                         std::uint32_t root_count) __attribute__((weak));
[[nodiscard]] bool lookup_jit_layout(std::string_view function_name, JitLayout& out);

[[nodiscard]] std::uint64_t registered_jit_layout_count() noexcept;
[[nodiscard]] std::uint64_t stackmap_push_count() noexcept;
[[nodiscard]] std::uint64_t stackmap_fallback_push_count() noexcept;
[[nodiscard]] std::uint64_t stackmap_scan_root_count() noexcept;
[[nodiscard]] std::uint64_t stackmap_null_indirect_count() noexcept;
void reset_stackmap_stats_for_test() noexcept;

// Fixed-capacity fast-path, zero-heap frame descriptor stack. A frame holds
// either a stackmap layout (read roots from frame_base + location) or a
// fallback PairRootCtx slot range for functions without a parsed stackmap.
// Issue #6230: calls deeper than kMaxFrames spill to conservative PairRootCtx
// fallback while tracking overflow_depth_ so pop() never pops a caller's live
// frame; Frame::pushed_fallback_pair_roots enforces exact push/pop symmetry.
class FrameStack {
public:
    static constexpr std::size_t kMaxFrames = 64;

    FrameStack() = default;
    ~FrameStack();
    FrameStack(const FrameStack&) = delete;
    FrameStack& operator=(const FrameStack&) = delete;
    FrameStack(FrameStack&&) = delete;
    FrameStack& operator=(FrameStack&&) = delete;

    [[nodiscard]] bool push(std::string_view function_name, const void* frame_base,
                            const std::int64_t* fallback_slots, std::uint32_t fallback_count);
    void pop() noexcept;
    void scan_all(void (*callback)(std::int64_t, void*), void* user_data) const;
    void enumerate_roots(gc_roots::RootVisitor& visitor) const;
    [[nodiscard]] std::size_t depth() const noexcept;
    [[nodiscard]] std::size_t overflow_depth() const noexcept;
    [[nodiscard]] bool empty() const noexcept { return depth() == 0; }
    [[nodiscard]] std::uint64_t stackmap_frames() const noexcept;

private:
    struct Frame {
        JitLayout layout{};
        const void* frame_base = nullptr;
        bool using_stackmap = false;
        bool pushed_fallback_pair_roots = false;
    };
    Frame frames_[kMaxFrames]{};
    std::atomic<std::uint32_t> depth_{0};
    std::atomic<std::uint32_t> overflow_depth_{0};
    std::atomic<std::uint64_t> stackmap_depth_{0};
    // Cold-path stack recording whether each overflow frame (> kMaxFrames)
    // pushed onto aura_pair_roots so pop() stays strictly balanced.
    std::vector<std::uint8_t> overflow_pushed_pair_roots_;
};

// Issue #6173: active frame stack hook for fiber migration. The default
// thread-local stack is used unless a fiber context installs its own
// FrameStack through ScopedActiveFrameStack.
FrameStack& current_thread_frames() noexcept;
[[nodiscard]] FrameStack* current_active_frame_stack() noexcept;
void set_current_frame_stack(FrameStack* stack) noexcept;

class ScopedActiveFrameStack {
public:
    explicit ScopedActiveFrameStack(FrameStack* stack) noexcept
        : previous_(current_active_frame_stack()) {
        set_current_frame_stack(stack);
    }
    ~ScopedActiveFrameStack() { set_current_frame_stack(previous_); }
    ScopedActiveFrameStack(const ScopedActiveFrameStack&) = delete;
    ScopedActiveFrameStack& operator=(const ScopedActiveFrameStack&) = delete;
    ScopedActiveFrameStack(ScopedActiveFrameStack&&) = delete;
    ScopedActiveFrameStack& operator=(ScopedActiveFrameStack&&) = delete;

private:
    FrameStack* previous_ = nullptr;
};
void register_frame_stack(FrameStack* stack) noexcept;
void unregister_frame_stack(const FrameStack* stack) noexcept;
void scan_registered_frame_stacks(void (*callback)(std::int64_t, void*), void* user_data);
[[nodiscard]] std::uint64_t registered_frame_stack_count() noexcept;

struct RootSource {
    void enumerate_roots(gc_roots::RootVisitor& visitor) const {
        scan_registered_frame_stacks(
            [](std::int64_t raw, void* ctx) {
                static_cast<gc_roots::RootVisitor*>(ctx)->visit_raw(raw);
            },
            &visitor);
    }
};

[[nodiscard]] bool stackmap_roots_enabled() noexcept;

} // namespace aura::compiler::stackmap

extern "C" void aura_stackmap_roots_push(const char* function_name, const void* frame_base,
                                         const std::int64_t* fallback_slots,
                                         std::uint32_t fallback_count) __attribute__((weak));
extern "C" void aura_stackmap_roots_pop() __attribute__((weak));
extern "C" void aura_stackmap_roots_scan_cb(void (*callback)(std::int64_t, void*), void* user_data)
    __attribute__((weak));

#endif // AURA_COMPILER_STACKMAP_HH
