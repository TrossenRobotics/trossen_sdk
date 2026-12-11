/**
 * @file trossen_arm_component.cpp
 * @brief Implementation of TrossenArmComponent.
 */

#include "trossen_sdk/hw/arm/trossen_arm_component.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"
// For parse_nullable_limits: the null-means-unclamped encoding has to agree
// between the config struct and this parse, so it lives in one place.
#include "trossen_sdk/configuration/types/hardware/arm_config.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace trossen::hw::arm {

namespace {
/// Monotonic seconds, for the command filter's sample timestamps. Only
/// differences between successive calls matter, so the epoch is irrelevant —
/// but the clock must be steady, since a wall-clock step (NTP, DST) would
/// otherwise appear as a huge dt and momentarily disable the smoothing.
double now_seconds() {
  using std::chrono::duration;
  using std::chrono::steady_clock;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

/// Most time, in seconds, credited to one write by the command velocity limit: about
/// three teleop ticks at 1000 Hz. After a stall the command catches up over several
/// writes at the limit instead of covering the whole stall in one jump.
constexpr double kMaxLimitStepS{0.003};

/// Resolve a model name against the driver's own Model <-> name map, so every
/// model the installed driver knows is accepted and the set cannot drift when
/// the driver adds one.
///
/// A narrower hardcoded list is exactly why `pro` followers and the Glide
/// handles were unusable: their configs named those models, and the check
/// rejected them before the driver ever saw them.
trossen_arm::Model resolve_model(const std::string& name) {
  for (const auto& [model, model_name] : trossen_arm::MODEL_NAME) {
    if (model_name == name) return model;
  }
  std::string valid;
  for (const auto& [_, model_name] : trossen_arm::MODEL_NAME) {
    valid += (valid.empty() ? "" : ", ") + model_name;
  }
  throw std::runtime_error(
    "TrossenArmComponent: Unknown model: " + name + " (valid: " + valid + ")");
}

/// One selectable end effector.
///
/// Tabled rather than looked up, because the driver publishes MODEL_NAME for
/// models but has no equivalent for end effectors — they are `static constexpr`
/// members with no names attached. So this list must be extended by hand when
/// the driver adds a gripper, which is the opposite of resolve_model() above and
/// worth knowing before wondering why the two differ.
///
/// `is_leader` selects gravity compensation over position mode in
/// prepare_for_teleop(), so it is behaviour rather than a label: only the
/// `_leader` variants are hand-guided. A `_base` or `_follower` gripper is
/// commanded.
///
/// `has_gripper` is false only for `no_gripper`, which tells the controller
/// that nothing is mounted at the flange. The driver still reports 7 joints
/// then, but the gripper channel takes no commands and reads back nothing
/// useful, so every command path switches to the arm-only calls.
struct EndEffectorEntry {
  const char*                     name;
  const trossen_arm::EndEffector* end_effector;
  bool                            is_leader;
  bool                            has_gripper;
};

// Short alias purely to keep the table inside the 100-column limit; the
// qualified name is trossen_arm::StandardEndEffector.
using SEE = trossen_arm::StandardEndEffector;

// Adds one entry when the installed driver defines that end effector. libtrossen_arm adds and
// drops names between releases (1.15 has no core_* or pro_* base/leader/follower, 1.11 has no
// Glide triggers) and installs no version header to test, so each name is checked against the
// driver's own type. Inside a template the false branch is discarded, so a missing name is
// simply not offered: configuring with it fails with the list of names this driver has.
#define TROSSEN_SDK_END_EFFECTOR(NAME, IS_LEADER, HAS_GRIPPER)              \
  if constexpr (requires { &E::NAME; }) {                                   \
    entries.push_back({#NAME, &E::NAME, IS_LEADER, HAS_GRIPPER});           \
  }

template <typename E>
std::vector<EndEffectorEntry> available_end_effectors() {
  std::vector<EndEffectorEntry> entries;
  TROSSEN_SDK_END_EFFECTOR(wxai_v0_base,     false, true)
  TROSSEN_SDK_END_EFFECTOR(wxai_v0_leader,   true,  true)
  TROSSEN_SDK_END_EFFECTOR(wxai_v0_follower, false, true)
  TROSSEN_SDK_END_EFFECTOR(vxai_v0_base,     false, true)
  TROSSEN_SDK_END_EFFECTOR(no_gripper,       false, false)
  TROSSEN_SDK_END_EFFECTOR(core_base,        false, true)
  TROSSEN_SDK_END_EFFECTOR(core_leader,      true,  true)
  TROSSEN_SDK_END_EFFECTOR(core_follower,    false, true)
  TROSSEN_SDK_END_EFFECTOR(pro_base,         false, true)
  TROSSEN_SDK_END_EFFECTOR(pro_leader,       true,  true)
  TROSSEN_SDK_END_EFFECTOR(pro_follower,     false, true)
  // Rivet hardware, from trossen_arm 1.15: a compliant follower gripper carrying a wrist
  // ZED X Nano, and the Glide leaders' trigger grippers. They set the mass, inertia and gripper
  // geometry the controller uses, so a Glide must not be configured as wxai_v0_leader.
  TROSSEN_SDK_END_EFFECTOR(pro_follower_compliant_zed_x_nano, false, true)
  TROSSEN_SDK_END_EFFECTOR(glide_left_trigger,  true, true)
  TROSSEN_SDK_END_EFFECTOR(glide_right_trigger, true, true)
  return entries;
}

#undef TROSSEN_SDK_END_EFFECTOR

const std::vector<EndEffectorEntry> kEndEffectors = available_end_effectors<SEE>();

const EndEffectorEntry& resolve_end_effector(const std::string& name) {
  for (const auto& entry : kEndEffectors) {
    if (name == entry.name) return entry;
  }
  std::string valid;
  for (const auto& entry : kEndEffectors) {
    valid += (valid.empty() ? "" : ", ");
    valid += entry.name;
  }
  throw std::runtime_error(
    "TrossenArmComponent: Unknown end_effector: " + name + " (valid: " + valid + ")");
}
}  // namespace

void TrossenArmComponent::configure(const nlohmann::json& config) {
  // Parse IP address
  if (!config.contains("ip_address")) {
    throw std::runtime_error("TrossenArmComponent: 'ip_address' is required in config");
  }
  ip_address_ = config.at("ip_address").get<std::string>();

  // Parse model
  if (!config.contains("model")) {
    throw std::runtime_error("TrossenArmComponent: 'model' is required in config");
  }
  model_str_ = config.at("model").get<std::string>();
  const trossen_arm::Model model = resolve_model(model_str_);
  model_ = model;

  // Parse end effector
  if (!config.contains("end_effector")) {
    throw std::runtime_error("TrossenArmComponent: 'end_effector' is required in config");
  }
  end_effector_str_ = config.at("end_effector").get<std::string>();
  const auto& ee_entry = resolve_end_effector(end_effector_str_);
  const trossen_arm::EndEffector end_effector = *ee_entry.end_effector;
  is_leader_ = ee_entry.is_leader;
  has_gripper_ = ee_entry.has_gripper;

  // Create and configure driver
  driver_ = std::make_shared<trossen_arm::TrossenArmDriver>();

  try {
    driver_->configure(model, end_effector, ip_address_, true);
  } catch (const std::exception& e) {
    throw std::runtime_error(
      "TrossenArmComponent: Failed to configure driver: " + std::string(e.what()));
  }

  // Optional teleop tuning — used by stage() / end_teleop().
  if (config.contains("staged_position")) {
    auto pos = config.at("staged_position").get<std::vector<float>>();
    if (pos.size() != static_cast<size_t>(driver_->get_num_joints())) {
      throw std::runtime_error(
        "TrossenArmComponent: 'staged_position' length (" +
        std::to_string(pos.size()) + ") must match joint count (" +
        std::to_string(driver_->get_num_joints()) + ")");
    }
    staged_position_ = std::move(pos);
  }
  if (config.contains("staging_time_s")) {
    staging_time_s_ = config.at("staging_time_s").get<float>();
    if (staging_time_s_ < 0.0f || !std::isfinite(staging_time_s_)) {
      throw std::runtime_error(
        "TrossenArmComponent: 'staging_time_s' must be non-negative and finite");
    }
  }
  if (config.contains("episode_lifecycle_enabled")) {
    episode_lifecycle_enabled_ = config.at("episode_lifecycle_enabled").get<bool>();
  }
  if (config.contains("write_moving_time_s")) {
    write_moving_time_s_ = config.at("write_moving_time_s").get<float>();
    if (write_moving_time_s_ < 0.0f || !std::isfinite(write_moving_time_s_)) {
      throw std::runtime_error(
        "TrossenArmComponent: 'write_moving_time_s' must be non-negative and finite");
    }
  }

  if (config.contains("actuated")) {
    actuated_ = config.at("actuated").get<bool>();
  }
  if (config.contains("max_command_velocity_rad_s")) {
    max_command_velocity_rad_s_ = config.at("max_command_velocity_rad_s").get<float>();
    if (max_command_velocity_rad_s_ < 0.0f || !std::isfinite(max_command_velocity_rad_s_)) {
      throw std::runtime_error(
        "TrossenArmComponent: 'max_command_velocity_rad_s' must be non-negative and finite");
    }
  }

  const size_t njoints = static_cast<size_t>(driver_->get_num_joints());

  // ── Gripper force feedback ───────────────────────────────────────────────
  // Leader-only reverse channel: the follower's measured grasp effort pushes back on this
  // gripper. Off unless a "gripper_feedback" block is given.
  gripper_feedback_.reset();
  for (const char* old_key : {"gripper_force_feedback", "gripper_feedback_leader_max",
                              "gripper_feedback_follower_max", "gripper_feedback_offset"}) {
    if (config.contains(old_key)) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': '" + old_key + "' is replaced by "
        "the \"gripper_feedback\" block; remove it");
    }
  }
  if (config.contains("gripper_feedback")) {
    // Rendering effort needs the gripper in effort mode, which only the passive
    // leader sets up. An actuated arm keeps its gripper in position mode (follower)
    // or external-effort mode (leader), and the driver rejects every effort command
    // in either, which would stop the teleop mirror on its first tick.
    if (!has_gripper_ || actuated_) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': 'gripper_feedback' needs a passive "
        "leader with a gripper ('actuated': false); remove the block from this arm");
    }
    teleop::GripperFeedbackConfig feedback_cfg;
    try {
      config.at("gripper_feedback").get_to(feedback_cfg);
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': " + e.what());
    }
    feedback_cfg.validate(get_identifier());
    gripper_feedback_.emplace(feedback_cfg);
  }

  // ── Contact haptics ──────────────────────────────────────────────────────
  // Leader-only: the follower's wrist twist drives this handle's vibration motor. Off unless a
  // "haptics" block is given.
  haptics_.reset();
  if (config.contains("haptics")) {
    if (actuated_) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': 'haptics' needs a Glide leader "
        "('actuated': false); remove the block from this arm");
    }
    teleop::ContactHapticsConfig haptics_cfg;
    try {
      config.at("haptics").get_to(haptics_cfg);
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': " + e.what());
    }
    haptics_cfg.validate(get_identifier());
    haptics_.emplace(haptics_cfg);
  }

  // ── Teleop gripper scaling (leader) ──────────────────────────────────────
  // Maps this leader's gripper reading onto the follower's gripper range, e.g. a Glide trigger
  // in radians onto a follower gripper in metres, as the Rivet LeRobot teleop does.
  if (config.contains("gripper_input_max") || config.contains("gripper_output_max")) {
    gripper_input_max_ = config.value("gripper_input_max", 0.0f);
    gripper_output_max_ = config.value("gripper_output_max", 0.0f);
    if (!(std::isfinite(gripper_input_max_) && gripper_input_max_ > 0.0f &&
          std::isfinite(gripper_output_max_) && gripper_output_max_ > 0.0f)) {
      throw std::runtime_error(
        "TrossenArmComponent: 'gripper_input_max' and 'gripper_output_max' must both be "
        "set and positive");
    }
    if (!has_gripper_) {
      throw std::runtime_error(
        "TrossenArmComponent: gripper scaling needs a gripper, and this arm is "
        "configured as 'no_gripper'");
    }
  }

  // ── Host-side command clamp ──────────────────────────────────────────────
  // Bounds what teleop is allowed to ask for, independently of the arm's own
  // operating limits. NaN entries (JSON null) mean "leave this joint alone", so
  // unlike the tolerances below a partially-specified array is the normal case.
  {
    auto parse_clamp = [&](const char* key, std::vector<float>& dst) {
      if (!config.contains(key)) return;
      dst = configuration::ArmConfig::parse_nullable_limits(config.at(key));
      if (!dst.empty() && dst.size() != njoints) {
        throw std::runtime_error(
          std::string("TrossenArmComponent: '") + key + "' length (" +
          std::to_string(dst.size()) + ") must match joint count (" +
          std::to_string(njoints) + ")");
      }
    };
    parse_clamp("command_position_min", command_position_min_);
    parse_clamp("command_position_max", command_position_max_);
    // An inverted pair would clamp the joint to a single unreachable value and
    // look like a dead axis at runtime, so reject it here where the key names
    // are still available to say which joint is wrong.
    for (size_t j = 0; j < njoints; ++j) {
      const bool has_min =
        j < command_position_min_.size() && !std::isnan(command_position_min_[j]);
      const bool has_max =
        j < command_position_max_.size() && !std::isnan(command_position_max_[j]);
      if (has_min && has_max && command_position_min_[j] > command_position_max_[j]) {
        throw std::runtime_error(
          "TrossenArmComponent: command clamp for joint " + std::to_string(j) +
          " has min (" + std::to_string(command_position_min_[j]) + ") above max (" +
          std::to_string(command_position_max_[j]) + "), which would pin the joint");
      }
    }
  }

  // ── Controller limit tolerances ──────────────────────────────────────────
  // Read the controller's current limits and override only the tolerance fields
  // that were configured, so an unset field keeps its firmware default. The
  // controller does not persist these across a power cycle, which is why they
  // are pushed on every configure() rather than once at commissioning.
  {
    auto parse_tolerance = [&](const char* key, std::vector<float>& dst) {
      if (!config.contains(key)) return;
      dst = config.at(key).get<std::vector<float>>();
      if (!dst.empty() && dst.size() != njoints) {
        throw std::runtime_error(
          std::string("TrossenArmComponent: '") + key + "' length (" +
          std::to_string(dst.size()) + ") must match joint count (" +
          std::to_string(njoints) + ")");
      }
    };
    parse_tolerance("position_tolerance", position_tolerance_);
    parse_tolerance("velocity_tolerance", velocity_tolerance_);
    parse_tolerance("effort_tolerance", effort_tolerance_);

    if (!position_tolerance_.empty() || !velocity_tolerance_.empty() ||
        !effort_tolerance_.empty()) {
      auto limits = driver_->get_joint_limits();
      for (size_t j = 0; j < njoints && j < limits.size(); ++j) {
        if (!position_tolerance_.empty()) {
          limits[j].position_tolerance = position_tolerance_[j];
        }
        if (!velocity_tolerance_.empty()) {
          limits[j].velocity_tolerance = velocity_tolerance_[j];
        }
        if (!effort_tolerance_.empty()) {
          limits[j].effort_tolerance = effort_tolerance_[j];
        }
      }
      try {
        driver_->set_joint_limits(limits);
      } catch (const std::exception& e) {
        throw std::runtime_error(
          "TrossenArmComponent: Failed to set joint limits: " + std::string(e.what()));
      }
    }
  }

  // ── Command smoothing ────────────────────────────────────────────────────
  // Opt-in one-Euro low-pass on write_joint() commands. Off unless asked for:
  // it trades lag for jitter rejection, which is only a good trade when the
  // command source is genuinely noisy (a hand-held leader), not when it is an
  // SDK-side trajectory or a policy.
  if (config.contains("smoothing_enabled")) {
    smoothing_enabled_ = config.at("smoothing_enabled").get<bool>();
  }
  if (config.contains("smoothing_gripper")) {
    smoothing_gripper_ = config.at("smoothing_gripper").get<bool>();
  }
  {
    // Validate the tuning whenever it is present, even if smoothing is
    // currently off — a typo in a disabled block should still be reported
    // rather than lying dormant until someone flips the feature on.
    auto parse_positive = [&](const char* key, float& dst) {
      if (!config.contains(key)) return;
      dst = config.at(key).get<float>();
      if (dst <= 0.0f || !std::isfinite(dst)) {
        throw std::runtime_error(
          std::string("TrossenArmComponent: '") + key + "' must be positive and finite");
      }
    };
    // Zero is rejected rather than passed through: it makes the filter's alpha
    // zero, which freezes the output at the first sample forever instead of
    // failing.
    parse_positive("smoothing_min_cutoff_hz", smoothing_min_cutoff_hz_);
    parse_positive("smoothing_d_cutoff_hz", smoothing_d_cutoff_hz_);
    // beta may legitimately be zero — that is a plain (non-adaptive) low-pass.
    if (config.contains("smoothing_beta")) {
      smoothing_beta_ = config.at("smoothing_beta").get<float>();
      if (smoothing_beta_ < 0.0f || !std::isfinite(smoothing_beta_)) {
        throw std::runtime_error(
          "TrossenArmComponent: 'smoothing_beta' must be non-negative and finite");
      }
    }
  }

  // Size the command filter to this arm's joint count. Left default-constructed
  // (size 0) when smoothing is off, so the disabled path allocates nothing.
  //
  // The gripper is excluded by sizing the filter one element short rather than
  // by filtering and then discarding: VecOneEuroFilter only touches the first
  // size() elements, so the gripper's raw command passes through untouched and
  // no filter state is advanced for it.
  if (smoothing_enabled_) {
    const size_t nfilt = (smoothing_gripper_ || njoints == 0) ? njoints : njoints - 1;
    cmd_filt_ = utils::VecOneEuroFilter(
      nfilt, smoothing_min_cutoff_hz_, smoothing_beta_, smoothing_d_cutoff_hz_);
  }

  // TODO(lukeschmitt-tr): Can do other configuration like joint characteristics here if needed
}

nlohmann::json TrossenArmComponent::get_info() const {
  nlohmann::json info = {
    {"type", "trossen_arm"},
    {"ip_address", ip_address_},
    {"model", model_str_},
    {"end_effector", end_effector_str_}
  };

  return info;
}

// ── Space-specific IO ────────────────────────────────────────────────────

std::vector<float> TrossenArmComponent::read_joint() {
  if (!driver_) return {};
  const auto& positions = driver_->get_robot_output().joint.all.positions;
  return std::vector<float>(positions.begin(), positions.end());
}

std::vector<float> TrossenArmComponent::read_joint_for_teleop() {
  std::vector<float> joints = read_joint();
  if (gripper_output_max_ > 0.0f && has_gripper_ && !joints.empty()) {
    const float scaled = joints.back() / gripper_input_max_ * gripper_output_max_;
    joints.back() = std::clamp(scaled, 0.0f, gripper_output_max_);
  }
  return joints;
}

void TrossenArmComponent::write_joint(const std::vector<float>& cmd) {
  if (!driver_) return;
  if (cmd.size() != static_cast<size_t>(driver_->get_num_joints())) {
    throw std::runtime_error(
      "TrossenArmComponent::write_joint: expected " +
      std::to_string(driver_->get_num_joints()) + " joints, got " +
      std::to_string(cmd.size()));
  }
  std::vector<double> pos_d(cmd.begin(), cmd.end());
  // Clamp BEFORE filtering, to keep the filter from winding up. Either order
  // respects the band — clamping last trivially does — but filtering first lets
  // the filter's state follow the command out past the bound, and when the
  // leader comes back inside, the output stays pinned until that state has
  // travelled back. Clamping first means the filter only ever sees in-band
  // values, so the arm leaves the bound on the same tick the leader does.
  //
  // Measured against this filter, band ±1, leader parked at 3× the bound: 10 ms
  // of stick at the shipped tuning (beta 0.9), and 175 ms at beta 0 — the
  // adaptive term is what keeps the wrong order from being obviously broken,
  // which is exactly why the ordering deserves a comment.
  clamp_command(pos_d);
  // Low-pass the commanded pose before handing it to the controller, so a
  // jittery source (a hand-held leader) doesn't shake the arm. Adaptive: it
  // filters hard while the operator holds still and backs off as they move, so
  // fast motion stays responsive. This runs before the controller's own
  // goal-time interpolation, which shapes the approach rather than the target.
  if (smoothing_enabled_) {
    cmd_filt_.filter(pos_d, now_seconds());
  }
  limit_command_velocity(pos_d);
  const data::Timestamp sent_ts = data::make_timestamp_now();
  command_positions(pos_d, write_moving_time_s_, false);
  std::lock_guard<std::mutex> lock(sent_command_mutex_);
  sent_command_.ts = sent_ts;
  // A gripperless follower sends only the arm joints (see command_positions()).
  sent_command_.positions.assign(pos_d.begin(), has_gripper_ ? pos_d.end() : pos_d.end() - 1);
}

teleop::SentCommand TrossenArmComponent::sent_command() const {
  std::lock_guard<std::mutex> lock(sent_command_mutex_);
  return sent_command_;
}

std::vector<std::string> TrossenArmComponent::command_names() const {
  std::vector<std::string> names;
  const int joints = driver_ ? driver_->get_num_joints() : 0;
  const int sent = has_gripper_ ? joints : joints - 1;
  for (int i = 0; i < sent; ++i) names.push_back("joint_" + std::to_string(i));
  return names;
}

void TrossenArmComponent::set_modes(trossen_arm::Mode mode) {
  if (has_gripper_) {
    driver_->set_all_modes(mode);
  } else {
    driver_->set_arm_modes(mode);
  }
}

void TrossenArmComponent::command_positions(
  const std::vector<double>& positions, double goal_time, bool blocking) {
  if (has_gripper_) {
    driver_->set_all_positions(positions, goal_time, blocking);
    return;
  }
  // The gripper is the last joint. A command still carries it when the leader
  // has a gripper (a Glide handle driving a gripperless follower), so it is
  // dropped here rather than rejected.
  driver_->set_arm_positions(
    std::vector<double>(positions.begin(), positions.end() - 1), goal_time, blocking);
}

void TrossenArmComponent::limit_command_velocity(std::vector<double>& pos) {
  if (max_command_velocity_rad_s_ <= 0.0f) return;
  const double now = now_seconds();
  // The gripper is the last joint and moves in meters, so only the arm joints are limited.
  const size_t n_arm = pos.size() - 1;
  if (limited_command_.size() == n_arm) {
    const double dt = std::min(now - limited_command_s_, kMaxLimitStepS);
    const double max_step = max_command_velocity_rad_s_ * dt;
    for (size_t i = 0; i < n_arm; ++i) {
      pos[i] = std::clamp(pos[i], limited_command_[i] - max_step, limited_command_[i] + max_step);
    }
  }
  limited_command_.assign(pos.begin(), pos.begin() + static_cast<std::ptrdiff_t>(n_arm));
  limited_command_s_ = now;
}

void TrossenArmComponent::clamp_command(std::vector<double>& pos) const {
  for (size_t j = 0; j < pos.size(); ++j) {
    if (j < command_position_min_.size() && !std::isnan(command_position_min_[j])) {
      pos[j] = std::max(pos[j], static_cast<double>(command_position_min_[j]));
    }
    if (j < command_position_max_.size() && !std::isnan(command_position_max_[j])) {
      pos[j] = std::min(pos[j], static_cast<double>(command_position_max_[j]));
    }
  }
}

std::optional<teleop::ContactEffort> TrossenArmComponent::read_contact_effort() {
  if (!driver_) return std::nullopt;
  const auto& out = driver_->get_robot_output();
  // The twist is the last arm joint's (wrist roll) external effort, ahead of the gripper in
  // joint.all.
  const auto& efforts = out.joint.all.external_efforts;
  const size_t n_arm = efforts.size() - (has_gripper_ ? 1 : 0);
  if (n_arm == 0) return std::nullopt;
  teleop::ContactEffort effort;
  effort.twist_nm = static_cast<float>(efforts[n_arm - 1]);
  return effort;
}

void TrossenArmComponent::apply_contact_haptics(const teleop::ContactEffort& effort,
                                                double now_s) {
  if (!driver_ || !haptics_) return;
  {
    std::lock_guard<std::mutex> lock(readout_mutex_);
    if (std::isfinite(effort.twist_nm)) {
      readout_.twist_peak_nm = std::max(readout_.twist_peak_nm, std::abs(effort.twist_nm));
    }
  }
  const float vibration = haptics_->update(effort, now_s);
  // The handle keeps its last vibration, so only a change is sent.
  if (vibration == haptic_vibration_) return;
  trossen_arm::GlideHandleIOCommand command;
  command.vibration = vibration;
  driver_->set_glide_handle_io_command(command);
  haptic_vibration_ = vibration;
}

void TrossenArmComponent::clear_contact_haptics() {
  if (!haptics_) return;
  haptics_->reset();
  if (driver_) driver_->set_glide_handle_io_command(trossen_arm::GlideHandleIOCommand{});
  haptic_vibration_ = 0.0f;
}

std::optional<float> TrossenArmComponent::read_gripper_effort() {
  if (!driver_ || !has_gripper_) return std::nullopt;
  return static_cast<float>(driver_->get_gripper_effort());
}

void TrossenArmComponent::apply_gripper_feedback(float follower_gripper_effort) {
  if (!driver_ || !gripper_feedback_) return;
  const float trigger_velocity =
    static_cast<float>(driver_->get_robot_output().joint.gripper.velocity);
  const double now_s = std::chrono::duration<double>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
  const auto cmd = gripper_feedback_->update(follower_gripper_effort, trigger_velocity, now_s);
  {
    std::lock_guard<std::mutex> lock(readout_mutex_);
    if (std::isfinite(follower_gripper_effort)) {
      readout_.grip_peak_n = std::max(readout_.grip_peak_n, std::abs(follower_gripper_effort));
    }
    readout_.trigger_velocity_rad_s = trigger_velocity;
    readout_.trigger_effort_n = static_cast<float>(cmd.effort_n);
    readout_.oscillating = gripper_feedback_->oscillating();
  }
  driver_->set_gripper_effort(cmd.effort_n, cmd.goal_time_s, false);
}

void TrossenArmComponent::post_feedback_config(const LeaderFeedbackConfig& config) {
  if (config.haptics) {
    if (!haptics_) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': no 'haptics' block configured; "
        "start the session with one to tune it");
    }
    config.haptics->validate(get_identifier());
  }
  if (config.gripper_feedback) {
    if (!gripper_feedback_) {
      throw std::invalid_argument(
        "TrossenArmComponent '" + get_identifier() + "': no 'gripper_feedback' block "
        "configured; start the session with one to tune it");
    }
    config.gripper_feedback->validate(get_identifier());
  }
  std::lock_guard<std::mutex> lock(pending_feedback_mutex_);
  pending_feedback_ = config;
  pending_feedback_set_.store(true);
}

void TrossenArmComponent::sync_feedback_config() {
  if (!pending_feedback_set_.load()) return;
  std::lock_guard<std::mutex> lock(pending_feedback_mutex_);
  pending_feedback_set_.store(false);
  if (!pending_feedback_) return;
  if (pending_feedback_->haptics && haptics_) haptics_->set_config(*pending_feedback_->haptics);
  if (pending_feedback_->gripper_feedback && gripper_feedback_) {
    gripper_feedback_->set_config(*pending_feedback_->gripper_feedback);
  }
  pending_feedback_.reset();
}

FeedbackReadout TrossenArmComponent::take_feedback_readout() {
  std::lock_guard<std::mutex> lock(readout_mutex_);
  const FeedbackReadout out = readout_;
  readout_.twist_peak_nm = 0.0f;
  readout_.grip_peak_n = 0.0f;
  return out;
}

std::vector<float> TrossenArmComponent::read_cartesian() {
  if (!driver_) return {};
  const auto& out = driver_->get_robot_output();
  // Layout: [x, y, z, rx, ry, rz, gripper_m]. The first six come from the
  // driver's 6-DoF cartesian pose (translation + axis-angle rotation); the
  // gripper opening is tracked in joint space and appended as a scalar.
  std::vector<float> sample;
  sample.reserve(out.cartesian.positions.size() + 1);
  sample.assign(out.cartesian.positions.begin(), out.cartesian.positions.end());
  sample.push_back(static_cast<float>(out.joint.gripper.position));
  return sample;
}

void TrossenArmComponent::write_cartesian(const std::vector<float>& cmd) {
  if (!driver_ || cmd.size() < 6) return;
  std::array<double, 6> goal;
  std::copy_n(cmd.begin(), 6, goal.begin());
  driver_->set_cartesian_positions(
    goal, trossen_arm::InterpolationSpace::cartesian, 0.0, false);
  // Optional 7th element drives the gripper opening directly.
  if (cmd.size() >= 7 && has_gripper_) {
    driver_->set_gripper_position(static_cast<double>(cmd[6]), 0.0, false);
  }
}

// ── Shared lifecycle ─────────────────────────────────────────────────────

void TrossenArmComponent::prepare_for_teleop() {
  if (!driver_) return;
  // Drop filter history so a new teleop session doesn't take its first
  // derivative against a pose left over from the previous one. That difference
  // can be the whole workspace, which reads as an enormous velocity, opens the
  // adaptive cutoff wide, and effectively disables the smoothing for the first
  // ticks of the session — when the arm is nearest the operator.
  cmd_filt_.reset();
  limited_command_.clear();
  if (!actuated_) {
    // Passive leader: the arm joints have no motors, so putting them in
    // position mode is harmless and keeps their positions readable. What we
    // must NOT do is the gravity-compensation setup below — commanding
    // external effort on joints that cannot act on it is a controller error,
    // not a no-op.
    driver_->set_all_modes(trossen_arm::Mode::position);
    // The gripper is the one part of a passive leader that may have a motor,
    // and it goes to effort mode rather than position: this gripper is an
    // INPUT, read to drive the follower's, so it has to stay back-driveable.
    // Position mode would hold its setpoint and fight the operator's hand.
    // The neutral command is set explicitly, since a mode change alone would
    // leave whatever setpoint was there before, and a stale non-zero one
    // squeezes the gripper shut. With feedback on, that neutral value is the
    // curve's resting offset, so the gripper holds open from before the first
    // tick instead of going slack and then stiffening.
    if (!has_gripper_) return;
    driver_->set_gripper_mode(trossen_arm::Mode::effort);
    if (gripper_feedback_) gripper_feedback_->reset();
    driver_->set_gripper_effort(
      gripper_feedback_ ? gripper_feedback_->config().offset_n : 0.0f, 0.0, false);
    gripper_effort_engaged_ = true;
    return;
  }
  if (is_leader_) {
    // Leader: enable gravity compensation. Only a `_leader` end effector gets
    // here, and every one of those has a gripper.
    driver_->set_all_modes(trossen_arm::Mode::external_effort);
    std::vector<double> zeros(driver_->get_num_joints(), 0.0);
    driver_->set_all_external_efforts(zeros, 0.0, false);
    return;
  }
  // Follower: enter position mode. The mirror loop drives the follower's
  // joints from here.
  set_modes(trossen_arm::Mode::position);
}

void TrossenArmComponent::end_teleop() {
  if (!driver_) return;
  if (!actuated_) {
    // Passive leader: nothing to hold and nowhere to drive it. Skipping
    // straight to cleanup is not just an optimisation — the hold-and-rest
    // sequence below commands positions, which a joint with no motor cannot
    // reach, so the blocking move would wait out its full trajectory time and
    // then report an arm that never arrived.
    std::cout << "  [end_teleop] " << get_identifier()
              << ": passive leader, nothing to rest" << std::endl;
    // Release the gripper before the driver goes away: back to zero effort,
    // then braked. Leaving it in effort mode would keep the last commanded
    // value pressing on the operator's hand after the session has ended.
    if (gripper_effort_engaged_) {
      driver_->set_gripper_effort(0.0, 0.0, false);
      driver_->set_gripper_mode(trossen_arm::Mode::idle);
      gripper_effort_engaged_ = false;
    }
    driver_->cleanup();
    driver_.reset();
    return;
  }
  std::cout << "  [end_teleop] " << get_identifier()
            << ": holding pose, then returning to rest over "
            << staging_time_s_ << "s..." << std::endl;
  // Hold the current pose before resting, so the arm doesn't drop under
  // gravity on Ctrl+C before position control engages. Switch into position
  // mode and immediately command the measured pose (goal_time 0 = zero
  // displacement, since the arm is already there) to seed the position
  // setpoint to where the arm actually is, so it holds. Then drive it to rest
  // over the configured trajectory time.
  const std::vector<float> current = read_joint();
  set_modes(trossen_arm::Mode::position);
  if (!current.empty()) {
    command_positions(std::vector<double>(current.begin(), current.end()), 0.0, true);
  }
  command_positions(
    std::vector<double>(driver_->get_num_joints(), 0.0), staging_time_s_, true);
  driver_->cleanup();
  driver_.reset();
  std::cout << "  [end_teleop] " << get_identifier() << ": done" << std::endl;
}

void TrossenArmComponent::on_pre_episode() {
  // HardwareComponent per-episode hook: re-home this arm before each episode.
  // The SessionManager calls this only when is_episode_lifecycle_enabled() is
  // true, and pauses any teleop mirror around the call, so stage() can drive
  // the arm safely. stage() itself is a no-op when no staged_position is set.
  stage();
}

void TrossenArmComponent::stage() {
  if (!driver_) return;
  if (!actuated_) return;  // passive leader cannot move to a staging pose
  if (staged_position_.empty()) {
    std::cout << "  [stage] " << get_identifier()
              << ": no staged_position configured, skipping" << std::endl;
    return;
  }
  std::cout << "  [stage] " << get_identifier() << ": moving to home over "
            << staging_time_s_ << "s" << std::endl;
  set_modes(trossen_arm::Mode::position);
  std::vector<double> pos_d(staged_position_.begin(), staged_position_.end());
  // Blocking so the arm reaches home before the caller hands it to teleop
  // (gravity-comp) or starts recording; this mirrors end_teleop()'s rest move.
  command_positions(pos_d, staging_time_s_, true);
}

REGISTER_HARDWARE(TrossenArmComponent, "trossen_arm")

}  // namespace trossen::hw::arm
