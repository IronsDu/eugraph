#include "storage/meta/schema_relations.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>

namespace eugraph {

namespace {

using Json = nlohmann::json;

} // namespace

SchemaRelationsLoadResult loadSchemaRelationsFile(const std::string& path, GraphSchema& schema) {
    SchemaRelationsLoadResult result;
    std::ifstream in(path);
    if (!in) {
        result.error = "cannot open " + path;
        return result;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();

    Json root;
    try {
        root = Json::parse(buffer.str());
    } catch (const std::exception& e) {
        result.error = std::string("invalid JSON: ") + e.what();
        return result;
    }
    if (!root.is_object()) {
        result.error = "top-level value must be an object";
        return result;
    }
    auto version_it = root.find("version");
    if (version_it == root.end() || !version_it->is_number_integer() || version_it->get<int64_t>() != 1) {
        result.error = "unsupported or missing version (expected 1)";
        return result;
    }

    // Validate everything into temporaries first; only commit to the schema
    // after the whole file is known-good.
    std::unordered_map<LabelId, std::unordered_map<std::string, PropertyRangeStats>> vertex_ranges;
    std::unordered_map<EdgeLabelId, std::unordered_map<std::string, PropertyRangeStats>> edge_ranges;

    auto merge_range = [](PropertyRangeStats& dst, double lo, double hi) {
        if (!dst.valid) {
            dst.valid = true;
            dst.min_value = lo;
            dst.max_value = hi;
            return;
        }
        dst.min_value = std::min(dst.min_value, lo);
        dst.max_value = std::max(dst.max_value, hi);
    };
    auto parse_ranges = [&](const char* key, bool edge) -> bool {
        auto ranges_it = root.find(key);
        if (ranges_it == root.end())
            return true;
        if (!ranges_it->is_array()) {
            result.error = std::string("'") + key + "' must be an array";
            return false;
        }
        for (const auto& entry : *ranges_it) {
            if (!entry.is_object() || !entry.contains("label") || !entry["label"].is_string() ||
                !entry.contains("property") || !entry["property"].is_string() || !entry.contains("min") ||
                !entry.contains("max") || !entry["min"].is_number() || !entry["max"].is_number()) {
                result.error = std::string("each '") + key + "' entry needs string label/property and numeric min/max";
                return false;
            }
            const double lo = entry["min"].get<double>();
            const double hi = entry["max"].get<double>();
            if (!std::isfinite(lo) || !std::isfinite(hi) || lo > hi) {
                result.error = std::string("invalid min/max in '") + key + "'";
                return false;
            }
            const auto name = entry["label"].get<std::string>();
            const auto property = entry["property"].get<std::string>();
            if (edge) {
                auto edge_it = schema.edge_label_name_to_id.find(name);
                if (edge_it == schema.edge_label_name_to_id.end()) {
                    result.error = std::string(key) + " references unknown edge label '" + name + "'";
                    return false;
                }
                merge_range(edge_ranges[edge_it->second][property], lo, hi);
            } else {
                auto label_it = schema.label_name_to_id.find(name);
                if (label_it == schema.label_name_to_id.end()) {
                    result.error = std::string(key) + " references unknown label '" + name + "'";
                    return false;
                }
                merge_range(vertex_ranges[label_it->second][property], lo, hi);
            }
        }
        return true;
    };
    if (!parse_ranges("property_stats", false) || !parse_ranges("edge_property_stats", true))
        return result;

    schema.vertex_property_ranges = std::move(vertex_ranges);
    schema.edge_property_ranges = std::move(edge_ranges);
    result.loaded = true;
    result.property_relations = 0;
    for (const auto& [label, ranges] : schema.vertex_property_ranges)
        result.property_relations += ranges.size();
    for (const auto& [label, ranges] : schema.edge_property_ranges)
        result.property_relations += ranges.size();
    return result;
}

} // namespace eugraph
