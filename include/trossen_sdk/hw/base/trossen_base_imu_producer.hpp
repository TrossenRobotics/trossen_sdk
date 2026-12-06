/**
 * @file trossen_base_imu_producer.hpp
 * @brief Producer that records every IMU sample from the Rivet base.
 */

#ifndef TROSSEN_SDK__HW__BASE__TROSSEN_BASE_IMU_PRODUCER_HPP_
#define TROSSEN_SDK__HW__BASE__TROSSEN_BASE_IMU_PRODUCER_HPP_

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "trossen_base/trossen_base.hpp"
#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/base/trossen_base_component.hpp"
#include "trossen_sdk/hw/hardware_component.hpp"
#include "trossen_sdk/hw/producer_base.hpp"

namespace trossen::hw::base {

/**
 * @brief Emits one ImuRecord per IMU sample the Rivet base sends.
 *
 * The trossen_base driver queues every IMU sample it receives (about 237 per
 * second with the 240 Hz base firmware, about 50 with older firmware). This
 * producer's thread takes the queued samples at `poll_rate_hz` and emits a
 * record for each, so the recorded rate is the IMU's rate, not the poll rate.
 *
 * It is a push producer because the session manager calls start() and stop()
 * at each episode boundary. start() discards the samples queued since the
 * last episode, so an episode holds only samples received while it ran.
 *
 * Timestamps:
 * - `ts.realtime`: the kernel's receive time of the CAN frame
 *   (CLOCK_REALTIME).
 * - `ts.monotonic`: the same instant on the monotonic clock.
 * - `ts.device`: the sample time mapped onto CLOCK_REALTIME by the driver,
 *   with `DeviceClock::HostMapped`. Older firmware sends no sample time, and
 *   then `ts.device_clock` is `None`.
 *
 * Expected JSON:
 * @code
 * { "type": "trossen_base_imu", "hardware_id": "trossen_base",
 *   "stream_id": "trossen_base_imu", "poll_rate_hz": 100.0 }
 * @endcode
 */
class TrossenBaseImuProducer : public ::trossen::hw::PushProducer {
public:
  /// @brief Configuration parameters for TrossenBaseImuProducer
  struct Config {
    /// @brief Logical stream identifier
    std::string stream_id{"base_imu"};
    /// @brief How often the thread takes samples from the driver's queue, in Hz.
    ///        The queue holds about 8 s of samples.
    double poll_rate_hz{100.0};
  };

  /**
   * @brief Construct from a configured TrossenBaseComponent.
   *
   * @throws std::invalid_argument if @p hardware is null, is not a
   *         TrossenBaseComponent, has no driver, or `poll_rate_hz` is not
   *         positive.
   */
  TrossenBaseImuProducer(
    std::shared_ptr<hw::HardwareComponent> hardware,
    const nlohmann::json& config);

  /// @brief Stops the thread if an episode is still running.
  ~TrossenBaseImuProducer() override;

  /**
   * @brief Discard the samples queued since the last episode and start the
   *        thread that emits new ones.
   *
   * @param emit Callback to invoke for each record
   * @return true on success, false if already running
   */
  bool start(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) override;

  /**
   * @brief Stop the thread, emit the samples still queued, and log the
   *        episode's sample count, rate, and losses.
   */
  void stop() override;

  std::shared_ptr<PolledProducer::ProducerMetadata> metadata() const override {
    return std::make_shared<PolledProducer::ProducerMetadata>(metadata_);
  }

  /// @brief Records emitted in the current or most recent episode. Read it
  ///        between episodes: the producer's thread writes it during one.
  uint64_t episode_records() const { return episode_records_; }

private:
  /// @brief Thread body: drains the queue at `poll_rate_hz` until stopped.
  void run();

  /// @brief Take every queued sample and emit a record for each.
  void drain();

  /// Held so the component, which owns the driver, outlives this producer.
  std::shared_ptr<TrossenBaseComponent> component_base_;
  std::shared_ptr<trossen_base::TrossenBase> driver_;
  Config cfg_;
  PolledProducer::ProducerMetadata metadata_;

  std::function<void(std::shared_ptr<data::RecordBase>)> emit_;
  std::thread thread_;
  std::atomic<bool> running_{false};

  /// Driver counters at start(), for the per-episode summary in stop().
  trossen_base::ImuStreamStats start_stats_{};
  /// Host monotonic time at start(), in ns.
  int64_t start_mono_ns_{0};
  /// Records emitted since start().
  uint64_t episode_records_{0};
};

}  // namespace trossen::hw::base

#endif  // TROSSEN_SDK__HW__BASE__TROSSEN_BASE_IMU_PRODUCER_HPP_
