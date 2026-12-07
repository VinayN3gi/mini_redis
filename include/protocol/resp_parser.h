#pragma once

#include "protocol/resp_types.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace miniredis::protocol {

enum class RespParseStatus {
    Complete,
    Incomplete,
    Invalid
};

struct RespParseResult {
    RespParseStatus status{RespParseStatus::Incomplete};
    RespValue value{RespSimpleString{}};
    std::size_t bytes_consumed{0};
    std::string error;
};

struct RespParserLimits {
    std::size_t max_bulk_string_bytes{64 * 1024 * 1024};
    std::size_t max_message_bytes{64 * 1024 * 1024};
    std::size_t max_array_elements{100000};
    std::size_t max_total_array_elements{100000};
    std::size_t max_line_bytes{64 * 1024};
    std::size_t max_nesting_depth{64};
};

class RESPParser {
public:
    explicit RESPParser(RespParserLimits limits = {});

    [[nodiscard]] RespParseResult Parse(std::string_view input) const;

private:
    RespParserLimits limits_;
};

}  // namespace miniredis::protocol
