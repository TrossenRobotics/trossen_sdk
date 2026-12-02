/**
 * @file stream_layout.hpp
 * @brief The streams of a session: every producer's declared streams, in the order added.
 */

#ifndef TROSSEN_SDK__DATA__STREAM_LAYOUT_HPP_
#define TROSSEN_SDK__DATA__STREAM_LAYOUT_HPP_

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json.hpp"

#include "trossen_sdk/data/stream_spec.hpp"

namespace trossen::data {

/**
 * @brief One declared stream of one producer.
 */
struct StreamEntry {
  /**
   * @brief Name a producer's stream.
   *
   * @param producer_id The id of the producer that declares the stream, such as "follower".
   * @param spec The stream's declaration.
   */
  StreamEntry(std::string producer_id, StreamSpec spec);

  /// @brief The id of the producer that declares the stream.
  std::string producer_id;

  /// @brief The record id, "<producer>/<stream>", such as "follower/position".
  std::string id;

  /// @brief The MCAP topic, "/<producer>/<stream>".
  std::string topic;

  /// @brief The stream's declaration; its id is the stream's name within the producer.
  StreamSpec spec;

  /**
   * @brief Compare every field.
   *
   * @param other The entry to compare with.
   * @return True if both are equal.
   */
  bool operator==(const StreamEntry& other) const = default;
};

/**
 * @brief The streams of a session, in the order their producers were added; read-only.
 *
 * Make one with StreamLayoutBuilder, or read one from JSON.
 */
class StreamLayout {
public:
  /**
   * @brief Every stream, in the order added.
   *
   * @return The entries.
   */
  const std::vector<StreamEntry>& entries() const { return entries_; }

  /**
   * @brief Find a stream by its record id.
   *
   * @param id The record id, such as "follower/position".
   * @return The entry, or nullptr if no stream has that id.
   */
  const StreamEntry* find(std::string_view id) const;

  /**
   * @brief The names of every vector stream whose role includes action, in the order added.
   *
   * @return The dataset's `action` column names.
   */
  const std::vector<std::string>& action() const { return action_; }

  /**
   * @brief The names of every vector stream whose role includes observation, in the order added.
   *
   * @return The dataset's `observation.state` column names.
   */
  const std::vector<std::string>& observation() const { return observation_; }

  /**
   * @brief Compare every stream, in order.
   *
   * @param other The layout to compare with.
   * @return True if both have the same streams in the same order.
   */
  bool operator==(const StreamLayout& other) const { return entries_ == other.entries_; }

private:
  friend class StreamLayoutBuilder;

  /**
   * @brief Hold checked entries.
   *
   * @param entries The entries, as checked by StreamLayoutBuilder::add.
   */
  explicit StreamLayout(std::vector<StreamEntry> entries);

  /// @brief Every stream, in the order added.
  std::vector<StreamEntry> entries_;

  /// @brief The action column names, in the order added.
  std::vector<std::string> action_;

  /// @brief The observation column names, in the order added.
  std::vector<std::string> observation_;
};

/**
 * @brief Collects the streams of a session and checks them as they are added.
 */
class StreamLayoutBuilder {
public:
  /**
   * @brief Add one declared stream of a producer.
   *
   * Nothing is added if the stream is refused.
   *
   * @param producer_id The id of the producer that declares the stream, such as "follower".
   * @param spec The stream's declaration.
   * @throws std::invalid_argument If @p producer_id is empty or contains '/', the record id
   * "<producer>/<stream>" is already added, a name of an action stream is already an action name,
   * a name of an observation stream is already an observation name, or the feature name of an
   * observation image is already used by another observation image; for a repeated name the
   * message names the stream that declared it first.
   */
  void add(const std::string& producer_id, StreamSpec spec);

  /**
   * @brief Make a layout of every stream added so far.
   *
   * @return The layout.
   */
  std::shared_ptr<const StreamLayout> build() const;

private:
  /// @brief Every stream added, in order.
  std::vector<StreamEntry> entries_;

  /// @brief The record id of the stream that declares each action name.
  std::map<std::string, std::string, std::less<>> action_owners_;

  /// @brief The record id of the stream that declares each observation name.
  std::map<std::string, std::string, std::less<>> observation_owners_;

  /// @brief The record id of the stream that declares each image feature name.
  std::map<std::string, std::string, std::less<>> image_owners_;
};

}  // namespace trossen::data

namespace nlohmann {

/**
 * @brief JSON form of a layout: an array of streams in order, each the stream's JSON (see
 * StreamSpec) plus "producer".
 */
template <>
struct adl_serializer<trossen::data::StreamLayout> {
  /**
   * @brief Read a layout, checking each stream as StreamLayoutBuilder::add does.
   *
   * @param j A JSON array of streams.
   * @return The layout.
   * @throws std::invalid_argument If a stream is invalid or refused by StreamLayoutBuilder::add.
   * @throws nlohmann::json::exception If @p j is not an array, or a key is missing or has the
   * wrong JSON type.
   */
  static trossen::data::StreamLayout from_json(const json& j);

  /**
   * @brief Write a layout.
   *
   * @param j The JSON value to write.
   * @param layout The layout.
   */
  static void to_json(json& j, const trossen::data::StreamLayout& layout);
};

}  // namespace nlohmann

#endif  // TROSSEN_SDK__DATA__STREAM_LAYOUT_HPP_
