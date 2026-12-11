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

#include <atomic>
#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sstream>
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
#include "trossen_sdk/hw/glide/glide_session.hpp"
#include "trossen_sdk/hw/host/log_producer.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"
#include "trossen_sdk/hw/session_control/session_control_capable.hpp"
#include "trossen_sdk/hw/teleop/teleop_capable.hpp"
#include "trossen_sdk/hw/teleop/teleop_factory.hpp"
#include "trossen_sdk/observer/observer_registry.hpp"
#include "trossen_sdk/runtime/producer_registry.hpp"
#include "trossen_sdk/runtime/push_producer_registry.hpp"
#include "trossen_sdk/runtime/session_manager.hpp"
#include "trossen_sdk/utils/log_capture.hpp"
#include "trossen_sdk/utils/timed_call.hpp"

#include "trossen_sdk/utils/app_utils.hpp"

/// After "[status] ... exited" the process still destroys the SessionManager and the hardware
/// (each ZED camera's close() is given up to 3 s) and runs static teardown. If that has not
/// finished this long after the output files were closed, the process is ended.
static constexpr std::chrono::seconds kTeardownTimeout{8};

/// Set by the SIGUSR1 handler; read and cleared by the skip listener.
static std::atomic<bool> g_skip_reset_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "the SIGUSR1 handler may only touch a lock-free atomic");

/// SIGUSR1 handler: only stores a flag, which is async-signal-safe.
static void on_skip_signal(int) { g_skip_reset_requested.store(true); }

/// Print one line for an operator screen to follow: "[status] <local time> <text>".
static void print_status(const std::string& text) {
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm local{};
  localtime_r(&now, &local);
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
  std::cout << "[status] " << stamp << " " << text << "\n";
}

/// Passive leaders with haptics or gripper feedback, by arm id.
using LeaderMap =
  std::unordered_map<std::string, std::shared_ptr<trossen::hw::arm::TrossenArmComponent>>;

/**
 * @brief Live haptics tuning for an operator screen: re-reads a settings file and prints what the
 *        leaders' haptics see.
 *
 * One thread, started by start() and stopped by stop(), which must run before the hardware is
 * shut down. Every 100 ms it prints, per leader, "[haptics] <arm> twist=<N*m> grip=<N>
 * trig_vel=<rad/s> trig_n=<N> osc=<0|1> marks=<count>", the twist and grip being peaks over
 * those 100 ms. When the settings file changes it posts it to the leaders and prints
 * "[haptics] applied seq=<n>", or "[haptics] reload failed: <why>" and keeps the old values.
 * The file is {"seq": n, "leaders": {"<arm>": {"haptics": {...}, "gripper_feedback": {...}}}}.
 * A mark is a press of the claimed button on that leader's handle.
 */
class HapticsTuner {
public:
  /**
   * @param leaders Leaders to read and post to.
   * @param live_file Settings file to watch.
   * @param marks Arm id to button bit, claimed for marks.
   * @throws std::runtime_error if a mark button is already claimed by another component.
   */
  HapticsTuner(LeaderMap leaders, std::filesystem::path live_file,
               std::unordered_map<std::string, int> marks)
    : leaders_(std::move(leaders)), live_file_(std::move(live_file)), marks_(std::move(marks)) {
    for (const auto& [arm, bit] : marks_) {
      trossen::hw::glide::GlideSession::instance().claim_inputs(
        arm, kComponentId, {trossen::hw::glide::glide_button(bit)});
      mark_counts_[arm] = 0;
      mark_held_[arm] = 0;
    }
  }

  ~HapticsTuner() { stop(); }

  void start() {
    running_.store(true);
    thread_ = std::thread([this]() { run(); });
  }

  /// Stop and join the thread and release the mark buttons. Safe to call twice.
  void stop() {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
    trossen::hw::glide::GlideSession::instance().release_claims(kComponentId);
  }

private:
  static constexpr const char* kComponentId = "haptics_tuning";
  /// Button polls a press must last to count as a mark, at kPollPeriod: 40 ms.
  static constexpr int kMarkPolls = 2;
  static constexpr std::chrono::milliseconds kPollPeriod{20};
  static constexpr int kPollsPerReport = 5;

  void run() {
    int polls = 0;
    while (running_.load()) {
      try {
        poll_marks();
        if (++polls % kPollsPerReport == 0) {
          reload_if_changed();
          report();
        }
      } catch (const std::exception& e) {
        std::cout << std::string("[haptics] error: ") + e.what() + "\n";
      }
      std::this_thread::sleep_for(kPollPeriod);
    }
  }

  void poll_marks() {
    for (const auto& [arm, bit] : marks_) {
      const auto in = trossen::hw::glide::GlideSession::instance().read_inputs(arm);
      int& held = mark_held_[arm];
      if (in && in->button(bit)) {
        if (++held == kMarkPolls) ++mark_counts_[arm];
      } else {
        held = 0;
      }
    }
  }

  void reload_if_changed() {
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(live_file_, ec);
    if (ec || (loaded_once_ && stamp == last_stamp_)) return;
    last_stamp_ = stamp;
    loaded_once_ = true;
    std::string seq = "?";
    try {
      std::ifstream in(live_file_);
      const auto j = nlohmann::json::parse(in);
      if (j.contains("seq")) seq = j.at("seq").dump();
      std::vector<std::pair<std::shared_ptr<trossen::hw::arm::TrossenArmComponent>,
                            trossen::hw::arm::LeaderFeedbackConfig>> posts;
      for (const auto& [arm, block] : j.at("leaders").items()) {
        const auto it = leaders_.find(arm);
        if (it == leaders_.end()) {
          throw std::invalid_argument("'" + arm + "' is not a leader with haptics; use one of "
                                      "the arms named in the [haptics] config lines");
        }
        trossen::hw::arm::LeaderFeedbackConfig cfg;
        for (const auto& [key, value] : block.items()) {
          if (key == "haptics") {
            cfg.haptics = value.get<trossen::hw::teleop::ContactHapticsConfig>();
          } else if (key == "gripper_feedback") {
            cfg.gripper_feedback = value.get<trossen::hw::teleop::GripperFeedbackConfig>();
          } else {
            throw std::invalid_argument("'" + arm + "': unknown block '" + key +
                                        "'; valid blocks: haptics, gripper_feedback");
          }
        }
        posts.emplace_back(it->second, cfg);
      }
      // Every leader's values are checked by its post; a failure part way leaves the earlier
      // leaders on the new values, which the next good file replaces.
      for (auto& [leader, cfg] : posts) leader->post_feedback_config(cfg);
      std::cout << "[haptics] applied seq=" + seq + "\n";
    } catch (const std::exception& e) {
      std::cout << "[haptics] reload failed seq=" + seq + ": " + e.what() +
                   "; fix the settings file, the previous values stay\n";
    }
  }

  void report() {
    for (const auto& [arm, leader] : leaders_) {
      const auto r = leader->take_feedback_readout();
      std::ostringstream line;
      line.setf(std::ios::fixed);
      line.precision(3);
      line << "[haptics] " << arm << " twist=" << r.twist_peak_nm << " grip=" << r.grip_peak_n
           << " trig_vel=" << r.trigger_velocity_rad_s << " trig_n=" << r.trigger_effort_n
           << " osc=" << (r.oscillating ? 1 : 0) << " marks="
           << (mark_counts_.count(arm) ? mark_counts_.at(arm) : 0) << "\n";
      std::cout << line.str();
    }
  }

  LeaderMap leaders_;
  std::filesystem::path live_file_;
  std::unordered_map<std::string, int> marks_;
  std::unordered_map<std::string, int> mark_counts_;
  std::unordered_map<std::string, int> mark_held_;
  std::filesystem::file_time_type last_stamp_{};
  bool loaded_once_{false};
  std::atomic<bool> running_{false};
  std::thread thread_;
};

/// Parse "arm:bit,arm:bit" into arm id to button bit.
static std::unordered_map<std::string, int> parse_marks(const std::string& text) {
  std::unordered_map<std::string, int> marks;
  std::stringstream items(text);
  std::string item;
  while (std::getline(items, item, ',')) {
    const auto colon = item.find(':');
    if (colon == std::string::npos) {
      throw std::invalid_argument("--haptics-marks: '" + item + "' is not ARM:BIT, e.g. "
                                  "glide_left:2");
    }
    marks[item.substr(0, colon)] = std::stoi(item.substr(colon + 1));
  }
  return marks;
}

static void print_usage(const char* program) {
  std::cout <<
    "Usage: " << program << " [OPTIONS]\n"
    "\n"
    "Options:\n"
    "  --config PATH      Path to robot config JSON\n"
    "                     [default: examples/trossen_rivet/config.json]\n"
    "  --set KEY=VALUE    Override a config value using dot notation (repeatable)\n"
    "  --dump-config      Print merged config as JSON and exit\n"
    "  --haptics-live PATH  Watch PATH for new haptics values and print [haptics] readout\n"
    "                     lines every 100 ms (operator app TUNE page)\n"
    "  --haptics-marks ARM:BIT,...  With --haptics-live: Glide buttons counted as marks\n"
    "  --help             Show this help and exit\n"
    "\n"
    "SIGUSR1 ends a reset early, as the Glide 'start' button does.\n"
    "\n"
    "Examples:\n"
    "  " << program << "\n"
    "  " << program << " --config examples/trossen_rivet/config.json\n"
    "  " << program << " --set hardware.arms.glide_left.ip_address=192.168.1.2\n"
    "  " << program << " --set session.max_duration=30\n"
    "  " << program << " --dump-config\n";
}

/// The whole session, from argument parsing to releasing the hardware.
/// @return Exit status
static int run_session(int argc, char** argv) {
  // Flush every line immediately so progress (and the last line before any
  // stall) is always visible — important for a long-running, hardware-driven
  // recording loop.
  std::cout << std::unitbuf;

  // SIGUSR1 (skip the reset) only sets a flag. A handler, not a blocked mask:
  // libraries start threads before main() runs, and the signal may land on any of
  // them; without a handler its default action ends the process. SA_RESTART keeps
  // interrupted system calls running.
  struct sigaction skip_action {};
  skip_action.sa_handler = on_skip_signal;
  sigemptyset(&skip_action.sa_mask);
  skip_action.sa_flags = SA_RESTART;
  sigaction(SIGUSR1, &skip_action, nullptr);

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

  // Capture every line the process prints, from here on, into a session log in the
  // dataset folder, before any hardware connects so startup errors are kept too.
  // A log_capture producer also records the lines into each episode.
  {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    gmtime_r(&now, &utc);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc);
    const std::filesystem::path session_log = std::filesystem::path(root) /
      cfg.mcap_backend.dataset_id / (std::string("session_") + stamp + ".log");
    trossen::utils::LogCapture::instance().install(session_log);
    std::cout << "Session log:          " << session_log.string() << "\n";
  }

  // Derive the camera rate from the producer list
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
  // Log records arrive whenever the process prints, so the check leaves them out too.
  std::vector<std::shared_ptr<trossen::hw::host::LogProducer>> log_producers;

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
    } else if (prod_cfg.hardware_id.empty() &&
               trossen::runtime::PushProducerRegistry::is_registered(prod_cfg.type)) {
      auto prod = trossen::runtime::PushProducerRegistry::create(
        prod_cfg.type, nullptr, prod_cfg.to_registry_json());
      mgr.add_push_producer(prod);
      if (auto log = std::dynamic_pointer_cast<trossen::hw::host::LogProducer>(prod)) {
        log_producers.push_back(log);
      }
      std::cout << "  [ok] Producer (push) [" << prod_cfg.stream_id << "] (type="
                << prod_cfg.type << ")\n";
    } else if (prod_cfg.hardware_id.empty()) {
      auto prod = trossen::runtime::ProducerRegistry::create(
        prod_cfg.type, nullptr, prod_cfg.to_registry_json());
      mgr.add_producer(prod, period);
      std::cout << "  [ok] Producer [" << prod_cfg.stream_id << "] (type=" << prod_cfg.type
                << ", " << prod_cfg.poll_rate_hz << " Hz)\n";
    } else {
      throw std::invalid_argument(
        "trossen_rivet: producer '" + prod_cfg.stream_id + "' names hardware_id '" +
        prod_cfg.hardware_id + "', which no hardware entry defines; fix the id or remove "
        "the producer");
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

  // Every polled non-camera producer emits at its own poll rate. The check
  // multiplies one rate by a stream count, so it is given their summed rate as a
  // single stream.
  float polled_records_per_s = 0.0f;
  for (const auto& p : cfg.producers) {
    if (camera_cfg_map.count(p.hardware_id)) continue;
    if (trossen::runtime::PushProducerRegistry::is_registered(p.type)) continue;
    polled_records_per_s += p.poll_rate_hz;
  }

  // After each episode: print a summary and run sanity checks. (Teleop reset and
  // arm re-homing are owned by the SessionManager.)
  mgr.on_episode_ended([&](const trossen::runtime::SessionManager::Stats& stats) {
    trossen::utils::print_episode_summary(stats.current_episode_path, stats);

    trossen::utils::SanityCheckConfig sanity_cfg{
      stats.elapsed.count(),
      1,
      polled_records_per_s,
      camera_streams,
      static_cast<int>(camera_fps),
      5.0,
      depth_cameras
    };
    // The push producers have stopped by the time this callback runs.
    uint64_t unchecked_records = 0;
    for (const auto& imu : base_imu_producers) unchecked_records += imu->episode_records();
    for (const auto& log : log_producers) unchecked_records += log->episode_records();
    const uint64_t rate_checked_records =
      stats.records_written_current > unchecked_records
        ? stats.records_written_current - unchecked_records : 0;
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
  // Session start: staging poses
  // ──────────────────────────────────────────────────────────

  // Every component with a staging pose (follower arms, the lift) moves there
  // once, in parallel, before teleop starts. get() rethrows the first failure;
  // the other futures join as the vector unwinds.
  print_status("staging");
  try {
    std::vector<std::shared_ptr<trossen::hw::teleop::TeleopCapable>> staged;
    for (auto& [id, arm] : arm_components) staged.push_back(arm);
    if (auto base = std::dynamic_pointer_cast<trossen::hw::teleop::TeleopCapable>(
          base_component)) {
      staged.push_back(base);
    }
    std::vector<std::future<void>> moves;
    for (auto& component : staged) {
      moves.push_back(std::async(std::launch::async, [component]() { component->stage(); }));
    }
    for (auto& move : moves) move.get();
  } catch (const std::exception& e) {
    std::cerr << "Error: staging failed: " << e.what() << "\n";
    print_status("exited");
    trossen::utils::exit_after_timeout(kTeardownTimeout, 1);
    trossen::hw::ActiveHardwareRegistry::clear();
    return 1;
  }

  // ──────────────────────────────────────────────────────────
  // Skip-reset signal
  // ──────────────────────────────────────────────────────────

  // An operator screen sends SIGUSR1 to end a reset early. Outside a reset it has
  // no effect: wait_for_reset() clears the flag when the next reset begins.
  // The guard stops and joins the listener on every way out of main, an
  // exception included, before `mgr` is destroyed.
  struct SkipListener {
    std::atomic<bool> running{true};
    std::thread thread;
    ~SkipListener() {
      running.store(false);
      if (thread.joinable()) thread.join();
    }
  } skip_listener;
  skip_listener.thread = std::thread([&]() {
    while (skip_listener.running.load()) {
      if (g_skip_reset_requested.exchange(false)) {
        std::cout << "[session] skip reset requested by SIGUSR1\n";
        mgr.signal_reset_complete();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });

  // ──────────────────────────────────────────────────────────
  // Haptics: the values each leader runs with, and live tuning
  // ──────────────────────────────────────────────────────────

  LeaderMap haptic_leaders;
  for (const auto& [id, arm_cfg] : cfg.hardware.arms) {
    if (!arm_cfg.haptics && !arm_cfg.gripper_feedback) continue;
    haptic_leaders[id] = arm_components.at(id);
    nlohmann::json blocks = nlohmann::json::object();
    if (arm_cfg.haptics) blocks["haptics"] = *arm_cfg.haptics;
    if (arm_cfg.gripper_feedback) blocks["gripper_feedback"] = *arm_cfg.gripper_feedback;
    std::cout << "[haptics] config " + id + " " + blocks.dump() + "\n";
  }
  // Declared after `mgr`, so on an exception it is destroyed, and its thread joined, first.
  std::unique_ptr<HapticsTuner> tuner;
  if (cli.has_flag("haptics-live")) {
    try {
      tuner = std::make_unique<HapticsTuner>(
        haptic_leaders, cli.get_string("haptics-live"),
        parse_marks(cli.get_string("haptics-marks", "")));
    } catch (const std::exception& e) {
      std::cerr << "Error: haptics tuning: " << e.what() << "\n";
      print_status("stopping");
      mgr.shutdown();
      trossen::hw::ActiveHardwareRegistry::clear();
      print_status("exited");
      trossen::utils::exit_after_timeout(kTeardownTimeout, 1);
      return 1;
    }
    tuner->start();
    std::cout << "[haptics] live tuning on: " + cli.get_string("haptics-live") + "\n";
  }

  // ──────────────────────────────────────────────────────────
  // Episode loop
  // ──────────────────────────────────────────────────────────

  const auto max_episodes = cfg.session.max_episodes;
  print_status(
    "session episodes=" + (max_episodes ? std::to_string(*max_episodes) : std::string("0")) +
    " episode_s=" + std::to_string(static_cast<int>(
      cfg.session.max_duration ? cfg.session.max_duration->count() : 0.0)) +
    " reset_s=" + std::to_string(static_cast<int>(
      cfg.session.reset_duration ? cfg.session.reset_duration->count() : 0.0)));

  while (true) {
    if (trossen::utils::g_stop_requested) {
      std::cout << "\n\nStopping at user request (Ctrl+C).\n";
      break;
    }

    mgr.print_episode_header();

    if (!mgr.start_episode()) {
      break;
    }

    print_status("recording episode=" + std::to_string(mgr.stats().current_episode_index));
    std::cout << "Recording...\n";

    auto action = mgr.monitor_episode();

    // shutdown() below ends an episode that a stop left in flight: it saves it, or fails it
    // if a camera stopped.
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      // Re-record mid-episode: the episode is dropped, then a reset gives the
      // operator time to set the scene up again. A second re-record press in that
      // reset has nothing left to drop, so it only ends the reset.
      mgr.discard_current_episode();
      print_status("reset rerecord=1");
      action = mgr.wait_for_reset();
      if (action == trossen::runtime::UserAction::kStop) break;
      continue;
    }

    if (mgr.is_episode_active()) {
      mgr.stop_episode();
    }

    if (trossen::utils::g_stop_requested) {
      std::cout << "\nStopping at user request (Ctrl+C).\n";
      break;
    }

    // The session ends after its last episode, with no reset to wait out.
    if (max_episodes && mgr.stats().total_episodes_completed >= *max_episodes) break;

    print_status("reset rerecord=0");
    action = mgr.wait_for_reset();
    if (action == trossen::runtime::UserAction::kStop) break;
    if (action == trossen::runtime::UserAction::kReRecord) {
      mgr.discard_last_episode();
      continue;
    }
  }
  // The tuner reads the Glide buttons through the leaders' drivers, which shutdown() releases.
  if (tuner) tuner->stop();
  print_status("stopping");

  // shutdown() calls stop_episode() (no-op if already stopped) then on_pre_shutdown
  mgr.shutdown();

  const auto final_stats = mgr.stats();
  std::vector<std::string> extra_info = {
    "Data streams:         " + std::to_string(cfg.hardware.arms.size()) + " arms + " +
      std::to_string(cfg.hardware.cameras.size()) + " cameras + " +
      std::to_string(cfg.hardware.controls.size()) + " controls" +
      (base_component ? " + 1 base" : "")
  };
  if (final_stats.total_episodes_failed > 0) {
    extra_info.push_back(
      "Episodes failed:      " + std::to_string(final_stats.total_episodes_failed) +
      " (kept as .mcap.failed, not part of the dataset)");
  }
  trossen::utils::print_final_summary(
    final_stats.total_episodes_completed, root, extra_info);

  // HardwareRegistry::create() registered every component in the ActiveHardwareRegistry,
  // whose backing map is a function-local static. Returning without this leaves that map
  // holding the last shared_ptr to each component, so the destructors run during static
  // destruction — after libcudart has unloaded. A ZED camera closing there fails every
  // CUDA call with cudaErrorCudartUnloading and may leave the Argus provider claimed,
  // which then breaks the *next* run's stream start. Release them while CUDA is alive.
  trossen::hw::ActiveHardwareRegistry::clear();

  print_status("exited");
  trossen::utils::exit_after_timeout(kTeardownTimeout, 0);
  return 0;
}

int main(int argc, char** argv) {
  const int status = run_session(argc, argv);
  // run_session() has destroyed the SessionManager and released the hardware. A producer
  // stop() or camera close() that did not return in time is still running on its own
  // thread inside its driver (the ZED SDK, for a camera). Static teardown of that driver and
  // of the CUDA runtime would run underneath it, so the process ends without static teardown.
  const std::size_t running = trossen::utils::abandoned_calls_running();
  if (running > 0) {
    std::cerr << "[exit] " + std::to_string(running) + " driver call(s) that did not return "
                 "in time are still running; ending the process without static teardown\n";
    trossen::utils::exit_without_teardown(status);
  }
  return status;
}
