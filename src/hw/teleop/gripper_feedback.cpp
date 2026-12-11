/**
 * @file gripper_feedback.cpp
 * @brief Implementation of the gripper force feedback config and renderer.
 */

#include "trossen_sdk/hw/teleop/gripper_feedback.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace trossen::hw::teleop {

namespace {

constexpr const char* kKeys[] = {
  "leader_max_n", "follower_max_n", "offset_n", "contact_on_n", "contact_off_n",
  "damping_n_s_per_rad", "goal_time_s", "oscillation_speed_rad_s", "oscillation_reversals",
  "oscillation_window_s"};

}  // namespace

void GripperFeedbackConfig::validate(const std::string& who) const {
  auto fail = [&who](const std::string& what) {
    throw std::invalid_argument("TrossenArmComponent '" + who + "': gripper_feedback: " + what);
  };
  for (float v : {leader_max_n, follower_max_n, offset_n, contact_on_n, contact_off_n,
                  damping_n_s_per_rad, goal_time_s, oscillation_speed_rad_s,
                  oscillation_window_s}) {
    if (!std::isfinite(v)) fail("every value must be finite");
  }
  if (leader_max_n < 0.0f || offset_n < 0.0f) {
    fail("'leader_max_n' and 'offset_n' must be 0 or more");
  }
  if (leader_max_n + offset_n > kMaxLeaderGripperEffortN) {
    char sum[64];
    std::snprintf(sum, sizeof(sum), "%.1f N, above the %.1f N limit",
                  static_cast<double>(leader_max_n + offset_n),
                  static_cast<double>(kMaxLeaderGripperEffortN));
    fail(std::string("'leader_max_n' + 'offset_n' is ") + sum + "; lower one");
  }
  if (contact_on_n < 0.0f || contact_off_n < 0.0f || contact_off_n > contact_on_n) {
    fail("need 0 <= 'contact_off_n' <= 'contact_on_n'");
  }
  if (follower_max_n <= contact_on_n) {
    fail("'follower_max_n' must be greater than 'contact_on_n'");
  }
  if (damping_n_s_per_rad < 0.0f || goal_time_s < 0.0f) {
    fail("'damping_n_s_per_rad' and 'goal_time_s' must be 0 or more");
  }
  if (oscillation_speed_rad_s <= 0.0f || oscillation_window_s <= 0.0f ||
      oscillation_reversals < 2) {
    fail("'oscillation_speed_rad_s' and 'oscillation_window_s' must be above 0, "
         "'oscillation_reversals' 2 or more");
  }
}

void from_json(const nlohmann::json& j, GripperFeedbackConfig& c) {
  for (const auto& [key, value] : j.items()) {
    (void)value;
    if (std::find(std::begin(kKeys), std::end(kKeys), key) == std::end(kKeys)) {
      std::string valid;
      for (const char* k : kKeys) valid += (valid.empty() ? "" : ", ") + std::string(k);
      throw std::invalid_argument(
        "gripper_feedback: unknown key '" + key + "'; valid keys: " + valid);
    }
  }
  if (j.contains("leader_max_n")) j.at("leader_max_n").get_to(c.leader_max_n);
  if (j.contains("follower_max_n")) j.at("follower_max_n").get_to(c.follower_max_n);
  if (j.contains("offset_n")) j.at("offset_n").get_to(c.offset_n);
  if (j.contains("contact_on_n")) j.at("contact_on_n").get_to(c.contact_on_n);
  if (j.contains("contact_off_n")) j.at("contact_off_n").get_to(c.contact_off_n);
  if (j.contains("damping_n_s_per_rad")) {
    j.at("damping_n_s_per_rad").get_to(c.damping_n_s_per_rad);
  }
  if (j.contains("goal_time_s")) j.at("goal_time_s").get_to(c.goal_time_s);
  if (j.contains("oscillation_speed_rad_s")) {
    j.at("oscillation_speed_rad_s").get_to(c.oscillation_speed_rad_s);
  }
  if (j.contains("oscillation_reversals")) {
    j.at("oscillation_reversals").get_to(c.oscillation_reversals);
  }
  if (j.contains("oscillation_window_s")) {
    j.at("oscillation_window_s").get_to(c.oscillation_window_s);
  }
}

void to_json(nlohmann::json& j, const GripperFeedbackConfig& c) {
  j = nlohmann::json{
    {"leader_max_n", c.leader_max_n}, {"follower_max_n", c.follower_max_n},
    {"offset_n", c.offset_n}, {"contact_on_n", c.contact_on_n},
    {"contact_off_n", c.contact_off_n}, {"damping_n_s_per_rad", c.damping_n_s_per_rad},
    {"goal_time_s", c.goal_time_s}, {"oscillation_speed_rad_s", c.oscillation_speed_rad_s},
    {"oscillation_reversals", c.oscillation_reversals},
    {"oscillation_window_s", c.oscillation_window_s}};
}

GripperFeedbackRenderer::GripperFeedbackRenderer(const GripperFeedbackConfig& config)
  : cfg_(config) {}

void GripperFeedbackRenderer::set_config(const GripperFeedbackConfig& config) {
  cfg_ = config;
  reset();
}

void GripperFeedbackRenderer::reset() {
  contact_ = false;
  oscillating_ = false;
  last_direction_ = 0;
  reversals_s_.clear();
}

GripperFeedbackCommand GripperFeedbackRenderer::update(float follower_effort_n,
                                                      float trigger_velocity_rad_s,
                                                      double now_s) {
  GripperFeedbackCommand cmd{cfg_.offset_n, cfg_.goal_time_s};
  if (!std::isfinite(follower_effort_n) || !std::isfinite(trigger_velocity_rad_s) ||
      !std::isfinite(now_s)) {
    return cmd;
  }
  const double grip = std::abs(follower_effort_n);
  if (contact_ && grip < cfg_.contact_off_n) contact_ = false;
  if (!contact_ && grip >= cfg_.contact_on_n) contact_ = true;

  // Reversals count only while pushing back: a free trigger moved back and forth by hand is not
  // an oscillation. A direction counts once the speed passes the threshold, so noise around 0
  // does not flip it.
  if (contact_ && cfg_.leader_max_n > 0.0f) {
    int direction = 0;
    if (trigger_velocity_rad_s > cfg_.oscillation_speed_rad_s) direction = 1;
    if (trigger_velocity_rad_s < -cfg_.oscillation_speed_rad_s) direction = -1;
    if (direction != 0) {
      if (last_direction_ != 0 && direction != last_direction_) reversals_s_.push_back(now_s);
      last_direction_ = direction;
    }
    while (!reversals_s_.empty() && now_s - reversals_s_.front() > cfg_.oscillation_window_s) {
      reversals_s_.pop_front();
    }
    if (static_cast<int>(reversals_s_.size()) >= cfg_.oscillation_reversals) oscillating_ = true;
  } else {
    last_direction_ = 0;
    reversals_s_.clear();
  }
  if (oscillating_ || !contact_) return cmd;

  const double span = cfg_.follower_max_n - cfg_.contact_on_n;
  const double norm = std::clamp((grip - cfg_.contact_on_n) / span, 0.0, 1.0);
  // Positive effort holds the trigger open, so opening speed is resisted by subtracting.
  const double effort = cfg_.offset_n + cfg_.leader_max_n * norm * norm * norm -
                        cfg_.damping_n_s_per_rad * trigger_velocity_rad_s;
  cmd.effort_n = std::clamp(effort, 0.0, static_cast<double>(kMaxLeaderGripperEffortN));
  return cmd;
}

}  // namespace trossen::hw::teleop
