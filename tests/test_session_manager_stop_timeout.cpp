/**
 * @file test_session_manager_stop_timeout.cpp
 * @brief Unit tests for SessionManager's bounded push producer stop
 *
 * A fake camera's thread blocks the way a ZED grab() blocks on a failed camera, so its
 * stop(), which joins that thread, blocks too. The episode must still close within
 * push_producer_stop_timeout with a finalized MCAP file, records the stuck camera emits
 * afterwards must be dropped, and the next start_episode() must be refused. A stop request
 * must end monitor_episode() without waiting for the episode's max_duration.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <unistd.h>

#include "gtest/gtest.h"
#include "mcap/reader.hpp"
#include "nlohmann/json.hpp"

#include "trossen_sdk/configuration/global_config.hpp"
#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/producer_base.hpp"
#include "trossen_sdk/runtime/session_manager.hpp"
#include "trossen_sdk/utils/app_utils.hpp"
#include "trossen_sdk/utils/timed_call.hpp"

using namespace std::chrono_literals;
using trossen::data::JointStateRecord;
using trossen::data::RecordBase;
using trossen::hw::PolledProducer;
using trossen::hw::PushProducer;
using trossen::runtime::SessionManager;
using trossen::runtime::UserAction;

namespace {

std::shared_ptr<JointStateRecord> make_record(const std::string& id) {
  auto rec = std::make_shared<JointStateRecord>();
  rec->id = id;
  rec->ts = trossen::data::make_timestamp_now();
  rec->positions = {1.0f, 2.0f};
  return rec;
}

// Emits a record every 10 ms on its own thread until stopped.
class FakeStream : public PushProducer {
public:
  explicit FakeStream(std::string id) : id_(std::move(id)) {}
  ~FakeStream() override { stop(); }
  bool start(const std::function<void(std::shared_ptr<RecordBase>)>& emit) override {
    running_ = true;
    thread_ = std::thread([this, emit]() {
      while (running_) {
        emit(make_record(id_));
        std::this_thread::sleep_for(10ms);
      }
    });
    return true;
  }
  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  std::shared_ptr<PolledProducer::ProducerMetadata> metadata() const override {
    auto meta = std::make_shared<PolledProducer::ProducerMetadata>();
    meta->id = id_;
    return meta;
  }

private:
  std::string id_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

// Emits records like FakeStream until block() is called. Its thread then waits inside
// "grab" until release(), emits one more record, and exits; stop() joins the thread, so it
// blocks until release(). late_record_queued() reports whether that last record reached the
// sink's queue.
class StuckCamera : public PushProducer {
public:
  explicit StuckCamera(std::string id) : id_(std::move(id)) {}
  ~StuckCamera() override { stop(); }
  bool start(const std::function<void(std::shared_ptr<RecordBase>)>& emit) override {
    running_ = true;
    thread_ = std::thread([this, emit]() {
      while (running_) {
        if (blocked_) {
          std::unique_lock<std::mutex> lock(mutex_);
          cv_.wait(lock, [this] { return released_; });
          lock.unlock();
          auto rec = make_record(id_);
          emit(rec);
          // The sink's queue holds the other reference if the record was enqueued.
          late_record_queued_ = rec.use_count() > 1;
          late_record_emitted_ = true;
          return;
        }
        emit(make_record(id_));
        std::this_thread::sleep_for(10ms);
      }
    });
    return true;
  }
  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  std::shared_ptr<PolledProducer::ProducerMetadata> metadata() const override {
    auto meta = std::make_shared<PolledProducer::ProducerMetadata>();
    meta->id = id_;
    return meta;
  }
  void block() { blocked_ = true; }
  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }
  bool late_record_emitted() const { return late_record_emitted_; }
  bool late_record_queued() const { return late_record_queued_; }

private:
  std::string id_;
  std::atomic<bool> running_{false};
  std::atomic<bool> blocked_{false};
  std::mutex mutex_;
  std::condition_variable cv_;
  bool released_{false};
  std::atomic<bool> late_record_emitted_{false};
  std::atomic<bool> late_record_queued_{false};
  std::thread thread_;
};

class FakeArm : public PolledProducer {
public:
  void poll(const std::function<void(std::shared_ptr<RecordBase>)>& emit) override {
    emit(make_record("arm"));
  }
  std::shared_ptr<ProducerMetadata> metadata() const override {
    return std::make_shared<ProducerMetadata>();
  }
};

bool wait_for(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

}  // namespace

class StopTimeoutTest : public ::testing::Test {
protected:
  void SetUp() override {
    root_ = std::filesystem::temp_directory_path() /
      ("sm_stop_timeout_" + std::to_string(::getpid()));
    nlohmann::json config = {
      {"session_manager", {
        {"type", "session_manager"}, {"max_duration", 60.0}, {"max_episodes", 100},
        {"backend_type", "trossen_mcap"}, {"stream_rates_interval", 0.0},
        {"camera_stall_timeout", 0.0}, {"push_producer_stop_timeout", 1.0}}},
      {"trossen_mcap_backend", {
        {"type", "trossen_mcap_backend"}, {"root", root_.string()},
        {"dataset_id", "stop_timeout"}, {"robot_name", "trossen_solo_ai"}}}};
    trossen::configuration::GlobalConfig::instance().load_from_json(config);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  std::filesystem::path root_;
};

TEST_F(StopTimeoutTest, StuckProducerIsAbandonedAndTheFileIsFinalized) {
  auto stuck = std::make_shared<StuckCamera>("stuck_cam");
  auto healthy = std::make_shared<FakeStream>("healthy_cam");
  std::string path;
  double stop_s = 0.0;
  std::string err;
  {
    SessionManager sm;
    sm.add_push_producer(healthy);
    sm.add_push_producer(stuck);
    sm.add_producer(std::make_shared<FakeArm>(), 10ms);
    sm.on_episode_ended([&path](const SessionManager::Stats& stats) {
      path = stats.current_episode_path;
    });

    ASSERT_TRUE(sm.start_episode());
    std::this_thread::sleep_for(300ms);
    stuck->block();
    std::this_thread::sleep_for(100ms);

    testing::internal::CaptureStderr();
    const auto t0 = std::chrono::steady_clock::now();
    sm.stop_episode();
    stop_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_FALSE(sm.is_episode_active());
    EXPECT_EQ(trossen::utils::abandoned_calls_running(), 1u);

    // The abandoned producer cannot be restarted, so no further episode starts.
    EXPECT_FALSE(sm.start_episode());
    sm.shutdown();
    err = testing::internal::GetCapturedStderr();
    std::cout << err;
  }
  // The SessionManager is gone; the producer's stop() is still running and holds it.

  EXPECT_GE(stop_s, 0.9);
  EXPECT_LT(stop_s, 2.5);
  EXPECT_NE(err.find("[session] push producer 'stuck_cam' did not stop within 1 s"),
            std::string::npos);
  EXPECT_NE(err.find("start_episode() refused: push producer 'stuck_cam'"), std::string::npos);

  // The episode's MCAP has its summary and footer.
  ASSERT_FALSE(path.empty());
  mcap::McapReader reader;
  ASSERT_TRUE(reader.open(path).ok()) << path;
  const auto status = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
  ASSERT_TRUE(status.ok()) << status.message;
  ASSERT_TRUE(reader.footer().has_value());
  ASSERT_TRUE(reader.statistics().has_value());
  EXPECT_GT(reader.statistics()->messageCount, 0u);
  std::set<std::string> topics;
  for (const auto& [id, channel] : reader.channels()) topics.insert(channel->topic);
  bool has_healthy = false, has_stuck = false, has_arm = false;
  for (const auto& topic : topics) {
    has_healthy |= topic.find("healthy_cam") != std::string::npos;
    has_stuck |= topic.find("stuck_cam") != std::string::npos;
    has_arm |= topic.find("arm") != std::string::npos;
  }
  EXPECT_TRUE(has_healthy);
  EXPECT_TRUE(has_stuck);
  EXPECT_TRUE(has_arm);
  reader.close();

  // The stuck "grab" returns: its record is dropped, its thread exits, and the stop() that
  // was left running returns.
  stuck->release();
  ASSERT_TRUE(wait_for([] { return trossen::utils::abandoned_calls_running() == 0; }, 2000ms));
  EXPECT_TRUE(stuck->late_record_emitted());
  EXPECT_FALSE(stuck->late_record_queued());
}

TEST_F(StopTimeoutTest, StopRequestEndsMonitorEpisode) {
  SessionManager sm;
  sm.add_push_producer(std::make_shared<FakeStream>("cam_a"));
  ASSERT_TRUE(sm.start_episode());
  std::thread requester([] {
    std::this_thread::sleep_for(300ms);
    trossen::utils::g_stop_requested = true;
  });
  const auto t0 = std::chrono::steady_clock::now();
  const auto action = sm.monitor_episode();
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  requester.join();
  trossen::utils::g_stop_requested = false;
  EXPECT_EQ(action, UserAction::kStop);
  // The episode's max_duration is 60 s.
  EXPECT_LT(s, 1.0);
  // The caller's shutdown() saves the episode.
  EXPECT_TRUE(sm.is_episode_active());
  sm.shutdown();
  EXPECT_FALSE(sm.is_episode_active());
}

TEST_F(StopTimeoutTest, ProducersThatStopInTimeAreNotAbandoned) {
  auto a = std::make_shared<FakeStream>("cam_a");
  auto b = std::make_shared<FakeStream>("cam_b");
  SessionManager sm;
  sm.add_push_producer(a);
  sm.add_push_producer(b);
  ASSERT_TRUE(sm.start_episode());
  std::this_thread::sleep_for(100ms);
  const auto t0 = std::chrono::steady_clock::now();
  sm.stop_episode();
  EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), 0.9);
  EXPECT_EQ(trossen::utils::abandoned_calls_running(), 0u);
  // Both producers can be started again.
  ASSERT_TRUE(sm.start_episode());
  sm.stop_episode();
  sm.shutdown();
}
