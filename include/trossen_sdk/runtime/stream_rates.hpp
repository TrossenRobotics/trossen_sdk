/**
 * @file stream_rates.hpp
 * @brief Per-stream record counts for the SessionManager's once-a-second rate report
 */

#ifndef TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_
#define TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace trossen::runtime {

/**
 * @brief Counts records per stream id between calls to take(), and keeps the time of each
 * stream's latest record.
 *
 * Producer threads call count() for every record they emit. The SessionManager's
 * monitor loop calls take() once per report interval to turn the counts into rates, and
 * last_record() to find streams that have stopped.
 */
class StreamRates {
public:
  using Clock = std::chrono::steady_clock;

  /// @brief Count one record of the given stream. Safe to call from any thread.
  void count(const std::string& id) {
    const auto now = Clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    auto& stream = streams_[id];
    ++stream.count;
    stream.last = now;
  }

  /// @brief Add a stream that has no records yet, so take() lists it with a count of 0.
  void add(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    streams_.try_emplace(id);
  }

  /**
   * @brief Return the count of every stream seen so far since the previous call, sorted by
   * id, and reset the counts to 0. Streams stay listed after they stop sending records.
   */
  std::map<std::string, uint64_t> take() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, uint64_t> out;
    for (auto& [id, stream] : streams_) {
      out[id] = stream.count;
      stream.count = 0;
    }
    return out;
  }

  /// @brief Time count() was last called for the stream since the last reset(), or nullopt
  /// if it was not.
  std::optional<Clock::time_point> last_record(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(id);
    if (it == streams_.end()) return std::nullopt;
    return it->second.last;
  }

  /// @brief Zero every count and forget every stream's latest record time, for a new episode.
  /// Streams stay listed.
  void reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [id, stream] : streams_) stream = Stream{};
  }

private:
  struct Stream {
    uint64_t count{0};
    std::optional<Clock::time_point> last;
  };

  std::mutex mutex_;
  std::map<std::string, Stream> streams_;
};

}  // namespace trossen::runtime

#endif  // TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_
