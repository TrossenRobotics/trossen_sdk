/**
 * @file log_capture.hpp
 * @brief Captures everything the process writes to stdout and stderr, line by line.
 */

#ifndef TROSSEN_SDK__UTILS__LOG_CAPTURE_HPP_
#define TROSSEN_SDK__UTILS__LOG_CAPTURE_HPP_

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/data/timestamp.hpp"

namespace trossen::utils {

/// @brief One captured line
struct LogLine {
  /// @brief Host clocks when the line was captured
  data::Timestamp ts{};
  /// @brief Stream it was written to
  data::LogStream stream{data::LogStream::Stdout};
  /// @brief Severity, from classify_log_line()
  data::LogLevel level{data::LogLevel::Info};
  /// @brief The line, without its newline
  std::string text;
};

/**
 * @brief Classify a log line's severity from its stream and text
 *
 * @param stream Stream the line was written to
 * @param text The line
 * @return Error if a whole word of the text names an error, failure, fault, exception
 *         or abort; Warning if one names a warning or the line was written to stderr;
 *         Info otherwise
 */
data::LogLevel classify_log_line(data::LogStream stream, const std::string& text);

/**
 * @brief Routes the process's stdout and stderr through pipes so every line, from the
 *        SDK and from every library it loads, is also captured.
 *
 * Every line still reaches the original stdout or stderr. Each line is also appended to
 * the session log file, flushed per line so it survives a crash, and passed to every
 * subscriber. One instance per process.
 */
class LogCapture {
public:
  /// @brief The process's capture
  static LogCapture& instance();

  /**
   * @brief Start capturing; later calls do nothing
   *
   * @param session_log File every captured line is appended to; its directory is created
   * @throws std::runtime_error if the file cannot be opened or the streams cannot be
   *         redirected
   */
  void install(const std::filesystem::path& session_log);

  /// @brief Whether install() has run
  bool installed() const;

  /**
   * @brief Receive every line captured from now on
   *
   * @param callback Called on a capture thread for each line; must return quickly and
   *        must not wait on anything that writes to stdout or stderr
   * @return Subscription ID for unsubscribe()
   */
  int subscribe(std::function<void(const LogLine&)> callback);

  /// @brief Stop receiving lines; returns once no call to the callback is running
  void unsubscribe(int id);

  /**
   * @brief Wait until the capture threads have handled everything already written to the
   *        stdout and stderr file descriptors
   *
   * Handled means copied to the original stream, appended to the session log and passed to
   * the subscribers (a line without its newline yet is only copied). Takes no lock, so it
   * can run while another thread is blocked anywhere in the process. Output still in a
   * stdio or iostream buffer is not written to the descriptors: flush those first.
   *
   * @param timeout Longest time to wait
   * @return true if nothing written so far is left to handle, or capture is not installed
   */
  bool drain(std::chrono::milliseconds timeout);

private:
  /// @brief One redirected stream, as its capture thread reads it
  struct Reader {
    /// @brief Read end of the pipe the stream writes to; -1 before install()
    std::atomic<int> pipe_fd{-1};
    /// @brief Set from just before a read() until the bytes read have been handled
    std::atomic<bool> busy{false};
  };

  LogCapture() = default;
  void read_loop(Reader& reader, int original_fd, data::LogStream stream);
  void dispatch(LogLine line);

  /// @brief Stdout's reader, then stderr's
  std::array<Reader, 2> readers_;

  mutable std::mutex mutex_;
  bool installed_{false};
  std::ofstream session_log_;
  std::map<int, std::function<void(const LogLine&)>> subscribers_;
  int next_id_{0};
};

}  // namespace trossen::utils

#endif  // TROSSEN_SDK__UTILS__LOG_CAPTURE_HPP_
