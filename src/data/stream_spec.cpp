/**
 * @file stream_spec.cpp
 * @brief Implementation of the stream declaration types.
 */

#include "trossen_sdk/data/stream_spec.hpp"

#include <array>

#include "trossen_sdk/utils/enum_names.hpp"

namespace trossen::data {

namespace {

using trossen::utils::EnumName;
using trossen::utils::read_name;
using trossen::utils::write_name;

/// @brief Each StreamRole and its name in config and recording metadata.
constexpr std::array<EnumName<StreamRole>, 4> kStreamRoleNames{{
  {StreamRole::kAction, "action"},
  {StreamRole::kObservation, "observation"},
  {StreamRole::kActionAndObservation, "action_and_observation"},
  {StreamRole::kRecordOnly, "record_only"},
}};

/// @brief Each PixelFormat and its name in config and recording metadata.
constexpr std::array<EnumName<PixelFormat>, 3> kPixelFormatNames{{
  {PixelFormat::kBgr8, "bgr8"},
  {PixelFormat::kRgb8, "rgb8"},
  {PixelFormat::kDepth16, "depth16"},
}};

}  // namespace

void to_json(nlohmann::json& j, StreamRole role) {
  write_name(j, kStreamRoleNames, role, "stream role");
}

void from_json(const nlohmann::json& j, StreamRole& role) {
  read_name(j, kStreamRoleNames, role, "stream role");
}

void to_json(nlohmann::json& j, PixelFormat format) {
  write_name(j, kPixelFormatNames, format, "pixel format");
}

void from_json(const nlohmann::json& j, PixelFormat& format) {
  read_name(j, kPixelFormatNames, format, "pixel format");
}

}  // namespace trossen::data
