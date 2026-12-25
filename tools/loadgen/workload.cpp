#include "loadgen/workload.h"

#include <array>
#include <charconv>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace coreshard::loadgen {
namespace {

void append_decimal(std::string& out, std::uint64_t value) {
  std::array<char, 24> digits{};
  const auto [end, ec] = std::to_chars(digits.data(), digits.data() + digits.size(), value);
  (void)ec;  // 24 characters always hold a 64-bit value
  out.append(digits.data(), end);
}

// One bulk string: $<length>\r\n<bytes>\r\n.
void append_bulk(std::string& out, std::string_view bytes) {
  out += '$';
  append_decimal(out, bytes.size());
  out += "\r\n";
  out += bytes;
  out += "\r\n";
}

unsigned parse_weight(std::string_view text) {
  unsigned value = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc() || end != text.data() + text.size() || text.empty()) {
    throw std::invalid_argument("not a weight: " + std::string(text));
  }
  return value;
}

}  // namespace

Mix parse_mix(std::string_view text) {
  Mix mix;
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    const std::string_view item = text.substr(0, comma);
    text = comma == std::string_view::npos ? std::string_view() : text.substr(comma + 1);
    const std::size_t colon = item.find(':');
    if (colon == std::string_view::npos) {
      throw std::invalid_argument("expected command:weight, got " + std::string(item));
    }
    const std::string_view name = item.substr(0, colon);
    const unsigned weight = parse_weight(item.substr(colon + 1));
    if (name == "get") {
      mix.get = weight;
    } else if (name == "set") {
      mix.set = weight;
    } else if (name == "mget") {
      mix.mget = weight;
    } else {
      throw std::invalid_argument("unknown command in the mix: " + std::string(name));
    }
  }
  if (mix.total() == 0) {
    throw std::invalid_argument("the mix has no weight");
  }
  return mix;
}

Workload::Workload(WorkloadSpec spec) : spec_(std::move(spec)), value_(spec_.value_size, 'x') {
  if (spec_.keys.count == 0) {
    throw std::invalid_argument("the key space is empty");
  }
  if (spec_.mix.total() == 0) {
    throw std::invalid_argument("the mix has no weight");
  }
  if (spec_.mix.mget > 0 && spec_.mix.mget_keys == 0) {
    throw std::invalid_argument("MGET needs at least one key");
  }
  if (spec_.distribution == Distribution::Zipf) {
    zipf_ = std::make_unique<const Zipfian>(spec_.keys.count, spec_.zipf_theta);
  }
}

std::uint64_t Workload::next_key(Rng& rng) const noexcept {
  const std::uint64_t rank = zipf_ != nullptr ? zipf_->next(rng) : rng.below(spec_.keys.count);
  return spec_.keys.first + rank;
}

void Workload::append_key(std::string& out, std::uint64_t id) const {
  std::array<char, 24> digits{};
  const auto [end, ec] = std::to_chars(digits.data(), digits.data() + digits.size(), id);
  (void)ec;
  const auto id_length = static_cast<std::size_t>(end - digits.data());
  out += '$';
  append_decimal(out, spec_.keys.prefix.size() + id_length);
  out += "\r\n";
  out += spec_.keys.prefix;
  out.append(digits.data(), id_length);
  out += "\r\n";
}

void Workload::append_request(std::string& out, Rng& rng) const {
  const Mix& mix = spec_.mix;
  const auto pick = static_cast<unsigned>(rng.below(mix.total()));
  if (pick < mix.get) {
    out += "*2\r\n$3\r\nGET\r\n";
    append_key(out, next_key(rng));
  } else if (pick < mix.get + mix.set) {
    out += "*3\r\n$3\r\nSET\r\n";
    append_key(out, next_key(rng));
    append_bulk(out, value_);
  } else {
    out += '*';
    append_decimal(out, std::uint64_t{mix.mget_keys} + 1);
    out += "\r\n$4\r\nMGET\r\n";
    for (unsigned i = 0; i < mix.mget_keys; ++i) {
      append_key(out, next_key(rng));
    }
  }
}

void Workload::append_set(std::string& out, std::uint64_t id) const {
  out += "*3\r\n$3\r\nSET\r\n";
  append_key(out, id);
  append_bulk(out, value_);
}

}  // namespace coreshard::loadgen
