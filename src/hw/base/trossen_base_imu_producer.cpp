/**
 * @file trossen_base_imu_producer.cpp
 * @brief Implementation of TrossenBaseImuProducer.
 */

#include "trossen_sdk/hw/base/trossen_base_imu_producer.hpp"

#include <chrono>
#include <cmath>
#include <ctime>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "trossen_sdk/data/timestamp.hpp"
#include "trossen_sdk/runtime/push_producer_registry.hpp"

namespace trossen::hw::base {

namespace {

int64_t clock_ns(clockid_t clock) {
  timespec t{};
  clock_gettime(clock, &t);
  return static_cast<int64_t>(t.tv_sec) * 1'000'000'000LL + t.tv_nsec;
}

}  // namespace

TrossenBaseImuProducer::TrossenBaseImuProducer(
  std::shared_ptr<hw::HardwareComponent> hardware,
  const nlohmann::json& config) {
  if (!hardware) {
    throw std::invalid_argument("TrossenBaseImuProducer: hardware component cannot be null");
  }

  component_base_ = std::dynamic_pointer_cast<TrossenBaseComponent>(hardware);
  if (!component_base_) {
    throw std::invalid_argument(
      "TrossenBaseImuProducer: hardware must be TrossenBaseComponent, got: " +
      hardware->get_type());
  }

  driver_ = component_base_->get_driver();
  if (!driver_) {
    throw std::invalid_argument(
      "TrossenBaseImuProducer: TrossenBaseComponent has null driver; configure it first");
  }

  cfg_.stream_id = config.value("stream_id", cfg_.stream_id);
  cfg_.poll_rate_hz = config.value("poll_rate_hz", cfg_.poll_rate_hz);
  if (!(cfg_.poll_rate_hz > 0.0) || !std::isfinite(cfg_.poll_rate_hz)) {
    throw std::invalid_argument(
      "TrossenBaseImuProducer: 'poll_rate_hz' must be a positive, finite number, got " +
      std::to_string(cfg_.poll_rate_hz));
  }

  metadata_.type = "base_imu";
  metadata_.id = cfg_.stream_id;
  metadata_.name = "Trossen Base IMU Producer";
  metadata_.description = "Produces every IMU sample from the Rivet swerve base";
}

TrossenBaseImuProducer::~TrossenBaseImuProducer() {
  stop();
}

bool TrossenBaseImuProducer::start(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  if (running_.load()) return false;

  // Samples queued before this call arrived between episodes.
  driver_->get_imu_samples();
  start_stats_ = driver_->get_imu_stream_stats();
  start_mono_ns_ = clock_ns(CLOCK_MONOTONIC);
  episode_records_ = 0;

  if (!start_stats_.has_sample_time) {
    std::cerr << "TrossenBaseImuProducer '" << cfg_.stream_id
              << "': the base firmware sends no per-sample sequence or time, so the "
                 "IMU is recorded at its frame rate with no device timestamp" << std::endl;
  }

  emit_ = emit;
  running_.store(true);
  thread_ = std::thread(&TrossenBaseImuProducer::run, this);
  return true;
}

void TrossenBaseImuProducer::stop() {
  if (!running_.exchange(false)) return;
  if (thread_.joinable()) thread_.join();

  // The samples received since the thread's last pass.
  drain();

  const auto stats = driver_->get_imu_stream_stats();
  const double elapsed_s =
    static_cast<double>(clock_ns(CLOCK_MONOTONIC) - start_mono_ns_) / 1e9;
  const uint64_t gaps = stats.sequence_gaps - start_stats_.sequence_gaps;
  const uint64_t overflows = stats.queue_overflows - start_stats_.queue_overflows;
  const uint32_t base_dropped = stats.device_dropped - start_stats_.device_dropped;
  stats_.dropped += gaps + overflows;

  // One write for the whole line: the SessionManager stops producers concurrently, and
  // separate writes from several producers interleave mid-line.
  std::ostringstream line;
  line << "TrossenBaseImuProducer '" << cfg_.stream_id << "': " << episode_records_
       << " samples in " << elapsed_s << " s ("
       << (elapsed_s > 0.0 ? static_cast<double>(episode_records_) / elapsed_s : 0.0)
       << " Hz), " << gaps << " sequence gaps, " << overflows
       << " queue overflows, " << base_dropped << " dropped on the base\n";
  std::cout << line.str() << std::flush;

  emit_ = nullptr;
}

void TrossenBaseImuProducer::run() {
  const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
    std::chrono::duration<double>(1.0 / cfg_.poll_rate_hz));
  auto next_tick = std::chrono::steady_clock::now();

  while (running_.load()) {
    try {
      drain();
    } catch (const std::exception& e) {
      // An exception here would otherwise end the thread and the IMU stream
      // with it for the rest of the episode.
      std::cerr << "TrossenBaseImuProducer '" << cfg_.stream_id
                << "': failed to read IMU samples: " << e.what() << std::endl;
    }
    next_tick += period;
    std::this_thread::sleep_until(next_tick);
  }
}

void TrossenBaseImuProducer::drain() {
  const std::vector<trossen_base::ImuSample> samples = driver_->get_imu_samples();
  if (samples.empty() || !emit_) return;

  // The driver gives each sample's receive time on CLOCK_REALTIME. The same
  // instant on the monotonic clock is that time plus the current difference
  // between the two clocks.
  const int64_t mono_minus_real = clock_ns(CLOCK_MONOTONIC) - clock_ns(CLOCK_REALTIME);

  for (const auto& s : samples) {
    auto rec = std::make_shared<data::ImuRecord>();
    rec->id = cfg_.stream_id;
    rec->seq = seq_++;

    rec->ts.realtime = data::Timespec::from_ns(static_cast<uint64_t>(s.receive_time_ns));
    rec->ts.monotonic =
      data::Timespec::from_ns(static_cast<uint64_t>(s.receive_time_ns + mono_minus_real));
    if (s.has_sample_time) {
      rec->ts.device = data::Timespec::from_ns(static_cast<uint64_t>(s.timestamp_ns));
      rec->ts.device_clock = data::DeviceClock::HostMapped;
      rec->ts.device_raw = data::Timespec::from_ns(s.device_time_us * data::US_TO_NS);
      rec->ts.device_raw_clock = data::DeviceClock::Uptime;
    }

    rec->orientation_x = s.orientation[0];
    rec->orientation_y = s.orientation[1];
    rec->orientation_z = s.orientation[2];
    rec->orientation_w = s.orientation[3];

    rec->angular_velocity_x = s.angular_velocity[0];
    rec->angular_velocity_y = s.angular_velocity[1];
    rec->angular_velocity_z = s.angular_velocity[2];

    rec->linear_acceleration_x = s.linear_acceleration[0];
    rec->linear_acceleration_y = s.linear_acceleration[1];
    rec->linear_acceleration_z = s.linear_acceleration[2];

    rec->device_sequence = s.sequence;
    rec->device_time_us = s.device_time_us;
    rec->sample_period_us = s.sample_period_us;
    rec->device_dropped = s.device_dropped;

    emit_(rec);
    stats_.produced++;
    episode_records_++;
  }
}

REGISTER_PUSH_PRODUCER(TrossenBaseImuProducer, "trossen_base_imu")

}  // namespace trossen::hw::base
