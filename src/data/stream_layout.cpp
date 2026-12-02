/**
 * @file stream_layout.cpp
 * @brief Implementation of the stream layout and its builder.
 */

#include "trossen_sdk/data/stream_layout.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trossen::data {

namespace {

/**
 * @brief Whether a stream's values are dataset action columns.
 *
 * @param role The stream's role.
 * @return True for kAction and kActionAndObservation.
 */
bool includes_action(StreamRole role) {
  return role == StreamRole::kAction || role == StreamRole::kActionAndObservation;
}

/**
 * @brief Whether a stream's values are dataset observation columns.
 *
 * @param role The stream's role.
 * @return True for kObservation and kActionAndObservation.
 */
bool includes_observation(StreamRole role) {
  return role == StreamRole::kObservation || role == StreamRole::kActionAndObservation;
}

/**
 * @brief The shared fields of a stream of either kind.
 *
 * @param spec The stream.
 * @return Its shared fields.
 */
const StreamCommon& common(const StreamSpec& spec) {
  return std::visit([](const StreamCommon& c) -> const StreamCommon& { return c; }, spec);
}

/**
 * @brief Refuse a name another stream already declares in the same group.
 *
 * @param owners The record id of the stream that declares each name in the group.
 * @param names The new stream's names in the group.
 * @param id The new stream's record id.
 * @param group The group in messages, such as "action name".
 * @param fix What to change, for the message.
 * @throws std::invalid_argument If a name is already in @p owners, naming the stream that declares
 * it.
 */
void check_unclaimed(const std::map<std::string, std::string, std::less<>>& owners,
                     const std::vector<std::string>& names, const std::string& id,
                     std::string_view group, std::string_view fix) {
  for (const auto& name : names) {
    const auto owner = owners.find(name);
    if (owner != owners.end()) {
      throw std::invalid_argument("stream '" + id + "': " + std::string{group} + " '" + name +
                                  "' is already declared by stream '" + owner->second + "'; " +
                                  std::string{fix});
    }
  }
}

}  // namespace

// The stream's own id is its spec's id; id and topic are built from it and the producer id.
StreamEntry::StreamEntry(std::string producer_id, StreamSpec spec)
    : producer_id{std::move(producer_id)},
      id{this->producer_id + "/" + common(spec).id},
      topic{"/" + id},
      spec{std::move(spec)} {}

StreamLayout::StreamLayout(std::vector<StreamEntry> entries) : entries_{std::move(entries)} {
  for (const auto& entry : entries_) {
    const auto* vector = std::get_if<VectorStreamSpec>(&entry.spec);
    if (vector == nullptr) {
      continue;
    }
    if (includes_action(vector->role)) {
      action_.insert(action_.end(), vector->names.begin(), vector->names.end());
    }
    if (includes_observation(vector->role)) {
      observation_.insert(observation_.end(), vector->names.begin(), vector->names.end());
    }
  }
}

const StreamEntry* StreamLayout::find(std::string_view id) const {
  const auto it = std::find_if(entries_.begin(), entries_.end(),
                               [id](const StreamEntry& entry) { return entry.id == id; });
  return it == entries_.end() ? nullptr : &*it;
}

void StreamLayoutBuilder::add(const std::string& producer_id, StreamSpec spec) {
  if (producer_id.empty()) {
    throw std::invalid_argument(
      "producer '': id is empty; name the producer, such as \"follower\"");
  }
  if (producer_id.find('/') != std::string::npos) {
    throw std::invalid_argument("producer '" + producer_id +
                                "': id contains '/'; use a name without '/', such as \"follower\"");
  }
  StreamEntry entry{producer_id, std::move(spec)};
  const bool repeated = std::any_of(entries_.begin(), entries_.end(),
                                    [&entry](const StreamEntry& e) { return e.id == entry.id; });
  if (repeated) {
    throw std::invalid_argument("stream '" + entry.id + "': declared twice; give each stream of " +
                                "producer '" + producer_id + "' its own id");
  }

  // Check every group before changing any, so a refused stream adds nothing.
  const auto* vector = std::get_if<VectorStreamSpec>(&entry.spec);
  const auto* image = std::get_if<ImageStreamSpec>(&entry.spec);
  const std::vector<std::string> no_names;
  const auto& action_names =
    vector != nullptr && includes_action(vector->role) ? vector->names : no_names;
  const auto& observation_names =
    vector != nullptr && includes_observation(vector->role) ? vector->names : no_names;
  const std::vector<std::string> image_names = image != nullptr && includes_observation(image->role)
                                                 ? std::vector<std::string>{image->name}
                                                 : no_names;
  check_unclaimed(action_owners_, action_names, entry.id, "action name",
                  "give each action stream its own names");
  check_unclaimed(observation_owners_, observation_names, entry.id, "observation name",
                  "give each observation stream its own names");
  check_unclaimed(image_owners_, image_names, entry.id, "image name",
                  "give each camera stream its own name");

  for (const auto& name : action_names) {
    action_owners_.emplace(name, entry.id);
  }
  for (const auto& name : observation_names) {
    observation_owners_.emplace(name, entry.id);
  }
  for (const auto& name : image_names) {
    image_owners_.emplace(name, entry.id);
  }
  entries_.push_back(std::move(entry));
}

std::shared_ptr<const StreamLayout> StreamLayoutBuilder::build() const {
  return std::shared_ptr<const StreamLayout>{new StreamLayout{entries_}};
}

}  // namespace trossen::data

namespace nlohmann {

trossen::data::StreamLayout adl_serializer<trossen::data::StreamLayout>::from_json(const json& j) {
  trossen::data::StreamLayoutBuilder builder;
  for (const auto& stream : j.get_ref<const json::array_t&>()) {
    builder.add(stream.at("producer").get<std::string>(), stream.get<trossen::data::StreamSpec>());
  }
  return *builder.build();
}

void adl_serializer<trossen::data::StreamLayout>::to_json(
  json& j, const trossen::data::StreamLayout& layout) {
  j = json::array();
  for (const auto& entry : layout.entries()) {
    json stream = entry.spec;
    stream["producer"] = entry.producer_id;
    j.push_back(std::move(stream));
  }
}

}  // namespace nlohmann
