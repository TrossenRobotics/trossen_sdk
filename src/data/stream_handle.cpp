/**
 * @file stream_handle.cpp
 * @brief Implementation of the stream handles.
 */

#include "trossen_sdk/data/stream_handle.hpp"

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace trossen::data {

// spec_ is declared before id_, so it is initialized first and id_ can read spec_.id.
VectorStreamHandle::VectorStreamHandle(std::string producer_id, VectorStreamSpec spec)
    : spec_{std::move(spec)}, id_{std::move(producer_id) + "/" + spec_.id} {}

std::shared_ptr<VectorRecord> VectorStreamHandle::make(const Timestamp& ts,
                                                       std::span<const float> values) {
  if (values.size() != spec_.names.size()) {
    throw std::runtime_error("stream '" + id_ + "': got " + std::to_string(values.size()) +
                             " values, declared " + std::to_string(spec_.names.size()) +
                             " names; emit one value per declared name");
  }
  auto record = std::make_shared<VectorRecord>();
  record->ts = ts;
  record->seq = seq_++;
  record->id = id_;
  record->values.assign(values.begin(), values.end());
  return record;
}

}  // namespace trossen::data
