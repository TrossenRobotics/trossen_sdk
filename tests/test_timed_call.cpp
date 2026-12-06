/**
 * @file test_timed_call.cpp
 * @brief Unit tests for TimedCall and the process exit helpers built on it
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "gtest/gtest.h"

#include "trossen_sdk/utils/app_utils.hpp"
#include "trossen_sdk/utils/log_capture.hpp"
#include "trossen_sdk/utils/timed_call.hpp"

using namespace std::chrono_literals;
using trossen::utils::abandoned_calls_running;
using trossen::utils::call_with_timeout;
using trossen::utils::TimedCall;

namespace {

// A gate a test thread waits on until the test opens it.
struct Gate {
  std::mutex mutex;
  std::condition_variable cv;
  bool open{false};
  void wait() {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [this] { return open; });
  }
  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      open = true;
    }
    cv.notify_all();
  }
};

bool wait_until_zero_abandoned(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (abandoned_calls_running() != 0) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

}  // namespace

TEST(TimedCallTest, ReturnsTrueWhenTheFunctionReturnsInTime) {
  std::atomic<bool> ran{false};
  EXPECT_TRUE(call_with_timeout([&ran] { ran = true; }, 1s));
  EXPECT_TRUE(ran);
  EXPECT_EQ(abandoned_calls_running(), 0u);
}

TEST(TimedCallTest, AnExceptionCountsAsReturning) {
  testing::internal::CaptureStderr();
  EXPECT_TRUE(call_with_timeout([] { throw std::runtime_error("boom"); }, 1s));
  EXPECT_NE(testing::internal::GetCapturedStderr().find("boom"), std::string::npos);
}

TEST(TimedCallTest, BlockedCallIsAbandonedAndKeepsItsCapturesAlive) {
  auto gate = std::make_shared<Gate>();
  auto object = std::make_shared<int>(42);
  std::weak_ptr<int> watch = object;
  std::atomic<int> seen{0};

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(call_with_timeout([gate, object, &seen] {
    gate->wait();
    seen = *object;
  }, 200ms));
  const double waited =
    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  EXPECT_GE(waited, 0.19);
  EXPECT_LT(waited, 1.0);
  EXPECT_EQ(abandoned_calls_running(), 1u);

  // The caller's reference goes; the abandoned thread's copy keeps the object alive.
  object.reset();
  EXPECT_FALSE(watch.expired());

  gate->release();
  ASSERT_TRUE(wait_until_zero_abandoned(2000ms));
  EXPECT_EQ(seen.load(), 42);
  // The captures are released before the call counts as returned.
  EXPECT_TRUE(watch.expired());
}

TEST(TimedCallTest, WaitUntilSharesOneDeadline) {
  auto gate = std::make_shared<Gate>();
  {
    TimedCall quick([] {});
    TimedCall blocked([gate] { gate->wait(); });
    const auto deadline = std::chrono::steady_clock::now() + 200ms;
    EXPECT_TRUE(quick.wait_until(deadline));
    EXPECT_FALSE(blocked.wait_until(deadline));
    EXPECT_LT(std::chrono::steady_clock::now() - deadline, 100ms);
  }
  EXPECT_EQ(abandoned_calls_running(), 1u);
  gate->release();
  EXPECT_TRUE(wait_until_zero_abandoned(2000ms));
}

class ProcessExitDeathTest : public ::testing::Test {
protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
};

// A static object whose destructor never returns, like a driver's teardown waiting on a
// thread that is blocked forever.
struct BlocksInDestructor {
  ~BlocksInDestructor() {
    while (true) std::this_thread::sleep_for(1s);
  }
};

TEST_F(ProcessExitDeathTest, TimerEndsAProcessWhoseStaticTeardownBlocks) {
  EXPECT_EXIT({
    static BlocksInDestructor blocker;
    trossen::utils::exit_after_timeout(300ms, 7);
    std::exit(0);
  }, testing::ExitedWithCode(7), "teardown still running 0.3 s");
}

TEST_F(ProcessExitDeathTest, ExitWithoutTeardownSkipsBlockingDestructorsAndKeepsTheLog) {
  // The death test's child runs this test body again in a new process, so the name cannot
  // depend on the process id.
  const auto log = std::filesystem::temp_directory_path() / "trossen_timed_call_exit_test.log";
  std::filesystem::remove(log);
  EXPECT_EXIT({
    trossen::utils::LogCapture::instance().install(log);
    static BlocksInDestructor blocker;
    // A thread blocked forever, as in a driver call that never returns.
    std::thread([] { while (true) std::this_thread::sleep_for(1s); }).detach();
    std::printf("last line before exit\n");
    trossen::utils::exit_without_teardown(5);
  }, testing::ExitedWithCode(5), "");
  std::ifstream in(log);
  std::stringstream text;
  text << in.rdbuf();
  EXPECT_NE(text.str().find("last line before exit"), std::string::npos) << text.str();
  std::filesystem::remove(log);
}
