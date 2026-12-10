/**
 * @file session_manager.cpp
 * @brief Implementation of Session Manager
 */

#include <algorithm>
#include <cmath>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "trossen_sdk/data/timestamp.hpp"
#include "trossen_sdk/hw/hardware_component.hpp"
#include "trossen_sdk/hw/teleop/teleop_controller.hpp"
#include "trossen_sdk/io/backend_registry.hpp"
#include "trossen_sdk/runtime/session_manager.hpp"
#include "trossen_sdk/utils/app_utils.hpp"
#include "trossen_sdk/utils/keyboard_input_utils.hpp"
#include "trossen_sdk/utils/timed_call.hpp"

namespace trossen::runtime {

namespace {

// Shared fan-out used by both the push-producer and polled-producer emit lambdas so the
// per-record path stays in lockstep across them. Every record is counted by stream id for
// the rate report.
void fan_out_record_(
  io::Sink* sink,
  StreamRates* rates,
  const std::vector<std::shared_ptr<observer::ObserverBase>>& observers,
  std::shared_ptr<data::RecordBase> rec)
{
  if (!rec) return;
  rates->count(rec->id);
  if (observers.empty()) {
    sink->enqueue(std::move(rec));
    return;
  }
  sink->enqueue(rec);
  for (const auto& obs : observers) {
    obs->offer(rec);
  }
}

}  // namespace

SessionManager::SessionManager(){
  // This allows us to access the global configuration for the Session Manager
  // without passing it explicitly.

  cfg_ = trossen::configuration::GlobalConfig::instance()
           .get_as<trossen::configuration::SessionManagerConfig>(
             "session_manager");

  if (!cfg_) {
        std::cerr << "Session Manager config not found!" << std::endl;
        return;
  }
  std::cout << "================= Session Manager Config =================" << std::endl;
  if (cfg_->max_duration.has_value()) {
    std::cout << "Max Duration: " << cfg_->max_duration->count() << " seconds" << std::endl;
  } else {
    std::cout << "Max Duration: unlimited" << std::endl;
  }
  if (cfg_->max_episodes.has_value()) {
    std::cout << "Max Episodes: " << cfg_->max_episodes.value() << std::endl;
  } else {
    std::cout << "Max Episodes: unlimited" << std::endl;
  }
  if (cfg_->backend_type != "") {
    std::cout << "Backend Type: " << cfg_->backend_type << std::endl;
  } else {
    std::cout << "Backend Type: (none)" << std::endl;
  }
  std::cout << "==========================================================" << std::endl;
}

SessionManager::~SessionManager() {
  // Release the attached session-control source before tearing down the
  // rest of the manager so its reader thread stops firing callbacks
  // into a half-destructed object.
  detach_session_control();

  // Ensure monitoring threads are stopped
  monitoring_active_ = false;
  if (monitor_thread_.joinable()) {
    monitor_thread_.join();
  }

  async_monitoring_active_ = false;
  if (async_monitor_thread_.joinable()) {
    async_monitor_thread_.join();
  }

  shutdown();
}

void SessionManager::attach_session_control(
  std::shared_ptr<hw::session_control::SessionControlCapable> source)
{
  if (!source) {
    throw std::invalid_argument("attach_session_control: source must not be null");
  }
  if (session_control_) {
    throw std::runtime_error(
      "attach_session_control: a session-control source is already attached. "
      "Call detach_session_control() first.");
  }

  // Reset the event channel so a stale event from a previous attach
  // does not fire spuriously on the next loop tick.
  pending_event_.store(hw::session_control::SessionControlEvent::kNone);
  source_disconnected_.store(false);

  session_control_ = std::move(source);
  session_control_->set_callbacks(
    [this](hw::session_control::SessionControlEvent ev) { on_source_event(ev); },
    [this]() { on_source_disconnect(); });
  session_control_->start();
}

void SessionManager::detach_session_control() {
  if (!session_control_) return;
  // Stop first so no further callbacks fire into the mutex we are about
  // to touch.
  session_control_->stop();
  session_control_.reset();
  pending_event_.store(hw::session_control::SessionControlEvent::kNone);
  source_disconnected_.store(false);
}

void SessionManager::on_source_event(hw::session_control::SessionControlEvent ev) {
  // Coalesce: the last intent wins. Queueing human button presses
  // across slow loop iterations causes confusing cascades (start →
  // immediate stop-early → start again).
  pending_event_.store(ev);

  // Wake both condvars. The recording loop waits on `event_cv_`; the
  // reset loop waits on `reset_cv_` for backward compatibility with
  // `signal_reset_complete()`.
  event_cv_.notify_all();
  reset_cv_.notify_all();
}

void SessionManager::on_source_disconnect() {
  source_disconnected_.store(true);
  event_cv_.notify_all();
  reset_cv_.notify_all();
}

UserAction SessionManager::stop_discarding_partial() {
  // The session-control source disconnected, so nobody chose where the episode
  // ends: throw the fragment away. Discarding also ends the episode, so a caller
  // that still does `if (is_episode_active()) stop_episode();` finds nothing to
  // do.
  if (is_episode_active()) {
    std::cout << "\n[session] session control lost mid-episode; discarding the "
                 "partial recording." << std::endl;
    discard_current_episode();
  }
  return UserAction::kStop;
}

UserAction SessionManager::interpret_event(
  hw::session_control::SessionControlEvent ev,
  Phase phase)
{
  using Event = hw::session_control::SessionControlEvent;

  switch (ev) {
    case Event::kStopSession:
      return UserAction::kStop;

    case Event::kRerecord:
      // In both RECORDING and RESETTING the caller handles the discard
      // (current vs. last); SessionManager only reports the intent.
      rerecord_requested_.store(true);
      return UserAction::kReRecord;

    case Event::kStart:
      // "Advance" — concrete meaning depends on phase.
      if (phase == Phase::kResetting) {
        reset_signaled_.store(true);
      }
      return UserAction::kContinue;

    case Event::kStopEarly:
      // Stop current recording; in RESETTING this is a no-op intent and
      // we treat it as continue so the reset wait doesn't break oddly.
      return UserAction::kContinue;

    case Event::kNone:
    default:
      return UserAction::kContinue;
  }
}

void SessionManager::shutdown() {
  // The session-control reader polls hardware that stop_teleop() below may release
  // (a passive leader's end_teleop() drops its driver), so it stops first.
  detach_session_control();

  // stop_episode() runs first so episode-ended callbacks fire against a still-non-
  // terminal SessionManager; shutdown_called_ latches afterwards and gates start_episode().
  stop_episode();
  shutdown_called_ = true;

  // Observers stop here, not at episode boundaries. Producers have already stopped
  // emitting via stop_episode(); an abandoned producer's emit callback drops its records,
  // and an offer() that still lands returns early once the observer is stopped.
  for (auto& obs : observers_) {
    if (obs) {
      obs->stop();
    }
  }

  // Fire pre-shutdown callbacks once, after recording has stopped.
  // Useful for returning hardware to safe positions while post-processing runs.
  if (!shutdown_callbacks_fired_) {
    shutdown_callbacks_fired_ = true;

    // SDK-driven shutdown safing: stop each teleop mirror and return its hardware to
    // rest before user pre-shutdown callbacks run.
    for (auto& ctrl : teleop_controllers_) ctrl->stop_teleop();

    for (const auto& cb : pre_shutdown_cbs_) {
      try {
        cb();
      } catch (const std::exception& e) {
        std::cerr << "Pre-shutdown callback error: " << e.what() << std::endl;
      }
    }
  }
}

void SessionManager::add_producer(
  std::shared_ptr<hw::PolledProducer> producer,
  std::chrono::milliseconds poll_period,
  const Scheduler::TaskOptions& opts)
{
  if (!producer) {
    throw std::invalid_argument("Cannot add null producer");
  }

  if (episode_active_) {
    throw std::runtime_error(
      "Cannot add producers while episode is active. Add before start_episode().");
  }

  producer_tasks_.push_back(
    ProducerTask{
      .producer = std::move(producer),
      .period = poll_period,
      .opts = opts
    });
}

void SessionManager::add_push_producer(std::shared_ptr<hw::PushProducer> producer) {
  if (!producer) {
    throw std::invalid_argument("Cannot add null push producer");
  }

  if (episode_active_) {
    throw std::runtime_error(
      "Cannot add push producers while episode is active. Add before start_episode().");
  }

  const auto meta = producer->metadata();
  std::string name = meta && !meta->id.empty() ?
    meta->id : "push producer " + std::to_string(push_producer_entries_.size());
  push_producer_entries_.push_back(
    PushProducerEntry{.producer = std::move(producer), .name = std::move(name)});
}

void SessionManager::add_teleop(std::shared_ptr<hw::teleop::TeleopController> controller) {
  if (!controller) {
    throw std::invalid_argument("Cannot add null teleop controller");
  }

  if (episode_active_) {
    throw std::runtime_error(
      "Cannot add teleop controllers while episode is active. Add before start_episode().");
  }

  teleop_controllers_.push_back(std::move(controller));
}

std::vector<std::shared_ptr<hw::HardwareComponent>>
SessionManager::collect_lifecycle_components_() const {
  // A component may back multiple producers, so deduplicate by identity to invoke
  // each component's hooks exactly once. Skip nulls (hardware-less producers such as
  // mocks) and components that did not opt in (is_episode_lifecycle_enabled()
  // defaults to false).
  std::vector<std::shared_ptr<hw::HardwareComponent>> components;
  std::unordered_set<hw::HardwareComponent*> seen;

  auto consider = [&](const std::shared_ptr<hw::HardwareComponent>& c) {
    if (!c) return;                                    // hardware-less producer (e.g. mock)
    if (!c->is_episode_lifecycle_enabled()) return;    // opted out (the default)
    if (!seen.insert(c.get()).second) return;          // already collected (dedup by identity)
    components.push_back(c);
  };

  for (const auto& pt : producer_tasks_) {
    consider(pt.producer ? pt.producer->hardware() : nullptr);
  }
  for (const auto& ppe : push_producer_entries_) {
    consider(ppe.producer ? ppe.producer->hardware() : nullptr);
  }
  return components;
}

void SessionManager::add_observer(std::shared_ptr<observer::ObserverBase> observer) {
  if (!observer) {
    throw std::invalid_argument("Cannot add null observer");
  }
  if (observers_started_) {
    throw std::runtime_error(
      "Cannot add observers after the first start_episode(). Register all observers "
      "before starting the first episode.");
  }
  observers_.push_back(std::move(observer));
}

bool SessionManager::start_episode() {
  if (shutdown_called_) {
    std::cerr << "SessionManager::start_episode() refused: shutdown() has been called; "
              << "SessionManager is terminal." << std::endl;
    return false;
  }
  // Guard: already active
  if (episode_active_) {
    std::cerr << "Episode already active. Call stop_episode() first." << std::endl;
    return false;
  }
  // An abandoned producer's stop() is still running, so it cannot be started again, and an
  // episode without it would silently lack its streams.
  for (const auto& ppe : push_producer_entries_) {
    if (ppe.abandoned) {
      std::cerr << "SessionManager::start_episode() refused: push producer '" << ppe.name
                << "' did not stop at the end of an earlier episode; restart the process to "
                << "record again." << std::endl;
      return false;
    }
  }
  // Make sure stats_emitted_ is reset for new episode
  stats_emitted_.store(false);

  // Start a timer to measure pre-processing duration
  auto prep_start_time = std::chrono::steady_clock::now();

  ProducerMetadataList producer_metadata;

  // Fetch Metadata from producers as a vector of the base class
  for (const auto& pt : producer_tasks_) {
    // Dynamic cast to PolledProducer to access metadata()
    if (auto polled_producer = std::dynamic_pointer_cast<hw::PolledProducer>(pt.producer)) {
      producer_metadata.push_back(polled_producer->metadata());
    }
  }

  // Collect metadata from push producers
  for (const auto& ppe : push_producer_entries_) {
    auto meta = ppe.producer->metadata();
    if (meta) {
      producer_metadata.push_back(meta);
    }
  }

  // Create backend
  try {
    current_backend_ = create_backend(producer_metadata);
  } catch (const std::exception& e) {
    std::cerr << "Backend creation failed: " << e.what() << std::endl;
    return false;
  }

  next_episode_index_ = current_backend_->scan_existing_episodes();

  if (next_episode_index_ > 0) {
    std::cout << "Found " << next_episode_index_ << " existing episode(s). "
              << "Next episode index: " << next_episode_index_ << std::endl;
  }

  current_backend_->set_episode_index(next_episode_index_);

  // Check max_episodes limit
  //
  // TODO(lukeschmitt-tr): This "end of recording" check could be moved elsewhere - right now it
  // will stop recording on episode N+1 start attempt
  if (cfg_->max_episodes.has_value() && next_episode_index_ >= cfg_->max_episodes.value()) {
    std::cout << "Already has " << next_episode_index_ << "/"
              << cfg_->max_episodes.value() << " episodes. Collection complete." << std::endl;
    return false;
  }

  // Open backend
  if (!current_backend_->open()) {
    std::cerr << "Failed to open backend" << std::endl;
    current_backend_.reset();
    return false;
  }

  // Capture the concrete output path now, while the backend is alive. The backend is
  // reset during teardown before final stats are built, so we snapshot it here for
  // reporting (episode filenames are non-deterministic, so callers cannot reconstruct it).
  // Guard the write with episode_mutex_: start_episode() otherwise runs lock-free, and a
  // concurrent stats() reads this std::string member under the lock -- an unsynchronized
  // write would be a data race (UB), unlike the trivially-copyable counters nearby.
  {
    std::lock_guard<std::mutex> path_lock(episode_mutex_);
    current_episode_path_ = current_backend_->current_output_path();
  }

  // Create sink with the backend
  current_sink_ = std::make_shared<io::Sink>(current_backend_);
  current_sink_->start();

  // Capture initial record count for this episode (for stats delta calculation)
  episode_start_record_count_ = current_sink_->processed_count();

  // Lazy-start observers on the first episode. Failed observers are marked dead and
  // skipped from the fan-out snapshot; the session continues without them.
  if (!observers_started_) {
    observers_started_ = true;
    for (auto& obs : observers_) {
      if (!obs->start()) {
        std::cerr << "Observer '" << obs->name()
                  << "' failed to start; continuing session without it." << std::endl;
      }
    }
  }

  // Helper to tear down push producers, sink, and backend on early abort. The file
  // the backend opened already holds the push producers' first records (cameras, IMU),
  // so it is deleted: an episode that never started is not saved into the dataset.
  auto cleanup_and_abort = [&]() -> bool {
    stop_push_producers_();
    current_sink_->stop();
    current_sink_.reset();
    current_backend_->discard_episode();
    current_backend_.reset();
    {
      std::lock_guard<std::mutex> path_lock(episode_mutex_);
      current_episode_path_.clear();
    }
    return false;
  };

  // Snapshot of healthy observers for the per-record fan-out. Stopped observers
  // (clean stop or failed start) are filtered out so the emit lambdas never
  // dispatch into them.
  std::vector<std::shared_ptr<observer::ObserverBase>> observers_snapshot;
  observers_snapshot.reserve(observers_.size());
  for (const auto& obs : observers_) {
    if (obs && !obs->is_stopped()) {
      observers_snapshot.push_back(obs);
    }
  }

  // Fan out the episode-started hook to every running observer BEFORE any producer
  // (push or scheduled) is started, so the hook can reset per-episode state (e.g.
  // RerunObserver clearing entity trees) without racing the first record. Filters on
  // is_running() rather than reusing observers_snapshot's !is_stopped() filter because
  // the hook contract is "fired on observers that are currently running".
  // start_episode() does not hold episode_mutex_, so this is naturally outside the
  // lock - same contract as on_episode_ended below (see teardown_episode comment).
  // Note: if push-producer startup below fails and triggers cleanup_and_abort(), this
  // observer-side "started" hook will have fired without a matching "ended". Treated
  // as acceptable: producer failures are rare and surface their own diagnostics, and
  // observers' per-episode reset is idempotent against the next successful start.
  const uint32_t started_episode_index = next_episode_index_;
  for (const auto& obs : observers_) {
    if (obs && obs->is_running()) {
      obs->on_episode_started(started_episode_index);
    }
  }

  // Start push producers (own threads, emit into current sink)
  // Capture shared_ptr to ensure Sink lifetime outlives any in-flight emit callbacks
  std::shared_ptr<io::Sink> sink_shared = current_sink_;
  // Counts left from the previous episode's last report window would inflate this
  // episode's first rates, and its frame times would date this episode's camera stalls.
  stream_rates_->reset();
  for (auto& ppe : push_producer_entries_) {
    ppe.emitting = std::make_shared<std::atomic<bool>>(true);
    bool started = ppe.producer->start(
      [sink_shared, rates = stream_rates_, observers_snapshot, emitting = ppe.emitting](
        std::shared_ptr<data::RecordBase> rec) {
        if (!emitting->load(std::memory_order_acquire)) return;
        fan_out_record_(sink_shared.get(), rates.get(), observers_snapshot, std::move(rec));
      });
    if (!started) {
      std::cerr << "Failed to start push producer; aborting episode startup." << std::endl;
      return cleanup_and_abort();
    }
  }

  // Invoke pre-episode callbacks (after sink ready, before scheduler)
  for (const auto& cb : pre_episode_cbs_) {
    try {
      if (!cb()) {
        std::cerr << "Pre-episode callback returned false; aborting episode." << std::endl;
        return cleanup_and_abort();
      }
    } catch (const std::exception& e) {
      std::cerr << "Pre-episode callback threw: " << e.what()
                << "; aborting episode." << std::endl;
      return cleanup_and_abort();
    }
  }

  // SDK-driven per-episode preparation (runs after user pre-episode callbacks, so it
  // is skipped if the episode was aborted above). Pause teleop mirrors so staging
  // cannot fight the control loop, run each opted-in component's pre-episode hook
  // (e.g. arms re-home to their staged pose), then re-arm teleop modes before the
  // mirror restarts at episode start.
  for (auto& ctrl : teleop_controllers_) ctrl->pause_teleop();
  // Run the components' pre-episode hooks in parallel. Each drives independent
  // hardware (its own arm/driver), and staging is a blocking point-to-point move, so
  // running them concurrently bounds the episode-boundary wait by the slowest component
  // instead of the sum. A hook can throw (e.g. an arm's stage() on a comms/limit fault);
  // get() rethrows the first such failure, and the remaining async futures still join in
  // the vector's destructor as the stack unwinds, so no staging thread is orphaned. Treat
  // a staging failure like any other start_episode() failure: log and cleanly abort.
  try {
    std::vector<std::future<void>> staging;
    for (auto& comp : collect_lifecycle_components_()) {
      staging.push_back(std::async(std::launch::async, [comp]() { comp->on_pre_episode(); }));
    }
    for (auto& f : staging) f.get();
  } catch (const std::exception& e) {
    std::cerr << "Per-episode staging hook threw: " << e.what()
              << "; aborting episode." << std::endl;
    return cleanup_and_abort();
  }
  for (auto& ctrl : teleop_controllers_) ctrl->prepare_teleop();

  // Create and configure scheduler
  scheduler_ = std::make_unique<Scheduler>();
  // TODO(lukeschmitt-tr): Expose Scheduler::Config in SessionConfig if needed

  // Register producer tasks with scheduler
  for (const auto& pt : producer_tasks_) {
    // Capture raw pointer to sink (safe: sink lifetime managed by Session Manager)
    auto* sink_ptr = current_sink_.get();

    // The outer lambda owns observers_snapshot by value (its lifetime spans the task);
    // the inner lambda captures it by reference since poll() invokes emit synchronously
    // and never stores it, avoiding a per-tick vector copy.
    // An exception leaving a scheduler thread would end the process and leave the open
    // episode without a footer; it is latched instead, and hardware_faulted_() stops the
    // session and saves the episode.
    scheduler_->add_task(pt.period,
      [this, producer = pt.producer, sink_ptr, rates = stream_rates_, observers_snapshot]() {
        try {
          producer->poll(
            [sink_ptr, &rates, &observers_snapshot](std::shared_ptr<data::RecordBase> rec) {
              fan_out_record_(sink_ptr, rates.get(), observers_snapshot, std::move(rec));
            });
        } catch (const std::exception& e) {
          const auto meta = producer->metadata();
          latch_producer_fault_(meta ? meta->id : std::string{"unknown"}, e.what());
        }
      }, pt.opts);
  }

  // Start scheduler (begins polling producers)
  scheduler_->start();

  // Mark active and record start time
  episode_active_ = true;
  episode_start_time_ = std::chrono::steady_clock::now();

  // Reset auto-stop flag for this episode
  {
    std::lock_guard<std::mutex> lock(auto_stop_mutex_);
    auto_stop_triggered_ = false;
  }

  // Start duration monitoring thread if max_duration is set
  if (cfg_->max_duration.has_value()) {
    // Ensure any previous monitoring thread is fully cleaned up
    if (monitor_thread_.joinable()) {
      monitoring_active_ = false;
      monitor_thread_.join();
    }

    monitoring_active_ = true;
    monitor_thread_ = std::thread([this]() { monitor_duration(); });
  }
  // Measure and report pre-processing duration
  auto prep_end_time = std::chrono::steady_clock::now();
  preprocessing_duration_s_ =
    std::chrono::duration<double>(prep_end_time - prep_start_time).count();
  std::cout << "Episode " << next_episode_index_ << " started." << std::endl;

  // SDK-driven episode start: bring teleop mirrors up now that recording is live, and
  // notify components that the episode has started.
  for (auto& ctrl : teleop_controllers_) ctrl->teleop();
  for (auto& comp : collect_lifecycle_components_()) comp->on_episode_started();

  // Invoke episode-started callbacks
  for (const auto& cb : episode_started_cbs_) {
    try {
      cb();
    } catch (const std::exception& e) {
      std::cerr << "Episode-started callback error: " << e.what() << std::endl;
    }
  }

  return true;
}

void SessionManager::stop_episode() {
  teardown_episode(false);
}

void SessionManager::discard_current_episode() {
  teardown_episode(true);
}

void SessionManager::teardown_episode(bool discard) {
  // Start timer to measure shutdown duration
  auto shutdown_start_time = std::chrono::steady_clock::now();

  // Signal monitoring thread to stop (if any)
  monitoring_active_ = false;

  // Join monitoring thread before acquiring lock (avoid deadlock)
  // But don't try to join if we're being called FROM the monitoring thread
  if (monitor_thread_.joinable() &&
      std::this_thread::get_id() != monitor_thread_.get_id()) {
    monitor_thread_.join();
  }

  // Now safely acquire lock and do cleanup. We use unique_lock (not lock_guard) so we
  // can release the mutex before dispatching on_episode_ended callbacks below - those
  // callbacks routinely want to call observer_stats() / stats(), both of which re-acquire
  // episode_mutex_ via lock_guard. std::mutex is non-recursive, so dispatching callbacks
  // while still holding the lock would deadlock on the first such accessor call.
  std::unique_lock<std::mutex> lock(episode_mutex_);

  if (!episode_active_) {
    return;  // no-op if not active
  }

  // A discard deletes the episode whether or not it failed.
  std::optional<EpisodeFailure> failure = std::exchange(episode_failure_, std::nullopt);
  if (discard) failure.reset();

  if (discard) {
    std::cout << "Discarding episode " << next_episode_index_ << "..." << std::endl;
  } else if (failure) {
    std::cout << "Stopping failed episode " << next_episode_index_ << "..." << std::endl;
  } else {
    std::cout << "Stopping episode " << next_episode_index_ << "..." << std::endl;
  }

  // Stop push producers first (they push to the sink; must stop before draining)
  stop_push_producers_();

  // Stop scheduler - prevent new records from being generated
  if (scheduler_) {
    scheduler_->stop();
    scheduler_.reset();
  }

  // Sink::stop() closes the backend, so the backend learns of a failure before it.
  bool backend_sets_failures_apart = false;
  if (failure && current_backend_) {
    backend_sets_failures_apart = current_backend_->fail_episode(failure->result);
  }

  // Stop sink - drain queue and write all pending records
  if (current_sink_) {
    current_sink_->stop();
    if (!discard) {
      final_records_written_ = current_sink_->processed_count() - episode_start_record_count_;
    }
    current_sink_.reset();
  } else if (!discard) {
    final_records_written_ = 0;
  }

  // Backend: finalize or discard
  std::string failed_episode_path;
  if (current_backend_) {
    if (discard) {
      current_backend_->discard_episode();
    } else {
      current_backend_->flush();
      current_backend_->close();
      if (failure) failed_episode_path = current_backend_->current_output_path();
    }
    current_backend_.reset();
  }

  episode_active_ = false;

  // Snapshot the per-episode lifecycle participants under the lock; their hooks run
  // after the lock is released (below) on both the discard and clean-stop paths, so we
  // never call into hardware while holding episode_mutex_.
  auto lifecycle_controllers = teleop_controllers_;
  auto lifecycle_components = collect_lifecycle_components_();

  if (discard) {
    // The episode's file was just deleted, so don't let stats() report a path that no
    // longer exists on disk. (Runs under episode_mutex_, held from the top of this fn.)
    current_episode_path_.clear();

    // Signal stats emitted so monitor_episode() can exit
    stats_emitted_.store(true);

    // Notify auto-stop waiters so they can observe the discard,
    // but don't set auto_stop_triggered_ -- this was a manual discard, not an auto-stop.
    auto_stop_cv_.notify_all();

    std::cout << "Episode " << next_episode_index_
              << " discarded. Will re-record at same index." << std::endl;

    // Run the episode-end lifecycle on discard too, so teleop and components are left
    // in the same between-episode state as a clean stop. No user episode-ended
    // callbacks fire here -- a discarded episode produced no data to report.
    lock.unlock();
    for (auto& ctrl : lifecycle_controllers) ctrl->reset_teleop();
    for (auto& comp : lifecycle_components) comp->on_episode_ended();
  } else if (failure) {
    ++total_episodes_failed_;
    // The backend reports the path it moved the file to; an unchanged path means the move
    // failed and the file is still among the dataset's episodes.
    const bool set_apart = backend_sets_failures_apart && !failed_episode_path.empty() &&
                           failed_episode_path != current_episode_path_;
    current_episode_path_ = failed_episode_path;

    // The index stays: the failed file is not counted by scan_existing_episodes(), so the
    // next episode takes the same index.
    const uint32_t failed_episode_index = next_episode_index_;

    // Signal stats emitted so monitor_episode() can exit, and wake auto-stop waiters
    // without reporting an auto-stop.
    stats_emitted_.store(true);
    auto_stop_cv_.notify_all();

    std::ostringstream line;
    line << "\n[session] episode " << failed_episode_index << " FAILED: " << failure->what << ".";
    if (set_apart) {
      line << " Kept as " << failed_episode_path << ", not part of the dataset.";
    } else if (backend_sets_failures_apart && !failed_episode_path.empty()) {
      line << " It could not be moved out of the dataset and is still saved as "
           << failed_episode_path << "; move it out by hand.";
    } else if (!failed_episode_path.empty()) {
      line << " The " << cfg_->backend_type << " backend keeps failed episodes in the dataset;"
           << " it is saved as " << failed_episode_path << ".";
    }
    std::cerr << line.str() << std::endl;

    // Observers saw this episode start, so they see it end. User episode-ended callbacks do
    // not fire: they report episodes of the dataset, and this one is not.
    auto observers_snapshot = observers_;
    lock.unlock();
    for (const auto& obs : observers_snapshot) {
      if (obs && obs->is_running()) {
        obs->on_episode_ended(failed_episode_index);
      }
    }
    for (auto& ctrl : lifecycle_controllers) ctrl->reset_teleop();
    for (auto& comp : lifecycle_components) comp->on_episode_ended();
  } else {
    ++total_episodes_completed_;

    // Snapshot the finished episode index before incrementing for use in callbacks
    uint32_t finished_episode_index = next_episode_index_;
    ++next_episode_index_;

    // Measure and report shutdown duration
    auto shutdown_end_time = std::chrono::steady_clock::now();
    postprocess_duration_s_ =
      std::chrono::duration<double>(shutdown_end_time - shutdown_start_time).count();
    std::cout << "\nEpisode stopped. Total completed: " << total_episodes_completed_
              << ", Next index: " << next_episode_index_ << std::endl;

    // Notify any threads waiting for auto-stop
    {
      std::lock_guard<std::mutex> cv_lock(auto_stop_mutex_);
      if (monitor_thread_.joinable() &&
          std::this_thread::get_id() == monitor_thread_.get_id()) {
        auto_stop_triggered_ = true;
      }
    }
    auto_stop_cv_.notify_all();

    // Compute final stats, correct episode index for callbacks
    Stats final_stats = stats_unlocked();
    final_stats.current_episode_index = finished_episode_index;

    // Snapshot the callback list and the observers list under the lock so concurrent
    // registration (on_episode_ended()) or shutdown cannot race with the dispatch
    // loops below.
    auto callbacks_snapshot = episode_ended_cbs_;
    auto observers_snapshot = observers_;

    // Release episode_mutex_ before dispatching callbacks. Callbacks must be free to
    // call back into the SessionManager (observer_stats, stats, etc.) without deadlock;
    // see the unique_lock comment at the top of this function.
    lock.unlock();

    // Fan out the episode-ended hook to every running observer before user callbacks
    // run, so user code (telemetry sidecar, summary print, etc.) sees observers that
    // have already finalised their per-episode state.
    for (const auto& obs : observers_snapshot) {
      if (obs && obs->is_running()) {
        obs->on_episode_ended(finished_episode_index);
      }
    }

    // SDK-driven episode end: put teleop mirrors into their between-episode reset
    // state and notify components that the episode has ended.
    for (auto& ctrl : lifecycle_controllers) ctrl->reset_teleop();
    for (auto& comp : lifecycle_components) comp->on_episode_ended();

    // Invoke episode-ended callbacks
    for (const auto& cb : callbacks_snapshot) {
      try {
        cb(final_stats);
      } catch (const std::exception& e) {
        std::cerr << "Episode-ended callback error: " << e.what() << std::endl;
      }
    }
  }
}

void SessionManager::stop_push_producers_() {
  const double timeout_s = cfg_->push_producer_stop_timeout;
  if (timeout_s <= 0.0) {
    for (const auto& ppe : push_producer_entries_) {
      if (!ppe.abandoned) ppe.producer->stop();
    }
    return;
  }

  // Each stop() runs on its own thread, so a producer blocked inside a driver call (a ZED
  // grab() on a failed camera can block indefinitely) holds up neither the others nor the
  // episode's close, and all of them together wait one timeout at most. Each thread holds a
  // reference to its producer, so an abandoned producer stays alive until its stop() returns.
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
      std::chrono::duration<double>(timeout_s));
  std::vector<std::pair<PushProducerEntry*, std::unique_ptr<utils::TimedCall>>> stops;
  for (auto& ppe : push_producer_entries_) {
    if (ppe.abandoned) continue;
    stops.emplace_back(&ppe, std::make_unique<utils::TimedCall>(
      [producer = ppe.producer]() { producer->stop(); }));
  }
  for (auto& [ppe, stop] : stops) {
    if (stop->wait_until(deadline)) continue;
    ppe->abandoned = true;
    if (ppe->emitting) ppe->emitting->store(false, std::memory_order_release);
    std::ostringstream line;
    line << "\n[session] push producer '" << ppe->name << "' did not stop within " << timeout_s
         << " s; leaving its thread running and closing the episode without it.\n";
    std::cerr << line.str() << std::flush;
  }
  // Destroying stops joins the threads whose stop() returned and detaches the others.
}

void SessionManager::discard_last_episode() {
  std::lock_guard<std::mutex> lock(episode_mutex_);

  if (next_episode_index_ == 0) {
    std::cerr << "No episodes to discard." << std::endl;
    return;
  }

  uint32_t discard_index = next_episode_index_ - 1;
  std::cout << "Discarding last episode " << discard_index << "..." << std::endl;

  // Create a temporary backend to perform the discard
  ProducerMetadataList producer_metadata;
  for (const auto& pt : producer_tasks_) {
    if (auto polled = std::dynamic_pointer_cast<hw::PolledProducer>(pt.producer)) {
      producer_metadata.push_back(polled->metadata());
    }
  }
  for (const auto& ppe : push_producer_entries_) {
    auto meta = ppe.producer->metadata();
    if (meta) {
      producer_metadata.push_back(meta);
    }
  }

  try {
    auto backend = create_backend(producer_metadata);
    backend->set_episode_index(discard_index);
    backend->discard_episode();
  } catch (const std::exception& e) {
    std::cerr << "Failed to discard episode " << discard_index
              << ": " << e.what() << std::endl;
    return;
  }

  // The discarded episode's file was deleted; mirror teardown_episode(discard=true) so
  // stats() never reports a path that no longer exists on disk.
  current_episode_path_.clear();

  --next_episode_index_;
  if (total_episodes_completed_ > 0) {
    --total_episodes_completed_;
  }

  std::cout << "Episode " << discard_index
            << " discarded. Will re-record at same index." << std::endl;
}

void SessionManager::request_rerecord() {
  rerecord_requested_.store(true);
}

bool SessionManager::is_episode_active() const {
  return episode_active_;
}

bool SessionManager::are_final_stats_emitted() const {
  return stats_emitted_.load();
}

bool SessionManager::wait_for_auto_stop(std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(auto_stop_mutex_);

  // If timeout is max (default), wait indefinitely
  if (timeout == std::chrono::milliseconds::max()) {
    auto_stop_cv_.wait(lock, [this]() {
      return auto_stop_triggered_.load() || !episode_active_;
    });
  } else {
    // Wait with timeout
    auto_stop_cv_.wait_for(lock, timeout, [this]() {
      return auto_stop_triggered_.load() || !episode_active_;
    });
  }

  // Return true only if auto-stop was triggered (not manual stop)
  bool was_auto_stopped = auto_stop_triggered_.load();

  // Reset the flag for next episode
  if (was_auto_stopped) {
    auto_stop_triggered_ = false;
  }

  return was_auto_stopped;
}

SessionManager::Stats SessionManager::stats_unlocked() const {
  Stats s;
  s.current_episode_index = next_episode_index_;
  s.current_episode_path = current_episode_path_;
  s.episode_active = episode_active_;

  if (episode_active_ || !stats_emitted_.load()) {
    auto now = std::chrono::steady_clock::now();
    s.elapsed = std::chrono::duration<double>(now - episode_start_time_);

    if (cfg_->max_duration.has_value()) {
      auto max_dur = cfg_->max_duration.value();
      if (s.elapsed < max_dur) {
        s.remaining = max_dur - s.elapsed;
      } else {
        s.remaining = std::chrono::duration<double>(0);
      }
    } else {
      s.remaining = std::nullopt;  // unlimited
    }

    // Compute records written to current episode as delta from start
    if (current_sink_) {
      uint64_t current_count = current_sink_->processed_count();
      s.records_written_current = current_count - episode_start_record_count_;
    } else {
      s.records_written_current = final_records_written_;
    }
    if (preprocessing_duration_s_ > 0.0) {
      s.preprocessing_duration_s = preprocessing_duration_s_;
    }
    if (postprocess_duration_s_ > 0.0) {
      s.postprocess_duration_s = postprocess_duration_s_;
    }
    if (!stats_emitted_.load() && !episode_active_) {
      s.recording_duration_s = s.elapsed.count() -
        (preprocessing_duration_s_ + postprocess_duration_s_);
      stats_emitted_.store(true);
    }
  } else {
    s.elapsed = std::chrono::duration<double>(0);
    s.remaining = std::nullopt;
    s.records_written_current = 0;
  }

  s.total_episodes_completed = total_episodes_completed_;
  s.total_episodes_failed = total_episodes_failed_;
  return s;
}

SessionManager::Stats SessionManager::stats() const {
  std::lock_guard<std::mutex> lock(episode_mutex_);
  return stats_unlocked();
}

std::vector<SessionManager::ObserverStatsEntry>
SessionManager::observer_stats() const {
  std::lock_guard<std::mutex> lock(episode_mutex_);
  std::vector<ObserverStatsEntry> out;
  out.reserve(observers_.size());
  for (const auto& obs : observers_) {
    if (!obs) continue;
    ObserverStatsEntry e;
    e.name = obs->name();
    e.stats = obs->stats();
    e.is_running = obs->is_running();
    e.is_stopped = obs->is_stopped();
    out.push_back(std::move(e));
  }
  return out;
}

void SessionManager::on_pre_episode(PreEpisodeCallback cb) {
  if (episode_active_) {
    throw std::runtime_error(
      "Cannot register callbacks while episode is active.");
  }
  pre_episode_cbs_.push_back(std::move(cb));
}

void SessionManager::on_episode_started(EpisodeStartedCallback cb) {
  if (episode_active_) {
    throw std::runtime_error(
      "Cannot register callbacks while episode is active.");
  }
  episode_started_cbs_.push_back(std::move(cb));
}

void SessionManager::on_episode_ended(EpisodeEndedCallback cb) {
  if (episode_active_) {
    throw std::runtime_error(
      "Cannot register callbacks while episode is active.");
  }
  episode_ended_cbs_.push_back(std::move(cb));
}

void SessionManager::on_pre_shutdown(PreShutdownCallback cb) {
  if (episode_active_) {
    throw std::runtime_error(
      "Cannot register callbacks while episode is active.");
  }
  pre_shutdown_cbs_.push_back(std::move(cb));
}

std::shared_ptr<io::Backend> SessionManager::create_backend(
  const ProducerMetadataList& producer_metadatas)
{
  if (cfg_->backend_type == "") {
    throw std::runtime_error("SessionManager::create_backend: backend_config is null");
  }

  // Create backend instance via registry
  auto backend = io::BackendRegistry::create(
    cfg_->backend_type,
    producer_metadatas);

  // Let the backend configure itself for this episode
  backend->preprocess_episode();

  return backend;
}

void SessionManager::monitor_duration() {
  while (monitoring_active_ && episode_active_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto now = std::chrono::steady_clock::now();
    auto elapsed = now - episode_start_time_;

    if (cfg_->max_duration.has_value() && elapsed >= *cfg_->max_duration) {
      std::cout << "\nMax duration (" << cfg_->max_duration->count()
                << "s) reached, stopping episode automatically" << std::endl;

      // Stop monitoring first
      monitoring_active_ = false;

      // Call stop_episode() directly from this thread
      stop_episode();
      break;
    }
  }
}

void SessionManager::print_episode_header() {
  std::cout << "\n╔════════════════════════════════════════════════════════════╗\n";
  std::cout << "║  Episode " << next_episode_index_ << " | Target Duration: ";
  if (cfg_->max_duration.has_value()) {
    std::cout << cfg_->max_duration->count() << "s";
  } else {
    std::cout << "unlimited";
  }

  // Calculate padding to align right edge
  const std::size_t episode_len = std::to_string(next_episode_index_).length();
  const std::size_t duration_len = cfg_->max_duration.has_value()
    ? std::to_string(cfg_->max_duration->count()).length()
    : static_cast<std::size_t>(9);
  const std::size_t total_len = episode_len + duration_len;
  const std::size_t padding_len = (41 > total_len) ? (41 - total_len) : 0;
  std::string padding(padding_len, ' ');
  std::cout << padding << "║\n";
  std::cout << "╚════════════════════════════════════════════════════════════╝\n";
}

void SessionManager::print_stats_line(const SessionManager::Stats& stats) {
  std::cout << "\r[Episode " << stats.current_episode_index << "] "
            << "Elapsed: " << std::fixed << std::setprecision(1) << stats.elapsed.count() << "s"
            << " | Records: " << stats.records_written_current;

  if (stats.remaining.has_value() && stats.remaining->count() > 0) {
    std::cout << " | Remaining: " << std::fixed << std::setprecision(1)
              << stats.remaining->count() << "s";
  } else {
    std::cout << " | Duration: unlimited";
  }

  std::cout << std::flush;
}

std::vector<std::string> SessionManager::camera_stream_ids_() const {
  std::vector<std::string> ids;
  auto collect = [&ids](const auto& meta) {
    if (!meta) return;
    const auto info = meta->get_stream_info();
    if (!info.is_object() || !info.contains("cameras") || !info.at("cameras").is_object()) {
      return;
    }
    for (const auto& cam : info.at("cameras").items()) {
      if (cam.value().is_object() && cam.value().value("is_depth_map", false)) continue;
      ids.push_back(cam.key());
    }
  };
  for (const auto& pt : producer_tasks_) {
    if (pt.producer) collect(pt.producer->metadata());
  }
  for (const auto& ppe : push_producer_entries_) {
    if (ppe.producer) collect(ppe.producer->metadata());
  }
  return ids;
}

std::string SessionManager::report_stream_rates_(
  std::chrono::steady_clock::time_point now,
  std::chrono::duration<double> window)
{
  const auto counts = stream_rates_->take();
  if (cfg_->stream_rates_interval > 0.0 && window.count() > 0.0) {
    // Formatted in its own stream so std::fixed does not stick to std::cout.
    std::ostringstream line;
    line << "[rates]" << std::fixed << std::setprecision(1);
    for (const auto& [id, n] : counts) {
      line << ' ' << id << '=' << static_cast<double>(n) / window.count();
    }
    std::cout << line.str() << std::endl;
  }
  const std::chrono::duration<double> stall_timeout{cfg_->camera_stall_timeout};
  if (stall_timeout.count() <= 0.0) return "";
  for (const auto& id : camera_ids_) {
    const auto last = stream_rates_->last_record(id).value_or(episode_start_time_);
    if (now - last >= stall_timeout) return id;
  }
  return "";
}

void SessionManager::fail_episode_for_camera_stall_(const std::string& camera_id) {
  const auto now = std::chrono::steady_clock::now();
  const uint64_t now_real_ns = data::now_real().to_ns();
  const auto last = stream_rates_->last_record(camera_id);
  const std::chrono::duration<double> silent = now - last.value_or(episode_start_time_);

  std::ostringstream what;
  what << "camera '" << camera_id << "' sent no frames for " << std::fixed
       << std::setprecision(1) << silent.count() << " s";

  std::ostringstream timeout;
  timeout << cfg_->camera_stall_timeout;
  std::map<std::string, std::string> result{
    {"result", "failed"},
    {"reason", "camera_stall"},
    {"camera_id", camera_id},
    {"camera_stall_timeout", timeout.str()},
  };
  if (last) {
    const auto since_last_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(now - *last).count();
    result["last_frame_time"] = std::to_string(now_real_ns - static_cast<uint64_t>(since_last_ns));
  }

  // The episode may have just ended on another thread (max_duration); then there is nothing
  // left to fail, and the session still stops.
  bool failed = false;
  {
    std::lock_guard<std::mutex> lock(episode_mutex_);
    if (episode_active_) {
      episode_failure_ = EpisodeFailure{std::move(result), what.str()};
      failed = true;
    }
  }
  std::cerr << "\n[session] " << what.str() << "; stopping the session"
            << (failed ? " and failing the episode in progress." : ".") << std::endl;
}

void SessionManager::latch_producer_fault_(const std::string& stream_id, const std::string& what) {
  std::lock_guard<std::mutex> lock(producer_fault_mutex_);
  if (producer_fault_.empty()) producer_fault_ = "producer '" + stream_id + "' failed: " + what;
}

bool SessionManager::hardware_faulted_() {
  if (hardware_fault_reported_.load()) return true;
  {
    std::lock_guard<std::mutex> lock(producer_fault_mutex_);
    if (!producer_fault_.empty()) {
      std::cerr << "\n[session] " << producer_fault_
                << "; stopping the session and saving the episode in progress." << std::endl;
      hardware_fault_reported_.store(true);
      return true;
    }
  }
  auto check = [this](const std::shared_ptr<hw::HardwareComponent>& c) {
    if (!c) return false;
    const auto fault = c->session_fault();
    if (fault.empty()) return false;
    std::cerr << "\n[session] hardware '" << c->get_identifier() << "' failed: " << fault
              << "; stopping the session and saving the episode in progress." << std::endl;
    hardware_fault_reported_.store(true);
    return true;
  };
  for (const auto& pt : producer_tasks_) {
    if (check(pt.producer ? pt.producer->hardware() : nullptr)) return true;
  }
  for (const auto& ppe : push_producer_entries_) {
    if (check(ppe.producer ? ppe.producer->hardware() : nullptr)) return true;
  }
  return false;
}

UserAction SessionManager::wait_for_reset() {
  // Reset signal flags for this wait cycle
  reset_signaled_.store(false);
  rerecord_requested_.store(false);

  // Raw terminal only when no session-control source is attached — an
  // attached source owns its own terminal / reader.
  const bool use_inline_keyboard = !static_cast<bool>(session_control_);
  std::unique_ptr<trossen::utils::RawModeGuard> raw_mode;
  if (use_inline_keyboard) {
    raw_mode = std::make_unique<trossen::utils::RawModeGuard>();
  }

  // Helper: wait up to 100ms, waking early on signal_reset_complete(),
  // a source event, or a source disconnect.
  auto wait_or_signal = [this]() {
    std::unique_lock<std::mutex> lk(reset_mutex_);
    reset_cv_.wait_for(lk, std::chrono::milliseconds(100), [this]() {
      return reset_signaled_.load() || rerecord_requested_.load() ||
             trossen::utils::g_stop_requested ||
             source_disconnected_.load() ||
             pending_event_.load() !=
               hw::session_control::SessionControlEvent::kNone;
    });
  };

  auto poll_keys = [this, use_inline_keyboard]() -> UserAction {
    if (!use_inline_keyboard) return UserAction::kContinue;
    auto key = trossen::utils::poll_keypress();
    if (key == trossen::utils::KeyPress::kRightArrow) {
      reset_signaled_.store(true);
      return UserAction::kContinue;
    }
    if (key == trossen::utils::KeyPress::kLeftArrow) {
      rerecord_requested_.store(true);
      return UserAction::kReRecord;
    }
    return UserAction::kContinue;
  };

  // Drain any pending event from the attached session-control source.
  // Returns a non-kContinue action (or sets reset_signaled_) when the
  // source's latest intent maps to one.
  auto drain_source_event = [this]() -> UserAction {
    auto pending = pending_event_.exchange(
      hw::session_control::SessionControlEvent::kNone);
    if (pending == hw::session_control::SessionControlEvent::kNone) {
      return UserAction::kContinue;
    }
    return interpret_event(pending, Phase::kResetting);
  };

  if (cfg_->reset_duration.has_value()) {
    // Zero duration = skip reset phase entirely
    if (cfg_->reset_duration->count() <= 0.0) {
      return trossen::utils::g_stop_requested ? UserAction::kStop : UserAction::kContinue;
    }

    // Countdown mode: wait for the configured duration
    int total_seconds = static_cast<int>(std::ceil(cfg_->reset_duration->count()));
    if (total_seconds < 1) total_seconds = 1;

    std::cout << "\nResetting environment — next episode in "
              << total_seconds << " seconds...\n"
              << "  (-> skip | <- re-record)\n";

    for (int i = total_seconds; i > 0; --i) {
      if (hardware_faulted_()) return UserAction::kStop;
      if (trossen::utils::g_stop_requested || reset_signaled_.load()) break;
      if (source_disconnected_.load()) return UserAction::kStop;
      if (rerecord_requested_.load()) return UserAction::kReRecord;
      std::cout << "  " << i << "...\n";
      for (int ms = 0; ms < 10; ++ms) {
        if (hardware_faulted_()) return UserAction::kStop;
        if (trossen::utils::g_stop_requested || reset_signaled_.load()) break;
        if (source_disconnected_.load()) return UserAction::kStop;
        if (rerecord_requested_.load()) return UserAction::kReRecord;
        auto source_action = drain_source_event();
        if (source_action == UserAction::kReRecord) return UserAction::kReRecord;
        if (source_action == UserAction::kStop) return UserAction::kStop;
        auto action = poll_keys();
        if (action == UserAction::kReRecord) return UserAction::kReRecord;
        wait_or_signal();
      }
    }
  } else {
    // Infinite wait: block until keypress, signal, source event, or Ctrl+C
    std::cout << "\nWaiting for input...\n"
              << "  (-> continue | <- re-record)\n";

    while (!trossen::utils::g_stop_requested &&
           !reset_signaled_.load() &&
           !rerecord_requested_.load() &&
           !source_disconnected_.load()) {
      if (hardware_faulted_()) return UserAction::kStop;
      auto source_action = drain_source_event();
      if (source_action == UserAction::kReRecord) return UserAction::kReRecord;
      if (source_action == UserAction::kStop) return UserAction::kStop;
      auto action = poll_keys();
      if (action == UserAction::kReRecord) return UserAction::kReRecord;
      wait_or_signal();
    }
  }

  if (source_disconnected_.load()) return UserAction::kStop;
  if (trossen::utils::g_stop_requested) return UserAction::kStop;
  if (rerecord_requested_.load()) return UserAction::kReRecord;
  return UserAction::kContinue;
}

void SessionManager::signal_reset_complete() {
  reset_signaled_.store(true);
  reset_cv_.notify_all();
}

UserAction SessionManager::monitor_episode(
  std::chrono::duration<double> update_interval,
  std::chrono::duration<double> sleep_interval,
  bool print_stats)
{
  rerecord_requested_.store(false);

  // A press that landed while the episode was starting (backend open, staging) was
  // meant for the reset that just ended, and would otherwise end or discard this
  // episode on its first tick. Only a stop request is still meant for the session.
  if (pending_event_.exchange(hw::session_control::SessionControlEvent::kNone) ==
      hw::session_control::SessionControlEvent::kStopSession) {
    pending_event_.store(hw::session_control::SessionControlEvent::kStopSession);
  }

  // Enable raw terminal input to detect keypresses during recording —
  // but only if no session-control source is attached. When a source is
  // attached (e.g. a handle-button or VR button component) it owns
  // the terminal / its own reader thread, and polling stdin in
  // parallel would race on the same FD.
  const bool use_inline_keyboard = !static_cast<bool>(session_control_);
  std::unique_ptr<trossen::utils::RawModeGuard> raw_mode;
  if (use_inline_keyboard) {
    raw_mode = std::make_unique<trossen::utils::RawModeGuard>();
  }

  auto last_update = std::chrono::steady_clock::now();

  // Rate reports and the camera stall check share one clock that starts with the episode;
  // start_episode() reset the counts just before the producers started. The stall check
  // still runs once a second when rate lines are off.
  const bool report_rates =
    cfg_->stream_rates_interval > 0.0 || cfg_->camera_stall_timeout > 0.0;
  const std::chrono::duration<double> report_interval{
    cfg_->stream_rates_interval > 0.0 ? cfg_->stream_rates_interval : 1.0};
  camera_ids_ = camera_stream_ids_();
  for (const auto& id : camera_ids_) stream_rates_->add(id);
  auto last_report = episode_start_time_;

  while (!are_final_stats_emitted()) {
    // Halt on disconnect of the attached session-control source, throwing the
    // partial recording away on the way out.
    if (source_disconnected_.load()) {
      return stop_discarding_partial();
    }

    // Failed hardware ends the session; the caller's shutdown() saves the episode.
    if (hardware_faulted_()) return UserAction::kStop;

    // So does a stop request (SIGINT), without waiting for the episode to end.
    if (trossen::utils::g_stop_requested) return UserAction::kStop;

    // A camera that sends no frames ends the session too, and fails the episode, whose
    // recording lacks that camera's images from the stall on.
    if (report_rates) {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_report >= report_interval) {
        const std::string stalled = report_stream_rates_(now, now - last_report);
        last_report = now;
        if (!stalled.empty()) {
          fail_episode_for_camera_stall_(stalled);
          return UserAction::kStop;
        }
      }
    }

    // Drain any event pushed by the attached source. Coalescing means
    // we only see the most recent intent — good enough for human-scale
    // input and avoids cascades on slow loops.
    auto pending = pending_event_.exchange(
      hw::session_control::SessionControlEvent::kNone);
    if (pending != hw::session_control::SessionControlEvent::kNone) {
      auto action = interpret_event(pending, Phase::kRecording);
      // A stop from the operator keeps the episode in flight: the caller's
      // shutdown() saves it, as Ctrl+C does.
      if (action == UserAction::kStop) {
        std::cout << "\n[session] stop requested mid-episode; saving the partial "
                     "recording." << std::endl;
        return UserAction::kStop;
      }
      if (action != UserAction::kContinue) return action;
      // kStart / kStopEarly in RECORDING both mean "stop current and
      // move on" — bubble up to the caller as kContinue so it calls
      // stop_episode() and advances the index.
      if (pending == hw::session_control::SessionControlEvent::kStart ||
          pending == hw::session_control::SessionControlEvent::kStopEarly) {
        return UserAction::kContinue;
      }
    }

    // Legacy: re-record flag may be set by request_rerecord() from an
    // external thread even without an attached source.
    if (rerecord_requested_.load()) {
      return UserAction::kReRecord;
    }

    // Legacy: poll for arrow keys. Left = re-record, right = early exit.
    // Skipped when a session-control source is attached — that source
    // owns the terminal / its own reader.
    if (use_inline_keyboard) {
      auto key = trossen::utils::poll_keypress();
      if (key == trossen::utils::KeyPress::kLeftArrow) {
        rerecord_requested_.store(true);
        return UserAction::kReRecord;
      }
      if (key == trossen::utils::KeyPress::kRightArrow) {
        return UserAction::kContinue;
      }
    }

    auto now = std::chrono::steady_clock::now();
    if (now - last_update >= update_interval) {
      SessionManager::Stats stats_ = stats();
      if (print_stats) {
        print_stats_line(stats_);
      }
      last_update = now;
    }

    // Sleep on the event condvar rather than a bare sleep_for — an
    // event or disconnect wakes us immediately; otherwise the stats
    // tick fires on the timeout.
    std::unique_lock<std::mutex> lk(event_mutex_);
    event_cv_.wait_for(lk, sleep_interval, [this] {
      return pending_event_.load() !=
               hw::session_control::SessionControlEvent::kNone ||
             source_disconnected_.load() ||
             rerecord_requested_.load() ||
             trossen::utils::g_stop_requested;
    });
  }

  if (trossen::utils::g_stop_requested) return UserAction::kStop;
  return UserAction::kContinue;
}

void SessionManager::start_async_monitoring(
  std::chrono::duration<double> update_interval,
  std::chrono::duration<double> sleep_interval,
  bool print_stats)
{
  // Stop any existing async monitoring
  if (async_monitoring_active_) {
    get_async_monitor_stats();
  }

  async_monitoring_active_ = true;
  async_monitor_thread_ = std::thread([this, update_interval, sleep_interval, print_stats]() {
    // Run monitor_episode in background thread
    monitor_episode(update_interval, sleep_interval, print_stats);

    // monitor_episode may return early on keypress/rerecord.
    // Wait for the episode to actually end before capturing final stats.
    while (!are_final_stats_emitted() && !trossen::utils::g_stop_requested) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Store final stats
    {
      std::lock_guard<std::mutex> lock(async_monitor_mutex_);
      async_monitor_final_stats_ = stats();
    }

    async_monitoring_active_ = false;
  });
}

SessionManager::Stats SessionManager::get_async_monitor_stats() {
  // Stop async monitoring if active
  async_monitoring_active_ = false;

  if (async_monitor_thread_.joinable()) {
    async_monitor_thread_.join();
  }

  // Return the final stats
  std::lock_guard<std::mutex> lock(async_monitor_mutex_);
  return async_monitor_final_stats_;
}

}  // namespace trossen::runtime
