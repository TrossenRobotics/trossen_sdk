/**
 * @file trossen_rivet.cpp
 * @brief Rivet demo (2 glides, 2 followers, 1 mobile base, 3 cameras)
 *
 * The Rivet is the Workbench on a drivable platform: the same two Glide handles
 * driving the same two follower arms, plus a holonomic swerve base with a
 * vertical lift that the handles also steer.
 *
 * Two teleop roles over the same two physical handles, which is the part worth
 * understanding before reading further. The arms are joint-space pairs; the base
 * is a base-space pair whose leader synthesizes velocity from the handles'
 * joysticks and buttons. GlideSession arbitrates so no two components read the
 * same stick or button.
 *
 * Requires TROSSEN_ENABLE_RIVET, which gates the trossen_base library this
 * links against. The handle layer itself is not gated — see trossen_workbench
 * for the same rig without the base.
 */

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "libtrossen_arm/trossen_arm.hpp"
#include "nlohmann/json.hpp"
#include "trossen_sdk/configuration/cli_parser.hpp"
#include "trossen_sdk/configuration/loaders/json_loader.hpp"
#include "trossen_sdk/configuration/sdk_config.hpp"
#include "trossen_sdk/hw/active_hardware_registry.hpp"
#include "trossen_sdk/hw/arm/trossen_arm_component.hpp"
#include "trossen_sdk/hw/base/trossen_base_imu_producer.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"
#include "trossen_sdk/hw/session_control/session_control_capable.hpp"
#include "trossen_sdk/hw/teleop/teleop_capable.hpp"
#include "trossen_sdk/hw/teleop/teleop_factory.hpp"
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
    "  --config PATH      Path to robot config JSON\n"
    "                     [default: examples/trossen_rivet/config.json]\n"
    "  --set KEY=VALUE    Override a config value using dot notation (repeatable)\n"
    "  --dump-config      Print merged config as JSON and exit\n"
    "  --help             Show this help and exit\n"
    "\n"
    "Examples:\n"
    "  " << program << "\n"
    "  " << program << " --config examples/trossen_rivet/config.json\n"
    "  " << program << " --set hardware.arms.glide_left.ip_address=192.168.1.2\n"
    "  " << program << " --set session.max_duration=30\n"
    "  " << program << " --dump-config\n";
}

int main(int argc, char** argv) {
  // Flush every line immediately so progress (and the last line before any
  // stall) is always visible — important for a long-running, hardware-driven
  // recording loop.
  std::cout << std::unitbuf;

  trossen::configuration::CliParser cli(argc, argv);

  if (cli.has_flag("help")) {
    print_usage(argv[0]);
    return 0;
  }

  const std::string config_path =
    cli.get_string("config", "examples/trossen_rivet/config.json");

  if (!std::filesystem::exists(config_path)) {
    std::cerr << "Error: config file not found: " << config_path << "\n";
    return 1;
  }

  // Load JSON and apply CLI overrides
  auto j = trossen::configuration::JsonLoader::load(config_path);
  const auto overrides = cli.get_set_overrides();
  if (!overrides.empty()) {
    j = trossen::configuration::merge_overrides(j, overrides);
  }

  if (cli.has_flag("dump-config")) {
    trossen::configuration::dump_config(j, "Trossen Rivet Config");
    return 0;
  }

  // Parse unified robot config
  auto cfg = trossen::configuration::SdkConfig::from_json(j);

  // Populate GlobalConfig so SessionManager picks up session + backend settings
  cfg.populate_global_config();

  const std::string root = cfg.mcap_backend.root;

  // Derive per-type rates from the producer list
  float joint_rate_hz = 30.0f;
  float camera_fps = 30.0f;
  for (const auto& p : cfg.producers) {
    if (p.type == "zed_camera" || p.type == "realsense_camera" ||
        p.type == "opencv_camera") {
      camera_fps = p.poll_rate_hz;
      break;
    }
  }

  std::vector<std::string> config_lines = {
    "Config file:          " + config_path,
    "Root directory:       " + root,
    "Backend:              " + cfg.session.backend_type,
    "Robot name:           " + cfg.robot_name
  };

  trossen::utils::print_config_banner("Trossen Rivet Demo Usage", config_lines);

  trossen::utils::install_signal_handler();
  std::filesystem::create_directories(root);

  // ──────────────────────────────────────────────────────────
  // Initialize arm hardware from config
  // ──────────────────────────────────────────────────────────

  std::cout << "Initializing hardware...\n";

  // Arms first. Every one is a plain trossen_arm: the two Glide handles are
  // passive leaders (`actuated: false`) and the two `pro` arms are followers, a
  // distinction that lives entirely in their config rather than in their type.
  std::unordered_map<std::string,
    std::shared_ptr<trossen::hw::arm::TrossenArmComponent>> arm_components;

  for (const auto& [id, arm_cfg] : cfg.hardware.arms) {
    auto component = trossen::hw::HardwareRegistry::create(
      "trossen_arm", id, arm_cfg.to_json(), true);
    arm_components[id] =
      std::dynamic_pointer_cast<trossen::hw::arm::TrossenArmComponent>(component);
    std::cout << "  [ok] Arm [" << id << "] configured (" << arm_cfg.ip_address
              << ", " << arm_cfg.model
              << (arm_cfg.actuated ? "" : ", passive leader") << ")\n";
  }

  // Then the controls — after the arms, because glide_arm_input resolves the
  // handle arms above by id out of the active registry. Nothing in the SDK
  // enforces that order; it is this call sequence, which is why a lookup miss
  // reports the ordering rather than a bare "not found".
  std::unordered_map<std::string,
    std::shared_ptr<trossen::hw::HardwareComponent>> controls;

  // Anything that can drive session transitions gets attached to the manager
  // below. Collected by interface rather than by type so a different button
  // source needs no change here.
  std::vector<std::shared_ptr<trossen::hw::session_control::SessionControlCapable>>
    session_ctrls;

  for (const auto& [id, ctrl_cfg] : cfg.hardware.controls) {
    // Return instead of throwing out of main(), so the arms above are released.
    std::shared_ptr<trossen::hw::HardwareComponent> component;
    try {
      component = trossen::hw::HardwareRegistry::create(
        ctrl_cfg.type, id, ctrl_cfg.to_json(), true);
    } catch (const std::exception& e) {
      std::cerr << "Error: control [" << id << "] failed to come up: " << e.what() << "\n";
      trossen::hw::ActiveHardwareRegistry::clear();
      return 1;
    }
    controls[id] = component;

    if (auto sc = std::dynamic_pointer_cast<
          trossen::hw::session_control::SessionControlCapable>(component)) {
      session_ctrls.push_back(sc);
    }

    std::cout << "  [ok] Control [" << id << "] configured (type="
              << ctrl_cfg.type << ")\n";
  }

  // The base last, because configure() is the slowest step in the whole
  // bring-up: it waits for the base to report ready and then re-homes the
  // swerve modules, which is tens of seconds. Everything above has already
  // failed fast by the time this blocks, so a config typo does not cost a
  // homing cycle before it is reported.
  //
  // Created through the registry by `type` rather than by naming the class, so
  // the same code brings up a differential-drive slate_base. Registered active
  // so the base-space teleop pair below can resolve it by id.
  std::shared_ptr<trossen::hw::HardwareComponent> base_component;
  std::string base_id;

  if (cfg.hardware.mobile_base.has_value()) {
    const auto& base_cfg = *cfg.hardware.mobile_base;
    base_id = base_cfg.type;
    // The step most likely to fail (base not ready, homing failed), so it is
    // reported rather than left to escape main(), which would terminate without
    // unwinding and skip releasing the hardware configured above.
    try {
      base_component = trossen::hw::HardwareRegistry::create(
        base_cfg.type, base_id, base_cfg.to_json(), true);
    } catch (const std::exception& e) {
      std::cerr << "Error: base [" << base_id << "] failed to come up: " << e.what() << "\n";
      trossen::hw::ActiveHardwareRegistry::clear();
      return 1;
    }
    std::cout << "  [ok] Base [" << base_id << "] configured\n";
  } else {
    // Not fatal: the arms and handles above are a working Workbench. Said out
    // loud because a Rivet whose base silently did not appear looks like a base
    // that failed to move.
    std::cout << "  [--] No hardware.mobile_base in config; running without a base\n";
  }

  // ──────────────────────────────────────────────────────────
  // Session Manager + producers
  // ──────────────────────────────────────────────────────────

  trossen::runtime::SessionManager mgr;
  std::cout << "\nInitialized Session Manager\n";
  std::cout << "  Starting episode index: " << mgr.stats().current_episode_index << "\n";
  if (mgr.stats().current_episode_index > 0) {
    std::cout << "  (Resuming from existing episodes in directory)\n";
  }
  std::cout << "\n";

  // Pre-initialize camera hardware (keyed by camera id for producer lookup)
  std::unordered_map<std::string,
    std::shared_ptr<trossen::hw::HardwareComponent>> camera_components;
  std::unordered_map<std::string,
    const trossen::configuration::CameraConfig*> camera_cfg_map;
  for (const auto& cam_cfg : cfg.hardware.cameras) {
    auto cam_component = trossen::hw::HardwareRegistry::create(
      cam_cfg.type, cam_cfg.id, cam_cfg.to_json());
    camera_components[cam_cfg.id] = cam_component;
    camera_cfg_map[cam_cfg.id] = &cam_cfg;
    std::cout << "  [ok] Camera [" << cam_cfg.id << "] initialized ("
              << cam_cfg.serial_number << ")\n";
  }

  std::cout << "Creating producers...\n";

  // The base IMU producer emits at the IMU's own rate. The record-count check
  // after each episode leaves its records out.
  std::vector<std::shared_ptr<trossen::hw::base::TrossenBaseImuProducer>> base_imu_producers;

  // One producer per entry in the producers list
  for (const auto& prod_cfg : cfg.producers) {
    const auto period =
      std::chrono::milliseconds(static_cast<int>(1000.0f / prod_cfg.poll_rate_hz));

    if (arm_components.count(prod_cfg.hardware_id)) {
      auto prod = trossen::runtime::ProducerRegistry::create(
        prod_cfg.type,
        arm_components.at(prod_cfg.hardware_id),
        prod_cfg.to_registry_json());
      mgr.add_producer(prod, period);
      std::cout << "  [ok] Arm producer [" << prod_cfg.stream_id << "] ("
                << prod_cfg.poll_rate_hz << " Hz)\n";
    } else if (controls.count(prod_cfg.hardware_id)) {
      auto prod = trossen::runtime::ProducerRegistry::create(
        prod_cfg.type,
        controls.at(prod_cfg.hardware_id),
        prod_cfg.to_registry_json());
      mgr.add_producer(prod, period);
      std::cout << "  [ok] Component producer [" << prod_cfg.stream_id << "] (type="
                << prod_cfg.type << ", " << prod_cfg.poll_rate_hz << " Hz)\n";
    } else if (base_component && prod_cfg.hardware_id == base_id &&
               trossen::runtime::PushProducerRegistry::is_registered(prod_cfg.type)) {
      auto prod = trossen::runtime::PushProducerRegistry::create(
        prod_cfg.type, base_component, prod_cfg.to_registry_json());
      mgr.add_push_producer(prod);
      if (auto imu = std::dynamic_pointer_cast<trossen::hw::base::TrossenBaseImuProducer>(prod)) {
        base_imu_producers.push_back(imu);
      }
      std::cout << "  [ok] Base producer (push) [" << prod_cfg.stream_id << "] (type="
                << prod_cfg.type << ")\n";
    } else if (base_component && prod_cfg.hardware_id == base_id) {
      auto prod = trossen::runtime::ProducerRegistry::create(
        prod_cfg.type, base_component, prod_cfg.to_registry_json());
      mgr.add_producer(prod, period);
      std::cout << "  [ok] Base producer [" << prod_cfg.stream_id << "] ("
                << prod_cfg.poll_rate_hz << " Hz)\n";
    } else if (camera_components.count(prod_cfg.hardware_id)) {
      const auto* cam = camera_cfg_map.at(prod_cfg.hardware_id);
      if (trossen::runtime::PushProducerRegistry::is_registered(prod_cfg.type)) {
        auto prod = trossen::runtime::PushProducerRegistry::create(
          prod_cfg.type,
          camera_components.at(prod_cfg.hardware_id),
          prod_cfg.to_registry_json(cam->width, cam->height, cam->fps));
        mgr.add_push_producer(prod);
        std::cout << "  [ok] Camera producer (push) [" << prod_cfg.stream_id << "] ("
                  << cam->width << "x" << cam->height << ")\n";
      } else {
        auto prod = trossen::runtime::ProducerRegistry::create(
          prod_cfg.type,
          camera_components.at(prod_cfg.hardware_id),
          prod_cfg.to_registry_json(cam->width, cam->height, cam->fps));
        mgr.add_producer(prod, period);
        std::cout << "  [ok] Camera producer [" << prod_cfg.stream_id << "] ("
                  << prod_cfg.poll_rate_hz << " Hz, "
                  << cam->width << "x" << cam->height << ")\n";
      }
    }
  }

  std::cout << "\nProducers registered. Ready to record.\n";

  // ──────────────────────────────────────────────────────────
  // Observers: registered once, started lazily on first episode, persist across episodes.
  // ──────────────────────────────────────────────────────────

  if (!cfg.observers.empty()) {
    std::cout << "Creating observers...\n";
    // Fail loud on construction errors so a typo'd observer type or missing build flag
    // does not silently leave the operator with an empty viewer. On failure we print a
    // diagnostic hint (registered types + rerun build flag) and `return 1`. Returning
    // (rather than rethrowing) keeps `mgr` in scope so its destructor runs ~SessionManager
    // -> shutdown(), which joins producer threads cleanly; an exception escaping main()
    // would invoke std::terminate before unwinding on most GCC builds.
    for (const auto& obs_cfg : cfg.observers) {
      if (!obs_cfg.enabled) {
        std::cout << "  [disabled] Observer [" << obs_cfg.id << "] type=" << obs_cfg.type
                  << " (skipped: enabled=false)\n";
        continue;
      }
      try {
        auto obs = trossen::observer::ObserverRegistry::create(
          obs_cfg.type, obs_cfg.raw_json);
        mgr.add_observer(obs);
        std::cout << "  [ok] Observer [" << obs_cfg.id << "] type=" << obs_cfg.type
                  << " subscriptions=" << obs_cfg.subscriptions.size() << "\n";
      } catch (const std::exception& e) {
        // Observers are non-essential by design: a missing/misconfigured one logs and
        // is skipped, so recording continues without the visual stream. The hint below
        // points at the build flag for the common "type not registered" case.
        std::cerr << "  [skip] Observer [" << obs_cfg.id << "] type=" << obs_cfg.type
                  << " failed to construct: " << e.what() << "\n";
        const auto types =
          trossen::observer::ObserverRegistry::get_registered_types();
        std::cerr << "         Registered observer types:";
        for (const auto& t : types) std::cerr << " " << t;
        std::cerr << "\n";
        if (!trossen::observer::ObserverRegistry::is_registered(obs_cfg.type)) {
          std::cerr << "         Hint: type '" << obs_cfg.type
                    << "' is not registered. Rebuild with the matching CMake option "
                    << "(e.g. -DTROSSEN_ENABLE_RERUN_OBSERVER=ON for the 'rerun' type) "
                    << "or set 'enabled': false on this observer to silence the warning.\n";
        }
        continue;
      }
    }
  }

  // ──────────────────────────────────────────────────────────
  // Teleop controllers
  // ──────────────────────────────────────────────────────────

  auto controllers = trossen::hw::teleop::create_controllers_from_global_config();

  // Hand the controllers to the SessionManager, which owns their per-episode
  // lifecycle: before each episode it pauses the mirror, re-homes any arm that
  // opted into the episode lifecycle (episode_lifecycle_enabled in its config),
  // and re-arms teleop; it starts mirroring when recording goes live, resets
  // between episodes, and stops teleop at shutdown.
  const bool has_teleop = !controllers.empty();
  for (auto& ctrl : controllers) mgr.add_teleop(std::move(ctrl));

  // ──────────────────────────────────────────────────────────
  // Session control from the Glide handle buttons
  // ──────────────────────────────────────────────────────────

  // attach_session_control() installs the callbacks and then starts the source,
  // in that order — after start() the poller reads the callbacks without
  // locking, so it must not be started first.
  //
  // Return rather than let attach throw: the manager holds one source at a time
  // and rejects a second, and an exception escaping main() would terminate
  // before `mgr` unwound, leaving its producer threads unjoined.
  if (session_ctrls.size() > 1) {
    std::cerr << "Error: " << session_ctrls.size() << " session-control sources in "
              << "hardware.controls; the session accepts one. Remove the extras.\n";
    return 1;
  }
  for (auto& sc : session_ctrls) {
    mgr.attach_session_control(sc);
  }
  if (!session_ctrls.empty()) {
    std::cout << "\nSession control live on the Glide buttons: start/next, "
                 "stop session, re-record.\n";
  }

  // ──────────────────────────────────────────────────────────
  // Register lifecycle callbacks
  // ──────────────────────────────────────────────────────────

  // Count depth-capable cameras once for sanity checks. A stereo camera recording its
  // right eye ("capture_right") emits a second image stream, so it counts twice.
  int depth_cameras = 0;
  int camera_streams = 0;
  for (const auto& cam : cfg.hardware.cameras) {
    if (cam.use_depth) ++depth_cameras;
    camera_streams += cam.extra.value("capture_right", false) ? 2 : 1;
  }

  // Every non-camera producer polls at the joint rate: the arms, and also the
  // base and the vacuum. Counting only the arms under-expects by one stream per
  // extra producer and fails the check on a healthy episode.
  int joint_rate_streams = 0;
  for (const auto& p : cfg.producers) {
    if (camera_cfg_map.count(p.hardware_id)) continue;
    if (trossen::runtime::PushProducerRegistry::is_registered(p.type)) continue;
    ++joint_rate_streams;
  }

  // After each episode: print a summary and run sanity checks. (Teleop reset and
  // arm re-homing are owned by the SessionManager.)
  mgr.on_episode_ended([&](const trossen::runtime::SessionManager::Stats& stats) {
    trossen::utils::print_episode_summary(stats.current_episode_path, stats);

    trossen::utils::SanityCheckConfig sanity_cfg{
      stats.elapsed.count(),
      joint_rate_streams,
      joint_rate_hz,
      camera_streams,
      static_cast<int>(camera_fps),
      5.0,
      depth_cameras
    };
    // The push producers have stopped by the time this callback runs.
    uint64_t imu_records = 0;
    for (const auto& imu : base_imu_producers) imu_records += imu->episode_records();
    const uint64_t rate_checked_records =
      stats.records_written_current > imu_records
        ? stats.records_written_current - imu_records : 0;
    perform_sanity_check(stats.current_episode_index, rate_checked_records, sanity_cfg);
  });

  // Shutdown: the SessionManager stops teleop and returns those arms to rest.
  // If teleop is disabled (no controllers), return each arm to rest directly so
  // they don't stay in their last commanded pose.
  //
  // The base needs the same treatment for a sharper reason than the arms do: its
  // wheels HOLD their last commanded velocity, so a base left mid-command keeps
  // driving. Reached through
  // BaseSpaceTeleop rather than its concrete type, so this stays correct for any
  // base the config names.
  mgr.on_pre_shutdown([&]() {
    if (!has_teleop) {
      for (auto& [id, arm] : arm_components) arm->end_teleop();
      if (auto base = trossen::hw::teleop::as_capable<
            trossen::hw::teleop::BaseSpaceTeleop>(base_component)) {
        base->end_teleop();
      }
    }
  });

  // ──────────────────────────────────────────────────────────
  // Episode loop
  // ──────────────────────────────────────────────────────────

  while (true) {
    if (trossen::utils::g_stop_requested) {
      std::cout << "\n\nStopping at user request (Ctrl+C).\n";
      break;
    }

    mgr.print_episode_header();

    if (!mgr.start_episode()) {
      break;
    }

    std::cout << "Recording...\n";

    auto action = mgr.monitor_episode();

    // A stop mid-episode has already discarded the partial recording.
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      mgr.discard_current_episode();
      continue;
    }

    if (mgr.is_episode_active()) {
      mgr.stop_episode();
    }

    if (trossen::utils::g_stop_requested) {
      std::cout << "\nStopping at user request (Ctrl+C).\n";
      break;
    }

    action = mgr.wait_for_reset();
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      mgr.discard_last_episode();
      continue;
    }
  }

  // shutdown() calls stop_episode() (no-op if already stopped) then on_pre_shutdown
  mgr.shutdown();

  const auto final_stats = mgr.stats();
  std::vector<std::string> extra_info = {
    "Data streams:         " + std::to_string(cfg.hardware.arms.size()) + " arms + " +
      std::to_string(cfg.hardware.cameras.size()) + " cameras + " +
      std::to_string(cfg.hardware.controls.size()) + " controls" +
      (base_component ? " + 1 base" : "")
  };
  trossen::utils::print_final_summary(
    final_stats.total_episodes_completed, root, extra_info);

  // HardwareRegistry::create() registered every component in the ActiveHardwareRegistry,
  // whose backing map is a function-local static. Returning without this leaves that map
  // holding the last shared_ptr to each component, so the destructors run during static
  // destruction — after libcudart has unloaded. A ZED camera closing there fails every
  // CUDA call with cudaErrorCudartUnloading and may leave the Argus provider claimed,
  // which then breaks the *next* run's stream start. Release them while CUDA is alive.
  trossen::hw::ActiveHardwareRegistry::clear();

  return 0;
}
