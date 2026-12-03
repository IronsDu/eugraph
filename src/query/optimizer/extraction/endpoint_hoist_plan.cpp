#include "query/optimizer/extraction/endpoint_hoist_plan.hpp"

#include "common/config/env_vars.hpp"

#include <cstdlib>
#include <utility>

namespace eugraph {
namespace optimizer {

EndpointHoistPlans buildEndpointHoistPlans(std::vector<EndpointHoistFact> facts, binder::SlotAllocator& alloc) {
    static const bool disabled = std::getenv(config::kEnvEndpointHoistOff) != nullptr;
    if (disabled)
        return {};

    EndpointHoistPlans plans;
    plans.reserve(facts.size());
    for (auto& fact : facts) {
        if (fact.container == nullptr || fact.unwind == nullptr || fact.pattern_source == nullptr)
            continue;
        EndpointHoistPlan plan;
        plan.container = fact.container;
        plan.unwind = fact.unwind;
        plan.pattern_source = fact.pattern_source;
        plan.variable = std::move(fact.variable);
        plan.variable_slot = fact.variable_slot;
        plan.batch_index = fact.batch_index;
        plan.unwind_type = std::move(fact.unwind_type);
        plan.start.expr = std::move(fact.start.expr);
        plan.start.type = std::move(fact.start.type);
        plan.start.slot = alloc.nextInternal();
        plan.start.name = "__hoist_start_id_" + std::to_string(plan.start.slot);
        plan.end.expr = std::move(fact.end.expr);
        plan.end.type = std::move(fact.end.type);
        plan.end.slot = alloc.nextInternal();
        plan.end.name = "__hoist_end_id_" + std::to_string(plan.end.slot);
        plans.push_back(std::move(plan));
    }
    return plans;
}

} // namespace optimizer
} // namespace eugraph
