#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <string>

namespace eugraph {
namespace optimizer {

/// Resolve a slot through alias_map to its canonical root. Returns `slot`
/// unchanged if not in alias_map. Cycle-detected: returns the slot unchanged
/// after `kMaxDepth` hops (defensive; should not happen in well-formed plans).
binder::SlotId getCanonicalSlot(const AliasSlotMap& alias_map, binder::SlotId slot);

/// Read-only view over (NameSlotMap, AliasSlotMap) that funnels every
/// name→slot and slot→canonical resolution through one path. The maps remain
/// the storage — seeded by the binder, mutated only by lowerAliasPassthrough —
/// but every read site goes through SlotResolver so the canonical-chain
/// invariant (alias_map entry must point at a slot that exists in
/// name_to_slot's value set) is enforced at a single query point.
///
/// Why this exists: before SlotResolver, collectExprReqs / collectOpReqs /
/// collectSourceTypesOp / rewriteExpr / lowerAliasPassthroughOp each had
/// their own local `canonicalOfName` lambda duplicating the
/// slotForName + getCanonicalSlot composition. Any future pass copying that
/// pattern could forget the canonical step and silently key on the alias
/// slot instead of the root, fragmenting requirements across two keys.
/// Funneling through canonicalForName / canonicalOf makes the correct path
/// the only path.
class SlotResolver {
public:
    SlotResolver(const NameSlotMap& names, const AliasSlotMap& aliases, const ScopedSlotMap* scoped = nullptr)
        : names_(names), aliases_(aliases), scoped_(scoped) {}

    /// name → raw slot (no canonicalization). INVALID if name is empty/unknown.
    binder::SlotId slotForName(const std::string& name) const {
        if (name.empty())
            return binder::INVALID_SLOT_ID;
        auto it = names_.find(name);
        return it != names_.end() ? it->second : binder::INVALID_SLOT_ID;
    }

    /// scope + name → raw slot. Falls back to unscoped name map when the
    /// scope is invalid or the scoped map has no entry for that scope.
    binder::SlotId slotForName(binder::ScopeId scope, const std::string& name) const {
        if (scoped_ && scope != binder::INVALID_SCOPE_ID) {
            auto scope_it = scoped_->find(scope);
            if (scope_it != scoped_->end()) {
                auto it = scope_it->second.find(name);
                if (it != scope_it->second.end())
                    return it->second;
            }
        }
        return slotForName(name);
    }

    /// slot → canonical slot (root of alias chain). Same slot if not aliased.
    binder::SlotId canonicalOf(binder::SlotId slot) const {
        return getCanonicalSlot(aliases_, slot);
    }

    /// name → canonical slot. INVALID if name unknown. Use this whenever a
    /// downstream collector / rewriter needs to key or look up by variable —
    /// skipping the canonical step fragments state across alias and root.
    binder::SlotId canonicalForName(const std::string& name) const {
        binder::SlotId slot = slotForName(name);
        return slot == binder::INVALID_SLOT_ID ? binder::INVALID_SLOT_ID : canonicalOf(slot);
    }

    /// scope + name → canonical slot. Same fallback rule as slotForName.
    binder::SlotId canonicalForName(binder::ScopeId scope, const std::string& name) const {
        binder::SlotId slot = slotForName(scope, name);
        return slot == binder::INVALID_SLOT_ID ? binder::INVALID_SLOT_ID : canonicalOf(slot);
    }

    /// Ref-aware canonical lookup: bind-time slot is authoritative when the
    /// ref carries scope provenance; otherwise use the legacy name path.
    binder::SlotId canonicalForRef(const binder::BoundColumnRef& ref) const {
        if (ref.scope_id != binder::INVALID_SCOPE_ID && ref.slot_id != binder::INVALID_SLOT_ID)
            return canonicalOf(ref.slot_id);
        return canonicalForName(ref.scope_id, ref.name);
    }

    /// True when `name` has bindings in more than one scope.
    bool isAmbiguousName(const std::string& name) const {
        if (!scoped_)
            return false;
        size_t count = 0;
        for (const auto& [scope, bindings] : *scoped_) {
            (void)scope;
            if (bindings.count(name) != 0 && ++count > 1)
                return true;
        }
        return false;
    }

    const NameSlotMap& names() const {
        return names_;
    }
    const AliasSlotMap& aliases() const {
        return aliases_;
    }

private:
    const NameSlotMap& names_;
    const AliasSlotMap& aliases_;
    const ScopedSlotMap* scoped_ = nullptr;
};

/// Build alias_slot_map by scanning Project items. For each item of the form
/// `BoundVariableRef(X) AS Y`, records alias_map[slot(Y)] = slot(X). Aggregate
/// group_keys of the same form are also recorded. Cycle-safe by construction
/// (a chain like `n→m→k` resolves via repeated lookup; cycles would indicate
/// a binder bug).
AliasSlotMap collectAliasSlotMap(const binder::BoundLogicalOperator& root, const NameSlotMap& name_to_slot);

/// Extract the variable name an entity-object expression reads through:
/// BoundVariableRef / BoundColumnRef, unwrapping BoundLabelCast and
/// startNode()/endNode() function calls. Returns empty when not extractable.
/// Callers feed the result into SlotResolver (name → slot) or use it to key
/// requirements; it never allocates or rewrites.
std::string varNameFromObject(const binder::BoundExpression& obj);

} // namespace optimizer
} // namespace eugraph
