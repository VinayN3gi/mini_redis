#pragma once

#include "database/hash_store.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace miniredis::database {

class Database {
public:
    void Set(std::string key, std::string value);
    [[nodiscard]] std::optional<std::string> Get(std::string_view key) const;
    [[nodiscard]] bool Delete(std::string_view key);
    [[nodiscard]] bool Exists(std::string_view key) const;
    [[nodiscard]] std::size_t Size() const noexcept;
    void Clear() noexcept;

private:
    HashStore store_;
};

}  // namespace miniredis::database
