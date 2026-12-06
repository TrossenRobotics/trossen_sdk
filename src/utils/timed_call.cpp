/**
 * @file timed_call.cpp
 * @brief Implementation of TimedCall.
 */

#include "trossen_sdk/utils/timed_call.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <utility>

namespace trossen::utils {

namespace {

// Trivially destructible, so a detached thread can still update it while the process runs
// static destructors.
std::atomic<std::size_t> g_abandoned_calls{0};

}  // namespace

struct TimedCall::State {
  std::mutex mutex;
  std::condition_variable cv;
  /// The function has returned and its captures are released
  bool done{false};
  /// The TimedCall was destroyed before done; the thread is detached and counted
  bool abandoned{false};
};

TimedCall::TimedCall(std::function<void()> fn)
: state_(std::make_shared<State>())
{
  thread_ = std::thread([state = state_](std::function<void()> f) {
    try {
      f();
    } catch (const std::exception& e) {
      std::cerr << std::string("[TimedCall] function threw: ") + e.what() + "\n" << std::flush;
    } catch (...) {
      std::cerr << "[TimedCall] function threw (unknown type)\n" << std::flush;
    }
    // The captures' destructors can themselves call into a driver (the last reference to a
    // camera closes it), so they run before the call counts as returned.
    f = nullptr;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->done = true;
    if (state->abandoned) g_abandoned_calls.fetch_sub(1);
    state->cv.notify_all();
  }, std::move(fn));
}

TimedCall::~TimedCall() {
  if (!thread_.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->done) {
      state_->abandoned = true;
      g_abandoned_calls.fetch_add(1);
      thread_.detach();
      return;
    }
  }
  // The function has returned; the thread only has to release its lock and exit.
  thread_.join();
}

bool TimedCall::wait_until(std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lock(state_->mutex);
  return state_->cv.wait_until(lock, deadline, [this] { return state_->done; });
}

bool TimedCall::wait_for(std::chrono::duration<double> timeout) {
  return wait_until(
    std::chrono::steady_clock::now() +
    std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
}

bool call_with_timeout(std::function<void()> fn, std::chrono::duration<double> timeout) {
  TimedCall call(std::move(fn));
  return call.wait_for(timeout);
}

std::size_t abandoned_calls_running() {
  return g_abandoned_calls.load();
}

}  // namespace trossen::utils
