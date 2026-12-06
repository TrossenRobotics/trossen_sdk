/**
 * @file zed_multi_camera.cpp
 * @brief Camera-only recording demo: several ZED X cameras, no arms
 *
 * Records every camera in the config through the normal SessionManager →
 * push producer → backend path, so it exercises exactly what a robot
 * recording does for its cameras.  A ZED camera with "capture_right": true
 * also records its right sensor as stream "<id>_right".
 *
 * An optional top-level "mock_arms" list adds synthetic joint-state streams
 * (MockJointStateProducer) so a soak test carries the same mix of streams as
 * a real robot recording:
 *   "mock_arms": [{"stream_id": "follower_left", "rate_hz": 30.0, "num_joints": 7}]
 *
 * Usage:
 *   ./zed_multi_camera [OPTIONS]
 *
 *   --config PATH       Path to config JSON
 *                       [default: examples/zed_multi_camera/config.json]
 *   --set KEY=VALUE     Override a config value using dot notation (repeatable)
 *   --dump-config       Print merged config as JSON and exit
 *   --help              Show this help and exit
 *
 * Examples:
 *   ./zed_multi_camera --set session.max_duration=30 --set session.max_episodes=1
 */

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "nlohmann/json.hpp"
#include "trossen_sdk/configuration/cli_parser.hpp"
#include "trossen_sdk/configuration/loaders/json_loader.hpp"
#include "trossen_sdk/configuration/sdk_config.hpp"
#include "trossen_sdk/hw/arm/mock_joint_producer.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"
#include "trossen_sdk/observer/observer_registry.hpp"
#include "trossen_sdk/runtime/producer_registry.hpp"
#include "trossen_sdk/runtime/push_producer_registry.hpp"
#include "trossen_sdk/runtime/session_manager.hpp"
#include "trossen_sdk/utils/app_utils.hpp"

static void print_usage(const char* program) {
  std::cout <<
    "Usage: " << program << " [OPTIONS]\n"
    "\n"
    "Options:\n"
    "  --config PATH      Path to config JSON\n"
    "                     [default: examples/zed_multi_camera/config.json]\n"
    "  --set KEY=VALUE    Override a config value using dot notation (repeatable)\n"
    "  --dump-config      Print merged config as JSON and exit\n"
    "  --help             Show this help and exit\n";
}

int main(int argc, char** argv) {
  std::cout << std::unitbuf;

  trossen::configuration::CliParser cli(argc, argv);
  if (cli.has_flag("help")) {
    print_usage(argv[0]);
    return 0;
  }

  const std::string config_path =
    cli.get_string("config", "examples/zed_multi_camera/config.json");
  if (!std::filesystem::exists(config_path)) {
    std::cerr << "Error: config file not found: " << config_path << "\n";
    return 1;
  }

  auto j = trossen::configuration::JsonLoader::load(config_path);
  const auto overrides = cli.get_set_overrides();
  if (!overrides.empty()) {
    try {
      j = trossen::configuration::merge_overrides(j, overrides);
    } catch (const std::invalid_argument& e) {
      std::cerr << "Error: " << e.what() << "\n";
      return 1;
    }
  }
  if (cli.has_flag("dump-config")) {
    trossen::configuration::dump_config(j, "ZED Multi-Camera Config");
    return 0;
  }

  auto cfg = trossen::configuration::SdkConfig::from_json(j);
  cfg.populate_global_config();
  const std::string root = cfg.mcap_backend.root;

  std::vector<std::string> config_lines = {
    "Config file:          " + config_path,
    "Root directory:       " + root,
    "Backend:              " + cfg.session.backend_type,
  };
  for (const auto& cam : cfg.hardware.cameras) {
    config_lines.push_back(
      "Camera [" + cam.id + "]:  " + cam.serial_number + "  " +
      cam.extra.value("resolution", std::string("default")) +
      " @ " + std::to_string(cam.fps) + " fps" +
      (cam.extra.value("capture_right", false) ? "  (left + right)" : ""));
  }
  trossen::utils::print_config_banner("ZED Multi-Camera Demo", config_lines);

  trossen::utils::install_signal_handler();
  std::filesystem::create_directories(root);

  trossen::runtime::SessionManager mgr;

  // Open cameras (keyed by camera id for producer lookup)
  std::unordered_map<std::string,
    std::shared_ptr<trossen::hw::HardwareComponent>> camera_components;
  std::unordered_map<std::string,
    const trossen::configuration::CameraConfig*> camera_cfg_map;
  for (const auto& cam_cfg : cfg.hardware.cameras) {
    camera_components[cam_cfg.id] = trossen::hw::HardwareRegistry::create(
      cam_cfg.type, cam_cfg.id, cam_cfg.to_json());
    camera_cfg_map[cam_cfg.id] = &cam_cfg;
    std::cout << "  [ok] Camera [" << cam_cfg.id << "] opened ("
              << cam_cfg.serial_number << ")\n";
  }

  for (const auto& prod_cfg : cfg.producers) {
    if (!camera_components.count(prod_cfg.hardware_id)) {
      std::cerr << "  [skip] Producer [" << prod_cfg.stream_id
                << "]: no camera with id '" << prod_cfg.hardware_id << "'\n";
      continue;
    }
    const auto* cam = camera_cfg_map.at(prod_cfg.hardware_id);
    const auto json = prod_cfg.to_registry_json(cam->width, cam->height, cam->fps);
    if (trossen::runtime::PushProducerRegistry::is_registered(prod_cfg.type)) {
      mgr.add_push_producer(trossen::runtime::PushProducerRegistry::create(
        prod_cfg.type, camera_components.at(prod_cfg.hardware_id), json));
    } else {
      mgr.add_producer(trossen::runtime::ProducerRegistry::create(
        prod_cfg.type, camera_components.at(prod_cfg.hardware_id), json),
        std::chrono::milliseconds(static_cast<int>(1000.0f / prod_cfg.poll_rate_hz)));
    }
    std::cout << "  [ok] Camera producer [" << prod_cfg.stream_id << "]\n";
  }

  // Synthetic arm streams, polled like a real arm producer
  if (j.contains("mock_arms")) {
    for (const auto& arm : j.at("mock_arms")) {
      trossen::hw::arm::MockJointStateProducer::Config mc;
      mc.id = arm.value("stream_id", std::string("mock"));
      mc.rate_hz = arm.value("rate_hz", 30.0);
      mc.num_joints = arm.value("num_joints", static_cast<size_t>(7));
      mgr.add_producer(
        std::make_shared<trossen::hw::arm::MockJointStateProducer>(mc),
        std::chrono::milliseconds(static_cast<int>(1000.0 / mc.rate_hz)));
      std::cout << "  [ok] Mock arm producer [" << mc.id << "] (" << mc.rate_hz << " Hz)\n";
    }
  }

  for (const auto& obs_cfg : cfg.observers) {
    if (!obs_cfg.enabled) continue;
    try {
      mgr.add_observer(
        trossen::observer::ObserverRegistry::create(obs_cfg.type, obs_cfg.raw_json));
    } catch (const std::exception& e) {
      std::cerr << "  [skip] Observer [" << obs_cfg.id << "]: " << e.what() << "\n";
    }
  }

  mgr.on_episode_ended([](const trossen::runtime::SessionManager::Stats& stats) {
    trossen::utils::print_episode_summary(stats.current_episode_path, stats);
  });

  while (!trossen::utils::g_stop_requested) {
    mgr.print_episode_header();
    if (!mgr.start_episode()) break;

    std::cout << "Recording...\n";
    auto action = mgr.monitor_episode();
    // A stop mid-episode has already discarded the partial recording.
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      mgr.discard_current_episode();
      continue;
    }
    if (mgr.is_episode_active()) mgr.stop_episode();
    if (trossen::utils::g_stop_requested) break;

    action = mgr.wait_for_reset();
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      mgr.discard_last_episode();
      continue;
    }
  }

  mgr.shutdown();
  trossen::utils::print_final_summary(
    mgr.stats().total_episodes_completed, root,
    {"Data streams:         " + std::to_string(cfg.hardware.cameras.size()) + " cameras"});
  return 0;
}
