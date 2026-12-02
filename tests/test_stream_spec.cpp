/**
 * @file test_stream_spec.cpp
 * @brief Unit tests for the stream declaration types and their JSON form.
 */

#include <stdexcept>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

#include "trossen_sdk/data/stream_spec.hpp"

using trossen::data::PixelFormat;
using trossen::data::StreamRole;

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
