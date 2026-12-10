/**
 * @file trossen_base_component.cpp
 * @brief Implementation of the Rivet swerve-base teleop follower.
 */

#include "trossen_sdk/hw/base/trossen_base_component.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "trossen_sdk/hw/hardware_registry.hpp"

namespace trossen::hw::base {

namespace ba = teleop::base_axis;

namespace {

/// How long configure() keeps clearing the base's latched faults and retrying
/// after the base first fails to come up, and the wait between tries, in seconds.
constexpr double kFaultClearWindowS{60.0};
constexpr double kFaultClearRetryS{5.0};

/// Monotonic nanoseconds. steady_clock rather than system_clock on purpose:
/// this measures an interval, and a wall-clock step (NTP settling on a Jetson
/// that just booted) must not read as a stale command.
std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// Clamp to +/-limit, mapping a non-finite request to zero. A NaN reaching
/// set_velocities() would be handed straight to the wheel controllers.
float clamp_symmetric(float value, float limit) {
  if (!std::isfinite(value)) return 0.0f;
  return std::clamp(value, -limit, limit);
}

/// Read a positive limit, rejecting zero and negatives — a zero limit would
/// silently pin an axis at standstill, which is worse to debug than a throw.
float positive_limit(const nlohmann::json& config, const char* key, float fallback,
                     const std::string& component_id) {
  if (!config.contains(key)) return fallback;
  const auto value = config.at(key).get<float>();
  if (!(value > 0.0f) || !std::isfinite(value)) {
    throw std::runtime_error(
      "TrossenBaseComponent '" + component_id + "': '" + key +
      "' must be a positive, finite number, got " + std::to_string(value));
  }
  return value;
}

/// The lift counts as at its staged position within this distance, m.
constexpr double kLiftPositionTolerance = 0.005;
/// Longest stage() waits for the lift, s.
constexpr double kLiftStagingTimeoutS = 30.0;
/// The odometry counts as zeroed within this, m and rad.
constexpr double kOdometryResetTolerance = 0.001;
/// Longest on_pre_episode() waits for the odometry to read zero, s.
constexpr double kOdometryResetTimeoutS = 1.0;
/// Longest step one command moves the lift goal for, s. A gap between commands
/// (teleop paused, the base refusing) must not turn into a jump.
constexpr double kMaxLiftStepS = 0.1;
/// How often the staging and odometry waits poll the driver.
constexpr std::chrono::milliseconds kWaitPoll{10};

/// Read a lift position, m, that must be finite and not negative.
float lift_position(const nlohmann::json& config, const char* key,
                    const std::string& component_id) {
  const auto value = config.at(key).get<float>();
  if (!std::isfinite(value) || value < 0.0f) {
    throw std::invalid_argument(
      "TrossenBaseComponent '" + component_id + "': '" + key + "' must be a "
      "finite height in m above the bottom soft bound, got " + std::to_string(value));
  }
  return value;
}

}  // namespace

TrossenBaseComponent::~TrossenBaseComponent() {
  update_running_.store(false, std::memory_order_relaxed);
  if (update_thread_.joinable()) update_thread_.join();

  // After the servicing thread is down, so the stop cannot be overwritten by a
  // queued update. A stop is sent immediately rather than on the driver's
  // command throttle, so it reaches the wire before the driver is released.
  if (driver_) {
    try {
      send(0.0f, 0.0f, 0.0f, 0.0f);
    } catch (const std::exception& e) {
      std::cerr << "TrossenBaseComponent '" << get_identifier()
                << "': failed to stop the base during teardown: " << e.what()
                << std::endl;
    }
  }
}

void TrossenBaseComponent::configure(const nlohmann::json& config) {
  const auto& id = get_identifier();

  max_linear_mps_ = positive_limit(config, "max_linear_mps", max_linear_mps_, id);
  max_angular_rps_ = positive_limit(config, "max_angular_rps", max_angular_rps_, id);
  max_lift_mps_ = positive_limit(config, "max_lift_mps", max_lift_mps_, id);
  ready_timeout_s_ = config.value("ready_timeout_s", ready_timeout_s_);

  // Not routed through positive_limit(): zero is the meaningful "disabled"
  // value here, where for a velocity limit it would be nonsense. Negative is
  // still rejected, since it could only be a typo and would silently disable a
  // check the operator believed was armed.
  command_timeout_ms_ = config.value("command_timeout_ms", command_timeout_ms_);
  if (!(command_timeout_ms_ >= 0.0) || !std::isfinite(command_timeout_ms_)) {
    throw std::runtime_error(
      "TrossenBaseComponent '" + id + "': command_timeout_ms must be a "
      "non-negative, finite number (0 disables), got " +
      std::to_string(command_timeout_ms_));
  }

  // Defaults to true, so an existing config homes exactly as it always has.
  // Opting out is for the callers that connect for a reason other than driving
  // the base -- a diagnostic, a hardware test -- where a full mechanical
  // re-home is tens of seconds spent for nothing. See the header for why it
  // must stay on for anything that then MOVES the base.
  home_on_configure_ = config.value("home_on_configure", home_on_configure_);

  const auto lift_control = config.value("lift_control", std::string("velocity"));
  if (lift_control == "velocity") {
    lift_control_ = LiftControl::kVelocity;
  } else if (lift_control == "position") {
    lift_control_ = LiftControl::kPosition;
    if (!config.contains("lift_position_min") || !config.contains("lift_position_max")) {
      throw std::invalid_argument(
        "TrossenBaseComponent '" + id + "': lift_control 'position' needs "
        "'lift_position_min' and 'lift_position_max' (m above the bottom soft bound)");
    }
    lift_position_min_ = lift_position(config, "lift_position_min", id);
    lift_position_max_ = lift_position(config, "lift_position_max", id);
    if (lift_position_min_ >= lift_position_max_) {
      throw std::invalid_argument(
        "TrossenBaseComponent '" + id + "': 'lift_position_min' must be below "
        "'lift_position_max'");
    }
  } else {
    throw std::invalid_argument(
      "TrossenBaseComponent '" + id + "': unknown lift_control '" + lift_control +
      "'; use 'velocity' or 'position'");
  }
  if (config.contains("lift_staged_position")) {
    lift_staged_position_ = lift_position(config, "lift_staged_position", id);
    if (lift_control_ == LiftControl::kPosition &&
        (*lift_staged_position_ < lift_position_min_ ||
         *lift_staged_position_ > lift_position_max_)) {
      throw std::invalid_argument(
        "TrossenBaseComponent '" + id + "': 'lift_staged_position' must be within "
        "'lift_position_min' and 'lift_position_max'");
    }
  }
  reset_odometry_on_episode_ =
    config.value("reset_odometry_on_episode", reset_odometry_on_episode_);
  use_lidar_ = config.value("use_lidar", use_lidar_);

  driver_ = std::make_shared<trossen_base::TrossenBase>();
  try {
    driver_->configure(use_lidar_, /*clear_faults=*/false, ready_timeout_s_);
  } catch (const std::exception& first) {
    // A fault latched by an earlier run (a power hub channel tripped while the
    // arms were power cycled) blocks startup until it is cleared. The driver
    // refuses to clear a fault whose condition is still present, which lasts
    // a while after the arms come back, so the clear is repeated for a while.
    std::cerr << "TrossenBaseComponent '" << id << "': base did not come up ("
              << first.what() << "); clearing latched faults and retrying for up to "
              << kFaultClearWindowS << " s" << std::endl;
    driver_.reset();
  }
  const auto clear_deadline = std::chrono::steady_clock::now() +
    std::chrono::duration<double>(kFaultClearWindowS);
  while (!driver_) {
    auto driver = std::make_shared<trossen_base::TrossenBase>();
    try {
      driver->configure(use_lidar_, /*clear_faults=*/true, ready_timeout_s_);
      driver_ = driver;
    } catch (const std::exception& e) {
      const auto retry_at = std::chrono::steady_clock::now() +
        std::chrono::duration<double>(kFaultClearRetryS);
      if (retry_at > clear_deadline) {
        throw std::runtime_error(
          "TrossenBaseComponent '" + id + "': base failed to configure within " +
          std::to_string(ready_timeout_s_) + "s, also after clearing its faults for " +
          std::to_string(kFaultClearWindowS) + "s. Check that the base is powered "
          "on, not e-stopped, and that can0 is up. " + e.what());
      }
      std::cerr << "TrossenBaseComponent '" << id << "': base still did not come up ("
                << e.what() << "); clearing latched faults and retrying in "
                << kFaultClearRetryS << " s" << std::endl;
      std::this_thread::sleep_until(retry_at);
    }
  }

  // The base refuses every motion command until the lift is homed.
  if (!driver_->is_lift_homed()) {
    driver_.reset();
    throw std::runtime_error(
      "TrossenBaseComponent '" + id + "': the lift is not homed, so the base "
      "refuses motion commands. Home it with TrossenBase::home_lift() first.");
  }

  // The firmware clamps every lift command to this parameter, so a higher limit
  // here would let last_command() report a lift speed the base never ran.
  const double lift_max = driver_->get_lift_velocity_maximum();
  if (max_lift_mps_ > lift_max) {
    driver_.reset();
    throw std::runtime_error(
      "TrossenBaseComponent '" + id + "': 'max_lift_mps' must not exceed the "
      "base's lift velocity maximum of " + std::to_string(lift_max) +
      " m/s, got " + std::to_string(max_lift_mps_));
  }

  // The lift goal starts where the lift is, so the first command holds it there.
  if (lift_control_ == LiftControl::kPosition) {
    lift_goal_ = std::clamp(static_cast<float>(driver_->get_lift_state().position),
                            lift_position_min_, lift_position_max_);
  }

  // Start from a known standstill rather than inheriting whatever the previous
  // process left the wheels doing.
  send(0.0f, 0.0f, 0.0f, 0.0f);

  update_running_.store(true, std::memory_order_relaxed);
  update_thread_ = std::thread(&TrossenBaseComponent::update_loop, this);

  if (home_on_configure_) {
    home_modules();
  } else {
    // Said out loud rather than silently skipped: a base that did not home is
    // running on whatever zero it last established, and someone reading the log
    // of a session that drove oddly needs to see that this happened.
    std::cout << "TrossenBaseComponent '" << id
              << "': skipping swerve homing (home_on_configure=false); the "
                 "modules keep their existing zero" << std::endl;
  }
}

void TrossenBaseComponent::home_modules() {
  const auto& id = get_identifier();

  // home_wheels() blocks this thread until the firmware confirms. The driver's
  // CAN thread keeps sending the heartbeat meanwhile.
  std::cout << "TrossenBaseComponent '" << id
            << "': homing swerve modules, this can take a moment..." << std::endl;

  try {
    driver_->home_wheels();
  } catch (const std::exception& e) {
    throw std::runtime_error(
      "TrossenBaseComponent '" + id + "': swerve module homing failed. Check that "
      "no pivot module is obstructed and that the base has no latched fault, then "
      "try again. " + e.what());
  }

  std::cout << "TrossenBaseComponent '" << id << "': swerve modules homed"
            << std::endl;
}

void TrossenBaseComponent::update_loop() {
  const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
    std::chrono::duration<double>(1.0 / kUpdateHz));
  auto next_tick = std::chrono::steady_clock::now();

  while (update_running_.load(std::memory_order_relaxed)) {
    try {
      enforce_command_freshness();
    } catch (const std::exception& e) {
      // An exception here would otherwise end the thread, and with it the
      // command freshness check.
      std::cerr << "TrossenBaseComponent '" << get_identifier()
                << "': servicing tick failed: " << e.what() << std::endl;
    }
    next_tick += period;
    std::this_thread::sleep_until(next_tick);
  }
}

void TrossenBaseComponent::disarm_command_watchdog() {
  last_command_ns_.store(0, std::memory_order_relaxed);
  command_stale_.store(false, std::memory_order_relaxed);
}

void TrossenBaseComponent::enforce_command_freshness() {
  if (command_timeout_ms_ <= 0.0) return;

  const auto last = last_command_ns_.load(std::memory_order_relaxed);
  // Unarmed: nothing has ever commanded this base, so it is already standing
  // still and there is no link whose silence means anything.
  if (last == 0) return;

  const auto age_ms = static_cast<double>(now_ns() - last) / 1e6;

  if (age_ms <= command_timeout_ms_) {
    // Recovery is logged because "the base went dead for a moment and came
    // back" is the signature of a link dropping in bursts rather than failing
    // outright, and that distinction is invisible from a stop line alone.
    if (command_stale_.exchange(false, std::memory_order_relaxed)) {
      std::cout << "TrossenBaseComponent '" << get_identifier()
                << "': commands are arriving again, releasing the standstill"
                << std::endl;
    }
    return;
  }

  if (!command_stale_.exchange(true, std::memory_order_relaxed)) {
    std::cerr << "TrossenBaseComponent '" << get_identifier()
              << "': no command for " << static_cast<std::int64_t>(age_ms)
              << " ms (limit " << static_cast<std::int64_t>(command_timeout_ms_)
              << " ms) — treating the link as lost and stopping the base"
              << std::endl;
  }
  send(0.0f, 0.0f, 0.0f, 0.0f);
}

void TrossenBaseComponent::send(float linear, float angular, float lift, float lateral) {
  if (!driver_) return;

  // Held across the driver calls, not only the echo: the driver's command
  // throttle keeps unsynchronized state, and send() runs on both the teleop
  // thread and the servicing thread.
  std::lock_guard<std::mutex> lock(command_mutex_);

  // The driver refuses every motion command, a stop included, while the base is
  // e-stopped, under radio control, holding a critical fault, homing, or has an
  // unhomed lift. In each of those states the base does not take CAN velocity
  // commands. The driver also logs a critical message for each command it
  // refuses, and teleop writes at up to 1 kHz, so the states that can be queried
  // are checked before calling it.
  std::string refusal;
  if (driver_->is_e_stopped()) {
    refusal = "the base is e-stopped";
  } else if (driver_->is_radio_controller_override()) {
    refusal = "the radio controller has control";
  } else if (driver_->has_critical_fault()) {
    refusal = "the base has a critical fault";
  } else if (!driver_->is_lift_homed()) {
    refusal = "the lift is not homed";
  } else {
    try {
      // set_velocities takes [x, y, yaw]: forward, lateral, yaw.
      driver_->set_velocities({linear, lateral, angular});
      if (lift_control_ == LiftControl::kPosition) {
        const auto t = now_ns();
        const double dt = lift_goal_ns_ == 0 ? 0.0 :
          std::min(static_cast<double>(t - lift_goal_ns_) / 1e9, kMaxLiftStepS);
        lift_goal_ns_ = t;
        lift_goal_ = std::clamp(lift_goal_ + static_cast<float>(lift * dt),
                                lift_position_min_, lift_position_max_);
        driver_->set_lift_position(lift_goal_, max_lift_mps_);
      } else {
        driver_->set_lift_velocity(lift);
      }
    } catch (const std::exception& e) {
      refusal = e.what();
    }
  }

  if (!refusal.empty()) {
    lift_goal_ns_ = 0;
    latch_session_fault(refusal);
    if (!send_refused_.exchange(true, std::memory_order_relaxed)) {
      std::cerr << "TrossenBaseComponent '" << get_identifier()
                << "': base is not taking commands (" << refusal
                << "), recording zero until it does" << std::endl;
    }
    last_command_.fill(0.0f);
    last_command_ts_ = data::make_timestamp_now();
    return;
  }
  if (send_refused_.exchange(false, std::memory_order_relaxed)) {
    std::cout << "TrossenBaseComponent '" << get_identifier()
              << "': base is accepting commands again" << std::endl;
  }

  last_command_[ba::kLinear]  = linear;
  last_command_[ba::kAngular] = angular;
  last_command_[ba::kLift]    = lift;
  last_command_[ba::kLateral] = lateral;
  last_command_ts_ = data::make_timestamp_now();
}

void TrossenBaseComponent::write(const std::vector<float>& cmd) {
  if (!driver_) {
    std::cerr << "TrossenBaseComponent '" << get_identifier()
              << "': write() ignored, base is not configured" << std::endl;
    return;
  }
  if (cmd.size() < ba::kMinSize) {
    std::cerr << "TrossenBaseComponent '" << get_identifier()
              << "': write() needs at least " << ba::kMinSize
              << " axes (linear, angular), got " << cmd.size() << std::endl;
    return;
  }

  // Stamped before anything is sent, and before the e-stop branch, so the
  // watchdog sees a live link the instant a valid command arrives. Doing it
  // last would leave a window where the servicing thread could compute a stale
  // age against a command it is concurrently being given, and zero the wheels
  // one tick after they were legitimately told to move.
  //
  // A short vector is rejected above and deliberately does not reach here: a
  // caller sending malformed commands is not a working link.
  last_command_ns_.store(now_ns(), std::memory_order_relaxed);

  // The driver refuses motion commands while the base is e-stopped, so nothing
  // is sent and the recorded command is zero.
  if (driver_->is_e_stopped()) {
    if (!estop_reported_.exchange(true)) {
      std::cerr << "TrossenBaseComponent '" << get_identifier()
                << "': base is e-stopped, recording zero velocity until it is "
                << "released" << std::endl;
    }
    latch_session_fault("the base is e-stopped");
    std::lock_guard<std::mutex> lock(command_mutex_);
    last_command_.fill(0.0f);
    last_command_ts_ = data::make_timestamp_now();
    return;
  }
  estop_reported_.store(false, std::memory_order_relaxed);

  send(clamp_symmetric(ba::get(cmd, ba::kLinear),  max_linear_mps_),
       clamp_symmetric(ba::get(cmd, ba::kAngular), max_angular_rps_),
       clamp_symmetric(ba::get(cmd, ba::kLift),    max_lift_mps_),
       clamp_symmetric(ba::get(cmd, ba::kLateral), max_linear_mps_));
}

void TrossenBaseComponent::end_teleop() {
  if (!driver_) return;
  send(0.0f, 0.0f, 0.0f, 0.0f);
  {
    std::lock_guard<std::mutex> lock(command_mutex_);
    lift_goal_ns_ = 0;
  }
  // Disarm the freshness watchdog. Teleop ending is not a lost link, and a
  // watchdog left armed would announce one half a second after every clean
  // stop — the fastest way to teach an operator to ignore the warning that
  // matters. It re-arms on the next write().
  disarm_command_watchdog();
}

void TrossenBaseComponent::latch_session_fault(const std::string& refusal) {
  std::lock_guard<std::mutex> lock(fault_mutex_);
  if (!session_fault_.empty()) return;
  std::string faults;
  try {
    for (const auto& fault : driver_->get_faults()) {
      faults += (faults.empty() ? "" : "; ") + fault.device + ": " + fault.description +
                (fault.critical ? " (critical)" : "");
    }
  } catch (const std::exception& e) {
    faults = std::string("faults unreadable: ") + e.what();
  }
  session_fault_ = refusal + (faults.empty() ? "" : " [" + faults + "]") +
                   "; check the e-stop and bumper, then power cycle the Rivet if the "
                   "fault stays";
  std::cerr << "TrossenBaseComponent '" << get_identifier() << "': " << session_fault_
            << std::endl;
}

std::string TrossenBaseComponent::session_fault() const {
  std::lock_guard<std::mutex> lock(fault_mutex_);
  return session_fault_;
}

void TrossenBaseComponent::stage() {
  if (!driver_ || !lift_staged_position_) return;
  const auto& id = get_identifier();
  const double target = *lift_staged_position_;
  std::cout << "  [stage] " << id << ": moving the lift to " << target << " m"
            << std::endl;
  {
    std::lock_guard<std::mutex> lock(command_mutex_);
    driver_->set_lift_position(target, max_lift_mps_);
  }
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::duration<double>(kLiftStagingTimeoutS);
  double position = driver_->get_lift_state().position;
  while (std::abs(position - target) > kLiftPositionTolerance) {
    if (std::chrono::steady_clock::now() > deadline) {
      throw std::runtime_error(
        "TrossenBaseComponent '" + id + "': lift did not reach its staged position " +
        std::to_string(target) + " m within " + std::to_string(kLiftStagingTimeoutS) +
        " s (at " + std::to_string(position) + " m); check that nothing blocks it "
        "and that the base is not e-stopped");
    }
    std::this_thread::sleep_for(kWaitPoll);
    position = driver_->get_lift_state().position;
  }
  std::lock_guard<std::mutex> lock(command_mutex_);
  lift_goal_ = static_cast<float>(target);
  lift_goal_ns_ = 0;
}

void TrossenBaseComponent::on_pre_episode() {
  if (!driver_ || !reset_odometry_on_episode_) return;
  // Teleop is paused around this hook, so the silence is not a lost link.
  disarm_command_watchdog();
  driver_->reset_odometry();
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::duration<double>(kOdometryResetTimeoutS);
  auto position = driver_->get_odometry().position;
  auto zeroed = [&position]() {
    return std::all_of(position.begin(), position.end(),
                       [](double p) { return std::abs(p) <= kOdometryResetTolerance; });
  };
  while (!zeroed()) {
    if (std::chrono::steady_clock::now() > deadline) {
      throw std::runtime_error(
        "TrossenBaseComponent '" + get_identifier() + "': odometry did not reset "
        "within " + std::to_string(kOdometryResetTimeoutS) + " s (x, y, yaw = " +
        std::to_string(position[0]) + ", " + std::to_string(position[1]) + ", " +
        std::to_string(position[2]) + "); start the session again");
    }
    std::this_thread::sleep_for(kWaitPoll);
    position = driver_->get_odometry().position;
  }
}

std::vector<float> TrossenBaseComponent::last_command() const {
  std::lock_guard<std::mutex> lock(command_mutex_);
  return std::vector<float>(last_command_.begin(), last_command_.end());
}

std::vector<float> TrossenBaseComponent::read() { return last_command(); }

teleop::SentCommand TrossenBaseComponent::sent_command() const {
  std::lock_guard<std::mutex> lock(command_mutex_);
  teleop::SentCommand command;
  command.ts = last_command_ts_;
  if (lift_control_ == LiftControl::kPosition) command.positions = {lift_goal_};
  command.velocities.assign(last_command_.begin(), last_command_.end());
  return command;
}

std::vector<std::string> TrossenBaseComponent::command_names() const {
  if (lift_control_ == LiftControl::kPosition) {
    return {"lift_position", "linear", "angular", "lift", "lateral"};
  }
  return {"linear", "angular", "lift", "lateral"};
}

nlohmann::json TrossenBaseComponent::get_info() const {
  nlohmann::json info = nlohmann::json::object();
  info["type"] = get_type();
  info["id"]   = get_identifier();
  info["max_linear_mps"] = max_linear_mps_;
  info["max_angular_rps"] = max_angular_rps_;
  info["max_lift_mps"] = max_lift_mps_;
  info["command_timeout_ms"] = command_timeout_ms_;
  // Reported because "the base drives at the wrong angle" and "this bring-up
  // skipped homing" are the same bug seen from two ends, and this is the only
  // place to find out afterwards which one you have.
  info["home_on_configure"] = home_on_configure_;
  info["lift_control"] = lift_control_ == LiftControl::kPosition ? "position" : "velocity";
  if (lift_control_ == LiftControl::kPosition) {
    info["lift_position_min"] = lift_position_min_;
    info["lift_position_max"] = lift_position_max_;
  }
  if (lift_staged_position_) info["lift_staged_position"] = *lift_staged_position_;
  info["reset_odometry_on_episode"] = reset_odometry_on_episode_;
  info["use_lidar"] = use_lidar_;
  info["connected"] = static_cast<bool>(driver_);
  if (driver_) {
    info["ready"]      = driver_->is_configured();
    info["e_stopped"]  = driver_->is_e_stopped();
    info["battery_percent"] = driver_->get_battery_state().percent;
  }
  return info;
}

REGISTER_HARDWARE(TrossenBaseComponent, "trossen_base")

}  // namespace trossen::hw::base
