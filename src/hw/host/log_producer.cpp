/**
 * @file log_producer.cpp
 * @brief Implementation of LogProducer.
 */

#include "trossen_sdk/hw/host/log_producer.hpp"

#include <memory>
#include <stdexcept>
#include <string>

#include "trossen_sdk/runtime/push_producer_registry.hpp"
#include "trossen_sdk/utils/log_capture.hpp"

namespace trossen::hw::host {

LogProducer::LogProducer(
  std::shared_ptr<hw::HardwareComponent> hardware, const nlohmann::json& config) {
  (void)hardware;
  stream_id_ = config.value("stream_id", "session");
  if (!utils::LogCapture::instance().installed()) {
    throw std::invalid_argument(
      "LogProducer '" + stream_id_ + "': log capture is not installed; the application "
      "must call utils::LogCapture::instance().install() before creating producers");
  }
}

LogProducer::~LogProducer() { stop(); }

bool LogProducer::start(const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  if (subscription_ >= 0) return false;
  episode_records_ = 0;
  subscription_ = utils::LogCapture::instance().subscribe(
    [this, emit](const utils::LogLine& line) {
      auto rec = std::make_shared<data::LogRecord>();
      rec->ts = line.ts;
      rec->seq = seq_++;
      rec->id = stream_id_;
      rec->level = line.level;
      rec->stream = line.stream;
      rec->text = line.text;
      emit(rec);
      ++episode_records_;
      stats_.produced++;
    });
  return true;
}

void LogProducer::stop() {
  if (subscription_ < 0) return;
  utils::LogCapture::instance().unsubscribe(subscription_);
  subscription_ = -1;
}

REGISTER_PUSH_PRODUCER(LogProducer, "log_capture")

}  // namespace trossen::hw::host
