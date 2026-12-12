#pragma once

#include <optional>
#include <string>
#include <vector>

namespace eugraph {

struct IndexPropertyAccessor {
    // Weak accessor: property_name only.
    // Strong accessor: source_label + property_name.
    bool is_strong = false;
    std::string source_label;
    std::string property_name;
    /// 该分量在索引键中的排序方向；缺省 ASC，DESC 分量按字节取反编码。
    bool ascending = true;
};

struct IndexDdlStatement {
    enum Type {
        CREATE_VERTEX_INDEX,
        CREATE_EDGE_INDEX,
        DROP_INDEX,
        SHOW_INDEXES,
        SHOW_INDEX
    };
    Type type = CREATE_VERTEX_INDEX;
    bool unique = false;
    std::string index_name;
    std::string label_name;
    std::vector<IndexPropertyAccessor> accessors;
    /// 非空 ⇒ 看起来是索引 DDL，但语法非法；执行器直接把它作为错误返回
    /// （而不是退回通用 Cypher 解析，避免误导性报错）。
    std::string syntax_error;
};

class IndexDdlParser {
public:
    static std::optional<IndexDdlStatement> tryParse(const std::string& query);
};

} // namespace eugraph
