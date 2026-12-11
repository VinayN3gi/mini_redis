#include "database/hash_store.h"

#include <utility>

namespace miniredis::database {

void HashStore::Set(std::string key, std::string value) {
    values_.insert_or_assign(std::move(key), std::move(value));
}

std::optional<std::string> HashStore::Get(std::string_view key) const {
    const auto entry = values_.find(std::string(key));
    if (entry == values_.end()) {
        return std::nullopt;
    }
    return entry->second;
}

bool HashStore::Delete(std::string_view key) {
    return values_.erase(std::string(key)) != 0;
}

bool HashStore::Exists(std::string_view key) const {
    return values_.contains(std::string(key));
}

std::size_t HashStore::Size() const noexcept {
    return values_.size();
}

std::vector<std::pair<std::string, std::string>> HashStore::Entries() const {
    std::vector<std::pair<std::string, std::string>> entries;
    entries.reserve(values_.size());
    for (const auto& [key, value] : values_) {
        entries.emplace_back(key, value);
    }
    return entries;
}

void HashStore::Clear() noexcept {
    values_.clear();
}

}  // namespace miniredis::database
