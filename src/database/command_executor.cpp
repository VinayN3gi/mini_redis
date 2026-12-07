#include "database/command_executor.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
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

}  // namespace

CommandExecutor::CommandExecutor(Database& database) : database_(database) {}

protocol::RespValue CommandExecutor::Execute(
    const protocol::Command& command) const {
    if (command.empty()) {
        return Error("ERR empty command");
    }

    const std::string name = NormalizeCommandName(command.front());
    if (name == "SET") {
        if (command.size() < 3) {
            return WrongArgumentCount(command.front());
        }
        if (command.size() > 3) {
            return Error("ERR syntax error");
        }
        database_.Set(command[1], command[2]);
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

    if (name == "PING") {
        if (command.size() == 1) {
            return SimpleString("PONG");
        }
        if (command.size() == 2) {
            return protocol::RespBulkString{command[1]};
        }
        return WrongArgumentCount(command.front());
    }

    return Error("ERR unknown command");
}

}  // namespace miniredis::database
