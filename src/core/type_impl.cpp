module;
#include "core/scale_constants.hh"
#include "compiler/hash_meta.h"  // FNV constants (#901)
#include "core/fiber_context.hh" // Issue #4716: fiber-local execution context

module aura.core.type;
import std;

namespace {

using aura::core::fiber_ctx::TregLockFrame;
constexpr int kTregLockFrameCap = aura::core::fiber_ctx::kTregLockFrameCap;

// Issue #4716: the recursive lock stack is EXECUTION CONTEXT. A fiber that
// yields while holding the registry lock (a mutation boundary / mailbox wait
// inside register_*) must resume with its own unique_depth, and a sibling
// fiber on the same OS thread must see depth 0 — otherwise the sibling's
// lock() would bump the parked fiber's depth and its unlock() would release
// a mutex it does not own. Frames live in the running fiber's context.
TregLockFrame* treg_lock_frames() noexcept {
    return aura::core::fiber_ctx::active().treg_frames;
}

int& treg_lock_top() noexcept {
    return aura::core::fiber_ctx::active().treg_top;
}

TregLockFrame* treg_lock_frame(const void* lock) noexcept {
    TregLockFrame* frames = treg_lock_frames();
    const int top = treg_lock_top();
    for (int i = top - 1; i >= 0; --i) {
        if (frames[i].lock == lock)
            return &frames[i];
    }
    return nullptr;
}

void treg_pop_frame(TregLockFrame* frame) noexcept {
    TregLockFrame* frames = treg_lock_frames();
    int& top = treg_lock_top();
    const int idx = static_cast<int>(frame - frames);
    if (idx < 0 || idx >= top)
        std::abort();
    for (int i = idx; i < top - 1; ++i)
        frames[i] = frames[i + 1];
    --top;
}

} // namespace

namespace aura::core {

// Issue #4404: one mutex. Unique nests on this fiber (register_* re-entry).
// Issue #5533: a shared hold nests on shared_depth. Upgrading a shared
// hold drops the shared lock before taking unique, and the last unique
// unlock takes shared again. A shared-only frame does not increment
// unique_depth. Shared skips the mutex only for this lock's frame.
void TypeRegistry::TypeRegistryLock::lock() {
    if (auto* frame = treg_lock_frame(this)) {
        if (frame->unique_depth > 0) {
            ++frame->unique_depth;
            return;
        }
        if (frame->shared_depth > 0) {
            mu_.unlock_shared();
            mu_.lock();
            frame->unique_depth = 1;
            return;
        }
    }
    mu_.lock();
    int& top = treg_lock_top();
    if (top >= kTregLockFrameCap) {
        mu_.unlock();
        std::abort();
    }
    treg_lock_frames()[top++] = TregLockFrame{this, 1, 0};
}

void TypeRegistry::TypeRegistryLock::unlock() {
    auto* frame = treg_lock_frame(this);
    if (!frame || frame->unique_depth <= 0)
        std::abort();
    if (frame->unique_depth > 1) {
        --frame->unique_depth;
        return;
    }
    if (frame->shared_skip != 0)
        std::abort();
    if (frame->shared_depth > 0) {
        frame->unique_depth = 0;
        mu_.unlock();
        mu_.lock_shared();
        shared_acquires_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    treg_pop_frame(frame);
    mu_.unlock();
}

void TypeRegistry::TypeRegistryLock::lock_shared() {
    if (auto* frame = treg_lock_frame(this)) {
        if (frame->unique_depth > 0) {
            ++frame->shared_skip;
            return;
        }
        if (frame->shared_depth > 0) {
            shared_attempts_.fetch_add(1, std::memory_order_relaxed);
            ++frame->shared_depth;
            return;
        }
    }
    shared_attempts_.fetch_add(1, std::memory_order_relaxed);
    mu_.lock_shared();
    shared_acquires_.fetch_add(1, std::memory_order_relaxed);
    int& top = treg_lock_top();
    if (top >= kTregLockFrameCap) {
        mu_.unlock_shared();
        std::abort();
    }
    treg_lock_frames()[top++] = TregLockFrame{this, 0, 0, 1};
}

void TypeRegistry::TypeRegistryLock::unlock_shared() {
    if (auto* frame = treg_lock_frame(this)) {
        if (frame->shared_skip > 0) {
            --frame->shared_skip;
            return;
        }
        if (frame->shared_depth > 1) {
            --frame->shared_depth;
            return;
        }
        if (frame->shared_depth == 1) {
            if (frame->unique_depth > 0)
                std::abort();
            treg_pop_frame(frame);
            mu_.unlock_shared();
            return;
        }
    }
    mu_.unlock_shared();
}

TypeRegistry::ReadGuard::ReadGuard(const TypeRegistry& reg)
    : reg_(&reg) {
    if (reg.base_ != nullptr) {
        base_ = reg.base_;
        base_->type_registry_mutex_.lock_shared();
    }
    reg.type_registry_mutex_.lock_shared();
}

TypeRegistry::ReadGuard::~ReadGuard() {
    if (reg_)
        reg_->type_registry_mutex_.unlock_shared();
    if (base_)
        base_->type_registry_mutex_.unlock_shared();
}

TypeRegistry::WriteGuard::WriteGuard(const TypeRegistry& reg)
    : reg_(&reg) {
    if (reg.base_ != nullptr) {
        base_ = reg.base_;
        base_->type_registry_mutex_.lock_shared();
    }
    reg.type_registry_mutex_.lock();
}

TypeRegistry::WriteGuard::~WriteGuard() {
    if (reg_)
        reg_->type_registry_mutex_.unlock();
    if (base_)
        base_->type_registry_mutex_.unlock_shared();
}

TypeRegistry::TypeRegistry(TypeRegistry& base, std::uint32_t window_base)
    : base_(&base)
    , window_base_(window_base) {
    contract_assert(window_base >= kScratchIndexBase);
}

const TypeRegistry::Entry* TypeRegistry::entry_unlocked(std::uint32_t index) const noexcept {
    if (base_ != nullptr) {
        if (index >= kScratchIndexBase) {
            const auto local = index - window_base_;
            return local < entries_.size() ? entries_[local] : nullptr;
        }
        return base_->entry_unlocked(index);
    }
    return index < entries_.size() ? entries_[index] : nullptr;
}

TypeRegistry::Entry* TypeRegistry::entry_unlocked(std::uint32_t index) noexcept {
    if (base_ != nullptr) {
        if (index >= kScratchIndexBase) {
            const auto local = index - window_base_;
            return local < entries_.size() ? entries_[local] : nullptr;
        }
        return base_->entry_unlocked(index);
    }
    return index < entries_.size() ? entries_[index] : nullptr;
}

bool TypeRegistry::contains(std::uint32_t index) const {
    ReadGuard lock(*this);
    return entry_unlocked(index) != nullptr;
}

TypeRegistry::TypeRegistry() {
    register_type(TypeTag::DYNAMIC, "Any");
    register_type(TypeTag::INT, "Int");
    register_type(TypeTag::BOOL, "Bool");
    register_type(TypeTag::STRING, "String");
    register_type(TypeTag::VOID, "Void");
    register_type(TypeTag::TYPE, "Type");
    register_type(TypeTag::VECTOR, "Vector");
    register_type(TypeTag::FLOAT, "Float");
    register_type(TypeTag::PAIR, "Pair");
    register_type(TypeTag::HASH, "Hash");
}

// Issue #67 follow-up: TypeEntryArena bump-allocates Entry objects via
// placement-new on raw bytes. Its default destructor only frees the
// chunk storage; it does NOT call ~Entry() on the live entries.
// Each Entry owns std::string name + 10 std::optional<...> members
// (FuncType::args, ModuleType body, VariantType alts, RecordType
// fields, EffectType arg, etc.) whose std::vector children allocate
// on the default heap. Without this explicit dtor, every register_*
// call leaks those inner vectors when the registry (or its arena
// after compact()) is destroyed.
TypeRegistry::~TypeRegistry() {
    destroy_all_entries();
}

void TypeRegistry::destroy_all_entries() noexcept {
    for (Entry* e : entries_) {
        arena_.destroy<Entry>(e);
    }
    entries_.clear();
}

TypeId TypeRegistry::register_type(TypeTag tag, std::string name) {
    if (base_ != nullptr)
        return base_->register_type(tag, std::move(name));
    // Issue #1431: lock TypeRegistry for mutator `register_type`
    WriteGuard lock(*this);
    // Dedup: same tag + same name returns the existing TypeId.
    // Issue #4557: indexed by tag + name instead of a linear scan.
    // Scalar / nominal tags are only ever created here and never
    // renamed, so the index is exact for them. Other tags (VARIANT by
    // name, ...) can also match an entry made by register_variant & co,
    // so they keep the scan as the fallback when the index misses.
    const auto tn_key = tag_name_key(tag, name);
    if (auto it = type_by_tag_name_.find(tn_key); it != type_by_tag_name_.end()) {
        const auto i = it->second;
        const Entry* e = entry_unlocked(i);
        if (e != nullptr && e->tag == tag && e->name == name)
            return TypeId{i, current_generation()};
    }
    switch (tag) {
        case TypeTag::DYNAMIC:
        case TypeTag::INT:
        case TypeTag::BOOL:
        case TypeTag::STRING:
        case TypeTag::FLOAT:
        case TypeTag::PAIR:
        case TypeTag::VECTOR:
        case TypeTag::VOID:
        case TypeTag::TYPE:
        case TypeTag::HASH:
            break;
        default:
            for (std::uint32_t i = 0; i < entries_.size(); ++i) {
                const Entry* e = entry_unlocked(i);
                if (e != nullptr && e->tag == tag && e->name == name) {
                    tag_name_note(tn_key, i);
                    return TypeId{i, current_generation()};
                }
            }
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    tag_name_note(tn_key, id.index);
    entries_.push_back(arena_.allocate(Entry{tag, std::move(name), std::nullopt, std::nullopt,
                                             std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                                             std::nullopt, std::nullopt, std::nullopt}));
    name_note(entries_.back()->name, id);
    return id;
}

TypeId TypeRegistry::register_func(std::vector<TypeId> args, TypeId ret, bool variadic) {
    // Issue #1431: lock TypeRegistry for mutator `register_func`
    WriteGuard lock(*this);
    // Dedup: same (args, ret, variadic) returns the existing TypeId. The
    // existing entry's name may differ from what we'd compute
    // (e.g. user named it via register_func_named); we keep the
    // first registration's name to preserve identity.
    // Issue #4557: candidates from the intern index, ascending.
    const auto key = func_key(args, ret);
    auto matches = [&](const Entry& e) {
        if (e.tag != TypeTag::FUNC || !e.func)
            return false;
        const auto& f = *e.func;
        if (f.variadic != variadic || f.args.size() != args.size())
            return false;
        if (!(f.ret == ret) && !type_equals(f.ret, ret))
            return false;
        for (std::size_t j = 0; j < args.size(); ++j) {
            if (f.args[j] == args[j])
                continue;
            if (!type_equals(f.args[j], args[j]))
                return false;
        }
        return true;
    };
    if (base_ != nullptr) {
        if (auto id = find_interned_in(*base_, key, matches); id.valid())
            return id;
    }
    if (auto id = find_interned_in(*this, key, matches); id.valid())
        return id;
    const auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    // Issue #4936: build the display name from the arguments before they
    // move into the Entry (no optional re-read through entries_.back()).
    std::string name = "(";
    for (const auto& a : args)
        name += std::string(name_of(a)) + " ";
    if (variadic)
        name += "... ";
    name += std::string("-> ") + std::string(name_of(ret)) + ")";
    auto ft = FuncType{std::move(args), ret, variadic};
    entries_.push_back(arena_.allocate(
        Entry{TypeTag::FUNC, std::move(name), std::move(ft), std::nullopt, std::nullopt,
              std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::register_func_named(std::vector<TypeId> args, TypeId ret, std::string name,
                                         bool variadic) {
    if (base_ != nullptr)
        return base_->register_func_named(std::move(args), ret, std::move(name), variadic);
    // Issue #1431: lock TypeRegistry for mutator `register_func_named`
    WriteGuard lock(*this);
    // Register via the standard path (which dedups), then OVERWRITE
    // the name. If the same (args, ret, variadic) was already registered,
    // we still update the name so the user's chosen name takes effect.
    // Issue #2578: forward variadic for dotted-rest .aura-type sigs.
    auto id = register_func(std::move(args), ret, variadic);
    if (id.valid()) {
        if (Entry* e = entry_unlocked(id.index))
            e->name = std::move(name);
    }
    return id;
}

TypeId TypeRegistry::register_linear(TypeId inner) {
    // Issue #1431: lock TypeRegistry for mutator `register_linear`
    WriteGuard lock(*this);
    // Dedup: same inner returns the existing TypeId.
    const auto key = linear_key(inner);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& linear_opt = e->linear;
        if (e->tag != TypeTag::LINEAR || !linear_opt)
            continue;
        const auto& l = *linear_opt;
        if (l.inner == inner || type_equals(l.inner, inner)) {
            return TypeId{i, current_generation()};
        }
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    std::string linear_name = "(Linear " + std::string(name_of(inner)) + ")";
    linear_types_registered_.fetch_add(1, std::memory_order_relaxed);
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::LINEAR, std::move(linear_name), std::nullopt, std::nullopt, LinearType{inner},
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
    name_note(entries_.back()->name, id);
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::register_module(ModuleType mt) {
    // Issue #1431: lock TypeRegistry for mutator `register_module`
    WriteGuard lock(*this);
    // Dedup: same member list (in order) returns the existing TypeId.
    // Issue #5533: intern index. The predicate is unchanged, so the
    // first-registered entry still wins.
    const auto key = module_key(mt);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& module_type_opt = e->module_type;
        if (e->tag != TypeTag::MODULE || !module_type_opt)
            continue;
        const auto& m = *module_type_opt;
        if (m.members.size() != mt.members.size())
            continue;
        bool match = true;
        for (std::size_t j = 0; j < m.members.size(); ++j) {
            if (m.members[j].first != mt.members[j].first) {
                match = false;
                break;
            }
            if (m.members[j].second == mt.members[j].second)
                continue;
            if (!type_equals(m.members[j].second, mt.members[j].second)) {
                match = false;
                break;
            }
        }
        if (match)
            return TypeId{i, current_generation()};
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    std::string name = "Module{";
    for (auto& [n, t] : mt.members) {
        if (name.back() != '{')
            name += ", ";
        name += n + ": " + std::string(name_of(t));
    }
    name += "}";
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::MODULE, std::move(name), std::nullopt, std::nullopt, std::nullopt, std::move(mt),
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::register_variant(VariantType vt) {
    // Issue #1431: lock TypeRegistry for mutator `register_variant`
    WriteGuard lock(*this);
    // Dedup: same constructor list (in order) returns the existing TypeId.
    // Issue #5533: intern index. The predicate is unchanged.
    const auto key = variant_key(vt);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& variant_opt = e->variant;
        if (e->tag != TypeTag::VARIANT || !variant_opt)
            continue;
        const auto& v = *variant_opt;
        if (v.variants.size() != vt.variants.size())
            continue;
        bool match = true;
        for (std::size_t j = 0; j < v.variants.size(); ++j) {
            if (v.variants[j].first != vt.variants[j].first) {
                match = false;
                break;
            }
            if (v.variants[j].second.size() != vt.variants[j].second.size()) {
                match = false;
                break;
            }
            for (std::size_t k = 0; k < v.variants[j].second.size(); ++k) {
                if (v.variants[j].second[k] == vt.variants[j].second[k])
                    continue;
                if (!type_equals(v.variants[j].second[k], vt.variants[j].second[k])) {
                    match = false;
                    break;
                }
            }
            if (!match)
                break;
        }
        if (match)
            return TypeId{i, current_generation()};
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    std::string name = "Variant{";
    for (auto& [n, args] : vt.variants) {
        if (name.back() != '{')
            name += ", ";
        name += "(" + n;
        for (auto& a : args)
            name += " " + std::string(name_of(a));
        name += ")";
    }
    name += "}";
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::VARIANT, std::move(name), std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, std::move(vt), std::nullopt}));
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::register_named_variant(std::string name, VariantType variant_type) {
    WriteGuard lock(*this);
    for (std::uint32_t i = 0; i < entries_.size(); ++i) {
        Entry* entry = entries_[i];
        if (entry != nullptr && entry->tag == TypeTag::VARIANT && entry->name == name) {
            entry->variant = std::move(variant_type);
            return TypeId{i, current_generation()};
        }
    }
    const auto result_id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::VARIANT, std::move(name), std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, std::move(variant_type), std::nullopt}));
    return result_id;
}

TypeId TypeRegistry::register_record(RecordType rt) {
    // Issue #1431: lock TypeRegistry for mutator `register_record`
    WriteGuard lock(*this);
    // Dedup: same field list (in order) returns the existing TypeId.
    // Issue #5533: intern index. The predicate is unchanged.
    const auto key = record_key(rt);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& record_opt = e->record;
        if (e->tag != TypeTag::RECORD || !record_opt)
            continue;
        const auto& r = *record_opt;
        if (r.fields.size() != rt.fields.size())
            continue;
        bool match = true;
        for (std::size_t j = 0; j < r.fields.size(); ++j) {
            if (r.fields[j].first != rt.fields[j].first) {
                match = false;
                break;
            }
            if (r.fields[j].second == rt.fields[j].second)
                continue;
            if (!type_equals(r.fields[j].second, rt.fields[j].second)) {
                match = false;
                break;
            }
        }
        if (match)
            return TypeId{i, current_generation()};
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    std::string name = "Record{";
    for (auto& [n, t] : rt.fields) {
        if (name.back() != '{')
            name += ", ";
        name += n + ": " + std::string(name_of(t));
    }
    name += "}";
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::RECORD, std::move(name), std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::move(rt)}));
    intern_note(key, id.index);
    return id;
}

const VariantType* TypeRegistry::variant_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->variant)
            return &*opt;
    }
    return nullptr;
}

const RecordType* TypeRegistry::record_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->record)
            return &*opt;
    }
    return nullptr;
}

const ModuleType* TypeRegistry::module_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->module_type)
            return &*opt;
    }
    return nullptr;
}

TypeId TypeRegistry::register_effect(std::string name, TypeId arg) {
    // Issue #1431: lock TypeRegistry for mutator `register_effect`
    WriteGuard lock(*this);
    // Dedup: same name + same arg returns the existing TypeId.
    const auto key = effect_key(name);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* ent = entry_unlocked(i);
        if (ent == nullptr)
            continue;
        const auto& effect_opt = ent->effect;
        if (ent->tag != TypeTag::EFFECT || !effect_opt)
            continue;
        const auto& eff = *effect_opt;
        if (eff.name != name)
            continue;
        if (eff.arg == arg || type_equals(eff.arg, arg)) {
            return TypeId{i, current_generation()};
        }
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    auto eff_name = std::string("!") + name;
    entries_.push_back(arena_.allocate(Entry{TypeTag::EFFECT, std::move(eff_name), std::nullopt,
                                             std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                                             EffectType{std::move(name), arg}, std::nullopt,
                                             std::nullopt, std::nullopt}));
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::register_capability(std::vector<std::string> effects, bool unrestricted) {
    // Issue #1431: lock TypeRegistry for mutator `register_capability`
    WriteGuard lock(*this);
    // Dedup: same effect set (order-independent) + same unrestricted
    // returns the existing TypeId.
    // Issue #5533: intern index. The set predicate is unchanged.
    const auto key = capability_key(effects, unrestricted);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& capability_opt = e->capability;
        if (e->tag != TypeTag::CAPABILITY || !capability_opt)
            continue;
        const auto& c = *capability_opt;
        if (c.is_unrestricted != unrestricted)
            continue;
        if (c.effects.size() != effects.size())
            continue;
        // Set equality (order-independent).
        bool all_found = true;
        for (auto& e : effects) {
            bool found = false;
            for (auto& e2 : c.effects) {
                if (e == e2) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                all_found = false;
                break;
            }
        }
        if (all_found)
            return TypeId{i, current_generation()};
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    std::string name = "Capability{";
    bool first = true;
    for (auto& e : effects) {
        if (!first)
            name += ", ";
        name += e;
        first = false;
    }
    name += "}";
    if (unrestricted)
        name = "Capability{*}";
    entries_.push_back(arena_.allocate(
        Entry{TypeTag::CAPABILITY, std::move(name), std::nullopt, std::nullopt, std::nullopt,
              std::nullopt, std::nullopt, std::nullopt,
              CapabilityType{std::move(effects), unrestricted}, std::nullopt, std::nullopt}));
    intern_note(key, id.index);
    return id;
}

const CapabilityType* TypeRegistry::capability_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->capability)
            return &*opt;
    }
    return nullptr;
}

const EffectType* TypeRegistry::effect_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->effect)
            return &*opt;
    }
    return nullptr;
}

// Issue #308: hardware BitVector type side-table. Sets
// the width + signed flag on the entry for `type_id`. If
// the entry already had hw_bitvec set, this overwrites
// (the latest registration wins — the Aura primitive is
// idempotent for a fixed width/signed pair, and the
// second call with a different pair is a user bug caught
// by the compatibility-check primitive). Returns silently
// if type_id is invalid or out of range.
void TypeRegistry::register_hw_bitvec(TypeId type_id, std::uint32_t width, bool is_signed) {
    if (base_ != nullptr) {
        base_->register_hw_bitvec(type_id, width, is_signed);
        return;
    }
    // Issue #1431: lock TypeRegistry for mutator `register_hw_bitvec`
    WriteGuard lock(*this);
    if (Entry* e = entry_unlocked(type_id.index))
        e->hw_bitvec = BitVecType{width, is_signed};
}

const BitVecType* TypeRegistry::hw_bitvec_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->hw_bitvec)
            return &*opt;
    }
    return nullptr;
}

TypeId TypeRegistry::register_forall(TypeId var, TypeId body) {
    // Issue #1431: lock TypeRegistry for mutator `register_forall`
    WriteGuard lock(*this);
    // Issue #385: bump the register counter for
    // observability. Every call bumps it.
    if (poly_register_counter_) {
        poly_register_counter_->fetch_add(1, std::memory_order_relaxed);
    }
    // Dedup: same var index + same body returns the existing TypeId.
    // (Caveat: bound var is by INDEX. Two calls with structurally
    // equal bodies but different vars collapse — correct per
    // structural-identity semantics.)
    const auto key = forall_key(var, body);
    for (std::uint32_t i : intern_candidates(key)) {
        const Entry* e = entry_unlocked(i);
        if (e == nullptr)
            continue;
        const auto& forall_opt = e->forall;
        if (e->tag != TypeTag::FORALL || !forall_opt)
            continue;
        const auto& f = *forall_opt;
        if (f.var.index != var.index)
            continue;
        if (f.body == body || type_equals(f.body, body)) {
            // Issue #385: bump the dedup-hit counter.
            // The cache hit means the existing
            // TypeId is returned without allocating
            // a new entry. The dedup_hits / register
            // ratio measures the cache effectiveness.
            if (poly_dedup_hits_counter_) {
                poly_dedup_hits_counter_->fetch_add(1, std::memory_order_relaxed);
            }
            return TypeId{i, current_generation()};
        }
    }
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    auto name_var = name_of(var);
    auto name_body = name_of(body);
    std::string forall_name =
        std::string("∀") + std::string(name_var) + ". " + std::string(name_body);
    entries_.push_back(arena_.allocate(Entry{
        TypeTag::FORALL, std::move(forall_name), std::nullopt, ForallType{var, body}, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
    intern_note(key, id.index);
    return id;
}

TypeId TypeRegistry::canonical_bound_var(std::uint32_t depth) {
    WriteGuard lock(*this);
    if (depth >= canonical_bound_vars_.size())
        canonical_bound_vars_.resize(depth + 1);
    auto& id = canonical_bound_vars_[depth];
    if (!id.valid())
        id = make_var("__q" + std::to_string(depth));
    return id;
}

TypeId TypeRegistry::make_var(std::string name) {
    // Issue #1431: lock TypeRegistry for mutator `make_var`
    WriteGuard lock(*this);
    if (name.empty())
        name = "__t" + std::to_string(entries_.size());
    auto id = TypeId{
        .index = next_index_unlocked(),
        .generation = current_generation(),
    };
    entries_.push_back(arena_.allocate(
        Entry{TypeTag::TYPE_VAR, std::move(name), std::nullopt, std::nullopt, std::nullopt,
              std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
    return id;
}

TypeId TypeRegistry::resolve_runtime_type_id(uint32_t index) const noexcept {
    ReadGuard lock(*this);
    const uint32_t gen = current_generation();
    const TypeId candidate{index, gen};
    if (current_entry_unlocked(candidate) == nullptr)
        return TypeId{0, 0};
    return candidate;
}

TypeTag TypeRegistry::tag_of(TypeId id) const {
    // Issue #4404: stale generation is DYNAMIC, not the reused entry.
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id))
        return e->tag;
    return TypeTag::DYNAMIC;
}

std::string_view TypeRegistry::name_of(TypeId id) const {
    // Issue #4404: lock covers this call. "<invalid>" is a literal, so a
    // stale id does not hand back a string_view into the reset arena.
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id))
        return e->name;
    return "<invalid>";
}

const LinearType* TypeRegistry::linear_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->linear)
            return &*opt;
    }
    return nullptr;
}

const ForallType* TypeRegistry::forall_of(TypeId id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->forall)
            return &*opt;
    }
    return nullptr;
}

const FuncType* TypeRegistry::func_of(TypeId id) const {
    // Issue #4404: stale generation returns nullptr, not the reused Entry.
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(id)) {
        if (const auto& opt = e->func)
            return &*opt;
    }
    return nullptr;
}

bool TypeRegistry::is_var(TypeId id) const {
    ReadGuard lock(*this);
    const Entry* e = current_entry_unlocked(id);
    return e != nullptr && e->tag == TypeTag::TYPE_VAR;
}

TypeId TypeRegistry::instantiate(TypeId forall_id, std::function<TypeId()> fresh_var) {
    // Issue #1431: lock TypeRegistry for mutator `instantiate`
    WriteGuard lock(*this);
    auto* ft = forall_of(forall_id);
    if (!ft)
        return forall_id;
    // Build substitution map: bound var → fresh var, then delegate to substitute()
    // `ft` stays valid across fresh_var() / substitute() — TypeEntryArena
    // chunks are not reallocated by register_*().
    std::unordered_map<std::uint32_t, TypeId> subst;
    subst[ft->var.index] = fresh_var();
    return substitute(ft->body, subst);
}

TypeId TypeRegistry::instantiate_forall(TypeId forall_id, const std::vector<TypeId>& args) {
    // Issue #1431: lock TypeRegistry for mutator `instantiate_forall`
    WriteGuard lock(*this);
    // Issue #385: bump the instantiate counter for
    // observability. Every call bumps it (the
    // function may walk multiple ∀ layers; the
    // counter is bumped once per call, not once
    // per layer, to match the call-site rate).
    if (poly_instantiate_counter_) {
        poly_instantiate_counter_->fetch_add(1, std::memory_order_relaxed);
    }
    TypeId result = forall_id;
    std::size_t arg_idx = 0;
    while (auto* ft = forall_of(result)) {
        // Issue #76 fix: instead of breaking when args runs out,
        // continue with a fresh type variable for the residual
        // bound var. This keeps the returned type fully instantiated
        // (no free vars), so any monomorphic consumer stays sound.
        // `ft` stays valid across make_var() / substitute() because
        // TypeEntryArena chunks don't reallocate.
        std::unordered_map<std::uint32_t, TypeId> subst;
        if (arg_idx < args.size()) {
            subst[ft->var.index] = args[arg_idx++];
        } else {
            subst[ft->var.index] = make_var(""); // fresh, unnamed
        }
        result = substitute(ft->body, subst);
    }
    return result;
}

// Issue #70: real structural subtyping (archived: git tag docs-archive-pre-2026-06)
// for the full design. The public is_subtype delegates to the depth-limited
// helper so the public API stays clean.
struct TypeRegistry::SubtypeState {
    struct VarBinding {
        uint32_t id = 0;
        bool is_skolem = false;
    };
    struct ExistentialSlot {
        std::optional<TypeId> lower;
        std::optional<TypeId> upper;
        std::optional<uint32_t> skolem;
    };
    // env[0] holds bound FORALL vars for the original lhs side;
    // env[1] holds bound FORALL vars for the original rhs side.
    // Contravariant positions toggle flipped, swapping which env
    // corresponds to the current sub vs sup side.
    std::array<std::unordered_map<uint32_t, VarBinding>, 2> env;
    std::unordered_map<uint32_t, ExistentialSlot> existentials;
    uint32_t next_existential = 1;
    uint32_t next_skolem = 1;
};

bool TypeRegistry::is_subtype(TypeId sub, TypeId sup) const {
    // Issue #6306: pure read-only structural + polymorphic subtyping under
    // ReadGuard (no const_cast, no TypeRegistry make_var leak).
    ReadGuard lock(*this);
    SubtypeState state;
    return is_subtype_impl(sub, sup, 0, state, false);
}

bool TypeRegistry::is_subtype_impl(TypeId sub, TypeId sup, int depth, SubtypeState& state,
                                   bool flipped) const {
    // Safety net: pathological types could cycle if someone interns them
    // (shouldn't happen, but bounded recursion keeps us safe).
    if (depth > ::aura::scale::kBits64)
        return false;

    // Dynamic: T <: Any. Any is the top type.
    if (sup == dynamic_type())
        return true;

    const bool sub_is_var = is_var(sub);
    const bool sup_is_var = is_var(sup);
    const auto& cur_sub_env = state.env[flipped ? 1 : 0];
    const auto& cur_sup_env = state.env[flipped ? 0 : 1];
    const auto sub_it = sub_is_var ? cur_sub_env.find(sub.index) : cur_sub_env.end();
    const auto sup_it = sup_is_var ? cur_sup_env.find(sup.index) : cur_sup_env.end();
    const bool sub_bound = sub_is_var && sub_it != cur_sub_env.end();
    const bool sup_bound = sup_is_var && sup_it != cur_sup_env.end();
    const bool sub_is_ex = sub_bound && !sub_it->second.is_skolem;
    const bool sub_is_sk = sub_bound && sub_it->second.is_skolem;
    const bool sup_is_ex = sup_bound && !sup_it->second.is_skolem;
    const bool sup_is_sk = sup_bound && sup_it->second.is_skolem;

    if (sub_is_ex || sup_is_ex || sub_is_sk || sup_is_sk) {
        // Rigid skolem vs rigid skolem: equal iff same skolem id.
        if (sub_is_sk && sup_is_sk)
            return sub_it->second.id == sup_it->second.id;
        // Existential on sub side (ex <: sup)
        if (sub_is_ex) {
            auto& slot = state.existentials[sub_it->second.id];
            if (sup_is_sk) {
                if (slot.lower || slot.upper)
                    return false;
                if (slot.skolem)
                    return *slot.skolem == sup_it->second.id;
                slot.skolem = sup_it->second.id;
                return true;
            }
            if (sup_is_ex)
                return sub_it->second.id == sup_it->second.id;
            if (slot.skolem)
                return false;
            if (slot.lower && !is_subtype_impl(*slot.lower, sup, depth + 1, state, flipped))
                return false;
            if (!slot.upper || is_subtype_impl(sup, *slot.upper, depth + 1, state, flipped))
                slot.upper = sup;
            return true;
        }
        // Existential on sup side (sub <: ex)
        if (sup_is_ex) {
            auto& slot = state.existentials[sup_it->second.id];
            if (sub_is_sk) {
                if (slot.lower || slot.upper)
                    return false;
                if (slot.skolem)
                    return *slot.skolem == sub_it->second.id;
                slot.skolem = sub_it->second.id;
                return true;
            }
            if (slot.skolem)
                return false;
            if (slot.upper && !is_subtype_impl(sub, *slot.upper, depth + 1, state, flipped))
                return false;
            if (!slot.lower || is_subtype_impl(*slot.lower, sub, depth + 1, state, flipped))
                slot.lower = sub;
            return true;
        }
        // Rigid skolem vs concrete type: never subtype (unless sup == Any, handled above).
        return false;
    }

    // Reflexivity: T <: T (after bound FORALL var check, since sub & sup may
    // share the same binder TypeId across independent FORALL scopes).
    if (sub == sup)
        return true;

    // Unbound (free) type variables: defer to caller substitution.
    if (sub_is_var || sup_is_var)
        return true;

    auto sub_tag = tag_of(sub);
    auto sup_tag = tag_of(sup);

    // Different leaf tags → not subtype. A few cross-tag equalities
    // would belong here (e.g. Int <-> Float coercion) but those are
    // handled by the explicit coercion pass, not by is_subtype.
    if (sub_tag != sup_tag)
        return false;

    switch (sub_tag) {
        case TypeTag::FUNC: {
            // (A1->A2) <: (B1->B2) iff
            //   B1 <: A1  (contravariant in arg)
            //   A2 <: B2  (covariant in return)
            auto* sf = func_of(sub);
            auto* st = func_of(sup);
            if (!sf || !st)
                return false;
            if (sf->args.size() != st->args.size())
                return false;
            for (std::size_t i = 0; i < sf->args.size(); ++i) {
                if (!is_subtype_impl(st->args[i], sf->args[i], depth + 1, state, !flipped))
                    return false;
            }
            return is_subtype_impl(sf->ret, st->ret, depth + 1, state, flipped);
        }
        case TypeTag::RECORD: {
            // Width subtyping: sub has at least the fields of sup,
            // with each shared field's type being a subtype.
            auto* sr = record_of(sub);
            auto* tr = record_of(sup);
            if (!sr || !tr)
                return false;
            for (auto& [name, sup_type] : tr->fields) {
                TypeId sub_type{};
                for (auto& [n2, t2] : sr->fields) {
                    if (n2 == name) {
                        sub_type = t2;
                        break;
                    }
                }
                if (!sub_type.valid())
                    return false;
                if (!is_subtype_impl(sub_type, sup_type, depth + 1, state, flipped))
                    return false;
            }
            return true;
        }
        case TypeTag::VARIANT: {
            // Width subtyping the other way: sub's constructors must
            // each match a sup constructor by name (Aura variants are
            // nominal by constructor name) with covariant args.
            auto* sv = variant_of(sub);
            auto* tv = variant_of(sup);
            if (!sv || !tv)
                return false;
            for (auto& [name, sub_args] : sv->variants) {
                bool found = false;
                for (auto& [n2, sup_args] : tv->variants) {
                    if (n2 != name)
                        continue;
                    if (sub_args.size() != sup_args.size())
                        return false;
                    bool args_ok = true;
                    for (std::size_t i = 0; i < sub_args.size(); ++i) {
                        if (!is_subtype_impl(sub_args[i], sup_args[i], depth + 1, state, flipped)) {
                            args_ok = false;
                            break;
                        }
                    }
                    if (args_ok) {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return false;
            }
            return true;
        }
        case TypeTag::LINEAR: {
            auto* sl = linear_of(sub);
            auto* tl = linear_of(sup);
            if (!sl || !tl)
                return false;
            return is_subtype_impl(sl->inner, tl->inner, depth + 1, state, flipped);
        }
        case TypeTag::MODULE: {
            // Width subtyping on members, like records.
            auto* sm = module_of(sub);
            auto* tm = module_of(sup);
            if (!sm || !tm)
                return false;
            for (auto& [name, sup_type] : tm->members) {
                TypeId sub_type{};
                for (auto& [n2, t2] : sm->members) {
                    if (n2 == name) {
                        sub_type = t2;
                        break;
                    }
                }
                if (!sub_type.valid())
                    return false;
                if (!is_subtype_impl(sub_type, sup_type, depth + 1, state, flipped))
                    return false;
            }
            return true;
        }
        case TypeTag::FORALL: {
            // Issue #99 / #6306: sound polymorphic subtyping (TAPL §26).
            // ∀α. S <: ∀β. T iff for a rigid skolem β on sup, there exists
            // a single consistent instantiation for existential α on sub
            // such that S[α := ?] <: T[β := skolem].
            auto* sub_forall = forall_of(sub);
            auto* sup_forall = forall_of(sup);
            if (!sub_forall || !sup_forall)
                return false;
            const uint32_t sub_var = sub_forall->var.index;
            const uint32_t sup_var = sup_forall->var.index;
            auto& cur_sub_env_mut = state.env[flipped ? 1 : 0];
            auto& cur_sup_env_mut = state.env[flipped ? 0 : 1];
            const auto prev_sub = cur_sub_env_mut.find(sub_var);
            const auto saved_sub = prev_sub != cur_sub_env_mut.end()
                                       ? std::optional<SubtypeState::VarBinding>(prev_sub->second)
                                       : std::nullopt;
            const auto prev_sup = cur_sup_env_mut.find(sup_var);
            const auto saved_sup = prev_sup != cur_sup_env_mut.end()
                                       ? std::optional<SubtypeState::VarBinding>(prev_sup->second)
                                       : std::nullopt;
            cur_sub_env_mut[sub_var] = SubtypeState::VarBinding{state.next_existential++, false};
            cur_sup_env_mut[sup_var] = SubtypeState::VarBinding{state.next_skolem++, true};
            const bool ok =
                is_subtype_impl(sub_forall->body, sup_forall->body, depth + 1, state, flipped);
            if (saved_sub)
                cur_sub_env_mut[sub_var] = *saved_sub;
            else
                cur_sub_env_mut.erase(sub_var);
            if (saved_sup)
                cur_sup_env_mut[sup_var] = *saved_sup;
            else
                cur_sup_env_mut.erase(sup_var);
            return ok;
        }
        case TypeTag::CAPABILITY: {
            // Cap{e1,e2,...} <: Cap{e1',e2',...} iff sup's effects are a
            // subset of sub's effects. A more restrictive cap (fewer
            // effects) is a subtype of a less restrictive one — that
            // matches the access-modelling direction.
            auto* sc = capability_of(sub);
            auto* tc = capability_of(sup);
            if (!sc || !tc)
                return false;
            for (auto& e : tc->effects) {
                bool found = false;
                for (auto& e2 : sc->effects) {
                    if (e == e2) {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return false;
            }
            return true;
        }
        case TypeTag::EFFECT: {
            // Effect types are nominal: same name = same effect.
            return std::string(name_of(sub)) == std::string(name_of(sup));
        }
        // Leaf types (INT, BOOL, STRING, VOID, TYPE, VECTOR, FLOAT,
        // PAIR, HASH): handled by the identity check at the top.
        default:
            return false;
    }
}

TypeId TypeRegistry::lookup_type(std::string_view name) const {
    // Issue #4404: shared lock so compact's clear/rehash is not a race.
    // A generation mismatch is an empty TypeId, not the reused entry.
    ReadGuard lock(*this);
    auto it = name_to_id_.find(name);
    if (it != name_to_id_.end() && it->second.generation == current_generation())
        return it->second;
    if (base_ != nullptr)
        return base_->lookup_type(name);
    return TypeId{};
}

TypeId TypeRegistry::substitute(TypeId ty, const std::unordered_map<std::uint32_t, TypeId>& subst) {
    // Issue #1431: lock TypeRegistry for mutator `substitute`
    WriteGuard lock(*this);
    auto it = subst.find(ty.index);
    if (it != subst.end())
        return it->second;

    // Pointers returned by *_of() are stable across register_*() calls
    // (TypeEntryArena chunks don't realloc, only the index→pointer
    // vector does). So we can read the structure directly without
    // snapshotting, even when the recursive substitute() / register_*()
    // calls below grow the arena.
    switch (tag_of(ty)) {
        case TypeTag::FUNC: {
            auto* f = func_of(ty);
            if (!f)
                return ty;
            std::vector<TypeId> new_args;
            new_args.reserve(f->args.size());
            for (auto& a : f->args)
                new_args.push_back(substitute(a, subst));
            // Issue #2578: preserve dotted-rest variadic flag through subst.
            return register_func(std::move(new_args), substitute(f->ret, subst), f->variadic);
        }
        case TypeTag::FORALL: {
            auto* ft = forall_of(ty);
            if (!ft)
                return ty;
            // Issue #77: capture avoidance. The bound var inside the
            // body is a fresh variable (in the HM sense) that happens
            // to share an index with whatever was outer. Shadow it by
            // removing its index from subst before recursing, so a free
            // var in the body that coincidentally shares the index
            // doesn't get captured by an outer subst entry.
            auto inner_subst = subst;
            inner_subst.erase(ft->var.index);
            return register_forall(ft->var, substitute(ft->body, inner_subst));
        }
        case TypeTag::LINEAR: {
            auto* lt = linear_of(ty);
            if (!lt)
                return ty;
            return register_linear(substitute(lt->inner, subst));
        }
        case TypeTag::MODULE: {
            auto* mt = module_of(ty);
            if (!mt)
                return ty;
            ModuleType new_mt;
            new_mt.members.reserve(mt->members.size());
            for (auto& [n, t] : mt->members)
                new_mt.members.push_back({n, substitute(t, subst)});
            new_mt.type_params = mt->type_params;
            new_mt.type_param_vars.reserve(mt->type_param_vars.size());
            for (auto& v : mt->type_param_vars)
                new_mt.type_param_vars.push_back(substitute(v, subst));
            return register_module(std::move(new_mt));
        }
        case TypeTag::VARIANT: {
            auto* vt = variant_of(ty);
            if (!vt)
                return ty;
            VariantType new_vt;
            new_vt.variants.reserve(vt->variants.size());
            for (auto& [name, args] : vt->variants) {
                std::vector<TypeId> new_args;
                new_args.reserve(args.size());
                for (auto& a : args)
                    new_args.push_back(substitute(a, subst));
                new_vt.variants.push_back({name, std::move(new_args)});
            }
            return register_variant(std::move(new_vt));
        }
        case TypeTag::RECORD: {
            auto* rt = record_of(ty);
            if (!rt)
                return ty;
            RecordType new_rt;
            new_rt.fields.reserve(rt->fields.size());
            for (auto& [name, type] : rt->fields)
                new_rt.fields.push_back({name, substitute(type, subst)});
            return register_record(std::move(new_rt));
        }
        default:
            return ty;
    }
}

TypeId TypeRegistry::meet(TypeId a, TypeId b) const {
    // Issue #1431: lock TypeRegistry for mutator `meet`
    WriteGuard lock(*this);
    // Issue #338 / #2148: meet (GLB) for occurrence and/or.
    // Finite predicate lattice — see type.ixx.
    if (!a.valid())
        return b;
    if (!b.valid())
        return a;
    if (a == b)
        return a;

    const TypeId dyn = dynamic_type();
    // Dynamic (Any) is lattice top: T ∩ Any = T.
    // Pre-#2148 treated index==0 as "pass through" which
    // matched this for Dynamic; keep the semantics explicit.
    TypeId result = dyn;
    if (a == dyn) {
        result = b;
    } else if (b == dyn) {
        result = a;
    } else if (is_subtype(a, b)) {
        // a <: b → GLB is a (more specific)
        result = a;
    } else if (is_subtype(b, a)) {
        result = b;
    } else if (type_equals(a, b)) {
        result = a;
    } else if (tag_of(a) == TypeTag::VARIANT && tag_of(b) == TypeTag::VARIANT &&
               name_of(a) == name_of(b)) {
        // Same ADT tag name (nominal): keep the first TypeId.
        result = a;
    } else {
        // Issue #2195: identical concrete scalar tags do not widen to
        // Dynamic (AC2). Differing tags (Int ∩ String) still → Dynamic.
        const auto ta = tag_of(a);
        const auto tb = tag_of(b);
        const bool scalar_concrete = (ta == TypeTag::INT || ta == TypeTag::BOOL ||
                                      ta == TypeTag::STRING || ta == TypeTag::FLOAT);
        if (ta == tb && scalar_concrete) {
            result = a;
        }
        // else: Int ∩ String, Int ∩ Float (if not subtype), etc. → Dynamic
    }

    // Issue #2148 / #2195: precise meet when inputs differ and we
    // still got a non-Dynamic answer (e.g. Int ∩ Any = Int, same-tag).
    if (a != b && result != dyn && result.valid()) {
        meet_precision_hit_total_.fetch_add(1, std::memory_order_relaxed);
        if (meet_precision_hit_counter_)
            meet_precision_hit_counter_->fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

TypeId TypeRegistry::join(TypeId a, TypeId b) const {
    // Issue #1431: lock TypeRegistry for mutator `join`
    WriteGuard lock(*this);
    // Issue #338 / #2148: join (LUB) for occurrence and/or.
    if (!a.valid())
        return b;
    if (!b.valid())
        return a;
    if (a == b)
        return a;

    const TypeId dyn = dynamic_type();
    // Dynamic is lattice top: T ∪ Any = Any.
    // Pre-#2148 wrongly treated index==0 as pass-through
    // (join(Any, Int) → Int); fix to Any.
    if (a == dyn || b == dyn)
        return dyn;
    if (is_subtype(a, b))
        return b; // a <: b → LUB is b
    if (is_subtype(b, a))
        return a;
    if (type_equals(a, b))
        return a;
    if (tag_of(a) == TypeTag::VARIANT && tag_of(b) == TypeTag::VARIANT && name_of(a) == name_of(b))
        return a;
    // Issue #2195: same concrete scalar tag → keep a (no Dynamic widen).
    {
        const auto ta = tag_of(a);
        const auto tb = tag_of(b);
        const bool scalar_concrete = (ta == TypeTag::INT || ta == TypeTag::BOOL ||
                                      ta == TypeTag::STRING || ta == TypeTag::FLOAT);
        if (ta == tb && scalar_concrete)
            return a;
    }
    // Int ∪ Float → Dynamic (no Number supertype registered).
    // String ∪ Int → Dynamic. No false precision.
    return dyn;
}

std::vector<TypeId> TypeRegistry::free_vars(TypeId id) const {
    ReadGuard lock(*this);
    std::vector<TypeId> result;
    if (!id.valid() || entry_unlocked(id.index) == nullptr)
        return result;
    std::vector<TypeId> stack = {id};
    std::unordered_set<std::uint32_t> seen;
    std::unordered_set<std::uint32_t> bound; // variables bound by enclosing ForallType
    while (!stack.empty()) {
        auto cur = stack.back();
        stack.pop_back();
        if (!cur.valid() || entry_unlocked(cur.index) == nullptr)
            continue;
        if (!seen.insert(cur.index).second)
            continue;
        if (auto* ft = forall_of(cur)) {
            bound.insert(ft->var.index);
            stack.push_back(ft->body);
            continue;
        }
        const Entry* ce = entry_unlocked(cur.index);
        if (ce != nullptr && ce->tag == TypeTag::TYPE_VAR) {
            if (!bound.contains(cur.index))
                result.push_back(cur); // preserve exact TypeId with generation
            continue;
        }
        if (auto* f = func_of(cur)) {
            stack.push_back(f->ret);
            for (auto& a : f->args)
                stack.push_back(a);
        }
        if (auto* lt = linear_of(cur)) {
            stack.push_back(lt->inner);
        }
        if (auto* mt = module_of(cur)) {
            for (auto& [n, t] : mt->members)
                stack.push_back(t);
        }
        if (auto* vt = variant_of(cur)) {
            for (auto& [name, args] : vt->variants)
                for (auto& a : args)
                    stack.push_back(a);
        }
        if (auto* rt = record_of(cur)) {
            for (auto& [name, t] : rt->fields)
                stack.push_back(t);
        }
    }
    return result;
}

std::string TypeRegistry::format_type(TypeId id) const {
    ReadGuard lock(*this);
    auto tag = tag_of(id);
    switch (tag) {
        case TypeTag::FUNC: {
            auto* f = func_of(id);
            if (!f)
                return "<func>";
            std::string s = "(";
            for (std::size_t i = 0; i < f->args.size(); i++) {
                if (i > 0)
                    s += " ";
                s += format_type(f->args[i]);
            }
            return s + " -> " + format_type(f->ret) + ")";
        }
        case TypeTag::TYPE_VAR: {
            const auto name = name_of(id);
            // Issue #5363: an auto-generated unification variable (`__tNNNN`,
            // see ConstraintSystem::fresh_var_named) is an internal solver id.
            // Printing it in a user-facing diagnostic ("expected (__t5059 ->
            // __t5063), got Void") leaks an implementation detail the reader
            // cannot name or annotate; render it as an unknown instead. Named
            // variables (a parameter hint, `list-elem`) keep their name.
            if (name.size() > 3 && name.substr(0, 3) == "__t") {
                bool digits = true;
                for (const char c : name.substr(3))
                    if (c < '0' || c > '9')
                        digits = false;
                if (digits)
                    return std::string("?");
            }
            return std::string(name);
        }
        case TypeTag::FORALL: {
            auto* ft = forall_of(id);
            if (!ft)
                return "<forall>";
            return "∀" + format_type(ft->var) + ". " + format_type(ft->body);
        }
        case TypeTag::LINEAR: {
            auto* lt = linear_of(id);
            if (!lt)
                return "<linear>";
            return "(Linear " + format_type(lt->inner) + ")";
        }
        case TypeTag::MODULE: {
            auto* mt = module_of(id);
            if (!mt)
                return "<module>";
            std::string s = "Module{";
            for (auto& [n, t] : mt->members) {
                if (s.back() != '{')
                    s += ", ";
                s += n + ": " + format_type(t);
            }
            return s + "}";
        }
        case TypeTag::VARIANT: {
            {
                const auto stored_name = name_of(id);
                if (!stored_name.empty() && stored_name != "<variant>" &&
                    !stored_name.starts_with("Variant{"))
                    return std::string(stored_name);
            }
            auto* vt = variant_of(id);
            if (!vt) {
                // Registered via register_type(name) — use the stored name
                auto n = name_of(id);
                if (!n.empty() && n != "<variant>")
                    return std::string(n);
                return "<variant>";
            }
            std::string s = "Variant{";
            for (auto& [name, args] : vt->variants) {
                if (s.back() != '{')
                    s += ", ";
                s += "(" + name;
                for (auto& a : args)
                    s += " " + format_type(a);
                s += ")";
            }
            return s + "}";
        }
        case TypeTag::RECORD: {
            auto* rt = record_of(id);
            if (!rt) {
                auto n = name_of(id);
                if (!n.empty() && n != "<record>")
                    return std::string(n);
                return "<record>";
            }
            std::string s = "Record{";
            for (auto& [name, type] : rt->fields) {
                if (s.back() != '{')
                    s += ", ";
                s += name + ": " + format_type(type);
            }
            return s + "}";
        }
        case TypeTag::CAPABILITY: {
            auto* cap = capability_of(id);
            if (!cap)
                return "<capability>";
            if (cap->is_unrestricted)
                return "Capability{*}";
            std::string s = "Capability{";
            for (std::size_t i = 0; i < cap->effects.size(); ++i) {
                if (i > 0)
                    s += ", ";
                s += cap->effects[i];
            }
            return s + "}";
        }
        case TypeTag::EFFECT: {
            auto* eff = effect_of(id);
            if (!eff)
                return "<effect>";
            auto s = std::string("!") + eff->name;
            if (eff->arg.valid())
                s += "[" + format_type(eff->arg) + "]";
            return s;
        }
        default:
            return std::string(name_of(id));
    }
}

void TypeRegistry::register_adt_constructors(TypeId type_id,
                                             std::vector<std::string> constructors) {
    if (base_ != nullptr) {
        base_->register_adt_constructors(type_id, std::move(constructors));
        return;
    }
    // Issue #1431: lock TypeRegistry for mutator `register_adt_constructors`
    WriteGuard lock(*this);
    if (Entry* e = entry_unlocked(type_id.index))
        e->adt_constructors = std::move(constructors);
}

const std::vector<std::string>* TypeRegistry::get_adt_constructors(TypeId type_id) const {
    ReadGuard lock(*this);
    if (const Entry* e = current_entry_unlocked(type_id)) {
        if (const auto& opt = e->adt_constructors)
            return &*opt;
    }
    return nullptr;
}

// Issue #78: TypeRegistry unbounded memory growth.
// compact() reclaims all non-predefined entries, bumps the generation
// counter (invalidating all TypeIds from prior generations), and
// re-registers the 10 predefined types so int_type() / string_type()
// etc. continue to work. After this call, any TypeId with
// `generation < generation()` is stale.
std::uint32_t TypeRegistry::compact() {
    if (base_ != nullptr) {
        contract_assert(false);
        return 0;
    }
    // Issue #1431: lock TypeRegistry for mutator `compact`
    WriteGuard lock(*this);
    std::uint32_t before = static_cast<std::uint32_t>(entries_.size());
    // Issue #4404: publish the new generation before re-register.
    // fetch_add returns the previous value; register_type observes
    // the stored value via current_generation().
    (void)next_generation_.fetch_add(1, std::memory_order_acq_rel);
    // Explicitly destroy each Entry's owned resources (FuncType::args,
    // ModuleType body, etc.) BEFORE the arena's bytes are reclaimed.
    // TypeEntryArena only does raw byte deallocation, not ~T(), so
    // walking entries_ here is required to avoid leaking every
    // std::vector child of every std::optional<...> member.
    destroy_all_entries();
    entries_.shrink_to_fit();
    // Reset the entry arena so all the old Entry storage is released.
    // (The index→pointer map is what gets reused; the pointed-to
    // Entries themselves lived in arena_ chunks.)
    arena_.reset();
    name_to_id_.clear();
    name_to_id_.rehash(0); // rehash to smallest bucket count
    intern_.clear();       // Issue #4557: indexes refer to the dropped entries
    type_by_tag_name_.clear();
    intern_log_.clear();
    tag_name_log_.clear();
    name_log_.clear();
    reusable_prefix_ = 0;
    reusable_prefix_cp_ = {};
    canonical_bound_vars_.clear();
    // Re-register the 10 predefined types so the basic lookups work.
    // Each new TypeId carries the bumped generation.
    register_type(TypeTag::DYNAMIC, "Any");
    register_type(TypeTag::INT, "Int");
    register_type(TypeTag::BOOL, "Bool");
    register_type(TypeTag::STRING, "String");
    register_type(TypeTag::VOID, "Void");
    register_type(TypeTag::TYPE, "Type");
    register_type(TypeTag::VECTOR, "Vector");
    register_type(TypeTag::FLOAT, "Float");
    register_type(TypeTag::PAIR, "Pair");
    register_type(TypeTag::HASH, "Hash");
    std::uint32_t reclaimed = before - static_cast<std::uint32_t>(entries_.size());
    return reclaimed;
}

Checkpoint TypeRegistry::checkpoint_unlocked() const {
    Checkpoint cp;
    cp.size = static_cast<std::uint32_t>(entries_.size());
    cp.generation = current_generation();
    cp.reclaim_epoch = reclaim_epoch_.load(std::memory_order_relaxed);
    cp.intern_log = static_cast<std::uint32_t>(intern_log_.size());
    cp.tag_name_log = static_cast<std::uint32_t>(tag_name_log_.size());
    cp.name_log = static_cast<std::uint32_t>(name_log_.size());
    cp.arena = arena_.mark();
    return cp;
}

Checkpoint TypeRegistry::checkpoint() const {
    WriteGuard lock(*this);
    return checkpoint_unlocked();
}

std::uint32_t TypeRegistry::reclaim_to_unlocked(const Checkpoint& cp) {
    if (cp.generation != current_generation() || cp.size > entries_.size() ||
        cp.reclaim_epoch != reclaim_epoch_.load(std::memory_order_relaxed)) {
        reclaim_refused_total_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto before = static_cast<std::uint32_t>(entries_.size());
    for (std::size_t i = entries_.size(); i > cp.size; --i) {
        Entry* e = entries_[i - 1];
        if (e)
            arena_.destroy(e);
    }
    entries_.resize(cp.size);
    // Undo the intern index in reverse insertion order. Only the exact
    // (key, index) pair is removed; a key re-registered after the
    // checkpoint keeps its newer mapping.
    while (intern_log_.size() > cp.intern_log) {
        const auto rec = intern_log_.back();
        intern_log_.pop_back();
        auto [b, e] = intern_.equal_range(rec.key);
        for (auto it = b; it != e; ++it) {
            if (it->second == rec.index) {
                intern_.erase(it);
                break;
            }
        }
    }
    while (tag_name_log_.size() > cp.tag_name_log) {
        auto rec = std::move(tag_name_log_.back());
        tag_name_log_.pop_back();
        auto it = type_by_tag_name_.find(rec.key);
        if (it != type_by_tag_name_.end() && it->second == rec.index)
            type_by_tag_name_.erase(it);
    }
    while (name_log_.size() > cp.name_log) {
        auto rec = std::move(name_log_.back());
        name_log_.pop_back();
        auto it = name_to_id_.find(rec.key);
        if (it != name_to_id_.end() && it->second.index == rec.index)
            name_to_id_.erase(it);
    }
    arena_.rewind(cp.arena);
    reclaim_epoch_.fetch_add(1, std::memory_order_relaxed);
    return before - cp.size;
}

std::uint32_t TypeRegistry::reclaim_to(const Checkpoint& cp) {
    WriteGuard lock(*this);
    return reclaim_to_unlocked(cp);
}

void TypeRegistry::note_reusable_prefix() {
    if (base_ != nullptr) {
        contract_assert(false);
        return;
    }
    WriteGuard lock(*this);
    if (reusable_prefix_ != 0)
        return;
    reusable_prefix_ = static_cast<std::uint32_t>(entries_.size());
    reusable_prefix_cp_ = checkpoint_unlocked();
}

std::uint32_t TypeRegistry::reclaim_above_prefix() {
    if (base_ != nullptr) {
        contract_assert(false);
        return 0;
    }
    WriteGuard lock(*this);
    if (reusable_prefix_ == 0)
        return 0;
    // Issue #5663: the prefix checkpoint is reused by every offload job.
    // Each successful reclaim bumps reclaim_epoch_, so carry the current
    // epoch into the copy; otherwise the second and later jobs are refused
    // and their arena tail stays allocated.
    Checkpoint cp = reusable_prefix_cp_;
    cp.reclaim_epoch = reclaim_epoch_.load(std::memory_order_relaxed);
    return reclaim_to_unlocked(cp);
}

// Issue #70 follow-up: TypeId interning. Two helpers that compare
// TypeIds by structural content rather than by raw id. Used by the
// register_* methods to dedup identical types.

// Structural hash. FNV-1a, combining the tag with the relevant
// components. Order matters for records/variants/modules (use the
// insertion order — which is the canonical order). Sets (capability
// effects) sort first for hash invariance.
// Issue #4557: intern index helpers. Each key mixes exactly what the
// matching register_* predicate compares (children through type_hash,
// which equal types share), so every possible match is a candidate.
template <typename Match>
TypeId TypeRegistry::find_interned_in(const TypeRegistry& owner, std::uint64_t key,
                                      Match&& match) const {
    for (std::uint32_t i : owner.intern_candidates(key)) {
        const Entry* e = owner.entry_unlocked(i);
        if (e != nullptr && match(*e))
            return TypeId{i, current_generation()};
    }
    return TypeId{};
}

std::vector<std::uint32_t> TypeRegistry::intern_candidates(std::uint64_t key) const {
    std::vector<std::uint32_t> out;
    auto [b, e] = intern_.equal_range(key);
    for (auto it = b; it != e; ++it)
        if (it->second < entries_.size())
            out.push_back(base_ ? window_base_ + it->second : it->second);
    std::sort(out.begin(), out.end());
    return out;
}

std::uint64_t TypeRegistry::func_key(const std::vector<TypeId>& args, TypeId ret) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::FUNC));
    mix(args.size());
    for (auto a : args)
        mix(type_hash(a));
    mix(type_hash(ret));
    return h;
}

std::uint64_t TypeRegistry::forall_key(TypeId var, TypeId body) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::FORALL));
    mix(var.index);
    mix(type_hash(body));
    return h;
}

std::uint64_t TypeRegistry::linear_key(TypeId inner) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::LINEAR));
    mix(type_hash(inner));
    return h;
}

std::uint64_t TypeRegistry::effect_key(std::string_view name) const {
    // The arg is compared with type_equals after the name; keying on the
    // name alone keeps every same-name effect a candidate.
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::EFFECT));
    mix(std::hash<std::string_view>{}(name));
    return h;
}

std::uint64_t TypeRegistry::module_key(const ModuleType& mt) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::MODULE));
    mix(mt.members.size());
    for (auto& [n, t] : mt.members) {
        mix(std::hash<std::string>{}(n));
        mix(type_hash(t));
    }
    return h;
}

std::uint64_t TypeRegistry::record_key(const RecordType& rt) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::RECORD));
    mix(rt.fields.size());
    for (auto& [n, t] : rt.fields) {
        mix(std::hash<std::string>{}(n));
        mix(type_hash(t));
    }
    return h;
}

std::uint64_t TypeRegistry::variant_key(const VariantType& vt) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::VARIANT));
    mix(vt.variants.size());
    for (auto& [n, args] : vt.variants) {
        mix(std::hash<std::string>{}(n));
        mix(args.size());
        for (auto a : args)
            mix(type_hash(a));
    }
    return h;
}

std::uint64_t TypeRegistry::capability_key(const std::vector<std::string>& effects,
                                           bool unrestricted) const {
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(TypeTag::CAPABILITY));
    mix(static_cast<std::uint64_t>(unrestricted));
    auto sorted = effects;
    std::sort(sorted.begin(), sorted.end());
    mix(sorted.size());
    for (auto& e : sorted)
        mix(std::hash<std::string>{}(e));
    return h;
}

std::string TypeRegistry::tag_name_key(TypeTag tag, std::string_view name) {
    std::string k;
    k.reserve(name.size() + 2);
    k.push_back(static_cast<char>(static_cast<std::uint8_t>(tag) + 1));
    k.push_back('\x1f');
    k.append(name);
    return k;
}

std::uint64_t TypeRegistry::type_hash(TypeId a) const {
    auto tag = tag_of(a);
    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * ::aura::compiler::stats::kFnvPrime; };
    mix(static_cast<std::uint64_t>(tag));
    switch (tag) {
        case TypeTag::TYPE_VAR:
            mix(a.index);
            break;
        case TypeTag::FUNC: {
            auto* f = func_of(a);
            if (f) {
                mix(f->args.size());
                for (auto arg : f->args)
                    mix(type_hash(arg));
                mix(type_hash(f->ret));
            }
            break;
        }
        case TypeTag::LINEAR: {
            auto* l = linear_of(a);
            if (l)
                mix(type_hash(l->inner));
            break;
        }
        case TypeTag::MODULE: {
            auto* m = module_of(a);
            if (m) {
                mix(m->members.size());
                for (auto& [n, t] : m->members) {
                    mix(std::hash<std::string>{}(n));
                    mix(type_hash(t));
                }
            }
            break;
        }
        case TypeTag::VARIANT: {
            auto* v = variant_of(a);
            if (v) {
                mix(v->variants.size());
                for (auto& [n, args] : v->variants) {
                    mix(std::hash<std::string>{}(n));
                    mix(args.size());
                    for (auto a : args)
                        mix(type_hash(a));
                }
            }
            break;
        }
        case TypeTag::RECORD: {
            auto* r = record_of(a);
            if (r) {
                mix(r->fields.size());
                for (auto& [n, t] : r->fields) {
                    mix(std::hash<std::string>{}(n));
                    mix(type_hash(t));
                }
            }
            break;
        }
        case TypeTag::EFFECT: {
            auto* e = effect_of(a);
            if (e) {
                mix(std::hash<std::string>{}(e->name));
                mix(type_hash(e->arg));
            }
            break;
        }
        case TypeTag::CAPABILITY: {
            auto* c = capability_of(a);
            if (c) {
                // Sort effects for order-independent hash.
                std::vector<std::string> sorted(c->effects);
                std::sort(sorted.begin(), sorted.end());
                mix(c->is_unrestricted);
                mix(sorted.size());
                for (auto& e : sorted)
                    mix(std::hash<std::string>{}(e));
            }
            break;
        }
        case TypeTag::FORALL: {
            auto* f = forall_of(a);
            if (f) {
                mix(f->var.index);
                mix(type_hash(f->body));
            }
            break;
        }
        default:
            break; // leaves: tag alone is enough
    }
    return h;
}

// Structural equality. Same-tag rules: args/ret/inner/members/variants/
// fields compared recursively. For capability, the effect SETS must
// match (order-independent). For different tags, never equal.
bool TypeRegistry::type_equals(TypeId a, TypeId b) const {
    if (a == b)
        return true;
    ReadGuard lock(*this);
    auto tag_a = tag_of(a);
    auto tag_b = tag_of(b);
    if (tag_a != tag_b)
        return false;
    switch (tag_a) {
        case TypeTag::TYPE_VAR:
            return a.index == b.index;
        case TypeTag::FUNC: {
            auto* fa = func_of(a);
            auto* fb = func_of(b);
            if (!fa || !fb)
                return false;
            if (fa->args.size() != fb->args.size())
                return false;
            for (std::size_t i = 0; i < fa->args.size(); ++i) {
                if (fa->args[i] == fb->args[i])
                    continue;
                if (!type_equals(fa->args[i], fb->args[i]))
                    return false;
            }
            if (fa->ret == fb->ret)
                return true;
            return type_equals(fa->ret, fb->ret);
        }
        case TypeTag::LINEAR: {
            auto* la = linear_of(a);
            auto* lb = linear_of(b);
            if (!la || !lb)
                return false;
            if (la->inner == lb->inner)
                return true;
            return type_equals(la->inner, lb->inner);
        }
        case TypeTag::MODULE: {
            auto* ma = module_of(a);
            auto* mb = module_of(b);
            if (!ma || !mb)
                return false;
            if (ma->members.size() != mb->members.size())
                return false;
            for (std::size_t i = 0; i < ma->members.size(); ++i) {
                if (ma->members[i].first != mb->members[i].first)
                    return false;
                if (ma->members[i].second == mb->members[i].second)
                    continue;
                if (!type_equals(ma->members[i].second, mb->members[i].second))
                    return false;
            }
            return true;
        }
        case TypeTag::VARIANT: {
            auto* va = variant_of(a);
            auto* vb = variant_of(b);
            if (!va || !vb)
                return false;
            if (va->variants.size() != vb->variants.size())
                return false;
            for (std::size_t i = 0; i < va->variants.size(); ++i) {
                if (va->variants[i].first != vb->variants[i].first)
                    return false;
                if (va->variants[i].second.size() != vb->variants[i].second.size())
                    return false;
                for (std::size_t j = 0; j < va->variants[i].second.size(); ++j) {
                    if (va->variants[i].second[j] == vb->variants[i].second[j])
                        continue;
                    if (!type_equals(va->variants[i].second[j], vb->variants[i].second[j]))
                        return false;
                }
            }
            return true;
        }
        case TypeTag::RECORD: {
            auto* ra = record_of(a);
            auto* rb = record_of(b);
            if (!ra || !rb)
                return false;
            if (ra->fields.size() != rb->fields.size())
                return false;
            for (std::size_t i = 0; i < ra->fields.size(); ++i) {
                if (ra->fields[i].first != rb->fields[i].first)
                    return false;
                if (ra->fields[i].second == rb->fields[i].second)
                    continue;
                if (!type_equals(ra->fields[i].second, rb->fields[i].second))
                    return false;
            }
            return true;
        }
        case TypeTag::EFFECT: {
            auto* ea = effect_of(a);
            auto* eb = effect_of(b);
            if (!ea || !eb)
                return false;
            return ea->name == eb->name && type_equals(ea->arg, eb->arg);
        }
        case TypeTag::CAPABILITY: {
            auto* ca = capability_of(a);
            auto* cb = capability_of(b);
            if (!ca || !cb)
                return false;
            if (ca->is_unrestricted != cb->is_unrestricted)
                return false;
            if (ca->effects.size() != cb->effects.size())
                return false;
            // Order-independent set comparison.
            for (auto& e : ca->effects) {
                bool found = false;
                for (auto& e2 : cb->effects) {
                    if (e == e2) {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return false;
            }
            return true;
        }
        case TypeTag::FORALL: {
            auto* fa = forall_of(a);
            auto* fb = forall_of(b);
            if (!fa || !fb)
                return false;
            if (fa->var.index != fb->var.index)
                return false;
            if (fa->body == fb->body)
                return true;
            return type_equals(fa->body, fb->body);
        }
        default:
            return false; // leaves: handled by a == b above (only same tag)
    }
}

} // namespace aura::core
