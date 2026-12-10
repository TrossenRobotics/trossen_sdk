/**
 * @file session_manager.hpp
 * @brief Session Manager orchestrates discrete recording sessions (episodes).
 *
 * The Session Manager controls the lifecycle of individual episode recordings, each producing a
 * separate output file (e.g., a UUIDv7 <id>.mcap). It manages Scheduler, Sink, and
 * Backend instances per episode, ensuring clean separation between recording sessions.
 */

#ifndef TROSSEN_SDK__RUNTIME__SESSION_MANAGER_HPP
#define TROSSEN_SDK__RUNTIME__SESSION_MANAGER_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "trossen_sdk/hw/producer_base.hpp"
#include "trossen_sdk/hw/session_control/session_control_capable.hpp"
#include "trossen_sdk/io/backends/lerobot_v2/lerobot_v2_backend.hpp"
#include "trossen_sdk/io/backends/trossen_mcap/trossen_mcap_backend.hpp"
#include "trossen_sdk/io/sink.hpp"
#include "trossen_sdk/observer/observer_base.hpp"
#include "trossen_sdk/runtime/scheduler.hpp"
#include "trossen_sdk/runtime/stream_rates.hpp"
#include "trossen_sdk/configuration/global_config.hpp"
#include "trossen_sdk/configuration/types/runtime/session_manager_config.hpp"


// Forward declaration: the SessionManager holds teleop controllers as shared_ptrs
// and drives their lifecycle primitives. The full definition is only needed in the
// .cpp, so forward-declaring keeps the teleop header out of this one.
namespace trossen::hw::teleop { class TeleopController; }

namespace trossen::runtime {

/// @brief User action returned by monitor_episode() and wait_for_reset()
enum class UserAction {
  kContinue,   ///< Proceed normally (episode ended or reset completed)
  kReRecord,   ///< Discard current/last episode, retry same index
  kStop        ///< End session (Ctrl+C)
};

/**
 * @brief Session Manager orchestrates discrete recording sessions
 *
 * Episodes are NOT continuous streams being sliced-they are distinct recording
 * sessions separated by breaks. The Session Manager handles:
 * - Creating and managing individual episode files
 * - Controlling Scheduler lifecycle (start/stop producers)
 * - Managing Sink and Backend instances per episode
 * - Tracking episode index and duration
 * - Auto-stopping episodes when duration limits are reached
 * - Draining queued records before closing episodes
 *
 * Thread safety: add_*, start_episode, stop_episode, discard_*, and shutdown must be
 * called from a single orchestrating thread. Read-only methods (stats, observer_stats,
 * is_episode_active) are safe to call concurrently.
 *
 * shutdown() is terminal: once it returns, the SessionManager cannot be reused.
 */
class SessionManager {
public:
  /**
   * @brief Construct Session Manager with configuration
   *
   */
  explicit SessionManager();

  /**
   * @brief Destructor ensures current episode is closed
   */
  ~SessionManager();

  /**
   * @brief Register a producer to be polled during episodes
   *
   * @param producer Shared pointer to producer (arm, camera, etc.)
   * @param poll_period How frequently to poll this producer
   * @param opts Scheduler task options (high-res, spin, name)
   *
   * Must be called before start_episode(). Producers are registered once and used for all episodes
   * in the session.
   *
   * Session Manager stores producer info and registers Scheduler tasks during each start_episode()
   * call. Tasks poll producers and enqueue records to the current episode's Sink.
   */
  void add_producer(
    std::shared_ptr<hw::PolledProducer> producer,
    std::chrono::milliseconds poll_period,
    const Scheduler::TaskOptions& opts = {});

  /**
   * @brief Register a push producer to be started during episodes
   *
   * Push producers manage their own threads. They are started after the sink is
   * created and before the scheduler, stopped before the scheduler during episode end.
   *
   * Each stop() runs on its own thread. If it has not returned after the session's
   * push_producer_stop_timeout, the producer is abandoned: records it emits from then on
   * are dropped, the episode is closed without it, and later start_episode() calls are
   * refused. The thread still running stop() holds a reference to the producer, and the
   * producer's emit callback holds the sink, so neither is destroyed while the producer's
   * threads can still use them.
   *
   * @param producer Shared pointer to push producer
   *
   * Must be called before start_episode().
   */
  void add_push_producer(std::shared_ptr<hw::PushProducer> producer);

  /**
   * @brief Register a teleop controller whose lifecycle the SessionManager drives.
   *
   * Once registered, the manager owns the controller's per-episode choreography: it
   * pauses the mirror and re-arms around staging in the pre-episode phase, starts
   * mirroring when recording goes live, resets between episodes, and stops teleop at
   * shutdown, so applications do not wire these steps by hand.
   *
   * Must be called before start_episode().
   *
   * @param controller Shared pointer to a teleop controller
   * @throws std::runtime_error if called while an episode is active
   */
  void add_teleop(std::shared_ptr<hw::teleop::TeleopController> controller);

  /**
   * @brief Register a non-durable Observer.
   *
   * Observers fan out from each producer alongside the Sink without blocking the durable
   * write path. They start lazily on the first ``start_episode()`` call, persist across
   * episode boundaries, and stop at ``shutdown()``.
   *
   * @param observer Fully-configured observer (subscriptions already added).
   *
   * @throws std::invalid_argument if @p observer is null.
   * @throws std::runtime_error if called after the first ``start_episode()``.
   */
  void add_observer(std::shared_ptr<observer::ObserverBase> observer);

  /**
   * @brief Start a new episode
   *
   * @return true on success, false if max_episodes reached, setup fails, or a push
   *         producer was abandoned at the end of an earlier episode. When setup fails
   *         after the output file was created, that file is deleted.
   *
   * - Creates the episode's backend output file (e.g. a UUIDv7 <id>.mcap file)
   * - Instantiates Backend + Sink
   * - Starts push producers
   * - Fires pre-episode callbacks (can abort episode)
   * - Starts Scheduler with registered producer tasks
   * - Begins duration monitoring (if max_duration set)
   * - Fires episode-started callbacks
   */
  bool start_episode();

  /**
   * @brief Stop the current episode
   *
   * - Joins monitor thread
   * - Stops push producers, all at once, waiting at most push_producer_stop_timeout; a
   *   producer still stopping then is abandoned (see add_push_producer())
   * - Stops Scheduler (producers stop polling)
   * - Drains Sink queue (writes all pending records)
   * - Flushes and closes Backend
   * - Updates episode index for next start
   * - Fires episode-ended callbacks
   *
   * If monitor_episode() found that a camera stopped during the episode, the episode is
   * failed instead: the backend records why in the episode and moves its file out of the
   * dataset (Backend::fail_episode()), a "[session] episode <n> FAILED: ..." line is
   * printed, and the episode is counted in total_episodes_failed rather than
   * total_episodes_completed. The episode index does not advance and no episode-ended
   * callbacks fire, because the episode is not part of the dataset.
   *
   * @note Safe to call if no episode running (no-op).
   */
  void stop_episode();

  /**
   * @brief Discard the current episode (while recording)
   *
   * Same teardown as stop_episode() but calls backend->discard_episode()
   * to delete all files. Does NOT increment episode index or fire
   * episode-ended callbacks.
   *
   * @note Safe to call if no episode running (no-op).
   */
  void discard_current_episode();

  /**
   * @brief Discard the last completed episode (during reset)
   *
   * Creates a temporary backend, points it at the last completed episode
   * index, and calls discard_episode() to delete its files.
   * Decrements next_episode_index_ so the next start_episode() reuses
   * the same index.
   *
   * @note No-op if no episodes have been completed.
   */
  void discard_last_episode();

  /**
   * @brief Request re-recording of the current episode
   *
   * Thread-safe. Sets a flag checked by monitor_episode() and
   * wait_for_reset() to trigger early exit with UserAction::kReRecord.
   */
  void request_rerecord();

  /**
   * @brief Check if an episode is currently running
   *
   * @return true if episode active, false otherwise
   */
  bool is_episode_active() const;

  /**
    * @brief Check if the final stats are emitted
    *
    * @return true if final stats have been emitted, false otherwise
    */
  bool are_final_stats_emitted() const;

  /**
   * @brief Wait for auto-stop signal (if max_duration is set)
   *
   * @param timeout Maximum time to wait (default: wait indefinitely)
   * @return true if auto-stop was triggered, false if timeout or episode manually stopped
   *
   * This method blocks until either:
   * - The monitoring thread signals auto-stop (returns true)
   * - The timeout expires (returns false)
   * - The episode is manually stopped (returns false)
   *
   * After this returns true, the caller should call stop_episode() to perform cleanup.
   *
   * If max_duration is not set (unlimited), this will wait indefinitely unless
   * timeout is specified or episode is manually stopped.
   */
  bool wait_for_auto_stop(
    std::chrono::milliseconds timeout = std::chrono::milliseconds::max());

  /**
   * @brief Shutdown manager (ensures current episode closed)
   *
   * Equivalent to stop_episode() + cleanup.
   * Called automatically by destructor.
   */
  void shutdown();

  /**
   * @brief Statistics about episode recording session
   */
  struct Stats {
    /// @brief Current or next episode number
    uint32_t current_episode_index;

    /// @brief Output file path of the active episode, or of the most recently finished
    /// one between episodes (for post-episode reporting). Empty before the first episode
    /// and after a discard (the discarded file is deleted, so no path is reported). After a
    /// failed episode, the path the backend moved its file to.
    std::string current_episode_path;

    /// @brief Is an episode currently recording?
    bool episode_active;

    /// @brief Time since episode start (0 if not active)
    std::chrono::duration<double> elapsed;

    /// @brief Time until auto-stop (nullopt if unlimited)
    std::optional<std::chrono::duration<double>> remaining;

    /// @brief Records written to current episode
    uint64_t records_written_current;

    /// @brief Episodes finished this session
    uint64_t total_episodes_completed;

    /// @brief Episodes that failed this session; not counted in total_episodes_completed
    uint64_t total_episodes_failed{0};

    /// @brief Duration of episode recording
    std::optional<double> recording_duration_s;

    /// @brief Duration of episode preprocessing (seconds)
    std::optional<double> preprocessing_duration_s;

    /// @brief Duration of episode shutdown (seconds)
    std::optional<double> postprocess_duration_s;
  };

  /**
   * @brief Get current statistics
   */
  Stats stats() const;

  /**
   * @brief Per-observer status snapshot.
   *
   * (is_running, is_stopped) interpretation:
   *   - (false, false) - registered but not yet started.
   *   - (true,  false) - worker active; accepting records.
   *   - (false, true)  - latched stopped (clean stop or failed start); terminal
   *                      and excluded from fan-out.
   */
  struct ObserverStatsEntry {
    /// Observer name (as passed to its constructor).
    std::string name;
    /// Cumulative counters from ``ObserverBase::stats()``.
    observer::ObserverBase::Stats stats;
    /// True if the observer's worker thread is currently running.
    bool is_running{false};
    /// True if the observer is latched stopped (clean stop or failed start).
    bool is_stopped{false};
  };

  /**
   * @brief Snapshot of every registered observer's counters and run-state, in
   *        registration order.
   */
  std::vector<ObserverStatsEntry> observer_stats() const;

  // =========================================================================
  // Lifecycle callbacks
  // =========================================================================

  /// @brief Callback invoked before an episode starts. Return false to abort.
  using PreEpisodeCallback = std::function<bool()>;

  /// @brief Callback invoked after an episode has fully started.
  using EpisodeStartedCallback = std::function<void()>;

  /// @brief Callback invoked after an episode has fully stopped.
  using EpisodeEndedCallback = std::function<void(const Stats&)>;

  /// @brief Callback invoked during shutdown(), after recording stops.
  using PreShutdownCallback = std::function<void()>;

  /**
   * @brief Register a callback invoked before each episode starts
   *
   * Called in start_episode() after backend/sink are ready but before the
   * scheduler begins polling. If the callback returns false or throws, the
   * episode is aborted and start_episode() returns false.
   *
   * Multiple callbacks are invoked in registration order.
   *
   * @param cb Callback to register
   * @throws std::runtime_error if called while an episode is active
   */
  void on_pre_episode(PreEpisodeCallback cb);

  /**
   * @brief Register a callback invoked after each episode has started
   *
   * The callback fires at the end of start_episode(), after the scheduler
   * is running and the episode is fully active.
   *
   * Registration must be done before an episode is started.
   *
   * @param cb Callback to register
   * @throws std::runtime_error if called while an episode is active
   */
  void on_episode_started(EpisodeStartedCallback cb);

  /**
   * @brief Register a callback invoked after each episode has ended
   *
   * Called in stop_episode() after full teardown. Receives final stats.
   *
   * @param cb Callback to register
   * @throws std::runtime_error if called while an episode is active
   */
  void on_episode_ended(EpisodeEndedCallback cb);

  /**
   * @brief Register a callback invoked during shutdown(), after recording stops
   *
   * Called after stop_episode() during shutdown. Recording has ended but
   * post-processing may still be running. Useful for returning hardware
   * to safe positions (e.g. sending arms to sleep) while encoding completes.
   *
   * @param cb Callback to register
   * @throws std::runtime_error if called while an episode is active
   */
  void on_pre_shutdown(PreShutdownCallback cb);

  /**
   * @brief Print episode header to console
   */
  void print_episode_header();

  /**
  * @brief Print a single line of episode statistics (updates in place)
  *
  * Uses carriage return to overwrite the previous line for smooth updates.
  *
  * @param stats Session manager statistics
  */
  void print_stats_line(const Stats& stats);

  /**
   * @brief Wait between episodes for the configured reset period
   *
   * If reset_duration is positive, prints a countdown for that many seconds.
   * If reset_duration is zero, returns immediately (no reset phase).
   * If reset_duration is unset (nullopt), blocks until signal_reset_complete()
   * is called or right arrow is pressed.
   * Both timed and infinite modes can be interrupted by Ctrl+C or skipped with
   * right arrow key.
   *
   * @return UserAction::kContinue, kReRecord (left arrow), or kStop (Ctrl+C)
   */
  UserAction wait_for_reset();

  /**
   * @brief Signal that the reset hold should end
   *
   * Thread-safe. Wakes wait_for_reset() from infinite hold or skips remaining
   * countdown. Can be called from any thread (input thread, UI callback, etc.).
   */
  void signal_reset_complete();

  /**
  * @brief Pausable sleep that respects stop requests
  *
  * Sleeps for the specified duration but checks g_stop_requested
  * periodically and returns early if stop is requested.
  * Also, keeps a track of stats while monitoring the episode, prints a "[rates]" line of
  * records per second per stream every stream_rates_interval, and watches the camera streams.
  *
  * @param update_interval How often to update stats (and print if enabled)
  * @param sleep_interval How long to sleep between checks
  * @param print_stats Whether to print stats to console (default: false)
  * @return UserAction::kContinue if completed normally,
  *         UserAction::kReRecord if re-record requested,
  *         or UserAction::kStop if interrupted by Ctrl+C, a recorded component faulted, or a
  *         camera stream sent no frames for camera_stall_timeout. After a camera stall the
  *         episode is left running and marked failed, so the stop_episode() or shutdown()
  *         that ends it fails it instead of saving it.
  */
  UserAction monitor_episode(
    std::chrono::duration<double> update_interval = std::chrono::milliseconds(500),
    std::chrono::duration<double> sleep_interval = std::chrono::milliseconds(100),
    bool print_stats = false);

  /**
   * @brief Start asynchronous stats monitoring in background thread
   *
   * Launches a thread that continuously monitors episode statistics.
   * This allows the main thread to remain free for other operations.
   * The monitoring thread will automatically stop when the episode ends.
   *
   * @param update_interval How often to update stats (and print if enabled) (default: 500ms)
   * @param sleep_interval Sleep duration between stat checks (default: 100ms)
   * @param print_stats Whether to print stats to console (default: false)
   *
   * @note This is non-blocking. Stats are printed in the background if print_stats is true.
   * @note Call get_async_monitor_stats() to retrieve final stats after episode completes.
   */
  void start_async_monitoring(
    std::chrono::duration<double> update_interval = std::chrono::milliseconds(500),
    std::chrono::duration<double> sleep_interval = std::chrono::milliseconds(100),
    bool print_stats = false);

  /**
   * @brief Stop async monitoring and retrieve final stats
   *
   * Stops the async monitoring thread (if running) and returns the final
   * statistics captured during monitoring.
   *
   * @return Final episode statistics from monitoring
   *
   * @note This will block until the monitoring thread completes.
   * @note Safe to call even if async monitoring wasn't started.
   */
  Stats get_async_monitor_stats();

  // =========================================================================
  // Session-control input (single-source, push-based)
  // =========================================================================

  /**
   * @brief Attach the session-control input source.
   *
   * Exactly one source may be attached at a time — a hardware component
   * that implements `SessionControlCapable` (VR controller, keyboard,
   * foot pedal, etc.). Event and disconnect callbacks are registered on
   * the source and the source is started; subsequent intents surface
   * through `monitor_episode()` and `wait_for_reset()` without polling.
   *
   * @param source Non-null shared pointer to the source to attach.
   * @throws std::invalid_argument if `source` is null.
   * @throws std::runtime_error    if a source is already attached.
   */
  void attach_session_control(
    std::shared_ptr<hw::session_control::SessionControlCapable> source);

  /**
   * @brief Detach the current session-control source, if any.
   *
   * Stops the source, clears the attachment, and resets the internal
   * pending-event channel. Safe to call if no source is attached.
   */
  void detach_session_control();

private:
  /// @brief Configuration
  std::shared_ptr<trossen::configuration::SessionManagerConfig> cfg_;

  /// @brief Next episode index to use
  uint32_t next_episode_index_{0};

  /// @brief Output path of the current/last episode, captured from the backend after
  /// open() so it survives the backend being reset during teardown (for reporting).
  std::string current_episode_path_;

  /// @brief Episode start time (for duration tracking)
  std::chrono::steady_clock::time_point episode_start_time_;

  /// @brief Is an episode currently active?
  bool episode_active_{false};

  /// @brief Total episodes completed this session
  uint64_t total_episodes_completed_{0};

  /// @brief Total episodes failed this session
  uint64_t total_episodes_failed_{0};

  /// @brief Why the episode in progress failed
  struct EpisodeFailure {
    /// @brief Fields of the result record the backend writes into the episode
    std::map<std::string, std::string> result;
    /// @brief What went wrong, for the "FAILED" line
    std::string what;
  };

  /// @brief Set by monitor_episode() when the episode in progress fails; teardown_episode()
  /// then fails the episode instead of saving it. Guarded by episode_mutex_.
  std::optional<EpisodeFailure> episode_failure_;

  /// @brief Sink's processed_count() at the start of current episode (for delta tracking)
  uint64_t episode_start_record_count_{0};

  /// @brief Duration of last preprocessing phase (seconds)
  double preprocessing_duration_s_{0.0};

  /// @brief Duration of last shutdown phase (seconds)
  double postprocess_duration_s_{0.0};

  /// @brief Final elapsed time when episode stopped
  std::chrono::duration<double> final_elapsed_{0};

  /// @brief Final record count when episode stopped
  uint64_t final_records_written_{0};

  /// @brief Monitoring thread for duration-based auto-stop
  std::thread monitor_thread_;

  /// @brief Flag to control monitoring thread lifecycle
  std::atomic<bool> monitoring_active_{false};

  /// @brief Async stats monitoring thread
  std::thread async_monitor_thread_;

  /// @brief Flag to control async monitoring thread lifecycle
  std::atomic<bool> async_monitoring_active_{false};

  /// @brief Final stats from async monitoring
  Stats async_monitor_final_stats_;

  /// @brief Mutex to protect async monitor stats
  mutable std::mutex async_monitor_mutex_;

  /// @brief Flag indicating that auto-stop was triggered by monitor thread
  std::atomic<bool> auto_stop_triggered_{false};

  /// @brief Condition variable for reset wait signaling
  std::condition_variable reset_cv_;

  /// @brief Mutex for reset condition variable
  std::mutex reset_mutex_;

  /// @brief Flag indicating that reset wait should end
  std::atomic<bool> reset_signaled_{false};

  /// @brief Flag indicating that re-record was requested
  std::atomic<bool> rerecord_requested_{false};

  /// @brief Flag indicating that episode final statistics were emitted
  mutable std::atomic<bool> stats_emitted_{false};

  /// @brief Registered lifecycle callbacks
  std::vector<PreEpisodeCallback> pre_episode_cbs_;
  std::vector<EpisodeStartedCallback> episode_started_cbs_;
  std::vector<EpisodeEndedCallback> episode_ended_cbs_;
  std::vector<PreShutdownCallback> pre_shutdown_cbs_;

  /// @brief Whether shutdown callbacks have already fired
  bool shutdown_callbacks_fired_{false};

  /// @brief Condition variable for auto-stop signaling
  std::condition_variable auto_stop_cv_;

  /// @brief Mutex for condition variable
  std::mutex auto_stop_mutex_;

  /// @brief Mutex to protect episode lifecycle operations
  mutable std::mutex episode_mutex_;

  /// @brief Current sink instance (per episode)
  std::shared_ptr<io::Sink> current_sink_;

  /// @brief Current backend instance (per episode)
  std::shared_ptr<io::Backend> current_backend_;

  /// @brief Current scheduler instance (per episode)
  std::unique_ptr<Scheduler> scheduler_;

  /// @brief Producer registration info
  struct ProducerTask {
    std::shared_ptr<hw::PolledProducer> producer;
    std::chrono::milliseconds period;
    Scheduler::TaskOptions opts;
  };

  /// @brief Registered producers (persists across episodes)
  std::vector<ProducerTask> producer_tasks_;

  /// @brief Push producer registration info
  struct PushProducerEntry {
    std::shared_ptr<hw::PushProducer> producer;
    /// @brief Name for messages: the metadata id, read at registration
    std::string name;
    /// @brief Checked by the producer's emit callback, which drops records while it is
    /// false. Made for each episode; cleared when the producer is abandoned.
    std::shared_ptr<std::atomic<bool>> emitting;
    /// @brief stop() did not return within push_producer_stop_timeout and is still running
    /// on a detached thread, so the producer is not started or stopped again.
    bool abandoned{false};
  };

  /// @brief Registered push producers (persists across episodes)
  std::vector<PushProducerEntry> push_producer_entries_;

  /// @brief Registered teleop controllers; the manager drives their per-episode
  /// lifecycle (pause/stage bracket, mirror start, reset, shutdown stop).
  std::vector<std::shared_ptr<hw::teleop::TeleopController>> teleop_controllers_;

  /// @brief Registered observers; persist across episodes
  std::vector<std::shared_ptr<observer::ObserverBase>> observers_;

  /// @brief Set after the first start_episode(); locks observer registration and gates
  ///        the lazy-start path.
  bool observers_started_{false};

  /// @brief Set when shutdown() has been called; start_episode() refuses afterwards.
  bool shutdown_called_{false};

  /**
   * @brief Create backend instance for the given episode
   *
   * @param output_path Path to output file
   * @param episode_index Episode index for metadata
   * @param producer_metadatas Metadata from registered producers
   * @return Shared pointer to backend instance
   */
  std::shared_ptr<io::Backend> create_backend(
    const ProducerMetadataList& producer_metadatas);

  /**
   * @brief Compute stats without acquiring episode_mutex_ (caller must hold it)
   */
  Stats stats_unlocked() const;

  /**
   * @brief Shared teardown logic for stop_episode() and discard_current_episode()
   *
   * @param discard If true, discard episode files; if false, finalize normally, or as a
   *        failed episode when episode_failure_ is set
   * @note Caller must NOT hold episode_mutex_ (this method acquires it)
   */
  void teardown_episode(bool discard);

  /**
   * @brief Stop every push producer that is not abandoned, waiting at most
   * push_producer_stop_timeout for all of them together
   *
   * Producers whose stop() has not returned by then are marked abandoned and their emit
   * callbacks closed.
   */
  void stop_push_producers_();

  /**
   * @brief Background monitoring loop for auto-stop
   * Checks elapsed time and calls stop_episode() when max_duration reached
   */
  void monitor_duration();

  /**
   * @brief Collect the unique hardware components that opt into the per-episode
   * lifecycle.
   *
   * Walks the registered polled and push producers, takes each producer's backing
   * component (producer->hardware()), drops nulls (e.g. mock producers) and
   * duplicates, and keeps only those reporting is_episode_lifecycle_enabled(). The
   * result is the set on which on_pre_episode()/on_episode_started()/on_episode_ended()
   * are invoked.
   *
   * @return Deduplicated, lifecycle-enabled components backing the producers
   */
  std::vector<std::shared_ptr<hw::HardwareComponent>> collect_lifecycle_components_() const;

  /// @brief True once a recorded component reports a session_fault() or a producer's poll()
  /// has thrown; prints the first fault found, once.
  bool hardware_faulted_();

  /// @brief Set once hardware_faulted_() has reported a fault.
  std::atomic<bool> hardware_fault_reported_{false};

  /// @brief Records the first exception a producer's poll() throws; later ones are ignored.
  /// Called on scheduler threads.
  /// @param stream_id The failing producer's stream id.
  /// @param what The exception's message.
  void latch_producer_fault_(const std::string& stream_id, const std::string& what);

  /// @brief Guards producer_fault_.
  std::mutex producer_fault_mutex_;

  /// @brief "producer '<stream_id>' failed: <message>" for the first producer poll() that
  /// threw; empty until one does, and never cleared.
  std::string producer_fault_;

  /// @brief Records per stream since the last rate report, counted as producers emit them.
  /// Shared with the emit callbacks, which can run until the producers have stopped.
  std::shared_ptr<StreamRates> stream_rates_{std::make_shared<StreamRates>()};

  /// @brief Camera stream ids checked for stalls in the current episode.
  std::vector<std::string> camera_ids_;

  /// @brief Ids of the camera image streams the producers declare in get_stream_info(),
  /// depth maps excluded (their pixels travel in the color stream's records).
  std::vector<std::string> camera_stream_ids_() const;

  /**
   * @brief Take the per-stream counts, print them as a "[rates]" line when enabled, and
   * look for a camera stream that has stopped.
   *
   * @param now Time of this report
   * @param window Time since the previous report
   * @return Id of a camera stream with no frame for camera_stall_timeout, counted from its
   *         last frame or, if it sent none, from the episode start; "" if none
   */
  std::string report_stream_rates_(std::chrono::steady_clock::time_point now,
                                   std::chrono::duration<double> window);

  /**
   * @brief Mark the episode in progress as failed because a camera stream stopped, and
   * print that the session is stopping.
   *
   * The result record names the camera, the stall timeout, and the wall clock time of the
   * camera's last frame in this episode (nanoseconds since the Unix epoch, the clock of the
   * recording's recording_start_time), left out if the camera sent no frame.
   *
   * @param camera_id Id of the camera stream that stopped
   */
  void fail_episode_for_camera_stall_(const std::string& camera_id);
  // ── Session-control internals ──────────────────────────────────────────

  /// @brief Recording-loop phase used to resolve state-dependent events.
  ///
  /// `interpret_event()` maps an abstract `SessionControlEvent` (e.g.
  /// `kStart`) plus the current phase to a concrete `UserAction`. The
  /// phase is set by `monitor_episode()` / `wait_for_reset()` as they
  /// enter and leave their loops.
  enum class Phase { kIdle, kRecording, kResetting };

  /// @brief Attached session-control source (nullable). Single source at
  /// a time; `attach_session_control()` enforces the invariant.
  std::shared_ptr<hw::session_control::SessionControlCapable> session_control_;

  /// @brief Event coalescing slot. The last event from the attached
  /// source overwrites any prior pending event — human-scale input
  /// should never queue up behind slow loop iterations.
  std::atomic<hw::session_control::SessionControlEvent> pending_event_{
    hw::session_control::SessionControlEvent::kNone};

  /// @brief Set by the attached source's disconnect callback. Triggers a
  /// clean halt in the next loop iteration: the partial episode is discarded,
  /// then the session exits.
  std::atomic<bool> source_disconnected_{false};

  /// @brief Discard the in-flight episode, if any, and return `kStop`.
  ///
  /// Used when the session-control source disconnects. An operator stop and
  /// Ctrl+C keep the partial episode instead.
  UserAction stop_discarding_partial();

  /// @brief Mutex + condvar for the event channel. Replaces the prior
  /// sleep-polling in the recording / reset loops. Also used as the
  /// wakeup surface for `signal_reset_complete()` (kept backward-compatible).
  std::mutex event_mutex_;
  std::condition_variable event_cv_;

  /// @brief Callback the attached source invokes on each detected intent.
  /// Stores the event and wakes both the event condvar and the legacy
  /// reset condvar so either loop wakes promptly.
  void on_source_event(hw::session_control::SessionControlEvent ev);

  /// @brief Callback the attached source invokes when it becomes
  /// permanently unusable (Quest disconnects, stdin closes, etc.).
  /// Flags the disconnect; loops observe it and halt cleanly.
  void on_source_disconnect();

  /// @brief Translate an event + phase into the corresponding UserAction.
  ///
  /// The dispatch table lives here so event sources never need to know
  /// about the session's current phase.
  UserAction interpret_event(
    hw::session_control::SessionControlEvent ev,
    Phase phase);
};

}  // namespace trossen::runtime

#endif  // TROSSEN_SDK__RUNTIME__SESSION_MANAGER_HPP
