/**
 * @file test_min_delay_clock_map.cpp
 * @brief Unit tests for MinDelayClockMap
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "trossen_sdk/data/min_delay_clock_map.hpp"

using trossen::data::MinDelayClockMap;

namespace {

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kWindow = 2'000 * kMs;
/// Host realtime minus device time with no delay at all
constexpr int64_t kOffset = 1'765'000'000'000'000'000;

}  // namespace

TEST(MinDelayClockMap, FirstSampleMapsToItsReceiveTime) {
  MinDelayClockMap map(kWindow);
  EXPECT_EQ(map.map(5 * kMs, kOffset + 8 * kMs), kOffset + 8 * kMs);
  EXPECT_EQ(map.min_delay_ns(), kOffset + 3 * kMs);
}

TEST(MinDelayClockMap, UsesSmallestDelaySoFarAndNeverMapsAfterReceive) {
  MinDelayClockMap map(kWindow);
  const std::vector<int64_t> delays_ms = {3, 1, 4, 2, 5, 1, 3};
  int64_t device = 0;
  int64_t smallest = delays_ms.front();
  for (int64_t d : delays_ms) {
    device += 8 * kMs;
    const int64_t host = kOffset + device + d * kMs;
    smallest = std::min(smallest, d);
    const int64_t mapped = map.map(device, host);
    EXPECT_EQ(mapped, kOffset + device + smallest * kMs);
    EXPECT_LE(mapped, host);
  }
}

TEST(MinDelayClockMap, SmallDelayLeavesTheWindowAfterItsLength) {
  MinDelayClockMap map(kWindow);
  map.map(0, kOffset + 1 * kMs);
  // Later samples all wait 4 ms; the 1 ms sample counts until it is 2 s old.
  EXPECT_EQ(map.map(1'000 * kMs, kOffset + 1'004 * kMs), kOffset + 1'001 * kMs);
  EXPECT_EQ(map.map(2'000 * kMs, kOffset + 2'001 * kMs), kOffset + 2'001 * kMs);
  EXPECT_EQ(map.map(2'010 * kMs, kOffset + 2'014 * kMs), kOffset + 2'011 * kMs);
  EXPECT_EQ(map.map(4'100 * kMs, kOffset + 4'104 * kMs), kOffset + 4'104 * kMs);
}

TEST(MinDelayClockMap, CounterRestartClearsTheWindow) {
  MinDelayClockMap map(kWindow);
  map.map(500 * kMs, kOffset + 501 * kMs);
  // The device restarts its count at 10 ms; the old delays no longer apply.
  const int64_t host = kOffset + 600 * kMs;
  EXPECT_EQ(map.map(10 * kMs, host), host);
  EXPECT_EQ(map.min_delay_ns(), host - 10 * kMs);
}

TEST(MinDelayClockMap, RepeatedSampleKeepsTheWindow) {
  MinDelayClockMap map(kWindow);
  map.map(100 * kMs, kOffset + 101 * kMs);
  // The same controller output read again 8 ms later maps to the same time.
  EXPECT_EQ(map.map(100 * kMs, kOffset + 109 * kMs), kOffset + 101 * kMs);
}

TEST(MinDelayClockMap, FollowsAHostClockRateChange) {
  MinDelayClockMap map(kWindow);
  // The host clock runs 500 ppm fast for 20 s, as chrony does at its slew limit. Each
  // sample waits 1 ms, or 0.2 ms on every tenth read.
  int64_t host_drift = 0;
  for (int64_t i = 0; i < 2'500; ++i) {
    const int64_t device = i * 8 * kMs;
    host_drift = device / 2'000;
    const int64_t wait = (i % 10 == 0) ? kMs / 5 : kMs;
    const int64_t host = kOffset + device + host_drift + wait;
    const int64_t mapped = map.map(device, host);
    EXPECT_LE(mapped, host);
    if (i >= 10) {
      // Off from the true sample time on the host clock by at most the drift over the
      // window plus the spread of waits.
      const int64_t truth = kOffset + device + host_drift;
      EXPECT_LE(std::abs(mapped - truth), 2 * kMs);
    }
  }
}
