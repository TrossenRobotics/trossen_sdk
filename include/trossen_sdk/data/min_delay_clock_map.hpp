/**
 * @file min_delay_clock_map.hpp
 * @brief Maps a device's sample counter onto the host realtime clock by the smallest
 *        delivery delay over a sliding window.
 */

#ifndef TROSSEN_SDK__DATA__MIN_DELAY_CLOCK_MAP_HPP
#define TROSSEN_SDK__DATA__MIN_DELAY_CLOCK_MAP_HPP

#include <cstdint>
#include <deque>
#include <utility>

namespace trossen::data {

/**
 * @brief Maps a device's sample counter onto the host realtime clock
 *
 * A sample's delay is the host time it was received minus its device time. The smallest
 * delay over the window belongs to the sample that waited least between the device and
 * the host, so device time plus that delay is the sample time on the host clock.
 *
 * The minimum covers only the current and earlier samples, so a mapped time is never
 * later than the host time its sample was received. The window is short enough to follow
 * the rate changes chrony makes to the host clock while it slews, which a fixed offset
 * or a long fit does not.
 */
class MinDelayClockMap {
public:
  /**
   * @brief Construct a map with an empty window
   *
   * @param window_ns Samples received more than this long before the newest one are
   *                  dropped from the minimum
   */
  explicit MinDelayClockMap(int64_t window_ns) : window_ns_(window_ns) {}

  /**
   * @brief Add a sample and return its device time on the host realtime clock
   *
   * @param device_ns Sample time on the device's own counter, in nanoseconds
   * @param host_ns Host realtime when the sample was received, in nanoseconds
   * @return The sample time on the host realtime clock, in nanoseconds
   */
  int64_t map(int64_t device_ns, int64_t host_ns) {
    // The device counter starts again from zero when the device restarts or is
    // reconfigured. Delays measured against the old count no longer apply.
    if (has_last_device_ns_ && device_ns < last_device_ns_) {
      window_.clear();
    }
    has_last_device_ns_ = true;
    last_device_ns_ = device_ns;

    // The window's delays increase from front to back, so the front is the minimum. A
    // new delay removes every larger delay received before it: those leave the window
    // sooner and can never be the minimum again.
    const int64_t delay_ns = host_ns - device_ns;
    while (!window_.empty() && window_.back().delay_ns >= delay_ns) {
      window_.pop_back();
    }
    window_.push_back({host_ns, delay_ns});
    while (window_.front().host_ns < host_ns - window_ns_) {
      window_.pop_front();
    }
    return device_ns + window_.front().delay_ns;
  }

  /**
   * @brief Smallest delay in the window, in nanoseconds, or 0 before the first sample
   */
  int64_t min_delay_ns() const { return window_.empty() ? 0 : window_.front().delay_ns; }

private:
  /// @brief One sample's receive time and delay
  struct Entry {
    int64_t host_ns;
    int64_t delay_ns;
  };

  /// @brief How long a sample's delay counts toward the minimum
  int64_t window_ns_;

  /// @brief Delays that can still become the minimum, increasing from front to back
  std::deque<Entry> window_;

  /// @brief Whether a sample has been added since construction
  bool has_last_device_ns_{false};

  /// @brief Device time of the latest sample, to detect a counter restart
  int64_t last_device_ns_{0};
};

}  // namespace trossen::data

#endif  // TROSSEN_SDK__DATA__MIN_DELAY_CLOCK_MAP_HPP
