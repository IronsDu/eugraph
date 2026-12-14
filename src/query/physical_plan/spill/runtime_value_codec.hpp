#pragma once

#include "query/dataset/row.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace eugraph {
namespace compute {

/// Binary codec for the runtime Value tree used by spill files.
///
/// Unlike the storage-level PropertyValue codec this must preserve every
/// runtime alternative and its representation (VertexRef vs VertexValue, etc.).
/// The format is internal and temporary: it is only read back by this process.
class RuntimeValueCodec {
public:
    static std::string encodeValue(const Value& value);
    static Value decodeValue(std::string_view data);

    static std::string encodeRow(const Row& row);
    static Row decodeRow(std::string_view data, size_t expected_cells);
};

} // namespace compute
} // namespace eugraph
