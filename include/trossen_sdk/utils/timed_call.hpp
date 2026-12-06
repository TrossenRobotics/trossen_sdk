/**
 * @file timed_call.hpp
 * @brief Runs a function on its own thread so the caller can stop waiting for it.
 */

#ifndef TROSSEN_SDK__UTILS__TIMED_CALL_HPP_
#define TROSSEN_SDK__UTILS__TIMED_CALL_HPP_

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>

namespace trossen::utils {

/**
 * @brief Runs a function on a new thread that the caller waits for with a deadline.
 *
 * For calls into drivers that can block without end, such as a camera SDK whose grab() never
 * returns once the camera has failed. The thread owns the function and everything it
 * captured, so objects the function holds by shared_ptr stay alive until it returns, even if
 * the caller has moved on and released its own references.
 *
 * Destroying a TimedCall whose function has returned joins the thread. Destroying one whose
 * function is still running detaches the thread: it keeps running until the function
 * returns, and abandoned_calls_running() counts it until then.
 */
class TimedCall {
public:
  /**
   * @brief Start @p fn on a new thread
   *
   * @param fn Function to run. An exception it throws is caught and printed to stderr.
   */
  explicit TimedCall(std::function<void()> fn);

  /// @brief Joins the thread if the function has returned, otherwise detaches it
  ~TimedCall();

  TimedCall(const TimedCall&) = delete;
  TimedCall& operator=(const TimedCall&) = delete;
  TimedCall(TimedCall&&) = default;
  TimedCall& operator=(TimedCall&&) = delete;

  /**
   * @brief Wait until the function has returned or @p deadline has passed
   *
   * @param deadline Latest time to wait until
   * @return true if the function has returned, with its captures released
   */
  bool wait_until(std::chrono::steady_clock::time_point deadline);

  /**
   * @brief Wait until the function has returned or @p timeout has passed
   *
   * @param timeout Longest time to wait
   * @return true if the function has returned, with its captures released
   */
  bool wait_for(std::chrono::duration<double> timeout);

private:
  struct State;
  std::shared_ptr<State> state_;
  std::thread thread_;
};

/**
 * @brief Run @p fn on its own thread and wait up to @p timeout for it to return
 *
 * @param fn Function to run
 * @param timeout Longest time to wait
 * @return true if @p fn returned in time; false if it is still running on a detached thread
 */
bool call_with_timeout(std::function<void()> fn, std::chrono::duration<double> timeout);

/**
 * @brief Number of TimedCall threads that were detached and whose function has not returned
 *
 * A process with such a thread should not run static destructors at exit: the thread is
 * still inside the library that those destructors tear down. See exit_without_teardown().
 */
std::size_t abandoned_calls_running();

}  // namespace trossen::utils

#endif  // TROSSEN_SDK__UTILS__TIMED_CALL_HPP_
