#include "core/scale_constants.hh"
// Issue #6058: compiled regular-expression cache.
//
// std::regex / std::wregex construction is expensive and the same pattern
// is reused across requests (routing, validation, rule matching). Keep a
// bounded process-wide cache of immutable compiled expressions; matching is
// a const operation and safe to share across fibers.
#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>

namespace aura::compiler {

template <typename Regex> class RegexCache {
public:
    using Ptr = std::shared_ptr<const Regex>;

    explicit RegexCache(std::size_t capacity = ::aura::scale::kOneTwentyEight)
        : capacity_(capacity) {}

    template <typename Compile>
    [[nodiscard]] Ptr get(const std::string& pattern, Compile&& compile) {
        {
            std::scoped_lock lock(mu_);
            if (auto it = entries_.find(pattern); it != entries_.end())
                return it->second;
        }
        // Compile outside the lock so a slow/expensive pattern does not
        // serialize unrelated lookups. A concurrent first compile may race;
        // the first publisher wins and the loser keeps an equivalent entry.
        std::shared_ptr<const Regex> compiled = std::make_shared<Regex>(compile());
        std::scoped_lock lock(mu_);
        if (auto it = entries_.find(pattern); it != entries_.end())
            return it->second;
        while (entries_.size() >= capacity_ && !order_.empty()) {
            entries_.erase(order_.front());
            order_.pop_front();
        }
        entries_.emplace(pattern, compiled);
        order_.push_back(pattern);
        return compiled;
    }

    void clear() {
        std::scoped_lock lock(mu_);
        entries_.clear();
        order_.clear();
    }

    [[nodiscard]] std::size_t size() const {
        std::scoped_lock lock(mu_);
        return entries_.size();
    }

private:
    std::size_t capacity_;
    mutable std::mutex mu_;
    std::unordered_map<std::string, Ptr> entries_;
    std::deque<std::string> order_;
};

inline RegexCache<std::regex>& regex_ascii_cache() {
    static RegexCache<std::regex> cache(::aura::scale::kOneTwentyEight);
    return cache;
}

inline RegexCache<std::wregex>& regex_wide_cache() {
    static RegexCache<std::wregex> cache(::aura::scale::kOneTwentyEight);
    return cache;
}

} // namespace aura::compiler
