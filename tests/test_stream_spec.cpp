/**
 * @file test_stream_spec.cpp
 * @brief Unit tests for the stream declaration types and their JSON form.
 */

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

#include "trossen_sdk/data/stream_spec.hpp"

using trossen::data::PixelFormat;
using trossen::data::StreamRole;
using trossen::data::VectorStreamSpec;

namespace {

/**
 * @brief Declare a one-element vector stream and return why its shared fields were refused.
 *
 * @param id The stream id.
 * @param rate_hz The stream rate, in hertz.
 * @return The `std::invalid_argument` message, or an empty string if the stream was accepted.
 */
std::string refusal(const std::string& id, double rate_hz) {
  try {
    VectorStreamSpec{id, rate_hz, StreamRole::kObservation, {"joint_0.pos"}};
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return {};
}

/**
 * @brief Declare a vector stream named "position" and return why it was refused.
 *
 * @param names The element names.
 * @return The `std::invalid_argument` message, or an empty string if the stream was accepted.
 */
std::string vector_refusal(std::vector<std::string> names) {
  try {
    VectorStreamSpec{"position", 30.0, StreamRole::kObservation, std::move(names)};
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return {};
}

}  // namespace

// Each role writes its documented name and reads back as itself.
TEST(StreamRoleJson, NamesRoundTrip) {
  const std::pair<StreamRole, std::string> cases[] = {
    {StreamRole::kAction, "action"},
    {StreamRole::kObservation, "observation"},
    {StreamRole::kActionAndObservation, "action_and_observation"},
    {StreamRole::kRecordOnly, "record_only"},
  };
  for (const auto& [role, name] : cases) {
    const nlohmann::json j = role;
    EXPECT_EQ(j, name);
    EXPECT_EQ(j.get<StreamRole>(), role) << name;
  }
}

// A misspelled role is refused, naming it and the valid names.
TEST(StreamRoleJson, UnknownNameThrows) {
  try {
    nlohmann::json("leaderr").get<StreamRole>();
    ADD_FAILURE() << "role 'leaderr' was accepted";
  } catch (const std::invalid_argument& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("unknown stream role 'leaderr'; use one of: action, observation"),
              std::string::npos)
      << what;
  }
}

// Each pixel format writes its documented name and reads back as itself.
TEST(PixelFormatJson, NamesRoundTrip) {
  const std::pair<PixelFormat, std::string> cases[] = {
    {PixelFormat::kBgr8, "bgr8"},
    {PixelFormat::kRgb8, "rgb8"},
    {PixelFormat::kDepth16, "depth16"},
  };
  for (const auto& [format, name] : cases) {
    const nlohmann::json j = format;
    EXPECT_EQ(j, name);
    EXPECT_EQ(j.get<PixelFormat>(), format) << name;
  }
}

// A misspelled pixel format is refused, naming it and the valid names.
TEST(PixelFormatJson, UnknownNameThrows) {
  try {
    nlohmann::json("bgr").get<PixelFormat>();
    ADD_FAILURE() << "pixel format 'bgr' was accepted";
  } catch (const std::invalid_argument& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("unknown pixel format 'bgr'; use one of: bgr8, rgb8, depth16"),
              std::string::npos)
      << what;
  }
}

// An empty id is refused.
TEST(StreamCommon, EmptyIdThrows) {
  const std::string what = refusal("", 30.0);
  EXPECT_NE(what.find("stream '': id is empty"), std::string::npos) << what;
}

// An id with '/' is refused, naming the id.
TEST(StreamCommon, SlashInIdThrows) {
  const std::string what = refusal("pos/ition", 30.0);
  EXPECT_NE(what.find("stream 'pos/ition': id contains '/'"), std::string::npos) << what;
}

// A zero or negative rate is refused, naming the stream.
TEST(StreamCommon, NonPositiveRateThrows) {
  for (const double rate_hz : {0.0, -30.0}) {
    const std::string what = refusal("position", rate_hz);
    EXPECT_NE(what.find("stream 'position': rate_hz is not positive"), std::string::npos)
      << rate_hz << ": " << what;
  }
}

// A valid vector declaration keeps its common fields and names in order.
TEST(VectorStreamSpec, ValidKeepsFields) {
  const VectorStreamSpec spec{"position",
                              30.0,
                              StreamRole::kAction,
                              {"joint_0.pos", "joint_1.pos", "left_carriage_joint.pos"}};
  EXPECT_EQ(spec.id, "position");
  EXPECT_EQ(spec.rate_hz, 30.0);
  EXPECT_EQ(spec.role, StreamRole::kAction);
  EXPECT_EQ(spec.names,
            (std::vector<std::string>{"joint_0.pos", "joint_1.pos", "left_carriage_joint.pos"}));
}

// A vector stream with no names is refused, naming the stream.
TEST(VectorStreamSpec, EmptyNamesThrows) {
  const std::string what = vector_refusal({});
  EXPECT_NE(what.find("stream 'position': names is empty"), std::string::npos) << what;
}

// An empty element name is refused, naming its index.
TEST(VectorStreamSpec, EmptyNameThrows) {
  const std::string what = vector_refusal({"joint_0.pos", ""});
  EXPECT_NE(what.find("stream 'position': name 1 is empty"), std::string::npos) << what;
}

// A repeated element name is refused, naming it.
TEST(VectorStreamSpec, RepeatedNameThrows) {
  const std::string what = vector_refusal({"joint_0.pos", "joint_1.pos", "joint_0.pos"});
  EXPECT_NE(what.find("stream 'position': name 'joint_0.pos' is repeated"), std::string::npos)
    << what;
}

// A vector stream writes its documented keys and reads back with the same fields.
TEST(VectorStreamSpecJson, RoundTrip) {
  const VectorStreamSpec spec{
    "position", 30.0, StreamRole::kAction, {"joint_0.pos", "joint_1.pos"}};
  const nlohmann::json j = spec;
  EXPECT_EQ(j, (nlohmann::json{{"id", "position"},
                               {"rate_hz", 30.0},
                               {"role", "action"},
                               {"names", {"joint_0.pos", "joint_1.pos"}}}));
  const auto back = j.get<VectorStreamSpec>();
  EXPECT_EQ(back.id, spec.id);
  EXPECT_EQ(back.rate_hz, spec.rate_hz);
  EXPECT_EQ(back.role, spec.role);
  EXPECT_EQ(back.names, spec.names);
}

// Reading JSON runs the constructor's checks, so an invalid value is refused, naming the stream.
TEST(VectorStreamSpecJson, InvalidValueThrows) {
  const nlohmann::json j = {
    {"id", "position"}, {"rate_hz", 30.0}, {"role", "action"}, {"names", nlohmann::json::array()}};
  try {
    j.get<VectorStreamSpec>();
    ADD_FAILURE() << "empty names were accepted";
  } catch (const std::invalid_argument& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("stream 'position': names is empty"), std::string::npos) << what;
  }
}

// A missing key is refused.
TEST(VectorStreamSpecJson, MissingKeyThrows) {
  const nlohmann::json j = {{"id", "position"}, {"rate_hz", 30.0}, {"role", "action"}};
  EXPECT_THROW(j.get<VectorStreamSpec>(), nlohmann::json::exception);
}
