/**
 * @file zed_push_producer.cpp
 * @brief Implementation of ZedPushProducer
 *
 * Grab loop design:
 *   1. sl::Camera::grab() blocks until a new frame pair is ready (or timeout).
 *   2. Color is retrieved via VIEW::LEFT_BGR (SDK 5.x, U8_C3) — this gives a
 *      3-channel BGR image directly, avoiding a BGRA→BGR strip on the CPU.
 *   3. When depth is enabled, MEASURE::DEPTH (F32_C1, metres) is retrieved,
 *      sanitized (NaN/Inf → 0 via cv::patchNaNs + clamping), then quantized
 *      to CV_16UC1 (millimetres) for backend consumption.
 *
 * Thread safety: the sl::Camera handle is used exclusively by this thread
 * once start() is called.  ZedCameraComponent must not call grab() concurrently.
 */

#include <sched.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <vector>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include "opencv2/core.hpp"
#include "opencv2/imgproc.hpp"

#include "trossen_sdk/data/timestamp.hpp"
#include "trossen_sdk/hw/camera/zed_camera_component.hpp"
#include "trossen_sdk/hw/camera/zed_push_producer.hpp"
#include "trossen_sdk/runtime/push_producer_registry.hpp"

// TIME_REFERENCE::IMAGE_CENTER_OF_EXPOSURE first shipped in ZED SDK 5.5.
#if defined(ZED_SDK_MAJOR_VERSION) && \
  (ZED_SDK_MAJOR_VERSION * 100 + ZED_SDK_MINOR_VERSION >= 505)
#define TROSSEN_ZED_HAS_CENTER_OF_EXPOSURE 1
#else
#define TROSSEN_ZED_HAS_CENTER_OF_EXPOSURE 0
#endif

namespace trossen::hw::camera {

// BENCH MEASUREMENT ONLY (not for production): per-frame trace of the grab thread, written
// at stop() to $TROSSEN_ZED_TRACE_DIR/<stream>.trace.csv when that variable is set.
namespace {
struct TraceRow {
  uint64_t grab_start, grab_end, retrieve_end, emit_end, image_ns;
  uint32_t frames_dropped;
  int cpu;
};
uint64_t trace_now() { return data::now_mono().to_ns(); }
}  // namespace

/// Maximum valid depth value (millimetres) when quantizing F32 → U16.
/// Matches std::numeric_limits<uint16_t>::max() (65 535 mm ≈ 65.5 m), which
/// exceeds every ZED model's maximum range (~20 m for ZED 2).  Values above
/// this are clamped so the subsequent convertTo(CV_16UC1) cannot overflow.
static constexpr float kDepthU16MaxMm =
  static_cast<float>(std::numeric_limits<uint16_t>::max());

// ─────────────────────────────────────────────────────────────
// Metadata helpers
// ─────────────────────────────────────────────────────────────

nlohmann::ordered_json ZedPushProducer::ZedPushProducerMetadata::get_info() const {
  nlohmann::ordered_json features;

  // Color stream feature
  nlohmann::ordered_json color_feature;
  color_feature["id"] = id;
  color_feature["dtype"] = "video";
  color_feature["shape"] = {height, width, channels};
  color_feature["names"] = {"height", "width", "channels"};
  // TODO(shantanuparab-tr): codec and pix_fmt for color are placeholders;
  // update after validating with LeRobot v2 depth support and alpha user feedback
  color_feature["info"] = {
    {"video.fps", fps},
    {"video.height", height},
    {"video.width", width},
    {"video.channels", channels},
    {"video.codec", codec},
    {"video.pix_fmt", pix_fmt},
    {"video.is_depth_map", false},
    {"has_audio", has_audio}};
  features["observation.images." + id] = color_feature;

  // Right eye (when captured): same shape and codec as the left
  if (has_right) {
    nlohmann::ordered_json right_feature = color_feature;
    const std::string right_id = ZedPushProducer::right_stream_id(id);
    right_feature["id"] = right_id;
    features["observation.images." + right_id] = right_feature;
  }

  // Depth stream feature (when present)
  if (has_depth) {
    nlohmann::ordered_json depth_feature;
    std::string depth_id = id + "_depth";
    depth_feature["id"] = depth_id;
    depth_feature["dtype"] = "video";
    depth_feature["shape"] = {height, width, 1};
    depth_feature["names"] = {"height", "width", "channels"};
    // TODO(shantanuparab-tr): depth codec ("ffv1") and pix_fmt ("gray16le") are
    // provisional; update after validating with LeRobot v2 depth support and alpha
    // user feedback. ffv1 chosen as lossless codec for metric depth data;
    // gray16le matches 16-bit unsigned depth (little-endian).
    depth_feature["info"] = {
      {"video.fps", fps},
      {"video.height", height},
      {"video.width", width},
      {"video.channels", 1},
      {"video.codec", "ffv1"},
      {"video.pix_fmt", "gray16le"},
      {"video.is_depth_map", true},
      {"has_audio", false}};
    features["observation.images." + depth_id] = depth_feature;
  }

  return features;
}

nlohmann::ordered_json ZedPushProducer::ZedPushProducerMetadata::get_stream_info() const {
  nlohmann::ordered_json info;
  info["cameras"][id] = {
    {"width", width},
    {"height", height},
    {"fps", fps},
    {"channels", channels},
    {"codec", codec},
    {"pix_fmt", pix_fmt},
    {"is_depth_map", false},
    {"has_audio", has_audio}};
  if (!calibration.empty()) info["cameras"][id]["calibration"] = calibration;

  if (has_right) {
    info["cameras"][ZedPushProducer::right_stream_id(id)] = info["cameras"][id];
  }

  if (has_depth) {
    std::string depth_id = id + "_depth";
    // TODO(shantanuparab-tr): depth codec/pix_fmt — see TODO in get_info()
    info["cameras"][depth_id] = {
      {"width", width},
      {"height", height},
      {"fps", fps},
      {"channels", 1},
      {"codec", "ffv1"},
      {"pix_fmt", "gray16le"},
      {"is_depth_map", true},
      {"has_audio", false}};
  }

  return info;
}

// ─────────────────────────────────────────────────────────────
// Constructor / Destructor
// ─────────────────────────────────────────────────────────────

ZedPushProducer::ZedPushProducer(
  std::shared_ptr<::trossen::hw::HardwareComponent> hardware,
  const nlohmann::json& config)
{
  auto cam = std::dynamic_pointer_cast<ZedCameraComponent>(hardware);
  if (!cam) {
    throw std::runtime_error(
      "ZedPushProducer requires ZedCameraComponent, got: " +
      hardware->get_type());
  }

  camera_ = cam->get_hardware();
  if (!camera_) {
    throw std::runtime_error(
      "ZedPushProducer: ZedCameraComponent has null camera handle");
  }

  use_depth_ = cam->get_use_depth();

  // Parse producer config
  cfg_.stream_id = config.value("stream_id", cam->get_identifier());
  cfg_.color_encoding = config.value("encoding", "bgr8");
  if (cfg_.color_encoding != "bgr8" && cfg_.color_encoding != "rgb8") {
    throw std::runtime_error(
      "[ZedPushProducer] Unsupported color encoding: " + cfg_.color_encoding +
      ". Valid: bgr8, rgb8");
  }
  // The device clock is the middle of each frame's exposure, which the SDK reports from
  // 5.5 onward on GMSL models (ZED X family). TIME_REFERENCE::IMAGE is not used: it is
  // stamped after the Jetson ISP, about one frame after readout starts.
  cfg_.use_device_time = config.value("use_device_time", true);
#if !TROSSEN_ZED_HAS_CENTER_OF_EXPOSURE
  if (cfg_.use_device_time) {
    std::cerr << "[ZedPushProducer] use_device_time needs ZED SDK 5.5 or newer for the "
              << "center-of-exposure timestamp; frames carry host clocks only\n";
  }
#endif
  cfg_.timeout_ms = config.value("timeout_ms", 3000);
  if (cfg_.timeout_ms <= 0) {
    cfg_.timeout_ms = 3000;
  }
  cfg_.fps = config.value("fps", 30);
  cfg_.remove_saturated_areas = config.value("remove_saturated_areas", false);
  cfg_.capture_right = cam->get_capture_right();

  // Populate metadata
  metadata_.type = "zed_camera";
  metadata_.id = cfg_.stream_id;
  metadata_.name = cfg_.stream_id;
  metadata_.description =
    "Unified push producer for ZED camera (color + optional depth)";
  metadata_.width = cam->get_width();
  metadata_.height = cam->get_height();
  metadata_.fps = cam->get_fps();
  // TODO(shantanuparab-tr): codec and pix_fmt are placeholders; update after
  // validating with LeRobot v2 depth support and alpha user feedback
  metadata_.codec = "av1";
  metadata_.pix_fmt = "yuv420p";
  metadata_.channels = 3;
  metadata_.has_audio = false;
  metadata_.has_depth = use_depth_;
  metadata_.has_right = cfg_.capture_right;
  metadata_.calibration = cam->get_calibration();

  std::cout << "[ZedPushProducer] Constructed for stream '"
            << cfg_.stream_id << "' (depth=" << (use_depth_ ? "on" : "off")
            << ", right=" << (cfg_.capture_right ? "on" : "off")
            << ", remove_saturated=" << (cfg_.remove_saturated_areas ? "on" : "off")
            << ")" << std::endl;
}

ZedPushProducer::~ZedPushProducer() {
  stop();
}

// ─────────────────────────────────────────────────────────────
// Start / Stop
// ─────────────────────────────────────────────────────────────

bool ZedPushProducer::start(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit)
{
  if (running_.load()) {
    std::cerr << "[ZedPushProducer] Already running." << std::endl;
    return false;
  }

  running_.store(true);
  push_thread_ = std::thread([this, emit]() { push_loop(emit); });

  std::cout << "[ZedPushProducer] Started push thread for stream '"
            << cfg_.stream_id << "' (depth=" << (use_depth_ ? "on" : "off") << ")"
            << std::endl;
  return true;
}

void ZedPushProducer::stop() {
  if (!running_.load()) {
    return;
  }

  running_.store(false);

  if (push_thread_.joinable()) {
    push_thread_.join();
  }

  // One write for the whole line: the SessionManager stops producers concurrently, and
  // separate writes from several producers interleave mid-line.
  std::ostringstream line;
  line << "[ZedPushProducer] Stopped push thread for stream '" << cfg_.stream_id
       << "'. produced=" << stats_.produced << " dropped=" << stats_.dropped;
  if (cfg_.capture_right) line << " unpaired=" << unpaired_;
  line << " zed_frames_dropped=" << camera_->getFrameDroppedCount();
  line << '\n';
  std::cout << line.str() << std::flush;
}

// ─────────────────────────────────────────────────────────────
// Grab loop
// ─────────────────────────────────────────────────────────────

void ZedPushProducer::stamp_center_of_exposure(data::Timestamp& ts) {
#if TROSSEN_ZED_HAS_CENTER_OF_EXPOSURE
  // Zero on inputs that carry no per-frame exposure (USB and HDR models).
  const uint64_t exposure_ns =
    camera_->getTimestamp(sl::TIME_REFERENCE::IMAGE_CENTER_OF_EXPOSURE).getNanoseconds();
  if (exposure_ns != 0) {
    ts.device = data::Timespec::from_ns(exposure_ns);
    // The SDK does not document this timestamp's clock. A value within a second of the
    // host realtime clock is taken as mapped onto it; anything else is the camera's own
    // counter, which still aligns once an offset against the host is fitted.
    constexpr uint64_t kHostMappedWindowNs = data::S_TO_NS;
    const uint64_t real_ns = ts.realtime.to_ns();
    const uint64_t distance =
      real_ns > exposure_ns ? real_ns - exposure_ns : exposure_ns - real_ns;
    ts.device_clock =
      distance <= kHostMappedWindowNs ? data::DeviceClock::HostMapped : data::DeviceClock::Uptime;
  }
  if (!device_clock_logged_ || ts.device_clock != last_device_clock_) {
    std::cout << "[zed:" << cfg_.stream_id << "] device timestamp: "
              << (ts.has_device() ? "center of exposure" : "none (no per-frame exposure)")
              << " (" << data::to_string(ts.device_clock) << ")" << std::endl;
    last_device_clock_ = ts.device_clock;
    device_clock_logged_ = true;
  }
#else
  (void)ts;
#endif
}

void ZedPushProducer::push_loop(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit)
{
  // Build RuntimeParameters once; reused every grab() call
  sl::RuntimeParameters rt;
  rt.remove_saturated_areas = cfg_.remove_saturated_areas;

  const char* trace_dir = std::getenv("TROSSEN_ZED_TRACE_DIR");
  std::vector<TraceRow> trace;
  if (trace_dir != nullptr) trace.reserve(80000);
  TraceRow row{};

  // BENCH MEASUREMENT ONLY: TROSSEN_ZED_WOBBLE=N alternates the sensor gain and exposure
  // between two close values every N frames, so the capture stack writes new sensor settings
  // over I2C the way auto exposure does when the scene changes.
  const char* wobble_env = std::getenv("TROSSEN_ZED_WOBBLE");
  const int wobble_n = wobble_env != nullptr ? std::atoi(wobble_env) : 0;
  // TROSSEN_ZED_WOBBLE_RANGE="GAIN_LO GAIN_HI EXP_LO EXP_HI" sets the two values of each.
  int wobble_v[4] = {40, 42, 60, 62};
  if (const char* r = std::getenv("TROSSEN_ZED_WOBBLE_RANGE")) {
    std::sscanf(r, "%d %d %d %d", &wobble_v[0], &wobble_v[1], &wobble_v[2], &wobble_v[3]);
  }
  uint64_t wobble_frame = 0;
  // TROSSEN_ZED_AECOMP=N keeps auto exposure on and switches its target (exposure
  // compensation 0 or 100) every N frames, so auto exposure keeps re-converging as it does
  // when the scene changes.
  const char* aecomp_env = std::getenv("TROSSEN_ZED_AECOMP");
  const int aecomp_n = aecomp_env != nullptr ? std::atoi(aecomp_env) : 0;
  uint64_t aecomp_frame = 0;

  while (running_.load(std::memory_order_relaxed)) {
    // grab() blocks until a new frame is ready
    row.grab_start = trace_now();
    sl::ERROR_CODE grab_err = camera_->grab(rt);
    row.grab_end = trace_now();
    if (grab_err != sl::ERROR_CODE::SUCCESS) {
      // sl::toString returns an sl::String; wrapping in std::string avoids
      // dangling pointer when the temporary sl::String is destroyed
      std::cerr << "[ZedPushProducer] grab() failed: "
                << std::string(sl::toString(grab_err).c_str()) << std::endl;
      ++stats_.dropped;
      continue;
    }

    // ── Color retrieval ──
    cv::Mat color_out = retrieve_color(sl::VIEW::LEFT_BGR, sl_color_);
    if (color_out.empty()) {
      ++stats_.dropped;
      continue;
    }
    const int w = color_out.cols;
    const int h = color_out.rows;

    // Right eye, from the same grab: same exposure, same timestamp. If it cannot be
    // retrieved the whole grab is dropped, so left and right stay paired one to one.
    cv::Mat right_out;
    if (cfg_.capture_right) {
      right_out = retrieve_color(sl::VIEW::RIGHT_BGR, sl_right_);
      if (right_out.empty()) {
        ++unpaired_;
        ++stats_.dropped;
        continue;
      }
    }

    row.retrieve_end = trace_now();
    auto rec = std::make_shared<data::ImageRecord>();
    rec->image = std::move(color_out);
    rec->width = static_cast<uint32_t>(w);
    rec->height = static_cast<uint32_t>(h);
    rec->channels = 3;
    rec->encoding = cfg_.color_encoding;

    // ── Optional depth retrieval ──
    if (use_depth_) {
      sl::ERROR_CODE depth_err = camera_->retrieveMeasure(
        sl_depth_, sl::MEASURE::DEPTH, sl::MEM::CPU);
      if (depth_err == sl::ERROR_CODE::SUCCESS) {
        const int dw = static_cast<int>(sl_depth_.getWidth());
        const int dh = static_cast<int>(sl_depth_.getHeight());

        // sl::MEASURE::DEPTH is F32_C1 in the coordinate unit set at init
        // (we use MILLIMETER).  Wrap without copy.
        cv::Mat depth_f32(dh, dw, CV_32FC1,
                          sl_depth_.getPtr<float>(sl::MEM::CPU),
                          sl_depth_.getStepBytes(sl::MEM::CPU));

        // Sanitize invalid pixels.  The ZED SDK marks invalid depth using:
        //   sl::OCCLUSION_VALUE / sl::INVALID_VALUE  →  NaN
        //   sl::TOO_FAR                               →  +Inf
        //   sl::TOO_CLOSE                             →  -Inf
        cv::Mat depth_clean = depth_f32.clone();
        cv::patchNaNs(depth_clean, 0.0);
        cv::max(depth_clean, 0.0f, depth_clean);
        cv::min(depth_clean, kDepthU16MaxMm, depth_clean);

        cv::Mat depth_u16;
        depth_clean.convertTo(depth_u16, CV_16UC1);

        rec->depth_image = std::move(depth_u16);
        // depth_scale = 0.001: each raw unit is 1 mm, multiply by 0.001 to
        // get metres.
        rec->depth_scale = 0.001f;
      }
      // If depth retrieval fails for this frame, emit color-only record
    }

    // ── Timestamp ──
    // The host clocks record delivery; the device clock, when available, is the middle
    // of the exposure and is kept beside them, never over them.
    uint64_t mono_now = data::now_mono().to_ns();
    data::Timestamp ts;
    ts.monotonic = data::Timespec::from_ns(mono_now);
    ts.realtime = data::now_real();
#if TROSSEN_ZED_HAS_CENTER_OF_EXPOSURE
    if (cfg_.use_device_time) {
      stamp_center_of_exposure(ts);
    }
#else
    // BENCH MEASUREMENT ONLY: SDKs before 5.5 have no center-of-exposure time, so the
    // frame-extraction time stands in for it to measure exposure-slot gaps.
    if (cfg_.use_device_time) {
      const uint64_t image_ns = camera_->getTimestamp(sl::TIME_REFERENCE::IMAGE).getNanoseconds();
      if (image_ns != 0) {
        ts.device = data::Timespec::from_ns(image_ns);
        ts.device_clock = data::DeviceClock::HostMapped;
      }
    }
#endif

    // Inter-frame timing
    if (last_capture_mono_ != 0) {
      uint64_t dt = mono_now - last_capture_mono_;
      if_accum_ns_ += dt;
      if (dt > if_max_ns_) if_max_ns_ = dt;
      ++if_samples_;
    }
    last_capture_mono_ = mono_now;

    rec->ts = ts;
    rec->seq = seq_++;
    rec->id = cfg_.stream_id;

    std::shared_ptr<data::ImageRecord> right_rec;
    if (cfg_.capture_right) {
      right_rec = std::make_shared<data::ImageRecord>();
      right_rec->image = std::move(right_out);
      right_rec->width = static_cast<uint32_t>(right_rec->image.cols);
      right_rec->height = static_cast<uint32_t>(right_rec->image.rows);
      right_rec->channels = 3;
      right_rec->encoding = cfg_.color_encoding;
      right_rec->ts = ts;
      right_rec->seq = rec->seq;
      right_rec->id = right_stream_id(cfg_.stream_id);
    }

    try {
      emit(rec);
      if (right_rec) emit(right_rec);
      ++stats_.produced;
    } catch (const std::exception& e) {
      ++stats_.dropped;
      std::cerr << "[ZedPushProducer] emit failed: " << e.what() << std::endl;
    } catch (...) {
      ++stats_.dropped;
      std::cerr << "[ZedPushProducer] emit failed with unknown exception"
                << std::endl;
    }

    if (trace_dir != nullptr) {
      row.emit_end = trace_now();
      row.image_ns = camera_->getTimestamp(sl::TIME_REFERENCE::IMAGE).getNanoseconds();
      row.frames_dropped = camera_->getFrameDroppedCount();
      row.cpu = sched_getcpu();
      if (trace.size() < trace.capacity()) trace.push_back(row);
    }

    if (aecomp_n > 0 && aecomp_frame++ % static_cast<uint64_t>(aecomp_n) == 0) {
      const bool high = (aecomp_frame / static_cast<uint64_t>(aecomp_n)) % 2 == 1;
      camera_->setCameraSettings(sl::VIDEO_SETTINGS::EXPOSURE_COMPENSATION, high ? 100 : 0);
    }

    if (wobble_n > 0 && wobble_frame++ % static_cast<uint64_t>(wobble_n) == 0) {
      const bool high = (wobble_frame / static_cast<uint64_t>(wobble_n)) % 2 == 1;
      camera_->setCameraSettings(sl::VIDEO_SETTINGS::GAIN, high ? wobble_v[1] : wobble_v[0]);
      camera_->setCameraSettings(sl::VIDEO_SETTINGS::EXPOSURE, high ? wobble_v[3] : wobble_v[2]);
    }

    // Periodic FPS health report
    if (cfg_.fps > 0 && stats_.produced >= next_health_report_frame_) {
      double avg_if_ms = 0.0;
      double max_if_ms = 0.0;
      if (if_samples_ > 0) {
        avg_if_ms = (if_accum_ns_ / 1e6) / static_cast<double>(if_samples_);
        max_if_ms = if_max_ns_ / 1e6;
      }
      double produced_fps = 0.0;
      if (if_samples_ > 0 && if_accum_ns_ > 0) {
        produced_fps =
          1e9 / (static_cast<double>(if_accum_ns_) / static_cast<double>(if_samples_));
      }
      if (produced_fps > 0 && (produced_fps + 0.5) < cfg_.fps) {
        std::cerr << "[ZedPushProducer] FPS health: produced=" << produced_fps
                  << " requested=" << cfg_.fps
                  << " avg_if_ms=" << avg_if_ms << " max_if_ms=" << max_if_ms
                  << std::endl;
      } else {
        std::cout << "[ZedPushProducer] FPS health: produced=" << produced_fps
                  << " requested=" << cfg_.fps
                  << " avg_if_ms=" << avg_if_ms << " max_if_ms=" << max_if_ms
                  << std::endl;
      }
      uint64_t interval = static_cast<uint64_t>(cfg_.fps) * 10;
      if (interval == 0) interval = 300;
      next_health_report_frame_ += interval;
    }
  }

  if (trace_dir != nullptr) {
    std::ofstream out(std::string(trace_dir) + "/" + cfg_.stream_id + ".trace.csv");
    out << "grab_start,grab_end,retrieve_end,emit_end,image_ns,frames_dropped,cpu\n";
    for (const auto& r : trace) {
      out << r.grab_start << ',' << r.grab_end << ',' << r.retrieve_end << ',' << r.emit_end
          << ',' << r.image_ns << ',' << r.frames_dropped << ',' << r.cpu << '\n';
    }
  }
}

cv::Mat ZedPushProducer::retrieve_color(sl::VIEW view, sl::Mat& buf) {
  // VIEW::{LEFT,RIGHT}_BGR is SDK 5.x: returns U8_C3 (BGR) directly on CPU,
  // avoiding the extra BGRA→BGR conversion that VIEW::LEFT would require.
  // The SDK copies the image straight into a new cv::Mat that the record owns, so the grab
  // thread does no second full-frame copy before the next grab(). Each record needs its own
  // buffer because the backend encodes it later, after further grabs.
  cv::Mat out(metadata_.height, metadata_.width, CV_8UC3);
  sl::Mat dst(static_cast<size_t>(out.cols), static_cast<size_t>(out.rows), sl::MAT_TYPE::U8_C3,
              out.ptr<sl::uchar1>(), out.step, sl::MEM::CPU);
  if (camera_->retrieveImage(dst, view, sl::MEM::CPU, sl::Resolution(out.cols, out.rows)) !=
      sl::ERROR_CODE::SUCCESS) {
    return {};
  }
  if (dst.getPtr<sl::uchar1>(sl::MEM::CPU) != out.ptr<sl::uchar1>()) {
    // The SDK allocated its own buffer instead of filling the one given; copy from it.
    if (!buf_fallback_logged_) {
      std::cerr << "[ZedPushProducer] retrieveImage did not write into the record's buffer; "
                << "copying each frame instead" << std::endl;
      buf_fallback_logged_ = true;
    }
    cv::Mat wrap(static_cast<int>(dst.getHeight()), static_cast<int>(dst.getWidth()), CV_8UC3,
                 dst.getPtr<sl::uchar3>(sl::MEM::CPU), dst.getStepBytes(sl::MEM::CPU));
    out = wrap.clone();
  }
  (void)buf;
  if (cfg_.color_encoding == "rgb8") {
    cv::cvtColor(out, out, cv::COLOR_BGR2RGB);
  }
  return out;
}

// Register in PushProducerRegistry as "zed_camera"
REGISTER_PUSH_PRODUCER(ZedPushProducer, "zed_camera")

}  // namespace trossen::hw::camera
