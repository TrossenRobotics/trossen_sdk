/**
 * @file contact_haptics.hpp
 * @brief Maps the twist on a follower's wrist onto a leader handle's vibration motor.
 */

#ifndef TROSSEN_SDK__HW__TELEOP__CONTACT_HAPTICS_HPP_
#define TROSSEN_SDK__HW__TELEOP__CONTACT_HAPTICS_HPP_

#include <string>

#include <nlohmann/json.hpp>

namespace trossen::hw::teleop {

/**
 * @brief Contact effort read from a follower.
 */
struct ContactEffort {
  /// External torque on the last arm joint (wrist roll) in N*m, as the driver reports it:
  /// a twist about the gripper's axis, such as a key that will not turn.
  float twist_nm{0.0f};
};

/**
 * @brief Tuning of the contact haptics of one leader handle.
 *
 * Wrist twist past its dead zone gives pulses that come faster and stronger as the twist
 * grows. Read from the leader arm's "haptics" config block; a key not listed here is refused.
 */
struct ContactHapticsConfig {
  /// Wrist torque at or below which nothing is felt (N*m). 0 or more.
  float twist_deadband_nm{0.5f};
  /// Wrist torque that gives intensity_max and the fastest pulses (N*m). Greater than
  /// twist_deadband_nm.
  float twist_max_nm{2.0f};
  /// Vibration just past the dead zone, as a fraction of full, 0 to 1: the motor does not
  /// spin below about 0.25 to 0.3.
  float intensity_floor{0.31f};
  /// Vibration at twist_max_nm, 0 to 1. At least intensity_floor.
  float intensity_max{1.0f};
  /// Pulse rate just past the dead zone, and at twist_max_nm (Hz). 0 < min <= max.
  float pulse_min_hz{2.0f};
  float pulse_max_hz{10.0f};

  /**
   * @brief Throw if a value cannot render anything sensible.
   * @param who The owning component's id, named in the message.
   * @throws std::invalid_argument naming the bad key.
   */
  void validate(const std::string& who) const;
};

/// Read a "haptics" block; an unknown key throws std::invalid_argument listing the valid ones.
void from_json(const nlohmann::json& j, ContactHapticsConfig& c);
/// Write every key of a "haptics" block.
void to_json(nlohmann::json& j, const ContactHapticsConfig& c);

/**
 * @brief Turns follower contact effort into a vibration level, step by step in time.
 */
class ContactHapticRenderer {
public:
  explicit ContactHapticRenderer(const ContactHapticsConfig& config);

  /**
   * @brief Vibration for this moment.
   * @param effort Follower effort.
   * @param now_s Monotonic time in seconds.
   * @return 0 to 1, in steps of 1/255. 0 on the first call after construction or reset() and
   *         on a non-finite input.
   */
  float update(const ContactEffort& effort, double now_s);

  /// Restart the pulse timing; the next update() returns 0.
  void reset();

  /// Take new values; the pulse timing carries on.
  void set_config(const ContactHapticsConfig& config) { cfg_ = config; }

  /// The values in use.
  const ContactHapticsConfig& config() const { return cfg_; }

private:
  ContactHapticsConfig cfg_;
  double last_s_{0.0};
  double phase_{0.0};
  bool started_{false};
};

}  // namespace trossen::hw::teleop

#endif  // TROSSEN_SDK__HW__TELEOP__CONTACT_HAPTICS_HPP_
