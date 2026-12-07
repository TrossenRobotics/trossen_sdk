/**
 * @file trossen_mcap_schemas.hpp
 * @brief TrossenMCAP topic naming conventions and schema helpers
 */

 #ifndef TROSSEN_SDK__IO__BACKENDS__TROSSEN_MCAP__TROSSEN_MCAP_SCHEMAS_HPP_
 #define TROSSEN_SDK__IO__BACKENDS__TROSSEN_MCAP__TROSSEN_MCAP_SCHEMAS_HPP_

#include <string>

namespace trossen::trossen_mcap_defs {

// Topic naming conventions (helpers only)
// Image topic: /cameras/<camera_name>/image
// Joint state topic: <robot_name>/joints/state (e.g., "/robots/default/joints/state")
// Optional per-camera metadata: /cameras/<camera_name>/meta

/// @brief Prefix every camera topic sits under.
inline constexpr char kCameraTopicPrefix[] = "/cameras/";

/// @brief Suffix marking a camera topic as the image stream.
inline constexpr char kImageTopicSuffix[] = "/image";

/// @brief Suffix marking a camera topic as the per-camera metadata stream.
inline constexpr char kCameraMetaTopicSuffix[] = "/meta";

/// @brief Suffix a stream id carries when the topic holds its joint states.
inline constexpr char kJointStateTopicSuffix[] = "/joints/state";

/// @brief Suffix a stream id carries when the topic holds its planar odometry.
inline constexpr char kOdometry2DTopicSuffix[] = "/odom/state";

/// @brief Suffix a stream id carries when the topic holds its IMU samples.
inline constexpr char kImuTopicSuffix[] = "/imu";

/// @brief Topic suffix for captured log lines
inline constexpr char kLogTopicSuffix[] = "/log";

/// @brief Name of the MCAP metadata record holding the robot's kit record JSON, key "kit"
inline constexpr char kKitMetadataName[] = "trossen_sdk_kit";

/// @brief Name of the MCAP metadata record that summarizes an episode's warnings and errors
inline constexpr char kLogSummaryMetadataName[] = "trossen_sdk_log_summary";

/// @brief Name of the MCAP metadata record written into an episode that failed. Key "result"
/// is "failed" and key "reason" says why; the other keys depend on the reason.
inline constexpr char kEpisodeResultMetadataName[] = "trossen_sdk_episode_result";

/// @brief Appended to a failed episode's file name (<id>.mcap.failed), so that readers
/// looking for *.mcap episode files do not find it
inline constexpr char kFailedEpisodeSuffix[] = ".failed";

/// @brief Substring marking a stream id as a teleoperation leader arm.
inline constexpr char kLeaderStreamToken[] = "leader";

/// @brief Substring marking a stream id as a follower arm.
inline constexpr char kFollowerStreamToken[] = "follower";

/// @brief Name of the file-level metadata record written once per recording.
inline constexpr char kRecordingMetadataName[] = "trossen_sdk_recording";

/// @brief Key inside that record holding the dataset_info JSON blob.
inline constexpr char kDatasetInfoKey[] = "dataset_info";

/**
 * @brief Get topic name for a given camera's image stream
 *
 * @param camera_name Name of the camera
 * @return Topic name for the camera's image stream
 */
inline std::string image_topic(const std::string& camera_name) {
    return kCameraTopicPrefix + camera_name + kImageTopicSuffix;
}

/**
 * @brief Get topic name for a given camera's metadata stream
 *
 * @param camera_name Name of the camera
 * @return Topic name for the camera's metadata stream
 */
inline std::string camera_meta_topic(const std::string& camera_name) {
    return kCameraTopicPrefix + camera_name + kCameraMetaTopicSuffix;
}

/**
 * @brief Get topic name for joint state stream of a given robot
 *
 * @param robot_name Name of the robot
 * @return Topic name for the robot's joint state stream
 */
inline std::string joint_state_topic(const std::string& robot_name) {
  return robot_name + kJointStateTopicSuffix;
}

/**
 * @brief Get topic name for 2D odometry stream
 *
 * @param stream_id Stream identifier (e.g., "base")
 * @return Topic name for the 2D odometry stream
 */
inline std::string odometry_2d_topic(const std::string& stream_id) {
  return stream_id + kOdometry2DTopicSuffix;
}

/**
 * @brief Get topic name for an IMU stream
 *
 * @param stream_id Stream identifier (e.g., "base_imu")
 * @return Topic name for the IMU stream
 */
inline std::string imu_topic(const std::string& stream_id) {
  return stream_id + kImuTopicSuffix;
}

/**
 * @brief Get topic name for a captured log stream
 *
 * @param stream_id Stream identifier (e.g., "session")
 * @return Topic name for the log stream
 */
inline std::string log_topic(const std::string& stream_id) {
  return stream_id + kLogTopicSuffix;
}

}  // namespace trossen::trossen_mcap_defs

#endif  // TROSSEN_SDK__IO__BACKENDS__TROSSEN_MCAP__TROSSEN_MCAP_SCHEMAS_HPP_
