/**
 * @file log_producer.hpp
 * @brief Push producer that records every captured log line during an episode.
 */

#ifndef TROSSEN_SDK__HW__HOST__LOG_PRODUCER_HPP_
#define TROSSEN_SDK__HW__HOST__LOG_PRODUCER_HPP_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/hardware_component.hpp"
#include "trossen_sdk/hw/producer_base.hpp"

namespace trossen::hw::host {

/**
 * @brief Emits a LogRecord for each line utils::LogCapture captures while an episode
 *        runs.
 *
 * Needs utils::LogCapture installed by the application before it is constructed.
 * Takes no hardware component. Expected JSON (a `producers` entry):
 * @code
 * { "type": "log_capture", "stream_id": "session" }
 * @endcode
 */
class LogProducer : public ::trossen::hw::PushProducer {
public:
  /**
   * @param hardware Ignored; may be null
   * @param config JSON configuration with an optional `stream_id`
   * @throws std::invalid_argument if utils::LogCapture is not installed
   */
  LogProducer(std::shared_ptr<hw::HardwareComponent> hardware, const nlohmann::json& config);

  /// @brief Unsubscribes if an episode is still running
  ~LogProducer() override;

  /**
   * @brief Start emitting each captured line
   *
   * @param emit Callback invoked on a capture thread for each line
   * @return true on success, false if already running
   */
  bool start(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) override;

  /// @brief Stop emitting; returns once no line is being emitted
  void stop() override;

  /// @brief Records emitted in the current or most recent episode
  uint64_t episode_records() const { return episode_records_.load(); }

private:
  std::string stream_id_;
  int subscription_{-1};
  std::atomic<uint64_t> episode_records_{0};
};

}  // namespace trossen::hw::host

#endif  // TROSSEN_SDK__HW__HOST__LOG_PRODUCER_HPP_
