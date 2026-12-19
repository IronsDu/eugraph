#include "program/loader/csv_loader.hpp"

#include "common/types/temporal_value.hpp"
#include "program/loader/batch_pipeline.hpp"
#include "program/loader/batch_retry.hpp"
#include "program/loader/loader_progress.hpp"

#include <folly/Try.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace loader {

namespace {

using json = nlohmann::json;

// ==================== 类型解析 ====================

CsvColumnType parseTypeName(const std::string& raw) {
    static const std::unordered_map<std::string, CsvColumnType> kTypes = {
        {"BOOL", CsvColumnType::BOOL},
        {"INT", CsvColumnType::INT64},
        {"INT64", CsvColumnType::INT64},
        {"LONG", CsvColumnType::INT64},
        {"DOUBLE", CsvColumnType::DOUBLE},
        {"STRING", CsvColumnType::STRING},
        {"BOOL[]", CsvColumnType::BOOL_ARRAY},
        {"INT[]", CsvColumnType::INT64_ARRAY},
        {"INT64[]", CsvColumnType::INT64_ARRAY},
        {"LONG[]", CsvColumnType::INT64_ARRAY},
        {"DOUBLE[]", CsvColumnType::DOUBLE_ARRAY},
        {"STRING[]", CsvColumnType::STRING_ARRAY},
        {"DATE", CsvColumnType::DATE},
        {"DATETIME", CsvColumnType::DATETIME},
        {"DATETIME_WITH_TZ", CsvColumnType::DATETIME_WITH_TZ},
        {"TIME", CsvColumnType::TIME},
        {"TIME_WITH_TZ", CsvColumnType::TIME_WITH_TZ},
        {"DURATION", CsvColumnType::DURATION},
        {"DATE[]", CsvColumnType::DATE_ARRAY},
        {"DATETIME[]", CsvColumnType::DATETIME_ARRAY},
        {"TIME[]", CsvColumnType::TIME_ARRAY},
        {"DURATION[]", CsvColumnType::DURATION_ARRAY},
    };
    auto it = kTypes.find(raw);
    if (it == kTypes.end())
        throw std::runtime_error("unknown column type: '" + raw + "'");
    return it->second;
}

thrift_service::PropertyType toThriftType(CsvColumnType t) {
    switch (t) {
    case CsvColumnType::BOOL:
        return thrift_service::PropertyType::BOOL;
    case CsvColumnType::INT64:
        return thrift_service::PropertyType::INT64;
    case CsvColumnType::DOUBLE:
        return thrift_service::PropertyType::DOUBLE;
    case CsvColumnType::STRING:
        return thrift_service::PropertyType::STRING;
    case CsvColumnType::BOOL_ARRAY:
    case CsvColumnType::INT64_ARRAY:
        return thrift_service::PropertyType::INT64_ARRAY;
    case CsvColumnType::DOUBLE_ARRAY:
        return thrift_service::PropertyType::DOUBLE_ARRAY;
    case CsvColumnType::STRING_ARRAY:
        return thrift_service::PropertyType::STRING_ARRAY;
    case CsvColumnType::DATE:
    case CsvColumnType::DATETIME:
    case CsvColumnType::DATETIME_WITH_TZ:
    case CsvColumnType::DATE_ARRAY:
    case CsvColumnType::DATETIME_ARRAY:
        return thrift_service::PropertyType::DATETIME;
    case CsvColumnType::TIME:
    case CsvColumnType::TIME_WITH_TZ:
    case CsvColumnType::TIME_ARRAY:
        return thrift_service::PropertyType::TIME;
    case CsvColumnType::DURATION:
    case CsvColumnType::DURATION_ARRAY:
        return thrift_service::PropertyType::DURATION;
    }
    return thrift_service::PropertyType::STRING;
}

// ==================== 取值与转换 ====================

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b])))
        b++;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
        e--;
    return s.substr(b, e - b);
}

std::vector<std::string> splitArray(const std::string& value) {
    std::vector<std::string> out;
    std::stringstream ss(value);
    std::string item;
    while (std::getline(ss, item, ';'))
        out.push_back(item);
    return out;
}

[[noreturn]] void failValue(const std::string& file, int line, const PropertySpec& spec, const std::string& value,
                            const std::string& why) {
    throw std::runtime_error(file + ":" + std::to_string(line) + ": column '" +
                             (spec.header.empty() ? std::to_string(spec.index) : spec.header) + "' (property '" +
                             spec.name + "'): cannot parse '" + value + "' as " + why);
}

int64_t parseI64(const std::string& file, int line, const PropertySpec& spec, const std::string& raw) {
    try {
        size_t pos = 0;
        int64_t v = std::stoll(raw, &pos);
        if (pos != raw.size())
            failValue(file, line, spec, raw, "INT64");
        return v;
    } catch (const std::runtime_error&) {
        throw;
    } catch (...) {
        failValue(file, line, spec, raw, "INT64");
    }
}

double parseF64(const std::string& file, int line, const PropertySpec& spec, const std::string& raw) {
    try {
        size_t pos = 0;
        double v = std::stod(raw, &pos);
        if (pos != raw.size())
            failValue(file, line, spec, raw, "DOUBLE");
        return v;
    } catch (const std::runtime_error&) {
        throw;
    } catch (...) {
        failValue(file, line, spec, raw, "DOUBLE");
    }
}

DateTimeValue parseTemporal(const std::string& file, int line, const PropertySpec& spec, const std::string& raw,
                            DateTimeKind kind, const std::string& date_format) {
    // 纯数字按 epoch 解释（单位由 date_format 决定），否则按 ISO-8601 文本解析
    std::string t = trim(raw);
    bool numeric = !t.empty() && (std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-' || t[0] == '+');
    if (numeric) {
        for (char c : t) {
            if (!std::isdigit(static_cast<unsigned char>(c)) && c != '-' && c != '+') {
                numeric = false;
                break;
            }
        }
    }
    if (numeric && date_format != "iso") {
        int64_t epoch = parseI64(file, line, spec, t);
        int64_t seconds = epoch;
        int64_t nanos = 0;
        if (date_format == "epoch_ms") {
            seconds = epoch / 1000;
            nanos = (epoch % 1000) * 1000000;
            if (nanos < 0) {
                nanos += 1000000000;
                seconds -= 1;
            }
        } else if (date_format == "epoch_us") {
            seconds = epoch / 1000000;
            nanos = (epoch % 1000000) * 1000;
        } else if (date_format == "epoch_ns") {
            seconds = epoch / 1000000000;
            nanos = epoch % 1000000000;
        }
        auto dt = datetimeFromEpoch(seconds, nanos);
        dt.kind = kind;
        return dt;
    }
    return parseDatetimeStr(t, kind);
}

thrift_service::PropertyValueThrift toThriftValue(const std::string& file, int line, const PropertySpec& spec,
                                                  const std::string& value, const std::string& date_format) {
    thrift_service::PropertyValueThrift tv;
    if (value.empty())
        return tv; // 空值 = 不写入该属性

    auto set_dt = [&](const DateTimeValue& dt) {
        thrift_service::DateTimeValueThrift t;
        t.kind() = dt.kind == DateTimeKind::DATE
                       ? thrift_service::DateTimeKind::DATE
                       : (dt.kind == DateTimeKind::DATETIME ? thrift_service::DateTimeKind::DATETIME_WITH_TZ
                                                            : thrift_service::DateTimeKind::LOCAL_DATETIME);
        t.year() = dt.year;
        t.month() = dt.month;
        t.day() = dt.day;
        t.hour() = dt.hour;
        t.minute() = dt.minute;
        t.second() = dt.second;
        t.nanos() = dt.nanos;
        t.tz_offset_min() = dt.tz_offset_sec / 60;
        t.tz_name() = tzNameOrEmpty(dt.tz_name);
        tv.set_datetime_val(std::move(t));
    };

    switch (spec.type) {
    case CsvColumnType::BOOL:
        if (value != "true" && value != "false")
            failValue(file, line, spec, value, "BOOL");
        tv.set_bool_val(value == "true");
        break;
    case CsvColumnType::INT64:
        tv.set_int_val(parseI64(file, line, spec, value));
        break;
    case CsvColumnType::DOUBLE:
        tv.set_double_val(parseF64(file, line, spec, value));
        break;
    case CsvColumnType::STRING:
        tv.set_string_val(value);
        break;
    case CsvColumnType::BOOL_ARRAY:
    case CsvColumnType::INT64_ARRAY: {
        std::vector<int64_t> arr;
        for (const auto& s : splitArray(value))
            arr.push_back(parseI64(file, line, spec, s));
        tv.set_int_array(std::move(arr));
        break;
    }
    case CsvColumnType::DOUBLE_ARRAY: {
        std::vector<double> arr;
        for (const auto& s : splitArray(value))
            arr.push_back(parseF64(file, line, spec, s));
        tv.set_double_array(std::move(arr));
        break;
    }
    case CsvColumnType::STRING_ARRAY:
        tv.set_string_array(splitArray(value));
        break;
    case CsvColumnType::DATE:
        set_dt(parseTemporal(file, line, spec, value, DateTimeKind::DATE, date_format));
        break;
    case CsvColumnType::DATETIME:
        set_dt(parseTemporal(file, line, spec, value, DateTimeKind::LOCAL_DATETIME, date_format));
        break;
    case CsvColumnType::DATETIME_WITH_TZ:
        set_dt(parseTemporal(file, line, spec, value, DateTimeKind::DATETIME, date_format));
        break;
    case CsvColumnType::TIME: {
        auto tv2 = parseTimeStr(value, TimeKind::LOCAL_TIME);
        thrift_service::TimeValueThrift t;
        t.kind() = thrift_service::TimeKind::LOCAL_TIME;
        t.hour() = tv2.hour;
        t.minute() = tv2.minute;
        t.second() = tv2.second;
        t.nanos() = tv2.nanos;
        tv.set_time_val(std::move(t));
        break;
    }
    case CsvColumnType::TIME_WITH_TZ: {
        auto tv2 = parseTimeStr(value, TimeKind::TIME);
        thrift_service::TimeValueThrift t;
        t.kind() = thrift_service::TimeKind::TIME_WITH_TZ;
        t.hour() = tv2.hour;
        t.minute() = tv2.minute;
        t.second() = tv2.second;
        t.nanos() = tv2.nanos;
        t.tz_offset_min() = tv2.tz_offset_sec / 60;
        t.tz_name() = tzNameOrEmpty(tv2.tz_name);
        tv.set_time_val(std::move(t));
        break;
    }
    case CsvColumnType::DURATION: {
        auto dv = parseDurationFromString(value);
        thrift_service::DurationValueThrift d;
        d.months() = dv.months;
        d.days() = dv.days;
        d.seconds() = dv.seconds;
        d.nanos() = dv.nanos;
        tv.set_duration_val(std::move(d));
        break;
    }
    case CsvColumnType::DATE_ARRAY:
    case CsvColumnType::DATETIME_ARRAY: {
        std::vector<thrift_service::DateTimeValueThrift> arr;
        for (const auto& s : splitArray(value)) {
            PropertySpec one = spec;
            thrift_service::PropertyValueThrift single;
            DateTimeKind kind =
                spec.type == CsvColumnType::DATE_ARRAY ? DateTimeKind::DATE : DateTimeKind::LOCAL_DATETIME;
            auto dt = parseTemporal(file, line, one, s, kind, date_format);
            thrift_service::DateTimeValueThrift t;
            t.kind() = kind == DateTimeKind::DATE ? thrift_service::DateTimeKind::DATE
                                                  : thrift_service::DateTimeKind::LOCAL_DATETIME;
            t.year() = dt.year;
            t.month() = dt.month;
            t.day() = dt.day;
            t.hour() = dt.hour;
            t.minute() = dt.minute;
            t.second() = dt.second;
            t.nanos() = dt.nanos;
            arr.push_back(std::move(t));
        }
        tv.set_datetime_array(std::move(arr));
        break;
    }
    case CsvColumnType::TIME_ARRAY: {
        std::vector<thrift_service::TimeValueThrift> arr;
        for (const auto& s : splitArray(value)) {
            auto tv2 = parseTimeStr(s, TimeKind::LOCAL_TIME);
            thrift_service::TimeValueThrift t;
            t.kind() = thrift_service::TimeKind::LOCAL_TIME;
            t.hour() = tv2.hour;
            t.minute() = tv2.minute;
            t.second() = tv2.second;
            t.nanos() = tv2.nanos;
            arr.push_back(std::move(t));
        }
        tv.set_time_array(std::move(arr));
        break;
    }
    case CsvColumnType::DURATION_ARRAY: {
        std::vector<thrift_service::DurationValueThrift> arr;
        for (const auto& s : splitArray(value)) {
            auto dv = parseDurationFromString(s);
            thrift_service::DurationValueThrift d;
            d.months() = dv.months;
            d.days() = dv.days;
            d.seconds() = dv.seconds;
            d.nanos() = dv.nanos;
            arr.push_back(std::move(d));
        }
        tv.set_duration_array(std::move(arr));
        break;
    }
    }
    return tv;
}

// ==================== schema 解析辅助 ====================

std::string reqString(const json& obj, const char* key, const std::string& where) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string())
        throw std::runtime_error(where + ": missing or non-string field '" + key + "'");
    return it->get<std::string>();
}

/// 解析一个「列声明」：
///   "TYPE"                     → 属性名 = 键，来源列 = 键
///   {"type": "TYPE"}           → 同上
///   {"header": "列名", ...}    → 来源列 = header，属性名 = 键
///   {"index": n, ...}          → 来源列 = 第 n 列
/// key_is_property = true（columns）时键是属性名；false（pk/src/dst）时键是列名。
PropertySpec parseColumnSpec(const std::string& key, const json& value, bool key_is_property,
                             const std::string& where) {
    PropertySpec spec;
    if (value.is_string()) {
        spec.type = parseTypeName(value.get<std::string>());
        spec.type_declared = true;
        if (key_is_property) {
            spec.name = key;
            spec.header = key;
        } else {
            spec.name = key;
            spec.header = key;
        }
        return spec;
    }
    if (!value.is_object())
        throw std::runtime_error(where + ": column '" + key + "' must be a type string or an object");

    const std::string header = value.contains("header") ? reqString(value, "header", where) : std::string{};
    const int index = value.contains("index") ? value["index"].get<int>() : -1;
    if (!header.empty() && index >= 0)
        throw std::runtime_error(where + ": column '" + key + "' specifies both header and index");
    const std::string name = value.contains("name") ? reqString(value, "name", where) : key;

    spec.name = name;
    spec.header = header;
    spec.index = index;
    if (value.contains("type")) {
        spec.type = parseTypeName(value["type"].get<std::string>());
        spec.type_declared = true;
    }
    return spec;
}

/// pk 元素：字符串（列名，属性名同）或 {列名: {name?, type?}} 或 {header/name/type}
PropertySpec parsePkElement(const json& element, const std::string& where, CsvColumnType* explicit_type,
                            bool* type_declared) {
    if (element.is_string()) {
        PropertySpec spec;
        spec.header = element.get<std::string>();
        spec.name = spec.header;
        if (type_declared != nullptr)
            *type_declared = false;
        return spec;
    }
    if (!element.is_object() || element.size() != 1)
        throw std::runtime_error(where + ": pk element must be a column name string or a single-key object");
    auto it = element.begin();
    const std::string key = it.key();
    const json& v = it.value();
    if (v.is_object()) {
        PropertySpec spec = parseColumnSpec(key, v, /*key_is_property=*/false, where);
        bool declared = v.contains("type");
        if (declared) {
            spec.type = parseTypeName(v["type"].get<std::string>());
            spec.type_declared = true;
        }
        if (explicit_type != nullptr)
            *explicit_type = spec.type;
        if (type_declared != nullptr)
            *type_declared = declared;
        return spec;
    }
    throw std::runtime_error(where + ": pk element '" + key + "' must map to an object");
}

std::string applyCase(const std::string& value, const std::string& mode) {
    if (mode == "none" || mode.empty())
        return value;
    std::string out = value;
    if (mode == "capitalize") {
        for (size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<char>(i == 0 ? std::toupper(static_cast<unsigned char>(out[i]))
                                              : std::tolower(static_cast<unsigned char>(out[i])));
        }
    } else if (mode == "lower") {
        for (auto& c : out)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    } else {
        throw std::runtime_error("unknown case mode: '" + mode + "' (expected none|capitalize|lower)");
    }
    return out;
}

int resolveColumn(const PropertySpec& spec, const std::vector<std::string>& header, const std::string& where,
                  bool required) {
    if (!spec.header.empty()) {
        // 收集**全部**匹配位置：官方 LDBC 的 KNOWS/REPLY_OF/IS_PART_OF/IS_SUBCLASS_OF 表头里两列同名
        // （如 `Person.id|Person.id|creationDate`），"取第一个匹配"会把两端点解析成同一列，
        // 把 16 万条边静默写成自环。列名重复时必须由 schema 显式给出 {"index": N}，这里拒绝猜。
        std::vector<size_t> matches;
        for (size_t i = 0; i < header.size(); ++i) {
            if (header[i] == spec.header)
                matches.push_back(i);
        }
        if (matches.size() == 1)
            return static_cast<int>(matches[0]);
        std::string available;
        for (const auto& h : header)
            available += (available.empty() ? "" : ", ") + h;
        if (matches.empty())
            throw std::runtime_error(where + ": column '" + spec.header + "' not found in header [" + available + "]");
        std::string positions;
        for (size_t i : matches)
            positions += (positions.empty() ? "" : ", ") + std::to_string(i);
        throw std::runtime_error(where + ": column '" + spec.header + "' appears " + std::to_string(matches.size()) +
                                 " times in header [" + available + "] (positions " + positions +
                                 ") -- ambiguous; use {\"index\": N} to pick one");
    }
    if (spec.index >= 0) {
        if (spec.index >= static_cast<int>(header.size()))
            throw std::runtime_error(where + ": column index " + std::to_string(spec.index) +
                                     " out of range (header has " + std::to_string(header.size()) + " columns)");
        return spec.index;
    }
    if (required)
        throw std::runtime_error(where + ": column '" + spec.name + "' needs header or index");
    return -1;
}

/// 边端点的列引用：**只有两种写法**——列名字符串，或 {"index": N}（0 基列号）。
/// 列名重复时（官方 LDBC 的 `Person.id|Person.id|...`）必须用 index：列名解析会因歧义报错。
/// 端点不支持对象里的 name/type —— 端点值的类型取目标标签的主键声明。
PropertySpec parseEndpointRef(const json& v, const std::string& where) {
    PropertySpec spec;
    if (v.is_string()) {
        spec.header = v.get<std::string>();
        spec.name = spec.header;
        return spec;
    }
    if (v.is_object() && v.size() == 1 && v.contains("index")) {
        const auto& idx = v["index"];
        if (!idx.is_number_integer() || idx.get<int>() < 0)
            throw std::runtime_error(where + ": endpoint index must be a non-negative integer");
        spec.index = idx.get<int>();
        spec.name = "#" + std::to_string(spec.index);
        return spec;
    }
    throw std::runtime_error(where + ": endpoint must be a column name string or {\"index\": N}, got " + v.dump());
}

} // namespace

// ==================== 行级标签解析 ====================

namespace {

/// 定位一个标签来源列。
/// - 给了 index：**以 index 为准**（header 只用于报错可读性）——同名表头必须靠它；
/// - 只给 header：按名找；表头重名则报错并提示改用 index。
int resolveLabelColumn(const LabelSource& src, const std::vector<std::string>& header, const std::string& where) {
    if (src.index >= 0) {
        if (src.index >= static_cast<int>(header.size())) {
            throw std::runtime_error(where + ": label index " + std::to_string(src.index) +
                                     " out of range (header has " + std::to_string(header.size()) + " columns)");
        }
        return src.index;
    }
    if (src.header.empty())
        return -1; // derived 来源，不占列
    int found = -1, hits = 0;
    for (size_t i = 0; i < header.size(); ++i) {
        if (header[i] == src.header) {
            if (found < 0)
                found = static_cast<int>(i);
            ++hits;
        }
    }
    if (hits == 0) {
        std::string available;
        for (const auto& h : header)
            available += (available.empty() ? "" : ", ") + h;
        throw std::runtime_error(where + ": label column '" + src.header + "' not found in header [" + available + "]");
    }
    if (hits > 1) {
        throw std::runtime_error(where + ": label column '" + src.header + "' appears " + std::to_string(hits) +
                                 " times in the header; specify \"index\" instead of \"header\"");
    }
    return found;
}

/// 求一份 LabelSpec 对某个文件的**有效列**：derived 项返回 -1（不读列）。
std::vector<int> resolveLabelColumns(const LabelSpec& spec, const std::vector<std::string>& header,
                                     const std::string& where) {
    std::vector<int> cols;
    cols.reserve(spec.size());
    for (const auto& src : spec)
        cols.push_back(resolveLabelColumn(src, header, where));
    return cols;
}

/// 由一行求出行级标签：所有来源的**并集去重**（保持首次出现顺序）。
/// 空值与等于主标签的值被丢弃（主标签永不被抢占）。
std::vector<std::string> labelsForRow(const FileSpec& fs, const std::vector<int>& cols,
                                      const std::vector<std::string>& fields) {
    std::vector<std::string> out;
    auto push = [&](const std::string& v) {
        if (v.empty() || v == fs.element)
            return;
        if (std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    };
    for (size_t i = 0; i < fs.row_labels.size(); ++i) {
        const auto& src = fs.row_labels[i];
        if (!src.derived.empty()) {
            for (const auto& d : src.derived)
                push(d);
            continue;
        }
        const int col = cols[i];
        if (col < 0 || col >= static_cast<int>(fields.size()))
            continue;
        push(applyCase(trim(fields[static_cast<size_t>(col)]), src.case_mode));
    }
    return out;
}

} // namespace

// ==================== schema 装载 ====================

namespace {

struct PropertyRangeAccumulator {
    bool seen = false;
    double lo = 0.0;
    double hi = 0.0;

    void add(double v) {
        if (!seen) {
            seen = true;
            lo = hi = v;
            return;
        }
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
};

} // namespace

std::vector<PropertyStatsEntry> scanPropertyStats(const SchemaConfig& config, ProgressReporter* progress) {
    std::map<std::pair<std::string, std::string>, PropertyRangeAccumulator> vertex_ranges;
    std::map<std::pair<std::string, std::string>, PropertyRangeAccumulator> edge_ranges;
    if (progress != nullptr)
        progress->info("[loader] scanning numeric property bounds for schema relations...");
    else
        spdlog::info("[loader] scanning numeric property bounds for schema relations...");

    auto scan = [&](const FileSpec& fs, bool is_edge) {
        std::vector<PropertySpec> props;
        for (const auto& spec : fs.columns) {
            if (spec.type == CsvColumnType::INT64 || spec.type == CsvColumnType::DOUBLE)
                props.push_back(spec);
        }
        if (props.empty())
            return;
        const auto dialect = resolveDialect(config, fs);
        const auto header = readCsvHeader(fs.path, dialect);
        std::vector<int> columns;
        columns.reserve(props.size());
        for (auto& spec : props) {
            spec.column = resolveColumn(spec, header, fs.declared_file + " (property stats)", /*required=*/false);
            columns.push_back(spec.column);
        }
        std::vector<std::string> labels;
        if (is_edge) {
            labels.push_back(fs.element);
        } else {
            labels.push_back(fs.element);
            for (const auto& source : fs.row_labels) {
                for (const auto& derived : source.derived) {
                    if (derived != fs.element && std::find(labels.begin(), labels.end(), derived) == labels.end())
                        labels.push_back(derived);
                }
            }
        }
        std::vector<PropertyRangeAccumulator> accum(props.size());
        streamCsvFile(
            fs.path, dialect, [](std::vector<std::string>&&) {},
            [&](std::vector<std::string>&& fields, int line) {
                for (size_t i = 0; i < props.size(); ++i) {
                    const int col = columns[i];
                    if (col < 0 || col >= static_cast<int>(fields.size()))
                        continue;
                    const std::string& raw = fields[static_cast<size_t>(col)];
                    if (raw.empty())
                        continue;
                    const double value = props[i].type == CsvColumnType::INT64
                                             ? static_cast<double>(parseI64(fs.declared_file, line, props[i], raw))
                                             : parseF64(fs.declared_file, line, props[i], raw);
                    accum[i].add(value);
                }
            });
        for (size_t i = 0; i < props.size(); ++i) {
            if (!accum[i].seen)
                continue;
            for (const auto& label : labels) {
                auto& target = is_edge ? edge_ranges[{label, props[i].name}] : vertex_ranges[{label, props[i].name}];
                target.add(accum[i].lo);
                target.add(accum[i].hi);
            }
        }
    };
    for (const auto& fs : config.vertex_files)
        scan(fs, false);
    for (const auto& fs : config.edge_files)
        scan(fs, true);

    std::vector<PropertyStatsEntry> out;
    out.reserve(vertex_ranges.size() + edge_ranges.size());
    for (const auto& [key, range] : vertex_ranges)
        out.push_back(PropertyStatsEntry{key.first, key.second, false, range.lo, range.hi});
    for (const auto& [key, range] : edge_ranges)
        out.push_back(PropertyStatsEntry{key.first, key.second, true, range.lo, range.hi});
    return out;
}

void writeSchemaRelationsFile(const SchemaConfig& config, const std::filesystem::path& out_dir,
                              const std::vector<PropertyStatsEntry>& property_stats) {
    nlohmann::json out;
    out["version"] = 1;
    if (!property_stats.empty()) {
        out["property_stats"] = nlohmann::json::array();
        out["edge_property_stats"] = nlohmann::json::array();
        for (const auto& entry : property_stats) {
            auto& target = entry.edge ? out["edge_property_stats"] : out["property_stats"];
            target.push_back({{"label", entry.label},
                              {"property", entry.property},
                              {"min", entry.min_value},
                              {"max", entry.max_value}});
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    if (ec) {
        throw std::runtime_error("cannot create relations directory '" + out_dir.string() + "': " + ec.message());
    }
    const auto path = out_dir / (config.graph + ".json");
    std::ofstream out_file(path);
    if (!out_file) {
        throw std::runtime_error("cannot write schema relations file '" + path.string() + "'");
    }
    out_file << out.dump(1) << '\n';
    spdlog::info("[loader] wrote property bounds for graph '{}' to {} ({} stats)", config.graph, path.string(),
                 property_stats.size());
}

SchemaConfig loadSchemaConfig(const std::filesystem::path& schema_path, const std::filesystem::path& data_dir,
                              bool strict_types) {
    SchemaConfig cfg;
    cfg.schema_path = schema_path;
    cfg.data_dir = data_dir;

    std::ifstream ifs(schema_path);
    if (!ifs)
        throw std::runtime_error("cannot open schema file: " + schema_path.string());
    json doc;
    try {
        doc = json::parse(ifs);
    } catch (const json::exception& e) {
        throw std::runtime_error("schema file is not valid JSON (" + schema_path.string() + "): " + e.what());
    }
    if (!doc.is_object())
        throw std::runtime_error("schema root must be an object: " + schema_path.string());
    if (doc.contains("ignore")) {
        if (!doc["ignore"].is_array())
            throw std::runtime_error("schema: 'ignore' must be an array of file paths");
        for (const auto& item : doc["ignore"]) {
            if (!item.is_string())
                throw std::runtime_error("schema: 'ignore' entries must be strings");
            cfg.ignored_files.push_back(item.get<std::string>());
        }
    }
    if (doc.contains("delimiter")) {
        if (!doc["delimiter"].is_string())
            throw std::runtime_error("schema: 'delimiter' must be a string");
        auto d = resolveDelimiter(doc["delimiter"].get<std::string>());
        if (!d.has_value())
            throw std::runtime_error("schema: 'delimiter' value is not usable as a field separator: " +
                                     doc["delimiter"].get<std::string>());
        cfg.delimiter = *d;
    }
    if (doc.contains("undeclared_files")) {
        const auto& v = doc["undeclared_files"];
        if (v.is_boolean()) {
            cfg.undeclared_files = v.get<bool>() ? "ignore" : "error";
        } else if (v.is_string()) {
            const std::string mode = v.get<std::string>();
            if (mode != "error" && mode != "ignore")
                throw std::runtime_error("schema: 'undeclared_files' must be \"error\" or \"ignore\"");
            cfg.undeclared_files = mode;
        } else {
            throw std::runtime_error("schema: 'undeclared_files' must be a string (\"error\" | \"ignore\")");
        }
    }
    if (doc.contains("date_format")) {
        cfg.date_format = reqString(doc, "date_format", "schema");
        static const std::set<std::string> kFormats = {"epoch_ms", "epoch_s", "epoch_us", "epoch_ns", "iso"};
        if (!kFormats.count(cfg.date_format))
            throw std::runtime_error("schema: unknown date_format '" + cfg.date_format + "'");
    }

    if (doc.contains("graph"))
        throw std::runtime_error("schema: 'graph' must not be set in the schema file; pass --graph <name> instead "
                                 "(the target graph is a runtime destination, not a data declaration)");

    // 装载前 / 装载后要执行的语句：数组，元素是字符串或 {"statement": ..., "on_error": "fail"|"ignore"}。
    auto parse_statements = [&](const char* key, std::vector<LoadStatement>& out) {
        if (!doc.contains(key))
            return;
        if (!doc[key].is_array())
            throw std::runtime_error(std::string("schema: '") + key + "' must be an array of Cypher statements");
        size_t index = 0;
        for (const auto& item : doc[key]) {
            const std::string where = std::string(key) + "[" + std::to_string(index++) + "]";
            LoadStatement stmt;
            if (item.is_string()) {
                stmt.cypher = item.get<std::string>();
            } else if (item.is_object()) {
                static const std::set<std::string> kKeys = {"statement", "on_error"};
                for (auto it = item.begin(); it != item.end(); ++it) {
                    if (!kKeys.count(it.key()))
                        throw std::runtime_error("schema: " + where + ": unknown field '" + it.key() +
                                                 "' (only 'statement' and 'on_error' are accepted)");
                }
                stmt.cypher = reqString(item, "statement", "schema: " + where);
                if (item.contains("on_error")) {
                    const std::string mode = reqString(item, "on_error", "schema: " + where);
                    if (mode == "ignore")
                        stmt.ignore_error = true;
                    else if (mode != "fail")
                        throw std::runtime_error("schema: " + where + ".on_error must be \"fail\" or \"ignore\"");
                }
            } else {
                throw std::runtime_error("schema: " + where + " must be a string or an object {statement, on_error}");
            }
            if (stmt.cypher.empty())
                throw std::runtime_error("schema: " + where + ": statement must not be empty");
            out.push_back(std::move(stmt));
        }
    };
    parse_statements("before_load", cfg.before_load);
    parse_statements("after_load", cfg.after_load);

    // 读文件（用于非 strict 推断 / strict 校验 / 方言相关的表头解析）统一用「全局默认方言」；
    // 文件级覆盖在 FileSpec 解析完成后由 resolveDialect 生效。
    CsvDialect dialect;
    dialect.delimiter = cfg.delimiter;

    auto resolve_file = [&](const std::string& rel) {
        std::filesystem::path p(rel);
        return p.is_absolute() ? p : data_dir / p;
    };

    // 先解析 nodes（顶点），再解析 relationships（边；端点标签要校验）
    if (!doc.contains("nodes") || !doc["nodes"].is_object())
        throw std::runtime_error("schema: missing object field 'nodes' (map of node label -> files)");
    if (!doc.contains("relationships") || !doc["relationships"].is_object())
        throw std::runtime_error("schema: missing object field 'relationships' (map of edge type -> files)");

    for (auto label_it = doc["nodes"].begin(); label_it != doc["nodes"].end(); ++label_it) {
        const std::string label = label_it.key();
        if (!label_it.value().is_array() || label_it.value().empty())
            throw std::runtime_error("schema: nodes." + label + " must be a non-empty array of files");
        for (const auto& entry : label_it.value()) {
            const std::string where = "nodes." + label + "[" + entry.dump().substr(0, 60) + "]";
            if (!entry.is_object())
                throw std::runtime_error("schema: " + where + " must be an object");
            FileSpec fs;
            fs.element = label;
            fs.declared_file = reqString(entry, "file", where);
            fs.path = resolve_file(fs.declared_file);
            if (entry.contains("delimiter")) {
                if (!entry["delimiter"].is_string())
                    throw std::runtime_error("schema: " + where + ".delimiter must be a string");
                auto d = resolveDelimiter(entry["delimiter"].get<std::string>());
                if (!d.has_value())
                    throw std::runtime_error("schema: " + where + ".delimiter is not usable as a field separator: " +
                                             entry["delimiter"].get<std::string>());
                fs.delimiter = *d;
            }
            if (entry.contains("date_format")) {
                if (!entry["date_format"].is_string())
                    throw std::runtime_error("schema: " + where + ".date_format must be a string");
                fs.date_format = entry["date_format"].get<std::string>();
            }
            if (!std::filesystem::exists(fs.path))
                throw std::runtime_error("schema: " + where + ": data file not found: " + fs.path.string());

            if (entry.contains("columns")) {
                const auto& cols = entry["columns"];
                if (!cols.is_object())
                    throw std::runtime_error("schema: " + where + ".columns must be an object (property name -> spec)");
                for (auto c = cols.begin(); c != cols.end(); ++c)
                    fs.columns.push_back(parseColumnSpec(c.key(), c.value(), /*key_is_property=*/true, where));
            }

            if (entry.contains("pk")) {
                const auto& pk = entry["pk"];
                std::vector<json> elems;
                if (pk.is_string() || pk.is_object())
                    elems.push_back(pk);
                else if (pk.is_array())
                    elems = pk.get<std::vector<json>>();
                else
                    throw std::runtime_error("schema: " + where + ".pk must be a string, object, or array");
                if (elems.empty())
                    throw std::runtime_error("schema: " + where + ".pk must not be empty");
                for (const auto& e : elems) {
                    CsvColumnType t = CsvColumnType::INT64;
                    bool declared = false;
                    PropertySpec spec = parsePkElement(e, where + ".pk", &t, &declared);
                    spec.type_declared = declared;
                    if (declared)
                        spec.type = t;
                    fs.pk.push_back(spec);
                }
                fs.has_pk = true;
            }

            if (entry.contains("label")) {
                const auto& lj = entry["label"];
                const std::string lwhere = where + ".label";
                // 只接受数组：单个对象是旧写法，靠"derived 赢、header 被静默忽略"消歧，
                // 正是要消掉的静默行为。这里直接给出改法，而不是丢一句类型错误。
                if (lj.is_object()) {
                    throw std::runtime_error("schema: " + lwhere +
                                             " must be an array of label sources.\n  Got an object: " + lj.dump() +
                                             "\n  Write it as:   \"label\": [" + lj.dump() +
                                             "]\n  Mixing is allowed: \"label\": [{ \"derived\": [\"Message\"] }, "
                                             "{ \"header\": \"type\" }]");
                }
                if (!lj.is_array())
                    throw std::runtime_error("schema: " + lwhere + " must be an array of label sources");
                if (lj.empty())
                    throw std::runtime_error("schema: " + lwhere + " must not be empty (omit 'label' to produce none)");
                size_t si = 0;
                for (const auto& item : lj) {
                    const std::string ewhere = lwhere + "[" + std::to_string(si++) + "]";
                    if (!item.is_object())
                        throw std::runtime_error("schema: " + ewhere +
                                                 " must be an object ({derived:[...]} or {header:...} or {index:...})");
                    const bool has_derived = item.contains("derived");
                    const bool has_header = item.contains("header");
                    const bool has_index = item.contains("index");
                    if (has_derived && (has_header || has_index)) {
                        throw std::runtime_error("schema: " + ewhere +
                                                 ": 'derived' and 'header'/'index' are mutually exclusive "
                                                 "(unlike the old object form, this is no longer silently resolved)");
                    }
                    if (!has_derived && !has_header && !has_index)
                        throw std::runtime_error("schema: " + ewhere + " needs one of: derived, header, index");
                    LabelSource src;
                    if (has_derived) {
                        src.derived = item["derived"].get<std::vector<std::string>>();
                        if (src.derived.empty())
                            throw std::runtime_error("schema: " + ewhere + ".derived must not be empty");
                    } else {
                        if (has_header)
                            src.header = reqString(item, "header", ewhere);
                        if (has_index) {
                            src.index = item["index"].get<int>();
                            if (src.index < 0)
                                throw std::runtime_error("schema: " + ewhere + ".index must be >= 0");
                        }
                    }
                    if (item.contains("case")) {
                        src.case_mode = reqString(item, "case", ewhere);
                        static const std::set<std::string> kCases = {"none", "capitalize", "lower"};
                        if (!kCases.count(src.case_mode))
                            throw std::runtime_error("schema: " + ewhere + ": unknown case '" + src.case_mode +
                                                     "' (none | capitalize | lower)");
                    }
                    fs.row_labels.push_back(std::move(src));
                }
            }
            cfg.vertex_files.push_back(std::move(fs));
        }
    }

    for (auto rel_it = doc["relationships"].begin(); rel_it != doc["relationships"].end(); ++rel_it) {
        const std::string etype = rel_it.key();
        if (!rel_it.value().is_array() || rel_it.value().empty())
            throw std::runtime_error("schema: relationships." + etype + " must be a non-empty array of files");
        for (const auto& entry : rel_it.value()) {
            const std::string where = "relationships." + etype;
            if (!entry.is_object())
                throw std::runtime_error("schema: " + where + " entry must be an object");
            FileSpec fs;
            fs.element = etype;
            fs.declared_file = reqString(entry, "file", where);
            fs.path = resolve_file(fs.declared_file);
            if (!std::filesystem::exists(fs.path))
                throw std::runtime_error("schema: " + where + ": data file not found: " + fs.path.string());

            // src/dst：字符串（列名，属性名同）或 {列名: {...}} / {header: ...}
            auto parse_endpoint = [&](const char* key) {
                if (!entry.contains(key))
                    throw std::runtime_error("schema: " + where + " (" + fs.declared_file + "): missing '" + key + "'");
                // 端点只有两种写法：列名或 {"index": N}；标签用顶层 src_label/dst_label。
                PropertySpec spec = parseEndpointRef(entry[key], "schema: " + where + "." + key);
                return std::make_pair(spec, std::string{});
            };

            auto parse_endpoint_list = [&](const char* key) {
                std::vector<PropertySpec> specs;
                std::string ep_label;
                if (entry.contains(key) && entry[key].is_array()) {
                    for (const auto& e : entry[key])
                        specs.push_back(parseEndpointRef(e, "schema: " + where + "." + key + "[]"));
                    return std::make_pair(specs, ep_label);
                }
                auto [spec, lbl] = parse_endpoint(key);
                specs.push_back(std::move(spec));
                return std::make_pair(specs, lbl);
            };
            auto [src_specs, src_ep_label] = parse_endpoint_list("src");
            auto [dst_specs, dst_ep_label] = parse_endpoint_list("dst");
            fs.src = std::move(src_specs);
            fs.dst = std::move(dst_specs);

            // 端点标签：顶层 src_label/dst_label 优先，等价写法在端点对象里
            auto label_from_field = [&](const char* label_key, const std::string& inline_label) {
                std::string top;
                if (entry.contains(label_key))
                    top = reqString(entry, label_key, where);
                if (!top.empty() && !inline_label.empty() && top != inline_label)
                    throw std::runtime_error("schema: " + where + ": '" + std::string(label_key) +
                                             "' and inline label disagree");
                return top.empty() ? inline_label : top;
            };
            fs.src_label = label_from_field("src_label", src_ep_label);
            fs.dst_label = label_from_field("dst_label", dst_ep_label);
            if (fs.src_label.empty() || fs.dst_label.empty())
                throw std::runtime_error("schema: " + where + " (" + fs.declared_file +
                                         "): src_label/dst_label are required (endpoint labels are not inferred)");

            if (entry.contains("columns")) {
                const auto& cols = entry["columns"];
                if (!cols.is_object())
                    throw std::runtime_error("schema: " + where + ".columns must be an object");
                for (auto c = cols.begin(); c != cols.end(); ++c)
                    fs.columns.push_back(parseColumnSpec(c.key(), c.value(), /*key_is_property=*/true, where));
            }
            cfg.edge_files.push_back(std::move(fs));
        }
    }

    // ---- 非 strict：对未在 columns 声明的列按流式列值推断补上类型 ----
    if (!strict_types) {
        auto infer_missing = [&](std::vector<FileSpec>& files, bool is_edge) {
            for (auto& fs : files) {
                // 只看表头与逐行类型状态，不在内存中保留 rows。
                struct MissingColumn {
                    std::string name;
                    size_t index;
                    bool all_int;
                };
                std::vector<MissingColumn> missing;
                streamCsvFile(
                    fs.path, resolveDialect(cfg, fs),
                    [&](std::vector<std::string>&& header) {
                        std::set<std::string> declared;
                        for (const auto& c : fs.columns)
                            declared.insert(c.header.empty() ? c.name : c.header);
                        for (const auto& rl : fs.row_labels) {
                            if (!rl.header.empty())
                                declared.insert(rl.header);
                        }
                        bool has_dup_header = false;
                        {
                            std::set<std::string> seen;
                            for (const auto& h : header)
                                if (!seen.insert(h).second)
                                    has_dup_header = true;
                        }
                        for (size_t i = 0; i < header.size(); ++i) {
                            const std::string& h = header[i];
                            if (declared.count(h))
                                continue;
                            if (is_edge) {
                                bool is_endpoint = false;
                                for (const auto& c : fs.src)
                                    if ((c.header.empty() ? c.name : c.header) == h)
                                        is_endpoint = true;
                                for (const auto& c : fs.dst)
                                    if ((c.header.empty() ? c.name : c.header) == h)
                                        is_endpoint = true;
                                if (is_endpoint)
                                    continue;
                            }
                            if (has_dup_header) {
                                spdlog::warn(
                                    "[loader] {}: duplicate header '{}' left undeclared; skipped in non-strict "
                                    "inference (declare it with header/index)",
                                    fs.declared_file, h);
                                continue;
                            }
                            missing.push_back(MissingColumn{h, i, true});
                        }
                    },
                    [&](std::vector<std::string>&& row, int) {
                        for (auto& col : missing) {
                            if (!col.all_int)
                                continue;
                            if (col.index >= row.size() || row[col.index].empty())
                                continue;
                            size_t pos = 0;
                            try {
                                std::stoll(row[col.index], &pos);
                            } catch (...) {
                                col.all_int = false;
                                continue;
                            }
                            if (pos != row[col.index].size())
                                col.all_int = false;
                        }
                    });
                for (const auto& col : missing) {
                    PropertySpec spec;
                    spec.name = col.name;
                    spec.header = col.name;
                    spec.type = col.all_int ? CsvColumnType::INT64 : CsvColumnType::STRING;
                    spec.type_declared = false;
                    spdlog::info("[loader] {}: column '{}' not declared; inferred {}", fs.declared_file, col.name,
                                 col.all_int ? "INT64" : "STRING");
                    fs.columns.push_back(std::move(spec));
                }
            }
        };
        infer_missing(cfg.vertex_files, /*is_edge=*/false);
        infer_missing(cfg.edge_files, /*is_edge=*/true);
    }

    // 合并每个标签的属性（按属性名去重，保留首次出现顺序），并校验 pk 引用
    for (const auto& fs : cfg.vertex_files) {
        auto& merged = cfg.merged_properties[fs.element];
        for (const auto& c : fs.columns) {
            auto it =
                std::find_if(merged.begin(), merged.end(), [&](const PropertySpec& p) { return p.name == c.name; });
            if (it == merged.end()) {
                merged.push_back(c);
            } else if (it->type != c.type) {
                throw std::runtime_error("schema: property '" + c.name + "' on label '" + fs.element +
                                         "' declared with conflicting types");
            }
        }
        for (const auto& pk_spec : fs.pk) {
            auto it = std::find_if(merged.begin(), merged.end(),
                                   [&](const PropertySpec& p) { return p.name == pk_spec.name; });
            if (it == merged.end())
                throw std::runtime_error("schema: label '" + fs.element + "' (" + fs.declared_file +
                                         "): primary key '" + pk_spec.name + "' is not declared in columns");
        }
    }

    // ---- 行级标签来源的列先解析一次 ----
    // 必须在"未声明列"检查之前：同名表头（neo4j 的 `:LABEL|:LABEL` 惯例）只能靠 index
    // 区分，若等到装载时才报，用户先看到的是误导性的"列未声明"。
    for (const auto& fs : cfg.vertex_files) {
        if (fs.row_labels.empty())
            continue;
        const auto header = readCsvHeader(fs.path, resolveDialect(cfg, fs));
        (void)resolveLabelColumns(fs.row_labels, header, fs.declared_file + " (label)");
    }

    // ---- strict：未声明的列必须报错（指出文件与列名），而不是静默丢弃 ----
    if (strict_types) {
        // 按「表头第 i 列是否被任何声明消费」逐个匹配，而不是用 set<string>。
        // 后者无法表达同名表头出现两次（neo4j 惯例的 `:LABEL|:LABEL`），会把两列
        // 当成一列从而误报"未声明"。
        auto check_declared = [&](const FileSpec& fs, bool is_edge) {
            const auto header = readCsvHeader(fs.path, resolveDialect(cfg, fs));
            const size_t ncols = header.size();
            std::vector<bool> claimed(ncols, false);

            // 按名字认领（返回是否认领成功）
            auto claim_by_name = [&](const std::string& name) {
                for (size_t i = 0; i < ncols; ++i) {
                    if (!claimed[i] && header[i] == name) {
                        claimed[i] = true;
                        return true;
                    }
                }
                return false;
            };
            // 只做「认领」，不做存在性判断：同一个来源可能被多次引用（如 pk 列已在
            // columns 里认领过），而"列到底存不存在"由装载时的 resolveColumn 报错——
            // 那里能给出更准确的上下文，这里只负责不漏判「未声明的列」。
            auto claim_spec = [&](const PropertySpec& c) {
                if (c.index >= 0) {
                    if (c.index >= static_cast<int>(ncols)) {
                        throw std::runtime_error("schema: " + fs.declared_file + ": column index " +
                                                 std::to_string(c.index) + " out of range (header has " +
                                                 std::to_string(ncols) + " columns)");
                    }
                    claimed[static_cast<size_t>(c.index)] = true;
                    return;
                }
                claim_by_name(c.header.empty() ? c.name : c.header);
            };

            for (const auto& c : fs.columns)
                claim_spec(c);
            for (const auto& rl : fs.row_labels) {
                if (rl.index >= 0) {
                    if (rl.index >= static_cast<int>(ncols))
                        throw std::runtime_error("schema: " + fs.declared_file + ": label index " +
                                                 std::to_string(rl.index) + " out of range (header has " +
                                                 std::to_string(ncols) + " columns)");
                    claimed[static_cast<size_t>(rl.index)] = true;
                } else if (!rl.header.empty()) {
                    // 标签来源的列可以是"列声明已用掉的那一列"（同一列既作属性又作标签），
                    // 也可以是独立的一列；两种都算已声明。
                    bool already = false;
                    for (size_t i = 0; i < ncols; ++i) {
                        if (header[i] == rl.header && claimed[i]) {
                            already = true;
                            break;
                        }
                    }
                    if (!already)
                        claim_by_name(rl.header);
                }
            }
            for (const auto& c : fs.pk)
                claim_spec(c);
            if (is_edge) {
                for (const auto& c : fs.src)
                    claim_spec(c);
                for (const auto& c : fs.dst)
                    claim_spec(c);
            }

            std::vector<std::string> missing;
            for (size_t i = 0; i < ncols; ++i) {
                if (!claimed[i])
                    missing.push_back(header[i]);
            }
            if (!missing.empty()) {
                std::string list;
                for (const auto& m : missing)
                    list += (list.empty() ? "" : ", ") + m;
                throw std::runtime_error("schema: " + fs.declared_file + ": column(s) not declared: [" + list +
                                         "]. Declare them in columns (property name -> header), or pass "
                                         "--no-schema-strict to infer their types");
            }
        };
        for (const auto& fs : cfg.vertex_files)
            check_declared(fs, /*is_edge=*/false);
        for (const auto& fs : cfg.edge_files)
            check_declared(fs, /*is_edge=*/true);
    }

    // 标签集合与主键声明（供边端点校验）
    std::unordered_map<std::string, bool> label_has_pk;
    for (const auto& fs : cfg.vertex_files) {
        if (fs.has_pk)
            label_has_pk[fs.element] = true;
        else
            label_has_pk.emplace(fs.element, false);
    }
    for (const auto& fs : cfg.edge_files) {
        for (const auto& [role, lbl] :
             std::vector<std::pair<std::string, std::string>>{{"src", fs.src_label}, {"dst", fs.dst_label}}) {
            auto it = label_has_pk.find(lbl);
            if (it == label_has_pk.end())
                throw std::runtime_error("schema: relationships." + fs.element + " (" + fs.declared_file +
                                         "): " + role + "_label '" + lbl + "' is not declared under nodes");
            if (!it->second)
                throw std::runtime_error("schema: relationships." + fs.element + " (" + fs.declared_file +
                                         "): " + role + "_label '" + lbl +
                                         "' declares no primary key, so its vertices cannot be referenced");
        }
    }

    spdlog::info("[loader] schema: {} label file(s) across {} label(s), {} edge file(s) across {} type(s)",
                 cfg.vertex_files.size(), cfg.merged_properties.size(), cfg.edge_files.size(), [&] {
                     std::set<std::string> t;
                     for (const auto& f : cfg.edge_files)
                         t.insert(f.element);
                     return t.size();
                 }());
    return cfg;
}

// ==================== DDL ====================

namespace {

std::vector<thrift_service::PropertyDefThrift> toThriftProps(const std::vector<PropertySpec>& specs) {
    std::vector<thrift_service::PropertyDefThrift> out;
    out.reserve(specs.size());
    for (const auto& p : specs) {
        thrift_service::PropertyDefThrift pd;
        pd.name() = p.name;
        pd.type() = toThriftType(p.type);
        pd.is_required() = false;
        out.push_back(std::move(pd));
    }
    return out;
}

/// 所有标签（保持稳定顺序，便于日志与回放）
std::vector<std::string> allLabels(const SchemaConfig& config) {
    std::vector<std::string> labels;
    for (const auto& f : config.vertex_files) {
        if (std::find(labels.begin(), labels.end(), f.element) == labels.end())
            labels.push_back(f.element);
    }
    return labels;
}

std::vector<std::string> allEdgeTypes(const SchemaConfig& config) {
    std::vector<std::string> types;
    for (const auto& f : config.edge_files) {
        if (std::find(types.begin(), types.end(), f.element) == types.end())
            types.push_back(f.element);
    }
    return types;
}

/// 该标签的主键属性名（按元组顺序）。多个文件声明同一标签时取第一个声明了主键的文件。
std::vector<std::string> labelPrimaryKeyNames(const SchemaConfig& config, const std::string& label) {
    for (const auto& f : config.vertex_files) {
        if (f.element != label || !f.has_pk)
            continue;
        std::vector<std::string> names;
        for (const auto& p : f.pk)
            names.push_back(p.name);
        return names;
    }
    return {};
}

} // namespace

/// 执行一条不取结果的 Cypher（DDL / 只写语句）并**消费整条流**。
/// 写语句是惰性执行的：只发起不消费等于没执行；流上的异常也不会从调用处抛出。
void runCypherNoResult(shell::EuGraphRpcClient& client, const std::string& query, const std::string& graph) {
    auto [meta, stream] = client.executeCypher(query, graph);
    (void)meta;
    std::string stream_error;
    std::move(stream).subscribeInline([&stream_error](folly::Try<thrift_service::ResultRowBatch> batch) {
        if (batch.hasException())
            stream_error = batch.exception().what().toStdString();
    });
    if (!stream_error.empty())
        throw std::runtime_error(stream_error);
}

namespace {

struct LoaderIndexState {
    std::string name;
    std::string state;
};

/// 读取 SHOW INDEXES 的 (name, state)。state 是 5 列里的最后一列。
std::vector<LoaderIndexState> loaderIndexStates(shell::EuGraphRpcClient& client, const std::string& graph) {
    std::vector<LoaderIndexState> states;
    auto [meta, stream] = client.executeCypher("SHOW INDEXES", graph);
    (void)meta;
    std::string stream_error;
    std::move(stream).subscribeInline([&states, &stream_error](folly::Try<thrift_service::ResultRowBatch> batch) {
        if (!batch.hasValue()) {
            if (batch.hasException())
                stream_error = batch.exception().what().toStdString();
            return;
        }
        for (const auto& row : *batch->rows()) {
            const auto& values = *row.values();
            if (values.size() < 5)
                continue;
            if (values[0].getType() != thrift_service::ResultValue::Type::string_val ||
                values[4].getType() != thrift_service::ResultValue::Type::string_val)
                continue;
            states.push_back(LoaderIndexState{values[0].get_string_val(), values[4].get_string_val()});
        }
    });
    if (!stream_error.empty())
        throw std::runtime_error("SHOW INDEXES failed: " + stream_error);
    return states;
}

/// 创建索引是异步 DDL ⇒ loader 必须自行轮询到终态（设计 §13.2）。
/// 这里等"没有任何索引处于 BUILDING"；出现 ERROR 视为失败（新建索引不可用）。
void waitForIndexesSettled(shell::EuGraphRpcClient& client, const std::string& graph, const char* phase,
                           std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0)
        throw std::runtime_error("index wait timeout must be positive");
    spdlog::info("[loader] index wait phase={} mode=settled timeout={}ms", phase, timeout.count());
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        const auto states = loaderIndexStates(client, graph);
        std::vector<std::string> building;
        std::vector<std::string> failed;
        for (const auto& entry : states) {
            if (entry.state == "BUILDING" || entry.state == "WRITE_ONLY")
                building.push_back(entry.name);
            else if (entry.state == "ERROR" || entry.state == "FAILED")
                failed.push_back(entry.name);
        }
        if (building.empty()) {
            if (!failed.empty()) {
                std::string joined;
                for (const auto& name : failed)
                    joined += (joined.empty() ? "" : ", ") + name;
                throw std::runtime_error(std::string("index build failed (phase=") + phase +
                                         ", mode=settled, state=ERROR): " + joined);
            }
            spdlog::info("[loader] index wait phase={} mode=settled done: {} index(es) settled", phase, states.size());
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::string joined;
            for (const auto& name : building)
                joined += (joined.empty() ? "" : ", ") + name;
            throw std::runtime_error(std::string("timed out waiting for index builds to finish (phase=") + phase +
                                     ", mode=settled, timeout=" + std::to_string(timeout.count()) +
                                     "ms, still BUILDING/WRITE_ONLY: " + joined + ")");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

} // namespace

/// 当前图里已有的索引名（SHOW INDEXES 的第一列）。
std::set<std::string> existingIndexNames(shell::EuGraphRpcClient& client, const std::string& graph) {
    std::set<std::string> names;
    auto [meta, stream] = client.executeCypher("SHOW INDEXES", graph);
    (void)meta;
    std::string stream_error;
    std::move(stream).subscribeInline([&names, &stream_error](folly::Try<thrift_service::ResultRowBatch> batch) {
        // 流的结束帧既不是 value 也不是 exception（空 Try）：必须先判 hasValue，
        // 否则 operator-> 会抛 UsingUninitializedTry。
        if (!batch.hasValue()) {
            if (batch.hasException())
                stream_error = batch.exception().what().toStdString();
            return;
        }
        for (const auto& row : *batch->rows()) {
            const auto& values = *row.values();
            if (values.empty())
                continue;
            const auto& cell = values.front();
            // ResultValue 是独立的 union（不是 PropertyValueThrift），string_val 枚举不能混用
            if (cell.getType() == thrift_service::ResultValue::Type::string_val)
                names.insert(cell.get_string_val());
        }
    });
    if (!stream_error.empty())
        throw std::runtime_error("SHOW INDEXES failed: " + stream_error);
    return names;
}

void createLabels(shell::EuGraphRpcClient& client, const SchemaConfig& config) {
    for (const auto& label : allLabels(config)) {
        auto props = toThriftProps(config.merged_properties.at(label));
        auto pk = labelPrimaryKeyNames(config, label);
        spdlog::info("[loader] Creating label '{}' with {} properties, pk=[{}]", label, props.size(), [&] {
            std::string s;
            for (const auto& n : pk)
                s += (s.empty() ? "" : ",") + n;
            return s;
        }());
        // 标签已存在时的两种情形：
        //   ① 声明一致（幂等重跑）→ 直接复用；
        //   ② 属性集不同（同一标签由多个文件供给，如 Comment/Post 共享 Message）→ 增量合并。
        // 主键声明不一致由服务端报错（不允许改主键定义），这里不吞异常。
        try {
            client.createLabel(label, props, config.graph, pk);
        } catch (const std::exception& e) {
            if (std::string(e.what()).find("already exists") == std::string::npos)
                throw;
            spdlog::info("[loader] label '{}' exists; merging {} declared properties", label, props.size());
            client.createLabel(label, props, config.graph, pk, props);
        }
    }
}

void createEdgeLabels(shell::EuGraphRpcClient& client, const SchemaConfig& config) {
    for (const auto& type : allEdgeTypes(config)) {
        // 同一边类型的多个文件：属性按名合并
        std::vector<PropertySpec> merged;
        for (const auto& f : config.edge_files) {
            if (f.element != type)
                continue;
            for (const auto& c : f.columns) {
                auto it =
                    std::find_if(merged.begin(), merged.end(), [&](const PropertySpec& p) { return p.name == c.name; });
                if (it == merged.end())
                    merged.push_back(c);
                else if (it->type != c.type)
                    throw std::runtime_error("schema: edge property '" + c.name + "' on type '" + type +
                                             "' declared with conflicting types");
            }
        }
        auto props = toThriftProps(merged);
        spdlog::info("[loader] Creating edge label '{}' with {} properties", type, props.size());
        client.createEdgeLabel(type, props, config.graph);
    }
}

void createPrimaryKeyIndexes(shell::EuGraphRpcClient& client, const SchemaConfig& config,
                             std::chrono::milliseconds index_wait_timeout) {
    // 先读出已有索引名：重跑时必须跳过已建好的主键索引。
    //
    // 旧实现是「照建，然后捕获错误消息里的 'already exists'」—— 但服务端把错误翻译成
    // TApplicationException 后，消息变成 "Failed to create index (duplicate name?)"，
    // 匹配不到就上抛，于是「同一张图上重跑 loader」必定失败（幂等只是文档里的说法）。
    // 索引名是确定性生成的，按名字查询既准确又不依赖错误文案。
    const auto existing = existingIndexNames(client, config.graph);
    for (const auto& label : allLabels(config)) {
        auto pk = labelPrimaryKeyNames(config, label);
        if (pk.empty())
            continue;
        std::string index_name = "idx_" + label;
        std::string on;
        for (const auto& name : pk) {
            index_name += "_" + name;
            if (!on.empty())
                on += ", ";
            on += "n." + name;
        }
        index_name += "_unique";
        if (existing.count(index_name) > 0) {
            spdlog::info("[loader] unique index '{}' already exists, reusing", index_name);
            continue;
        }
        // 先建索引：批量写入会在同一事务内维护它，因此装载期索引始终可用
        const std::string query = "CREATE UNIQUE INDEX " + index_name + " FOR (n:" + label + ") ON (" + on + ")";
        spdlog::info("[loader] {}", query);
        runCypherNoResult(client, query, config.graph);
    }
    // CREATE INDEX 是异步 DDL：必须等 PK 索引 PUBLIC 才能开始装载（写边要用它解析端点）。
    waitForIndexesSettled(client, config.graph, "primary_key", index_wait_timeout);
}

// ==================== 有效配置解析 ====================

CsvDialect resolveDialect(const SchemaConfig& config, const FileSpec& fs) {
    CsvDialect d;
    d.delimiter = fs.delimiter.has_value() ? *fs.delimiter : config.delimiter;
    return d;
}

const std::string& resolveDateFormat(const SchemaConfig& config, const FileSpec& fs) {
    return fs.date_format.has_value() ? *fs.date_format : config.date_format;
}

// ==================== 装载 ====================

namespace {

struct VertexBatch {
    std::vector<thrift_service::VertexRecord> rows;
    int end_line = 0;
};

struct EdgeBatch {
    std::vector<thrift_service::EdgeRecord> rows;
    int end_line = 0;
};

/// 按 (标签, 主键属性名列表) 排序，保证批量写入时同标签的索引条目按声明顺序组织。
struct PkKey {
    std::string label;
    std::vector<std::string> names;
    bool operator<(const PkKey& o) const {
        return label < o.label;
    }
};

/// 行级标签在装载前必须先建好标签，否则批量写入时服务端会报 "Label not found"。
/// 行级标签只是额外可见性 tag：属性定义和属性值都属于 schema 主标签，因此这里必须
/// 创建无属性字段的标签。若行级标签同时也是另一个文件的主标签，createLabel 已存在时
/// 保留其原有 schema，不在这里合并属性。
void createRowLabels(shell::EuGraphRpcClient& client, const FileSpec& fs, const SchemaConfig& config,
                     ProgressReporter* progress) {
    if (fs.row_labels.empty())
        return;
    auto log_info = [&](const std::string& message) {
        if (progress != nullptr)
            progress->info(message);
        else
            spdlog::info("{}", message);
    };
    // 按来源逐个取样：derived 直接建，列来源扫一遍取值（并集去重）
    std::vector<std::string> names;
    std::set<std::string> seen;
    const size_t source_count = fs.row_labels.size();
    std::vector<std::vector<std::string>> source_values(source_count);
    std::vector<std::set<std::string>> source_seen(source_count);
    std::vector<int> columns(source_count, -1);
    std::vector<bool> is_derived(source_count, false);
    bool has_column_source = false;
    for (size_t i = 0; i < source_count; ++i) {
        const auto& src = fs.row_labels[i];
        if (!src.derived.empty()) {
            is_derived[i] = true;
            for (const auto& d : src.derived) {
                if (d != fs.element && source_seen[i].insert(d).second)
                    source_values[i].push_back(d);
            }
        } else {
            has_column_source = true;
        }
    }
    if (has_column_source) {
        streamCsvFile(
            fs.path, resolveDialect(config, fs),
            [&](std::vector<std::string>&& header) {
                for (size_t i = 0; i < source_count; ++i) {
                    if (!is_derived[i])
                        columns[i] = resolveLabelColumn(fs.row_labels[i], header, fs.declared_file + " (label)");
                }
            },
            [&](std::vector<std::string>&& row, int) {
                for (size_t i = 0; i < source_count; ++i) {
                    const int col = columns[i];
                    if (col < 0 || col >= static_cast<int>(row.size()))
                        continue;
                    std::string v = applyCase(trim(row[static_cast<size_t>(col)]), fs.row_labels[i].case_mode);
                    if (v.empty() || v == fs.element)
                        continue;
                    if (source_seen[i].insert(v).second)
                        source_values[i].push_back(std::move(v));
                }
            });
    }
    // 按 source 顺序合并，保持原有的标签创建顺序。
    for (size_t i = 0; i < source_count; ++i) {
        for (const auto& v : source_values[i]) {
            if (v != fs.element && seen.insert(v).second)
                names.push_back(v);
        }
    }
    for (const auto& name : names) {
        log_info("[loader] Creating row tag '" + name + "' (no property schema; primary is '" + fs.element + "')");
        try {
            client.createLabel(name, {}, config.graph, /*pk_props=*/{});
        } catch (const std::exception& e) {
            if (std::string(e.what()).find("already exists") == std::string::npos)
                throw;
            // 同名行级标签可能由多个主标签供给（Comment/Post → Message）；也
            // 可能是已有主标签。保留已有 schema，不能把主标签字段复制过来。
            log_info("[loader] row tag '" + name + "' already exists; keeping its schema");
        }
    }
}

void loadOneVertexFile(const std::vector<shell::EuGraphRpcClient*>& clients, const FileSpec& fs,
                       const SchemaConfig& config, int batch_size, int64_t& written, int64_t& duplicates,
                       ProgressReporter* progress, BatchRetryGate& retry_gate) {
    const CsvDialect dialect = resolveDialect(config, fs);
    // 进度分母优先用预扫描值（记录数）；未预扫描时流式补算。
    const int64_t file_rows =
        fs.expected_rows >= 0
            ? fs.expected_rows
            : (fs.expected_rows == kRowsUnknown ? -1 : static_cast<int64_t>(countCsvRecords(fs.path, dialect)));
    if (progress != nullptr)
        progress->beginFile(fs.element, fs.declared_file, file_rows);

    const std::string where = fs.declared_file;
    const auto& merged = config.merged_properties.at(fs.element);
    std::vector<int> prop_col_for_merged(merged.size(), -1);
    std::vector<int> label_cols;
    std::vector<PropertySpec> pk;

    VertexBatch batch;
    batch.rows.reserve(static_cast<size_t>(batch_size));
    std::atomic<int64_t> file_written{0};
    std::atomic<int64_t> file_dup{0};
    int current_line = 0;
    const std::string batch_operation =
        "batchInsertVertices label='" + fs.element + "' file='" + fs.declared_file + "'";
    auto process_batch = [&](shell::EuGraphRpcClient& client, VertexBatch& submitted) {
        const auto rows_in_batch = static_cast<int64_t>(submitted.rows.size());
        thrift_service::BatchInsertVerticesResult resp;
        try {
            resp = runBatchRpcWithRetry(
                retry_gate, batch_operation,
                [&] { return client.batchInsertVertices(fs.element, submitted.rows, config.graph); }, progress);
        } catch (const std::exception& e) {
            throw std::runtime_error(where + ": batch of " + std::to_string(rows_in_batch) + " rows ending at line " +
                                     std::to_string(submitted.end_line) + " failed: " + e.what());
        }
        file_written.fetch_add(*resp.inserted(), std::memory_order_relaxed);
        file_dup.fetch_add(*resp.duplicate_pk(), std::memory_order_relaxed);
        if (progress != nullptr)
            progress->addRows(fs.element, fs.declared_file, rows_in_batch);
    };
    BatchPipeline<VertexBatch, decltype(process_batch)> pipeline(clients, process_batch, retry_gate);

    try {
        streamCsvFile(
            fs.path, dialect,
            [&](std::vector<std::string>&& header) {
                // 解析列号（属性 / 主键 / 行级标签）
                auto props = fs.columns;
                for (auto& p : props)
                    p.column = resolveColumn(p, header, where + " (properties)", /*required=*/true);

                pk = fs.pk;
                for (auto& p : pk) {
                    // 主键元素的键是列名：属性名缺省 = 列名，类型必须是 columns 里声明的类型
                    const PropertySpec* declared = nullptr;
                    for (const auto& c : fs.columns) {
                        if (c.name == p.name) {
                            declared = &c;
                            break;
                        }
                    }
                    if (declared == nullptr)
                        throw std::runtime_error("schema: " + where + ": primary key property '" + p.name +
                                                 "' is not declared in columns");
                    if (!declared->type_declared)
                        throw std::runtime_error(
                            "schema: " + where + ": primary key property '" + p.name +
                            "' must declare a type in columns (primary key types are never inferred)");
                    PropertySpec resolved = *declared;
                    resolved.column = resolveColumn(resolved, header, where + " (primary key)", /*required=*/true);
                    p = resolved;
                }

                // 行级标签：把所有来源解析成列号（derived 来源为 -1），逐行求并集去重
                label_cols = fs.row_labels.empty() ? std::vector<int>{}
                                                   : resolveLabelColumns(fs.row_labels, header, where + " (label)");

                // 属性按该标签合并后的顺序排列，保证不同文件的列顺序不影响结果
                prop_col_for_merged.assign(merged.size(), -1);
                for (size_t mi = 0; mi < merged.size(); ++mi) {
                    for (const auto& c : props) {
                        if (c.name == merged[mi].name) {
                            prop_col_for_merged[mi] = c.column;
                            break;
                        }
                    }
                }
            },
            [&](std::vector<std::string>&& fields, int line_number) {
                current_line = line_number;
                if (retry_gate.aborted())
                    throw std::runtime_error(where + ":" + std::to_string(line_number) +
                                             ": aborted because another worker failed");
                thrift_service::VertexRecord rec;

                auto& labels = *rec.labels();
                labels.push_back(fs.element);
                for (const auto& l : labelsForRow(fs, label_cols, fields)) {
                    if (std::find(labels.begin(), labels.end(), l) == labels.end())
                        labels.push_back(l);
                }

                auto& out_props = *rec.properties();
                out_props.resize(merged.size());
                for (size_t mi = 0; mi < merged.size(); ++mi) {
                    int col = prop_col_for_merged[mi];
                    if (col < 0 || col >= static_cast<int>(fields.size()))
                        continue;
                    PropertySpec spec = merged[mi];
                    spec.column = col;
                    out_props[mi] = toThriftValue(fs.declared_file, line_number, spec, fields[static_cast<size_t>(col)],
                                                  resolveDateFormat(config, fs));
                }

                for (const auto& p : pk) {
                    thrift_service::PkKey key;
                    key.name() = p.name;
                    key.value() = toThriftValue(fs.declared_file, line_number, p, fields[static_cast<size_t>(p.column)],
                                                config.date_format);
                    rec.pk()->push_back(std::move(key));
                }

                batch.rows.push_back(std::move(rec));
                if (static_cast<int>(batch.rows.size()) >= batch_size) {
                    batch.end_line = line_number;
                    pipeline.submit(std::move(batch));
                    batch = VertexBatch{};
                    batch.rows.reserve(static_cast<size_t>(batch_size));
                }
            });
        if (!batch.rows.empty()) {
            batch.end_line = current_line;
            pipeline.submit(std::move(batch));
        }
        pipeline.finish();
    } catch (...) {
        // Capture a worker error that existed *before* this catch; aborting the gate below can
        // make workers fail with "batch import aborted" and must not mask the original parse/producer error.
        auto current_error = std::current_exception();
        auto worker_error = pipeline.error();
        retry_gate.abort();
        pipeline.abort();
        if (worker_error)
            std::rethrow_exception(worker_error);
        std::rethrow_exception(current_error);
    }

    const int64_t file_written_total = file_written.load(std::memory_order_relaxed);
    const int64_t file_dup_total = file_dup.load(std::memory_order_relaxed);
    if (progress != nullptr)
        progress->endFile(fs.element, fs.declared_file, file_written_total, file_dup_total);
    else
        spdlog::info("[loader] Loaded {} vertices for '{}'", file_written_total, where);
    written += file_written_total;
    duplicates += file_dup_total;
}

void loadOneEdgeFile(const std::vector<shell::EuGraphRpcClient*>& clients, const FileSpec& fs,
                     const SchemaConfig& config, int batch_size, int64_t& written, int64_t& skipped,
                     ProgressReporter* progress, BatchRetryGate& retry_gate) {
    const CsvDialect dialect = resolveDialect(config, fs);
    const std::string where = fs.declared_file;
    const int64_t file_rows =
        fs.expected_rows >= 0
            ? fs.expected_rows
            : (fs.expected_rows == kRowsUnknown ? -1 : static_cast<int64_t>(countCsvRecords(fs.path, dialect)));
    if (progress != nullptr)
        progress->beginFile(fs.element, fs.declared_file, file_rows);

    std::vector<PropertySpec> src_cols;
    std::vector<PropertySpec> dst_cols;
    std::vector<PropertySpec> src_pk_specs;
    std::vector<PropertySpec> dst_pk_specs;

    // 端点主键值来自本文件的列，但发给服务端时要带上**目标标签**的主键属性名与类型
    // （类型必须取目标标签的声明，否则 INT64 主键会被当成 STRING 编码，索引查不到）。
    auto pk_specs_for = [&](const std::string& label) {
        for (const auto& f : config.vertex_files) {
            if (f.element != label || !f.has_pk)
                continue;
            std::vector<PropertySpec> specs;
            for (const auto& p : f.pk) {
                const PropertySpec* declared = nullptr;
                for (const auto& c : f.columns) {
                    if (c.name == p.name) {
                        declared = &c;
                        break;
                    }
                }
                PropertySpec spec = declared != nullptr ? *declared : p;
                // 端点主键值总是从 CSV 原值解析：类型必须已声明（pk 引用的属性在 columns 里必有类型）
                if (!spec.type_declared)
                    throw std::runtime_error("schema: label '" + label + "' primary key property '" + spec.name +
                                             "' must declare a type in columns");
                specs.push_back(spec);
            }
            return specs;
        }
        return std::vector<PropertySpec>{};
    };
    src_pk_specs = pk_specs_for(fs.src_label);
    dst_pk_specs = pk_specs_for(fs.dst_label);

    // 边属性：按该类型的合并顺序（同类型的多个文件属性按名合并）
    std::vector<PropertySpec> merged;
    for (const auto& f : config.edge_files) {
        if (f.element != fs.element)
            continue;
        for (const auto& c : f.columns) {
            if (std::find_if(merged.begin(), merged.end(), [&](const PropertySpec& p) { return p.name == c.name; }) ==
                merged.end())
                merged.push_back(c);
        }
    }
    std::unordered_map<std::string, int> file_prop_col;

    EdgeBatch batch;
    batch.rows.reserve(static_cast<size_t>(batch_size));
    std::atomic<int64_t> file_written{0};
    std::atomic<int64_t> file_skipped{0};
    int current_line = 0;
    const std::string batch_operation = "batchInsertEdges label='" + fs.element + "' file='" + fs.declared_file + "'";
    auto process_batch = [&](shell::EuGraphRpcClient& client, EdgeBatch& submitted) {
        const auto rows_in_batch = static_cast<int64_t>(submitted.rows.size());
        thrift_service::BatchInsertEdgesResult resp;
        try {
            resp = runBatchRpcWithRetry(
                retry_gate, batch_operation,
                [&] { return client.batchInsertEdges(fs.element, submitted.rows, config.graph); }, progress);
        } catch (const std::exception& e) {
            throw std::runtime_error(where + ": batch of " + std::to_string(rows_in_batch) + " rows ending at line " +
                                     std::to_string(submitted.end_line) + " failed: " + e.what());
        }
        file_written.fetch_add(*resp.inserted(), std::memory_order_relaxed);
        file_skipped.fetch_add(*resp.skipped_unresolved(), std::memory_order_relaxed);
        if (progress != nullptr)
            progress->addRows(fs.element, fs.declared_file, rows_in_batch);
    };
    BatchPipeline<EdgeBatch, decltype(process_batch)> pipeline(clients, process_batch, retry_gate);

    try {
        streamCsvFile(
            fs.path, dialect,
            [&](std::vector<std::string>&& header) {
                src_cols = fs.src;
                dst_cols = fs.dst;
                for (auto& c : src_cols)
                    c.column = resolveColumn(c, header, where + " (src)", /*required=*/true);
                for (auto& c : dst_cols)
                    c.column = resolveColumn(c, header, where + " (dst)", /*required=*/true);

                // 校验：schema 写错不得让两端点落在同一列——自环只能来自数据里真实的 src==dst 行。
                // （历史缺陷：KNOWS / REPLY_OF / IS_PART_OF / IS_SUBCLASS_OF 的两端列同名，按列名解析时都取到
                //   第一列，166,640 条边被静默写成自环，计数类核对完全看不出来。）
                if (src_cols.size() == 1 && dst_cols.size() == 1 && src_cols[0].column == dst_cols[0].column) {
                    const auto col = static_cast<size_t>(src_cols[0].column);
                    throw std::runtime_error(
                        where + ": src and dst both resolve to column #" + std::to_string(col) + " ('" +
                        (col < header.size() ? header[col] : std::string("?")) +
                        "') -- the two endpoints must be different columns; duplicated column names "
                        "need an explicit {\"index\": N}");
                }
                // 复合端点同样不得共用列：任一列同时出现在 src 与 dst 中只可能来自 schema 写错。
                for (const auto& a : src_cols) {
                    for (const auto& b : dst_cols) {
                        if (a.column != b.column)
                            continue;
                        const auto col = static_cast<size_t>(a.column);
                        throw std::runtime_error(
                            where + ": column #" + std::to_string(col) + " ('" +
                            (col < header.size() ? header[col] : std::string("?")) +
                            "') is shared by both endpoints (src and dst) -- they must not share a "
                            "column");
                    }
                }
                // 端点解析结果打一行 INFO：用 {"index": N} 时若指错列，装载开始就能看见。
                auto describe_endpoint = [&](const std::vector<PropertySpec>& cols) {
                    std::string text;
                    for (const auto& c : cols) {
                        const auto col = static_cast<size_t>(c.column);
                        text +=
                            (text.empty() ? "" : "+") + ("#" + std::to_string(c.column) + " '" +
                                                         (col < header.size() ? header[col] : std::string("?")) + "'");
                    }
                    return text;
                };
                const std::string endpoints_line = "[loader] " + fs.declared_file +
                                                   ": src = " + describe_endpoint(src_cols) +
                                                   ", dst = " + describe_endpoint(dst_cols);
                if (progress != nullptr)
                    progress->info(endpoints_line);
                else
                    spdlog::info("{}", endpoints_line);

                for (const auto& c : fs.columns) {
                    PropertySpec tmp = c;
                    file_prop_col[c.name] = resolveColumn(tmp, header, where + " (properties)", /*required=*/true);
                }
            },
            [&](std::vector<std::string>&& fields, int line_number) {
                current_line = line_number;
                if (retry_gate.aborted())
                    throw std::runtime_error(where + ":" + std::to_string(line_number) +
                                             ": aborted because another worker failed");
                thrift_service::EdgeRecord rec;

                auto fill_endpoint = [&](thrift_service::PkRef& ref, const std::string& label,
                                         const std::vector<PropertySpec>& pk_specs,
                                         const std::vector<PropertySpec>& col_specs) {
                    ref.primary_label() = label;
                    // 端点的每列对应目标标签的一个主键属性（单列主键即 1:1；复合主键必须逐列列出）
                    for (size_t k = 0; k < pk_specs.size(); ++k) {
                        const PropertySpec& col_spec = col_specs[std::min(k, col_specs.size() - 1)];
                        thrift_service::PkKey key;
                        key.name() = pk_specs[k].name;
                        PropertySpec value_spec = pk_specs[k];
                        value_spec.column = col_spec.column;
                        key.value() = toThriftValue(where, line_number, value_spec,
                                                    fields[static_cast<size_t>(col_spec.column)], config.date_format);
                        ref.keys()->push_back(std::move(key));
                    }
                };
                fill_endpoint(*rec.src(), fs.src_label, src_pk_specs, src_cols);
                fill_endpoint(*rec.dst(), fs.dst_label, dst_pk_specs, dst_cols);

                auto& out_props = *rec.properties();
                out_props.resize(merged.size());
                for (size_t mi = 0; mi < merged.size(); ++mi) {
                    auto it = file_prop_col.find(merged[mi].name);
                    if (it == file_prop_col.end())
                        continue;
                    PropertySpec spec = merged[mi];
                    spec.column = it->second;
                    out_props[mi] = toThriftValue(where, line_number, spec, fields[static_cast<size_t>(it->second)],
                                                  config.date_format);
                }

                batch.rows.push_back(std::move(rec));
                if (static_cast<int>(batch.rows.size()) >= batch_size) {
                    batch.end_line = line_number;
                    pipeline.submit(std::move(batch));
                    batch = EdgeBatch{};
                    batch.rows.reserve(static_cast<size_t>(batch_size));
                }
            });
        if (!batch.rows.empty()) {
            batch.end_line = current_line;
            pipeline.submit(std::move(batch));
        }
        pipeline.finish();
    } catch (...) {
        // Capture a worker error that existed *before* this catch; aborting the gate below can
        // make workers fail with "batch import aborted" and must not mask the original parse/producer error.
        auto current_error = std::current_exception();
        auto worker_error = pipeline.error();
        retry_gate.abort();
        pipeline.abort();
        if (worker_error)
            std::rethrow_exception(worker_error);
        std::rethrow_exception(current_error);
    }
    const int64_t file_written_total = file_written.load(std::memory_order_relaxed);
    const int64_t file_skipped_total = file_skipped.load(std::memory_order_relaxed);
    if (progress != nullptr)
        progress->endFile(fs.element, fs.declared_file, file_written_total, file_skipped_total);
    else
        spdlog::info("[loader] Loaded edges for '{}' ({} written, {} skipped: endpoint unresolved)", where,
                     file_written_total, file_skipped_total);
    written += file_written_total;
    skipped += file_skipped_total;
}

} // namespace

std::pair<int64_t, int64_t> loadVertices(const std::vector<shell::EuGraphRpcClient*>& clients,
                                         const SchemaConfig& config, int batch_size, ProgressReporter* progress,
                                         BatchRetryGate* shared_retry_gate) {
    if (clients.empty())
        return {0, 0};
    for (const auto& fs : config.vertex_files)
        createRowLabels(*clients.front(), fs, config, progress);

    int64_t written = 0;
    int64_t duplicates = 0;
    BatchRetryGate local_retry_gate;
    BatchRetryGate& retry_gate = shared_retry_gate != nullptr ? *shared_retry_gate : local_retry_gate;
    try {
        for (const auto& fs : config.vertex_files)
            loadOneVertexFile(clients, fs, config, batch_size, written, duplicates, progress, retry_gate);
    } catch (...) {
        retry_gate.abort();
        throw;
    }
    return {written, duplicates};
}

std::pair<int64_t, int64_t> loadEdges(const std::vector<shell::EuGraphRpcClient*>& clients, const SchemaConfig& config,
                                      int batch_size, ProgressReporter* progress, BatchRetryGate* shared_retry_gate) {
    if (clients.empty())
        return {0, 0};
    int64_t written = 0;
    int64_t skipped = 0;
    BatchRetryGate local_retry_gate;
    BatchRetryGate& retry_gate = shared_retry_gate != nullptr ? *shared_retry_gate : local_retry_gate;
    try {
        for (const auto& fs : config.edge_files)
            loadOneEdgeFile(clients, fs, config, batch_size, written, skipped, progress, retry_gate);
    } catch (...) {
        retry_gate.abort();
        throw;
    }
    return {written, skipped};
}

// ==================== 目标图 / 语句 / 统一管线 ====================

void scanRowCounts(SchemaConfig& config, ProgressReporter* progress) {
    const size_t total_files = config.vertex_files.size() + config.edge_files.size();
    if (total_files == 0)
        return;
    auto log = [&](const std::string& message) {
        if (progress != nullptr)
            progress->info(message);
        else
            spdlog::info("{}", message);
    };
    log("[loader] Validating CSV files (" + std::to_string(total_files) + " file(s))...");
    const auto started = std::chrono::steady_clock::now();
    size_t index = 0;
    int64_t total_rows = 0;
    auto scan = [&](FileSpec& fs) {
        ++index;
        const auto file_started = std::chrono::steady_clock::now();
        log("[loader]   [" + std::to_string(index) + "/" + std::to_string(total_files) + "] " + fs.declared_file +
            ": scanning...");
        fs.expected_rows = static_cast<int64_t>(countCsvRecords(fs.path, resolveDialect(config, fs)));
        total_rows += fs.expected_rows;
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - file_started)
                .count();
        log("[loader]   [" + std::to_string(index) + "/" + std::to_string(total_files) + "] " + fs.declared_file +
            ": " + std::to_string(fs.expected_rows) + " rows OK (" + std::to_string(elapsed_ms) + "ms)");
    };
    for (auto& fs : config.vertex_files)
        scan(fs);
    for (auto& fs : config.edge_files)
        scan(fs);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    log("[loader] CSV validation complete: " + std::to_string(total_files) + " file(s), " + std::to_string(total_rows) +
        " rows in " + std::to_string(elapsed_ms) + "ms");
}

bool ensureGraph(shell::EuGraphRpcClient& client, const std::string& graph_name) {
    if (graph_name.empty())
        throw std::runtime_error("--graph must not be empty");
    // neo4j / system 是服务端对 default 的别名（见 GraphService::resolveGraph）。
    // 拿它去建图会建出一张同名但谁也不会查询的图，随后写入与查询落到不同图上 ——
    // 这里直接拒绝，而不是静默改名成 default。
    if (graph_name == "neo4j" || graph_name == "system")
        throw std::runtime_error("--graph '" + graph_name +
                                 "' is an alias of the 'default' graph on the server; use --graph default instead");

    for (const auto& entry : client.listGraphs()) {
        if (*entry.name() == graph_name) {
            spdlog::info("[loader] Using existing graph '{}' (id={})", graph_name, *entry.graph_id());
            return false;
        }
    }
    auto created = client.createGraph(graph_name);
    spdlog::info("[loader] Created graph '{}' (id={})", graph_name, *created.graph_id());
    return true;
}

void runStatements(shell::EuGraphRpcClient& client, const SchemaConfig& config, StatementPhase phase) {
    const auto& statements = phase == StatementPhase::BEFORE_LOAD ? config.before_load : config.after_load;
    const char* phase_name = phase == StatementPhase::BEFORE_LOAD ? "before_load" : "after_load";
    for (size_t i = 0; i < statements.size(); ++i) {
        const auto& stmt = statements[i];
        spdlog::info("[loader] {} statement {}/{}: {}", phase_name, i + 1, statements.size(), stmt.cypher);
        const auto started = std::chrono::steady_clock::now();
        try {
            runCypherNoResult(client, stmt.cypher, config.graph);
        } catch (const std::exception& e) {
            if (stmt.ignore_error) {
                spdlog::warn("[loader] {} statement {} ignored (on_error=ignore): {}", phase_name, i + 1, e.what());
                continue;
            }
            throw std::runtime_error(std::string("schema ") + phase_name + " statement " + std::to_string(i + 1) +
                                     " failed: " + e.what() + " (statement: " + stmt.cypher + ")");
        }
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        spdlog::info("[loader] {} statement {} done in {}ms", phase_name, i + 1, elapsed_ms);
    }
}

namespace {

/// 装载计划：按「标签 / 边类型 → 文件数与总行数」，顺序 = schema 里的声明顺序。
LoadPlan buildPlan(const SchemaConfig& config) {
    LoadPlan plan;
    plan.graph = config.graph;
    auto add = [](std::vector<PlanItem>& items, const std::string& name, const std::string& detail,
                  const FileSpec& fs) {
        auto it = std::find_if(items.begin(), items.end(), [&](const PlanItem& item) { return item.name == name; });
        if (it == items.end()) {
            PlanItem item;
            item.name = name;
            item.detail = detail;
            items.push_back(std::move(item));
            it = std::prev(items.end());
        }
        it->files += 1;
        if (fs.expected_rows < 0) {
            it->rows = -1;
        } else if (it->rows >= 0) {
            it->rows += fs.expected_rows;
        }
    };
    for (const auto& fs : config.vertex_files)
        add(plan.nodes, fs.element, /*detail=*/"", fs);
    for (const auto& fs : config.edge_files)
        add(plan.edges, fs.element, fs.src_label + " -> " + fs.dst_label, fs);
    return plan;
}

} // namespace

LoadResult loadAll(const std::vector<shell::EuGraphRpcClient*>& clients, SchemaConfig& config,
                   const LoadOptions& options) {
    if (clients.empty() || clients.front() == nullptr)
        throw std::runtime_error("loadAll: at least one RPC client is required");
    if (options.index_wait_timeout.count() <= 0)
        throw std::runtime_error("loadAll: index_wait_timeout must be positive");

    // 预校验：进度分母 + 计划表；畸形 CSV 在动 DDL 之前就暴露。
    if (options.prevalidate_csv) {
        scanRowCounts(config, options.progress);
    } else {
        for (auto& fs : config.vertex_files)
            fs.expected_rows = kRowsUnknown;
        for (auto& fs : config.edge_files)
            fs.expected_rows = kRowsUnknown;
        const std::string message =
            "[loader] CSV pre-validation disabled (--prevalidate-csv=off): skipping full-file format checks and "
            "row counts; malformed rows may fail after DDL/partial writes";
        if (options.progress != nullptr)
            options.progress->warn(message);
        else
            spdlog::warn("{}", message);
    }
    const LoadPlan plan = buildPlan(config);
    if (options.progress != nullptr)
        options.progress->printPlan(plan);

    ensureGraph(*clients.front(), config.graph);

    spdlog::info("[loader] Creating labels...");
    createLabels(*clients.front(), config);
    spdlog::info("[loader] Creating edge labels...");
    createEdgeLabels(*clients.front(), config);
    // 先建主键唯一索引：批量写入会在同一事务内维护它，装载期即可用于解析边端点
    spdlog::info("[loader] Creating primary key unique indexes...");
    createPrimaryKeyIndexes(*clients.front(), config, options.index_wait_timeout);

    runStatements(*clients.front(), config, StatementPhase::BEFORE_LOAD);
    // before_load 可能创建装载期依赖的索引，始终强制等待；after_load-index-wait 只影响
    // after_load 之后的等待。
    waitForIndexesSettled(*clients.front(), config.graph, "before_load", options.index_wait_timeout);

    BatchRetryGate retry_gate;
    LoadResult result;
    if (options.progress != nullptr)
        options.progress->beginPhase("vertices", "labels", plan.nodes);
    auto [vertices_written, vertices_duplicate] =
        loadVertices(clients, config, options.batch_size, options.progress, &retry_gate);
    result.vertices_written = vertices_written;
    result.vertices_duplicate = vertices_duplicate;
    if (options.progress != nullptr)
        options.progress->endPhase();

    if (options.progress != nullptr)
        options.progress->beginPhase("edges", "types", plan.edges);
    auto [edges_written, edges_skipped] = loadEdges(clients, config, options.batch_size, options.progress, &retry_gate);
    result.edges_written = edges_written;
    result.edges_skipped = edges_skipped;
    if (options.progress != nullptr)
        options.progress->endPhase();

    runStatements(*clients.front(), config, StatementPhase::AFTER_LOAD);
    if (options.after_load_index_wait == IndexWaitMode::Settled) {
        waitForIndexesSettled(*clients.front(), config.graph, "after_load", options.index_wait_timeout);
    } else {
        spdlog::warn("[loader] index wait phase=after_load mode=none: not waiting for index builds; indexes may "
                     "remain BUILDING/WRITE_ONLY (check SHOW INDEXES before relying on them)");
    }
    return result;
}

std::vector<std::string> findUndeclaredCsvFiles(const SchemaConfig& config) {
    std::set<std::string> declared;
    for (const auto& f : config.vertex_files)
        declared.insert(std::filesystem::weakly_canonical(f.path).string());
    for (const auto& f : config.edge_files)
        declared.insert(std::filesystem::weakly_canonical(f.path).string());

    for (const auto& rel : config.ignored_files) {
        std::filesystem::path p(rel);
        declared.insert(std::filesystem::weakly_canonical(p.is_absolute() ? p : config.data_dir / p).string());
    }

    std::vector<std::string> undeclared;
    if (!std::filesystem::exists(config.data_dir))
        return undeclared;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(config.data_dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".csv")
            continue;
        if (!declared.count(std::filesystem::weakly_canonical(entry.path()).string()))
            undeclared.push_back(std::filesystem::relative(entry.path(), config.data_dir).string());
    }
    std::sort(undeclared.begin(), undeclared.end());
    return undeclared;
}

} // namespace loader
} // namespace eugraph
