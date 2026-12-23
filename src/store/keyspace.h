// What the command handlers see of the data: the verbs of Store, and nothing about how the keys
// are stored or who else can reach them. A single Store implements it, and so do locked mode's
// striped store, through a guard that holds the locks for one command (striped_store.h), and sn
// mode's shard keyspace. The handlers don't change when that does: the command table's key
// positions decide which keys a command may touch (spec M1 task 5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "store/dict.h"

namespace coreshard::store {

class Keyspace {
 public:
  // The entry of `key` if it's live at `now_ms`, else nullptr. Expired keys are deleted on the
  // way (lazy expiry). The entry stays where it is until its key is removed: a growing table
  // relinks entries but never moves them.
  [[nodiscard]] virtual Entry* find(std::string_view key, std::int64_t now_ms) = 0;

  // Sets `key` to `value` with the given expiry time (kNoExpiry for none), replacing the bytes and
  // expiry time it had, as SET does.
  virtual Entry& insert_or_assign(std::string_view key, std::string value,
                                  std::int64_t expire_at_ms) = 0;

  // Gives a live key a new expiry time, or none with kNoExpiry (EXPIRE, PERSIST). The only way to
  // change one: the keyspace keeps its expiry heap in step.
  virtual void set_expiry(Entry& entry, std::int64_t expire_at_ms) = 0;

  // Removes `key`. True if it was live at `now_ms`; an expired key is removed but reported as
  // missing, as DEL does.
  virtual bool erase(std::string_view key, std::int64_t now_ms) = 0;

  // Keys held, including expired ones that neither an access nor active expiry has reached yet
  // (Redis's DBSIZE counts those too).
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
