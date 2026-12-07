/**
 * @file test_trossen_mcap_backend.cpp
 * @brief Unit tests for TrossenMCAPBackend
 */

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <unistd.h>

#include "gtest/gtest.h"
#include "mcap/reader.hpp"
#include "opencv2/core.hpp"

#include "trossen_sdk/configuration/global_config.hpp"
#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/configuration/loaders/json_loader.hpp"
#include "trossen_sdk/io/backend_registry.hpp"
#include "trossen_sdk/io/backends/trossen_mcap/trossen_mcap_backend.hpp"

using trossen::io::BackendRegistry;

// Test fixture to load configuration before running tests
class TrossenMCAPBackendTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    // Tests run from build/tests directory, so we need to go up two levels
    const std::string config_path = "../../tests/test_config.json";

    if (!std::filesystem::exists(config_path)) {
      std::cerr << "Warning: " << config_path << " not found" << std::endl;
      std::cerr << "Current directory: " << std::filesystem::current_path() << std::endl;
      return;
    }

    try {
      auto j = trossen::configuration::JsonLoader::load(config_path);
      trossen::configuration::GlobalConfig::instance().load_from_json(j);
    } catch (const std::exception& e) {
      std::cerr << "Error loading config: " << e.what() << std::endl;
    }
  }
};

// Confirms a non-empty task_description ends up in the recorded .mcap file.
TEST_F(TrossenMCAPBackendTest, TaskDescriptionWrittenToMetadata) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);

  // Restores GlobalConfig on scope exit, so this test can't leak state into
  // others even if an assertion below fails.
  struct ConfigRestorer {
    trossen::configuration::TrossenMCAPBackendConfig* cfg;
    std::string root;
    std::string dataset_id;
    std::string task_description;
    ~ConfigRestorer() {
      cfg->root = root;
      cfg->dataset_id = dataset_id;
      cfg->task_description = task_description;
    }
  } restorer{cfg.get(), cfg->root, cfg->dataset_id, cfg->task_description};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "task_description_test";
  cfg->task_description = "pick up the cube";

  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);  // clear any file left by a previous run

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  // ASSERT so we don't fall through to directory_iterator (which throws) if open failed.
  ASSERT_TRUE(backend->open());
  backend->close();

  // Episode filenames are a UUID, so discover the single episode file rather than
  // asserting a fixed name.
  std::filesystem::path mcap_path;
  const std::regex episode_pattern(
    R"([0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}\.mcap)");
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.is_regular_file() &&
        std::regex_match(entry.path().filename().string(), episode_pattern)) {
      ASSERT_TRUE(mcap_path.empty()) << "More than one episode file was written";
      mcap_path = entry.path();
    }
  }
  ASSERT_FALSE(mcap_path.empty()) << "No <uuid>.mcap file was written";

  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());
  EXPECT_NE(contents.find("task_description"), std::string::npos);
  EXPECT_NE(contents.find("pick up the cube"), std::string::npos);
}

// Confirms the episode id is a canonical UUIDv7 (version 7, variant 0b10) and unique.
TEST(EpisodeId, FormatAndUniqueness) {
  const std::regex uuid_v7(
    R"([0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12})");

  std::set<std::string> seen;
  for (int i = 0; i < 1000; ++i) {
    const std::string id = trossen::io::backends::generate_episode_id();
    EXPECT_TRUE(std::regex_match(id, uuid_v7)) << "Bad id: " << id;
    EXPECT_TRUE(seen.insert(id).second) << "Duplicate id: " << id;
  }
}

// UUIDv7 leads with a millisecond timestamp, so ids generated later sort lexicographically
// after earlier ones -- the property the cloud relies on to list episodes chronologically.
TEST(EpisodeId, IsTimeOrdered) {
  const std::string earlier = trossen::io::backends::generate_episode_id();
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  const std::string later = trossen::io::backends::generate_episode_id();
  EXPECT_LT(earlier, later) << earlier << " should sort before " << later;
}

// Restores GlobalConfig root/dataset_id on scope exit so a test can't leak state.
namespace {
struct RootDatasetRestorer {
  trossen::configuration::TrossenMCAPBackendConfig* cfg;
  std::string root;
  std::string dataset_id;
  ~RootDatasetRestorer() {
    cfg->root = root;
    cfg->dataset_id = dataset_id;
  }
};
}  // namespace

// A live backend that opened a file discards exactly that file via its stored path.
TEST_F(TrossenMCAPBackendTest, DiscardEpisodeRemovesOwnOpenFile) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "discard_own_test";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());
  const std::filesystem::path file = backend->current_output_path();
  ASSERT_FALSE(file.empty());
  ASSERT_TRUE(std::filesystem::exists(file));

  backend->discard_episode();
  EXPECT_FALSE(std::filesystem::exists(file)) << "discard should remove the backend's own file";
}

// A fresh backend that never opened a file (as SessionManager::discard_last_episode creates
// for the re-record path) has no stored path, so discard deletes the most recently written
// episode file -- the just-finished one -- and leaves older episodes untouched.
TEST_F(TrossenMCAPBackendTest, DiscardEpisodeRemovesLatestEpisodeFile) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "discard_latest_test";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  // Record two completed episodes.
  auto first_backend = BackendRegistry::create("trossen_mcap");
  ASSERT_TRUE(first_backend->open());
  const std::filesystem::path first = first_backend->current_output_path();
  first_backend->close();

  auto second_backend = BackendRegistry::create("trossen_mcap");
  ASSERT_TRUE(second_backend->open());
  const std::filesystem::path second = second_backend->current_output_path();
  second_backend->close();

  ASSERT_NE(first, second);
  ASSERT_TRUE(std::filesystem::exists(first));
  ASSERT_TRUE(std::filesystem::exists(second));

  // Make `first` unambiguously older so `second` is deterministically the latest, regardless
  // of filesystem timestamp resolution. Use the error_code overload so a filesystem that
  // rejects the call fails this assertion cleanly instead of throwing out of the test.
  std::error_code ec;
  std::filesystem::last_write_time(
    first, std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10), ec);
  ASSERT_FALSE(ec) << "failed to backdate episode mtime: " << ec.message();

  // Fresh backend -> empty path_ -> discard falls back to deleting the newest episode.
  auto discarder = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(discarder, nullptr);
  discarder->discard_episode();

  EXPECT_FALSE(std::filesystem::exists(second)) << "latest episode should be removed";
  EXPECT_TRUE(std::filesystem::exists(first)) << "older episode should be kept";
}

// scan_existing_episodes() must count both new UUID names and legacy zero-padded
// names, so resume/max_episodes gating stays correct on datasets recorded by older SDKs.
TEST_F(TrossenMCAPBackendTest, ScanCountsLegacyAndNewEpisodeFiles) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "scan_legacy_test";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);
  std::filesystem::create_directories(episode_dir);

  // Two legacy zero-padded episodes, one new UUID-named episode, and a non-episode file.
  for (const std::string& name : {"episode_000000.mcap", "episode_000001.mcap",
                                  "0190b3c2-1a2b-7c3d-8e4f-5a6b7c8d9e0f.mcap", "notes.txt"}) {
    std::ofstream(episode_dir / name).put('x');
  }

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  EXPECT_EQ(backend->scan_existing_episodes(), 3u);
}

#ifdef TROSSEN_ENABLE_VIDEO_ENCODE
// Restores every video-related config field a test below touches, on top of what
// RootDatasetRestorer already covers -- so a video test can't leak "image_encoding
// = video" into a later test that assumes the raw-image default.
namespace {
struct VideoConfigRestorer {
  trossen::configuration::TrossenMCAPBackendConfig* cfg;
  std::string root;
  std::string dataset_id;
  std::string image_encoding;
  std::string video_encoder;
  ~VideoConfigRestorer() {
    cfg->root = root;
    cfg->dataset_id = dataset_id;
    cfg->image_encoding = image_encoding;
    cfg->video_encoder = video_encoder;
  }
};
}  // namespace

// image_encoding="video" must make the color channel a real foxglove.CompressedVideo
// stream (h264), not silently keep writing RawImage.
TEST_F(TrossenMCAPBackendTest, RecordsCompressedVideoForColorCameras) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  VideoConfigRestorer restorer{
    cfg.get(), cfg->root, cfg->dataset_id, cfg->image_encoding, cfg->video_encoder};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "video_color_test";
  cfg->image_encoding = "video";
  // Pin the software encoder: hardware availability varies per machine and this
  // test is about the backend's wiring, not which encoder a rig happens to have.
  cfg->video_encoder = "x264";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  // BackendRegistry::create() returns the polymorphic Backend base pointer; stats()
  // is a TrossenMCAPBackend-specific accessor, not part of that base interface.
  auto mcap_backend =
    std::dynamic_pointer_cast<trossen::io::backends::TrossenMCAPBackend>(backend);
  ASSERT_NE(mcap_backend, nullptr);
  ASSERT_TRUE(backend->open());

  trossen::data::ImageRecord img;
  img.id = "cam_color";
  img.width = 64;
  img.height = 48;
  img.channels = 3;
  img.encoding = "bgr8";
  img.image = cv::Mat(48, 64, CV_8UC3, cv::Scalar(30, 60, 90));

  constexpr int kFrames = 5;
  for (int i = 0; i < kFrames; ++i) {
    backend->write(img);
  }
  backend->close();

  EXPECT_EQ(mcap_backend->stats().images_written, static_cast<uint64_t>(kFrames));

  std::filesystem::path mcap_path;
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.path().extension() == ".mcap") {
      mcap_path = entry.path();
      break;
    }
  }
  ASSERT_FALSE(mcap_path.empty());
  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());
  EXPECT_NE(contents.find("CompressedVideo"), std::string::npos)
    << "channel should be registered with the CompressedVideo schema";
  EXPECT_NE(contents.find("h264"), std::string::npos)
    << "video_format metadata should record h264 for a color stream";
}

// Frames arriving faster than a stream can encode them must be dropped and counted once its
// queue is full, not held in memory: every frame is either written or counted as dropped.
TEST_F(TrossenMCAPBackendTest, DropsVideoFramesWhenEncodeQueueIsFull) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  VideoConfigRestorer restorer{
    cfg.get(), cfg->root, cfg->dataset_id, cfg->image_encoding, cfg->video_encoder};
  const int saved_queue_frames = cfg->video_queue_frames;

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "video_queue_test";
  cfg->image_encoding = "video";
  cfg->video_encoder = "x264";
  cfg->video_queue_frames = 2;
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  auto mcap_backend =
    std::dynamic_pointer_cast<trossen::io::backends::TrossenMCAPBackend>(backend);
  ASSERT_NE(mcap_backend, nullptr);
  ASSERT_TRUE(backend->open());

  // Full camera resolution, so each encode takes far longer than one write() call.
  trossen::data::ImageRecord img;
  img.id = "cam_color";
  img.width = 1920;
  img.height = 1200;
  img.channels = 3;
  img.encoding = "bgr8";
  img.image = cv::Mat(1200, 1920, CV_8UC3, cv::Scalar(30, 60, 90));

  constexpr uint64_t kFrames = 100;
  for (uint64_t i = 0; i < kFrames; ++i) {
    backend->write(img);
  }
  backend->close();
  cfg->video_queue_frames = saved_queue_frames;

  const auto stats = mcap_backend->stats();
  EXPECT_GT(stats.video_frames_dropped, 0u);
  EXPECT_GE(stats.images_written, 2u) << "queued frames are still encoded on close";
  EXPECT_EQ(stats.images_written + stats.video_frames_dropped, kFrames);
}

// Every camera frame gets a companion message on <camera>/meta carrying the device
// capture time, which the Foxglove image schemas have no field for.
TEST_F(TrossenMCAPBackendTest, WritesDeviceTimestampOnCameraMetaTopic) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  VideoConfigRestorer restorer{
    cfg.get(), cfg->root, cfg->dataset_id, cfg->image_encoding, cfg->video_encoder};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "frame_meta_test";
  cfg->image_encoding = "video";
  cfg->video_encoder = "x264";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());

  trossen::data::ImageRecord img;
  img.id = "cam_color";
  img.width = 64;
  img.height = 48;
  img.channels = 3;
  img.encoding = "bgr8";
  img.image = cv::Mat(48, 64, CV_8UC3, cv::Scalar(30, 60, 90));
  img.ts.realtime = trossen::data::now_real();
  img.ts.monotonic = trossen::data::now_mono();
  img.ts.device = trossen::data::Timespec::from_ns(1'234'567'890ull);
  img.ts.device_clock = trossen::data::DeviceClock::Uptime;

  constexpr int kFrames = 5;
  for (int i = 0; i < kFrames; ++i) {
    img.seq = static_cast<uint64_t>(i);
    backend->write(img);
  }
  backend->close();

  std::filesystem::path mcap_path;
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.path().extension() == ".mcap") {
      mcap_path = entry.path();
      break;
    }
  }
  ASSERT_FALSE(mcap_path.empty());
  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());
  EXPECT_NE(contents.find("/cameras/cam_color/meta"), std::string::npos)
    << "a parallel meta topic should exist for the camera";
  EXPECT_NE(contents.find("FrameMeta"), std::string::npos)
    << "the meta channel should be registered with the FrameMeta schema";
  EXPECT_NE(contents.find("DeviceClock"), std::string::npos)
    << "the schema should carry the device clock enum so the domain is readable";
}

// A record that carries a companion depth_image alongside its primary color frame
// must land in its own lossless H.265 video channel, distinct from the color
// stream's H.264 channel.
TEST_F(TrossenMCAPBackendTest, RecordsDepthPlaneAsLosslessVideoChannel) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  VideoConfigRestorer restorer{
    cfg.get(), cfg->root, cfg->dataset_id, cfg->image_encoding, cfg->video_encoder};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "video_depth_test";
  cfg->image_encoding = "video";
  // "x264" resolves to the software encoder appropriate for whichever codec is
  // actually requested (libx264 for color, libx265 for depth); see
  // resolve_candidates() in video_encoder.cpp.
  cfg->video_encoder = "x264";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  auto mcap_backend =
    std::dynamic_pointer_cast<trossen::io::backends::TrossenMCAPBackend>(backend);
  ASSERT_NE(mcap_backend, nullptr);
  ASSERT_TRUE(backend->open());

  trossen::data::ImageRecord img;
  img.id = "cam_rgbd";
  img.width = 64;
  img.height = 48;
  img.channels = 3;
  img.encoding = "bgr8";
  img.image = cv::Mat(48, 64, CV_8UC3, cv::Scalar(30, 60, 90));
  img.depth_image = cv::Mat(48, 64, CV_16UC1, cv::Scalar(1500));
  img.depth_scale = 0.001f;

  backend->write(img);
  backend->close();

  EXPECT_EQ(mcap_backend->stats().images_written, 1u);
  if (mcap_backend->stats().depth_images_written == 0) {
    GTEST_SKIP() << "libx265 not available in this ffmpeg build";
  }
  EXPECT_EQ(mcap_backend->stats().depth_images_written, 1u);

  std::filesystem::path mcap_path;
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.path().extension() == ".mcap") {
      mcap_path = entry.path();
      break;
    }
  }
  ASSERT_FALSE(mcap_path.empty());
  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());
  EXPECT_NE(contents.find("h264"), std::string::npos) << "color channel should be h264";
  EXPECT_NE(contents.find("h265"), std::string::npos) << "depth channel should be h265";
}
#endif  // TROSSEN_ENABLE_VIDEO_ENCODE

// lift_velocity is the one Odometry2D field a SLATE never sets, so a mistake in
// either half of its path -- the .proto declaration or the write hunk -- is
// invisible on every existing rig and only shows up as a silently zeroed column
// in a Rivet dataset. Assert both halves against the bytes on disk.
TEST_F(TrossenMCAPBackendTest, LiftVelocityReachesTheFile) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};
  const std::string saved_compression = cfg->compression;

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "lift_velocity_test";
  // Uncompressed so the payload bytes below can be searched for directly; the
  // restorer above does not cover this field. Empty rather than "none": the
  // backend maps only the empty string to McapCompression::None, and any other
  // unrecognised value warns before falling back to it.
  cfg->compression = "";

  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());

  // A value with no zero bytes in its IEEE-754 encoding, so the byte pattern
  // searched for below cannot collide with padding or an unset field.
  constexpr float kLift = 1234.5f;
  trossen::data::Odometry2DRecord rec;
  rec.id = "rivet_base";
  rec.lift_velocity = kLift;
  backend->write(rec);
  backend->close();
  cfg->compression = saved_compression;

  std::filesystem::path mcap_path;
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.is_regular_file() && entry.path().extension() == ".mcap") {
      mcap_path = entry.path();
    }
  }
  ASSERT_FALSE(mcap_path.empty()) << "No .mcap file was written";

  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());

  // The embedded schema must declare the field, or a consumer cannot decode it
  // however faithfully we serialise it.
  EXPECT_NE(contents.find("lift_velocity"), std::string::npos)
    << "Odometry2D schema in the .mcap does not declare lift_velocity";

  // proto3 field 5, wire type 5 (32-bit) => tag byte 0x2d, then the float
  // little-endian. Its presence proves write_odometry_2d_record() set it.
  std::string expected(1, '\x2d');
  expected.append(reinterpret_cast<const char*>(&kLift), sizeof(kLift));
  EXPECT_NE(contents.find(expected), std::string::npos)
    << "serialised Odometry2D message does not carry lift_velocity=" << kLift;
}

// Writes one IMU record and checks the .mcap holds the Imu schema and the
// serialised acceleration value.
TEST_F(TrossenMCAPBackendTest, ImuRecordReachesTheFile) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};
  const std::string saved_compression = cfg->compression;

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "imu_record_test";
  // Uncompressed, so the payload bytes can be searched for directly.
  cfg->compression = "";

  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());

  // A value with no zero bytes in its IEEE-754 encoding, so the byte pattern
  // searched for below cannot match padding or an unset field.
  constexpr double kAccelZ = 9.8123456789;
  trossen::data::ImuRecord rec;
  rec.id = "base_imu";
  rec.linear_acceleration_z = kAccelZ;
  rec.device_sequence = 1234;
  backend->write(rec);

  auto* mcap = dynamic_cast<trossen::io::backends::TrossenMCAPBackend*>(backend.get());
  ASSERT_NE(mcap, nullptr);
  EXPECT_EQ(mcap->stats().imu_written, 1u);

  backend->close();
  cfg->compression = saved_compression;

  std::filesystem::path mcap_path;
  for (const auto& entry : std::filesystem::directory_iterator(episode_dir)) {
    if (entry.is_regular_file() && entry.path().extension() == ".mcap") {
      mcap_path = entry.path();
    }
  }
  ASSERT_FALSE(mcap_path.empty()) << "No .mcap file was written";

  std::ifstream mcap_file(mcap_path, std::ios::binary);
  const std::string contents(
    (std::istreambuf_iterator<char>(mcap_file)), std::istreambuf_iterator<char>());

  EXPECT_NE(contents.find("trossen_sdk.msg.Imu"), std::string::npos)
    << "the .mcap has no Imu schema";
  EXPECT_NE(contents.find("base_imu/imu"), std::string::npos)
    << "the .mcap has no base_imu/imu topic";

  // proto3 field 12, wire type 1 (64-bit) => tag byte 0x61, then the double
  // little-endian.
  std::string expected(1, '\x61');
  expected.append(reinterpret_cast<const char*>(&kAccelZ), sizeof(kAccelZ));
  EXPECT_NE(contents.find(expected), std::string::npos)
    << "serialised Imu message does not carry linear_acceleration_z=" << kAccelZ;
}

namespace {

// The fields of every metadata record named `name` in a finished MCAP file, read through its
// summary, so the summary and footer must be intact.
std::vector<std::map<std::string, std::string>> read_metadata(const std::filesystem::path& path,
                                                              const std::string& name) {
  std::vector<std::map<std::string, std::string>> out;
  mcap::McapReader reader;
  if (!reader.open(path.string()).ok()) {
    ADD_FAILURE() << "cannot open " << path;
    return out;
  }
  const auto status = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
  EXPECT_TRUE(status.ok()) << status.message;
  EXPECT_TRUE(reader.footer().has_value());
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

}  // namespace

// A failed episode is finished with its result record, then renamed to <id>.mcap.failed, where
// neither the episode count nor the re-record discard finds it.
TEST_F(TrossenMCAPBackendTest, FailedEpisodeIsKeptAsMcapFailedWithItsResult) {
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "failed_episode_test";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());
  const std::filesystem::path mcap_path = backend->current_output_path();
  trossen::data::JointStateRecord rec;
  rec.id = "follower_left";
  rec.ts = trossen::data::make_timestamp_now();
  rec.positions = {0.5f};
  backend->write(rec);

  const std::map<std::string, std::string> result{
    {"result", "failed"}, {"reason", "camera_stall"}, {"camera_id", "camera_left"}};
  EXPECT_TRUE(backend->fail_episode(result));
  backend->close();

  std::filesystem::path failed_path = mcap_path;
  failed_path += ".failed";
  EXPECT_FALSE(std::filesystem::exists(mcap_path));
  ASSERT_TRUE(std::filesystem::exists(failed_path));
  EXPECT_EQ(backend->current_output_path(), failed_path.string());

  const auto results = read_metadata(failed_path, "trossen_sdk_episode_result");
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0], result);
  EXPECT_EQ(read_metadata(failed_path, "trossen_sdk_recording").size(), 1u);

  auto other = BackendRegistry::create("trossen_mcap");
  EXPECT_EQ(other->scan_existing_episodes(), 0u);
  other->discard_episode();
  EXPECT_TRUE(std::filesystem::exists(failed_path));

  // A later close() of the same backend does not write or rename again.
  backend->close();
  EXPECT_TRUE(std::filesystem::exists(failed_path));
}

// When the rename fails, the error is printed and the finished file keeps its name.
TEST_F(TrossenMCAPBackendTest, FailedEpisodeKeepsItsNameWhenTheRenameFails) {
  if (::geteuid() == 0) GTEST_SKIP() << "root can rename in a read-only directory";
  auto cfg = trossen::configuration::GlobalConfig::instance()
               .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
                 "trossen_mcap_backend");
  ASSERT_NE(cfg, nullptr);
  RootDatasetRestorer restorer{cfg.get(), cfg->root, cfg->dataset_id};

  cfg->root = std::filesystem::temp_directory_path().string();
  cfg->dataset_id = "failed_episode_rename_test";
  const auto episode_dir = std::filesystem::path(cfg->root) / cfg->dataset_id;
  std::filesystem::remove_all(episode_dir);

  auto backend = BackendRegistry::create("trossen_mcap");
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->open());
  const std::filesystem::path mcap_path = backend->current_output_path();
  EXPECT_TRUE(backend->fail_episode({{"result", "failed"}, {"reason", "camera_stall"}}));

  // The open file can still be written, but no entry in the directory can be renamed.
  std::filesystem::permissions(episode_dir, std::filesystem::perms::owner_read |
                                              std::filesystem::perms::owner_exec);
  testing::internal::CaptureStderr();
  backend->close();
  const std::string err = testing::internal::GetCapturedStderr();
  std::filesystem::permissions(episode_dir, std::filesystem::perms::owner_all);

  EXPECT_NE(err.find("could not rename the failed episode"), std::string::npos) << err;
  EXPECT_TRUE(std::filesystem::exists(mcap_path));
  EXPECT_EQ(backend->current_output_path(), mcap_path.string());
  EXPECT_EQ(read_metadata(mcap_path, "trossen_sdk_episode_result").size(), 1u);
  std::filesystem::remove_all(episode_dir);
}
