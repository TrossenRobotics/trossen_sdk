/**
 * @file session_manager_config.hpp
 * @brief Configuration for Session Manager
 */

#ifndef TROSSEN_SDK__CONFIGURATION__TYPES__RUNTIME__SESSION_MANAGER_CONFIG_HPP_
#define TROSSEN_SDK__CONFIGURATION__TYPES__RUNTIME__SESSION_MANAGER_CONFIG_HPP_

#include <algorithm>
#include <chrono>
#include <optional>

#include "trossen_sdk/configuration/base_config.hpp"
#include "trossen_sdk/configuration/config_registry.hpp"

namespace trossen::configuration {

struct SessionManagerConfig : public BaseConfig {
  std::optional<std::chrono::duration<double>> max_duration{std::chrono::seconds(20)};
  std::optional<uint32_t> max_episodes{std::nullopt};
  std::string backend_type{"trossen_mcap"};
  /// Reset duration between episodes.
  /// Positive = countdown timer (seconds). Zero = no wait (skip reset).
  /// nullopt (field absent) = infinite wait for user input.
  std::optional<std::chrono::duration<double>> reset_duration{std::nullopt};
  /// Seconds between "[rates] <stream>=<records per second> ..." lines while an episode
  /// records. Zero = no rate lines.
  double stream_rates_interval{1.0};
  /// Seconds a camera stream may go without a frame during an episode before the session
  /// stops and the episode fails: its file is kept, but out of the dataset (see
  /// SessionManager::stop_episode()). Zero = never stop for this.
  double camera_stall_timeout{15.0};
  /// Seconds an episode's end waits for the push producers to stop, all stopping at once.
  /// A producer still stopping then is left running on its own thread and the episode is
  /// closed without it. Zero = wait as long as stop() takes.
  double push_producer_stop_timeout{5.0};

  std::string type() const override { return "session_manager"; }

  static SessionManagerConfig from_json(const nlohmann::json& j) {
    SessionManagerConfig c;

    if (j.contains("max_duration")) {
      c.max_duration = std::chrono::duration<double>{j.at("max_duration").get<double>()};
    }
    if (j.contains("max_episodes")) {
      c.max_episodes = j.at("max_episodes").get<uint32_t>();
    }
    if (j.contains("backend_type")) {
      j.at("backend_type").get_to(c.backend_type);
    }
    if (j.contains("reset_duration")) {
      const auto& rd = j.at("reset_duration");
      if (rd.is_null()) {
        // Explicit null = infinite wait (same as omitting the field)
        c.reset_duration = std::nullopt;
      } else {
        double val = rd.get<double>();
        if (val > 0.0) {
          c.reset_duration = std::chrono::duration<double>{val};
        } else {
          // Zero or negative = no wait (skip reset phase entirely).
          c.reset_duration = std::chrono::duration<double>{0.0};
        }
      }
    }

    if (j.contains("stream_rates_interval")) {
      c.stream_rates_interval = std::max(0.0, j.at("stream_rates_interval").get<double>());
    }
    if (j.contains("camera_stall_timeout")) {
      c.camera_stall_timeout = std::max(0.0, j.at("camera_stall_timeout").get<double>());
    }
    if (j.contains("push_producer_stop_timeout")) {
      c.push_producer_stop_timeout =
        std::max(0.0, j.at("push_producer_stop_timeout").get<double>());
    }

    return c;
  }
};

REGISTER_CONFIG(SessionManagerConfig, "session_manager");

}  // namespace trossen::configuration

#endif  // TROSSEN_SDK__CONFIGURATION__TYPES__RUNTIME__SESSION_MANAGER_CONFIG_HPP_
