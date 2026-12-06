/**
 * @file host_health_producer.hpp
 * @brief Producer that records the recording computer's temperatures, load and memory.
 */

#ifndef TROSSEN_SDK__HW__HOST__HOST_HEALTH_PRODUCER_HPP_
#define TROSSEN_SDK__HW__HOST__HOST_HEALTH_PRODUCER_HPP_

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/hardware_component.hpp"
#include "trossen_sdk/hw/producer_base.hpp"

namespace trossen::hw::host {

/**
 * @brief Emits the host's health as a JointStateRecord of named values in `positions`.
 *
 * Values, in order: each readable thermal zone in degrees Celsius
 * (`<zone type>_c`, e.g. `cpu-thermal_c`), the 1-minute load average (`load_1m`),
 * memory in use in MiB (`memory_used_mib`), and the clock of each CPU in MHz
 * (`cpu<n>_mhz`). The zones and CPUs are found once at construction; one that cannot
 * be read then is left out, and a later failed read records NaN.
 *
 * Takes no hardware component. Expected JSON (a `producers` entry):
 * @code
 * { "type": "host_health", "stream_id": "host_health", "poll_rate_hz": 1.0 }
 * @endcode
 */
class HostHealthProducer : public ::trossen::hw::PolledProducer {
public:
  /// @brief Stream metadata: the value names
  struct HostHealthProducerMetadata : public PolledProducer::ProducerMetadata {
    /// @brief One name per value, in record order
    std::vector<std::string> value_names;

    /**
     * @brief Get per-stream dataset metadata for MCAP recording
     *
     * @return JSON with "streams.<stream_id>.joint_names" and
     *         "streams.<stream_id>.kind" = "host_health"
     */
    nlohmann::ordered_json get_stream_info() const override {
      nlohmann::ordered_json info;
      info["streams"][id]["joint_names"] = value_names;
      info["streams"][id]["kind"] = "host_health";
      return info;
    }
  };

  /**
   * @param hardware Ignored; may be null
   * @param config JSON configuration with an optional `stream_id`
   */
  HostHealthProducer(
    std::shared_ptr<hw::HardwareComponent> hardware, const nlohmann::json& config);

  ~HostHealthProducer() override = default;

  void poll(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) override;

  std::shared_ptr<ProducerMetadata> metadata() const override {
    return std::make_shared<HostHealthProducerMetadata>(metadata_);
  }

private:
  std::string stream_id_;
  HostHealthProducerMetadata metadata_;
  /// Files read each poll, with the scale that converts each to its recorded unit
  struct Source {
    std::string path;
    float scale;
  };
  std::vector<Source> thermal_;
  std::vector<Source> cpu_clocks_;
};

}  // namespace trossen::hw::host

#endif  // TROSSEN_SDK__HW__HOST__HOST_HEALTH_PRODUCER_HPP_
