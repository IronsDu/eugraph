#include "query/optimizer/framework/physical_expr.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"

#include <functional>

namespace eugraph {
namespace optimizer {

uint64_t hashPhysicalExpr(const PhysicalExpr& phys) {
    // Combine tag with source content hash via LogicalOpDescriptor.
    uint64_t h = static_cast<uint64_t>(phys.tag);
    h ^= phys.build_left ? 1u : 0u;
    h ^= phys.batch_shortest_path ? 2u : 0u;
    h ^= phys.sort_streaming ? 4u : 0u;
    h ^= phys.sort_prefix_streaming ? 8u : 0u;
    h ^= phys.sort_prefix_unchecked ? 16u : 0u;
    if (phys.exists_probe) {
        h ^= static_cast<uint64_t>(phys.exists_probe->edge_label) + 0x9e3779b97f4a7c15ULL;
        h ^= static_cast<uint64_t>(phys.exists_probe->direction);
        for (LabelId lid : phys.exists_probe->dst_labels)
            h ^= static_cast<uint64_t>(lid);
    }
    const auto& desc = logicalOpDescriptorForOp(phys.source);
    if (desc.hash_payload)
        h ^= desc.hash_payload(phys.source);
    h *= 1099511628211ULL; // FNV prime
    h ^= std::hash<std::string>{}(phys.enrich_variable);
    h *= 1099511628211ULL;
    for (const auto& [var, req] : phys.output_mat) {
        h ^= std::hash<std::string>{}(var);
        h ^= req.need_labels;
        for (const auto& [lid, props] : req.need_props) {
            h ^= static_cast<uint64_t>(lid);
            for (uint16_t pid : props)
                h ^= static_cast<uint64_t>(pid);
        }
    }
    h *= 1099511628211ULL;
    for (size_t i = 0; i < phys.required_input_mat.size(); ++i) {
        h ^= static_cast<uint64_t>(i) + 0x9e3779b97f4a7c15ULL;
        for (const auto& [var, req] : phys.required_input_mat[i]) {
            h ^= std::hash<std::string>{}(var);
            h ^= req.need_labels;
            for (const auto& [lid, props] : req.need_props) {
                h ^= static_cast<uint64_t>(lid);
                for (uint16_t pid : props)
                    h ^= static_cast<uint64_t>(pid);
            }
        }
    }
    return h;
}

bool equalPhysicalExpr(const PhysicalExpr& a, const PhysicalExpr& b) {
    if (a.tag != b.tag)
        return false;
    if (a.build_left != b.build_left)
        return false;
    if (a.batch_shortest_path != b.batch_shortest_path)
        return false;
    if (a.sort_streaming != b.sort_streaming)
        return false;
    if (a.sort_prefix_streaming != b.sort_prefix_streaming)
        return false;
    if (a.sort_prefix_unchecked != b.sort_prefix_unchecked)
        return false;
    if (a.exists_probe.has_value() != b.exists_probe.has_value())
        return false;
    if (a.exists_probe) {
        if (a.exists_probe->edge_label != b.exists_probe->edge_label ||
            a.exists_probe->direction != b.exists_probe->direction ||
            a.exists_probe->dst_labels != b.exists_probe->dst_labels)
            return false;
    }
    if (a.enrich_variable != b.enrich_variable)
        return false;
    if (a.output_mat != b.output_mat)
        return false;
    if (a.required_input_mat.size() != b.required_input_mat.size())
        return false;
    for (size_t i = 0; i < a.required_input_mat.size(); ++i) {
        if (a.required_input_mat[i] != b.required_input_mat[i])
            return false;
    }
    if (a.source.index() != b.source.index())
        return false;
    const auto& desc = logicalOpDescriptorForOp(a.source);
    return desc.equals_payload ? desc.equals_payload(a.source, b.source) : false;
}

PhysicalExpr clonePhysicalExpr(const PhysicalExpr& src) {
    PhysicalExpr result;
    result.tag = src.tag;
    result.build_left = src.build_left;
    result.batch_shortest_path = src.batch_shortest_path;
    result.sort_streaming = src.sort_streaming;
    result.sort_prefix_streaming = src.sort_prefix_streaming;
    result.sort_prefix_unchecked = src.sort_prefix_unchecked;
    result.exists_probe = src.exists_probe;
    const auto& desc = logicalOpDescriptorForOp(src.source);
    if (desc.clone_payload_into)
        desc.clone_payload_into(src.source, result.source);
    result.enrich_variable = src.enrich_variable;
    result.output_mat = src.output_mat;
    result.required_input_mat = src.required_input_mat;
    return result;
}

} // namespace optimizer
} // namespace eugraph
