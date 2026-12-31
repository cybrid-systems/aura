// agent_security.hh — Issue #6243/#6244: tenant-scoped agent principals and
// attenuation-only delegation layers.
#ifndef AURA_CORE_AGENT_SECURITY_HH
#define AURA_CORE_AGENT_SECURITY_HH

#include "core/capability_model.hh"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace aura::core::agent_security {

struct AgentLayer {
    std::uint64_t id = 0;
    std::uint64_t tenant_id = 0;
    std::uint64_t parent_id = 0;
    bool explicit_layer = true;
    bool allow_all = false;
    std::uint16_t allowed_effects = 0;
    std::vector<std::string> allowed_ops;
    std::uint64_t deadline_ms = 0; // steady_clock ms; 0 = no deadline
    std::uint64_t max_uses = 0;    // 0 = unlimited
    std::atomic<std::uint64_t> uses{0};
    std::uint64_t max_mutations = 0; // Issue #6251: 0 = unlimited
    std::atomic<std::uint64_t> mutations{0};
    std::atomic<bool> revoked{false};
    std::shared_ptr<AgentLayer> parent;
    std::string name;
};

inline std::uint64_t steady_ms() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}
struct Approval {
    std::uint64_t id = 0;
    std::string op;
    std::string target;
    std::uint64_t agent_id = 0;
    std::uint64_t tenant_id = 0;
    std::uint64_t deadline_ms = 0;
    std::uint64_t max_uses = 1; // #6246: single-use by default; 0 = explicit unlimited
    std::atomic<std::uint64_t> uses{0};
    bool approved = true;
    std::atomic<bool> revoked{false};
};
struct ApprovalRegistry {
    std::mutex mu;
    std::unordered_map<std::uint64_t, std::shared_ptr<Approval>> by_id;
    std::atomic<std::uint64_t> next_id{1};
};
inline ApprovalRegistry& approvals() noexcept {
    static ApprovalRegistry r;
    return r;
}
inline std::uint64_t create_approval(std::string op, std::string target, std::uint64_t agent_id,
                                     std::uint64_t tenant_id, std::uint64_t ttl_ms,
                                     bool approved = true, std::uint64_t max_uses = 1) {
    auto ap = std::make_shared<Approval>();
    auto& r = approvals();
    ap->id = r.next_id.fetch_add(1, std::memory_order_relaxed);
    ap->op = std::move(op);
    ap->target = std::move(target);
    ap->agent_id = agent_id;
    ap->tenant_id = tenant_id;
    ap->approved = approved;
    ap->max_uses = max_uses;
    if (ttl_ms != 0)
        ap->deadline_ms = steady_ms() + ttl_ms;
    std::scoped_lock lock(r.mu);
    r.by_id[ap->id] = ap;
    return ap->id;
}
inline bool approve_id(std::uint64_t id) {
    auto& r = approvals();
    std::scoped_lock lock(r.mu);
    if (auto it = r.by_id.find(id); it != r.by_id.end()) {
        it->second->approved = true;
        it->second->revoked.store(false, std::memory_order_release);
        return true;
    }
    return false;
}
inline bool revoke_approval(std::uint64_t id) {
    auto& r = approvals();
    std::scoped_lock lock(r.mu);
    if (auto it = r.by_id.find(id); it != r.by_id.end()) {
        it->second->revoked.store(true, std::memory_order_release);
        return true;
    }
    return false;
}
inline bool approval_matches_locked(const Approval& ap, std::string_view op,
                                    std::string_view target, std::uint64_t agent_id,
                                    std::uint64_t tenant_id) {
    if (!ap.approved || ap.revoked.load(std::memory_order_acquire))
        return false;
    if (ap.deadline_ms != 0 && steady_ms() > ap.deadline_ms)
        return false;
    if (ap.max_uses != 0 && ap.uses.load(std::memory_order_acquire) >= ap.max_uses)
        return false;
    return ap.op == op && ap.target == target && ap.agent_id == agent_id &&
           ap.tenant_id == tenant_id;
}
inline bool approval_valid(std::string_view op, std::string_view target, std::uint64_t agent_id,
                           std::uint64_t tenant_id) {
    auto& r = approvals();
    std::scoped_lock lock(r.mu);
    for (const auto& [id, ap] : r.by_id) {
        (void)id;
        if (approval_matches_locked(*ap, op, target, agent_id, tenant_id))
            return true;
    }
    return false;
}
inline bool consume_approval(std::string_view op, std::string_view target, std::uint64_t agent_id,
                             std::uint64_t tenant_id) {
    auto& r = approvals();
    std::scoped_lock lock(r.mu);
    for (const auto& [id, ap] : r.by_id) {
        (void)id;
        if (!approval_matches_locked(*ap, op, target, agent_id, tenant_id))
            continue;
        ap->uses.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

// Issue #6267: correlate workspace mutation_id with the entry change_id
// recorded by worldline and security-audit.
struct ChangeIdRegistry {
    std::mutex mu;
    std::unordered_map<std::uint64_t, std::uint64_t> by_mutation_id;
};
inline ChangeIdRegistry& change_ids() noexcept {
    static ChangeIdRegistry r;
    return r;
}
inline void record_mutation_change_id(std::uint64_t mutation_id, std::uint64_t change_id) {
    if (mutation_id == 0 || change_id == 0)
        return;
    auto& r = change_ids();
    std::scoped_lock lock(r.mu);
    if (r.by_mutation_id.size() > 65536)
        r.by_mutation_id.clear();
    r.by_mutation_id[mutation_id] = change_id;
}
inline std::uint64_t lookup_mutation_change_id(std::uint64_t mutation_id) {
    if (mutation_id == 0)
        return 0;
    auto& r = change_ids();
    std::scoped_lock lock(r.mu);
    if (auto it = r.by_mutation_id.find(mutation_id); it != r.by_mutation_id.end())
        return it->second;
    return 0;
}
struct Registry {
    std::mutex mu;
    std::unordered_map<std::string, std::shared_ptr<AgentLayer>> pending;
    std::unordered_map<std::string, std::shared_ptr<AgentLayer>> named;
    std::unordered_map<std::uint64_t, std::shared_ptr<AgentLayer>> by_id;
    std::atomic<std::uint64_t> next_id{1};
};

struct OpaqueSecretEntry {
    std::string plaintext;
    std::uint64_t agent_id = 0;
    std::uint64_t tenant_id = 0;
};

struct OpaqueSecretRegistry {
    std::mutex mu;
    std::unordered_map<std::string, OpaqueSecretEntry> by_token;
    std::atomic<std::uint64_t> next_seq{1};
};

inline OpaqueSecretRegistry& opaque_secrets() noexcept {
    static OpaqueSecretRegistry r;
    return r;
}

inline std::string mint_opaque_secret(std::string plaintext, std::uint64_t agent_id,
                                      std::uint64_t tenant_id) {
    auto& r = opaque_secrets();
    const auto seq = r.next_seq.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t rnd = 0;
    {
        std::random_device rd;
        rnd = (static_cast<std::uint64_t>(rd()) << 32u) ^ static_cast<std::uint64_t>(rd());
    }
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "<aura-secret:%llx-%llx>", static_cast<unsigned long long>(seq),
                  static_cast<unsigned long long>(rnd));
    std::string token(buf);
    std::scoped_lock lock(r.mu);
    r.by_token.insert_or_assign(token,
                                OpaqueSecretEntry{std::move(plaintext), agent_id, tenant_id});
    return token;
}

inline bool revoke_opaque_secret(std::string_view token) {
    auto& r = opaque_secrets();
    std::scoped_lock lock(r.mu);
    auto it = r.by_token.find(std::string(token));
    if (it == r.by_token.end())
        return false;
    std::fill(it->second.plaintext.begin(), it->second.plaintext.end(), '\0');
    r.by_token.erase(it);
    return true;
}

inline std::string resolve_opaque_secrets_for_transport(std::string_view text,
                                                        std::uint64_t agent_id,
                                                        std::uint64_t tenant_id) {
    constexpr std::string_view kPrefix = "<aura-secret:";
    if (text.find(kPrefix) == std::string_view::npos)
        return std::string(text);
    auto& r = opaque_secrets();
    std::scoped_lock lock(r.mu);
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos < text.size()) {
        const auto start = text.find(kPrefix, pos);
        if (start == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, start - pos));
        const auto end = text.find('>', start + kPrefix.size());
        if (end == std::string_view::npos) {
            out.append(text.substr(start));
            break;
        }
        const auto tok = text.substr(start, end - start + 1);
        auto it = r.by_token.find(std::string(tok));
        if (it != r.by_token.end() && it->second.agent_id == agent_id &&
            (it->second.tenant_id == tenant_id || tenant_id == 0)) {
            out.append(it->second.plaintext);
        } else {
            out.append(tok);
        }
        pos = end + 1;
    }
    return out;
}

inline Registry& registry() noexcept {
    static Registry r;
    return r;
}

inline thread_local std::vector<std::shared_ptr<AgentLayer>> tls_layers;
inline thread_local std::uint64_t tls_round = 0;
inline std::uint64_t current_round() noexcept {
    return tls_round;
}
inline void set_current_round(std::uint64_t round) noexcept {
    tls_round = round;
}

inline std::shared_ptr<AgentLayer> current_layer() noexcept {
    if (tls_layers.empty())
        return nullptr;
    return tls_layers.back();
}

inline std::uint64_t current_agent_id() noexcept {
    auto layer = current_layer();
    return layer ? layer->id : 0;
}

class Scope {
public:
    explicit Scope(std::shared_ptr<AgentLayer> layer)
        : pushed_(layer != nullptr) {
        if (pushed_) {
            saved_round_ = tls_round;
            tls_round = 0;
            tls_layers.push_back(std::move(layer));
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Scope(Scope&&) = delete;
    Scope& operator=(Scope&&) = delete;
    ~Scope() {
        if (pushed_ && !tls_layers.empty()) {
            tls_layers.pop_back();
            tls_round = saved_round_;
        }
    }

private:
    bool pushed_ = false;
    std::uint64_t saved_round_ = 0;
};

inline void parse_caps(const std::vector<std::string>& caps, AgentLayer& layer) {
    for (const auto& cap : caps) {
        if (cap.empty())
            continue;
        if (cap == "*" || cap == "all") {
            layer.allow_all = true;
            continue;
        }
        if (cap == "read" || cap == "write" || cap == "mutate:*") {
            const auto alias_eff = cap == "read"    ? capability::Effect::Read
                                   : cap == "write" ? capability::Effect::Write
                                                    : capability::Effect::Mutate;
            layer.allowed_effects = static_cast<std::uint16_t>(
                layer.allowed_effects | static_cast<std::uint16_t>(alias_eff));
            continue;
        }
        const auto eff = capability::effect_for_cap_name(cap);
        if (eff != capability::Effect::None) {
            layer.allowed_effects =
                static_cast<std::uint16_t>(layer.allowed_effects | static_cast<std::uint16_t>(eff));
            continue;
        }
        if (std::find(layer.allowed_ops.begin(), layer.allowed_ops.end(), cap) ==
            layer.allowed_ops.end())
            layer.allowed_ops.push_back(cap);
    }
}

inline std::optional<std::string> layer_invalid_reason(const AgentLayer& layer) {
    const AgentLayer* cur = &layer;
    for (int depth = 0; cur != nullptr && depth < 64; ++depth, cur = cur->parent.get()) {
        if (cur->revoked.load(std::memory_order_acquire))
            return std::string("delegation-revoked");
        if (cur->deadline_ms != 0 && steady_ms() > cur->deadline_ms)
            return std::string("delegation-expired");
        const auto max_uses = cur->max_uses;
        if (max_uses != 0 && cur->uses.load(std::memory_order_acquire) >= max_uses)
            return std::string("delegation-exhausted");
    }
    return std::nullopt;
}

inline std::optional<std::string> authorize(std::string_view op, std::uint16_t req_bits,
                                            std::uint64_t tenant_id, bool consume_use = true) {
    auto layer = current_layer();
    if (!layer)
        return std::nullopt; // no agent layer: inherit tenant/process grants
    if (layer->tenant_id != tenant_id && tenant_id != 0)
        return std::string("agent-cross-tenant");
    if (auto invalid = layer_invalid_reason(*layer))
        return invalid;
    bool allowed = layer->allow_all;
    if (!allowed) {
        for (const auto& candidate : layer->allowed_ops) {
            if (candidate == op) {
                allowed = true;
                break;
            }
        }
    }
    if (!allowed && req_bits != 0)
        allowed = (layer->allowed_effects & req_bits) == req_bits;
    if (!allowed)
        return std::string("agent-capability-denied");
    if (consume_use && layer->max_uses != 0) {
        const auto used = layer->uses.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (used > layer->max_uses)
            return std::string("delegation-exhausted");
    }
    return std::nullopt;
}

inline std::optional<std::string> recheck_batch_commit() {
    auto layer = current_layer();
    if (!layer)
        return std::nullopt;
    if (layer->revoked.load(std::memory_order_acquire))
        return std::string("delegation-revoked");
    if (layer->deadline_ms != 0 && steady_ms() > layer->deadline_ms)
        return std::string("delegation-expired");
    const auto max_uses = layer->max_uses;
    if (max_uses != 0 && layer->uses.load(std::memory_order_acquire) > max_uses)
        return std::string("delegation-exhausted");
    return std::nullopt;
}

inline std::shared_ptr<AgentLayer> find_named(const std::string& name) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    if (auto it = r.named.find(name); it != r.named.end())
        return it->second;
    return nullptr;
}

inline void store_named(std::shared_ptr<AgentLayer> layer) {
    if (!layer)
        return;
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    r.named[layer->name] = layer;
    r.by_id[layer->id] = layer;
}

inline std::shared_ptr<AgentLayer> find_by_id(std::uint64_t id) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    if (auto it = r.by_id.find(id); it != r.by_id.end())
        return it->second;
    return nullptr;
}

inline std::shared_ptr<AgentLayer> find_pending(const std::string& name) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    if (auto it = r.pending.find(name); it != r.pending.end())
        return it->second;
    return nullptr;
}

inline std::shared_ptr<AgentLayer>
make_layer(std::string name, std::uint64_t tenant_id, std::uint64_t parent_id,
           const std::vector<std::string>& caps, std::uint64_t ttl_ms, std::uint64_t max_uses,
           bool explicit_layer, std::uint64_t max_mutations = 0) {
    auto layer = std::make_shared<AgentLayer>();
    auto& r = registry();
    layer->id = r.next_id.fetch_add(1, std::memory_order_relaxed);
    layer->tenant_id = tenant_id;
    layer->parent_id = parent_id;
    layer->explicit_layer = explicit_layer;
    layer->name = std::move(name);
    layer->max_uses = max_uses;
    layer->max_mutations = max_mutations;
    if (ttl_ms != 0)
        layer->deadline_ms = steady_ms() + ttl_ms;
    parse_caps(caps, *layer);
    return layer;
}

inline void register_pending(std::string name, std::shared_ptr<AgentLayer> layer) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    r.pending[name] = layer;
    r.named[name] = layer;
    r.by_id[layer->id] = layer;
}

inline std::shared_ptr<AgentLayer> take_for_name(const std::string& name) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    if (auto it = r.pending.find(name); it != r.pending.end()) {
        auto layer = it->second;
        r.pending.erase(it);
        return layer;
    }
    if (auto it = r.named.find(name); it != r.named.end())
        return it->second;
    return nullptr;
}

inline bool revoke_name(const std::string& name) {
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    bool found = false;
    if (auto it = r.named.find(name); it != r.named.end()) {
        it->second->revoked.store(true, std::memory_order_release);
        found = true;
    }
    if (auto it = r.pending.find(name); it != r.pending.end()) {
        it->second->revoked.store(true, std::memory_order_release);
        r.pending.erase(it);
        found = true;
    }
    return found;
}

inline bool revoke_id(std::uint64_t id) {
    auto layer = find_by_id(id);
    if (!layer)
        return false;
    layer->revoked.store(true, std::memory_order_release);
    return true;
}

inline void reset_for_test() noexcept {
    {
        auto& ar = approvals();
        std::scoped_lock lock(ar.mu);
        ar.by_id.clear();
    }
    tls_layers.clear();
    auto& r = registry();
    std::scoped_lock lock(r.mu);
    r.pending.clear();
    r.named.clear();
    r.by_id.clear();
}

} // namespace aura::core::agent_security

#endif // AURA_CORE_AGENT_SECURITY_HH
