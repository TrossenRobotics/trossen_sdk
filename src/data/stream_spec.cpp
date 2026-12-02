/**
 * @file stream_spec.cpp
 * @brief Implementation of the stream declaration types.
 */

#include "trossen_sdk/data/stream_spec.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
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

/// @brief The "kind" name of each StreamSpec alternative, in alternative order.
constexpr std::array<std::string_view, 2> kStreamKindNames{"vector", "image"};
static_assert(kStreamKindNames.size() == std::variant_size_v<StreamSpec>,
              "name every StreamSpec alternative in kStreamKindNames");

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

ImageStreamSpec::ImageStreamSpec(std::string id, double rate_hz, StreamRole role, std::string name,
                                 int width, int height, PixelFormat format,
                                 std::optional<float> depth_scale_m)
    : StreamCommon{std::move(id), rate_hz, role},
      name{std::move(name)},
      width{width},
      height{height},
      format{format},
      depth_scale_m{depth_scale_m} {
  if (this->name.empty()) {
    throw std::invalid_argument("stream '" + this->id +
                                "': name is empty; name the image feature, such as "
                                "\"camera_main\"");
  }
  if (this->name.find('/') != std::string::npos) {
    throw std::invalid_argument("stream '" + this->id + "': name '" + this->name +
                                "' contains '/'; use a name without '/', such as \"camera_main\"");
  }
  if (this->width <= 0 || this->height <= 0) {
    throw std::invalid_argument("stream '" + this->id + "': size " + std::to_string(this->width) +
                                "x" + std::to_string(this->height) +
                                " is not positive; set width and height above 0");
  }
  const bool is_depth = this->format == PixelFormat::kDepth16;
  if (is_depth && !this->depth_scale_m) {
    throw std::invalid_argument("stream '" + this->id +
                                "': depth_scale_m is missing; set the camera's meters per depth "
                                "unit, such as 0.001");
  }
  if (!is_depth && this->depth_scale_m) {
    throw std::invalid_argument("stream '" + this->id +
                                "': depth_scale_m is set on a non-depth stream; remove it or use "
                                "pixel format depth16");
  }
  if (is_depth && *this->depth_scale_m <= 0.0F) {
    throw std::invalid_argument("stream '" + this->id +
                                "': depth_scale_m is not positive; set the camera's meters per "
                                "depth unit above 0");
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

trossen::data::ImageStreamSpec adl_serializer<trossen::data::ImageStreamSpec>::from_json(
  const json& j) {
  std::optional<float> depth_scale_m;
  if (j.contains("depth_scale_m")) {
    depth_scale_m = j.at("depth_scale_m").get<float>();
  }
  return trossen::data::ImageStreamSpec{j.at("id").get<std::string>(),
                                        j.at("rate_hz").get<double>(),
                                        j.at("role").get<trossen::data::StreamRole>(),
                                        j.at("name").get<std::string>(),
                                        j.at("width").get<int>(),
                                        j.at("height").get<int>(),
                                        j.at("pixel_format").get<trossen::data::PixelFormat>(),
                                        depth_scale_m};
}

void adl_serializer<trossen::data::ImageStreamSpec>::to_json(
  json& j, const trossen::data::ImageStreamSpec& spec) {
  j = json{{"id", spec.id},
           {"rate_hz", spec.rate_hz},
           {"role", spec.role},
           {"name", spec.name},
           {"width", spec.width},
           {"height", spec.height},
           {"pixel_format", spec.format}};
  if (spec.depth_scale_m) {
    j["depth_scale_m"] = *spec.depth_scale_m;
  }
}

trossen::data::StreamSpec adl_serializer<trossen::data::StreamSpec>::from_json(const json& j) {
  const auto kind = j.at("kind").get<std::string>();
  if (kind == trossen::data::kStreamKindNames[0]) {
    return j.get<trossen::data::VectorStreamSpec>();
  }
  if (kind == trossen::data::kStreamKindNames[1]) {
    return j.get<trossen::data::ImageStreamSpec>();
  }
  std::string valid;
  for (const auto& name : trossen::data::kStreamKindNames) {
    if (!valid.empty()) valid += ", ";
    valid += name;
  }
  throw std::invalid_argument("unknown stream kind '" + kind + "'; use one of: " + valid);
}

void adl_serializer<trossen::data::StreamSpec>::to_json(json& j,
                                                        const trossen::data::StreamSpec& spec) {
  std::visit([&j](const auto& kind_spec) { j = kind_spec; }, spec);
  j["kind"] = trossen::data::kStreamKindNames[spec.index()];
}

}  // namespace nlohmann
