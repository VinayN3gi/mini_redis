#include "database/database.h"

#include <utility>

namespace miniredis::database {

void Database::Set(std::string key, std::string value) {
    store_.Set(std::move(key), std::move(value));
}

std::optional<std::string> Database::Get(std::string_view key) const {
    return store_.Get(key);
}

bool Database::Delete(std::string_view key) {
    return store_.Delete(key);
}

bool Database::Exists(std::string_view key) const {
    return store_.Exists(key);
}

std::size_t Database::Size() const noexcept {
    return store_.Size();
}

void Database::Clear() noexcept {
    store_.Clear();
}

}  // namespace miniredis::database
