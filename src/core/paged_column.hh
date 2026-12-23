// paged_column.hh — address-stable paged storage for concurrently-read SoA columns.
//
// A TrackedColumn stores elements in a contiguous std::pmr::vector. Growing it
// reallocates the storage, and a sibling fiber's workspace body reader can be
// loading an old NodeId's column element while the rebind parser appends a new
// node. Even if the old buffer is retained by an allocator, the vector header
// and element addresses move; ArenaSlabResource then reuses the freed range.
//
// PagedTrackedColumn keeps the same COW image / dirty-chunk API as
// TrackedColumn, but stores elements in fixed 2^K pages:
//   * a page is allocated once from the column's PMR resource and never moves;
//   * page pointers are published in a stable directory with release stores
//     and loaded with acquire loads;
//   * growing appends a new page (or a new directory node), never relocating
//     or freeing an old page;
//   * old pages and directory nodes stay alive until the column is destroyed,
//     so a lock-free reader can safely hold a reference into an old page.
//
// Reads return a reference into a page. Writers append into the current tail
// page and publish size only after writing the new slot. Shrink/clear keep the
// allocated pages (and their element objects) until teardown; this is the
// same lifetime model as the old monotonic arena under #5477, made explicit.
//
// Low-level structural storage; the same clang-tidy suppressions as the other
// stable-address heap headers apply (raw page indexing / reinterpretation).
// NOLINTBEGIN(bugprone-branch-clone, bugprone-easily-swappable-parameters,
// cppcoreguidelines-owning-memory, cppcoreguidelines-pro-bounds-array-to-pointer-decay,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic,
// cppcoreguidelines-pro-type-const-cast, cppcoreguidelines-pro-type-reinterpret-cast,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-explicit-constructor, misc-non-private-member-variables-in-classes,
// modernize-use-default-member-init, performance-unnecessary-copy-initialization,
// portability-avoid-pragma-once, readability-identifier-length,
// readability-implicit-bool-conversion)
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/cow_column.hh"

namespace aura::ast::cow {

template <class T, unsigned PageShift = static_cast<unsigned>(chunk_shift<T>())>
class PagedTrackedColumn {
public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using const_pointer = const T*;
    using image_type = ColumnImage<T>;
    using allocator_type = std::pmr::polymorphic_allocator<T>;

    static constexpr unsigned kPageShift = PageShift;
    static constexpr std::size_t kPageSize = std::size_t{1} << kPageShift;
    static constexpr std::size_t kPageMask = kPageSize - 1;
    // Issue #6194: compile-time marker consumed by AddressStableColumn.
    // Published pages never move or get freed before column destruction, so a
    // lock-free reader may retain an element reference across appends.
    static constexpr bool kAddressStableOnAppend = true;
    static constexpr std::size_t kImageShift = image_type::kShift;
    static constexpr std::size_t kImageChunk = image_type::kChunk;
    // First 32 pages are inline (one atomic load on the hot path). Columns
    // larger than that use a lazily allocated 3-level radix extension.
    static constexpr std::size_t kInlinePages = 32;
    static constexpr std::size_t kExtMids = 8;
    static constexpr std::size_t kExtLeavesPerMid = 64;
    static constexpr std::size_t kExtPagesPerLeaf = 256;
    static constexpr std::size_t kExtPagesPerMid = kExtLeavesPerMid * kExtPagesPerLeaf;
    static constexpr std::size_t kMaxPages = kInlinePages + kExtMids * kExtPagesPerMid;

    struct Page {
        alignas(T) std::byte bytes[kPageSize * sizeof(T)];
        std::size_t constructed = 0;

        Page() noexcept
            : constructed(0) {}
    };
    struct LeafDir {
        std::array<std::atomic<Page*>, kExtPagesPerLeaf> pages;

        LeafDir() noexcept {
            for (auto& p : pages)
                p.store(nullptr, std::memory_order_relaxed);
        }
    };
    struct MidDir {
        std::array<std::atomic<LeafDir*>, kExtLeavesPerMid> leaves;

        MidDir() noexcept {
            for (auto& l : leaves)
                l.store(nullptr, std::memory_order_relaxed);
        }
    };

    template <bool Const> class BasicIterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = std::conditional_t<Const, const T*, T*>;
        using reference = std::conditional_t<Const, const T&, T&>;
        using column_type =
            std::conditional_t<Const, const PagedTrackedColumn*, PagedTrackedColumn*>;

        BasicIterator() noexcept = default;
        BasicIterator(column_type col, std::size_t idx) noexcept
            : col_(col)
            , idx_(idx) {}
        template <bool OtherConst>
            requires(Const && !OtherConst)
        BasicIterator(const BasicIterator<OtherConst>& other) noexcept
            : col_(other.col_)
            , idx_(other.idx_) {}

        [[nodiscard]] reference operator*() const noexcept {
            if constexpr (Const)
                return (*col_)[idx_];
            else
                return (*col_)[idx_];
        }
        [[nodiscard]] pointer operator->() const noexcept { return &(**this); }
        BasicIterator& operator++() noexcept {
            ++idx_;
            return *this;
        }
        BasicIterator operator++(int) noexcept {
            BasicIterator tmp = *this;
            ++idx_;
            return tmp;
        }
        BasicIterator& operator--() noexcept {
            --idx_;
            return *this;
        }
        BasicIterator operator--(int) noexcept {
            BasicIterator tmp = *this;
            --idx_;
            return tmp;
        }
        BasicIterator& operator+=(difference_type n) noexcept {
            idx_ = static_cast<std::size_t>(static_cast<difference_type>(idx_) + n);
            return *this;
        }
        BasicIterator& operator-=(difference_type n) noexcept {
            idx_ = static_cast<std::size_t>(static_cast<difference_type>(idx_) - n);
            return *this;
        }
        [[nodiscard]] BasicIterator operator+(difference_type n) const noexcept {
            BasicIterator tmp = *this;
            tmp += n;
            return tmp;
        }
        [[nodiscard]] BasicIterator operator-(difference_type n) const noexcept {
            BasicIterator tmp = *this;
            tmp -= n;
            return tmp;
        }
        [[nodiscard]] difference_type operator-(const BasicIterator& o) const noexcept {
            return static_cast<difference_type>(idx_) - static_cast<difference_type>(o.idx_);
        }
        [[nodiscard]] reference operator[](difference_type n) const noexcept {
            return *(*this + n);
        }
        [[nodiscard]] bool operator==(const BasicIterator& o) const noexcept {
            return col_ == o.col_ && idx_ == o.idx_;
        }
        [[nodiscard]] bool operator!=(const BasicIterator& o) const noexcept {
            return !(*this == o);
        }
        [[nodiscard]] bool operator<(const BasicIterator& o) const noexcept {
            return idx_ < o.idx_;
        }
        [[nodiscard]] bool operator>(const BasicIterator& o) const noexcept {
            return idx_ > o.idx_;
        }
        [[nodiscard]] bool operator<=(const BasicIterator& o) const noexcept {
            return idx_ <= o.idx_;
        }
        [[nodiscard]] bool operator>=(const BasicIterator& o) const noexcept {
            return idx_ >= o.idx_;
        }

    private:
        template <bool> friend class BasicIterator;
        column_type col_ = nullptr;
        std::size_t idx_ = 0;
    };
    using iterator = BasicIterator<false>;
    using const_iterator = BasicIterator<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    PagedTrackedColumn() noexcept
        : resource_(std::pmr::get_default_resource()) {
        init_dirs_();
    }
    explicit PagedTrackedColumn(std::pmr::memory_resource* resource) noexcept
        : resource_(resource != nullptr ? resource : std::pmr::get_default_resource()) {
        init_dirs_();
    }
    template <class A>
        requires requires(const A& a) { a.resource(); }
    explicit PagedTrackedColumn(const A& alloc) noexcept
        : resource_(alloc.resource()) {
        init_dirs_();
    }

    PagedTrackedColumn(const PagedTrackedColumn& o)
        : resource_(o.resource_) {
        init_dirs_();
        const auto n = o.size();
        for (std::size_t i = 0; i < n; ++i)
            push_back(o[i]);
        all_dirty_ = true;
    }
    PagedTrackedColumn(PagedTrackedColumn&& o) noexcept
        : resource_(o.resource_) {
        init_dirs_();
        for (std::size_t i = 0; i < kInlinePages; ++i)
            inline_pages_[i].store(o.inline_pages_[i].exchange(nullptr, std::memory_order_relaxed),
                                   std::memory_order_relaxed);
        for (std::size_t i = 0; i < kExtMids; ++i)
            ext_mids_[i].store(o.ext_mids_[i].exchange(nullptr, std::memory_order_relaxed),
                               std::memory_order_relaxed);
        size_.store(o.size_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        dirty_ = std::move(o.dirty_);
        o.dirty_.clear();
        all_dirty_ = o.all_dirty_;
        o.all_dirty_ = true;
    }
    ~PagedTrackedColumn() { release_all_pages_(); }

    PagedTrackedColumn& operator=(const PagedTrackedColumn& o) {
        if (this != &o) {
            const auto n = o.size();
            for (std::size_t i = 0; i < n; ++i)
                write_copy_(i, o[i]);
            size_.store(n, std::memory_order_release);
            all_dirty_ = true;
        }
        return *this;
    }
    PagedTrackedColumn& operator=(PagedTrackedColumn&& o) noexcept {
        if (this != &o) {
            const auto n = o.size();
            for (std::size_t i = 0; i < n; ++i)
                write_move_(i, o.at_mutable_(i));
            size_.store(n, std::memory_order_release);
            o.size_.store(0, std::memory_order_release);
            all_dirty_ = true;
        }
        return *this;
    }
    template <class Vec>
        requires(!std::same_as<std::remove_cvref_t<Vec>, PagedTrackedColumn> &&
                 requires(Vec&& v) {
                     v.begin();
                     v.end();
                 })
    PagedTrackedColumn& operator=(Vec&& v) {
        std::size_t i = 0;
        for (auto&& elem : v)
            write_forward_(i++, std::forward<decltype(elem)>(elem));
        size_.store(i, std::memory_order_release);
        all_dirty_ = true;
        return *this;
    }

    [[nodiscard]] allocator_type get_allocator() const noexcept {
        return allocator_type{resource_};
    }
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept { return resource_; }

    [[nodiscard]] size_type size() const noexcept { return size_.load(std::memory_order_acquire); }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] size_type capacity() const noexcept { return size(); }
    void reserve(size_type) noexcept {}
    void shrink_to_fit() noexcept {}

    [[nodiscard]] const_reference operator[](size_type i) const noexcept pre(i < size()) {
        const Page* page = read_page_(i >> kPageShift);
        contract_assert(page != nullptr);
        if (page == nullptr) [[unlikely]]
            std::abort();
        return slot_ptr_(const_cast<Page*>(page))[i & kPageMask];
    }
    // Issue #6194: lock-free page-directory read interface (zero locks, zero
    // virtual dispatch). Used by AddressStableColumn to prove the storage is
    // paged rather than a relocatable contiguous vector.
    [[nodiscard]] const void* read_page_ptr(std::size_t page_index) const noexcept {
        return read_page_(page_index);
    }
    [[nodiscard]] reference operator[](size_type i) noexcept { return at_mutable_(i); }
    [[nodiscard]] const_reference at(size_type i) const {
        if (i >= size())
            throw std::out_of_range("PagedTrackedColumn::at");
        return (*this)[i];
    }
    [[nodiscard]] reference at(size_type i) {
        if (i >= size())
            throw std::out_of_range("PagedTrackedColumn::at");
        return (*this)[i];
    }
    [[nodiscard]] const_reference front() const { return (*this)[0]; }
    [[nodiscard]] const_reference back() const { return (*this)[size() - 1]; }
    [[nodiscard]] reference front() { return (*this)[0]; }
    [[nodiscard]] reference back() { return (*this)[size() - 1]; }

    [[nodiscard]] const_iterator begin() const noexcept { return {this, 0}; }
    [[nodiscard]] const_iterator end() const noexcept { return {this, size()}; }
    [[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }
    [[nodiscard]] const_iterator cend() const noexcept { return end(); }
    [[nodiscard]] iterator begin() noexcept { return {this, 0}; }
    [[nodiscard]] iterator end() noexcept { return {this, size()}; }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator{end()};
    }
    [[nodiscard]] const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator{begin()};
    }
    [[nodiscard]] reverse_iterator rbegin() noexcept { return reverse_iterator{end()}; }
    [[nodiscard]] reverse_iterator rend() noexcept { return reverse_iterator{begin()}; }

    friend bool operator==(const PagedTrackedColumn& a, const PagedTrackedColumn& b) {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (!(a[i] == b[i]))
                return false;
        return true;
    }

    template <class U> void push_back(U&& v) {
        const auto i = size_.load(std::memory_order_relaxed);
        contract_assert(i <= size_.load(std::memory_order_relaxed));
        Page* page = ensure_page_(i >> kPageShift);
        contract_assert(page != nullptr);
        write_forward_(i, std::forward<U>(v), page);
        size_.store(i + 1, std::memory_order_release);
        contract_assert(size_.load(std::memory_order_relaxed) == i + 1);
    }
    template <class... A> reference emplace_back(A&&... a) {
        const auto i = size_.load(std::memory_order_relaxed);
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        T* base = slot_ptr_(page);
        if (off < page->constructed) {
            base[off] = T(std::forward<A>(a)...);
        } else {
            construct_holes_(page, off);
            std::construct_at(base + off, std::forward<A>(a)...);
            page->constructed = off + 1;
        }
        mark_(i);
        size_.store(i + 1, std::memory_order_release);
        return base[off];
    }
    void pop_back() noexcept {
        const auto n = size();
        if (n == 0)
            return;
        mark_(n - 1);
        size_.store(n - 1, std::memory_order_release);
    }
    void resize(size_type n) {
        const auto old = size();
        if (n > old) {
            for (std::size_t i = old; i < n; ++i)
                write_default_(i);
        }
        mark_range_(std::min(old, n), std::max(old, n));
        size_.store(n, std::memory_order_release);
    }
    void resize(size_type n, const T& v) {
        const auto old = size();
        if (n > old) {
            for (std::size_t i = old; i < n; ++i)
                write_copy_(i, v);
        }
        mark_range_(std::min(old, n), std::max(old, n));
        size_.store(n, std::memory_order_release);
    }
    void clear() noexcept {
        all_dirty_ = true;
        size_.store(0, std::memory_order_release);
    }
    template <class U>
        requires std::convertible_to<U, T>
    void assign(size_type n, const U& v) {
        const T value(v);
        for (std::size_t i = 0; i < n; ++i)
            write_copy_(i, value);
        size_.store(n, std::memory_order_release);
        all_dirty_ = true;
    }
    template <class It>
        requires requires(It it) {
            *it;
            ++it;
        }
    void assign(It first, It last) {
        std::size_t i = 0;
        for (; first != last; ++first)
            write_forward_(i++, *first);
        size_.store(i, std::memory_order_release);
        all_dirty_ = true;
    }
    void assign_from_raw(const T* p, size_type n) {
        for (std::size_t i = 0; i < n; ++i)
            write_copy_(i, p[i]);
        size_.store(n, std::memory_order_release);
        all_dirty_ = true;
    }

    iterator insert(const_iterator pos, const T& v) {
        const auto idx = static_cast<std::size_t>(pos - cbegin());
        const auto old = size();
        if (idx >= old) {
            push_back(v);
            return iterator{this, old};
        }
        std::vector<T> tail;
        tail.reserve(old - idx + 1);
        for (std::size_t i = idx; i < old; ++i)
            tail.push_back((*this)[i]);
        write_copy_(idx, v);
        for (std::size_t i = idx + 1; i <= old; ++i)
            write_forward_(i, std::move(tail[i - idx - 1]));
        size_.store(old + 1, std::memory_order_release);
        all_dirty_ = true;
        return iterator{this, idx};
    }
    template <class It> iterator insert(const_iterator pos, It first, It last) {
        const auto idx = static_cast<std::size_t>(pos - cbegin());
        const auto old = size();
        if (idx >= old) {
            while (first != last)
                push_back(*first++);
            return iterator{this, old};
        }
        std::vector<T> incoming(first, last);
        std::vector<T> tail;
        tail.reserve(old - idx);
        for (std::size_t i = idx; i < old; ++i)
            tail.push_back((*this)[i]);
        for (std::size_t i = 0; i < incoming.size(); ++i)
            write_forward_(idx + i, std::move(incoming[i]));
        for (std::size_t i = 0; i < tail.size(); ++i)
            write_forward_(idx + incoming.size() + i, std::move(tail[i]));
        size_.store(old + incoming.size(), std::memory_order_release);
        all_dirty_ = true;
        return iterator{this, idx};
    }
    iterator erase(const_iterator pos) { return erase(pos, pos + 1); }
    iterator erase(const_iterator first, const_iterator last) {
        const auto n = size();
        const auto lo = static_cast<std::size_t>(first - cbegin());
        const auto hi = static_cast<std::size_t>(last - cbegin());
        if (lo >= n || hi <= lo)
            return iterator{this, lo};
        for (std::size_t i = hi; i < n; ++i)
            write_move_(lo + (i - hi), at_mutable_(i));
        size_.store(n - (hi - lo), std::memory_order_release);
        all_dirty_ = true;
        return iterator{this, lo};
    }
    void swap(PagedTrackedColumn& o) noexcept {
        if (this == &o)
            return;
        for (std::size_t i = 0; i < kInlinePages; ++i) {
            auto* a = inline_pages_[i].exchange(nullptr, std::memory_order_relaxed);
            auto* b = o.inline_pages_[i].exchange(a, std::memory_order_relaxed);
            inline_pages_[i].store(b, std::memory_order_relaxed);
        }
        for (std::size_t i = 0; i < kExtMids; ++i) {
            auto* a = ext_mids_[i].exchange(nullptr, std::memory_order_relaxed);
            auto* b = o.ext_mids_[i].exchange(a, std::memory_order_relaxed);
            ext_mids_[i].store(b, std::memory_order_relaxed);
        }
        const auto as =
            size_.exchange(o.size_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        o.size_.store(as, std::memory_order_release);
        std::swap(resource_, o.resource_);
        dirty_.swap(o.dirty_);
        std::swap(all_dirty_, o.all_dirty_);
    }
    friend void swap(PagedTrackedColumn& a, PagedTrackedColumn& b) noexcept { a.swap(b); }

    template <class Vec> void copy_to(Vec& out) const {
        out.clear();
        out.reserve(size());
        for (std::size_t i = 0; i < size(); ++i)
            out.push_back((*this)[i]);
    }
    [[nodiscard]] std::vector<T> to_std_vector() const {
        std::vector<T> out;
        copy_to(out);
        return out;
    }
    [[nodiscard]] std::pmr::vector<T> to_pmr_vector() const {
        std::pmr::vector<T> out(get_allocator());
        copy_to(out);
        return out;
    }
    // Contiguous view for a slice that lies inside one published page.  The
    // FlatAST param columns align every param slice to a page boundary, so
    // this preserves NodeView's std::span ABI without copying.
    [[nodiscard]] std::span<const T> slice_span(size_type offset, size_type count) const noexcept {
        if (count == 0)
            return {};
        const auto page_index = offset >> kPageShift;
        const auto off = offset & kPageMask;
        if (off + count > kPageSize) [[unlikely]]
            std::abort();
        const Page* page = read_page_(page_index);
        if (page == nullptr) [[unlikely]]
            std::abort();
        return {slot_ptr_(const_cast<Page*>(page)) + off, count};
    }
    template <class Fn> void for_each_mutable(Fn&& fn) {
        for (std::size_t i = 0; i < size(); ++i)
            fn(at_mutable_(i));
    }
    template <class Fn> void for_each_constructed_mutable(Fn&& fn) {
        for (auto& slot : inline_pages_) {
            Page* page = slot.load(std::memory_order_acquire);
            if (page == nullptr)
                continue;
            T* base = slot_ptr_(page);
            for (std::size_t i = 0; i < page->constructed; ++i)
                fn(base[i]);
        }
        for (auto& mslot : ext_mids_) {
            MidDir* mid = mslot.load(std::memory_order_acquire);
            if (mid == nullptr)
                continue;
            for (auto& lslot : mid->leaves) {
                LeafDir* leaf = lslot.load(std::memory_order_acquire);
                if (leaf == nullptr)
                    continue;
                for (auto& pslot : leaf->pages) {
                    Page* page = pslot.load(std::memory_order_acquire);
                    if (page == nullptr)
                        continue;
                    T* base = slot_ptr_(page);
                    for (std::size_t i = 0; i < page->constructed; ++i)
                        fn(base[i]);
                }
            }
        }
    }

    [[nodiscard]] bool clean() const noexcept {
        if (all_dirty_)
            return false;
        if (dirty_.size() < ((size() + kImageChunk - 1) >> kImageShift))
            return false;
        for (const auto& b : dirty_) {
            if (std::atomic_ref<std::uint8_t>(const_cast<std::uint8_t&>(b))
                    .load(std::memory_order_relaxed) != 0)
                return false;
        }
        return true;
    }
    void mark_all_dirty() noexcept { all_dirty_ = true; }

    [[nodiscard]] image_type capture(const image_type* base, std::size_t* fresh_out = nullptr,
                                     std::size_t* total_out = nullptr) {
        image_type img;
        const auto n = size();
        const auto nc = (n + kImageChunk - 1) >> kImageShift;
        img.size = n;
        img.chunks.resize(nc);
        if (dirty_.size() < nc)
            dirty_.resize(nc, 1);
        const bool bits_valid = base != nullptr && !all_dirty_;
        auto& st = cow_stats();
        std::uint64_t shared = 0;
        std::uint64_t copied = 0;
        std::uint64_t bytes = 0;
        for (std::size_t c = 0; c < nc; ++c) {
            const auto lo = c << kImageShift;
            const auto hi = std::min(n, lo + kImageChunk);
            const bool was_dirty = exchange_bit_(c);
            const bool base_ok = base != nullptr && c < base->chunks.size() &&
                                 base->chunks[c] != nullptr && base->chunks[c]->size() == hi - lo;
            if (base_ok && bits_valid && !was_dirty) {
                img.chunks[c] = base->chunks[c];
                ++shared;
            } else if (base_ok && same_as_chunk_(*base->chunks[c], lo)) {
                img.chunks[c] = base->chunks[c];
                ++shared;
            } else {
                auto v = std::make_shared<std::vector<T>>();
                v->reserve(hi - lo);
                for (std::size_t i = lo; i < hi; ++i)
                    v->push_back((*this)[i]);
                img.chunks[c] = std::shared_ptr<const std::vector<T>>(std::move(v));
                ++copied;
                bytes += (hi - lo) * sizeof(T);
            }
        }
        dirty_.resize(nc);
        all_dirty_ = false;
        st.chunks_shared.fetch_add(shared, std::memory_order_relaxed);
        st.chunks_copied.fetch_add(copied, std::memory_order_relaxed);
        st.bytes_copied.fetch_add(bytes, std::memory_order_relaxed);
        if (fresh_out)
            *fresh_out += copied;
        if (total_out)
            *total_out += nc;
        return img;
    }

    void restore_from(const image_type& img, const image_type* base) {
        const bool can_skip = base != nullptr && !all_dirty_;
        const auto old_n = size();
        const auto nc = img.chunks.size();
        if (dirty_.size() < nc)
            dirty_.resize(nc, 1);
        auto& st = cow_stats();
        std::uint64_t skipped = 0;
        std::uint64_t copied = 0;
        for (std::size_t c = 0; c < nc; ++c) {
            const auto lo = c << kImageShift;
            const bool was_dirty = exchange_bit_(c);
            const bool same = can_skip && !was_dirty && c < base->chunks.size() &&
                              base->chunks[c] == img.chunks[c] &&
                              lo + img.chunks[c]->size() <= old_n;
            if (same) {
                ++skipped;
                continue;
            }
            const auto& chunk = *img.chunks[c];
            for (std::size_t j = 0; j < chunk.size(); ++j)
                write_copy_(lo + j, chunk[j]);
            ++copied;
        }
        size_.store(img.size, std::memory_order_release);
        dirty_.resize(nc);
        std::fill(dirty_.begin(), dirty_.end(), std::uint8_t{0});
        all_dirty_ = false;
        st.restore_chunks_skipped.fetch_add(skipped, std::memory_order_relaxed);
        st.restore_chunks_copied.fetch_add(copied, std::memory_order_relaxed);
    }

    [[nodiscard]] bool equals_image(const image_type& img) const {
        if (img.size != size())
            return false;
        if constexpr (requires(const T& a, const T& b) {
                          { a == b } -> std::convertible_to<bool>;
                      }) {
            for (std::size_t i = 0; i < img.size; ++i)
                if (!((*this)[i] == img.at(i)))
                    return false;
        }
        return true;
    }

private:
    void init_dirs_() noexcept {
        for (auto& p : inline_pages_)
            p.store(nullptr, std::memory_order_relaxed);
        for (auto& m : ext_mids_)
            m.store(nullptr, std::memory_order_relaxed);
    }

    [[nodiscard]] static T* slot_ptr_(Page* page) noexcept {
        return std::launder(reinterpret_cast<T*>(page->bytes));
    }

    [[nodiscard]] Page* alloc_page_() {
        void* mem = resource_->allocate(sizeof(Page), alignof(Page));
        return ::new (mem) Page();
    }
    [[nodiscard]] static LeafDir* alloc_leaf_(std::pmr::memory_resource* resource) {
        void* mem = resource->allocate(sizeof(LeafDir), alignof(LeafDir));
        return ::new (mem) LeafDir();
    }
    [[nodiscard]] static MidDir* alloc_mid_(std::pmr::memory_resource* resource) {
        void* mem = resource->allocate(sizeof(MidDir), alignof(MidDir));
        return ::new (mem) MidDir();
    }
    void release_page_(Page* page) noexcept {
        if (page == nullptr)
            return;
        if constexpr (!std::is_trivially_destructible_v<T>) {
            T* base = slot_ptr_(page);
            const auto constructed_n = static_cast<std::size_t>(page->constructed);
            for (std::size_t i = 0; i < constructed_n; ++i)
                std::destroy_at(base + i);
        }
        page->~Page();
        resource_->deallocate(page, sizeof(Page), alignof(Page));
    }
    void release_all_pages_() noexcept {
        for (auto& slot : inline_pages_) {
            Page* page = slot.exchange(nullptr, std::memory_order_relaxed);
            release_page_(page);
        }
        for (auto& mslot : ext_mids_) {
            MidDir* mid = mslot.exchange(nullptr, std::memory_order_relaxed);
            if (mid == nullptr)
                continue;
            for (auto& lslot : mid->leaves) {
                LeafDir* leaf = lslot.exchange(nullptr, std::memory_order_relaxed);
                if (leaf == nullptr)
                    continue;
                for (auto& pslot : leaf->pages) {
                    Page* page = pslot.exchange(nullptr, std::memory_order_relaxed);
                    release_page_(page);
                }
                leaf->~LeafDir();
                resource_->deallocate(leaf, sizeof(LeafDir), alignof(LeafDir));
            }
            mid->~MidDir();
            resource_->deallocate(mid, sizeof(MidDir), alignof(MidDir));
        }
        size_.store(0, std::memory_order_relaxed);
        dirty_.clear();
    }

    template <class X, class Make>
    [[nodiscard]] X* ensure_dir_slot_(std::atomic<X*>& slot, Make&& make) {
        X* current = slot.load(std::memory_order_acquire);
        if (current != nullptr)
            return current;
        X* fresh = make();
        X* expected = nullptr;
        if (slot.compare_exchange_strong(expected, fresh, std::memory_order_release,
                                         std::memory_order_acquire))
            return fresh;
        // Another writer published first. The fresh directory node is empty;
        // release it without touching any pages (it owns none yet).
        fresh->~X();
        resource_->deallocate(fresh, sizeof(X), alignof(X));
        return expected;
    }
    [[nodiscard]] Page* read_page_(std::size_t page_index) const noexcept {
        if (page_index < kInlinePages)
            return inline_pages_[page_index].load(std::memory_order_acquire);
        const std::size_t q = page_index - kInlinePages;
        const std::size_t mid_i = q / kExtPagesPerMid;
        if (mid_i >= kExtMids)
            return nullptr;
        const MidDir* mid = ext_mids_[mid_i].load(std::memory_order_acquire);
        if (mid == nullptr)
            return nullptr;
        const std::size_t leaf_i = (q / kExtPagesPerLeaf) % kExtLeavesPerMid;
        const LeafDir* leaf = mid->leaves[leaf_i].load(std::memory_order_acquire);
        if (leaf == nullptr)
            return nullptr;
        return leaf->pages[q % kExtPagesPerLeaf].load(std::memory_order_acquire);
    }
    [[nodiscard]] Page* ensure_page_(std::size_t page_index) {
        if (page_index >= kMaxPages)
            std::abort();
        if (page_index < kInlinePages) {
            return ensure_dir_slot_(inline_pages_[page_index], [&] { return alloc_page_(); });
        }
        const std::size_t q = page_index - kInlinePages;
        const std::size_t mid_i = q / kExtPagesPerMid;
        MidDir* mid = ensure_dir_slot_(ext_mids_[mid_i], [&] { return alloc_mid_(resource_); });
        const std::size_t leaf_i = (q / kExtPagesPerLeaf) % kExtLeavesPerMid;
        LeafDir* leaf =
            ensure_dir_slot_(mid->leaves[leaf_i], [&] { return alloc_leaf_(resource_); });
        return ensure_dir_slot_(leaf->pages[q % kExtPagesPerLeaf], [&] { return alloc_page_(); });
    }

    void construct_holes_(Page* page, std::size_t off) {
        T* base = slot_ptr_(page);
        while (page->constructed < off) {
            std::construct_at(base + page->constructed);
            ++page->constructed;
        }
    }
    [[nodiscard]] T& at_mutable_(size_type i) noexcept {
        mark_(i);
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        construct_holes_(page, off);
        T* base = slot_ptr_(page);
        if (off >= page->constructed) {
            std::construct_at(base + off);
            page->constructed = off + 1;
        }
        return base[off];
    }
    template <class U> void write_forward_(size_type i, U&& v, Page* page = nullptr) {
        if (page == nullptr)
            page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        construct_holes_(page, off);
        T* base = slot_ptr_(page);
        if (off < page->constructed)
            base[off] = std::forward<U>(v);
        else {
            std::construct_at(base + off, std::forward<U>(v));
            page->constructed = off + 1;
        }
        mark_(i);
    }
    void write_copy_(size_type i, const T& v) {
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        construct_holes_(page, off);
        T* base = slot_ptr_(page);
        if (off < page->constructed)
            base[off] = v;
        else {
            std::construct_at(base + off, v);
            page->constructed = off + 1;
        }
        mark_(i);
    }
    void write_move_(size_type i, T& v) {
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        construct_holes_(page, off);
        T* base = slot_ptr_(page);
        if (off < page->constructed)
            base[off] = std::move(v);
        else {
            std::construct_at(base + off, std::move(v));
            page->constructed = off + 1;
        }
        mark_(i);
    }
    void write_default_(size_type i) {
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        construct_holes_(page, off);
        T* base = slot_ptr_(page);
        if (off < page->constructed)
            base[off] = T{};
        else {
            std::construct_at(base + off);
            page->constructed = off + 1;
        }
        mark_(i);
    }

    void mark_(std::size_t i) noexcept {
        const auto c = i >> kImageShift;
        // Issue #6194: concurrent writers mark cells on an already-published
        // column. Never resize the bitmap here; chunks newer than the last
        // capture are treated as dirty by capture() (resize(..., 1)).
        if (c < dirty_.size())
            std::atomic_ref<std::uint8_t>(dirty_[c]).store(1, std::memory_order_relaxed);
    }
    void mark_range_(std::size_t lo, std::size_t hi) noexcept {
        if (lo >= hi)
            return;
        const auto last = (hi - 1) >> kImageShift;
        for (auto c = lo >> kImageShift; c <= last && c < dirty_.size(); ++c)
            std::atomic_ref<std::uint8_t>(dirty_[c]).store(1, std::memory_order_relaxed);
    }
    [[nodiscard]] bool exchange_bit_(std::size_t c) noexcept {
        if (c >= dirty_.size())
            return true;
        return std::atomic_ref<std::uint8_t>(dirty_[c]).exchange(0, std::memory_order_relaxed) != 0;
    }
    [[nodiscard]] bool same_as_chunk_(const std::vector<T>& ch, std::size_t lo) const {
        if constexpr (std::is_trivially_copyable_v<T> &&
                      std::has_unique_object_representations_v<T>) {
            if (ch.empty())
                return true;
            // Compare element-wise: paged storage is non-contiguous.
            for (std::size_t i = 0; i < ch.size(); ++i) {
                if (std::memcmp(&ch[i], &(*this)[lo + i], sizeof(T)) != 0)
                    return false;
            }
            return true;
        } else if constexpr (requires(const T& a, const T& b) {
                                 { a == b } -> std::convertible_to<bool>;
                             }) {
            for (std::size_t i = 0; i < ch.size(); ++i)
                if (!(ch[i] == (*this)[lo + i]))
                    return false;
            return true;
        } else {
            return false;
        }
    }

    std::array<std::atomic<Page*>, kInlinePages> inline_pages_{};
    std::array<std::atomic<MidDir*>, kExtMids> ext_mids_{};
    std::pmr::memory_resource* resource_ = std::pmr::get_default_resource();
    std::atomic<size_type> size_{0};
    std::vector<std::uint8_t> dirty_;
    bool all_dirty_ = true;
};

// Issue #6194: single-copy atomically readable paged column.
//
// Replaces AtomicTrackedColumn's (pmr::vector store + std::deque mirror)
// dual-storage design. Every element lives in one address-stable page; reads
// go straight through the page directory plus std::atomic_ref (lock-free for
// the scalar/enum metadata types used by FlatAST), writes mark the COW chunk
// and publish through the same atomic cell. Fixed directories never
// reallocate; old pages are retained until column destruction so a concurrent
// append (or a read-only mmap materialization) can never free storage a reader
// is dereferencing.
template <class T, unsigned PageBits = 12> class AtomicPagedColumn {
public:
    static_assert(std::is_trivially_copyable_v<T>,
                  "AtomicPagedColumn requires a trivially copyable cell");
    static_assert(std::atomic_ref<T>::is_always_lock_free,
                  "AtomicPagedColumn requires lock-free atomic_ref<T>");
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T;
    using const_reference = T;
    using pointer = T*;
    using const_pointer = const T*;
    using image_type = ColumnImage<T>;
    using allocator_type = std::pmr::polymorphic_allocator<T>;

    static constexpr unsigned kPageShift = PageBits;
    static constexpr std::size_t kPageSize = std::size_t{1} << kPageShift;
    static constexpr std::size_t kPageMask = kPageSize - 1;
    static constexpr bool kAddressStableOnAppend = true;
    static constexpr std::size_t kImageShift = image_type::kShift;
    static constexpr std::size_t kImageChunk = image_type::kChunk;
    static constexpr std::size_t kInlinePages = 32;
    static constexpr std::size_t kExtMids = 8;
    static constexpr std::size_t kExtLeavesPerMid = 64;
    static constexpr std::size_t kExtPagesPerLeaf = 256;
    static constexpr std::size_t kExtPagesPerMid = kExtLeavesPerMid * kExtPagesPerLeaf;
    static constexpr std::size_t kMaxPages = kInlinePages + kExtMids * kExtPagesPerMid;

    struct Page {
        alignas(T) std::byte bytes[kPageSize * sizeof(T)];
        std::atomic<std::size_t> constructed{0};
    };
    struct LeafDir {
        std::array<std::atomic<Page*>, kExtPagesPerLeaf> pages{};
    };
    struct MidDir {
        std::array<std::atomic<LeafDir*>, kExtLeavesPerMid> leaves{};
    };
    struct ReadOnlyView {
        const T* ptr = nullptr;
        T fill{};
        std::size_t count = 0;
        bool is_fill = false;
    };

    AtomicPagedColumn() noexcept
        : resource_(std::pmr::get_default_resource()) {
        init_dirs_();
    }
    explicit AtomicPagedColumn(std::pmr::memory_resource* resource) noexcept
        : resource_(resource != nullptr ? resource : std::pmr::get_default_resource()) {
        init_dirs_();
    }
    template <class A>
        requires requires(const A& a) { a.resource(); }
    explicit AtomicPagedColumn(const A& alloc) noexcept
        : resource_(alloc.resource()) {
        init_dirs_();
    }
    AtomicPagedColumn(const AtomicPagedColumn& o)
        : resource_(o.resource_) {
        init_dirs_();
        copy_from_(o);
    }
    AtomicPagedColumn(AtomicPagedColumn&& o) noexcept
        : resource_(o.resource_) {
        init_dirs_();
        steal_from_(o);
    }
    ~AtomicPagedColumn() { release_all_pages_(); }

    AtomicPagedColumn& operator=(const AtomicPagedColumn& o) {
        if (this != &o)
            copy_from_(o);
        return *this;
    }
    AtomicPagedColumn& operator=(AtomicPagedColumn&& o) noexcept {
        if (this != &o) {
            release_all_pages_();
            ro_owned_.clear();
            ro_view_.store(nullptr, std::memory_order_relaxed);
            resource_ = o.resource_;
            steal_from_(o);
        }
        return *this;
    }
    template <class Vec>
        requires(!std::same_as<std::remove_cvref_t<Vec>, AtomicPagedColumn> &&
                 requires(Vec&& v) {
                     v.begin();
                     v.end();
                 })
    AtomicPagedColumn& operator=(Vec&& v) {
        std::size_t i = 0;
        for (auto&& elem : v)
            store_raw_(i++, static_cast<T>(elem));
        size_.store(i, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        all_dirty_ = true;
        return *this;
    }

    [[nodiscard]] allocator_type get_allocator() const noexcept {
        return allocator_type{resource_};
    }
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept { return resource_; }
    [[nodiscard]] size_type size() const noexcept {
        if (const ReadOnlyView* ro = ro_view_.load(std::memory_order_acquire))
            return ro->count;
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] size_type capacity() const noexcept { return size(); }
    void reserve(size_type) noexcept {}
    void shrink_to_fit() noexcept {}

    [[nodiscard]] const void* read_page_ptr(std::size_t page_index) const noexcept {
        return read_page_(page_index);
    }

    [[nodiscard]] T operator[](size_type i) const noexcept pre(i < size()) {
        const ReadOnlyView* ro = ro_view_.load(std::memory_order_acquire);
        if (ro != nullptr) {
            contract_assert(i < ro->count);
            return ro->is_fill ? ro->fill : ro->ptr[i];
        }
        return load_page_slot_(i, std::memory_order_acquire);
    }
    [[nodiscard]] T at(size_type i) const {
        if (i >= size())
            throw std::out_of_range("AtomicPagedColumn::at");
        return (*this)[i];
    }
    [[nodiscard]] T front() const noexcept pre(size() > 0) { return (*this)[0]; }
    [[nodiscard]] T back() const noexcept pre(size() > 0) { return (*this)[size() - 1]; }

    class Ref {
    public:
        Ref(AtomicPagedColumn& col, size_type i) noexcept
            : col_(&col)
            , i_(i) {}
        operator T() const noexcept {
            return static_cast<const AtomicPagedColumn*>(col_)->load(i_);
        }
        Ref& operator=(T v) {
            col_->store(i_, v);
            return *this;
        }
        Ref& operator=(const Ref& o) { return *this = static_cast<T>(o); }
        Ref& operator|=(T v) {
            (void)col_->fetch_or(i_, v);
            return *this;
        }
        Ref& operator&=(T v) {
            const T prev = col_->load(i_, std::memory_order_acquire);
            col_->store(i_, static_cast<T>(prev & v));
            return *this;
        }

    private:
        AtomicPagedColumn* col_;
        size_type i_;
    };
    [[nodiscard]] Ref operator[](size_type i) noexcept pre(i < size()) { return Ref(*this, i); }
    [[nodiscard]] Ref at(size_type i) {
        if (i >= size())
            throw std::out_of_range("AtomicPagedColumn::at");
        return Ref(*this, i);
    }
    [[nodiscard]] Ref front() noexcept pre(size() > 0) { return Ref(*this, 0); }
    [[nodiscard]] Ref back() noexcept pre(size() > 0) { return Ref(*this, size() - 1); }

    [[nodiscard]] T load(size_type i,
                         std::memory_order order = std::memory_order_acquire) const noexcept {
        const ReadOnlyView* ro = ro_view_.load(std::memory_order_acquire);
        if (ro != nullptr) {
            contract_assert(i < ro->count);
            return ro->is_fill ? ro->fill : ro->ptr[i];
        }
        contract_assert(i < size_.load(std::memory_order_acquire));
        return load_page_slot_(i, order);
    }
    void store(size_type i, T v, std::memory_order order = std::memory_order_release) {
        materialize_ro_();
        contract_assert(i < size_.load(std::memory_order_acquire));
        T* const slot = ensure_slot_(i);
        std::atomic_ref<T>(*slot).store(v, order);
        mark_(i);
    }
    [[nodiscard]] T fetch_or(size_type i, T v,
                             std::memory_order order = std::memory_order_acq_rel) {
        materialize_ro_();
        contract_assert(i < size_.load(std::memory_order_acquire));
        T* const slot = ensure_slot_(i);
        mark_(i);
        return std::atomic_ref<T>(*slot).fetch_or(v, order);
    }

    template <class U> void push_back(U&& v) {
        materialize_ro_();
        const auto i = size_.load(std::memory_order_relaxed);
        T* const slot = ensure_slot_(i);
        std::atomic_ref<T>(*slot).store(static_cast<T>(std::forward<U>(v)),
                                        std::memory_order_relaxed);
        mark_(i);
        size_.store(i + 1, std::memory_order_release);
        contract_assert(size_.load(std::memory_order_relaxed) == i + 1);
    }
    void pop_back() noexcept {
        const auto n = size();
        if (n == 0)
            return;
        mark_(n - 1);
        size_.store(n - 1, std::memory_order_release);
    }
    void clear() noexcept {
        ro_view_.store(nullptr, std::memory_order_release);
        size_.store(0, std::memory_order_release);
        all_dirty_ = true;
    }
    void resize(size_type n) {
        materialize_ro_();
        const auto old = size();
        for (std::size_t i = old; i < n; ++i) {
            T* const slot = ensure_slot_(i);
            std::atomic_ref<T>(*slot).store(T{}, std::memory_order_relaxed);
            mark_(i);
        }
        mark_range_(std::min(old, n), std::max(old, n));
        size_.store(n, std::memory_order_release);
    }
    void resize(size_type n, T v) {
        materialize_ro_();
        const auto old = size();
        for (std::size_t i = old; i < n; ++i) {
            T* const slot = ensure_slot_(i);
            std::atomic_ref<T>(*slot).store(v, std::memory_order_relaxed);
            mark_(i);
        }
        mark_range_(std::min(old, n), std::max(old, n));
        size_.store(n, std::memory_order_release);
    }
    void assign_from_raw(const T* p, size_type n) {
        for (std::size_t i = 0; i < n; ++i)
            store_raw_(i, p[i]);
        size_.store(n, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        all_dirty_ = true;
    }
    template <class It>
        requires requires(It it) {
            *it;
            ++it;
        }
    void assign(It first, It last) {
        std::size_t i = 0;
        for (; first != last; ++first)
            store_raw_(i++, static_cast<T>(*first));
        size_.store(i, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        all_dirty_ = true;
    }
    void assign(size_type n, T v) {
        for (std::size_t i = 0; i < n; ++i)
            store_raw_(i, v);
        size_.store(n, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        all_dirty_ = true;
    }

    void bind_readonly(const T* ptr, size_type count) {
        auto view = std::make_unique<ReadOnlyView>();
        view->count = count;
        if (ptr == nullptr) {
            view->is_fill = true;
            view->fill = T{};
        } else {
            view->ptr = ptr;
        }
        publish_view_(std::move(view));
    }
    void bind_readonly_fill(T val, size_type count) {
        auto view = std::make_unique<ReadOnlyView>();
        view->count = count;
        view->is_fill = true;
        view->fill = val;
        publish_view_(std::move(view));
    }

    [[nodiscard]] std::vector<T> snapshot() const {
        const auto count = size();
        std::vector<T> out;
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            out.push_back(load(i, std::memory_order_acquire));
        return out;
    }
    [[nodiscard]] std::pmr::vector<T> to_pmr_vector() const {
        const auto count = size();
        std::pmr::vector<T> out(get_allocator());
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            out.push_back(load(i, std::memory_order_acquire));
        return out;
    }

    [[nodiscard]] bool clean() const noexcept {
        if (all_dirty_)
            return false;
        if (dirty_.size() < ((size() + kImageChunk - 1) >> kImageShift))
            return false;
        for (const auto& b : dirty_) {
            if (std::atomic_ref<std::uint8_t>(const_cast<std::uint8_t&>(b))
                    .load(std::memory_order_relaxed) != 0)
                return false;
        }
        return true;
    }
    void mark_all_dirty() noexcept { all_dirty_ = true; }

    [[nodiscard]] image_type capture(const image_type* base, std::size_t* fresh_out = nullptr,
                                     std::size_t* total_out = nullptr) {
        materialize_ro_();
        image_type img;
        const auto n = size();
        const auto nc = (n + kImageChunk - 1) >> kImageShift;
        img.size = n;
        img.chunks.resize(nc);
        if (dirty_.size() < nc)
            dirty_.resize(nc, 1);
        const bool bits_valid = base != nullptr && !all_dirty_;
        auto& st = cow_stats();
        std::uint64_t shared = 0, copied = 0, bytes = 0;
        for (std::size_t c = 0; c < nc; ++c) {
            const auto lo = c << kImageShift;
            const auto hi = std::min(n, lo + kImageChunk);
            const bool was_dirty = exchange_bit_(c);
            const bool base_ok = base != nullptr && c < base->chunks.size() &&
                                 base->chunks[c] != nullptr && base->chunks[c]->size() == hi - lo;
            if (base_ok && bits_valid && !was_dirty) {
                img.chunks[c] = base->chunks[c];
                ++shared;
            } else if (base_ok && same_as_chunk_(*base->chunks[c], lo)) {
                img.chunks[c] = base->chunks[c];
                ++shared;
            } else {
                auto v = std::make_shared<std::vector<T>>();
                v->reserve(hi - lo);
                for (std::size_t i = lo; i < hi; ++i)
                    v->push_back(load(i, std::memory_order_acquire));
                img.chunks[c] = std::shared_ptr<const std::vector<T>>(std::move(v));
                ++copied;
                bytes += (hi - lo) * sizeof(T);
            }
        }
        dirty_.resize(nc);
        all_dirty_ = false;
        st.chunks_shared.fetch_add(shared, std::memory_order_relaxed);
        st.chunks_copied.fetch_add(copied, std::memory_order_relaxed);
        st.bytes_copied.fetch_add(bytes, std::memory_order_relaxed);
        if (fresh_out)
            *fresh_out += copied;
        if (total_out)
            *total_out += nc;
        return img;
    }

    void restore_from(const image_type& img, const image_type* base) {
        const bool can_skip = base != nullptr && !all_dirty_;
        const auto old_n = size();
        const auto nc = img.chunks.size();
        if (dirty_.size() < nc)
            dirty_.resize(nc, 1);
        auto& st = cow_stats();
        std::uint64_t skipped = 0, copied = 0;
        for (std::size_t c = 0; c < nc; ++c) {
            const auto lo = c << kImageShift;
            const bool was_dirty = exchange_bit_(c);
            const bool same = can_skip && !was_dirty && c < base->chunks.size() &&
                              base->chunks[c] == img.chunks[c] &&
                              lo + img.chunks[c]->size() <= old_n;
            if (same) {
                ++skipped;
                continue;
            }
            const auto& chunk = *img.chunks[c];
            for (std::size_t j = 0; j < chunk.size(); ++j) {
                T* const slot = ensure_slot_(lo + j);
                std::atomic_ref<T>(*slot).store(chunk[j], std::memory_order_release);
                mark_(lo + j);
            }
            ++copied;
        }
        size_.store(img.size, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        dirty_.resize(nc);
        std::fill(dirty_.begin(), dirty_.end(), std::uint8_t{0});
        all_dirty_ = false;
        st.restore_chunks_skipped.fetch_add(skipped, std::memory_order_relaxed);
        st.restore_chunks_copied.fetch_add(copied, std::memory_order_relaxed);
    }

    [[nodiscard]] bool equals_image(const image_type& img) const {
        if (img.size != size())
            return false;
        for (std::size_t i = 0; i < img.size; ++i)
            if (!(load(i, std::memory_order_acquire) == img.at(i)))
                return false;
        return true;
    }

private:
    void init_dirs_() noexcept {
        for (auto& p : inline_pages_)
            p.store(nullptr, std::memory_order_relaxed);
        for (auto& m : ext_mids_)
            m.store(nullptr, std::memory_order_relaxed);
    }

    [[nodiscard]] static T* slot_ptr_(Page* page) noexcept {
        return std::launder(reinterpret_cast<T*>(page->bytes));
    }
    [[nodiscard]] Page* alloc_page_() {
        void* mem = resource_->allocate(sizeof(Page), alignof(Page));
        return ::new (mem) Page();
    }
    [[nodiscard]] static LeafDir* alloc_leaf_(std::pmr::memory_resource* resource) {
        void* mem = resource->allocate(sizeof(LeafDir), alignof(LeafDir));
        return ::new (mem) LeafDir();
    }
    [[nodiscard]] static MidDir* alloc_mid_(std::pmr::memory_resource* resource) {
        void* mem = resource->allocate(sizeof(MidDir), alignof(MidDir));
        return ::new (mem) MidDir();
    }
    void release_page_(Page* page) noexcept {
        if (page == nullptr)
            return;
        if constexpr (!std::is_trivially_destructible_v<T>) {
            T* base = slot_ptr_(page);
            const auto constructed_n = static_cast<std::size_t>(page->constructed);
            for (std::size_t i = 0; i < constructed_n; ++i)
                std::destroy_at(base + i);
        }
        page->~Page();
        resource_->deallocate(page, sizeof(Page), alignof(Page));
    }
    void release_all_pages_() noexcept {
        for (auto& slot : inline_pages_) {
            Page* page = slot.exchange(nullptr, std::memory_order_relaxed);
            release_page_(page);
        }
        for (auto& mslot : ext_mids_) {
            MidDir* mid = mslot.exchange(nullptr, std::memory_order_relaxed);
            if (mid == nullptr)
                continue;
            for (auto& lslot : mid->leaves) {
                LeafDir* leaf = lslot.exchange(nullptr, std::memory_order_relaxed);
                if (leaf == nullptr)
                    continue;
                for (auto& pslot : leaf->pages) {
                    Page* page = pslot.exchange(nullptr, std::memory_order_relaxed);
                    release_page_(page);
                }
                leaf->~LeafDir();
                resource_->deallocate(leaf, sizeof(LeafDir), alignof(LeafDir));
            }
            mid->~MidDir();
            resource_->deallocate(mid, sizeof(MidDir), alignof(MidDir));
        }
        size_.store(0, std::memory_order_relaxed);
        dirty_.clear();
    }

    template <class X, class Make>
    [[nodiscard]] X* ensure_dir_slot_(std::atomic<X*>& slot, Make&& make) {
        X* current = slot.load(std::memory_order_acquire);
        if (current != nullptr)
            return current;
        X* fresh = make();
        X* expected = nullptr;
        if (slot.compare_exchange_strong(expected, fresh, std::memory_order_release,
                                         std::memory_order_acquire))
            return fresh;
        fresh->~X();
        resource_->deallocate(fresh, sizeof(X), alignof(X));
        return expected;
    }
    [[nodiscard]] Page* read_page_(std::size_t page_index) const noexcept {
        if (page_index < kInlinePages)
            return inline_pages_[page_index].load(std::memory_order_acquire);
        const std::size_t q = page_index - kInlinePages;
        const std::size_t mid_i = q / kExtPagesPerMid;
        if (mid_i >= kExtMids)
            return nullptr;
        const MidDir* mid = ext_mids_[mid_i].load(std::memory_order_acquire);
        if (mid == nullptr)
            return nullptr;
        const std::size_t leaf_i = (q / kExtPagesPerLeaf) % kExtLeavesPerMid;
        const LeafDir* leaf = mid->leaves[leaf_i].load(std::memory_order_acquire);
        if (leaf == nullptr)
            return nullptr;
        return leaf->pages[q % kExtPagesPerLeaf].load(std::memory_order_acquire);
    }
    [[nodiscard]] Page* ensure_page_(std::size_t page_index) {
        if (page_index >= kMaxPages)
            std::abort();
        if (page_index < kInlinePages)
            return ensure_dir_slot_(inline_pages_[page_index], [&] { return alloc_page_(); });
        const std::size_t q = page_index - kInlinePages;
        const std::size_t mid_i = q / kExtPagesPerMid;
        MidDir* mid = ensure_dir_slot_(ext_mids_[mid_i], [&] { return alloc_mid_(resource_); });
        const std::size_t leaf_i = (q / kExtPagesPerLeaf) % kExtLeavesPerMid;
        LeafDir* leaf =
            ensure_dir_slot_(mid->leaves[leaf_i], [&] { return alloc_leaf_(resource_); });
        return ensure_dir_slot_(leaf->pages[q % kExtPagesPerLeaf], [&] { return alloc_page_(); });
    }
    [[nodiscard]] T* ensure_slot_(size_type i) {
        Page* page = ensure_page_(i >> kPageShift);
        const auto off = i & kPageMask;
        T* base = slot_ptr_(page);
        std::size_t constructed = page->constructed.load(std::memory_order_acquire);
        while (constructed < off) {
            std::construct_at(base + constructed);
            ++constructed;
        }
        if (off >= constructed) {
            std::construct_at(base + off);
            constructed = off + 1;
            page->constructed.store(constructed, std::memory_order_release);
        }
        return base + off;
    }
    [[nodiscard]] T load_page_slot_(size_type i, std::memory_order order) const noexcept {
        const Page* page = read_page_(i >> kPageShift);
        contract_assert(page != nullptr);
        if (page == nullptr) [[unlikely]]
            std::abort();
        T* const slot = slot_ptr_(const_cast<Page*>(page)) + (i & kPageMask);
        return std::atomic_ref<T>(*slot).load(order);
    }
    void store_raw_(size_type i, T v) {
        T* const slot = ensure_slot_(i);
        std::atomic_ref<T>(*slot).store(v, std::memory_order_release);
        mark_(i);
    }
    void materialize_ro_() {
        const ReadOnlyView* ro = ro_view_.load(std::memory_order_acquire);
        if (ro == nullptr)
            return;
        const auto count = ro->count;
        for (std::size_t i = 0; i < count; ++i) {
            T* const slot = ensure_slot_(i);
            std::atomic_ref<T>(*slot).store(ro->is_fill ? ro->fill : ro->ptr[i],
                                            std::memory_order_relaxed);
            mark_(i);
        }
        size_.store(count, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        all_dirty_ = true;
    }
    void publish_view_(std::unique_ptr<ReadOnlyView> view) {
        if (!view || view->count == 0) {
            ro_view_.store(nullptr, std::memory_order_release);
            size_.store(0, std::memory_order_release);
            all_dirty_ = true;
            return;
        }
        const ReadOnlyView* raw = view.get();
        ro_owned_.push_back(std::move(view));
        size_.store(0, std::memory_order_release);
        ro_view_.store(raw, std::memory_order_release);
        all_dirty_ = true;
    }
    void copy_from_(const AtomicPagedColumn& o) {
        all_dirty_ = true;
        if (const ReadOnlyView* src = o.ro_view_.load(std::memory_order_acquire)) {
            auto view = std::make_unique<ReadOnlyView>(*src);
            const ReadOnlyView* raw = view.get();
            ro_owned_.push_back(std::move(view));
            size_.store(0, std::memory_order_release);
            ro_view_.store(raw, std::memory_order_release);
            return;
        }
        const auto n = o.size();
        for (std::size_t i = 0; i < n; ++i)
            store_raw_(i, o.load(i, std::memory_order_acquire));
        size_.store(n, std::memory_order_release);
        ro_view_.store(nullptr, std::memory_order_release);
        dirty_.clear();
        all_dirty_ = true;
    }
    void steal_from_(AtomicPagedColumn& o) noexcept {
        for (std::size_t i = 0; i < kInlinePages; ++i)
            inline_pages_[i].store(o.inline_pages_[i].exchange(nullptr, std::memory_order_relaxed),
                                   std::memory_order_relaxed);
        for (std::size_t i = 0; i < kExtMids; ++i)
            ext_mids_[i].store(o.ext_mids_[i].exchange(nullptr, std::memory_order_relaxed),
                               std::memory_order_relaxed);
        size_.store(o.size_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        ro_view_.store(o.ro_view_.exchange(nullptr, std::memory_order_relaxed),
                       std::memory_order_relaxed);
        ro_owned_ = std::move(o.ro_owned_);
        dirty_ = std::move(o.dirty_);
        all_dirty_ = o.all_dirty_;
        o.all_dirty_ = true;
        o.dirty_.clear();
    }
    void mark_(std::size_t i) noexcept {
        const auto c = i >> kImageShift;
        // Issue #6194: concurrent writers mark cells on an already-published
        // column. Never resize the bitmap here; chunks newer than the last
        // capture are treated as dirty by capture() (resize(..., 1)).
        if (c < dirty_.size())
            std::atomic_ref<std::uint8_t>(dirty_[c]).store(1, std::memory_order_relaxed);
    }
    void mark_range_(std::size_t lo, std::size_t hi) noexcept {
        if (lo >= hi)
            return;
        const auto last = (hi - 1) >> kImageShift;
        for (auto c = lo >> kImageShift; c <= last && c < dirty_.size(); ++c)
            std::atomic_ref<std::uint8_t>(dirty_[c]).store(1, std::memory_order_relaxed);
    }
    [[nodiscard]] bool exchange_bit_(std::size_t c) noexcept {
        if (c >= dirty_.size())
            return true;
        return std::atomic_ref<std::uint8_t>(dirty_[c]).exchange(0, std::memory_order_relaxed) != 0;
    }
    [[nodiscard]] bool same_as_chunk_(const std::vector<T>& ch, std::size_t lo) const {
        for (std::size_t i = 0; i < ch.size(); ++i)
            if (!(ch[i] == load(lo + i, std::memory_order_acquire)))
                return false;
        return true;
    }

    std::array<std::atomic<Page*>, kInlinePages> inline_pages_{};
    std::array<std::atomic<MidDir*>, kExtMids> ext_mids_{};
    std::pmr::memory_resource* resource_ = std::pmr::get_default_resource();
    std::atomic<size_type> size_{0};
    std::atomic<const ReadOnlyView*> ro_view_{nullptr};
    // Immutable read-only views are retained until column destruction: a
    // concurrent reader may still hold the pointer it loaded before the
    // atomic publish of a materialized page set. Non-atomic cold path.
    std::vector<std::unique_ptr<ReadOnlyView>> ro_owned_;
    std::vector<std::uint8_t> dirty_;
    bool all_dirty_ = true;
};

// Issue #6194: compile-time gate for columns exposed to lock-free readers.
// A matching column must use page-backed, non-relocating storage with an
// explicit lock-free page-directory read interface.
template <class C>
concept AddressStableColumn = requires {
    { C::kAddressStableOnAppend } -> std::convertible_to<bool>;
    { C::kPageShift } -> std::convertible_to<unsigned>;
    { C::kPageMask } -> std::convertible_to<std::size_t>;
} && requires(const C& c, std::size_t i, std::size_t page) {
    { c.size() } -> std::convertible_to<std::size_t>;
    { c[i] };
    c.read_page_ptr(page);
} && C::kAddressStableOnAppend;

// NOLINTEND(bugprone-branch-clone, bugprone-easily-swappable-parameters,
// cppcoreguidelines-owning-memory, cppcoreguidelines-pro-bounds-array-to-pointer-decay,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic,
// cppcoreguidelines-pro-type-const-cast, cppcoreguidelines-pro-type-reinterpret-cast,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-explicit-constructor, misc-non-private-member-variables-in-classes,
// modernize-use-default-member-init, performance-unnecessary-copy-initialization,
// portability-avoid-pragma-once, readability-identifier-length,
// readability-implicit-bool-conversion)
} // namespace aura::ast::cow
