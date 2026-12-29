#ifndef AURA_COMPILER_TENANT_STAMP_ARRAY_HH
#define AURA_COMPILER_TENANT_STAMP_ARRAY_HH

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace aura::compiler {

// Issues #6338/#6340: lossless per-slot tenant stamps. Most blocks contain only
// "never stamped" and one or two tenants, so slots are encoded as 2-bit or
// 8-bit indices into a per-array dictionary. Fully uniform blocks store no
// slot array. Arbitrary 64-bit tenant ids remain exact through wide fallback.
class TenantStampArray {
public:
    static constexpr std::size_t kShift = 11;
    static constexpr std::size_t kSlots = std::size_t{1} << kShift;
    static constexpr std::size_t kMask = kSlots - 1;

private:
    enum class Kind : std::uint8_t { Uniform, TwoBit, EightBit, Wide };
    struct Free {
        void operator()(void* pointer) const noexcept {
            ::operator delete(pointer, std::align_val_t{8});
        }
    };
    class Page {
        friend class TenantStampArray;
        std::uint64_t uniform_ = 0;
        std::unique_ptr<void, Free> data_;
        Kind kind_ = Kind::Uniform;

    public:
        Page() = default;
    };

    [[nodiscard]] static std::span<std::uint8_t> bytes(Page& page) noexcept {
        return {static_cast<std::uint8_t*>(page.data_.get()), bytes_for(page.kind_)};
    }
    [[nodiscard]] static std::span<const std::uint8_t> bytes(const Page& page) noexcept {
        return {static_cast<const std::uint8_t*>(page.data_.get()), bytes_for(page.kind_)};
    }
    [[nodiscard]] static std::span<std::uint64_t> wide(Page& page) noexcept {
        return {static_cast<std::uint64_t*>(page.data_.get()), kSlots};
    }
    [[nodiscard]] static std::span<const std::uint64_t> wide(const Page& page) noexcept {
        return {static_cast<const std::uint64_t*>(page.data_.get()), kSlots};
    }
    [[nodiscard]] static constexpr std::size_t shift_of(std::size_t offset) noexcept {
        return (offset & std::size_t{3}) * 2;
    }
    [[nodiscard]] static constexpr unsigned two_bit(std::uint8_t packed,
                                                    std::size_t offset) noexcept {
        return (static_cast<unsigned>(packed) >> shift_of(offset)) & 3u;
    }

public:
    class Ref {
    public:
        Ref(TenantStampArray* owner, std::size_t index) noexcept
            : owner_(owner)
            , index_(index) {}
        Ref(const Ref&) = default;
        Ref(Ref&&) = default;
        ~Ref() = default;
        Ref& operator=(std::uint64_t value) {
            owner_->set(SlotIndex{index_}, value);
            return *this;
        }
        Ref& operator=(const Ref& other) {
            if (this != &other)
                owner_->set(SlotIndex{index_}, other.value());
            return *this;
        }
        Ref& operator=(Ref&& other) noexcept = delete;
        [[nodiscard]] std::uint64_t value() const noexcept { return owner_->get(index_); }
        explicit operator std::uint64_t() const noexcept { return owner_->get(index_); }

    private:
        TenantStampArray* owner_;
        std::size_t index_;
    };

    TenantStampArray() = default;
    TenantStampArray(TenantStampArray&& other) noexcept
        : pages_(std::move(other.pages_))
        , dict_(std::move(other.dict_))
        , size_(std::exchange(other.size_, 0))
        , last_code_(std::exchange(other.last_code_, 0)) {}
    TenantStampArray& operator=(TenantStampArray&& other) noexcept {
        if (this != &other) {
            pages_ = std::move(other.pages_);
            dict_ = std::move(other.dict_);
            size_ = std::exchange(other.size_, 0);
            last_code_ = std::exchange(other.last_code_, 0);
        }
        return *this;
    }
    TenantStampArray(const TenantStampArray& other) { copy_from(other); }
    TenantStampArray& operator=(const TenantStampArray& other) {
        if (this != &other) {
            TenantStampArray tmp(other);
            *this = std::move(tmp);
        }
        return *this;
    }
    ~TenantStampArray() = default;

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    // Capacity expressed in equivalent 64-bit slots, matching the existing
    // high-water checks that decide when to shrink the side tables.
    [[nodiscard]] std::size_t capacity() const noexcept {
        return (storage_bytes() + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
    }

    [[nodiscard]] std::uint64_t get(std::size_t index) const noexcept {
        const Page& page = pages_[index >> kShift];
        const std::size_t offset = index & kMask;
        switch (page.kind_) {
            case Kind::Uniform:
                return page.uniform_;
            case Kind::TwoBit:
                return dict_[two_bit(bytes(page)[offset >> 2u], offset)];
            case Kind::EightBit:
                return dict_[bytes(page)[offset]];
            case Kind::Wide:
                return wide(page)[offset];
        }
        return 0;
    }

    [[nodiscard]] std::uint64_t operator[](std::size_t index) const noexcept
#if defined(__cpp_contracts)
        pre(index < size_)
#endif
    {
        return get(index);
    }
    Ref operator[](std::size_t index) noexcept
#if defined(__cpp_contracts)
        pre(index < size_)
#endif
    {
        return {this, index};
    }

    void fill(std::size_t begin, std::size_t end, std::uint64_t value) {
        while (begin < end) {
            const std::size_t page_index = begin >> kShift;
            if ((begin & kMask) == 0 && end - begin >= kSlots) {
                Page& page = pages_[page_index];
                page.data_.reset();
                page.kind_ = Kind::Uniform;
                page.uniform_ = value;
                begin += kSlots;
                continue;
            }
            // The first write establishes an encoding that represents value.
            set(SlotIndex{begin++}, value);
            Page& page = pages_[page_index];
            const auto page_end = std::min(end, (page_index + 1) << kShift);
            if (begin >= page_end)
                continue;
            if (page.kind_ == Kind::Uniform) {
                begin = page_end;
                continue;
            }
            if (page.kind_ == Kind::Wide) {
                const auto slots = wide(page);
                for (std::size_t index = begin; index < page_end; ++index)
                    slots[index & kMask] = value;
            } else {
                const std::size_t code = last_code_;
                for (std::size_t index = begin; index < page_end; ++index)
                    store_code(page, index & kMask, code);
            }
            begin = page_end;
        }
    }

    void resize(std::size_t count, std::uint64_t value = 0) {
        if (count < size_) {
            const std::size_t keep_pages = (count + kMask) >> kShift;
            if (pages_.size() > keep_pages)
                pages_.erase(std::next(pages_.begin(), static_cast<std::ptrdiff_t>(keep_pages)),
                             pages_.end());
            // Erased logical slots must not reappear if the array grows again.
            for (std::size_t index = count; index < size_ && index < keep_pages * kSlots; ++index) {
                const Page& page = pages_[index >> kShift];
                if (page.kind_ == Kind::Uniform && page.uniform_ == 0)
                    break;
                set(SlotIndex{index}, 0);
            }
            size_ = count;
            return;
        }
        if (count == size_)
            return;
        const std::size_t old = size_;
        const std::size_t need = (count + kMask) >> kShift;
        if (pages_.size() < need)
            pages_.resize(need);
        size_ = count;
        if (value == 0) {
            // New pages and previously trimmed tails contain zero.
            return;
        }
        fill(old, count, value);
    }

    void clear() noexcept {
        pages_.clear();
        size_ = 0;
        dict_.clear();
        last_code_ = 0;
    }

    void shrink_to_fit() {
        pages_.shrink_to_fit();
        dict_.shrink_to_fit();
    }

private:
    enum class SlotIndex : std::size_t {};
    void set(SlotIndex slot, std::uint64_t value) {
        const auto index = static_cast<std::size_t>(slot);
        const std::size_t page_index = index >> kShift;
        Page& page = pages_[page_index];
        const std::size_t offset = index & kMask;
        if (page.kind_ == Kind::Uniform) {
            if (page.uniform_ == value)
                return;
            expand(page_index, Width::Two);
        }
        if (page.kind_ == Kind::Wide) {
            wide(page)[offset] = value;
            return;
        }
        std::size_t code = find_code(value);
        if (code == kNotFound) {
            if (dict_.size() < 256) {
                dict_.push_back(value);
                code = dict_.size() - 1;
            } else {
                expand(page_index, Width::Wide);
                wide(page)[offset] = value;
                return;
            }
        }
        last_code_ = code;
        if (page.kind_ == Kind::TwoBit && code >= 4)
            expand(page_index, Width::Eight);
        store_code(page, offset, code);
    }

    static constexpr std::size_t kNotFound = std::numeric_limits<std::size_t>::max();
    enum class Width : std::uint8_t { Two, Eight, Wide };

    [[nodiscard]] std::size_t find_code(std::uint64_t value) const noexcept {
        if (last_code_ < dict_.size() && dict_[last_code_] == value)
            return last_code_;
        for (std::size_t code = 0; code < dict_.size(); ++code)
            if (dict_[code] == value)
                return code;
        return kNotFound;
    }

    static constexpr std::size_t bytes_for(Kind kind) noexcept {
        switch (kind) {
            case Kind::Uniform:
                return 0;
            case Kind::TwoBit:
                return kSlots / 4;
            case Kind::EightBit:
                return kSlots;
            case Kind::Wide:
                return kSlots * sizeof(std::uint64_t);
        }
        return 0;
    }
    static std::unique_ptr<void, Free> allocate(Kind kind) {
        return std::unique_ptr<void, Free>(::operator new(bytes_for(kind), std::align_val_t{8}));
    }

    [[nodiscard]] std::size_t storage_bytes() const noexcept {
        std::size_t total =
            pages_.capacity() * sizeof(Page) + dict_.capacity() * sizeof(std::uint64_t);
        for (const auto& page : pages_)
            total += bytes_for(page.kind_);
        return total;
    }

    static void store_code(Page& page, std::size_t offset, std::size_t code) noexcept {
        const auto packed = bytes(page);
        if (page.kind_ == Kind::TwoBit) {
            const std::size_t shift = shift_of(offset);
            auto& cell = packed[offset >> 2u];
            const unsigned cleared = static_cast<unsigned>(cell) & ~(3u << shift);
            cell = static_cast<std::uint8_t>(cleared | (static_cast<unsigned>(code) << shift));
        } else {
            packed[offset] = static_cast<std::uint8_t>(code);
        }
    }

    void expand(std::size_t page_index, Width width) {
        Page& old = pages_[page_index];
        Kind target = Kind::TwoBit;
        if (width == Width::Wide)
            target = Kind::Wide;
        else if (width == Width::Eight)
            target = Kind::EightBit;

        if (old.kind_ == Kind::Wide)
            target = Kind::Wide;
        std::size_t uniform_code = 0;
        if (target != Kind::Wide && old.kind_ == Kind::Uniform) {
            uniform_code = find_code(old.uniform_);
            if (uniform_code == kNotFound) {
                if (dict_.size() < 256) {
                    dict_.push_back(old.uniform_);
                    uniform_code = dict_.size() - 1;
                } else {
                    target = Kind::Wide;
                }
            }
            if (target == Kind::TwoBit && uniform_code != kNotFound && uniform_code >= 4)
                target = Kind::EightBit;
        }
        auto data = allocate(target);
        std::memset(data.get(), 0, bytes_for(target));

        // Pages only widen; copy encoded entries directly without a second allocation.
        const std::span<std::uint8_t> output(static_cast<std::uint8_t*>(data.get()),
                                             bytes_for(target));
        const std::span<std::uint64_t> output_wide(static_cast<std::uint64_t*>(data.get()),
                                                   target == Kind::Wide ? kSlots : 0);
        const Page& source = old;
        for (std::size_t offset = 0; offset < kSlots; ++offset) {
            std::size_t code = 0;
            std::uint64_t full = 0;
            switch (source.kind_) {
                case Kind::Uniform:
                    code = uniform_code;
                    full = source.uniform_;
                    break;
                case Kind::TwoBit:
                    code = two_bit(bytes(source)[offset >> 2u], offset);
                    full = dict_[code];
                    break;
                case Kind::EightBit:
                    code = bytes(source)[offset];
                    full = dict_[code];
                    break;
                case Kind::Wide:
                    full = wide(source)[offset];
                    break;
            }
            if (target == Kind::Wide)
                output_wide[offset] = full;
            else if (target == Kind::EightBit)
                output[offset] = static_cast<std::uint8_t>(code);
            else {
                auto& cell = output[offset >> 2u];
                cell = static_cast<std::uint8_t>(static_cast<unsigned>(cell) |
                                                 (static_cast<unsigned>(code) << shift_of(offset)));
            }
        }
        old.data_ = std::move(data);
        old.kind_ = target;
    }

    void copy_from(const TenantStampArray& other) {
        dict_ = other.dict_;
        last_code_ = other.last_code_;
        size_ = other.size_;
        pages_.resize(other.pages_.size());
        auto destination = pages_.begin();
        for (const auto& source : other.pages_) {
            destination->kind_ = source.kind_;
            destination->uniform_ = source.uniform_;
            if (source.data_) {
                destination->data_ = allocate(source.kind_);
                std::memcpy(destination->data_.get(), source.data_.get(), bytes_for(source.kind_));
            }
            ++destination;
        }
    }

    std::vector<Page> pages_;
    std::vector<std::uint64_t> dict_;
    std::size_t size_ = 0;
    std::size_t last_code_ = 0;
};

} // namespace aura::compiler

#endif // AURA_COMPILER_TENANT_STAMP_ARRAY_HH
