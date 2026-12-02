/**
 * @file test_stream_layout.cpp
 * @brief Unit tests for the stream layout, its builder and its JSON form.
 */

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

#include "trossen_sdk/data/stream_layout.hpp"
#include "trossen_sdk/data/stream_spec.hpp"

using trossen::data::ImageStreamSpec;
using trossen::data::PixelFormat;
using trossen::data::StreamLayout;
using trossen::data::StreamLayoutBuilder;
using trossen::data::StreamRole;
using trossen::data::StreamSpec;
using trossen::data::VectorStreamSpec;

namespace {

/// @brief Two joint names, the shape of every arm stream in these tests.
const std::vector<std::string> kPositionNames{"joint_0.pos", "joint_1.pos"};

/**
 * @brief A vector stream at 30 Hz.
 *
 * @param id The stream id.
 * @param role The stream's role.
 * @param names The element names.
 * @return The stream.
 */
StreamSpec vector_stream(const std::string& id, StreamRole role, std::vector<std::string> names) {
  return VectorStreamSpec{id, 30.0, role, std::move(names)};
}

/**
 * @brief A 640x480 color image stream "color" at 30 Hz.
 *
 * @param name The image feature name.
 * @return The stream.
 */
StreamSpec color_stream(const std::string& name) {
  return ImageStreamSpec{"color", 30.0, StreamRole::kObservation, name,
                         640,     480,  PixelFormat::kBgr8};
}

/**
 * @brief A Solo AI: leader and follower arms (position, velocity) and one camera.
 *
 * @return The builder holding the Solo streams.
 */
StreamLayoutBuilder solo() {
  StreamLayoutBuilder builder;
  builder.add("leader", vector_stream("position", StreamRole::kAction, kPositionNames));
  builder.add("leader",
              vector_stream("velocity", StreamRole::kRecordOnly, {"joint_0.vel", "joint_1.vel"}));
  builder.add("follower", vector_stream("position", StreamRole::kObservation, kPositionNames));
  builder.add("follower",
              vector_stream("velocity", StreamRole::kRecordOnly, {"joint_0.vel", "joint_1.vel"}));
  builder.add("camera_main", color_stream("camera_main"));
  return builder;
}

/**
 * @brief Add a stream and return why it was refused.
 *
 * @param builder The builder.
 * @param producer_id The producer id.
 * @param spec The stream.
 * @return The `std::invalid_argument` message, or an empty string if the stream was added.
 */
std::string refusal(StreamLayoutBuilder& builder, const std::string& producer_id, StreamSpec spec) {
  try {
    builder.add(producer_id, std::move(spec));
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return {};
}

}  // namespace

// Streams keep the order added, with ids and topics joined from producer and stream.
TEST(StreamLayout, KeepsOrderIdsAndTopics) {
  const auto layout = solo().build();
  std::vector<std::string> ids;
  std::vector<std::string> topics;
  for (const auto& entry : layout->entries()) {
    ids.push_back(entry.id);
    topics.push_back(entry.topic);
  }
  EXPECT_EQ(ids,
            (std::vector<std::string>{"leader/position", "leader/velocity", "follower/position",
                                      "follower/velocity", "camera_main/color"}));
  EXPECT_EQ(topics.front(), "/leader/position");
  EXPECT_EQ(layout->entries().front().producer_id, "leader");
}

// Action and observation columns come from the vector streams with those roles, in order.
TEST(StreamLayout, ActionAndObservationNames) {
  StreamLayoutBuilder builder;
  builder.add("leader", vector_stream("position", StreamRole::kAction, {"leader.pos"}));
  builder.add("follower", vector_stream("position", StreamRole::kObservation, {"follower.pos"}));
  builder.add("follower", vector_stream("velocity", StreamRole::kRecordOnly, {"follower.vel"}));
  builder.add("base",
              vector_stream("velocity", StreamRole::kActionAndObservation, {"linear", "angular"}));
  const auto layout = builder.build();
  EXPECT_EQ(layout->action(), (std::vector<std::string>{"leader.pos", "linear", "angular"}));
  EXPECT_EQ(layout->observation(), (std::vector<std::string>{"follower.pos", "linear", "angular"}));
}

// find returns the stream with that record id, or nullptr.
TEST(StreamLayout, Find) {
  const auto layout = solo().build();
  const auto* entry = layout->find("follower/position");
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->producer_id, "follower");
  EXPECT_EQ(layout->find("follower/effort"), nullptr);
}

// An empty producer id or one with '/' is refused.
TEST(StreamLayoutBuilder, BadProducerIdThrows) {
  StreamLayoutBuilder builder;
  EXPECT_NE(refusal(builder, "", vector_stream("position", StreamRole::kAction, kPositionNames))
              .find("producer '': id is empty"),
            std::string::npos);
  EXPECT_NE(
    refusal(builder, "arm/left", vector_stream("position", StreamRole::kAction, kPositionNames))
      .find("producer 'arm/left': id contains '/'"),
    std::string::npos);
}

// The same stream of the same producer added twice is refused.
TEST(StreamLayoutBuilder, DuplicateStreamThrows) {
  auto builder = solo();
  const auto what =
    refusal(builder, "follower", vector_stream("position", StreamRole::kRecordOnly, {"other.pos"}));
  EXPECT_NE(what.find("stream 'follower/position': declared twice"), std::string::npos) << what;
}

// Two arms with the same action names, such as a Stationary AI without sides, are refused.
TEST(StreamLayoutBuilder, DuplicateActionNameThrows) {
  StreamLayoutBuilder builder;
  builder.add("leader_left", vector_stream("position", StreamRole::kAction, kPositionNames));
  const auto what = refusal(builder, "leader_right",
                            vector_stream("position", StreamRole::kAction, kPositionNames));
  EXPECT_NE(what.find("stream 'leader_right/position': action name 'joint_0.pos' is already "
                      "declared by stream 'leader_left/position'"),
            std::string::npos)
    << what;
}

// Two arms with the same observation names are refused.
TEST(StreamLayoutBuilder, DuplicateObservationNameThrows) {
  StreamLayoutBuilder builder;
  builder.add("follower_left", vector_stream("position", StreamRole::kObservation, kPositionNames));
  const auto what = refusal(builder, "follower_right",
                            vector_stream("position", StreamRole::kObservation, kPositionNames));
  EXPECT_NE(what.find("observation name 'joint_0.pos' is already declared by stream "
                      "'follower_left/position'"),
            std::string::npos)
    << what;
}

// Two cameras with the same image feature name are refused.
TEST(StreamLayoutBuilder, DuplicateImageNameThrows) {
  auto builder = solo();
  const auto what = refusal(builder, "camera_wrist", color_stream("camera_main"));
  EXPECT_NE(what.find("stream 'camera_wrist/color': image name 'camera_main' is already declared "
                      "by stream 'camera_main/color'"),
            std::string::npos)
    << what;
}

// Only observation images claim their feature name, so a record-only camera may repeat one.
TEST(StreamLayoutBuilder, RecordOnlyImageNameNotClaimed) {
  const ImageStreamSpec record_only{"color", 30.0, StreamRole::kRecordOnly, "camera_main",
                                    640,     480,  PixelFormat::kBgr8};
  auto after_observation = solo();
  EXPECT_EQ(refusal(after_observation, "camera_debug", record_only), "");
  StreamLayoutBuilder before_observation;
  before_observation.add("camera_debug", record_only);
  EXPECT_EQ(refusal(before_observation, "camera_main", color_stream("camera_main")), "");
}

// A refused stream adds nothing: none of its names are claimed and it is not in the layout.
TEST(StreamLayoutBuilder, RefusedStreamAddsNothing) {
  StreamLayoutBuilder builder;
  builder.add("follower", vector_stream("position", StreamRole::kObservation, kPositionNames));
  // Its action names are new, but its observation names repeat the follower's.
  EXPECT_FALSE(
    refusal(builder, "base",
            vector_stream("velocity", StreamRole::kActionAndObservation, {"joint_0.pos", "linear"}))
      .empty());
  builder.add("leader", vector_stream("position", StreamRole::kAction, {"linear"}));
  const auto layout = builder.build();
  EXPECT_EQ(layout->find("base/velocity"), nullptr);
  EXPECT_EQ(layout->action(), (std::vector<std::string>{"linear"}));
}

// A layout writes an array of streams in order and reads back equal.
TEST(StreamLayoutJson, RoundTrip) {
  const auto layout = solo().build();
  const nlohmann::json j = *layout;
  ASSERT_TRUE(j.is_array());
  ASSERT_EQ(j.size(), 5U);
  EXPECT_EQ(j[0], (nlohmann::json{{"producer", "leader"},
                                  {"kind", "vector"},
                                  {"id", "position"},
                                  {"rate_hz", 30.0},
                                  {"role", "action"},
                                  {"names", kPositionNames}}));
  EXPECT_EQ(j[4].at("kind"), "image");
  EXPECT_EQ(j.get<StreamLayout>(), *layout);
}

// Reading a layout runs the builder's checks.
TEST(StreamLayoutJson, FromJsonChecksStreams) {
  StreamLayoutBuilder builder;
  builder.add("leader_left", vector_stream("position", StreamRole::kAction, kPositionNames));
  nlohmann::json j = *builder.build();
  nlohmann::json repeated = j[0];
  repeated["producer"] = "leader_right";
  j.push_back(repeated);
  EXPECT_THROW(j.get<StreamLayout>(), std::invalid_argument);
}

// Layouts with the same streams in a different order are not equal.
TEST(StreamLayout, EqualityIsOrderSensitive) {
  StreamLayoutBuilder first;
  first.add("leader", vector_stream("position", StreamRole::kAction, kPositionNames));
  first.add("follower", vector_stream("position", StreamRole::kObservation, kPositionNames));
  StreamLayoutBuilder second;
  second.add("follower", vector_stream("position", StreamRole::kObservation, kPositionNames));
  second.add("leader", vector_stream("position", StreamRole::kAction, kPositionNames));
  EXPECT_EQ(*first.build(), *first.build());
  EXPECT_NE(*first.build(), *second.build());
}
