/**
 * @file command_source.hpp
 * @brief Interface for hardware that reports the last command it sent to its device.
 */

#ifndef TROSSEN_SDK__HW__TELEOP__COMMAND_SOURCE_HPP_
#define TROSSEN_SDK__HW__TELEOP__COMMAND_SOURCE_HPP_

#include <string>
#include <vector>

#include "trossen_sdk/data/timestamp.hpp"

namespace trossen::hw::teleop {

/**
 * @brief The last command a component sent to its device, after every limit, clamp,
 *        scale and filter the component applies.
 */
struct SentCommand {
  /// @brief Host clocks when the command was sent; realtime is zero if nothing has
  ///        been sent yet
  data::Timestamp ts{};
  /// @brief Position targets, in the component's joint units (rad, gripper in m);
  ///        empty if the command carries none
  std::vector<float> positions;
  /// @brief Velocity targets, in the component's units (m/s, rad/s); empty if the
  ///        command carries none
  std::vector<float> velocities;
};

/**
 * @brief Hardware that can report what it last sent to its device.
 *
 * Implemented beside a teleop space interface. Thread-safe: the teleop thread sends
 * while a producer thread reads.
 */
class CommandSource {
public:
  virtual ~CommandSource() = default;

  /**
   * @brief Get the last command sent
   *
   * @return The command and when it was sent
   */
  virtual SentCommand sent_command() const = 0;

  /**
   * @brief Get the names of the command's values
   *
   * @return One name per element of SentCommand::positions, then one per element of
   *         SentCommand::velocities
   */
  virtual std::vector<std::string> command_names() const = 0;
};

}  // namespace trossen::hw::teleop

#endif  // TROSSEN_SDK__HW__TELEOP__COMMAND_SOURCE_HPP_
