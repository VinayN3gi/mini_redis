#include "protocol/resp_encoder.h"
#include "protocol/resp_parser.h"
#include "protocol/resp_types.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace {

using miniredis::protocol::RESPEncoder;
using miniredis::protocol::RESPParser;
using miniredis::protocol::RespBulkString;
using miniredis::protocol::RespError;
using miniredis::protocol::RespNullArray;
using miniredis::protocol::RespParseStatus;
using miniredis::protocol::RespParserLimits;
using miniredis::protocol::RespSimpleString;
using miniredis::protocol::RespValue;

TEST(RespParserTest, ParsesSimpleString) {
    const auto result = RESPParser{}.Parse("+OK\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespSimpleString>(result.value.data));
    EXPECT_EQ(std::get<RespSimpleString>(result.value.data).value, "OK");
    EXPECT_EQ(result.bytes_consumed, 5);
}

TEST(RespParserTest, ParsesError) {
    const auto result = RESPParser{}.Parse("-ERR unknown command\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespError>(result.value.data));
    EXPECT_EQ(std::get<RespError>(result.value.data).message, "ERR unknown command");
}

TEST(RespParserTest, ParsesInteger) {
    const auto result = RESPParser{}.Parse(":-42\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<std::int64_t>(result.value.data));
    EXPECT_EQ(std::get<std::int64_t>(result.value.data), -42);
}

TEST(RespParserTest, ParsesBulkString) {
    const auto result = RESPParser{}.Parse("$5\r\nVinay\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespBulkString>(result.value.data));
    ASSERT_TRUE(std::get<RespBulkString>(result.value.data).value.has_value());
    EXPECT_EQ(*std::get<RespBulkString>(result.value.data).value, "Vinay");
}

TEST(RespParserTest, ParsesNullBulkString) {
    const auto result = RESPParser{}.Parse("$-1\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespBulkString>(result.value.data));
    EXPECT_FALSE(std::get<RespBulkString>(result.value.data).value.has_value());
}

TEST(RespParserTest, ParsesCommandArray) {
    const auto result =
        RESPParser{}.Parse("*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$5\r\nVinay\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespValue::Array>(result.value.data));
    const auto& values = std::get<RespValue::Array>(result.value.data);
    ASSERT_EQ(values.size(), 3);
    EXPECT_EQ(std::get<RespBulkString>(values[0].data).value, "SET");
    EXPECT_EQ(std::get<RespBulkString>(values[1].data).value, "name");
    EXPECT_EQ(std::get<RespBulkString>(values[2].data).value, "Vinay");
}

TEST(RespParserTest, ParsesNestedArrays) {
    const auto result = RESPParser{}.Parse("*2\r\n*1\r\n:7\r\n$2\r\nok\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    const auto& outer = std::get<RespValue::Array>(result.value.data);
    ASSERT_EQ(outer.size(), 2);
    const auto& inner = std::get<RespValue::Array>(outer[0].data);
    ASSERT_EQ(inner.size(), 1);
    EXPECT_EQ(std::get<std::int64_t>(inner[0].data), 7);
    EXPECT_EQ(std::get<RespBulkString>(outer[1].data).value, "ok");
}

TEST(RespParserTest, ParsesEmptyArray) {
    const auto result = RESPParser{}.Parse("*0\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    ASSERT_TRUE(std::holds_alternative<RespValue::Array>(result.value.data));
    EXPECT_TRUE(std::get<RespValue::Array>(result.value.data).empty());
}

TEST(RespParserTest, ParsesNullArray) {
    const auto result = RESPParser{}.Parse("*-1\r\n");

    ASSERT_EQ(result.status, RespParseStatus::Complete);
    EXPECT_TRUE(std::holds_alternative<RespNullArray>(result.value.data));
}

TEST(RespParserTest, LeavesFragmentedInputIncomplete) {
    const auto result = RESPParser{}.Parse("*2\r\n$3\r\nGET\r\n$3\r\nke");

    EXPECT_EQ(result.status, RespParseStatus::Incomplete);
    EXPECT_EQ(result.bytes_consumed, 0);
}

TEST(RespParserTest, LeavesIncompleteBulkTerminatorUnconsumed) {
    const auto result = RESPParser{}.Parse("$3\r\nabc\r");

    EXPECT_EQ(result.status, RespParseStatus::Incomplete);
}

TEST(RespParserTest, RejectsInvalidBulkTerminatorAsSoonAsItIsAvailable) {
    const auto result = RESPParser{}.Parse("$1\r\nxZ");

    EXPECT_EQ(result.status, RespParseStatus::Invalid);
}

TEST(RespParserTest, RejectsMalformedMessages) {
    const RESPParser parser;
    for (const std::string input : {"?bad\r\n", ":not-an-int\r\n", "$-2\r\n",
                                    "$3\r\nabcXX", "*-2\r\n"}) {
        EXPECT_EQ(parser.Parse(input).status, RespParseStatus::Invalid) << input;
    }
}

TEST(RespParserTest, RejectsOversizedBulkStringBeforeReadingPayload) {
    RespParserLimits limits;
    limits.max_bulk_string_bytes = 4;

    EXPECT_EQ(RESPParser{limits}.Parse("$5\r\n").status, RespParseStatus::Invalid);
}

TEST(RespParserTest, RejectsOversizedArrayBeforeAllocatingElements) {
    RespParserLimits limits;
    limits.max_array_elements = 2;

    EXPECT_EQ(RESPParser{limits}.Parse("*3\r\n").status, RespParseStatus::Invalid);
}

TEST(RespEncoderTest, EncodesSimpleString) {
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{RespSimpleString{"OK"}}), "+OK\r\n");
}

TEST(RespEncoderTest, EncodesError) {
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{RespError{"ERR unknown command"}}),
              "-ERR unknown command\r\n");
}

TEST(RespEncoderTest, EncodesInteger) {
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{std::int64_t{100}}), ":100\r\n");
}

TEST(RespEncoderTest, EncodesBulkString) {
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{RespBulkString{std::string{"Vinay"}}}),
              "$5\r\nVinay\r\n");
}

TEST(RespEncoderTest, EncodesNullBulkString) {
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{RespBulkString{std::nullopt}}),
              "$-1\r\n");
}

TEST(RespEncoderTest, EncodesArraysAndNullArrays) {
    const RespValue array{RespValue::Array{
        RespValue{RespSimpleString{"OK"}},
        RespValue{std::int64_t{100}},
        RespValue{RespBulkString{std::nullopt}}}};
    EXPECT_EQ(RESPEncoder{}.Encode(array),
              "*3\r\n+OK\r\n:100\r\n$-1\r\n");
    EXPECT_EQ(RESPEncoder{}.Encode(RespValue{RespNullArray{}}), "*-1\r\n");
}

TEST(RespEncoderTest, RejectsNewlinesInSimpleStrings) {
    EXPECT_THROW(
        static_cast<void>(
            RESPEncoder{}.Encode(RespValue{RespSimpleString{"bad\r\nvalue"}})),
        std::invalid_argument);
}

}  // namespace
