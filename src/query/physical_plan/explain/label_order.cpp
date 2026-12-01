#include "query/physical_plan/explain/label_order.hpp"

namespace eugraph {
namespace compute {

LabelOrderByName buildLabelOrderByName(const std::unordered_map<std::string, binder::ColumnInfo>& symbols) {
    LabelOrderByName order;
    for (const auto& [name, info] : symbols) {
        if (!info.source_labels.empty())
            order[name] = info.source_labels;
    }
    return order;
}

} // namespace compute
} // namespace eugraph
