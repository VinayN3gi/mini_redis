#include "database/command_executor.h"
#include "protocol/resp_types.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>

namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        path_ = std::filesystem::temp_directory_path() /
                ("miniredis-save-command-" +
                 std::to_string(std::chrono::steady_clock::now()
                                    .time_since_epoch()
                                    .count()));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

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

TEST_F(CommandExecutorTest, ExpiresKeysAndReportsTtlValues) {
    Run({"SET", "seconds", "value"});
    Run({"SET", "milliseconds", "value"});

    EXPECT_EQ(std::get<std::int64_t>(Run({"EXPIRE", "seconds", "30"}).data), 1);
    EXPECT_EQ(
        std::get<std::int64_t>(Run({"PEXPIRE", "milliseconds", "30000"}).data),
        1);
    EXPECT_GT(std::get<std::int64_t>(Run({"TTL", "seconds"}).data), 0);
    EXPECT_GT(std::get<std::int64_t>(Run({"PTTL", "milliseconds"}).data), 0);
    EXPECT_EQ(std::get<std::int64_t>(Run({"TTL", "missing"}).data), -2);
    EXPECT_EQ(std::get<std::int64_t>(Run({"PTTL", "missing"}).data), -2);
    const auto ttl = std::get<std::int64_t>(Run({"TTL", "seconds"}).data);
    EXPECT_GE(ttl, 29);
    EXPECT_LE(ttl, 30);
}

TEST_F(CommandExecutorTest, PersistsAndExpiresKeys) {
    Run({"SET", "key", "value", "PX", "30000"});

    EXPECT_EQ(std::get<std::int64_t>(Run({"PERSIST", "key"}).data), 1);
    EXPECT_EQ(std::get<std::int64_t>(Run({"TTL", "key"}).data), -1);
    EXPECT_EQ(std::get<std::int64_t>(Run({"PERSIST", "key"}).data), 0);
    EXPECT_EQ(std::get<std::int64_t>(Run({"EXPIRE", "key", "0"}).data), 1);
    EXPECT_EQ(std::get<std::int64_t>(Run({"TTL", "key"}).data), -2);
    EXPECT_EQ(std::get<std::int64_t>(Run({"DEL", "key"}).data), 0);
}

TEST_F(CommandExecutorTest, SupportsSetExpirationOptionsAndClearsOldTtl) {
    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                  Run({"SET", "key", "first", "EX", "30"}).data)
                  .value,
              "OK");
    EXPECT_GT(std::get<std::int64_t>(Run({"PTTL", "key"}).data), 0);
    EXPECT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                  Run({"SET", "key", "second", "PX", "30000"}).data)
                  .value,
              "OK");
    const auto remaining = std::get<std::int64_t>(Run({"PTTL", "key"}).data);
    EXPECT_GT(remaining, 29900);
    EXPECT_LE(remaining, 30000);
    Run({"SET", "key", "persistent"});
    EXPECT_EQ(std::get<std::int64_t>(Run({"TTL", "key"}).data), -1);
    EXPECT_EQ(std::get<miniredis::protocol::RespBulkString>(
                  Run({"GET", "key"}).data)
                  .value,
              "persistent");
}

TEST_F(CommandExecutorTest, RejectsInvalidExpirationArgumentsAndSetOptions) {
    Run({"SET", "key", "value"});
    const auto invalid_expire = Run({"EXPIRE", "key", "later"});
    const auto invalid_pexpire =
        Run({"PEXPIRE", "key", "9223372036854775807"});
    const auto invalid_set_duration = Run({"SET", "key", "value", "PX", "0"});
    const auto conflicting_options =
        Run({"SET", "key", "value", "EX", "2", "PX", "2000"});
    const auto missing_set_option_value = Run({"SET", "key", "value", "EX"});

    EXPECT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        invalid_expire.data));
    EXPECT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        invalid_pexpire.data));
    EXPECT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        invalid_set_duration.data));
    EXPECT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        conflicting_options.data));
    EXPECT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        missing_set_option_value.data));
}

TEST_F(CommandExecutorTest, SaveRequiresSnapshotConfiguration) {
    const auto result = Run({"SAVE"});

    ASSERT_TRUE(
        std::holds_alternative<miniredis::protocol::RespError>(result.data));
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(result.data).message,
              "ERR snapshot failed: Snapshots are not enabled.");
}

TEST(CommandExecutorSnapshotTest, SaveCreatesSnapshotSynchronously) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "dump.rdb";
    miniredis::database::Database database(
        std::chrono::milliseconds{5}, nullptr,
        std::make_unique<miniredis::storage::SnapshotStore>(path));
    miniredis::database::CommandExecutor executor(database);
    database.Set("key", "value");

    const auto result = executor.Execute({"SAVE"});

    ASSERT_TRUE(std::holds_alternative<
                miniredis::protocol::RespSimpleString>(result.data));
    EXPECT_EQ(
        std::get<miniredis::protocol::RespSimpleString>(result.data).value,
        "OK");
    EXPECT_TRUE(std::filesystem::exists(path));
    database.Shutdown();
}

}  // namespace
