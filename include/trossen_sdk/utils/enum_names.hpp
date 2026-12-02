/**
 * @file enum_names.hpp
 * @brief Convert an enum to and from its name in JSON, through one name table per enum.
 */

#ifndef TROSSEN_SDK__UTILS__ENUM_NAMES_HPP_
#define TROSSEN_SDK__UTILS__ENUM_NAMES_HPP_

#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

#include "nlohmann/json.hpp"

namespace trossen::utils {

/// @brief One enum value and its name in config and recording metadata.
template <typename Enum>
struct EnumName {
  /// @brief The value.
  Enum value;

  /// @brief Its name.
  std::string_view name;
};

/**
 * @brief Write an enum value as its name from @p names.
 *
 * @param j The JSON value to write.
 * @param names The enum's name table.
 * @param value The value to write.
 * @param type The enum's name in messages, such as "stream role".
 * @throws std::invalid_argument If @p value is missing from @p names.
 */
template <typename Enum, std::size_t N>
void write_name(nlohmann::json& j, const std::array<EnumName<Enum>, N>& names, Enum value,
                std::string_view type) {
  for (const auto& entry : names) {
    if (entry.value == value) {
      j = entry.name;
      return;
    }
  }
  throw std::invalid_argument(std::string{type} + " " + std::to_string(static_cast<int>(value)) +
                              " has no name; add it to the " + std::string{type} + " name table");
}

/**
 * @brief Read an enum value from its name in @p names.
 *
 * @param j A JSON string holding a name.
 * @param names The enum's name table.
 * @param value Set to the value named by @p j.
 * @param type The enum's name in messages, such as "stream role".
 * @throws std::invalid_argument If @p j is not a name in @p names; the message lists the valid
 * names.
 * @throws nlohmann::json::exception If @p j is not a JSON string.
 */
template <typename Enum, std::size_t N>
void read_name(const nlohmann::json& j, const std::array<EnumName<Enum>, N>& names, Enum& value,
               std::string_view type) {
  const auto name = j.get<std::string>();
  std::string valid;
  for (const auto& entry : names) {
    if (entry.name == name) {
      value = entry.value;
      return;
    }
    if (!valid.empty()) valid += ", ";
    valid += entry.name;
  }
  throw std::invalid_argument("unknown " + std::string{type} + " '" + name +
                              "'; use one of: " + valid);
}

}  // namespace trossen::utils

#endif  // TROSSEN_SDK__UTILS__ENUM_NAMES_HPP_
