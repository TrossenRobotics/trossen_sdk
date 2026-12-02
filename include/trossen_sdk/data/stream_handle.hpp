/**
 * @file stream_handle.hpp
 * @brief Handles a producer uses to make the records of the streams it declares.
 */

#ifndef TROSSEN_SDK__DATA__STREAM_HANDLE_HPP_
#define TROSSEN_SDK__DATA__STREAM_HANDLE_HPP_

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/data/stream_spec.hpp"
#include "trossen_sdk/data/timestamp.hpp"

namespace trossen::data {

/**
 * @brief Makes the records of one vector stream, each checked against the stream's spec.
 *
 * Use a handle from one thread only: the thread that runs its producer.
 */
class VectorStreamHandle {
public:
  /**
   * @brief Create the handle of one declared vector stream.
   *
   * @param producer_id The id of the producer that declares the stream, such as "leader_left".
   * @param spec The stream's declaration; the handle keeps its own copy.
   */
  VectorStreamHandle(std::string producer_id, VectorStreamSpec spec);

  /**
   * @brief Make the next record of the stream.
   *
   * @param ts The sample's capture time.
   * @param values One value per declared name, in the order of VectorStreamSpec::names.
   * @return A record with id "<producer>/<stream>", the next sequence number starting at 0, @p ts
   * and a copy of @p values.
   * @throws std::runtime_error If the number of values differs from the number of declared names;
   * no sequence number is used.
   */
  std::shared_ptr<VectorRecord> make(const Timestamp& ts, std::span<const float> values);

  /**
   * @brief The stream's record id.
   *
   * @return "<producer>/<stream>", such as "leader_left/position".
   */
  const std::string& id() const { return id_; }

  /**
   * @brief The stream's declaration.
   *
   * @return The handle's copy of the spec.
   */
  const VectorStreamSpec& spec() const { return spec_; }

private:
  /// @brief The stream's declaration.
  VectorStreamSpec spec_;

  /// @brief The stream's record id, "<producer>/<stream>".
  std::string id_;

  /// @brief The sequence number of the next record.
  uint64_t seq_{0};
};

}  // namespace trossen::data

#endif  // TROSSEN_SDK__DATA__STREAM_HANDLE_HPP_
