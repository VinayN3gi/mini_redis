#include "protocol/resp_parser.h"

#include <charconv>
#include <string>
#include <utility>

namespace miniredis::protocol {
namespace {

struct ParseContext {
    std::string_view input;
    const RespParserLimits& limits;
    std::size_t offset{0};
    std::size_t total_array_elements{0};
    std::size_t total_bulk_string_bytes{0};
};

struct LineResult {
    RespParseStatus status{RespParseStatus::Incomplete};
    std::string_view value;
    std::string error;
};

struct ValueResult {
    RespParseStatus status{RespParseStatus::Incomplete};
    RespValue value{RespSimpleString{}};
    std::string error;
};

LineResult ReadLine(ParseContext& context) {
    const std::size_t line_start = context.offset;
    const std::size_t line_end = context.input.find("\r\n", line_start);
    const std::size_t newline = context.input.find('\n', line_start);

    if (newline != std::string_view::npos &&
        (newline == line_start || context.input[newline - 1] != '\r')) {
        return {RespParseStatus::Invalid, {}, "line is not terminated by CRLF"};
    }

    const std::size_t carriage_return = context.input.find('\r', line_start);
    if (carriage_return != std::string_view::npos &&
        carriage_return + 1 < context.input.size() &&
        context.input[carriage_return + 1] != '\n') {
        return {RespParseStatus::Invalid, {}, "invalid CRLF sequence"};
    }

    if (line_end == std::string_view::npos) {
        if (context.input.size() - line_start > context.limits.max_line_bytes ||
            context.input.size() > context.limits.max_message_bytes) {
            return {RespParseStatus::Invalid, {}, "protocol line exceeds size limit"};
        }
        return {};
    }

    if (line_end - line_start > context.limits.max_line_bytes ||
        line_end + 2 > context.limits.max_message_bytes) {
        return {RespParseStatus::Invalid, {}, "protocol line exceeds size limit"};
    }

    const std::string_view line =
        context.input.substr(line_start, line_end - line_start);
    context.offset = line_end + 2;
    return {RespParseStatus::Complete, line, {}};
}

bool ParseSignedInteger(std::string_view text, std::int64_t& value) {
    if (text.empty()) {
        return false;
    }

    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

ValueResult Invalid(std::string message) {
    return {RespParseStatus::Invalid, RespSimpleString{}, std::move(message)};
}

ValueResult Incomplete() {
    return {};
}

ValueResult ParseValue(ParseContext& context, std::size_t depth) {
    if (depth > context.limits.max_nesting_depth) {
        return Invalid("array nesting exceeds size limit");
    }
    if (context.offset >= context.input.size()) {
        return Incomplete();
    }

    const char prefix = context.input[context.offset++];
    if (context.offset > context.limits.max_message_bytes) {
        return Invalid("RESP message exceeds size limit");
    }

    switch (prefix) {
    case '+':
    case '-': {
        LineResult line = ReadLine(context);
        if (line.status != RespParseStatus::Complete) {
            return {line.status, RespSimpleString{}, std::move(line.error)};
        }
        if (prefix == '+') {
            return {RespParseStatus::Complete, RespSimpleString{std::string(line.value)}, {}};
        }
        return {RespParseStatus::Complete, RespError{std::string(line.value)}, {}};
    }
    case ':': {
        LineResult line = ReadLine(context);
        if (line.status != RespParseStatus::Complete) {
            return {line.status, RespSimpleString{}, std::move(line.error)};
        }
        std::int64_t value = 0;
        if (!ParseSignedInteger(line.value, value)) {
            return Invalid("invalid RESP integer");
        }
        return {RespParseStatus::Complete, value, {}};
    }
    case '$': {
        LineResult line = ReadLine(context);
        if (line.status != RespParseStatus::Complete) {
            return {line.status, RespSimpleString{}, std::move(line.error)};
        }

        std::int64_t length = 0;
        if (!ParseSignedInteger(line.value, length)) {
            return Invalid("invalid bulk string length");
        }
        if (length == -1) {
            return {RespParseStatus::Complete, RespBulkString{std::nullopt}, {}};
        }
        if (length < 0 ||
            static_cast<std::uint64_t>(length) >
                context.limits.max_bulk_string_bytes) {
            return Invalid("bulk string length exceeds size limit");
        }

        const auto bulk_length = static_cast<std::size_t>(length);
        if (context.offset > context.limits.max_message_bytes ||
            bulk_length > context.limits.max_message_bytes - context.offset ||
            context.limits.max_message_bytes - context.offset - bulk_length < 2) {
            return Invalid("RESP message exceeds size limit");
        }
        if (bulk_length > context.limits.max_message_bytes -
                              context.total_bulk_string_bytes) {
            return Invalid("total bulk string data exceeds size limit");
        }

        const std::size_t available = context.input.size() - context.offset;
        if (available > bulk_length &&
            context.input[context.offset + bulk_length] != '\r') {
            return Invalid("bulk string is not terminated by CRLF");
        }
        if (available > bulk_length + 1 &&
            context.input[context.offset + bulk_length + 1] != '\n') {
            return Invalid("bulk string is not terminated by CRLF");
        }
        if (available < bulk_length || available - bulk_length < 2) {
            return Incomplete();
        }
        if (context.input[context.offset + bulk_length] != '\r' ||
            context.input[context.offset + bulk_length + 1] != '\n') {
            return Invalid("bulk string is not terminated by CRLF");
        }

        std::string value(context.input.substr(context.offset, bulk_length));
        context.offset += bulk_length + 2;
        context.total_bulk_string_bytes += bulk_length;
        return {RespParseStatus::Complete, RespBulkString{std::move(value)}, {}};
    }
    case '*': {
        LineResult line = ReadLine(context);
        if (line.status != RespParseStatus::Complete) {
            return {line.status, RespSimpleString{}, std::move(line.error)};
        }

        std::int64_t count = 0;
        if (!ParseSignedInteger(line.value, count)) {
            return Invalid("invalid array length");
        }
        if (count == -1) {
            return {RespParseStatus::Complete, RespNullArray{}, {}};
        }
        if (count < 0 ||
            static_cast<std::uint64_t>(count) > context.limits.max_array_elements) {
            return Invalid("array length exceeds size limit");
        }

        const auto element_count = static_cast<std::size_t>(count);
        if (element_count > context.limits.max_total_array_elements -
                                context.total_array_elements) {
            return Invalid("total array element count exceeds size limit");
        }
        context.total_array_elements += element_count;

        RespValue::Array values;
        for (std::size_t index = 0; index < element_count; ++index) {
            ValueResult child = ParseValue(context, depth + 1);
            if (child.status != RespParseStatus::Complete) {
                return child;
            }
            values.push_back(std::move(child.value));
        }
        return {RespParseStatus::Complete, std::move(values), {}};
    }
    default:
        return Invalid("unsupported RESP type prefix");
    }
}

}  // namespace

RESPParser::RESPParser(RespParserLimits limits) : limits_(limits) {}

RespParseResult RESPParser::Parse(std::string_view input) const {
    ParseContext context{input, limits_};
    ValueResult parsed = ParseValue(context, 0);

    RespParseResult result;
    result.status = parsed.status;
    result.value = std::move(parsed.value);
    result.error = std::move(parsed.error);
    if (parsed.status == RespParseStatus::Complete) {
        result.bytes_consumed = context.offset;
    }
    return result;
}

}  // namespace miniredis::protocol
