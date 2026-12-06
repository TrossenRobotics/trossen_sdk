/**
 * @file glide_arm_input_component.cpp
 * @brief Arm-driver input report → GlideSession reader (libtrossen_arm 1.15 and older).
 */

#include "trossen_sdk/hw/glide/glide_arm_input_component.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "trossen_sdk/hw/active_hardware_registry.hpp"
#include "trossen_sdk/hw/arm/trossen_arm_component.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"

namespace trossen::hw::glide {

namespace {

/// How long configure() waits for each stick to center.
constexpr std::chrono::seconds kCenterTimeout{10};

/// Polling interval while waiting.
constexpr std::chrono::milliseconds kCenterPollPeriod{20};

/// 15% of half the stick's range, in raw counts.
constexpr int kCenterToleranceCounts = (kJoystickMax - kJoystickMin) * 15 / 200;

bool axis_centered(std::uint16_t raw) {
  constexpr int middle = (kJoystickMin + kJoystickMax) / 2;
  return std::abs(static_cast<int>(raw) - middle) <= kCenterToleranceCounts;
}

/// A stick axis normalized to [-1, 1] (libtrossen_arm 1.15), as the raw counts the rest of this
/// layer works in: -1 is kJoystickMin, +1 is kJoystickMax, and the direction is unchanged. The
/// Rivet LeRobot teleop on 1.15 firmware uses the same axis inverts as this SDK's Rivet config.
std::uint16_t stick_counts(double normalized) {
  const double clamped = std::clamp(normalized, -1.0, 1.0);
  const double span = static_cast<double>(kJoystickMax - kJoystickMin);
  return static_cast<std::uint16_t>(
    std::lround(static_cast<double>(kJoystickMin) + (clamped + 1.0) * 0.5 * span));
}

/**
 * @brief Reads one handle's joystick and buttons as a GlideInputSnapshot.
 *
 * libtrossen_arm 1.15 reports the handle as get_glide_handle_io_report(): the stick normalized
 * to [-1, 1] and the four buttons by name. Older drivers report get_input_report(): raw stick
 * counts and a button bitmask. Whichever the installed driver has is used, so this layer builds
 * against either. Bits follow kGlideButtonCount's order: 0 top, 1 left, 2 bottom, 3 right.
 */
template <typename Driver>
GlideInputSnapshot read_glide_inputs(Driver& driver) {
  GlideInputSnapshot snapshot;
  if constexpr (requires { driver.get_glide_handle_io_report(); }) {
    const auto report = driver.get_glide_handle_io_report();
    snapshot.joystick_x = stick_counts(report.joystick_x);
    snapshot.joystick_y = stick_counts(report.joystick_y);
    snapshot.buttons = (report.button_top_pressed ? 1u << 0 : 0u) |
                       (report.button_left_pressed ? 1u << 1 : 0u) |
                       (report.button_bottom_pressed ? 1u << 2 : 0u) |
                       (report.button_right_pressed ? 1u << 3 : 0u);
  } else {
    const auto report = driver.get_input_report();
    snapshot.joystick_x = report.joystick_x;
    snapshot.joystick_y = report.joystick_y;
    snapshot.buttons = report.buttons;
  }
  return snapshot;
}

}  // namespace

GlideArmInputComponent::~GlideArmInputComponent() { unregister_all(); }

void GlideArmInputComponent::unregister_all() {
  auto& session = GlideSession::instance();
  for (const auto& id : arm_ids_) {
    session.unregister_reader(id);
  }
  arm_ids_.clear();
}

void GlideArmInputComponent::configure(const nlohmann::json& config) {
  if (!config.contains("arms") || !config.at("arms").is_array() ||
      config.at("arms").empty()) {
    throw std::runtime_error(
      "GlideArmInputComponent '" + get_identifier() +
      "': requires a non-empty 'arms' array naming the handle arm components to "
      "publish input for");
  }

  // Validate the whole list before touching anything. A malformed entry is a
  // pure config error that needs no registry, so checking it up front means a
  // typo is reported as a typo even when an unrelated handle is also missing —
  // rather than surfacing as whichever earlier entry failed to resolve first.
  std::vector<std::string> requested;
  requested.reserve(config.at("arms").size());
  for (const auto& entry : config.at("arms")) {
    if (!entry.is_string() || entry.get<std::string>().empty()) {
      throw std::runtime_error(
        "GlideArmInputComponent '" + get_identifier() +
        "': every 'arms' entry must be a non-empty hardware id string");
    }
    requested.push_back(entry.get<std::string>());
  }

  // Re-configuring should not leave readers behind for handles no longer named.
  unregister_all();

  auto& session = GlideSession::instance();
  std::vector<std::string> resolved;

  for (const auto& arm_id : requested) {
    auto arm = ActiveHardwareRegistry::get_as<arm::TrossenArmComponent>(arm_id);
    if (!arm) {
      unregister_all();
      // Name the construction order, not just the miss. Resolving out of the
      // active registry works only because hardware.arms is built before
      // hardware.controls, and that ordering is a property of the call
      // order in the examples rather than of the config format or the SDK.
      // Nothing enforces it and nothing else states it, so a config author who
      // assumes declaration order matters gets this message instead of a bare
      // "not found" at bring-up.
      throw std::runtime_error(
        "GlideArmInputComponent '" + get_identifier() + "': arm '" + arm_id +
        "' is not a registered trossen_arm. Arms in hardware.arms are "
        "constructed before hardware.controls, so a handle named here "
        "must exist there — check the id spelling and that it is declared under "
        "hardware.arms.");
    }
    if (!arm->get_hardware()) {
      unregister_all();
      throw std::runtime_error(
        "GlideArmInputComponent '" + get_identifier() + "': arm '" + arm_id +
        "' has no driver; it must be configured before this component reads it");
    }

    // An arm controller that missed the trigger at boot reports its joint as
    // exactly 0 / 0 / 0, which a live motor never does.
    {
      auto driver = arm->get_hardware();
      const auto pos = driver->get_all_positions();
      const auto vel = driver->get_all_velocities();
      const auto eff = driver->get_all_efforts();
      if (!pos.empty() && pos.back() == 0.0 && vel.back() == 0.0 &&
          eff.back() == 0.0) {
        unregister_all();
        throw std::runtime_error(
          "GlideArmInputComponent '" + get_identifier() + "': arm '" + arm_id +
          "' reports its trigger joint as exactly zero, so the arm controller did "
          "not detect the trigger or handle at boot. Check the handle cable, then "
          "power-cycle this Glide and restart.");
      }
    }

    // An undetected handle reports the stick at raw (0, 0), which reads as full
    // deflection. Require a centered stick before teleop can use it.
    {
      auto driver = arm->get_hardware();
      const auto deadline = std::chrono::steady_clock::now() + kCenterTimeout;
      bool centered = false;
      bool reported_waiting = false;
      std::uint16_t last_x = 0;
      std::uint16_t last_y = 0;
      try {
        while (true) {
          const GlideInputSnapshot report = read_glide_inputs(*driver);
          last_x = report.joystick_x;
          last_y = report.joystick_y;
          centered = axis_centered(last_x) && axis_centered(last_y);
          if (centered || std::chrono::steady_clock::now() >= deadline) break;
          if (!reported_waiting) {
            reported_waiting = true;
            std::cout << "GlideArmInputComponent '" << get_identifier()
                      << "': the stick of '" << arm_id << "' is not centered (raw x="
                      << last_x << ", y=" << last_y << "). Release it; waiting up to "
                      << kCenterTimeout.count() << " s..." << std::endl;
          }
          std::this_thread::sleep_for(kCenterPollPeriod);
        }
      } catch (const std::exception& e) {
        unregister_all();
        throw std::runtime_error(
          "GlideArmInputComponent '" + get_identifier() + "': reading the stick of "
          "arm '" + arm_id + "' failed: " + e.what());
      }
      if (!centered) {
        unregister_all();
        throw std::runtime_error(
          "GlideArmInputComponent '" + get_identifier() + "': the stick of arm '" +
          arm_id + "' did not center within " +
          std::to_string(kCenterTimeout.count()) + " s (raw x=" +
          std::to_string(last_x) + ", y=" + std::to_string(last_y) + "). If the "
          "stick was held, release it and restart. If it was released, the arm "
          "controller did not detect the handle: check the handle cable, then "
          "power-cycle this Glide and restart.");
      }
      if (reported_waiting) {
        std::cout << "GlideArmInputComponent '" << get_identifier()
                  << "': the stick of '" << arm_id << "' is centered, continuing"
                  << std::endl;
      }
    }

    // Weak, deliberately. GlideSession is process-global and outlives any one
    // session, so a reader capturing the arm by shared_ptr would pin the arm —
    // and its open controller connection — alive past shutdown. Arm controllers
    // are single-client, so that leak would stall the next run's connect until
    // the controller times the stale client out.
    std::weak_ptr<arm::TrossenArmComponent> weak_arm = arm;

    // One-shot so a persistently failing handle logs once instead of at the
    // teleop rate. Shared because the reader is copied into the session.
    auto reported = std::make_shared<std::atomic<bool>>(false);

    session.register_reader(
      arm_id,
      [weak_arm, arm_id, reported]() -> std::optional<GlideInputSnapshot> {
        auto component = weak_arm.lock();
        if (!component) return std::nullopt;
        auto driver = component->get_hardware();
        if (!driver) return std::nullopt;
        try {
          return read_glide_inputs(*driver);
        } catch (const std::exception& e) {
          // Swallowed on purpose: this runs on the teleop mirror and
          // session-control poll threads, where an escaping throw would take
          // down teleop over a dropped input frame. Consumers treat nullopt as
          // "this handle contributed nothing this tick", which for the base
          // means its axes read zero.
          if (!reported->exchange(true)) {
            std::cerr << "GlideArmInputComponent: reading inputs from '" << arm_id
                      << "' failed, its inputs will read as idle until it "
                      << "recovers: " << e.what() << std::endl;
          }
          return std::nullopt;
        }
      });

    resolved.push_back(arm_id);
  }

  arm_ids_ = std::move(resolved);
}

nlohmann::json GlideArmInputComponent::get_info() const {
  nlohmann::json info = nlohmann::json::object();
  info["type"] = get_type();
  info["id"]   = get_identifier();
  info["arms"] = arm_ids_;
  return info;
}

REGISTER_HARDWARE(GlideArmInputComponent, "glide_arm_input")

}  // namespace trossen::hw::glide
