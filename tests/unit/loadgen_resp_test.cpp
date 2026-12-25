// The load generator's two ends of the protocol: the RESP2 replies it scans (sizes and errors,
// whatever way the bytes arrive) and the requests it writes (byte for byte, keys in range, the
// mix's shares).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "loadgen/reply.h"
#include "loadgen/rng.h"
#include "loadgen/workload.h"

namespace {

using coreshard::loadgen::Distribution;
using coreshard::loadgen::Mix;
using coreshard::loadgen::parse_mix;
using coreshard::loadgen::ProtocolError;
using coreshard::loadgen::Rng;
using coreshard::loadgen::scan_reply;
using coreshard::loadgen::Workload;
using coreshard::loadgen::WorkloadSpec;

// The reply at the start of `in`; a size no reply can have if there is none, so a comparison of
// sizes fails instead of the test reading an empty optional.
coreshard::loadgen::ScannedReply scanned(std::string_view in) {
  return scan_reply(in).value_or(coreshard::loadgen::ScannedReply{.size = std::string_view::npos});
}

struct Sample {
  std::string bytes;
  bool error;
};

// One of every RESP2 reply, nil and empty ones included, plus MGET's shape and a nested array.
const std::vector<Sample>& samples() {
  static const std::vector<Sample> all = {
      {"+OK\r\n", false},
      {"-ERR wrong number of arguments\r\n", true},
      {":1234\r\n", false},
      {":-1\r\n", false},
      {"$5\r\nhello\r\n", false},
      {"$0\r\n\r\n", false},
      {"$-1\r\n", false},
      {std::string("$4\r\na\r\n\0\r\n", 10), false},  // \r\n and \0 inside a value
      {"*-1\r\n", false},
      {"*0\r\n", false},
      {"*3\r\n$1\r\na\r\n$-1\r\n$2\r\nbc\r\n", false},
      {"*2\r\n*1\r\n:1\r\n+x\r\n", false},
  };
  return all;
}

TEST(LoadgenReply, ScansEveryReplyType) {
  for (const Sample& sample : samples()) {
    const auto reply = scanned(sample.bytes);
    EXPECT_EQ(reply.size, sample.bytes.size()) << sample.bytes;
    EXPECT_EQ(reply.error, sample.error) << sample.bytes;
    // A reply followed by the next one's first bytes is still just that reply.
    EXPECT_EQ(scanned(sample.bytes + "+OK").size, sample.bytes.size()) << sample.bytes;
  }
}

TEST(LoadgenReply, AnIncompleteReplyWaitsForMoreBytes) {
  for (const Sample& sample : samples()) {
    for (std::size_t cut = 0; cut < sample.bytes.size(); ++cut) {
      EXPECT_FALSE(scan_reply(std::string_view(sample.bytes).substr(0, cut)).has_value())
          << sample.bytes << " cut at " << cut;
    }
  }
}

// The engine keeps unscanned bytes and scans again after each recv. However the stream is split,
// the same replies come out in the same order.
TEST(LoadgenReply, AStreamSplitAtEveryByteGivesTheSameReplies) {
  std::string stream;
  std::vector<Sample> expected;
  for (int round = 0; round < 3; ++round) {
    for (const Sample& sample : samples()) {
      stream += sample.bytes;
      expected.push_back(sample);
    }
  }
  for (std::size_t split = 0; split <= stream.size(); ++split) {
    std::string buffer;
    std::vector<std::size_t> sizes;
    std::vector<bool> errors;
    for (const std::string_view part :
         {std::string_view(stream).substr(0, split), std::string_view(stream).substr(split)}) {
      buffer += part;
      std::size_t used = 0;
      while (auto reply = scan_reply(std::string_view(buffer).substr(used))) {
        sizes.push_back(reply->size);
        errors.push_back(reply->error);
        used += reply->size;
      }
      buffer.erase(0, used);
    }
    ASSERT_EQ(sizes.size(), expected.size()) << "split at " << split;
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(sizes[i], expected[i].bytes.size());
      EXPECT_EQ(errors[i], expected[i].error);
    }
    EXPECT_TRUE(buffer.empty());
  }
}

TEST(LoadgenReply, BytesThatCantBeRepliesAreProtocolErrors) {
  for (const std::string_view bad : {
           "?what\r\n",       // no such type
           "$abc\r\n",        // a length that isn't a number
           "$-2\r\n",         // a negative length other than nil's -1
           "*-7\r\n",         // the same for arrays
           "$3\r\nabcd\r\n",  // more bytes than the length said
           "+OK\rX",          // \r without \n
           "*1\r\n!\r\n",     // a bad element
       }) {
    EXPECT_THROW((void)scan_reply(bad), ProtocolError) << bad;
  }
  std::string deep;
  for (int i = 0; i < 9; ++i) {
    deep += "*1\r\n";
  }
  deep += ":1\r\n";
  EXPECT_THROW((void)scan_reply(deep), ProtocolError);  // nested deeper than 8
}

TEST(LoadgenWorkload, ParsesMixes) {
  const Mix b = parse_mix("get:95,set:5");
  EXPECT_EQ(b.get, 95U);
  EXPECT_EQ(b.set, 5U);
  EXPECT_EQ(b.mget, 0U);
  const Mix m = parse_mix("mget:100");
  EXPECT_EQ(m.mget, 100U);
  EXPECT_EQ(m.total(), 100U);
  for (const std::string_view bad : {"", "get", "get:", "get:x", "get:-1", "foo:1", "get:0"}) {
    EXPECT_THROW((void)parse_mix(bad), std::invalid_argument) << bad;
  }
}

WorkloadSpec spec_of(Mix mix) {
  WorkloadSpec spec;
  spec.mix = mix;
  spec.keys = {.first = 1, .count = 1000, .prefix = "key:"};
  spec.value_size = 4;
  return spec;
}

TEST(LoadgenWorkload, WritesRequestsAsRespArrays) {
  std::string out;
  Workload(spec_of({.get = 1})).append_set(out, 42);
  EXPECT_EQ(out, "*3\r\n$3\r\nSET\r\n$6\r\nkey:42\r\n$4\r\nxxxx\r\n");

  Rng rng(1);
  const Workload get(spec_of({.get = 1}));
  out.clear();
  get.append_request(out, rng);
  ASSERT_EQ(out.rfind("*2\r\n$3\r\nGET\r\n$", 0), 0U) << out;
  // A request is an array of bulk strings, which is also a valid reply: it must scan whole.
  EXPECT_EQ(scanned(out).size, out.size());

  const Workload set(spec_of({.set = 1}));
  out.clear();
  set.append_request(out, rng);
  ASSERT_EQ(out.rfind("*3\r\n$3\r\nSET\r\n$", 0), 0U) << out;
  EXPECT_TRUE(out.ends_with("\r\n$4\r\nxxxx\r\n")) << out;

  const Workload mget(spec_of({.mget = 1, .mget_keys = 3}));
  out.clear();
  mget.append_request(out, rng);
  ASSERT_EQ(out.rfind("*4\r\n$4\r\nMGET\r\n", 0), 0U) << out;
  EXPECT_EQ(scanned(out).size, out.size());
}

TEST(LoadgenWorkload, KeysStayInTheKeySpace) {
  for (const Distribution distribution : {Distribution::Uniform, Distribution::Zipf}) {
    WorkloadSpec spec = spec_of({.get = 1});
    spec.keys.first = 500;
    spec.distribution = distribution;
    const Workload workload(spec);
    Rng rng(9);
    std::uint64_t lowest = UINT64_MAX;
    std::uint64_t highest = 0;
    for (int i = 0; i < 100'000; ++i) {
      const std::uint64_t key = workload.next_key(rng);
      lowest = std::min(lowest, key);
      highest = std::max(highest, key);
    }
    EXPECT_EQ(lowest, 500U);  // 100,000 draws hit both ends of a 1,000-key space
    EXPECT_EQ(highest, 1499U);
  }
}

TEST(LoadgenWorkload, TheMixSetsEachCommandsShare) {
  const Workload b(spec_of(parse_mix("get:95,set:5")));
  Rng rng(4);
  std::map<std::string, int> commands;
  constexpr int kRequests = 200'000;
  for (int i = 0; i < kRequests; ++i) {
    std::string out;
    b.append_request(out, rng);
    commands[out.substr(out.find("$3\r\n") + 4, 3)] += 1;
  }
  EXPECT_NEAR(commands["GET"], kRequests * 0.95,
              kRequests * 0.005);  // 0.5%: 10 standard deviations
  EXPECT_NEAR(commands["SET"], kRequests * 0.05, kRequests * 0.005);
  EXPECT_EQ(commands.size(), 2U);
}

}  // namespace
