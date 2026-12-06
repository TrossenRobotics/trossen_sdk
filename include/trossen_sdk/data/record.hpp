/**
 * @file record.hpp
 * @brief Data model definitions for logged records.
 */

#ifndef TROSSEN_SDK__DATA__RECORD_HPP
#define TROSSEN_SDK__DATA__RECORD_HPP

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "opencv2/core.hpp"

#include "trossen_sdk/data/timestamp.hpp"

namespace trossen::data {

/**
 * @brief Base record containing common metadata.
 */
struct RecordBase {
  /// @brief Dual timestamp (monotonic + realtime)
  Timestamp ts{};

  /// @brief Monotonic sequence number per source
  uint64_t seq{0};

  /// @brief Stream identifier (e.g., "cam_high/color", "leader_left/joint_states", etc.)
  std::string id;

  /**
   * @brief Virtual destructor
   */
  virtual ~RecordBase() = default;
};

/**
 * @brief Inputs of a Glide handle: buttons and joystick, as the handle reported them.
 */
struct GlideHandleInput {
  /// @brief Whether the top button is pressed
  bool button_top{false};
  /// @brief Whether the left button is pressed
  bool button_left{false};
  /// @brief Whether the bottom button is pressed
  bool button_bottom{false};
  /// @brief Whether the right button is pressed
  bool button_right{false};
  /// @brief Whether the joystick is pressed
  bool joystick_pressed{false};
  /// @brief Joystick X in [-1, 1]
  float joystick_x{0.f};
  /// @brief Joystick Y in [-1, 1]
  float joystick_y{0.f};
  /// @brief Whether the button LED driver reports a fault
  bool button_led_fault{false};
  /// @brief Whether the handle refused the last command
  bool command_refused{false};
};

/**
 * @brief Joint state sample (positions, velocities, efforts).
 *
 * Every field after `efforts` is optional: an empty vector or an unset optional
 * means the producer does not report it.
 */
struct JointStateRecord : public RecordBase {
  /// @brief Joint positions (rad or m)
  std::vector<float> positions;

  /// @brief Joint velocities in rad/s or m/s
  std::vector<float> velocities;

  /// @brief Efforts in Nm or N
  std::vector<float> efforts;

  /// @brief External efforts the controller estimates, in Nm or N
  std::vector<float> external_efforts;

  /// @brief Efforts the controller adds to compensate gravity and friction, in Nm or N
  std::vector<float> compensation_efforts;

  /// @brief Motor rotor temperatures in degrees Celsius
  std::vector<float> rotor_temperatures;

  /// @brief Motor driver temperatures in degrees Celsius
  std::vector<float> driver_temperatures;

  /// @brief Positions normalized by the controller to each joint's range
  std::vector<float> normalized_positions;

  /// @brief Velocities normalized by the controller to each joint's maximum
  std::vector<float> normalized_velocities;

  /// @brief Efforts normalized by the controller to each joint's maximum
  std::vector<float> normalized_efforts;

  /// @brief End effector pose in the base frame: x, y, z in m, then rx, ry, rz as an
  ///        angle-axis vector in rad
  std::vector<float> cartesian_positions;

  /// @brief End effector twist in the base frame: vx, vy, vz in m/s, then wx, wy, wz in
  ///        rad/s
  std::vector<float> cartesian_velocities;

  /// @brief External wrench at the end effector in the base frame: force in N, then
  ///        torque in Nm
  std::vector<float> cartesian_external_efforts;

  /// @brief Sample ID the device gave this sample, consecutive since it was configured;
  ///        unset if the device does not number its samples
  std::optional<uint32_t> device_sequence;

  /// @brief Inputs of the Glide handle on this arm; unset on an arm without one
  std::optional<GlideHandleInput> glide_input;

  /**
   * @brief Default constructor
   */
  JointStateRecord() = default;

  /**
   * @brief Convenience constructor used when source vectors are double
   *
   * @param ts_ Timestamp
   * @param seq_ Sequence number
   * @param id_ Stream identifier
   * @param pos_d Joint positions in double
   * @param vel_d Joint velocities in double
   * @param eff_d Joint efforts in double
   */
  JointStateRecord(
    const Timestamp& ts_,
    uint64_t seq_,
    std::string id_,
    const std::vector<double>& pos_d,
    const std::vector<double>& vel_d,
    const std::vector<double>& eff_d)
  {
    ts = ts_;
    seq = seq_;
    id = std::move(id_);
    positions.assign(pos_d.begin(), pos_d.end());
    velocities.assign(vel_d.begin(), vel_d.end());
    efforts.assign(eff_d.begin(), eff_d.end());
  }

  /**
   * @brief Convenience constructor used when source vectors are float
   *
   * @param ts_ Timestamp
   * @param seq_ Sequence number
   * @param id_ Stream identifier
   * @param pos_f Joint positions in float
   * @param vel_f Joint velocities in float
   * @param eff_f Joint efforts in float
   */
  JointStateRecord(
    const Timestamp& ts_,
    uint64_t seq_,
    std::string id_,
    const std::vector<float>& pos_f,
    const std::vector<float>& vel_f,
    const std::vector<float>& eff_f)
  {
    ts = ts_;
    seq = seq_;
    id = std::move(id_);
    positions = pos_f;
    velocities = vel_f;
    efforts = eff_f;
  }
};


/**
 * @brief 2D odometry state (pose + velocity), mirroring nav_msgs/Odometry.
 *
 * TODO(shantanuparab-tr): Revisit this record's name and shape. `lift_velocity`
 * below is not 2D odometry and does not mirror nav_msgs/Odometry either — it is
 * vertical motion carried here because a base that reports it has nowhere else
 * to put it, and the same argument would drag in every other non-planar thing a
 * base measures. Either this becomes a record whose name admits it describes
 * base state generally, or the non-planar axes move to a record of their own.
 * Battery telemetry was proposed alongside the lift and deliberately left out
 * for exactly this reason.
 */
struct Odometry2DRecord : public RecordBase {
  /// @brief 2D pose in the odom frame.
  struct Pose {
    /// @brief Position along x-axis (m)
    float x{0.f};
    /// @brief Position along y-axis (m)
    float y{0.f};
    /// @brief Heading angle (rad)
    float theta{0.f};
  } pose;

  /// @brief Body-frame twist.
  struct Twist {
    /// @brief Linear velocity along x (m/s)
    float linear_x{0.f};
    /// @brief Linear velocity along y (m/s)
    float linear_y{0.f};
    /// @brief Angular velocity around z (rad/s)
    float angular_z{0.f};
  } twist;

  /// @brief Vertical lift velocity (m/s), positive up.
  ///
  /// Outside the 2D twist above because a lift is not planar motion. Zero on
  /// bases without one, so a consumer may read it unconditionally. See the TODO
  /// on this record for why it sitting here at all is provisional.
  float lift_velocity{0.f};

  // Optional base state below: unset when the base has not reported it. Times are the
  // base controller's sample times mapped onto the host realtime clock by its driver.

  /// @brief Lift height above its bottom soft bound (m); unset until the lift homes
  std::optional<float> lift_position;

  /// @brief Sample time of the lift state
  std::optional<Timespec> lift_time;

  /// @brief Odometry the base driver fuses from its sensors
  struct FusedOdometry {
    /// @brief Sample time
    Timespec time{};
    /// @brief Pose in the world frame: x, y in m, theta in rad
    Pose pose{};
    /// @brief Twist in the base frame: m/s, m/s, rad/s
    Twist twist{};
    /// @brief Linear acceleration along x in the base frame (m/s^2)
    float acceleration_x{0.f};
    /// @brief Linear acceleration along y in the base frame (m/s^2)
    float acceleration_y{0.f};
  };
  /// @brief Fused odometry; unset until the driver publishes one
  std::optional<FusedOdometry> fused_odometry;

  /// @brief Drive velocity (m/s) and steering angle (rad) of each swerve module
  struct Wheels {
    /// @brief Sample time
    Timespec time{};
    float front_left_velocity{0.f};
    float front_left_pivot_angle{0.f};
    float front_right_velocity{0.f};
    float front_right_pivot_angle{0.f};
    float back_velocity{0.f};
    float back_pivot_angle{0.f};
  };
  /// @brief Wheel module state; unset until the base reports it
  std::optional<Wheels> wheels;

  /// @brief Battery state
  struct Battery {
    /// @brief Voltage (V)
    float voltage{0.f};
    /// @brief Current (A), positive when discharging
    float current{0.f};
    /// @brief State of charge (%)
    float percent{0.f};
    /// @brief Temperature (degrees Celsius)
    float temperature{0.f};
    /// @brief 0 stationary, 1 charging, 2 discharging
    uint32_t charging_state{0};
  };
  /// @brief Battery state; unset if the producer does not report it
  std::optional<Battery> battery;

  /// @brief Radio controller inputs: sticks and knobs in [-1, 1], switches 1 down,
  ///        0 middle, -1 up
  struct Radio {
    float left_stick_x{0.f};
    float left_stick_y{0.f};
    float right_stick_x{0.f};
    float right_stick_y{0.f};
    float knob_a{0.f};
    float knob_b{0.f};
    int32_t switch_a{0};
    int32_t switch_b{0};
    int32_t switch_c{0};
    int32_t switch_d{0};
  };
  /// @brief Radio controller inputs; unset if the producer does not report them
  std::optional<Radio> radio;

  /// @brief One output channel of the power hub
  struct PowerHubChannel {
    /// @brief Current (A)
    float current{0.f};
    /// @brief Switch temperature (degrees Celsius)
    float temperature{0.f};
    /// @brief 0 off, 1 starting, 2 on, 3 fault
    uint32_t state{0};
    /// @brief Latched fault bits, as the base reports them
    uint32_t faults{0};
  };
  /// @brief Power hub state; its channels power the swerve modules (1), the lift (2)
  ///        and the arms (3 and 4)
  struct PowerHub {
    /// @brief Whether the hub answered the base within the last second
    bool connected{false};
    /// @brief 0 idle, 1 initializing, 2 running
    uint32_t state{0};
    /// @brief Hub flag bits, as the base reports them
    uint32_t flags{0};
    /// @brief Channels 1 to 4, in order
    std::vector<PowerHubChannel> channels;
  };
  /// @brief Power hub state; unset if the producer does not report it
  std::optional<PowerHub> power_hub;
};

/// @brief Severity of a log line
enum class LogLevel : uint8_t {
  /// @brief Informational output
  Info = 0,
  /// @brief A warning, or any line written to stderr that is not an error
  Warning = 1,
  /// @brief An error, fault or failure
  Error = 2,
};

/// @brief Output stream a log line was written to
enum class LogStream : uint8_t {
  /// @brief Standard output
  Stdout = 0,
  /// @brief Standard error
  Stderr = 1,
};

/**
 * @brief One line the recording process wrote to stdout or stderr.
 *
 * `ts.realtime` and `ts.monotonic` are when the line was captured.
 */
struct LogRecord : public RecordBase {
  /// @brief Severity, classified from the stream and the text
  LogLevel level{LogLevel::Info};
  /// @brief Stream the line was written to
  LogStream stream{LogStream::Stdout};
  /// @brief The line, without its newline
  std::string text;
};

/**
 * @brief One sample from an inertial measurement unit.
 *
 * The motion fields follow ROS sensor_msgs/Imu and are in the sensor's frame.
 * `ts.device` holds the sample time the device reported, and `ts.realtime` and
 * `ts.monotonic` the time the host received it.
 */
struct ImuRecord : public RecordBase {
  /// @brief Orientation quaternion, x component
  double orientation_x{0.0};
  /// @brief Orientation quaternion, y component
  double orientation_y{0.0};
  /// @brief Orientation quaternion, z component
  double orientation_z{0.0};
  /// @brief Orientation quaternion, w component
  double orientation_w{1.0};

  /// @brief Angular velocity about x (rad/s)
  double angular_velocity_x{0.0};
  /// @brief Angular velocity about y (rad/s)
  double angular_velocity_y{0.0};
  /// @brief Angular velocity about z (rad/s)
  double angular_velocity_z{0.0};

  /// @brief Linear acceleration along x (m/s^2), gravity included
  double linear_acceleration_x{0.0};
  /// @brief Linear acceleration along y (m/s^2), gravity included
  double linear_acceleration_y{0.0};
  /// @brief Linear acceleration along z (m/s^2), gravity included
  double linear_acceleration_z{0.0};

  /// @brief Sequence number the device gave this sample. A gap means samples
  ///        were lost before they reached the host.
  uint32_t device_sequence{0};

  /// @brief Sample time on the device's own clock, in microseconds. Its width
  ///        and wrap period depend on the device.
  uint64_t device_time_us{0};

  /// @brief Sample period the device measured, in microseconds. 0 if the
  ///        device does not report it.
  uint32_t sample_period_us{0};

  /// @brief Samples the device has dropped since it started
  uint32_t device_dropped{0};
};

/**
 * @brief Image frame payload.
 */
struct ImageRecord : public RecordBase {
  /// @brief Pixel width
  uint32_t width{0};

  /// @brief Pixel height
  uint32_t height{0};

  /// @brief Channels (1=gray,3=RGB,...)
  uint32_t channels{0};

  /// @brief Encoding string (e.g., "rgb8")
  std::string encoding;

  /// @brief Image data stored as OpenCV matrix (reference-counted internally)
  cv::Mat image;

  // ── Optional depth fields (populated only by depth-capable producers) ──

  /// @brief Depth image aligned to color frame (CV_16UC1, Z16 raw units)
  ///        std::nullopt when producer does not provide depth.
  std::optional<cv::Mat> depth_image;

  /// @brief Scale factor: multiply raw Z16 value by this to get meters.
  ///        Only meaningful when depth_image.has_value().
  std::optional<float> depth_scale;

  /// @brief The camera's own frame counter, which increments once per captured frame.
  ///        A jump of more than one between records means frames were lost on the
  ///        camera side. std::nullopt when the camera does not report one.
  std::optional<uint64_t> device_frame_number;

  // ── Convenience accessors ──

  /// @brief Check if this record contains depth data
  bool has_depth() const { return depth_image.has_value(); }
};
}  // namespace trossen::data

#endif  // TROSSEN_SDK__DATA__RECORD_HPP
