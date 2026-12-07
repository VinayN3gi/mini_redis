#include "database/command_executor.h"
#include "protocol/resp_types.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <string>

namespace {

class CommandExecutorTest : public testing::Test {
protected:
    CommandExecutorTest() : executor_(database_) {}

    miniredis::protocol::RespValue
    Run(std::initializer_list<std::string> command) {
        return executor_.Execute(miniredis::protocol::Command(command));
    }

    miniredis::database::Database database_;
    miniredis::database::CommandExecutor executor_;
};

TEST_F(CommandExecutorTest, ExecutesSetAndGet) {
    const auto set_result = Run({"SET", "name", "Vinay"});

    ASSERT_TRUE(std::holds_alternative<miniredis::protocol::RespSimpleString>(
        set_result.data));
    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(set_result.data).value,
              "OK");

    const auto get_result = Run({"GET", "name"});
    ASSERT_TRUE(std::holds_alternative<miniredis::protocol::RespBulkString>(
        get_result.data));
    EXPECT_EQ(std::get<miniredis::protocol::RespBulkString>(get_result.data).value,
              "Vinay");
}

TEST_F(CommandExecutorTest, MissingGetReturnsNullBulkString) {
    const auto result = Run({"GET", "missing"});

    ASSERT_TRUE(std::holds_alternative<miniredis::protocol::RespBulkString>(
        result.data));
    EXPECT_FALSE(
        std::get<miniredis::protocol::RespBulkString>(result.data).value.has_value());
}

TEST_F(CommandExecutorTest, DeletesOnlyExistingKeysOnce) {
    Run({"SET", "first", "1"});
    Run({"SET", "second", "2"});

    const auto result = Run({"DEL", "first", "first", "missing", "second"});

    ASSERT_TRUE(std::holds_alternative<std::int64_t>(result.data));
    EXPECT_EQ(std::get<std::int64_t>(result.data), 2);
}

TEST_F(CommandExecutorTest, ExistsCountsRepeatedExistingArguments) {
    Run({"SET", "present", "value"});

    const auto result = Run({"EXISTS", "present", "missing", "present"});

    ASSERT_TRUE(std::holds_alternative<std::int64_t>(result.data));
    EXPECT_EQ(std::get<std::int64_t>(result.data), 2);
}

TEST_F(CommandExecutorTest, TypeReportsStringOrNone) {
    Run({"SET", "present", "value"});

    const auto present = Run({"TYPE", "present"});
    const auto missing = Run({"TYPE", "missing"});

    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(present.data).value,
              "string");
    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(missing.data).value,
              "none");
}

TEST_F(CommandExecutorTest, ReportsSizeAndFlushesDatabase) {
    Run({"SET", "first", "1"});
    Run({"SET", "second", "2"});

    const auto size = Run({"DBSIZE"});
    ASSERT_TRUE(std::holds_alternative<std::int64_t>(size.data));
    EXPECT_EQ(std::get<std::int64_t>(size.data), 2);

    const auto flushed = Run({"FLUSHDB"});
    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(flushed.data).value,
              "OK");
    EXPECT_EQ(std::get<std::int64_t>(Run({"DBSIZE"}).data), 0);
}

TEST_F(CommandExecutorTest, PingReturnsPongOrBulkMessage) {
    const auto ping = Run({"PING"});
    const auto message = Run({"PING", "hello"});

    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(ping.data).value,
              "PONG");
    EXPECT_EQ(std::get<miniredis::protocol::RespBulkString>(message.data).value,
              "hello");
}

TEST_F(CommandExecutorTest, MatchesCommandNamesCaseInsensitively) {
    const auto set = Run({"set", "name", "Vinay"});
    const auto get = Run({"gEt", "name"});

    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(set.data).value,
              "OK");
    EXPECT_EQ(std::get<miniredis::protocol::RespBulkString>(get.data).value,
              "Vinay");
}

TEST_F(CommandExecutorTest, ReturnsErrorForUnknownCommand) {
    const auto result = Run({"NOTACOMMAND"});

    ASSERT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        result.data));
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(result.data).message,
              "ERR unknown command");
}

TEST_F(CommandExecutorTest, ValidatesArgumentCountsAndUnsupportedOptions) {
    const auto missing_set_value = Run({"SET", "key"});
    const auto extra_get_argument = Run({"GET", "key", "extra"});
    const auto set_option = Run({"SET", "key", "value", "NX"});
    const auto flush_option = Run({"FLUSHDB", "ASYNC"});

    EXPECT_EQ(std::get<miniredis::protocol::RespError>(missing_set_value.data)
                  .message,
              "ERR wrong number of arguments for 'set' command");
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(extra_get_argument.data)
                  .message,
              "ERR wrong number of arguments for 'get' command");
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(set_option.data).message,
              "ERR syntax error");
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(flush_option.data).message,
              "ERR syntax error");
}

}  // namespace
