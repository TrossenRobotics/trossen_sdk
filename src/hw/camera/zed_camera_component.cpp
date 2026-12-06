/**
 * @file zed_camera_component.cpp
 * @brief Implementation of ZedCameraComponent
 *
 * Opens a StereoLabs ZED camera via sl::Camera::open() and exposes the
 * handle to ZedPushProducer.  Serial-number identification uses the unsigned
 * int overload of InputType::setFromSerialNumber() (standard for ZED cameras).
 */

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <iterator>

#include "trossen_sdk/hw/camera/zed_camera_component.hpp"
#include "trossen_sdk/hw/hardware_registry.hpp"
#include "trossen_sdk/utils/timed_call.hpp"

namespace trossen::hw::camera {

namespace {

/// @brief Longest the destructor waits for sl::Camera::close()
constexpr std::chrono::seconds kCloseTimeout{3};

/// @brief One eye's intrinsics: focal lengths and principal point in pixels, the
///        distortion coefficients, fields of view in degrees, and the image size
nlohmann::ordered_json intrinsics_json(const sl::CameraParameters& eye) {
  return {
    {"fx", eye.fx}, {"fy", eye.fy}, {"cx", eye.cx}, {"cy", eye.cy},
    {"distortion", std::vector<double>(std::begin(eye.disto), std::end(eye.disto))},
    {"h_fov_deg", eye.h_fov}, {"v_fov_deg", eye.v_fov}, {"d_fov_deg", eye.d_fov},
    {"focal_length_mm", eye.focal_length_metric},
    {"width", eye.image_size.width}, {"height", eye.image_size.height}};
}

/// @brief A rigid transform: translation in mm, rotation as a quaternion (x, y, z, w)
nlohmann::ordered_json transform_json(const sl::Transform& transform) {
  const sl::Translation t = transform.getTranslation();
  const sl::Orientation q = transform.getOrientation();
  return {
    {"translation_mm", {t.x, t.y, t.z}},
    {"rotation_xyzw", {q.x, q.y, q.z, q.w}}};
}

/// @brief A calibration set: both eyes, the right-from-left transform and the baseline
nlohmann::ordered_json stereo_json(const sl::CalibrationParameters& calibration) {
  sl::CalibrationParameters copy = calibration;
  return {
    {"left", intrinsics_json(calibration.left_cam)},
    {"right", intrinsics_json(calibration.right_cam)},
    {"stereo_transform", transform_json(calibration.stereo_transform)},
    {"baseline_mm", copy.getCameraBaseline()}};
}

/// @brief Everything the camera reports about its calibration
nlohmann::ordered_json calibration_json(const sl::CameraInformation& info) {
  return {
    {"source", "zed_factory"},
    {"model", std::string(sl::toString(info.camera_model).c_str())},
    {"camera_firmware_version", info.camera_configuration.firmware_version},
    {"sensors_firmware_version", info.sensors_configuration.firmware_version},
    {"rectified", stereo_json(info.camera_configuration.calibration_parameters)},
    {"raw", stereo_json(info.camera_configuration.calibration_parameters_raw)},
    {"camera_imu_transform", transform_json(info.sensors_configuration.camera_imu_transform)}};
}

}  // namespace

// ─────────────────────────────────────────────────────────────
// Helpers: string → enum with deprecation warnings
// ─────────────────────────────────────────────────────────────

sl::DEPTH_MODE ZedCameraComponent::parse_depth_mode(const std::string& mode_str) {
  // SDK 5.x marks PERFORMANCE, QUALITY, and ULTRA as deprecated.
  // Emit a clear warning so users migrate to the NEURAL family.
  if (mode_str == "PERFORMANCE") {
    std::cerr << "[ZedCameraComponent] WARNING: DEPTH_MODE::PERFORMANCE is "
                 "deprecated in ZED SDK 5.x. Prefer NEURAL_LIGHT.\n";
    return sl::DEPTH_MODE::PERFORMANCE;
  }
  if (mode_str == "QUALITY") {
    std::cerr << "[ZedCameraComponent] WARNING: DEPTH_MODE::QUALITY is "
                 "deprecated in ZED SDK 5.x. Prefer NEURAL.\n";
    return sl::DEPTH_MODE::QUALITY;
  }
  if (mode_str == "ULTRA") {
    std::cerr << "[ZedCameraComponent] WARNING: DEPTH_MODE::ULTRA is "
                 "deprecated in ZED SDK 5.x. Prefer NEURAL_PLUS.\n";
    return sl::DEPTH_MODE::ULTRA;
  }
  if (mode_str == "NEURAL_LIGHT") return sl::DEPTH_MODE::NEURAL_LIGHT;
  if (mode_str == "NEURAL")       return sl::DEPTH_MODE::NEURAL;
  if (mode_str == "NEURAL_PLUS")  return sl::DEPTH_MODE::NEURAL_PLUS;
  if (mode_str == "NONE")         return sl::DEPTH_MODE::NONE;

  std::cerr << "[ZedCameraComponent] Unknown depth_mode '" << mode_str
            << "', falling back to NEURAL.\n";
  return sl::DEPTH_MODE::NEURAL;
}

sl::RESOLUTION ZedCameraComponent::parse_resolution(const std::string& res_str) {
  if (res_str == "HD2K")   return sl::RESOLUTION::HD2K;
  if (res_str == "HD1080") return sl::RESOLUTION::HD1080;
  if (res_str == "HD1200") return sl::RESOLUTION::HD1200;
  if (res_str == "HD720")  return sl::RESOLUTION::HD720;
  if (res_str == "SVGA")   return sl::RESOLUTION::SVGA;
  if (res_str == "VGA")    return sl::RESOLUTION::VGA;
  if (res_str == "AUTO")   return sl::RESOLUTION::AUTO;

  std::cerr << "[ZedCameraComponent] Unknown resolution '" << res_str
            << "', falling back to AUTO.\n";
  return sl::RESOLUTION::AUTO;
}

// ─────────────────────────────────────────────────────────────
// Lifecycle
// ─────────────────────────────────────────────────────────────

ZedCameraComponent::~ZedCameraComponent() {
  if (!camera_) return;
  // close() can block indefinitely on a camera that has failed (its Argus session lost, or
  // the SDK rebooting it). It runs on its own thread holding a reference to the camera, and
  // after kCloseTimeout the component is destroyed without it; the thread then ends when
  // close() returns or when the process exits.
  const std::string id = get_identifier();
  const std::string serial = serial_number_;
  const bool closed = utils::call_with_timeout([camera = camera_, id, serial]() {
    if (!camera->isOpened()) return;
    camera->close();
    std::cout << "[ZedCameraComponent] Closed camera " + id + " (S/N " + serial + ")\n"
              << std::flush;
  }, kCloseTimeout);
  if (!closed) {
    std::cerr << "[ZedCameraComponent] Camera " + id + " (S/N " + serial +
                 "): close() did not return within " + std::to_string(kCloseTimeout.count()) +
                 " s; leaving it on its own thread\n"
              << std::flush;
  }
}

void ZedCameraComponent::configure(const nlohmann::json& config) {
  // Serial number (required) — accept both string and numeric JSON values
  if (!config.contains("serial_number")) {
    throw std::runtime_error(
      "ZedCameraComponent: 'serial_number' is required in config");
  }
  if (config["serial_number"].is_number()) {
    serial_number_ = std::to_string(config["serial_number"].get<uint64_t>());
  } else {
    serial_number_ = config["serial_number"].get<std::string>();
  }

  // Optional resolution / fps / depth settings
  std::string resolution_str = config.value("resolution", "HD720");
  int requested_fps = config.value("fps", 0);
  use_depth_ = config.value("use_depth", false);
  capture_right_ = config.value("capture_right", false);
  depth_mode_str_ = config.value("depth_mode", std::string("NONE"));

  // Build InitParameters
  sl::InitParameters init;
  init.camera_resolution = parse_resolution(resolution_str);
  init.camera_fps = requested_fps;
  init.depth_mode = use_depth_
    ? parse_depth_mode(depth_mode_str_)
    : sl::DEPTH_MODE::NONE;
  init.coordinate_units = sl::UNIT::MILLIMETER;

  // The ZED SDK image validity check is enabled by default in C++. It rejects
  // frames with blur, partial occlusion, or mismatched left/right views as
  // CORRUPTED_FRAME, which drops good frames whenever the arms move close to
  // a camera, and its per-frame cost lowers the delivered frame rate.
  // 0 disables it; 1 to 3 select increasingly thorough checks.
  init.enable_image_validity_check = config.value("image_validity_check", 0);

  // Identify camera by serial number
  unsigned int sn_uint = 0;
  try {
    sn_uint = static_cast<unsigned int>(std::stoul(serial_number_));
  } catch (...) {
    throw std::runtime_error(
      "ZedCameraComponent: serial_number must be a numeric string, got: " +
      serial_number_);
  }
  init.input.setFromSerialNumber(sn_uint);

  // Open camera
  camera_ = std::make_shared<sl::Camera>();
  sl::ERROR_CODE err = camera_->open(init);
  if (err != sl::ERROR_CODE::SUCCESS) {
    throw std::runtime_error(
      "ZedCameraComponent: Failed to open ZED camera S/N " + serial_number_ +
      ": " + std::string(sl::toString(err).c_str()));
  }

  // Read back negotiated resolution
  auto cam_info = camera_->getCameraInformation();
  width_ = static_cast<int>(cam_info.camera_configuration.resolution.width);
  height_ = static_cast<int>(cam_info.camera_configuration.resolution.height);
  fps_ = static_cast<int>(cam_info.camera_configuration.fps);
  calibration_ = calibration_json(cam_info);

  std::cout << "[ZedCameraComponent] " << get_identifier() << " opened: "
            << width_ << "x" << height_ << " @ " << fps_ << " FPS"
            << " (depth=" << (use_depth_ ? depth_mode_str_ : "off")
            << ", right=" << (capture_right_ ? "on" : "off") << ")\n";
}

nlohmann::json ZedCameraComponent::get_info() const {
  nlohmann::json info = {
    {"type", "zed_camera"},
    {"serial_number", serial_number_},
    {"width", width_},
    {"height", height_},
    {"fps", fps_},
    {"use_depth", use_depth_},
    {"capture_right", capture_right_},
    {"depth_mode", depth_mode_str_},
    {"is_opened", is_opened()}
  };
  return info;
}

bool ZedCameraComponent::is_opened() const {
  return camera_ && camera_->isOpened();
}

REGISTER_HARDWARE(ZedCameraComponent, "zed_camera")

}  // namespace trossen::hw::camera
