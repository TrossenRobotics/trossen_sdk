/**
 * @file teleop_command_producer.hpp
 * @brief Producer that records the commands a component sent to its device.
 */

#ifndef TROSSEN_SDK__HW__TELEOP__TELEOP_COMMAND_PRODUCER_HPP_
#define TROSSEN_SDK__HW__TELEOP__TELEOP_COMMAND_PRODUCER_HPP_

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/hardware_component.hpp"
#include "trossen_sdk/hw/producer_base.hpp"
#include "trossen_sdk/hw/teleop/command_source.hpp"

namespace trossen::hw::teleop {

/**
 * @brief Emits each new command a CommandSource sent, as a JointStateRecord.
 *
 * Commanded positions go in `positions` and commanded velocities in `velocities`, as
 * the component sent them after its limits. `ts.realtime` and `ts.monotonic` are the
 * host clocks when the command was sent. A poll that finds no command sent since the
 * last one emits nothing, so a pause in commands is a gap in the stream.
 *
 * Expected JSON (a `producers` entry):
 * @code
 * { "type": "teleop_command", "hardware_id": "follower_left",
 *   "stream_id": "follower_left_command", "poll_rate_hz": 30.0 }
 * @endcode
 */
class TeleopCommandProducer : public ::trossen::hw::PolledProducer {
public:
  /// @brief Stream metadata: the command's value names
  struct TeleopCommandProducerMetadata : public PolledProducer::ProducerMetadata {
    /// @brief Names of the positions, then the velocities
    std::vector<std::string> command_names;

    /**
     * @brief Get per-stream dataset metadata for MCAP recording
     *
     * @return JSON with "streams.<stream_id>.joint_names" and
     *         "streams.<stream_id>.kind" = "command"
     */
    nlohmann::ordered_json get_stream_info() const override {
      nlohmann::ordered_json info;
      info["streams"][id]["joint_names"] = command_names;
      info["streams"][id]["kind"] = "command";
      return info;
    }
  };

  /**
   * @throws std::invalid_argument if @p hardware is null or does not implement
   *         CommandSource.
   */
  TeleopCommandProducer(
    std::shared_ptr<hw::HardwareComponent> hardware, const nlohmann::json& config);

  ~TeleopCommandProducer() override = default;

  void poll(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) override;

  std::shared_ptr<ProducerMetadata> metadata() const override {
    return std::make_shared<TeleopCommandProducerMetadata>(metadata_);
  }

private:
  std::shared_ptr<hw::HardwareComponent> hardware_;
  CommandSource* source_{nullptr};
  std::string stream_id_;
  TeleopCommandProducerMetadata metadata_;
  /// Send time of the last command emitted, in ns since the Unix epoch.
  uint64_t last_sent_ns_{0};
};

}  // namespace trossen::hw::teleop

#endif  // TROSSEN_SDK__HW__TELEOP__TELEOP_COMMAND_PRODUCER_HPP_
