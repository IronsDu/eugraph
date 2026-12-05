#include "storage/meta/schema_relations.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {

namespace {

using Json = nlohmann::json;

bool parseLabelList(const Json& value, const std::unordered_map<std::string, LabelId>& name_to_id, const char* where,
                    std::vector<LabelId>& out, std::string& error) {
    if (value.is_null())
        return true;
    if (!value.is_array()) {
        error = std::string(where) + " must be an array";
        return false;
    }
    std::unordered_set<LabelId> seen;
    for (const auto& item : value) {
        if (!item.is_string()) {
            error = std::string(where) + " entries must be strings";
            return false;
        }
        const auto name = item.get<std::string>();
        auto it = name_to_id.find(name);
        if (it == name_to_id.end()) {
            error = std::string(where) + " references unknown label '" + name + "'";
            return false;
        }
        if (seen.insert(it->second).second)
            out.push_back(it->second);
    }
    std::sort(out.begin(), out.end());
    return true;
}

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
    std::unordered_map<LabelId, std::vector<LabelId>> derived_parents;
    std::unordered_map<EdgeLabelId, std::vector<LabelId>> edge_src;
    std::unordered_map<EdgeLabelId, std::vector<LabelId>> edge_dst;

    if (auto derived_it = root.find("derived"); derived_it != root.end()) {
        if (!derived_it->is_array()) {
            result.error = "'derived' must be an array";
            return result;
        }
        for (const auto& entry : *derived_it) {
            if (!entry.is_object() || !entry.contains("label") || !entry["label"].is_string()) {
                result.error = "each 'derived' entry needs a string 'label'";
                return result;
            }
            const auto child_name = entry["label"].get<std::string>();
            auto child_it = schema.label_name_to_id.find(child_name);
            if (child_it == schema.label_name_to_id.end()) {
                result.error = "derived label '" + child_name + "' does not exist";
                return result;
            }
            std::vector<LabelId> parents;
            if (!parseLabelList(entry.value("parents", Json::array()), schema.label_name_to_id, "parents", parents,
                                result.error))
                return result;
            if (!parents.empty()) {
                auto& stored = derived_parents[child_it->second];
                stored.insert(stored.end(), parents.begin(), parents.end());
                std::sort(stored.begin(), stored.end());
                stored.erase(std::unique(stored.begin(), stored.end()), stored.end());
            }
        }
    }

    if (auto edges_it = root.find("edges"); edges_it != root.end()) {
        if (!edges_it->is_array()) {
            result.error = "'edges' must be an array";
            return result;
        }
        for (const auto& entry : *edges_it) {
            if (!entry.is_object() || !entry.contains("label") || !entry["label"].is_string()) {
                result.error = "each 'edges' entry needs a string 'label'";
                return result;
            }
            const auto edge_name = entry["label"].get<std::string>();
            auto edge_it = schema.edge_label_name_to_id.find(edge_name);
            if (edge_it == schema.edge_label_name_to_id.end()) {
                result.error = "edge label '" + edge_name + "' does not exist";
                return result;
            }
            std::vector<LabelId> src;
            std::vector<LabelId> dst;
            if (!parseLabelList(entry.value("src", Json::array()), schema.label_name_to_id, "src", src, result.error))
                return result;
            if (!parseLabelList(entry.value("dst", Json::array()), schema.label_name_to_id, "dst", dst, result.error))
                return result;
            if (!src.empty()) {
                auto& stored = edge_src[edge_it->second];
                stored.insert(stored.end(), src.begin(), src.end());
                std::sort(stored.begin(), stored.end());
                stored.erase(std::unique(stored.begin(), stored.end()), stored.end());
            }
            if (!dst.empty()) {
                auto& stored = edge_dst[edge_it->second];
                stored.insert(stored.end(), dst.begin(), dst.end());
                std::sort(stored.begin(), stored.end());
                stored.erase(std::unique(stored.begin(), stored.end()), stored.end());
            }
        }
    }

    schema.derived_parents = std::move(derived_parents);
    schema.edge_src_labels = std::move(edge_src);
    schema.edge_dst_labels = std::move(edge_dst);
    result.loaded = true;
    result.derived_relations = schema.derived_parents.size();
    result.edge_relations = schema.edge_src_labels.size() + schema.edge_dst_labels.size();
    return result;
}

} // namespace eugraph
