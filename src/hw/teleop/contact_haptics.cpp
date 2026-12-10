/**
 * @file contact_haptics.cpp
 * @brief Implementation of the contact haptics config and renderer.
 */

#include "trossen_sdk/hw/teleop/contact_haptics.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace trossen::hw::teleop {

namespace {

constexpr const char* kKeys[] = {"twist_deadband_nm", "twist_max_nm", "intensity_floor",
                                 "intensity_max", "pulse_min_hz", "pulse_max_hz"};

/// Vibration steps across [0, 1]: the handle's own resolution.
constexpr double kSteps = 255.0;

}  // namespace

void ContactHapticsConfig::validate(const std::string& who) const {
  auto fail = [&who](const std::string& what) {
    throw std::invalid_argument("TrossenArmComponent '" + who + "': haptics: " + what);
  };
  auto finite = [](float v) { return std::isfinite(v); };
  if (!finite(twist_deadband_nm) || twist_deadband_nm < 0.0f) {
    fail("'twist_deadband_nm' must be 0 or more");
  }
  if (!finite(twist_max_nm) || twist_max_nm <= twist_deadband_nm) {
    fail("'twist_max_nm' must be greater than 'twist_deadband_nm'");
  }
  if (!finite(intensity_floor) || intensity_floor < 0.0f || !finite(intensity_max) ||
      intensity_max > 1.0f || intensity_max < intensity_floor) {
    fail("'intensity_floor' and 'intensity_max' must lie in [0, 1], floor at most max");
  }
  if (!finite(pulse_min_hz) || pulse_min_hz <= 0.0f || !finite(pulse_max_hz) ||
      pulse_max_hz < pulse_min_hz) {
    fail("'pulse_min_hz' must be above 0 and at most 'pulse_max_hz'");
  }
}

void from_json(const nlohmann::json& j, ContactHapticsConfig& c) {
  for (const auto& [key, value] : j.items()) {
    (void)value;
    if (std::find(std::begin(kKeys), std::end(kKeys), key) == std::end(kKeys)) {
      std::string valid;
      for (const char* k : kKeys) valid += (valid.empty() ? "" : ", ") + std::string(k);
      throw std::invalid_argument("haptics: unknown key '" + key + "'; valid keys: " + valid);
    }
  }
  if (j.contains("twist_deadband_nm")) j.at("twist_deadband_nm").get_to(c.twist_deadband_nm);
  if (j.contains("twist_max_nm")) j.at("twist_max_nm").get_to(c.twist_max_nm);
  if (j.contains("intensity_floor")) j.at("intensity_floor").get_to(c.intensity_floor);
  if (j.contains("intensity_max")) j.at("intensity_max").get_to(c.intensity_max);
  if (j.contains("pulse_min_hz")) j.at("pulse_min_hz").get_to(c.pulse_min_hz);
  if (j.contains("pulse_max_hz")) j.at("pulse_max_hz").get_to(c.pulse_max_hz);
}

void to_json(nlohmann::json& j, const ContactHapticsConfig& c) {
  j = nlohmann::json{
    {"twist_deadband_nm", c.twist_deadband_nm}, {"twist_max_nm", c.twist_max_nm},
    {"intensity_floor", c.intensity_floor}, {"intensity_max", c.intensity_max},
    {"pulse_min_hz", c.pulse_min_hz}, {"pulse_max_hz", c.pulse_max_hz}};
}

ContactHapticRenderer::ContactHapticRenderer(const ContactHapticsConfig& config)
  : cfg_(config) {}

void ContactHapticRenderer::reset() {
  started_ = false;
  phase_ = 0.0;
}

float ContactHapticRenderer::update(const ContactEffort& effort, double now_s) {
  if (!std::isfinite(effort.twist_nm) || !std::isfinite(now_s)) return 0.0f;
  if (!started_) {
    last_s_ = now_s;
    started_ = true;
    return 0.0f;
  }
  const double dt = std::max(0.0, now_s - last_s_);
  last_s_ = now_s;

  // Free moves keep the wrist-roll torque well inside the dead zone, so it is used as read.
  const double span = cfg_.twist_max_nm - cfg_.twist_deadband_nm;
  const double u =
    std::clamp((std::abs(effort.twist_nm) - cfg_.twist_deadband_nm) / span, 0.0, 1.0);
  if (u <= 0.0) {
    phase_ = 0.0;
    return 0.0f;
  }
  // On for the first half of each pulse period. Steps of 1/255 keep a steady twist at one
  // value, so the handle is sent nothing new between pulses.
  const double rate_hz = cfg_.pulse_min_hz + (cfg_.pulse_max_hz - cfg_.pulse_min_hz) * u;
  phase_ = std::fmod(phase_ + rate_hz * dt, 1.0);
  if (phase_ >= 0.5) return 0.0f;
  const double level = cfg_.intensity_floor + (cfg_.intensity_max - cfg_.intensity_floor) * u;
  return static_cast<float>(std::lround(level * kSteps) / kSteps);
}

}  // namespace trossen::hw::teleop
