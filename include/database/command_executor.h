#pragma once

#include "database/database.h"
#include "protocol/resp_types.h"

namespace miniredis::database {

class CommandExecutor {
public:
    explicit CommandExecutor(Database& database);

    [[nodiscard]] protocol::RespValue Execute(
        const protocol::Command& command) const;

private:
    [[nodiscard]] protocol::RespValue ExecuteCommand(
        const protocol::Command& command) const;

    Database& database_;
};

}  // namespace miniredis::database
