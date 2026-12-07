#include "protocol/resp_encoder.h"

#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace miniredis::protocol {
namespace {

void EncodeValue(const RespValue& value, std::string& output);

void AppendLine(std::string_view prefix, std::string_view value,
                std::string& output) {
    if (value.find('\r') != std::string_view::npos ||
        value.find('\n') != std::string_view::npos) {
        throw std::invalid_argument("RESP line values cannot contain CR or LF.");
    }
    output.append(prefix);
    output.append(value);
    output.append("\r\n");
}

void EncodeBulkString(const RespBulkString& bulk_string, std::string& output) {
    if (!bulk_string.value.has_value()) {
        output.append("$-1\r\n");
        return;
    }

    output.push_back('$');
    output.append(std::to_string(bulk_string.value->size()));
    output.append("\r\n");
    output.append(*bulk_string.value);
    output.append("\r\n");
}

void EncodeValue(const RespValue& value, std::string& output) {
    std::visit(
        [&output](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, RespSimpleString>) {
                AppendLine("+", item.value, output);
            } else if constexpr (std::is_same_v<T, RespError>) {
                AppendLine("-", item.message, output);
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                output.push_back(':');
                output.append(std::to_string(item));
                output.append("\r\n");
            } else if constexpr (std::is_same_v<T, RespBulkString>) {
                EncodeBulkString(item, output);
            } else if constexpr (std::is_same_v<T, RespValue::Array>) {
                output.push_back('*');
                output.append(std::to_string(item.size()));
                output.append("\r\n");
                for (const RespValue& element : item) {
                    EncodeValue(element, output);
                }
            } else if constexpr (std::is_same_v<T, RespNullArray>) {
                output.append("*-1\r\n");
            }
        },
        value.data);
}

}  // namespace

std::string RESPEncoder::Encode(const RespValue& value) const {
    std::string output;
    EncodeValue(value, output);
    return output;
}

}  // namespace miniredis::protocol
