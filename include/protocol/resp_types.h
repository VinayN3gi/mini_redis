#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace miniredis::protocol {

struct RespSimpleString {
    std::string value;

    bool operator==(const RespSimpleString&) const = default;
};

struct RespError {
    std::string message;

    bool operator==(const RespError&) const = default;
};

struct RespBulkString {
    std::optional<std::string> value;

    bool operator==(const RespBulkString&) const = default;
};

struct RespNullArray {
    bool operator==(const RespNullArray&) const = default;
};

struct RespValue {
    using Array = std::vector<RespValue>;
    using Data = std::variant<RespSimpleString, RespError, std::int64_t,
                              RespBulkString, Array, RespNullArray>;

    Data data;

    RespValue() = default;
    RespValue(RespSimpleString value) : data(std::move(value)) {}
    RespValue(RespError value) : data(std::move(value)) {}
    RespValue(std::int64_t value) : data(value) {}
    RespValue(RespBulkString value) : data(std::move(value)) {}
    RespValue(Array value) : data(std::move(value)) {}
    RespValue(RespNullArray value) : data(value) {}

    bool operator==(const RespValue&) const = default;
};

using Command = std::vector<std::string>;

}  // namespace miniredis::protocol
