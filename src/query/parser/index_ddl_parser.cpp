#include "query/parser/index_ddl_parser.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

namespace eugraph {

namespace {

std::string toUpper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::toupper(c); });
    return s;
}

std::string trim(const std::string& s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos)
        return {};
    auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool expectWord(std::istringstream& iss, const std::string& expected) {
    std::string word;
    if (!(iss >> word))
        return false;
    return toUpper(word) == toUpper(expected);
}

void skipSpaces(std::istringstream& iss) {
    while (iss.peek() != EOF && std::isspace(iss.peek()))
        iss.get();
}

/// Parse one accessor: `var.prop [ASC|DESC]` (weak) or `var::Label.prop [ASC|DESC]`
/// (strong). Direction defaults to ASC; an unknown direction token or extra token
/// is rejected instead of being silently ignored.
bool parsePropertyAccessor(const std::string& raw, IndexPropertyAccessor& out, std::string& error) {
    std::istringstream iss(raw);
    std::string target;
    if (!(iss >> target)) {
        error = "empty index accessor";
        return false;
    }
    std::string direction;
    if (iss >> direction) {
        const auto upper = toUpper(direction);
        if (upper == "ASC") {
            out.ascending = true;
        } else if (upper == "DESC") {
            out.ascending = false;
        } else {
            error = "invalid index accessor direction '" + direction + "' (expected ASC or DESC)";
            return false;
        }
        std::string extra;
        if (iss >> extra) {
            error = "unexpected token '" + extra + "' in index accessor '" + raw + "'";
            return false;
        }
    }

    auto last_dot = target.rfind('.');
    if (last_dot == std::string::npos) {
        error = "invalid index accessor '" + target + "' (expected variable.property)";
        return false;
    }
    std::string prefix = trim(target.substr(0, last_dot));
    std::string prop = trim(target.substr(last_dot + 1));
    if (prop.empty() || prefix.empty()) {
        error = "invalid index accessor '" + target + "' (expected variable.property)";
        return false;
    }

    auto strong_pos = prefix.find("::");
    if (strong_pos != std::string::npos) {
        std::string source = trim(prefix.substr(strong_pos + 2));
        if (source.empty()) {
            error = "invalid strong accessor '" + target + "' (missing source label)";
            return false;
        }
        out.is_strong = true;
        out.source_label = source;
    }
    out.property_name = prop;
    return true;
}

/// Read `(n.prop1 [ASC], n.prop2 DESC, ...)`; every item must be a valid accessor.
bool readPropertyList(std::istringstream& iss, std::vector<IndexPropertyAccessor>& out, std::string& error) {
    skipSpaces(iss);
    char c = 0;
    if (!(iss >> c) || c != '(') {
        error = "expected '(' after ON";
        return false;
    }

    std::string raw;
    bool closed = false;
    while (iss.get(c)) {
        if (c == ')') {
            closed = true;
            break;
        }
        raw += c;
    }
    if (!closed) {
        error = "expected ')' after index property list";
        return false;
    }

    // 逗号切分（属性名不含逗号/空格；方向 token 在切片内解析）。
    std::vector<std::string> items;
    std::string token;
    for (char ch : raw) {
        if (ch == ',') {
            items.push_back(std::move(token));
            token.clear();
        } else {
            token += ch;
        }
    }
    items.push_back(std::move(token));

    for (const auto& item : items) {
        auto trimmed = trim(item);
        if (trimmed.empty()) {
            error = "empty index accessor";
            return false;
        }
        IndexPropertyAccessor acc;
        std::string item_error;
        if (!parsePropertyAccessor(trimmed, acc, item_error)) {
            error = item_error;
            return false;
        }
        out.push_back(std::move(acc));
    }
    return true;
}

IndexDdlStatement errorStatement(std::string message) {
    IndexDdlStatement stmt;
    stmt.syntax_error = std::move(message);
    return stmt;
}

} // namespace

std::optional<IndexDdlStatement> IndexDdlParser::tryParse(const std::string& query) {
    auto trimmed = trim(query);
    if (trimmed.empty())
        return std::nullopt;

    std::istringstream iss(trimmed);
    std::string cmd;
    iss >> cmd;
    auto upper_cmd = toUpper(cmd);

    if (upper_cmd == "CREATE") {
        std::string next;
        iss >> next;
        auto upper_next = toUpper(next);

        bool unique = false;
        if (upper_next == "UNIQUE") {
            unique = true;
            iss >> next;
            upper_next = toUpper(next);
        }

        // 其它 CREATE 语句（CREATE (n:...) 等）→ 不是索引 DDL。
        if (upper_next != "INDEX")
            return std::nullopt;

        IndexDdlStatement stmt;
        stmt.unique = unique;

        // Read index name
        if (!(iss >> stmt.index_name))
            return errorStatement("expected index name after CREATE INDEX");

        // FOR
        if (!expectWord(iss, "FOR"))
            return errorStatement("expected FOR after index name");

        // Determine vertex or edge index by looking at the pattern
        // Vertex: FOR (n:Label) ON (n.prop)
        // Edge: FOR ()-[r:TYPE]-() ON (r.prop)
        skipSpaces(iss);
        char c = 0;
        if (!(iss >> c) || c != '(')
            return errorStatement("expected '(' after FOR");

        char next_c = iss.peek();
        if (next_c == ')') {
            // Edge index: ()-[r:TYPE]-()
            iss.get(); // consume ')'

            skipSpaces(iss);
            if (!(iss >> c) || c != '-')
                return errorStatement("expected '-[r:TYPE]-()' in edge index pattern");

            skipSpaces(iss);
            if (!(iss >> c) || c != '[')
                return errorStatement("expected '[' in edge index pattern");
            std::string var;
            while (iss.get(c) && c != ':')
                var += c;
            std::string label;
            while (iss.get(c) && c != ']')
                label += c;
            stmt.label_name = trim(label);
            if (stmt.label_name.empty())
                return errorStatement("missing edge label name in index pattern");
            stmt.type = IndexDdlStatement::CREATE_EDGE_INDEX;

            // Read '-()'
            skipSpaces(iss);
            if (!(iss >> c) || c != '-')
                return errorStatement("expected '-()' after edge pattern");
            skipSpaces(iss);
            if (!(iss >> c) || c != '(')
                return errorStatement("expected '()' after edge pattern");
            while (iss.get(c) && c != ')')
                ;
        } else {
            // Vertex index: (n:Label)
            iss.unget();
            std::string var_label;
            while (iss.get(c) && c != ')')
                var_label += c;
            // Parse var:label
            auto colon_pos = var_label.find(':');
            if (colon_pos == std::string::npos)
                return errorStatement("expected '(variable:Label)' in index pattern");
            stmt.label_name = trim(var_label.substr(colon_pos + 1));
            if (stmt.label_name.empty())
                return errorStatement("missing label name in index pattern");
            stmt.type = IndexDdlStatement::CREATE_VERTEX_INDEX;
        }

        // ON
        if (!expectWord(iss, "ON"))
            return errorStatement("expected ON after index pattern");

        // (var.prop1 [ASC|DESC], var.prop2 [ASC|DESC], ...) or strong accessors.
        std::string list_error;
        if (!readPropertyList(iss, stmt.accessors, list_error))
            return errorStatement(std::move(list_error));
        if (stmt.accessors.empty())
            return errorStatement("index has no property accessors");
        return stmt;
    }

    if (upper_cmd == "DROP") {
        std::string next;
        if (!(iss >> next) || toUpper(next) != "INDEX")
            return std::nullopt;
        IndexDdlStatement stmt;
        stmt.type = IndexDdlStatement::DROP_INDEX;
        if (!(iss >> stmt.index_name))
            return errorStatement("expected index name after DROP INDEX");
        return stmt;
    }

    if (upper_cmd == "SHOW") {
        std::string next;
        iss >> next;
        auto upper_next = toUpper(next);
        if (upper_next == "INDEXES" || upper_next == "INDEX") {
            IndexDdlStatement stmt;
            // Check if there's a name after "SHOW INDEX"
            std::string name;
            if (iss >> name) {
                stmt.type = IndexDdlStatement::SHOW_INDEX;
                stmt.index_name = name;
            } else {
                stmt.type = IndexDdlStatement::SHOW_INDEXES;
            }
            return stmt;
        }
    }

    return std::nullopt;
}

} // namespace eugraph
