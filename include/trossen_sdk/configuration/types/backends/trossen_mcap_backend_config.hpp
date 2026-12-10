/**
 * @file trossen_mcap_backend_config.hpp
 * @brief Configuration for TrossenMCAP backend
 */

#ifndef TROSSEN_SDK__CONFIGURATION__TYPES__BACKENDS__TROSSEN_MCAP_BACKEND_CONFIG_HPP_
#define TROSSEN_SDK__CONFIGURATION__TYPES__BACKENDS__TROSSEN_MCAP_BACKEND_CONFIG_HPP_

#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "trossen_sdk/configuration/base_config.hpp"
#include "trossen_sdk/configuration/config_registry.hpp"
#include "trossen_sdk/configuration/global_config.hpp"
#include "trossen_sdk/io/backend_utils.hpp"

namespace trossen::configuration {

// TrossenMCAP backend specific constants
inline constexpr int TROSSEN_MCAP_DEFAULT_CHUNK_SIZE_BYTES = 4 * 1024 * 1024;
inline constexpr char TROSSEN_MCAP_DEFAULT_COMPRESSION[] = "";
// How camera frames are stored: "raw" (foxglove.RawImage) or "video" (foxglove.CompressedVideo)
inline constexpr char TROSSEN_MCAP_IMAGE_ENCODING_RAW[] = "raw";
inline constexpr char TROSSEN_MCAP_IMAGE_ENCODING_VIDEO[] = "video";
inline constexpr char TROSSEN_MCAP_DEFAULT_IMAGE_ENCODING[] = "raw";
inline constexpr int TROSSEN_MCAP_DEFAULT_VIDEO_BITRATE_KBPS = 6000;

// Keyframe interval; also the downstream random-access cost
inline constexpr int TROSSEN_MCAP_DEFAULT_VIDEO_KEYFRAME_INTERVAL = 10;
inline constexpr char TROSSEN_MCAP_DEFAULT_VIDEO_ENCODER[] = "auto";

// Color video codec: "h264" or "h265"
inline constexpr char TROSSEN_MCAP_VIDEO_CODEC_H264[] = "h264";
inline constexpr char TROSSEN_MCAP_VIDEO_CODEC_H265[] = "h265";

// Nominal frame rate for the encoder's stream time base only
inline constexpr int TROSSEN_MCAP_VIDEO_NOMINAL_FPS = 30;

// Frames each camera stream may hold waiting to be encoded; one second at 30 fps
inline constexpr int TROSSEN_MCAP_DEFAULT_VIDEO_QUEUE_FRAMES = 30;

/// @brief Sends the encoded color video of some cameras to one TCP receiver while recording.
struct VideoForwardConfig {
  /// @brief TCP port the recorder listens on for the receiver.
  uint16_t port{0};
  /// @brief Camera stream ids to send, in the order the receiver lays them out.
  std::vector<std::string> streams;

  /// @brief Parse the `video_forward` block; refuses unknown keys, a missing port or no streams.
  static VideoForwardConfig from_json(const nlohmann::json& j) {
    for (const auto& [key, value] : j.items()) {
      if (key != "port" && key != "streams") {
        throw std::invalid_argument("trossen_mcap_backend 'video_forward': unknown key '" + key +
                                    "'; valid keys are 'port' and 'streams'");
      }
    }
    VideoForwardConfig c;
    const int port = j.at("port").get<int>();
    if (port < 1 || port > 65535) {
      throw std::invalid_argument("trossen_mcap_backend 'video_forward': port " +
                                  std::to_string(port) + " is out of range; use 1 to 65535");
    }
    c.port = static_cast<uint16_t>(port);
    j.at("streams").get_to(c.streams);
    if (c.streams.empty()) {
      throw std::invalid_argument(
        "trossen_mcap_backend 'video_forward': 'streams' is empty; list the camera ids to send");
    }
    return c;
  }
};

struct TrossenMCAPBackendConfig : public BaseConfig {
  std::string root{trossen::io::backends::get_default_root_path().string()};
  std::string robot_name{trossen::io::backends::DEFAULT_ROBOT_NAME};
  int chunk_size_bytes{TROSSEN_MCAP_DEFAULT_CHUNK_SIZE_BYTES};
  std::string compression{TROSSEN_MCAP_DEFAULT_COMPRESSION};
  std::string dataset_id{trossen::io::backends::auto_generate_dataset_id()};

  /// Text description of the task being demonstrated (e.g. "pick up the cube").
  /// Written to the MCAP file-level metadata if non-empty.
  std::string task_description{""};

  /// How camera frames are stored: "raw" or "video".
  /// "video" requires the SDK to be built with TROSSEN_ENABLE_VIDEO_ENCODE.
  std::string image_encoding{TROSSEN_MCAP_DEFAULT_IMAGE_ENCODING};

  /// Target bitrate for color video; ignored for depth (always lossless).
  int video_bitrate_kbps{TROSSEN_MCAP_DEFAULT_VIDEO_BITRATE_KBPS};
  int video_keyframe_interval{TROSSEN_MCAP_DEFAULT_VIDEO_KEYFRAME_INTERVAL};

  /// Encoder preference: "auto", "jetson", "nvenc", "vaapi", "x264"/"x265", or a literal name.
  std::string video_encoder{TROSSEN_MCAP_DEFAULT_VIDEO_ENCODER};

  /// Color codec: "h264" (default) or "h265". Depth is always lossless H.265.
  std::string video_codec{TROSSEN_MCAP_VIDEO_CODEC_H264};

  /// Frames each camera stream may hold waiting to be encoded. When encoding falls behind, newer
  /// frames are dropped and counted rather than held in memory; a 1920x1200 BGR frame is 6.9 MB.
  int video_queue_frames{TROSSEN_MCAP_DEFAULT_VIDEO_QUEUE_FRAMES};

  /// Path to the robot's kit record JSON (joint units, command mapping, gripper range, cameras);
  /// empty writes no kit record. A leading "~" expands to the home directory.
  std::string kit_file{""};

  /// The parsed contents of `kit_file`, written to every recording; null when `kit_file` is empty.
  nlohmann::json kit;

  /// Live forwarding of encoded camera video; unset sends nothing.
  std::optional<VideoForwardConfig> video_forward;

  /// True when camera frames should be stored as compressed video.
  bool records_video() const { return image_encoding == TROSSEN_MCAP_IMAGE_ENCODING_VIDEO; }

  /// True when `image_encoding` names a format the backend understands.
  bool image_encoding_is_valid() const {
    return image_encoding == TROSSEN_MCAP_IMAGE_ENCODING_RAW ||
           image_encoding == TROSSEN_MCAP_IMAGE_ENCODING_VIDEO;
  }

  /// True when `video_codec` names a codec the backend can encode color with.
  bool video_codec_is_valid() const {
    return video_codec == TROSSEN_MCAP_VIDEO_CODEC_H264 ||
           video_codec == TROSSEN_MCAP_VIDEO_CODEC_H265;
  }

  /// True when color video should be H.265 rather than H.264.
  bool color_is_h265() const { return video_codec == TROSSEN_MCAP_VIDEO_CODEC_H265; }

  std::string type() const override { return "trossen_mcap_backend"; }

  static TrossenMCAPBackendConfig from_json(const nlohmann::json& j) {
    TrossenMCAPBackendConfig c;

    // Only override if present in JSON
    if (j.contains("root")) {
      std::string raw_root;
      j.at("root").get_to(raw_root);
      c.root = trossen::io::backends::expand_user(raw_root).string();
    }
    if (j.contains("robot_name")) j.at("robot_name").get_to(c.robot_name);
    if (j.contains("chunk_size_bytes")) j.at("chunk_size_bytes").get_to(c.chunk_size_bytes);
    if (j.contains("compression")) j.at("compression").get_to(c.compression);
    if (j.contains("dataset_id")) j.at("dataset_id").get_to(c.dataset_id);
    if (j.contains("task_description")) j.at("task_description").get_to(c.task_description);
    if (j.contains("image_encoding")) j.at("image_encoding").get_to(c.image_encoding);
    if (j.contains("video_bitrate_kbps")) j.at("video_bitrate_kbps").get_to(c.video_bitrate_kbps);
    if (j.contains("video_keyframe_interval"))
      j.at("video_keyframe_interval").get_to(c.video_keyframe_interval);
    if (j.contains("video_encoder")) j.at("video_encoder").get_to(c.video_encoder);
    if (j.contains("video_codec")) j.at("video_codec").get_to(c.video_codec);
    if (j.contains("video_queue_frames")) j.at("video_queue_frames").get_to(c.video_queue_frames);
    if (j.contains("video_forward")) {
      c.video_forward = VideoForwardConfig::from_json(j.at("video_forward"));
    }
    if (j.contains("kit_file")) {
      std::string raw_kit;
      j.at("kit_file").get_to(raw_kit);
      if (!raw_kit.empty()) {
        c.kit_file = trossen::io::backends::expand_user(raw_kit).string();
        std::ifstream in(c.kit_file);
        if (!in) {
          throw std::invalid_argument(
            "trossen_mcap_backend 'kit_file': cannot open '" + c.kit_file +
            "'; point it at the robot's kit JSON");
        }
        c.kit = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (!c.kit.is_object()) {
          throw std::invalid_argument(
            "trossen_mcap_backend 'kit_file': '" + c.kit_file +
            "' is not a JSON object; fix the file");
        }
      }
    }

    return c;
  }
};

REGISTER_CONFIG(TrossenMCAPBackendConfig, "trossen_mcap_backend");

}  // namespace trossen::configuration

#endif  // TROSSEN_SDK__CONFIGURATION__TYPES__BACKENDS__TROSSEN_MCAP_BACKEND_CONFIG_HPP_
