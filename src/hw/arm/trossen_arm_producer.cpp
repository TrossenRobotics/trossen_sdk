/**
 * @file arm_producer.cpp
 * @brief Implementation of TrossenArmProducer that emits joint states from a Trossen Arm via
 * TrossenArmDriver.
 */

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>
#include <stdexcept>

#include "trossen_sdk/hw/arm/trossen_arm_producer.hpp"
#include "trossen_sdk/hw/arm/trossen_arm_component.hpp"
#include "trossen_sdk/runtime/producer_registry.hpp"

namespace trossen::hw::arm {

namespace {

/// @brief Whether a robot output header carries the controller time mapped onto the host
///        realtime clock
template <typename Header>
constexpr bool kHasHostTimestamp = requires(Header header) { header.host_timestamp; };

/// @brief Whether the installed libtrossen_arm maps controller time onto the host clock
constexpr bool kDriverMapsDeviceTime = kHasHostTimestamp<trossen_arm::RobotOutput::Header>;

/// @brief The controller time of a robot output on the host realtime clock
///
/// @param header Robot output header
/// @return Nanoseconds since the Unix epoch, or 0 if the driver has no estimate yet or
///         does not map controller time
template <typename Header>
int64_t host_mapped_ns(const Header& header) {
  if constexpr (kHasHostTimestamp<Header>) {
    return header.host_timestamp;
  } else {
    return 0;
  }
}

/// @brief Convert doubles to the record's floats
std::vector<float> to_floats(const std::vector<double>& values) {
  return std::vector<float>(values.begin(), values.end());
}

/// @brief Convert a fixed array of doubles to the record's floats
template <size_t N>
std::vector<float> to_floats(const std::array<double, N>& values) {
  return std::vector<float>(values.begin(), values.end());
}

/// @brief Copy the normalized joint values, which libtrossen_arm reports from 1.15
template <typename Output>
void copy_normalized(const Output& output, data::JointStateRecord& rec) {
  if constexpr (requires { output.joint.all.normalized_positions; }) {
    rec.normalized_positions = to_floats(output.joint.all.normalized_positions);
    rec.normalized_velocities = to_floats(output.joint.all.normalized_velocities);
    rec.normalized_efforts = to_floats(output.joint.all.normalized_efforts);
  }
}

/// @brief Whether an arm model carries a Glide handle; libtrossen_arm has the Glide
///        models from 1.15
template <typename Model>
bool has_glide_handle(Model model) {
  if constexpr (requires { Model::glide_left; Model::glide_right; }) {
    return model == Model::glide_left || model == Model::glide_right;
  } else {
    return false;
  }
}

/// @brief The Glide handle's inputs from a robot output
template <typename Output>
data::GlideHandleInput glide_input_of(const Output& output) {
  data::GlideHandleInput input;
  if constexpr (requires { output.glide_handle_io_report; }) {
    const auto& report = output.glide_handle_io_report;
    input.button_top = report.button_top_pressed;
    input.button_left = report.button_left_pressed;
    input.button_bottom = report.button_bottom_pressed;
    input.button_right = report.button_right_pressed;
    input.joystick_pressed = report.joystick_pressed;
    input.joystick_x = static_cast<float>(report.joystick_x);
    input.joystick_y = static_cast<float>(report.joystick_y);
    input.button_led_fault = report.button_led_fault;
    input.command_refused = report.command_refused;
  }
  return input;
}

}  // namespace

TrossenArmProducer::TrossenArmProducer(
  std::shared_ptr<hw::HardwareComponent> hardware,
  const nlohmann::json& config) {
  // Validate hardware component
  if (!hardware) {
    throw std::invalid_argument("TrossenArmProducer: hardware component cannot be null");
  }

  // Dynamic cast to TrossenArmComponent
  auto arm_component = std::dynamic_pointer_cast<TrossenArmComponent>(hardware);
  if (!arm_component) {
    throw std::invalid_argument(
      "TrossenArmProducer: hardware must be TrossenArmComponent, got: " + hardware->get_type());
  }

  // Extract driver
  driver_ = arm_component->get_hardware();
  if (!driver_) {
    throw std::invalid_argument("TrossenArmProducer: TrossenArmComponent has null driver");
  }

  // Parse JSON config into Config struct
  cfg_.stream_id = config.value("stream_id", "joint_states");
  cfg_.use_device_time = config.value("use_device_time", false);
  if (cfg_.use_device_time && !kDriverMapsDeviceTime) {
    std::cerr << "[TrossenArmProducer] '" << cfg_.stream_id << "': this libtrossen_arm has no "
              << "clock sync (RobotOutput::Header::host_timestamp), so only the controller's "
              << "own counter is recorded, in device_raw; install the clock sync build to "
              << "also record it on the host realtime clock" << std::endl;
  }

  // Preallocate buffers based on number of joints
  pos_d_.resize(driver_->get_num_joints());
  vel_d_.resize(driver_->get_num_joints());
  eff_d_.resize(driver_->get_num_joints());

  // Initial read to populate robot_output state
  robot_output_ = driver_->get_robot_output();
  has_glide_handle_ = has_glide_handle(arm_component->get_model());

  // Populate metadata
  metadata_.type = "arm";
  metadata_.id = cfg_.stream_id;
  metadata_.name = "Trossen Arm Producer";
  metadata_.description = "Produces joint states from a Trossen Arm via TrossenArmDriver";
  metadata_.arm_model = "WIDOWX_AI";
  size_t n = driver_->get_num_joints();
  metadata_.joint_names.clear();
  for (size_t i = 0; i < n; ++i) {
    metadata_.joint_names.push_back("joint_" + std::to_string(i));
  }
  metadata_.gripper_type = "STANDARD";
}

void TrossenArmProducer::poll(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  if (!driver_) {
    return;
  }

  // Read robot output, save timestamp and joint states
  robot_output_ = driver_->get_robot_output();
  uint64_t device_ts = robot_output_.header.timestamp;
  // TODO(shantanuparab-tr): Get actions from the leader arm
  pos_d_ = robot_output_.joint.all.positions;
  vel_d_ = robot_output_.joint.all.velocities;
  eff_d_ = robot_output_.joint.all.efforts;

  // Create record with appropriate timestamp. The host clocks always record delivery;
  // the controller's own sample time goes in the device field beside them, never over
  // them, so a stalled read is still detectable by comparing the two.
  data::Timestamp ts;
  uint64_t mono_now = data::now_mono().to_ns();
  ts.monotonic = data::now_mono();
  ts.realtime = data::now_real();
  // The driver maps the controller's sample time onto the host realtime clock from the
  // round trips of its own exchanges, and reports 0 until it has an estimate.
  const int64_t mapped_ns = host_mapped_ns(robot_output_.header);
  if (cfg_.use_device_time && mapped_ns > 0) {
    ts.device = data::Timespec::from_ns(static_cast<uint64_t>(mapped_ns));
    ts.device_clock = data::DeviceClock::HostMapped;
  }
  if (cfg_.use_device_time && device_ts != 0) {
    ts.device_raw = data::Timespec::from_ns(device_ts * data::US_TO_NS);
    ts.device_raw_clock = data::DeviceClock::Uptime;
  }

  // Create and populate JointStateRecord
  auto rec = std::make_shared<data::JointStateRecord>();
  rec->ts = ts;
  rec->seq = seq_++;
  rec->id = cfg_.stream_id;
  // Convert double->float
  rec->positions.reserve(pos_d_.size());
  rec->velocities.reserve(vel_d_.size());
  rec->efforts.reserve(eff_d_.size());
  rec->positions.clear();
  rec->velocities.clear();
  rec->efforts.clear();
  for (double v : pos_d_) {
    rec->positions.push_back(static_cast<float>(v));
  }
  for (double v : vel_d_) {
    rec->velocities.push_back(static_cast<float>(v));
  }
  for (double v : eff_d_) {
    rec->efforts.push_back(static_cast<float>(v));
  }
  const auto& joints = robot_output_.joint.all;
  rec->external_efforts = to_floats(joints.external_efforts);
  rec->compensation_efforts = to_floats(joints.compensation_efforts);
  rec->rotor_temperatures = to_floats(joints.rotor_temperatures);
  rec->driver_temperatures = to_floats(joints.driver_temperatures);
  copy_normalized(robot_output_, *rec);
  rec->cartesian_positions = to_floats(robot_output_.cartesian.positions);
  rec->cartesian_velocities = to_floats(robot_output_.cartesian.velocities);
  rec->cartesian_external_efforts = to_floats(robot_output_.cartesian.external_efforts);
  rec->device_sequence = robot_output_.header.id;
  if (has_glide_handle_) rec->glide_input = glide_input_of(robot_output_);

  emit(rec);
  ++stats_.produced;
}

// Register producer with registry
REGISTER_PRODUCER(TrossenArmProducer, "trossen_arm");

}  // namespace trossen::hw::arm
