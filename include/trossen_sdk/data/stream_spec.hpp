/**
 * @file stream_spec.hpp
 * @brief Typed declarations of the streams a producer emits.
 */

#ifndef TROSSEN_SDK__DATA__STREAM_SPEC_HPP_
#define TROSSEN_SDK__DATA__STREAM_SPEC_HPP_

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

}  // namespace trossen::data

#endif  // TROSSEN_SDK__DATA__STREAM_SPEC_HPP_
