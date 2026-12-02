/**
 * @file stream_spec.cpp
 * @brief Implementation of the stream declaration types.
 */

#include "trossen_sdk/data/stream_spec.hpp"

#include <array>
#include <cstddef>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

StreamCommon::StreamCommon(std::string id, double rate_hz, StreamRole role)
    : id{std::move(id)}, rate_hz{rate_hz}, role{role} {
  if (this->id.empty()) {
    throw std::invalid_argument("stream '': id is empty; name the stream, such as \"position\"");
  }
  if (this->id.find('/') != std::string::npos) {
    throw std::invalid_argument("stream '" + this->id +
                                "': id contains '/'; use a name without '/', such as \"position\"");
  }
  if (this->rate_hz <= 0.0) {
    throw std::invalid_argument("stream '" + this->id +
                                "': rate_hz is not positive; set the producer's rate above 0");
  }
}

VectorStreamSpec::VectorStreamSpec(std::string id, double rate_hz, StreamRole role,
                                   std::vector<std::string> names)
    : StreamCommon{std::move(id), rate_hz, role}, names{std::move(names)} {
  if (this->names.empty()) {
    throw std::invalid_argument("stream '" + this->id +
                                "': names is empty; declare one name per vector element");
  }
  std::set<std::string_view> seen;
  for (std::size_t i = 0; i < this->names.size(); ++i) {
    const auto& name = this->names[i];
    if (name.empty()) {
      throw std::invalid_argument("stream '" + this->id + "': name " + std::to_string(i) +
                                  " is empty; give every vector element a name");
    }
    if (!seen.insert(name).second) {
      throw std::invalid_argument("stream '" + this->id + "': name '" + name +
                                  "' is repeated; give every vector element its own name");
    }
  }
}

}  // namespace trossen::data

namespace nlohmann {

trossen::data::VectorStreamSpec adl_serializer<trossen::data::VectorStreamSpec>::from_json(
  const json& j) {
  return trossen::data::VectorStreamSpec{
    j.at("id").get<std::string>(), j.at("rate_hz").get<double>(),
    j.at("role").get<trossen::data::StreamRole>(), j.at("names").get<std::vector<std::string>>()};
}

void adl_serializer<trossen::data::VectorStreamSpec>::to_json(
  json& j, const trossen::data::VectorStreamSpec& spec) {
  j = json{{"id", spec.id}, {"rate_hz", spec.rate_hz}, {"role", spec.role}, {"names", spec.names}};
}

}  // namespace nlohmann
