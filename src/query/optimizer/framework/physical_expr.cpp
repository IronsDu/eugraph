#include "query/optimizer/framework/physical_expr.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"

#include <type_traits>

namespace eugraph {
namespace optimizer {

namespace {

template <typename> inline constexpr bool kAlwaysFalse = false;

} // namespace

uint64_t hashPhysicalPayload(const PhysicalOpPayload& payload) {
    uint64_t h = static_cast<uint64_t>(payload.index()) * 0x9e3779b97f4a7c15ULL;
    std::visit(
        [&](const auto& p) {
            using T = std::decay_t<decltype(p)>;
            if constexpr (std::is_same_v<T, NoPhysicalPayload>) {
                // No extra fields beyond variant index.
            } else if constexpr (std::is_same_v<T, HashBuildPayload>) {
                h ^= p.build_left ? 1ULL : 0ULL;
            } else if constexpr (std::is_same_v<T, VarLenExpandPayload>) {
                h ^= p.batch_shortest_path ? 2ULL : 0ULL;
            } else if constexpr (std::is_same_v<T, SortPayload>) {
                h ^= static_cast<uint64_t>(p.mode) << 4;
                h ^= p.prefix_unchecked ? 4ULL : 0ULL;
            } else if constexpr (std::is_same_v<T, ExistsProbeDesc>) {
                h ^= static_cast<uint64_t>(p.edge_label) + 0x9e3779b97f4a7c15ULL;
                h ^= static_cast<uint64_t>(p.direction) << 8;
                for (LabelId lid : p.dst_labels) {
                    h ^= static_cast<uint64_t>(lid);
                    h *= 1099511628211ULL;
                }
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled PhysicalOpPayload alternative in hashPhysicalPayload");
            }
        },
        payload);
    return h;
}

uint64_t hashPhysicalExpr(const PhysicalExpr& phys) {
    uint64_t h = static_cast<uint64_t>(phys.tag);
    h *= 1099511628211ULL;
    h ^= hashPhysicalPayload(phys.payload);
    h *= 1099511628211ULL;
    const auto& desc = logicalOpDescriptorForOp(phys.source);
    if (desc.hash_payload)
        h ^= desc.hash_payload(phys.source);
    return h;
}

bool equalPhysicalExpr(const PhysicalExpr& a, const PhysicalExpr& b) {
    if (a.tag != b.tag)
        return false;
    if (a.payload != b.payload)
        return false;
    if (a.source.index() != b.source.index())
        return false;
    const auto& desc = logicalOpDescriptorForOp(a.source);
    return desc.equals_payload ? desc.equals_payload(a.source, b.source) : false;
}

PhysicalExpr clonePhysicalExpr(const PhysicalExpr& src) {
    PhysicalExpr result;
    result.tag = src.tag;
    result.payload = src.payload;
    const auto& desc = logicalOpDescriptorForOp(src.source);
    if (desc.clone_payload_into)
        desc.clone_payload_into(src.source, result.source);
    return result;
}

} // namespace optimizer
} // namespace eugraph
