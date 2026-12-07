/**
 * @file test_session_manager_stream_rates.cpp
 * @brief Unit tests for SessionManager's "[rates]" line and camera stall stop
 *
 * A fake camera push producer sends 30 frames a second and stops after a set time; a fake
 * arm is polled every 10 ms. monitor_episode() must print per-stream rates, end the session
 * once the camera has sent nothing for camera_stall_timeout, and ignore a shorter gap. With
 * the TrossenMCAP backend, the episode a stall ends must be kept as a finished
 * <id>.mcap.failed holding a trossen_sdk_episode_result record, and not counted as recorded,
 * while an episode stopped normally is saved as <id>.mcap.
 */

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "gtest/gtest.h"
#include "mcap/reader.hpp"
#include "nlohmann/json.hpp"
#include "opencv2/core.hpp"

#include "trossen_sdk/configuration/global_config.hpp"
#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/hw/producer_base.hpp"
#include "trossen_sdk/runtime/session_manager.hpp"

using namespace std::chrono_literals;
using trossen::data::ImageRecord;
using trossen::data::JointStateRecord;
using trossen::data::RecordBase;
using trossen::hw::PolledProducer;
using trossen::hw::PushProducer;
using trossen::runtime::SessionManager;
using trossen::runtime::UserAction;

struct CamMeta : PolledProducer::ProducerMetadata {
  std::string cam;
  nlohmann::ordered_json get_stream_info() const override {
    nlohmann::ordered_json info;
    info["cameras"][cam] = {{"fps", 30}, {"is_depth_map", false}};
    info["cameras"][cam + "_depth"] = {{"fps", 30}, {"is_depth_map", true}};
    return info;
  }
};

// Emits 30 frames a second on its own thread. Frames stop after stop_after (never if zero)
// and resume after resume_after (never if zero), both measured from start().
class FakeCamera : public PushProducer {
public:
  FakeCamera(std::string id, std::chrono::milliseconds stop_after,
             std::chrono::milliseconds resume_after = 0ms)
  : id_(std::move(id)), stop_after_(stop_after), resume_after_(resume_after) {
    meta_ = std::make_shared<CamMeta>();
    meta_->cam = id_;
    meta_->id = id_;
  }
  ~FakeCamera() override { stop(); }
  bool start(const std::function<void(std::shared_ptr<RecordBase>)>& emit) override {
    running_ = true;
    thread_ = std::thread([this, emit]() {
      const auto t0 = std::chrono::steady_clock::now();
      while (running_) {
        const auto t = std::chrono::steady_clock::now() - t0;
        const bool dead = stop_after_ > 0ms && t >= stop_after_ &&
                          (resume_after_ == 0ms || t < resume_after_);
        if (!dead) {
          auto rec = std::make_shared<ImageRecord>();
          rec->id = id_;
          rec->ts = trossen::data::make_timestamp_now();
          rec->width = rec->height = 8;
          rec->channels = 3;
          rec->encoding = "bgr8";
          rec->image = cv::Mat(8, 8, CV_8UC3, cv::Scalar(10, 20, 30));
          emit(rec);
        }
        std::this_thread::sleep_for(33ms);
      }
    });
    return true;
  }
  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  std::shared_ptr<PolledProducer::ProducerMetadata> metadata() const override { return meta_; }

private:
  std::string id_;
  std::chrono::milliseconds stop_after_, resume_after_;
  std::shared_ptr<CamMeta> meta_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

class FakeArm : public PolledProducer {
public:
  void poll(const std::function<void(std::shared_ptr<RecordBase>)>& emit) override {
    auto rec = std::make_shared<JointStateRecord>();
    rec->id = "arm";
    rec->ts = trossen::data::make_timestamp_now();
    rec->positions = {1.0f};
    emit(rec);
  }
  std::shared_ptr<ProducerMetadata> metadata() const override {
    return std::make_shared<ProducerMetadata>();
  }
};

class StreamRatesTest : public ::testing::Test {
protected:
  static void SetUpTestSuite() {
    nlohmann::json config = {{"session_manager", {
      {"type", "session_manager"}, {"max_duration", 6.0}, {"max_episodes", 100},
      {"backend_type", "null"}, {"stream_rates_interval", 0.5}, {"camera_stall_timeout", 2.0}}}};
    trossen::configuration::GlobalConfig::instance().load_from_json(config);
  }

  // Runs one episode and returns its result, the time monitor_episode took, and the output.
  static UserAction run(std::shared_ptr<PushProducer> cam, double* seconds, std::string* out,
                        std::string* err) {
    SessionManager sm;
    sm.add_push_producer(cam);
    sm.add_producer(std::make_shared<FakeArm>(), 10ms);
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    EXPECT_TRUE(sm.start_episode());
    const auto t0 = std::chrono::steady_clock::now();
    const auto action = sm.monitor_episode();
    *seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    sm.shutdown();
    *out = testing::internal::GetCapturedStdout();
    *err = testing::internal::GetCapturedStderr();
    return action;
  }
};

TEST_F(StreamRatesTest, CameraThatStopsEndsTheSession) {
  double s;
  std::string out, err;
  const auto action = run(std::make_shared<FakeCamera>("cam_a", 1000ms), &s, &out, &err);
  std::cout << out << err;
  EXPECT_EQ(action, UserAction::kStop);
  EXPECT_GT(s, 2.5);
  EXPECT_LT(s, 4.0);
  EXPECT_NE(err.find("[session] camera 'cam_a' sent no frames for 2."), std::string::npos);
  EXPECT_NE(err.find(" s; stopping the session and failing the episode in progress."),
            std::string::npos);
  // The null backend writes no file, so the line names none.
  EXPECT_NE(err.find("[session] episode 0 FAILED: camera 'cam_a' sent no frames for 2."),
            std::string::npos);
  EXPECT_NE(out.find("[rates] arm="), std::string::npos);
  EXPECT_NE(out.find("cam_a=0.0"), std::string::npos);
  EXPECT_EQ(out.find("cam_a_depth"), std::string::npos);
}

TEST_F(StreamRatesTest, CameraThatNeverSendsEndsTheSession) {
  double s;
  std::string out, err;
  const auto action = run(std::make_shared<FakeCamera>("cam_b", 1ms), &s, &out, &err);
  std::cout << out << err;
  EXPECT_EQ(action, UserAction::kStop);
  EXPECT_LT(s, 3.0);
  EXPECT_NE(err.find("camera 'cam_b' sent no frames"), std::string::npos);
}

TEST_F(StreamRatesTest, ShortGapDoesNotEndTheSession) {
  double s;
  std::string out, err;
  const auto action = run(std::make_shared<FakeCamera>("cam_c", 1000ms, 2200ms), &s, &out, &err);
  std::cout << out << err;
  EXPECT_NE(action, UserAction::kStop);
  EXPECT_GT(s, 5.5);
  EXPECT_EQ(err.find("sent no frames"), std::string::npos);
}

namespace {

// Files directly in `dir` whose names end in `suffix`.
std::vector<std::filesystem::path> files_ending(const std::filesystem::path& dir,
                                                const std::string& suffix) {
  std::vector<std::filesystem::path> out;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (name.size() >= suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
      out.push_back(entry.path());
    }
  }
  return out;
}

// Opens a finished MCAP through its summary and footer, and returns the fields of each
// metadata record named `name`. Sets *messages to the message count and *topics to the topics.
std::vector<std::map<std::string, std::string>> read_mcap(const std::filesystem::path& path,
                                                          const std::string& name,
                                                          uint64_t* messages,
                                                          std::vector<std::string>* topics) {
  std::vector<std::map<std::string, std::string>> out;
  mcap::McapReader reader;
  if (!reader.open(path.string()).ok()) {
    ADD_FAILURE() << "cannot open " << path;
    return out;
  }
  const auto status = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
  EXPECT_TRUE(status.ok()) << status.message;
  EXPECT_TRUE(reader.footer().has_value());
  EXPECT_TRUE(reader.statistics().has_value());
  *messages = reader.statistics() ? reader.statistics()->messageCount : 0;
  for (const auto& [id, channel] : reader.channels()) topics->push_back(channel->topic);
  const auto range = reader.metadataIndexes().equal_range(name);
  for (auto it = range.first; it != range.second; ++it) {
    mcap::Record record;
    mcap::Metadata metadata;
    if (mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &record).ok() &&
        mcap::McapReader::ParseMetadata(record, &metadata).ok()) {
      out.emplace_back(metadata.metadata.begin(), metadata.metadata.end());
    }
  }
  reader.close();
  return out;
}

bool has_topic(const std::vector<std::string>& topics, const std::string& part) {
  for (const auto& t : topics) {
    if (t.find(part) != std::string::npos) return true;
  }
  return false;
}

}  // namespace

class CameraStallMcapTest : public ::testing::Test {
protected:
  void SetUp() override {
    root_ = std::filesystem::temp_directory_path() /
      ("sm_camera_stall_" + std::to_string(::getpid()));
    std::filesystem::remove_all(root_);
    nlohmann::json config = {
      {"session_manager", {
        {"type", "session_manager"}, {"max_duration", 10.0}, {"max_episodes", 100},
        {"backend_type", "trossen_mcap"}, {"stream_rates_interval", 0.25},
        {"camera_stall_timeout", 1.0}}},
      {"trossen_mcap_backend", {
        {"type", "trossen_mcap_backend"}, {"root", root_.string()},
        {"dataset_id", "camera_stall"}, {"robot_name", "rivet"}}}};
    trossen::configuration::GlobalConfig::instance().load_from_json(config);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  std::filesystem::path dataset() const { return root_ / "camera_stall"; }

  std::filesystem::path root_;
};

TEST_F(CameraStallMcapTest, StalledCameraFailsTheEpisode) {
  int ended_callbacks = 0;
  SessionManager::Stats stats{};
  std::string err;
  UserAction action;
  {
    SessionManager sm;
    sm.add_push_producer(std::make_shared<FakeCamera>("cam_s", 600ms));
    sm.add_producer(std::make_shared<FakeArm>(), 10ms);
    sm.on_episode_ended([&ended_callbacks](const SessionManager::Stats&) { ++ended_callbacks; });
    testing::internal::CaptureStderr();
    ASSERT_TRUE(sm.start_episode());
    action = sm.monitor_episode();
    // monitor_episode() leaves the episode for the caller's shutdown() to end.
    EXPECT_TRUE(sm.is_episode_active());
    sm.shutdown();
    err = testing::internal::GetCapturedStderr();
    std::cout << err;
    stats = sm.stats();
  }
  const uint64_t end_ns = trossen::data::now_real().to_ns();

  EXPECT_EQ(action, UserAction::kStop);
  EXPECT_EQ(stats.total_episodes_completed, 0u);
  EXPECT_EQ(stats.total_episodes_failed, 1u);
  EXPECT_EQ(ended_callbacks, 0);

  // Nothing that looks for *.mcap episodes finds it.
  EXPECT_TRUE(files_ending(dataset(), ".mcap").empty());
  const auto failed = files_ending(dataset(), ".mcap.failed");
  ASSERT_EQ(failed.size(), 1u);
  EXPECT_EQ(stats.current_episode_path, failed[0].string());

  EXPECT_NE(err.find("[session] camera 'cam_s' sent no frames for 1."), std::string::npos);
  EXPECT_NE(err.find("[session] episode 0 FAILED: camera 'cam_s' sent no frames for 1."),
            std::string::npos);
  EXPECT_NE(err.find(" s. Kept as " + failed[0].string() + ", not part of the dataset."),
            std::string::npos);

  // The file is complete and holds the frames before the stall and the result record.
  uint64_t messages = 0;
  std::vector<std::string> topics;
  const auto results = read_mcap(failed[0], "trossen_sdk_episode_result", &messages, &topics);
  EXPECT_GT(messages, 0u);
  EXPECT_TRUE(has_topic(topics, "cam_s"));
  EXPECT_TRUE(has_topic(topics, "arm"));
  ASSERT_EQ(results.size(), 1u);
  const auto& r = results[0];
  EXPECT_EQ(r.at("result"), "failed");
  EXPECT_EQ(r.at("reason"), "camera_stall");
  EXPECT_EQ(r.at("camera_id"), "cam_s");
  EXPECT_EQ(r.at("camera_stall_timeout"), "1");

  // The camera's last frame came about 600 ms after the recording started.
  uint64_t unused = 0;
  std::vector<std::string> unused_topics;
  const auto recording = read_mcap(failed[0], "trossen_sdk_recording", &unused, &unused_topics);
  ASSERT_EQ(recording.size(), 1u);
  const uint64_t start_ns = std::stoull(recording[0].at("recording_start_time"));
  ASSERT_TRUE(r.count("last_frame_time"));
  const uint64_t last_ns = std::stoull(r.at("last_frame_time"));
  EXPECT_GT(last_ns, start_ns + 400'000'000u);
  EXPECT_LT(last_ns, start_ns + 1'000'000'000u);
  EXPECT_LT(last_ns, end_ns);
}

TEST_F(CameraStallMcapTest, NormalStopSavesAnMcap) {
  SessionManager::Stats stats{};
  {
    SessionManager sm;
    sm.add_push_producer(std::make_shared<FakeCamera>("cam_s", 0ms));
    sm.add_producer(std::make_shared<FakeArm>(), 10ms);
    ASSERT_TRUE(sm.start_episode());
    std::this_thread::sleep_for(500ms);
    sm.stop_episode();
    sm.shutdown();
    stats = sm.stats();
  }
  EXPECT_EQ(stats.total_episodes_completed, 1u);
  EXPECT_EQ(stats.total_episodes_failed, 0u);
  EXPECT_TRUE(files_ending(dataset(), ".failed").empty());
  const auto saved = files_ending(dataset(), ".mcap");
  ASSERT_EQ(saved.size(), 1u);
  EXPECT_EQ(stats.current_episode_path, saved[0].string());
  uint64_t messages = 0;
  std::vector<std::string> topics;
  EXPECT_TRUE(read_mcap(saved[0], "trossen_sdk_episode_result", &messages, &topics).empty());
  EXPECT_GT(messages, 0u);
}
