#include "database/command_executor.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace miniredis::database {
namespace {

std::string NormalizeCommandName(std::string_view name) {
    std::string normalized(name);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::toupper(character));
                   });
    return normalized;
}

protocol::RespValue SimpleString(std::string value) {
    return protocol::RespSimpleString{std::move(value)};
}

protocol::RespValue Error(std::string message) {
    return protocol::RespError{std::move(message)};
}

protocol::RespValue Integer(std::size_t value) {
    return static_cast<std::int64_t>(value);
}

protocol::RespValue WrongArgumentCount(std::string_view command) {
    std::string normalized(command);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return Error("ERR wrong number of arguments for '" + normalized +
                 "' command");
}

bool ParseInteger(std::string_view value, std::int64_t& result) {
    if (value.empty()) {
        return false;
    }
    const auto [end, error] =
        std::from_chars(value.data(), value.data() + value.size(), result);
    return error == std::errc{} && end == value.data() + value.size();
}

protocol::RespValue InvalidInteger() {
    return Error("ERR value is not an integer or out of range");
}

protocol::RespValue InvalidExpireTime() {
    return Error("ERR invalid expire time");
}

}  // namespace

CommandExecutor::CommandExecutor(Database& database) : database_(database) {}

protocol::RespValue CommandExecutor::Execute(
    const protocol::Command& command) const {
    try {
        return ExecuteCommand(command);
    } catch (const storage::WalError&) {
        return Error("MISCONF MiniRedis is unable to persist writes to the WAL");
    } catch (const storage::SnapshotError& error) {
        return Error("ERR snapshot failed: " + std::string(error.what()));
    } catch (const storage::StorageError&) {
        return Error("MISCONF MiniRedis storage engine is unavailable");
    }
}

protocol::RespValue CommandExecutor::ExecuteCommand(
    const protocol::Command& command) const {
    if (command.empty()) {
        return Error("ERR empty command");
    }

    const std::string name = NormalizeCommandName(command.front());
    if (name == "SET") {
        if (command.size() < 3) {
            return WrongArgumentCount(command.front());
        }
        if (command.size() == 3) {
            database_.Set(command[1], command[2]);
            return SimpleString("OK");
        }
        if (command.size() != 5) {
            return Error("ERR syntax error");
        }
        const std::string option = NormalizeCommandName(command[3]);
        if (option != "EX" && option != "PX") {
            return Error("ERR syntax error");
        }
        std::int64_t duration = 0;
        if (!ParseInteger(command[4], duration)) {
            return InvalidInteger();
        }
        if (duration <= 0 ||
            (option == "EX" &&
             duration > std::numeric_limits<std::int64_t>::max() / 1000)) {
            return Error("ERR invalid expire time in 'set' command");
        }
        if (option == "EX") {
            duration *= 1000;
        }
        if (!database_.Set(command[1], command[2],
                           std::chrono::milliseconds{duration})) {
            return Error("ERR invalid expire time in 'set' command");
        }
        return SimpleString("OK");
    }

    if (name == "GET") {
        if (command.size() != 2) {
            return WrongArgumentCount(command.front());
        }
        return protocol::RespBulkString{database_.Get(command[1])};
    }

    if (name == "DEL") {
        if (command.size() < 2) {
            return WrongArgumentCount(command.front());
        }
        std::size_t deleted = 0;
        for (std::size_t index = 1; index < command.size(); ++index) {
            deleted += database_.Delete(command[index]) ? 1 : 0;
        }
        return Integer(deleted);
    }

    if (name == "EXISTS") {
        if (command.size() < 2) {
            return WrongArgumentCount(command.front());
        }
        std::size_t existing = 0;
        for (std::size_t index = 1; index < command.size(); ++index) {
            existing += database_.Exists(command[index]) ? 1 : 0;
        }
        return Integer(existing);
    }

    if (name == "TYPE") {
        if (command.size() != 2) {
            return WrongArgumentCount(command.front());
        }
        return SimpleString(database_.Exists(command[1]) ? "string" : "none");
    }

    if (name == "DBSIZE") {
        if (command.size() != 1) {
            return WrongArgumentCount(command.front());
        }
        return Integer(database_.Size());
    }

    if (name == "FLUSHDB") {
        if (command.size() != 1) {
            return Error("ERR syntax error");
        }
        database_.Clear();
        return SimpleString("OK");
    }

    if (name == "SAVE") {
        if (command.size() != 1) {
            return WrongArgumentCount(command.front());
        }
        database_.SaveSnapshot();
        return SimpleString("OK");
    }

    if (name == "PING") {
        if (command.size() == 1) {
            return SimpleString("PONG");
        }
        if (command.size() == 2) {
            return protocol::RespBulkString{command[1]};
        }
        return WrongArgumentCount(command.front());
    }

    if (name == "EXPIRE" || name == "PEXPIRE") {
        if (command.size() != 3) {
            return WrongArgumentCount(command.front());
        }
        std::int64_t duration = 0;
        if (!ParseInteger(command[2], duration)) {
            return InvalidInteger();
        }
        if (name == "EXPIRE") {
            if (duration <= 0) {
                duration = 0;
            } else if (duration >
                       std::numeric_limits<std::int64_t>::max() / 1000) {
                return Error("ERR invalid expire time");
            } else {
                duration *= 1000;
            }
        }
        const std::optional<bool> result = database_.Expire(
            command[1], std::chrono::milliseconds{duration});
        if (!result.has_value()) {
            return InvalidExpireTime();
        }
        return static_cast<std::int64_t>(*result ? 1 : 0);
    }

    if (name == "TTL" || name == "PTTL") {
        if (command.size() != 2) {
            return WrongArgumentCount(command.front());
        }
        return name == "TTL"
                   ? database_.TtlSeconds(command[1])
                   : database_.TtlMilliseconds(command[1]);
    }

    if (name == "PERSIST") {
        if (command.size() != 2) {
            return WrongArgumentCount(command.front());
        }
        return static_cast<std::int64_t>(database_.Persist(command[1]) ? 1 : 0);
    }

    return Error("ERR unknown command");
}

}  // namespace miniredis::database
