/**
 * @file stream_rates.hpp
 * @brief Per-stream record counts for the SessionManager's once-a-second rate report
 */

#ifndef TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_
#define TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_

#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace trossen::runtime {

/**
 * @brief Counts records per stream id between calls to take().
 *
 * Producer threads call count() for every record they emit. The SessionManager's
 * monitor loop calls take() once per report interval to turn the counts into rates.
 */
class StreamRates {
public:
  /// @brief Count one record of the given stream. Safe to call from any thread.
  void count(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++counts_[id];
  }

  /// @brief Add a stream that has no records yet, so take() lists it with a count of 0.
  void add(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    counts_.try_emplace(id, 0);
  }

  /**
   * @brief Return the count of every stream seen so far since the previous call, sorted by
   * id, and reset the counts to 0. Streams stay listed after they stop sending records.
   */
  std::map<std::string, uint64_t> take() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, uint64_t> out = counts_;
    for (auto& [id, n] : counts_) n = 0;
    return out;
  }

private:
  std::mutex mutex_;
  std::map<std::string, uint64_t> counts_;
};

}  // namespace trossen::runtime

#endif  // TROSSEN_SDK__RUNTIME__STREAM_RATES_HPP_
