/**
 * @file teleop_command_producer.cpp
 * @brief Implementation of TeleopCommandProducer.
 */

#include "trossen_sdk/hw/teleop/teleop_command_producer.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include "trossen_sdk/runtime/producer_registry.hpp"

namespace trossen::hw::teleop {

TeleopCommandProducer::TeleopCommandProducer(
  std::shared_ptr<hw::HardwareComponent> hardware,
  const nlohmann::json& config)
  : hardware_(std::move(hardware)) {
  if (!hardware_) {
    throw std::invalid_argument("TeleopCommandProducer: hardware component cannot be null");
  }
  source_ = dynamic_cast<CommandSource*>(hardware_.get());
  if (!source_) {
    throw std::invalid_argument(
      "TeleopCommandProducer '" + hardware_->get_identifier() + "': hardware type '" +
      hardware_->get_type() + "' does not report the commands it sends; use a component "
      "that implements CommandSource");
  }
  stream_id_ = config.value("stream_id", hardware_->get_identifier() + "_command");

  metadata_.type = "command";
  metadata_.id = stream_id_;
  metadata_.name = "Teleop Command Producer";
  metadata_.description = "Commands sent to " + hardware_->get_identifier() +
                          " after its limits";
  metadata_.command_names = source_->command_names();
}

void TeleopCommandProducer::poll(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  SentCommand command = source_->sent_command();
  const uint64_t sent_ns = command.ts.realtime.to_ns();
  if (sent_ns == 0 || sent_ns == last_sent_ns_) return;
  last_sent_ns_ = sent_ns;

  auto rec = std::make_shared<data::JointStateRecord>();
  rec->ts = command.ts;
  rec->seq = seq_++;
  rec->id = stream_id_;
  rec->positions = std::move(command.positions);
  rec->velocities = std::move(command.velocities);
  emit(rec);
  stats_.produced++;
}

REGISTER_PRODUCER(TeleopCommandProducer, "teleop_command");

}  // namespace trossen::hw::teleop
