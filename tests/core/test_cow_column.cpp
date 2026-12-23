// Issue #4772: unit tests for core/cow_column.hh — the chunk-tracked SoA
// column + structural-sharing image that make ast:snapshot / ast:restore
// O(changed chunks) instead of an O(workspace) deep copy. Header-only, no
// modules: exercises the soundness rules documented in the header.
#include "core/cow_column.hh"
#include "core/paged_column.hh"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <memory_resource>
#include <string>
#include <numeric>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cow = aura::ast::cow;

static int g_fail = 0;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);                   \
            ++g_fail;                                                                              \
        } else {                                                                                   \
            std::printf("  ok: %s\n", msg);                                                        \
        }                                                                                          \
    } while (0)

using Col = cow::TrackedColumn<std::uint32_t>;
constexpr std::size_t K = Col::kChunk;

static std::size_t shared_chunks(const Col::image_type& a, const Col::image_type& b) {
    std::size_t n = 0;
    for (std::size_t c = 0; c < a.chunks.size() && c < b.chunks.size(); ++c)
        n += a.chunks[c] == b.chunks[c];
    return n;
}

static void capture_shares_untouched_chunks() {
    std::puts("--- capture shares untouched chunks ---");
    Col col;
    for (std::uint32_t i = 0; i < 100 * K; ++i)
        col.push_back(i);
    std::size_t fresh = 0, total = 0;
    auto img0 = col.capture(nullptr, &fresh, &total);
    CHECK(fresh == 100 && total == 100, "first capture copies every chunk");
    col[5 * K + 3] = 7; // one write
    fresh = total = 0;
    auto img1 = col.capture(&img0, &fresh, &total);
    CHECK(fresh == 1, "one write -> one fresh chunk");
    CHECK(shared_chunks(img0, img1) == 99, "99 of 100 chunks shared by pointer");
    CHECK(img0.at(5 * K + 3) == 5 * K + 3, "older image is immutable");
    CHECK(img1.at(5 * K + 3) == 7, "new image holds the write");
    // A non-const read marks, but equal bytes are still shared.
    (void)col[9 * K];
    fresh = 0;
    auto img2 = col.capture(&img1, &fresh, nullptr);
    CHECK(fresh == 0, "written-but-equal chunk is shared (content compare)");
    // Append grows only the tail.
    col.push_back(1u);
    fresh = 0;
    auto img3 = col.capture(&img2, &fresh, nullptr);
    CHECK(fresh == 1 && img3.size == 100 * K + 1, "append copies only the new tail chunk");
}

static void restore_is_delta_and_exact() {
    std::puts("--- restore is delta + exact ---");
    Col col;
    for (std::uint32_t i = 0; i < 64 * K; ++i)
        col.push_back(i * 3);
    auto img0 = col.capture(nullptr);
    col[1] = 11;
    col[40 * K] = 12;
    col.resize(70 * K, 9u);
    auto& st = cow::cow_stats();
    const auto copied0 = st.restore_chunks_copied.load();
    const auto skipped0 = st.restore_chunks_skipped.load();
    col.restore_from(img0, &img0);
    CHECK(col.equals_image(img0), "restore yields exactly the image");
    CHECK(col.size() == 64 * K, "restore shrinks a grown column");
    CHECK(st.restore_chunks_copied.load() - copied0 == 2, "only the 2 written chunks copied back");
    CHECK(st.restore_chunks_skipped.load() - skipped0 == 62, "62 clean chunks skipped");
    // Restore an OLDER image after another capture (worldline jump).
    col[2] = 99;
    auto img1 = col.capture(&img0);
    col.restore_from(img0, &img1);
    CHECK(col.equals_image(img0), "jump back to an older image");
    col.restore_from(img1, &img0);
    CHECK(col.equals_image(img1) && col[2] == 99, "jump forward again");
}

static void wholesale_writes_fall_back_to_compare() {
    std::puts("--- wholesale writes are covered ---");
    Col col;
    for (std::uint32_t i = 0; i < 8 * K; ++i)
        col.push_back(i);
    auto img0 = col.capture(nullptr);
    // Raw pointer write: data() marks all-dirty.
    col.data()[3 * K] = 1234;
    std::size_t fresh = 0;
    auto img1 = col.capture(&img0, &fresh, nullptr);
    CHECK(fresh == 1 && img1.at(3 * K) == 1234, "data() write captured; equal chunks shared");
    // Copy-assign from a plain vector.
    std::pmr::vector<std::uint32_t> v(8 * K, 5u);
    col = v;
    auto img2 = col.capture(&img1);
    CHECK(img2.at(0) == 5 && img2.at(8 * K - 1) == 5, "assign from raw vector captured");
    Col other;
    other = col;
    auto img3 = other.capture(&img2);
    CHECK(other.equals_image(img3) && img3.at(17) == 5, "copy-assigned column captures exactly");
    col.restore_from(img0, &img2);
    CHECK(col.equals_image(img0), "restore after wholesale writes");
}

static void randomized_oracle() {
    std::puts("--- randomized oracle vs deep copies ---");
    std::mt19937 rng(4772);
    Col col;
    std::vector<std::vector<std::uint32_t>> deep;
    std::vector<Col::image_type> imgs;
    const Col::image_type* base = nullptr;
    Col::image_type last;
    bool ok = true;
    for (int step = 0; step < 300; ++step) {
        const int op = static_cast<int>(rng() % 10);
        if (op < 5 && !col.empty()) {
            col[rng() % col.size()] = rng();
        } else if (op < 7) {
            for (int k = 0; k < static_cast<int>(rng() % 50); ++k)
                col.push_back(rng());
        } else if (op < 8 && col.size() > 10) {
            col.resize(col.size() - rng() % 10);
        } else if (!imgs.empty()) {
            const auto pick = rng() % imgs.size();
            col.restore_from(imgs[pick], base);
            ok = ok && col.equals_image(imgs[pick]);
            last = imgs[pick];
            base = &last;
        }
        if (step % 7 == 0) {
            auto img = col.capture(base);
            std::vector<std::uint32_t> d(col.begin(), col.end());
            ok = ok && img.size == d.size();
            for (std::size_t i = 0; ok && i < d.size(); ++i)
                ok = img.at(i) == d[i];
            imgs.push_back(img);
            deep.push_back(std::move(d));
            last = imgs.back();
            base = &last;
        }
    }
    for (std::size_t i = 0; ok && i < imgs.size(); ++i)
        for (std::size_t j = 0; ok && j < deep[i].size(); ++j)
            ok = imgs[i].at(j) == deep[i][j];
    CHECK(ok, "300 random edits/captures/restores: every image equals its deep copy");
}

static void tracked_map() {
    std::puts("--- tracked map ---");
    cow::TrackedMap<std::unordered_map<std::uint32_t, std::uint8_t>> m;
    m[1] = 2;
    auto i0 = m.capture(nullptr);
    std::size_t fresh = 0;
    auto i1 = m.capture(&i0, &fresh, nullptr);
    CHECK(fresh == 0 && i1 == i0, "unchanged map shares its image");
    m[3] = 4;
    auto i2 = m.capture(&i1);
    CHECK(i2 != i1 && i2->size() == 2 && i1->size() == 1, "changed map copies; old image frozen");
    m.restore_from(i1, &i2);
    CHECK(m.equals_image(i1), "map restore");
}

class CountingResource final : public std::pmr::memory_resource {
public:
    [[nodiscard]] std::size_t live_bytes() const noexcept {
        return live_.load(std::memory_order_relaxed);
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        live_.fetch_add(bytes, std::memory_order_relaxed);
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        live_.fetch_sub(bytes, std::memory_order_relaxed);
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    [[nodiscard]] bool do_is_equal(const memory_resource& other) const noexcept override {
        return this == &other;
    }
    std::atomic<std::size_t> live_{0};
};

static void paged_atomic_column_basics() {
    std::puts("--- AtomicPagedColumn basics + concepts ---");
    using AtomicCol = cow::AtomicPagedColumn<std::uint32_t, 10>;
    static_assert(cow::AddressStableColumn<AtomicCol>);
    static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<std::uint32_t>>);
    static_assert(!cow::AddressStableColumn<Col>);

    AtomicCol col;
    for (std::uint32_t i = 0; i < 5000; ++i)
        col.push_back(i);
    CHECK(col.size() == 5000, "atomic paged size");
    CHECK(col[0] == 0 && col[4096] == 4096 && col[4999] == 4999, "atomic paged reads across pages");
    col[17] = 777;
    CHECK(col.load(17) == 777, "atomic store visible");
    CHECK(col.fetch_or(17, 8u) == 777, "fetch_or returns previous");
    CHECK(col[17] == (777u | 8u), "fetch_or updates cell");

    auto img0 = col.capture(nullptr);
    col[3] = 99;
    auto img1 = col.capture(&img0);
    CHECK(img0.at(3) == 3 && img1.at(3) == 99, "atomic capture snapshots immutable");
    col.restore_from(img0, &img1);
    CHECK(col.equals_image(img0) && col[3] == 3, "atomic restore exact");

    AtomicCol fill;
    fill.bind_readonly_fill(42u, 6000);
    CHECK(fill.size() == 6000 && fill[0] == 42u && fill[5999] == 42u, "readonly fill view reads");
    fill.store(10, 7u);
    CHECK(fill.size() == 6000 && fill[10] == 7u && fill[11] == 42u,
          "first write materializes readonly fill view");
}

static void paged_atomic_concurrent_append_and_read() {
    std::puts("--- AtomicPagedColumn concurrent append/read ---");
    using AtomicCol = cow::AtomicPagedColumn<std::uint32_t, 9>;
    AtomicCol col;
    constexpr std::uint32_t kStable = 2048;
    for (std::uint32_t i = 0; i < kStable; ++i)
        col.push_back(i);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> bad{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                for (std::uint32_t i = 0; i < kStable; ++i)
                    if (col.load(i) != i)
                        bad.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (std::uint32_t i = kStable; i < 60000; ++i)
        col.push_back(i);
    stop.store(true, std::memory_order_release);
    for (auto& th : readers)
        th.join();
    CHECK(bad.load() == 0, "concurrent paged reads never observe torn cells");
    CHECK(col.size() == 60000 && col[59999] == 59999, "concurrent append publishes tail");

    std::puts("--- AtomicPagedColumn readonly materialization race ---");
    std::vector<std::uint32_t> backing(kStable);
    std::iota(backing.begin(), backing.end(), 0u);
    AtomicCol ro;
    ro.bind_readonly(backing.data(), backing.size());
    std::atomic<bool> stop2{false};
    std::atomic<std::uint64_t> bad2{0};
    std::vector<std::thread> ro_readers;
    for (int t = 0; t < 4; ++t) {
        ro_readers.emplace_back([&]() {
            while (!stop2.load(std::memory_order_acquire)) {
                for (std::uint32_t i = 0; i < kStable; ++i)
                    if (ro[i] != i)
                        bad2.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (std::uint32_t i = 0; i < 64; ++i)
        ro.push_back(kStable + i);
    stop2.store(true, std::memory_order_release);
    for (auto& th : ro_readers)
        th.join();
    CHECK(bad2.load() == 0, "readonly bind materialization has no half-built view");
    CHECK(ro.size() == kStable + 64 && ro[kStable + 63] == kStable + 63,
          "materialized tail appended");
}

static void paged_string_arena_basics() {
    std::puts("--- PagedStringArena cross-chunk + readonly + reset ---");
    CountingResource res;
    aura::ast::PagedStringArena arena(&res);
    std::vector<std::uint32_t> ids;
    std::vector<std::string> values;
    for (int i = 0; i < 522; ++i) {
        std::string s =
            std::to_string(i) + ":" + std::string(980, static_cast<char>('a' + (i % 26)));
        ids.push_back(arena.append_entry(s));
        values.push_back(std::move(s));
    }
    CHECK(ids.front() != arena.kInvalidOffset, "arena append returns valid id");
    bool all_exact = true;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (arena.entry(ids[i]) != values[i])
            all_exact = false;
    }
    CHECK(all_exact, "arena resolves entries across 64KiB chunks");

    // Read-only external bind uses zero-copy view; first append materializes.
    const std::vector<char> raw = arena.raw_bytes();
    auto pin = std::make_shared<const std::vector<char>>(raw);
    CountingResource ro_res;
    aura::ast::PagedStringArena ro(&ro_res);
    ro.bind_readonly(pin->data(), pin->size(), pin);
    CHECK(ro.is_readonly(), "arena readonly bind publishes immutable view");
    CHECK(ro.entry(ids.back()) == values.back(), "readonly view resolves mmap entries");
    CHECK(ro.append_entry("rejected-while-readonly") == aura::ast::PagedStringArena::kInvalidOffset,
          "readonly generation rejects direct append");
    ro.materialize_readonly();
    CHECK(!ro.is_readonly(), "materialize_readonly publishes owned generation");
    CHECK(ro.entry(ids.back()) == values.back(), "materialized view preserves old SymIds");
    const auto new_id = ro.append_entry("materialized-new-entry");
    CHECK(ro.entry(new_id) == "materialized-new-entry", "append works after materialization");

    // Reset retains old chunks so previously-returned string_views stay valid.
    const auto old_view = arena.entry(ids[10]);
    const std::string old_copy(old_view);
    arena.reset();
    CHECK(old_view == old_copy, "reset retains old chunks for live string_views");
    const auto fresh = arena.append_entry("fresh-after-reset");
    CHECK(arena.entry(fresh) == "fresh-after-reset", "reset starts a fresh generation");
}

static void paged_string_arena_memory_reduction() {
    std::puts("--- PagedStringArena memory vs buf+snapshot ---");
    CountingResource res;
    aura::ast::PagedStringArena arena(&res);
    for (int i = 0; i < 560; ++i) {
        std::string s =
            std::to_string(i) + ":" + std::string(980, static_cast<char>('A' + (i % 26)));
        (void)arena.append_entry(s);
    }
    const std::size_t pub = arena.size();
    std::size_t pow2 = 64;
    while (pow2 < pub)
        pow2 *= 2;
    const std::size_t old_bytes = pow2 * 2; // buf_ + resolve_snap_ current copy
    const std::size_t new_bytes = res.live_bytes();
    CHECK(new_bytes * 100 <= old_bytes * 50,
          "PagedStringArena single copy is at least 50% smaller than buf+snapshot");
}

static void paged_atomic_memory_reduction() {
    std::puts("--- AtomicPagedColumn memory reduction vs deque mirror ---");
    constexpr std::uint32_t kN = 100000;
    CountingResource new_res;
    {
        cow::AtomicPagedColumn<std::uint32_t> col(&new_res);
        for (std::uint32_t i = 0; i < kN; ++i)
            col.push_back(i);
        const std::size_t new_bytes =
            new_res.live_bytes() + (kN / cow::AtomicPagedColumn<std::uint32_t>::kImageChunk) + 1;
        CountingResource old_res;
        {
            cow::TrackedColumn<std::uint32_t> store{
                std::pmr::polymorphic_allocator<std::uint32_t>{&old_res}};
            for (std::uint32_t i = 0; i < kN; ++i)
                store.push_back(i);
            const std::size_t old_bytes = old_res.live_bytes() +
                                          kN * sizeof(std::atomic<std::uint32_t>) +
                                          (kN / 512 + 1) * sizeof(void*);
            CHECK(new_bytes * 100 <= old_bytes * 65,
                  "AtomicPagedColumn single-copy storage is >=35% smaller than store+deque");
        }
    }
}

int main() {
    capture_shares_untouched_chunks();
    restore_is_delta_and_exact();
    wholesale_writes_fall_back_to_compare();
    randomized_oracle();
    tracked_map();
    paged_atomic_column_basics();
    paged_atomic_concurrent_append_and_read();
    paged_atomic_memory_reduction();
    paged_string_arena_basics();
    paged_string_arena_memory_reduction();
    if (g_fail) {
        std::fprintf(stderr, "test_cow_column: %d failure(s)\n", g_fail);
        return 1;
    }
    std::puts("test_cow_column: all passed");
    return 0;
}
