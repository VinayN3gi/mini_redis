#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace miniredis::database {

class HashStore {
public:
    void Set(std::string key, std::string value);
    [[nodiscard]] std::optional<std::string> Get(std::string_view key) const;
    [[nodiscard]] bool Delete(std::string_view key);
    [[nodiscard]] bool Exists(std::string_view key) const;
    [[nodiscard]] std::size_t Size() const noexcept;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> Entries()
        const;
    void Clear() noexcept;

private:
    std::unordered_map<std::string, std::string> values_;
};

}  // namespace miniredis::database
