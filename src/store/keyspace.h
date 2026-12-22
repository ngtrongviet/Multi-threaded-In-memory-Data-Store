// What the command handlers see of the data: the five verbs of Store, and nothing about how the
// keys are stored or who else can reach them. A single Store implements it, and so does M3's
// striped store, through a guard that holds the locks for one command (striped_store.h). The
// handlers don't change when that does: the command table's key positions decide which keys a
// command may touch (spec M1 task 5), and execute() locks exactly those.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "store/value.h"

namespace coreshard::store {

class Keyspace {
 public:
  // The value of `key` if it's live at `now_ms`, else nullptr. Expired keys are deleted on the
  // way (lazy expiry). The pointer stays valid until the next call that inserts or removes keys.
  [[nodiscard]] virtual Value* find(std::string_view key, std::int64_t now_ms) = 0;

  // Sets `key` to `value`, replacing the bytes and expiry time it had, as SET does.
  virtual Value& insert_or_assign(std::string_view key, Value value) = 0;

  // Removes `key`. True if it was live at `now_ms`; an expired key is removed but reported as
  // missing, as DEL does.
  virtual bool erase(std::string_view key, std::int64_t now_ms) = 0;

  // Keys held, including expired ones no access has reached yet (DBSIZE counts those too).
  [[nodiscard]] virtual std::size_t size() const noexcept = 0;

  virtual void clear() noexcept = 0;

 protected:
  // Nobody deletes a keyspace through this interface, so the destructor needn't be virtual; and
  // only implementations construct, copy or move it.
  Keyspace() = default;
  Keyspace(const Keyspace&) = default;
  Keyspace& operator=(const Keyspace&) = default;
  Keyspace(Keyspace&&) = default;
  Keyspace& operator=(Keyspace&&) = default;
  ~Keyspace() = default;
};

}  // namespace coreshard::store
