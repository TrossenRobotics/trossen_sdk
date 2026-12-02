/**
 * @file test_stream_handle.cpp
 * @brief Unit tests for the stream handles.
 */

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/data/stream_handle.hpp"
#include "trossen_sdk/data/stream_spec.hpp"
#include "trossen_sdk/data/timestamp.hpp"

using trossen::data::StreamRole;
using trossen::data::Timestamp;
using trossen::data::VectorStreamHandle;
using trossen::data::VectorStreamSpec;

namespace {

/**
 * @brief The handle of a two-joint position stream of producer "leader_left".
 *
 * @return The handle.
 */
VectorStreamHandle position_handle() {
  return VectorStreamHandle{
    "leader_left",
    VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_0.pos", "joint_1.pos"}}};
}

/**
 * @brief A timestamp with distinct monotonic and realtime values.
 *
 * @return The timestamp.
 */
Timestamp sample_time() {
  Timestamp ts;
  ts.monotonic = {100, 500'000'000};
  ts.realtime = {1'730'000'000, 250'000'000};
  return ts;
}

}  // namespace

// The handle's id joins the producer id and the stream id, and it keeps the spec.
TEST(VectorStreamHandle, IdAndSpec) {
  const auto handle = position_handle();
  EXPECT_EQ(handle.id(), "leader_left/position");
  EXPECT_EQ(handle.spec().names, (std::vector<std::string>{"joint_0.pos", "joint_1.pos"}));
}

// A record carries the stream id, the first sequence number, the time and the values.
TEST(VectorStreamHandle, MakeFillsRecord) {
  auto handle = position_handle();
  const std::vector<float> values{0.1F, -0.2F};
  const auto record = handle.make(sample_time(), values);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->id, "leader_left/position");
  EXPECT_EQ(record->seq, 0U);
  EXPECT_EQ(record->ts.monotonic.sec, 100);
  EXPECT_EQ(record->ts.monotonic.nsec, 500'000'000U);
  EXPECT_EQ(record->ts.realtime.sec, 1'730'000'000);
  EXPECT_EQ(record->ts.realtime.nsec, 250'000'000U);
  EXPECT_EQ(record->values, values);
}

// Each record gets the next sequence number.
TEST(VectorStreamHandle, SeqCountsUp) {
  auto handle = position_handle();
  const std::vector<float> values{0.1F, -0.2F};
  for (uint64_t expected = 0; expected < 3; ++expected) {
    EXPECT_EQ(handle.make(sample_time(), values)->seq, expected);
  }
}

// A sample with the wrong number of values is refused, naming the stream and both counts.
TEST(VectorStreamHandle, WrongWidthThrows) {
  auto handle = position_handle();
  for (const std::vector<float>& values :
       {std::vector<float>{0.1F}, std::vector<float>{0.1F, -0.2F, 0.3F}}) {
    try {
      handle.make(sample_time(), values);
      ADD_FAILURE() << values.size() << " values were accepted";
    } catch (const std::runtime_error& e) {
      const std::string what = e.what();
      EXPECT_NE(what.find("stream 'leader_left/position': got " + std::to_string(values.size()) +
                          " values, declared 2 names"),
                std::string::npos)
        << what;
    }
  }
}

// A refused sample uses no sequence number.
TEST(VectorStreamHandle, RefusedSampleKeepsSeq) {
  auto handle = position_handle();
  EXPECT_THROW(handle.make(sample_time(), std::vector<float>{0.1F}), std::runtime_error);
  EXPECT_EQ(handle.make(sample_time(), std::vector<float>{0.1F, -0.2F})->seq, 0U);
}
