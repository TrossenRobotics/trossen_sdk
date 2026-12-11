/**
 * @file gripper_feedback.hpp
 * @brief Maps a follower's grip effort onto a passive leader's gripper effort, with damping and
 *        an oscillation stop.
 */

#ifndef TROSSEN_SDK__HW__TELEOP__GRIPPER_FEEDBACK_HPP_
#define TROSSEN_SDK__HW__TELEOP__GRIPPER_FEEDBACK_HPP_

#include <deque>
#include <string>

#include <nlohmann/json.hpp>

namespace trossen::hw::teleop {

/// Largest effort the leader's gripper may be asked for (N): offset_n + leader_max_n.
inline constexpr float kMaxLeaderGripperEffortN = 40.0f;

/**
 * @brief Tuning of the gripper force feedback of one passive leader.
 *
 * Read from the leader arm's "gripper_feedback" block; a key not listed here is refused. With
 * only the defaults the leader effort is offset_n + leader_max_n * norm^3, norm the follower
 * effort over follower_max_n, sent with a 0.2 s goal time.
 */
struct GripperFeedbackConfig {
  /// Leader effort added at full grip, on top of offset_n (N). 0 or more.
  float leader_max_n{27.0f};
  /// Follower effort that counts as full grip (N). Greater than contact_on_n.
  float follower_max_n{87.5f};
  /// Leader effort with nothing gripped, which holds the trigger open (N). 0 or more.
  float offset_n{8.0f};
  /// Follower effort at which the push back starts (N); the curve runs from here to
  /// follower_max_n. 0 or more.
  float contact_on_n{0.0f};
  /// Follower effort below which the push back stops again (N). At most contact_on_n.
  float contact_off_n{0.0f};
  /// Effort against the trigger's own speed (N per rad/s), applied without delay. 0 or more.
  float damping_n_s_per_rad{0.0f};
  /// Goal time of each effort command (s). 0 applies it at once. 0 or more.
  float goal_time_s{0.2f};
  /// Trigger speed that counts as moving for the oscillation stop (rad/s). Above 0.
  float oscillation_speed_rad_s{0.3f};
  /// Direction reversals within oscillation_window_s that stop the push back. 2 or more.
  int oscillation_reversals{6};
  /// Window for counting reversals (s). Above 0.
  float oscillation_window_s{0.6f};

  /**
   * @brief Throw if a value cannot render anything sensible.
   * @param who The owning component's id, named in the message.
   * @throws std::invalid_argument naming the bad key.
   */
  void validate(const std::string& who) const;
};

/// Read a "gripper_feedback" block; an unknown key throws std::invalid_argument listing the
/// valid ones.
void from_json(const nlohmann::json& j, GripperFeedbackConfig& c);
/// Write every key of a "gripper_feedback" block.
void to_json(nlohmann::json& j, const GripperFeedbackConfig& c);

/**
 * @brief One leader gripper command.
 */
struct GripperFeedbackCommand {
  /// Effort for the leader's gripper (N), 0 to kMaxLeaderGripperEffortN.
  double effort_n{0.0};
  /// Goal time for the command (s).
  double goal_time_s{0.0};
};

/**
 * @brief Turns the follower's grip effort and the trigger's speed into a leader gripper effort.
 *
 * Once the trigger reverses direction oscillation_reversals times within oscillation_window_s
 * while pushing back, the push back stops and only offset_n is sent until set_config() or
 * reset().
 */
class GripperFeedbackRenderer {
public:
  explicit GripperFeedbackRenderer(const GripperFeedbackConfig& config);

  /**
   * @brief Leader command for this moment.
   * @param follower_effort_n Follower's measured gripper effort (N); its magnitude is used.
   * @param trigger_velocity_rad_s Leader trigger speed (rad/s), positive when opening.
   * @param now_s Monotonic time in seconds.
   * @return The command; offset_n alone on a non-finite input.
   */
  GripperFeedbackCommand update(float follower_effort_n, float trigger_velocity_rad_s,
                                double now_s);

  /// Take new values and clear the oscillation stop.
  void set_config(const GripperFeedbackConfig& config);

  /// Clear the oscillation stop and the contact state.
  void reset();

  /// The values in use.
  const GripperFeedbackConfig& config() const { return cfg_; }

  /// True once the oscillation stop has fired, until set_config() or reset().
  bool oscillating() const { return oscillating_; }

private:
  GripperFeedbackConfig cfg_;
  bool contact_{false};
  bool oscillating_{false};
  int last_direction_{0};
  std::deque<double> reversals_s_;
};

}  // namespace trossen::hw::teleop

#endif  // TROSSEN_SDK__HW__TELEOP__GRIPPER_FEEDBACK_HPP_
