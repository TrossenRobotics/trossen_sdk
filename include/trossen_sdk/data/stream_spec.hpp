/**
 * @file stream_spec.hpp
 * @brief Typed declarations of the streams a producer emits.
 */

#ifndef TROSSEN_SDK__DATA__STREAM_SPEC_HPP_
#define TROSSEN_SDK__DATA__STREAM_SPEC_HPP_

#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "nlohmann/json.hpp"

namespace trossen::data {

/**
 * @brief Where a stream's values go in a converted dataset.
 */
enum class StreamRole {
  /// @brief Columns of `action`, such as leader arm positions.
  kAction,

  /// @brief Columns of `observation.state` or an `observation.images` feature.
  kObservation,

  /// @brief Columns of both `action` and `observation.state`, such as measured base velocity.
  kActionAndObservation,

  /// @brief Recorded in the MCAP file only, such as joint velocities and efforts.
  kRecordOnly
};

/**
 * @brief Write a role as its name, such as "action_and_observation".
 *
 * @param j The JSON value to write.
 * @param role The role.
 */
void to_json(nlohmann::json& j, StreamRole role);

/**
 * @brief Read a role from its name.
 *
 * @param j A JSON string holding a role name.
 * @param role Set to the role.
 * @throws std::invalid_argument If @p j is not a role name; the message lists the valid names.
 * @throws nlohmann::json::exception If @p j is not a JSON string.
 */
void from_json(const nlohmann::json& j, StreamRole& role);

/**
 * @brief The layout of each pixel in an image stream.
 */
enum class PixelFormat {
  /// @brief Three 8-bit channels per pixel, in blue, green, red order.
  kBgr8,

  /// @brief Three 8-bit channels per pixel, in red, green, blue order.
  kRgb8,

  /// @brief One unsigned 16-bit depth value per pixel, in the stream's depth unit.
  kDepth16
};

/**
 * @brief Write a pixel format as its name, such as "bgr8".
 *
 * @param j The JSON value to write.
 * @param format The pixel format.
 */
void to_json(nlohmann::json& j, PixelFormat format);

/**
 * @brief Read a pixel format from its name.
 *
 * @param j A JSON string holding a pixel format name.
 * @param format Set to the pixel format.
 * @throws std::invalid_argument If @p j is not a pixel format name; the message lists the valid
 * names.
 * @throws nlohmann::json::exception If @p j is not a JSON string.
 */
void from_json(const nlohmann::json& j, PixelFormat& format);

/**
 * @brief The fields every stream declares, whatever its kind; a base of each stream kind only.
 */
struct StreamCommon {
  /// @brief The stream's name within its producer, such as "position".
  std::string id;

  /// @brief The rate the producer emits it at, in hertz.
  double rate_hz;

  /// @brief Where its values go in a converted dataset.
  StreamRole role;

  /**
   * @brief Compare every field.
   *
   * @param other The stream to compare with.
   * @return True if every field is equal.
   */
  bool operator==(const StreamCommon& other) const = default;

protected:
  /**
   * @brief Set the shared fields of a stream kind.
   *
   * @param id The stream's name within its producer, such as "position".
   * @param rate_hz The rate the producer emits it at, in hertz.
   * @param role Where its values go in a converted dataset.
   * @throws std::invalid_argument If @p id is empty or contains '/', or @p rate_hz is not positive.
   */
  StreamCommon(std::string id, double rate_hz, StreamRole role);
};

/**
 * @brief A stream of fixed-length float vectors, such as arm joint positions.
 */
struct VectorStreamSpec : StreamCommon {
  /**
   * @brief Declare a vector stream.
   *
   * @param id The stream's name within its producer, such as "position".
   * @param rate_hz The rate the producer emits it at, in hertz.
   * @param role Where its values go in a converted dataset.
   * @param names One name per vector element, in element order, such as "joint_0.pos"; the
   * dataset column names of an action or observation stream.
   * @throws std::invalid_argument If @p id or @p rate_hz is invalid (see StreamCommon), or
   * @p names is empty, holds an empty name or repeats a name.
   */
  VectorStreamSpec(std::string id, double rate_hz, StreamRole role,
                   std::vector<std::string> names);

  /// @brief One name per vector element, in element order.
  std::vector<std::string> names;

  /**
   * @brief Compare every field, including the shared ones.
   *
   * @param other The stream to compare with.
   * @return True if every field is equal.
   */
  bool operator==(const VectorStreamSpec& other) const = default;
};

/**
 * @brief A stream of fixed-size image frames, such as a camera's color or depth images.
 */
struct ImageStreamSpec : StreamCommon {
  /**
   * @brief Declare an image stream.
   *
   * @param id The stream's name within its producer, such as "color".
   * @param rate_hz The rate the producer emits it at, in hertz.
   * @param role Where its frames go in a converted dataset.
   * @param name The image feature name in a converted dataset, such as "camera_main" for
   * `observation.images.camera_main`.
   * @param width Frame width, in pixels.
   * @param height Frame height, in pixels.
   * @param format The layout of each pixel.
   * @param depth_scale_m Meters per depth unit; set for PixelFormat::kDepth16 only.
   * @throws std::invalid_argument If @p id or @p rate_hz is invalid (see StreamCommon),
   * @p name is empty or contains '/', @p width or @p height is not positive, or
   * @p depth_scale_m is missing for a depth stream, set for any other, or not positive.
   */
  ImageStreamSpec(std::string id, double rate_hz, StreamRole role, std::string name, int width,
                  int height, PixelFormat format,
                  std::optional<float> depth_scale_m = std::nullopt);

  /// @brief The image feature name in a converted dataset, such as "camera_main".
  std::string name;

  /// @brief Frame width, in pixels.
  int width;

  /// @brief Frame height, in pixels.
  int height;

  /// @brief The layout of each pixel.
  PixelFormat format;

  /// @brief Meters per depth unit; set for PixelFormat::kDepth16 only.
  std::optional<float> depth_scale_m;

  /**
   * @brief Compare every field, including the shared ones.
   *
   * @param other The stream to compare with.
   * @return True if every field is equal.
   */
  bool operator==(const ImageStreamSpec& other) const = default;
};

/**
 * @brief One stream declaration of either kind.
 *
 * Read the shared fields of either kind with `std::visit`, binding `const StreamCommon&`.
 */
using StreamSpec = std::variant<VectorStreamSpec, ImageStreamSpec>;

}  // namespace trossen::data

namespace nlohmann {

/**
 * @brief JSON form of a vector stream: "id", "rate_hz", "role" and "names".
 */
template <>
struct adl_serializer<trossen::data::VectorStreamSpec> {
  /**
   * @brief Read a vector stream through its validating constructor.
   *
   * @param j A JSON object with the keys "id", "rate_hz", "role" and "names".
   * @return The vector stream.
   * @throws std::invalid_argument If a value is invalid (see VectorStreamSpec).
   * @throws nlohmann::json::exception If a key is missing or has the wrong JSON type.
   */
  static trossen::data::VectorStreamSpec from_json(const json& j);

  /**
   * @brief Write a vector stream.
   *
   * @param j The JSON value to write.
   * @param spec The vector stream.
   */
  static void to_json(json& j, const trossen::data::VectorStreamSpec& spec);
};

/**
 * @brief JSON form of an image stream: "id", "rate_hz", "role", "name", "width", "height",
 * "pixel_format", and "depth_scale_m" for a depth stream only.
 */
template <>
struct adl_serializer<trossen::data::ImageStreamSpec> {
  /**
   * @brief Read an image stream through its validating constructor.
   *
   * @param j A JSON object with the keys "id", "rate_hz", "role", "name", "width", "height" and
   * "pixel_format", plus "depth_scale_m" when "pixel_format" is "depth16".
   * @return The image stream.
   * @throws std::invalid_argument If a value is invalid (see ImageStreamSpec).
   * @throws nlohmann::json::exception If a required key is missing or has the wrong JSON type.
   */
  static trossen::data::ImageStreamSpec from_json(const json& j);

  /**
   * @brief Write an image stream; "depth_scale_m" is written only when set.
   *
   * @param j The JSON value to write.
   * @param spec The image stream.
   */
  static void to_json(json& j, const trossen::data::ImageStreamSpec& spec);
};

/**
 * @brief JSON form of a stream of either kind: "kind" ("vector" or "image") and the keys of
 * that kind.
 */
template <>
struct adl_serializer<trossen::data::StreamSpec> {
  /**
   * @brief Read a stream of the kind named by "kind".
   *
   * @param j A JSON object with "kind" and the keys of that kind.
   * @return The stream.
   * @throws std::invalid_argument If "kind" is not "vector" or "image", or a value is invalid.
   * @throws nlohmann::json::exception If a key is missing or has the wrong JSON type.
   */
  static trossen::data::StreamSpec from_json(const json& j);

  /**
   * @brief Write a stream with its "kind".
   *
   * @param j The JSON value to write.
   * @param spec The stream.
   */
  static void to_json(json& j, const trossen::data::StreamSpec& spec);
};

}  // namespace nlohmann

#endif  // TROSSEN_SDK__DATA__STREAM_SPEC_HPP_
