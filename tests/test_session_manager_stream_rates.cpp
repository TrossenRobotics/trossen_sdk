/**
 * @file test_session_manager_stream_rates.cpp
 * @brief Unit tests for SessionManager's "[rates]" line and camera stall stop
 *
 * A fake camera push producer sends 30 frames a second and stops after a set time; a fake
 * arm is polled every 10 ms. monitor_episode() must print per-stream rates, end the session
 * once the camera has sent nothing for camera_stall_timeout, and ignore a shorter gap.
 */

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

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
  EXPECT_NE(err.find("[session] camera 'cam_a' sent no frames for 2 s; stopping the session"),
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
