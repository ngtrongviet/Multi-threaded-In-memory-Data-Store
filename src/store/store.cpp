#include "store/store.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace coreshard::store {

Value* Store::find(std::string_view key, std::int64_t now_ms) {
  const auto it = table_.find(key);
  if (it == table_.end()) {
    return nullptr;
  }
  if (expired(it->second.expire_at_ms, now_ms)) {
    table_.erase(it);  // lazy expiry: the first access after the deadline deletes the key
    return nullptr;
  }
  return &it->second;
}

Value& Store::insert_or_assign(std::string_view key, Value value) {
  if (const auto it = table_.find(key); it != table_.end()) {
    it->second = std::move(value);  // keeps the node and the key's string
    return it->second;
  }
  return table_.emplace(std::string(key), std::move(value)).first->second;
}

bool Store::erase(std::string_view key, std::int64_t now_ms) {
  const auto it = table_.find(key);
  if (it == table_.end()) {
    return false;
  }
  const bool live = !expired(it->second.expire_at_ms, now_ms);
  table_.erase(it);
  return live;
}

}  // namespace coreshard::store
