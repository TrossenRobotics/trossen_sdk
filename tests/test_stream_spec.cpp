/**
 * @file test_stream_spec.cpp
 * @brief Unit tests for the stream declaration types and their JSON form.
 */

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

#include "trossen_sdk/data/stream_spec.hpp"

using trossen::data::ImageStreamSpec;
using trossen::data::PixelFormat;
using trossen::data::StreamCommon;
using trossen::data::StreamRole;
using trossen::data::StreamSpec;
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

/**
 * @brief Declare an image stream with id "color" and return why it was refused.
 *
 * @param name The image feature name.
 * @param width Frame width, in pixels.
 * @param height Frame height, in pixels.
 * @param format The pixel format.
 * @param depth_scale_m Meters per depth unit, or empty for none.
 * @return The `std::invalid_argument` message, or an empty string if the stream was accepted.
 */
std::string image_refusal(std::string name, int width, int height, PixelFormat format,
                          std::optional<float> depth_scale_m) {
  try {
    ImageStreamSpec{"color", 30.0,         StreamRole::kObservation, std::move(name), width, height,
                    format,  depth_scale_m};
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

// A valid color declaration keeps its fields and has no depth scale.
TEST(ImageStreamSpec, ValidColorKeepsFields) {
  const ImageStreamSpec spec{"color", 30.0, StreamRole::kObservation, "camera_main",
                             640,     480,  PixelFormat::kBgr8};
  EXPECT_EQ(spec.id, "color");
  EXPECT_EQ(spec.rate_hz, 30.0);
  EXPECT_EQ(spec.role, StreamRole::kObservation);
  EXPECT_EQ(spec.name, "camera_main");
  EXPECT_EQ(spec.width, 640);
  EXPECT_EQ(spec.height, 480);
  EXPECT_EQ(spec.format, PixelFormat::kBgr8);
  EXPECT_FALSE(spec.depth_scale_m.has_value());
}

// A valid depth declaration keeps its depth scale.
TEST(ImageStreamSpec, ValidDepthKeepsScale) {
  const ImageStreamSpec spec{"depth", 30.0, StreamRole::kObservation, "camera_main_depth",
                             640,     480,  PixelFormat::kDepth16,    0.0001F};
  EXPECT_EQ(spec.format, PixelFormat::kDepth16);
  ASSERT_TRUE(spec.depth_scale_m.has_value());
  EXPECT_EQ(*spec.depth_scale_m, 0.0001F);
}

// An empty feature name is refused, naming the stream.
TEST(ImageStreamSpec, EmptyNameThrows) {
  const std::string what = image_refusal("", 640, 480, PixelFormat::kBgr8, std::nullopt);
  EXPECT_NE(what.find("stream 'color': name is empty"), std::string::npos) << what;
}

// A feature name with '/' is refused, naming it.
TEST(ImageStreamSpec, SlashInNameThrows) {
  const std::string what =
    image_refusal("camera_main/color", 640, 480, PixelFormat::kBgr8, std::nullopt);
  EXPECT_NE(what.find("stream 'color': name 'camera_main/color' contains '/'"), std::string::npos)
    << what;
}

// A zero or negative width or height is refused, naming the size.
TEST(ImageStreamSpec, NonPositiveSizeThrows) {
  const std::pair<int, int> sizes[] = {{0, 480}, {640, 0}, {-640, 480}};
  for (const auto& [width, height] : sizes) {
    const std::string what =
      image_refusal("camera_main", width, height, PixelFormat::kBgr8, std::nullopt);
    const std::string size = std::to_string(width) + "x" + std::to_string(height);
    EXPECT_NE(what.find("stream 'color': size " + size + " is not positive"), std::string::npos)
      << what;
  }
}

// A depth stream without a depth scale is refused.
TEST(ImageStreamSpec, DepthWithoutScaleThrows) {
  const std::string what =
    image_refusal("camera_main_depth", 640, 480, PixelFormat::kDepth16, std::nullopt);
  EXPECT_NE(what.find("stream 'color': depth_scale_m is missing"), std::string::npos) << what;
}

// A color stream with a depth scale is refused.
TEST(ImageStreamSpec, ScaleOnColorThrows) {
  const std::string what = image_refusal("camera_main", 640, 480, PixelFormat::kRgb8, 0.001F);
  EXPECT_NE(what.find("stream 'color': depth_scale_m is set on a non-depth stream"),
            std::string::npos)
    << what;
}

// A zero or negative depth scale is refused.
TEST(ImageStreamSpec, NonPositiveScaleThrows) {
  for (const float scale : {0.0F, -0.001F}) {
    const std::string what =
      image_refusal("camera_main_depth", 640, 480, PixelFormat::kDepth16, scale);
    EXPECT_NE(what.find("stream 'color': depth_scale_m is not positive"), std::string::npos)
      << scale << ": " << what;
  }
}

// A color stream writes its documented keys, without "depth_scale_m", and reads back unchanged.
TEST(ImageStreamSpecJson, ColorRoundTrip) {
  const ImageStreamSpec spec{"color", 30.0, StreamRole::kObservation, "camera_main",
                             640,     480,  PixelFormat::kRgb8};
  const nlohmann::json j = spec;
  EXPECT_EQ(j, (nlohmann::json{{"id", "color"},
                               {"rate_hz", 30.0},
                               {"role", "observation"},
                               {"name", "camera_main"},
                               {"width", 640},
                               {"height", 480},
                               {"pixel_format", "rgb8"}}));
  const auto back = j.get<ImageStreamSpec>();
  EXPECT_EQ(back.id, spec.id);
  EXPECT_EQ(back.rate_hz, spec.rate_hz);
  EXPECT_EQ(back.role, spec.role);
  EXPECT_EQ(back.name, spec.name);
  EXPECT_EQ(back.width, spec.width);
  EXPECT_EQ(back.height, spec.height);
  EXPECT_EQ(back.format, spec.format);
  EXPECT_EQ(back.depth_scale_m, std::nullopt);
}

// A depth stream writes "depth_scale_m" and reads back the same scale.
TEST(ImageStreamSpecJson, DepthRoundTrip) {
  const ImageStreamSpec spec{"depth", 30.0, StreamRole::kObservation, "camera_main_depth",
                             640,     480,  PixelFormat::kDepth16,    0.001F};
  const nlohmann::json j = spec;
  EXPECT_EQ(j.at("pixel_format"), "depth16");
  ASSERT_TRUE(j.contains("depth_scale_m")) << j.dump();
  const auto back = j.get<ImageStreamSpec>();
  EXPECT_EQ(back.format, PixelFormat::kDepth16);
  EXPECT_EQ(back.depth_scale_m, std::optional<float>{0.001F});
}

// Reading JSON runs the constructor's checks, so a depth stream without a scale is refused.
TEST(ImageStreamSpecJson, DepthWithoutScaleThrows) {
  const nlohmann::json j = {
    {"id", "depth"}, {"rate_hz", 30.0}, {"role", "observation"},    {"name", "camera_main_depth"},
    {"width", 640},  {"height", 480},   {"pixel_format", "depth16"}};
  try {
    j.get<ImageStreamSpec>();
    ADD_FAILURE() << "a depth stream without depth_scale_m was accepted";
  } catch (const std::invalid_argument& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("stream 'depth': depth_scale_m is missing"), std::string::npos) << what;
  }
}

// A missing required key is refused.
TEST(ImageStreamSpecJson, MissingKeyThrows) {
  const nlohmann::json j = {{"id", "color"},         {"rate_hz", 30.0}, {"role", "observation"},
                            {"name", "camera_main"}, {"width", 640},    {"height", 480}};
  EXPECT_THROW(j.get<ImageStreamSpec>(), nlohmann::json::exception);
}

// Visiting a spec of either kind as its base reads the shared fields.
TEST(StreamSpec, VisitReadsCommonFields) {
  const StreamSpec specs[] = {
    VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_0.pos"}},
    ImageStreamSpec{"color", 15.0, StreamRole::kObservation, "camera_main", 640, 480,
                    PixelFormat::kRgb8},
  };
  const auto id = [](const StreamCommon& common) { return common.id; };
  const auto rate_hz = [](const StreamCommon& common) { return common.rate_hz; };
  EXPECT_EQ(std::visit(id, specs[0]), "position");
  EXPECT_EQ(std::visit(rate_hz, specs[0]), 30.0);
  EXPECT_EQ(std::visit(id, specs[1]), "color");
  EXPECT_EQ(std::visit(rate_hz, specs[1]), 15.0);
}

// Specs are equal only when every field is, including the shared ones.
TEST(StreamSpec, EqualityComparesEveryField) {
  const VectorStreamSpec position{"position", 30.0, StreamRole::kAction, {"joint_0.pos"}};
  EXPECT_EQ(position, (VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_0.pos"}}));
  EXPECT_NE(position, (VectorStreamSpec{"position", 15.0, StreamRole::kAction, {"joint_0.pos"}}));
  EXPECT_NE(position, (VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_1.pos"}}));
  const ImageStreamSpec depth{"depth", 30.0, StreamRole::kObservation, "camera_main_depth",
                              640,     480,  PixelFormat::kDepth16,    0.001F};
  EXPECT_NE(depth, (ImageStreamSpec{"depth", 30.0, StreamRole::kObservation, "camera_main_depth",
                                    640, 480, PixelFormat::kDepth16, 0.002F}));
}

// A stream of either kind writes its "kind" beside its own keys and reads back equal.
TEST(StreamSpecJson, KindRoundTrip) {
  const std::pair<StreamSpec, std::string> cases[] = {
    {VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_0.pos"}}, "vector"},
    {ImageStreamSpec{"color", 30.0, StreamRole::kObservation, "camera_main", 640, 480,
                     PixelFormat::kBgr8},
     "image"},
  };
  for (const auto& [spec, kind] : cases) {
    const nlohmann::json j = spec;
    EXPECT_EQ(j.at("kind"), kind);
    EXPECT_EQ(j.at("id"), std::visit([](const StreamCommon& c) { return c.id; }, spec));
    EXPECT_EQ(j.get<StreamSpec>(), spec) << kind;
  }
}

// An unknown stream kind is refused, naming it and the valid kinds.
TEST(StreamSpecJson, UnknownKindThrows) {
  nlohmann::json j = VectorStreamSpec{"position", 30.0, StreamRole::kAction, {"joint_0.pos"}};
  j["kind"] = "audio";
  try {
    j.get<StreamSpec>();
    ADD_FAILURE() << "kind 'audio' was accepted";
  } catch (const std::invalid_argument& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("unknown stream kind 'audio'; use one of: vector, image"),
              std::string::npos)
      << what;
  }
}
