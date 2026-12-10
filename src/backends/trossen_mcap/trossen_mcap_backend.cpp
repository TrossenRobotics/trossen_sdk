/**
 * @file trossen_mcap_backend.cpp
 * @brief Implementation of TrossenMCAPBackend for Trossen SDK.
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <system_error>
#include <unordered_set>
#include <utility>

#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "google/protobuf/descriptor.h"
#include "google/protobuf/descriptor.pb.h"
#include "opencv2/imgcodecs.hpp"
#include "opencv2/imgproc.hpp"

#include "FrameMeta.pb.h"
#include "JointState.pb.h"
#include "Imu.pb.h"
#include "Log.pb.h"
#include "Odometry2D.pb.h"
#include "nlohmann/json.hpp"
#include "trossen_sdk/data/record.hpp"
#include "trossen_sdk/io/backend_registry.hpp"
#include "trossen_sdk/io/backends/trossen_mcap/trossen_mcap_backend.hpp"
#include "trossen_sdk/io/backends/trossen_mcap/trossen_mcap_schemas.hpp"
#include "trossen_sdk/version.hpp"

namespace trossen::io::backends {

REGISTER_BACKEND(TrossenMCAPBackend, "trossen_mcap")

namespace {

/// @brief The bitstream format ("h264" or "h265") this backend encodes a camera stream with.
/// @param cfg The backend config, whose `video_codec` sets the color codec.
/// @param depth True for a depth stream, which is always lossless H.265.
/// @return The format name written to channel and recording metadata.
const char* recorded_video_format(
  const trossen::configuration::TrossenMCAPBackendConfig& cfg, bool depth) {
  return utils::video_codec_format(
    depth || cfg.color_is_h265() ? utils::VideoCodec::H265 : utils::VideoCodec::H264);
}

}  // namespace

TrossenMCAPBackend::TrossenMCAPBackend(
  const ProducerMetadataList& producer_metadata)
  : io::Backend(), producer_metadata_(producer_metadata) {
  // This allows us to access the global configuration for the TrossenMCAP backend
  // without passing it explicitly.
  cfg_ = trossen::configuration::GlobalConfig::instance()
           .get_as<trossen::configuration::TrossenMCAPBackendConfig>(
             "trossen_mcap_backend");
  if (!cfg_) {
        std::cerr << "Backend config not found!" << std::endl;
        return;
  }
  // If the root path is empty, set to default
  if (cfg_->root.empty()) {
      cfg_->root = trossen::io::backends::get_default_root_path().string();
  }
  // Print the stored values
  std::cout << "================= TrossenMCAP Backend Config =================" << std::endl;
  std::cout << "Root Dir: " << cfg_->root << std::endl;
  std::cout << "Robot Name: " << cfg_->robot_name << std::endl;
  std::cout << "Chunk Size Bytes: " << cfg_->chunk_size_bytes << std::endl;
  std::cout << "Compression: " << cfg_->compression << std::endl;
  std::cout << "Dataset ID: " << cfg_->dataset_id << std::endl;
  if (!cfg_->task_description.empty()) {
    std::cout << "Task Description: " << cfg_->task_description << std::endl;
  }
  if (cfg_->video_forward) {
    std::cout << "Video Forward: port " << cfg_->video_forward->port << ", streams";
    for (const auto& id : cfg_->video_forward->streams) std::cout << " " << id;
    std::cout << std::endl;
  }
  std::cout << "======================================================" << std::endl;
  }
TrossenMCAPBackend::~TrossenMCAPBackend() { close(); }

void TrossenMCAPBackend::stop_video_streams(bool drain) {
  // Take the streams out under the lock, then join without it: a draining thread takes
  // writer_mutex_ to log each frame it finishes.
  std::unordered_map<std::string, std::unique_ptr<VideoStream>> streams;
  {
    std::scoped_lock lk(writer_mutex_);
    streams.swap(video_streams_);
  }
  for (auto& [id, stream] : streams) {
    {
      std::scoped_lock lk(stream->mutex);
      stream->stopping = true;
      stream->drain = drain;
    }
    stream->cv.notify_one();
  }
  for (auto& [id, stream] : streams) {
    if (stream->thread.joinable()) stream->thread.join();
    if (stream->dropped > 0) {
      std::cerr << "Video: dropped " << stream->dropped << " frames for " << id
                << " this episode; the encoder could not keep up\n";
    }
  }
}

void TrossenMCAPBackend::reset_forwarder() {
  // Runs after stop_video_streams(), so no encoder thread can still call forward().
  if (!forwarder_) return;
  const std::vector<std::string> seen = forwarder_->streams_seen();
  for (const auto& id : cfg_->video_forward->streams) {
    if (std::find(seen.begin(), seen.end(), id) == seen.end()) {
      std::cerr << "trossen_mcap_backend 'video_forward': stream '" << id
                << "' had no video this episode; check the id against the camera stream ids\n";
    }
  }
  forwarder_.reset();
}

void TrossenMCAPBackend::preprocess_episode()
{
  // No-op Delete If not needed
}

bool TrossenMCAPBackend::open() {
  std::scoped_lock lk(writer_mutex_);

  // Early return if already opened
  if (opened_) {
    return true;
  }

  // Validate the requested camera format before creating anything. A typo, or a
  // video request against a build without the encoder, fails the episode here
  // rather than silently writing raw frames, which would only surface much
  // later, at conversion time, as a dataset nobody asked for.
  if (!cfg_->image_encoding_is_valid()) {
    std::cerr << "Unknown image_encoding \"" << cfg_->image_encoding << "\" (expected \""
              << trossen::configuration::TROSSEN_MCAP_IMAGE_ENCODING_RAW << "\" or \""
              << trossen::configuration::TROSSEN_MCAP_IMAGE_ENCODING_VIDEO << "\")\n";
    return false;
  }
  if (cfg_->records_video() && !cfg_->video_codec_is_valid()) {
    std::cerr << "Unknown video_codec \"" << cfg_->video_codec << "\" (expected \""
              << trossen::configuration::TROSSEN_MCAP_VIDEO_CODEC_H264 << "\" or \""
              << trossen::configuration::TROSSEN_MCAP_VIDEO_CODEC_H265 << "\")\n";
    return false;
  }
#ifndef TROSSEN_ENABLE_VIDEO_ENCODE
  if (cfg_->records_video()) {
    std::cerr << "image_encoding is \"video\" but this SDK was built without "
                 "TROSSEN_ENABLE_VIDEO_ENCODE; rebuild with "
                 "-DTROSSEN_ENABLE_VIDEO_ENCODE=ON or set image_encoding to \"raw\"\n";
    return false;
  }
#endif

  const std::filesystem::path dataset_dir = std::filesystem::path(cfg_->root) / cfg_->dataset_id;
  do {
    path_ = dataset_dir / (trossen::io::backends::generate_episode_id() + ".mcap");
  } while (std::filesystem::exists(path_));

  // Create Foxglove context
  context_ = foxglove::Context::create();

  // Store path as string
  std::string path_str = path_.string();

  // Configure MCAP writer options
  foxglove::McapWriterOptions opts;
  opts.context = context_;
  opts.path = path_str;
  opts.profile = "trossen";
  opts.chunk_size = cfg_->chunk_size_bytes;

  if (cfg_->compression == "zstd") {
    opts.compression = foxglove::McapCompression::Zstd;
  } else if (cfg_->compression == "lz4") {
    opts.compression = foxglove::McapCompression::Lz4;
  } else if (cfg_->compression.empty()) {
    opts.compression = foxglove::McapCompression::None;
  } else {
    std::cerr << "Unknown compression option: " << cfg_->compression << " (falling back to none)\n";
    opts.compression = foxglove::McapCompression::None;
  }
  // Check if the output path parent directory exists
  auto parent_path = path_.parent_path();
  if (!parent_path.empty() && !std::filesystem::exists(parent_path)) {
    try {
      std::filesystem::create_directories(parent_path);
    } catch (const std::exception& e) {
      std::cerr << "Failed to create parent directories for MCAP file at "
                << parent_path << ": " << e.what() << "\n";
      return false;
    }
  }

  // Open mcap writer
  auto writer_result = foxglove::McapWriter::create(opts);
  if (!writer_result.has_value()) {
    std::cerr << "Failed to open MCAP file: " << foxglove::strerror(writer_result.error()) << "\n";
    return false;
  }
  writer_ = std::move(writer_result.value());
  opened_ = true;

  register_schemas_once();

  // Write MCAP file-level metadata
  std::map<std::string, std::string> metadata;
  metadata["tool_version"] = trossen::core::version();
  metadata["dataset_id"] = cfg_->dataset_id;
  metadata["robot_name"] = cfg_->robot_name;
  // Record the episode's id (the filename without the ".mcap" extension) so a file's
  // identity is queryable from metadata, not only its name.
  metadata["episode_id"] = path_.stem().string();
  auto now = trossen::data::now_real();
  metadata["recording_start_time"] = std::to_string(now.to_ns());
  if (!cfg_->task_description.empty()) {
    metadata["task_description"] = cfg_->task_description;
  }

  // Build dataset_info JSON from producer metadata (joint names, camera specs, etc.)
  nlohmann::ordered_json dataset_info;
  dataset_info["robot_name"] = cfg_->robot_name;

  for (const auto& producer_meta : producer_metadata_) {
    if (!producer_meta) continue;
    nlohmann::ordered_json stream_info = producer_meta->get_stream_info();
    if (stream_info.empty()) continue;

    // Merge "streams" entries
    if (stream_info.contains("streams")) {
      for (auto& [key, val] : stream_info["streams"].items()) {
        dataset_info["streams"][key] = val;
      }
    }
    // Merge "cameras" entries
    if (stream_info.contains("cameras")) {
      for (auto& [key, val] : stream_info["cameras"].items()) {
        dataset_info["cameras"][key] = val;
        // The backend chooses the codec; a producer cannot know it.
        auto& codec = dataset_info["cameras"][key]["codec"];
        if (cfg_->records_video()) {
          codec = recorded_video_format(*cfg_, val.value("is_depth_map", false));
        } else {
          codec = "raw";
        }
      }
    }
    // Mobile base flag
    if (stream_info.value("has_mobile_base", false)) {
      dataset_info["has_mobile_base"] = true;
      if (stream_info.contains("base_velocity_names")) {
        dataset_info["base_velocity_names"] = stream_info["base_velocity_names"];
      }
    }
  }

  metadata[trossen_mcap_defs::kDatasetInfoKey] = dataset_info.dump();

  auto st = writer_->writeMetadata(
    trossen_mcap_defs::kRecordingMetadataName, metadata.begin(), metadata.end());
  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write metadata: " << foxglove::strerror(st) << "\n";
  }

  if (!cfg_->kit.is_null()) {
    const std::map<std::string, std::string> kit{{"kit", cfg_->kit.dump()}};
    st = writer_->writeMetadata(trossen_mcap_defs::kKitMetadataName, kit.begin(), kit.end());
    if (st != foxglove::FoxgloveError::Ok) {
      std::cerr << "Failed to write the kit record: " << foxglove::strerror(st) << "\n";
    }
  }

  // Last, so nothing after it can fail and leave a forwarder behind. A forwarder that cannot
  // start costs only the live view; the episode records as usual.
  if (cfg_->video_forward && cfg_->records_video()) {
    try {
      forwarder_ = std::make_unique<utils::VideoForwarder>(utils::VideoForwarder::Params{
        cfg_->video_forward->port, cfg_->video_forward->streams,
        cfg_->color_is_h265() ? utils::VideoCodec::H265 : utils::VideoCodec::H264});
    } catch (const std::exception& e) {
      std::cerr << "trossen_mcap_backend " << e.what() << "; recording without the live view\n";
    }
  }

  return true;
}

void TrossenMCAPBackend::close_resources() {
  // Caller must hold writer_mutex_. Closes channels and writer.
  if (!opened_) return;

  for (auto& [stream_id, channel] : joint_channels_) {
    channel.close();
  }
  for (auto& [stream_id, channel] : odometry_2d_channels_) {
    channel.close();
  }
  for (auto& [stream_id, channel] : imu_channels_) {
    channel.close();
  }
  for (auto& [stream_id, channel] : log_channels_) {
    channel.close();
  }
  for (auto& [name, channel] : image_channels_) {
    channel.close();
  }
  for (auto& [name, channel] : camera_meta_channels_) {
    channel.close();
  }
  write_log_summary();
  if (writer_) {
    auto st = writer_->close();
    if (st != foxglove::FoxgloveError::Ok) {
      std::cerr << "Failed to close MCAP writer: " << foxglove::strerror(st) << "\n";
    }
  }
  joint_channels_.clear();
  image_channels_.clear();
  camera_meta_channels_.clear();
  camera_meta_frame_index_.clear();
  odometry_2d_channels_.clear();
  imu_channels_.clear();
  log_channels_.clear();
  if (log_file_.is_open()) log_file_.close();
  log_lines_ = log_warnings_ = log_errors_ = 0;
  summary_warnings_.clear();
  summary_errors_.clear();

  // Encoders hold per-stream state (reference frames, GOP position), so they
  // must not survive into the next episode: a stream that begins mid-GOP is not
  // independently decodable, which is exactly what a per-episode file has to be.
  // close() and discard_episode() have already stopped and joined their threads.
  video_streams_.clear();
  video_encode_failed_.clear();
  opened_ = false;
}

void TrossenMCAPBackend::close() {
  // Every queued frame is encoded and logged before the file is closed.
  stop_video_streams(/*drain=*/true);
  reset_forwarder();
  std::scoped_lock lk(writer_mutex_);
  if (!opened_) return;
  const auto failure = std::exchange(episode_failure_, std::nullopt);
  if (failure) {
    auto st = writer_->writeMetadata(
      trossen_mcap_defs::kEpisodeResultMetadataName, failure->begin(), failure->end());
    if (st != foxglove::FoxgloveError::Ok) {
      std::cerr << "Failed to write the episode result record: " << foxglove::strerror(st)
                << "\n";
    }
  }
  close_resources();
  // Renamed after the writer has closed it, so every <id>.mcap.failed has its summary and footer.
  if (failure) set_failed_episode_apart();
}

bool TrossenMCAPBackend::fail_episode(const std::map<std::string, std::string>& result) {
  std::scoped_lock lk(writer_mutex_);
  episode_failure_ = result;
  return true;
}

void TrossenMCAPBackend::set_failed_episode_apart() {
  std::filesystem::path failed = path_;
  failed += trossen_mcap_defs::kFailedEpisodeSuffix;
  std::error_code ec;
  std::filesystem::rename(path_, failed, ec);
  if (ec) {
    std::cerr << "\n[trossen_mcap] ERROR: could not rename the failed episode " << path_.string()
              << " to " << failed.filename().string() << ": " << ec.message()
              << ". It is still in the dataset as an ordinary episode; move it out by hand.\n"
              << std::flush;
    return;
  }
  path_ = failed;
}

void TrossenMCAPBackend::discard_episode() {
  // The file is about to be deleted, so queued frames are abandoned rather than encoded.
  stop_video_streams(/*drain=*/false);
  reset_forwarder();
  std::scoped_lock lk(writer_mutex_);
  episode_failure_.reset();
  close_resources();

  // Determine which file to delete (works even if already closed by the sink).
  //
  // Filenames are UUIDs, so the file cannot be reconstructed from an index.
  // A live backend that called open() knows its own file via path_. The re-record path
  // (SessionManager::discard_last_episode) instead spins up a fresh backend that never
  // opened a file, so path_ is empty; there we delete the most-recently-written episode,
  // which is the just-finished one this local operation is meant to discard.
  std::filesystem::path target = path_;
  if (target.empty()) {
    target = find_latest_episode_file();
  }

  if (target.empty()) {
    std::cerr << "Warning: No MCAP episode file found to discard.\n";
    return;
  }

  try {
    std::filesystem::remove(target);
    std::filesystem::remove(std::filesystem::path(target).replace_extension(".log"));
  } catch (const std::filesystem::filesystem_error& e) {
    std::cerr << "Warning: Failed to remove MCAP file during discard: "
              << e.what() << "\n";
  }
}

void TrossenMCAPBackend::flush() {
  std::scoped_lock lk(writer_mutex_);
  if (!opened_) {
    return;
  }
}

void TrossenMCAPBackend::write(const data::RecordBase& record) {
  std::scoped_lock lk(writer_mutex_);
  if (!opened_) return;

  // TODO(lukeschmitt-tr): should we use dynamic_cast for this?
  if (auto img = dynamic_cast<const data::ImageRecord*>(&record)) {
    write_image_record(*img);
    return;
  }

  if (auto js = dynamic_cast<const data::JointStateRecord*>(&record)) {
    write_jointstate_record(*js);
    return;
  }

  if (auto mb = dynamic_cast<const data::Odometry2DRecord*>(&record)) {
    write_odometry_2d_record(*mb);
    return;
  }

  if (auto imu = dynamic_cast<const data::ImuRecord*>(&record)) {
    write_imu_record(*imu);
    return;
  }

  if (auto log = dynamic_cast<const data::LogRecord*>(&record)) {
    write_log_record(*log);
    return;
  }
}

void TrossenMCAPBackend::write_batch(std::span<const data::RecordBase* const> records) {
  // Acquire once for the batch to avoid per-message lock/unlock churn
  std::scoped_lock lk(writer_mutex_);
  if (!opened_) return;
  for (auto* r : records) if (r) {
    if (auto img = dynamic_cast<const data::ImageRecord*>(r)) {
      write_image_record(*img);
      continue;
    }
    if (auto js = dynamic_cast<const data::JointStateRecord*>(r)) {
      write_jointstate_record(*js);
      continue;
    }
    if (auto mb = dynamic_cast<const data::Odometry2DRecord*>(r)) {
      write_odometry_2d_record(*mb);
      continue;
    }
    if (auto imu = dynamic_cast<const data::ImuRecord*>(r)) {
      write_imu_record(*imu);
      continue;
    }
    if (auto log = dynamic_cast<const data::LogRecord*>(r)) {
      write_log_record(*log);
      continue;
    }
  }
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_jointstate_channel(const std::string& stream_id) {
  auto it = joint_channels_.find(stream_id);
  if (it != joint_channels_.end()) {
    return &it->second;
  }

  // Create schema
  foxglove::Schema schema;
  schema.name = "trossen_sdk.msg.JointState";
  schema.encoding = "protobuf";
  schema.data = reinterpret_cast<const std::byte*>(schema_data_js_.data());
  schema.data_len = schema_data_js_.size();

  // Create channel with stream-specific topic
  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::joint_state_topic(stream_id),
    "protobuf",
    schema,
    context_,
    std::nullopt);

  if (!channel_result.has_value()) {
    std::cerr << "Failed to create joint state channel for " << stream_id << ": "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }

  auto [inserted_it, _] = joint_channels_.emplace(stream_id, std::move(channel_result.value()));
  return &inserted_it->second;
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_image_channel(const std::string& camera_name) {
  return ensure_image_channel_with_metadata(camera_name, { {"stream_type", "color"} });
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_image_channel_with_metadata(
  const std::string& camera_name,
  const std::unordered_map<std::string, std::string>& metadata) {
  auto it = image_channels_.find(camera_name);
  if (it != image_channels_.end()) {
    return &it->second;
  }

  // The schema has to match what will actually be logged on this channel, so it
  // follows the configured storage format rather than being fixed to RawImage.
  const bool video = cfg_ && cfg_->records_video();
  foxglove::Schema schema =
      video ? foxglove::schemas::CompressedVideo::schema() : foxglove::schemas::RawImage::schema();

  // Convert metadata to std::map
  std::map<std::string, std::string> channel_metadata(metadata.begin(), metadata.end());
  if (video) {
    // Recorded in the channel metadata so a reader can tell which codec a
    // stream carries without decoding a packet to find out.
    const auto stream_type = channel_metadata.find("stream_type");
    const bool depth_stream =
        stream_type != channel_metadata.end() && stream_type->second == "depth";
    channel_metadata["video_format"] = recorded_video_format(*cfg_, depth_stream);
  }

  // Create channel
  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::image_topic(camera_name),
    "protobuf",
    schema,
    context_,
    channel_metadata);

  if (!channel_result.has_value()) {
    std::cerr << "Failed to create image channel: "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }

  auto [inserted_it, _] = image_channels_.emplace(camera_name, std::move(channel_result.value()));
  return &inserted_it->second;
}

namespace {

/// @brief Protobuf form of a device clock
trossen_sdk::DeviceClock to_proto(data::DeviceClock clock) {
  switch (clock) {
    case data::DeviceClock::Uptime: return trossen_sdk::DEVICE_CLOCK_UPTIME;
    case data::DeviceClock::Epoch: return trossen_sdk::DEVICE_CLOCK_EPOCH;
    case data::DeviceClock::HostMapped: return trossen_sdk::DEVICE_CLOCK_HOST_MAPPED;
    case data::DeviceClock::None:
    default: return trossen_sdk::DEVICE_CLOCK_NONE;
  }
}

/// @brief Copy every clock of a record's timestamp into its protobuf form.
///        Each device clock is written only when the producer supplied it, so a reader
///        can tell "no device timestamp" from "device timestamp of zero".
void fill_timestamp(trossen_sdk::Timestamp* out, const data::Timestamp& ts) {
  auto* mono = out->mutable_monotonic();
  mono->set_seconds(ts.monotonic.sec);
  mono->set_nanos(static_cast<int32_t>(ts.monotonic.nsec));

  auto* real = out->mutable_realtime();
  real->set_seconds(ts.realtime.sec);
  real->set_nanos(static_cast<int32_t>(ts.realtime.nsec));

  out->set_device_clock(to_proto(ts.device_clock));
  if (ts.device_clock != data::DeviceClock::None) {
    auto* dev = out->mutable_device();
    dev->set_seconds(ts.device.sec);
    dev->set_nanos(static_cast<int32_t>(ts.device.nsec));
  }

  out->set_device_raw_clock(to_proto(ts.device_raw_clock));
  if (ts.device_raw_clock != data::DeviceClock::None) {
    auto* raw = out->mutable_device_raw();
    raw->set_seconds(ts.device_raw.sec);
    raw->set_nanos(static_cast<int32_t>(ts.device_raw.nsec));
  }
}

}  // namespace

foxglove::RawChannel* TrossenMCAPBackend::ensure_camera_meta_channel(
  const std::string& stream_id) {
  auto it = camera_meta_channels_.find(stream_id);
  if (it != camera_meta_channels_.end()) {
    return &it->second;
  }

  foxglove::Schema schema;
  schema.name = "trossen_sdk.msg.FrameMeta";
  schema.encoding = "protobuf";
  schema.data = reinterpret_cast<const std::byte*>(schema_data_frame_meta_.data());
  schema.data_len = schema_data_frame_meta_.size();

  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::camera_meta_topic(stream_id), "protobuf", schema, context_);

  if (!channel_result.has_value()) {
    std::cerr << "Failed to create camera meta channel: "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }

  auto [inserted_it, _] =
    camera_meta_channels_.emplace(stream_id, std::move(channel_result.value()));
  return &inserted_it->second;
}

void TrossenMCAPBackend::write_camera_meta_record(
  const std::string& stream_id, const data::Timestamp& ts, uint64_t seq,
  std::optional<uint64_t> device_frame_number) {
  auto* channel = ensure_camera_meta_channel(stream_id);
  if (!channel) {
    return;
  }

  trossen_sdk::msg::FrameMeta out;
  fill_timestamp(out.mutable_ts(), ts);
  out.set_seq(seq);
  out.set_stream_id(stream_id);
  out.set_frame_index(camera_meta_frame_index_[stream_id]++);
  if (device_frame_number) out.set_device_frame_number(*device_frame_number);

  std::string payload;
  out.SerializeToString(&payload);

  // Logged at the same host time as the image itself, so the two topics interleave in
  // log order and a reader scanning by time sees them together.
  auto st = channel->log(reinterpret_cast<const std::byte*>(payload.data()), payload.size(),
                         ts.realtime.to_ns());
  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write frame meta for " << stream_id << ": "
              << foxglove::strerror(st) << "\n";
  }
}

void TrossenMCAPBackend::write_jointstate_record(const data::JointStateRecord& js) {
  auto* channel = ensure_jointstate_channel(js.id);
  if (!channel) {
    return;
  }

  trossen_sdk::msg::JointState out;
  fill_timestamp(out.mutable_ts(), js.ts);

  out.set_seq(js.seq);
  out.mutable_positions()->Reserve(js.positions.size());
  for (auto v : js.positions) out.add_positions(v);
  out.mutable_velocities()->Reserve(js.velocities.size());
  for (auto v : js.velocities) out.add_velocities(v);
  out.mutable_efforts()->Reserve(js.efforts.size());
  for (auto v : js.efforts) out.add_efforts(v);
  for (auto v : js.external_efforts) out.add_external_efforts(v);
  for (auto v : js.compensation_efforts) out.add_compensation_efforts(v);
  for (auto v : js.rotor_temperatures) out.add_rotor_temperatures(v);
  for (auto v : js.driver_temperatures) out.add_driver_temperatures(v);
  for (auto v : js.normalized_positions) out.add_normalized_positions(v);
  for (auto v : js.normalized_velocities) out.add_normalized_velocities(v);
  for (auto v : js.normalized_efforts) out.add_normalized_efforts(v);
  for (auto v : js.cartesian_positions) out.add_cartesian_positions(v);
  for (auto v : js.cartesian_velocities) out.add_cartesian_velocities(v);
  for (auto v : js.cartesian_external_efforts) out.add_cartesian_external_efforts(v);
  if (js.device_sequence) out.mutable_device_sequence()->set_value(*js.device_sequence);
  if (js.glide_input) {
    auto* glide = out.mutable_glide_input();
    glide->set_button_top(js.glide_input->button_top);
    glide->set_button_left(js.glide_input->button_left);
    glide->set_button_bottom(js.glide_input->button_bottom);
    glide->set_button_right(js.glide_input->button_right);
    glide->set_joystick_pressed(js.glide_input->joystick_pressed);
    glide->set_joystick_x(js.glide_input->joystick_x);
    glide->set_joystick_y(js.glide_input->joystick_y);
    glide->set_button_led_fault(js.glide_input->button_led_fault);
    glide->set_command_refused(js.glide_input->command_refused);
  }
  std::string payload;
  out.SerializeToString(&payload);

  auto st = channel->log(
    reinterpret_cast<const std::byte*>(payload.data()),
    payload.size(),
    js.ts.realtime.to_ns());

  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write joint state for " << js.id << ": "
              << foxglove::strerror(st) << "\n";
  } else {
    ++stats_.joint_states_written;
  }
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_odometry_2d_channel(const std::string& stream_id) {
  auto it = odometry_2d_channels_.find(stream_id);
  if (it != odometry_2d_channels_.end()) {
    return &it->second;
  }

  foxglove::Schema schema;
  schema.name = "trossen_sdk.msg.Odometry2D";
  schema.encoding = "protobuf";
  schema.data = reinterpret_cast<const std::byte*>(schema_data_odom2d_.data());
  schema.data_len = schema_data_odom2d_.size();

  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::odometry_2d_topic(stream_id),
    "protobuf",
    schema,
    context_,
    std::nullopt);

  if (!channel_result.has_value()) {
    std::cerr << "Failed to create odometry 2D channel for " << stream_id << ": "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }

  auto [inserted_it, _] = odometry_2d_channels_.emplace(
    stream_id, std::move(channel_result.value()));
  return &inserted_it->second;
}

void TrossenMCAPBackend::write_odometry_2d_record(const data::Odometry2DRecord& odom) {
  auto* channel = ensure_odometry_2d_channel(odom.id);
  if (!channel) {
    return;
  }

  trossen_sdk::msg::Odometry2D out;
  fill_timestamp(out.mutable_ts(), odom.ts);

  out.set_seq(odom.seq);

  auto* pose = out.mutable_pose();
  pose->set_x(odom.pose.x);
  pose->set_y(odom.pose.y);
  pose->set_theta(odom.pose.theta);

  auto* twist = out.mutable_twist();
  twist->set_linear_x(odom.twist.linear_x);
  twist->set_linear_y(odom.twist.linear_y);
  twist->set_angular_z(odom.twist.angular_z);

  out.set_lift_velocity(odom.lift_velocity);

  auto set_time = [](google::protobuf::Timestamp* out_time, const data::Timespec& time) {
    out_time->set_seconds(time.sec);
    out_time->set_nanos(static_cast<int32_t>(time.nsec));
  };
  if (odom.lift_position) out.mutable_lift_position()->set_value(*odom.lift_position);
  if (odom.lift_time) set_time(out.mutable_lift_time(), *odom.lift_time);
  if (odom.fused_odometry) {
    const auto& in = *odom.fused_odometry;
    auto* fused = out.mutable_fused_odometry();
    set_time(fused->mutable_time(), in.time);
    fused->mutable_pose()->set_x(in.pose.x);
    fused->mutable_pose()->set_y(in.pose.y);
    fused->mutable_pose()->set_theta(in.pose.theta);
    fused->mutable_twist()->set_linear_x(in.twist.linear_x);
    fused->mutable_twist()->set_linear_y(in.twist.linear_y);
    fused->mutable_twist()->set_angular_z(in.twist.angular_z);
    fused->set_acceleration_x(in.acceleration_x);
    fused->set_acceleration_y(in.acceleration_y);
  }
  if (odom.wheels) {
    const auto& in = *odom.wheels;
    auto* wheels = out.mutable_wheels();
    set_time(wheels->mutable_time(), in.time);
    wheels->set_front_left_velocity(in.front_left_velocity);
    wheels->set_front_left_pivot_angle(in.front_left_pivot_angle);
    wheels->set_front_right_velocity(in.front_right_velocity);
    wheels->set_front_right_pivot_angle(in.front_right_pivot_angle);
    wheels->set_back_velocity(in.back_velocity);
    wheels->set_back_pivot_angle(in.back_pivot_angle);
  }
  if (odom.battery) {
    const auto& in = *odom.battery;
    auto* battery = out.mutable_battery();
    battery->set_voltage(in.voltage);
    battery->set_current(in.current);
    battery->set_percent(in.percent);
    battery->set_temperature(in.temperature);
    battery->set_charging_state(in.charging_state);
  }
  if (odom.radio) {
    const auto& in = *odom.radio;
    auto* radio = out.mutable_radio();
    radio->set_left_stick_x(in.left_stick_x);
    radio->set_left_stick_y(in.left_stick_y);
    radio->set_right_stick_x(in.right_stick_x);
    radio->set_right_stick_y(in.right_stick_y);
    radio->set_knob_a(in.knob_a);
    radio->set_knob_b(in.knob_b);
    radio->set_switch_a(in.switch_a);
    radio->set_switch_b(in.switch_b);
    radio->set_switch_c(in.switch_c);
    radio->set_switch_d(in.switch_d);
  }
  if (odom.power_hub) {
    const auto& in = *odom.power_hub;
    auto* hub = out.mutable_power_hub();
    hub->set_connected(in.connected);
    hub->set_state(in.state);
    hub->set_flags(in.flags);
    for (const auto& channel : in.channels) {
      auto* out_channel = hub->add_channels();
      out_channel->set_current(channel.current);
      out_channel->set_temperature(channel.temperature);
      out_channel->set_state(channel.state);
      out_channel->set_faults(channel.faults);
    }
  }

  std::string payload;
  out.SerializeToString(&payload);

  auto st = channel->log(
    reinterpret_cast<const std::byte*>(payload.data()),
    payload.size(),
    odom.ts.realtime.to_ns());

  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write odometry 2D record for " << odom.id << ": "
              << foxglove::strerror(st) << "\n";
  } else {
    ++stats_.odometry_2d_written;
  }
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_imu_channel(const std::string& stream_id) {
  auto it = imu_channels_.find(stream_id);
  if (it != imu_channels_.end()) {
    return &it->second;
  }

  foxglove::Schema schema;
  schema.name = "trossen_sdk.msg.Imu";
  schema.encoding = "protobuf";
  schema.data = reinterpret_cast<const std::byte*>(schema_data_imu_.data());
  schema.data_len = schema_data_imu_.size();

  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::imu_topic(stream_id),
    "protobuf",
    schema,
    context_,
    std::nullopt);

  if (!channel_result.has_value()) {
    std::cerr << "Failed to create IMU channel for " << stream_id << ": "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }

  auto [inserted_it, _] = imu_channels_.emplace(
    stream_id, std::move(channel_result.value()));
  return &inserted_it->second;
}

void TrossenMCAPBackend::write_imu_record(const data::ImuRecord& imu) {
  auto* channel = ensure_imu_channel(imu.id);
  if (!channel) {
    return;
  }

  trossen_sdk::msg::Imu out;
  fill_timestamp(out.mutable_ts(), imu.ts);
  out.set_seq(imu.seq);

  out.set_orientation_x(imu.orientation_x);
  out.set_orientation_y(imu.orientation_y);
  out.set_orientation_z(imu.orientation_z);
  out.set_orientation_w(imu.orientation_w);

  out.set_angular_velocity_x(imu.angular_velocity_x);
  out.set_angular_velocity_y(imu.angular_velocity_y);
  out.set_angular_velocity_z(imu.angular_velocity_z);

  out.set_linear_acceleration_x(imu.linear_acceleration_x);
  out.set_linear_acceleration_y(imu.linear_acceleration_y);
  out.set_linear_acceleration_z(imu.linear_acceleration_z);

  out.set_device_sequence(imu.device_sequence);
  out.set_device_time_us(imu.device_time_us);
  out.set_sample_period_us(imu.sample_period_us);
  out.set_device_dropped(imu.device_dropped);

  std::string payload;
  out.SerializeToString(&payload);

  auto st = channel->log(
    reinterpret_cast<const std::byte*>(payload.data()),
    payload.size(),
    imu.ts.realtime.to_ns());

  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write IMU record for " << imu.id << ": "
              << foxglove::strerror(st) << "\n";
  } else {
    ++stats_.imu_written;
  }
}

bool TrossenMCAPBackend::write_raw_image_message(const cv::Mat& image, const std::string& frame_id,
                                                 uint32_t width, uint32_t height,
                                                 const std::string& encoding,
                                                 const data::Timespec& ts,
                                                 foxglove::RawChannel* channel, uint64_t* counter) {
  foxglove::schemas::RawImage msg;
  msg.timestamp = foxglove::schemas::Timestamp{.sec = static_cast<uint32_t>(ts.sec),
                                               .nsec = static_cast<uint32_t>(ts.nsec)};
  msg.frame_id = frame_id;
  msg.width = width;
  msg.height = height;
  msg.encoding = encoding;
  msg.step = static_cast<uint32_t>(image.step);
  // Copy image data to std::vector<std::byte>
  const std::byte* data_ptr = reinterpret_cast<const std::byte*>(image.data);
  const size_t data_size = image.total() * image.elemSize();
  msg.data.assign(data_ptr, data_ptr + data_size);

  // Encode to buffer
  std::vector<uint8_t> payload(TROSSEN_MCAP_INITIAL_ENCODED_BUFFER_SIZE);
  size_t encoded_len = 0;
  auto encode_result = msg.encode(payload.data(), payload.size(), &encoded_len);
  if (encode_result == foxglove::FoxgloveError::BufferTooShort) {
    // Resize and try again
    payload.resize(encoded_len);
    encode_result = msg.encode(payload.data(), payload.size(), &encoded_len);
  }
  if (encode_result != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to encode image for " << frame_id << ": "
              << foxglove::strerror(encode_result) << "\n";
    return false;
  }

  auto st =
      channel->log(reinterpret_cast<const std::byte*>(payload.data()), encoded_len, ts.to_ns());
  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write image for " << frame_id << ": " << foxglove::strerror(st) << "\n";
    return false;
  }
  ++(*counter);
  return true;
}

void TrossenMCAPBackend::submit_video_frame(const data::ImageRecord& img, bool depth,
                                            foxglove::RawChannel* channel) {
#ifdef TROSSEN_ENABLE_VIDEO_ENCODE
  auto it = video_streams_.find(img.id);
  if (it == video_streams_.end()) {
    if (video_encode_failed_[img.id]) return;

    utils::VideoEncoder::Params p;
    p.width = static_cast<int>(img.width);
    p.height = static_cast<int>(img.height);
    // Nominal rate, for the encoder's stream time base only. True frame timing
    // lives in each message's MCAP log time, the capture stamp, which is what
    // the converter aligns on, so this need not match the camera's actual rate.
    p.fps = trossen::configuration::TROSSEN_MCAP_VIDEO_NOMINAL_FPS;
    p.gop_size = cfg_->video_keyframe_interval;
    p.encoder = cfg_->video_encoder;
    if (depth) {
      // 12-bit depth codes cannot survive an 8-bit codec, and quantization has
      // already discarded everything that can be spared, so encode losslessly.
      p.codec = utils::VideoCodec::H265;
      p.lossless = true;
    } else {
      p.codec = cfg_->color_is_h265() ? utils::VideoCodec::H265 : utils::VideoCodec::H264;
      p.bitrate_kbps = cfg_->video_bitrate_kbps;
    }

    // Created here, before the stream's first frame is queued, so the queue does not fill
    // while a hardware pipeline starts.
    auto encoder = utils::VideoEncoder::create(p);
    if (!encoder) {
      video_encode_failed_[img.id] = true;
      std::cerr << "Failed to create video encoder for camera " << img.id
                << "; dropping its frames\n";
      return;
    }
    auto stream = std::make_unique<VideoStream>();
    stream->encoder = std::move(encoder);
    VideoStream* raw = stream.get();
    stream->thread = std::thread([this, raw]() { video_stream_loop(*raw); });
    it = video_streams_.emplace(img.id, std::move(stream)).first;
  }

  VideoStream& stream = *it->second;
  const size_t capacity = static_cast<size_t>(std::max(1, cfg_->video_queue_frames));
  {
    std::scoped_lock lk(stream.mutex);
    if (stream.queue.size() >= capacity) {
      // Dropping is what keeps memory bounded when encoding falls behind. A dropped frame
      // writes neither a packet nor frame metadata, so the two topics stay paired.
      if (stream.dropped++ == 0) {
        std::cerr << "Video: encode queue for " << img.id << " is full (" << capacity
                  << " frames); dropping frames until it catches up\n";
      }
      ++stats_.video_frames_dropped;
      return;
    }
    stream.queue.push_back(VideoJob{img, depth, channel});
  }
  stream.cv.notify_one();
#else
  (void)img;
  (void)depth;
  (void)channel;
#endif
}

void TrossenMCAPBackend::video_stream_loop(VideoStream& stream) {
#ifdef __linux__
  // Encoding is bulk work with a queue in front of it; camera capture is not. When encoding
  // competes for the CPU, a camera SDK whose capture threads lose out drops whole frames on
  // every camera at once (a ZED X loses about a second of frames), so this thread, which does
  // each frame's color conversion and encode, runs at the lowest priority and only uses CPU
  // that capture and recording leave idle. Raising one's own nice value needs no privileges.
  constexpr int kEncoderThreadNice = 19;
  if (::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), kEncoderThreadNice) !=
      0) {
    std::cerr << "Video: could not lower encoder thread priority: " << std::strerror(errno)
              << "\n";
  }
#endif
  while (true) {
    VideoJob job;
    {
      std::unique_lock lk(stream.mutex);
      stream.cv.wait(lk, [&]() { return stream.stopping || !stream.queue.empty(); });
      if (stream.queue.empty() || (stream.stopping && !stream.drain)) return;
      job = std::move(stream.queue.front());
      stream.queue.pop_front();
    }

    utils::VideoEncoder::EncodedFrame packet = encode_video_frame(stream, job.img, job.depth);
    if (packet.data.empty()) continue;

    bool logged = false;
    {
      std::scoped_lock lk(writer_mutex_);
      if (!opened_) continue;
      // Meta is written only for a frame that reached the file, so the nth meta message on a
      // stream always describes the nth recorded frame.
      logged = log_video_frame(job.img, job.depth, packet, stream.encoder->codec(), job.channel);
      if (logged) {
        write_camera_meta_record(job.img.id, job.img.ts, job.img.seq,
                                 job.img.device_frame_number);
      }
    }
    // Outside writer_mutex_, and only for frames the file holds; forward() never waits on the
    // network. The forwarder outlives this thread: close() joins it before resetting forwarder_.
    if (logged && !job.depth && forwarder_) {
      forwarder_->forward(job.img.id, job.img.ts.realtime.to_ns(), std::move(packet));
    }
  }
}

utils::VideoEncoder::EncodedFrame TrossenMCAPBackend::encode_video_frame(
    VideoStream& stream, const data::ImageRecord& img, bool depth) {
#ifdef TROSSEN_ENABLE_VIDEO_ENCODE
  // Color is handed over as BGR8; depth is log-quantized to 12-bit codes first
  // so the stored stream is exactly what LeRobot's depth decoder expects.
  cv::Mat source;
  if (depth) {
    if (img.image.type() != CV_16UC1) {
      if (!stream.failure_reported) {
        stream.failure_reported = true;
        std::cerr << "Depth video for " << img.id << " needs CV_16UC1, got type "
                  << img.image.type() << "\n";
      }
      return {};
    }
    if (stream.depth_quant_lut.empty()) {
      stream.depth_quant_lut = utils::build_depth_quantization_lut();
    }
    source.create(img.image.rows, img.image.cols, CV_16UC1);
    for (int y = 0; y < img.image.rows; ++y) {
      const uint16_t* src = img.image.ptr<uint16_t>(y);
      uint16_t* dst = source.ptr<uint16_t>(y);
      for (int x = 0; x < img.image.cols; ++x) dst[x] = stream.depth_quant_lut[src[x]];
    }
  } else {
    // The encoder converts BGR to YUV itself, so anything else is normalized
    // here, otherwise the red and blue channels swap silently.
    if (img.encoding == "rgb8") {
      cv::cvtColor(img.image, source, cv::COLOR_RGB2BGR);
    } else if (img.encoding == "rgba8") {
      cv::cvtColor(img.image, source, cv::COLOR_RGBA2BGR);
    } else if (img.encoding == "bgra8") {
      cv::cvtColor(img.image, source, cv::COLOR_BGRA2BGR);
    } else if (img.image.type() == CV_8UC1) {
      cv::cvtColor(img.image, source, cv::COLOR_GRAY2BGR);
    } else {
      source = img.image;
    }
  }

  const auto* src_data = reinterpret_cast<const uint8_t*>(source.data);
  const size_t src_size = source.total() * source.elemSize();
  utils::VideoEncoder::EncodedFrame packet = stream.encoder->encode(src_data, src_size);
  if (packet.data.empty() && !stream.failure_reported) {
    // One packet per frame is an invariant, not a nicety: the converter pairs
    // camera frames to joint samples, so a dropped packet shifts every later
    // frame's alignment. Report it rather than letting it pass quietly.
    stream.failure_reported = true;
    std::cerr << "Video encoder produced no packet for " << img.id
              << "; frame alignment would drift, dropping frame\n";
  }
  return packet;
#else
  (void)stream;
  (void)img;
  (void)depth;
  return {};
#endif
}

bool TrossenMCAPBackend::log_video_frame(const data::ImageRecord& img, bool depth,
                                         const utils::VideoEncoder::EncodedFrame& packet,
                                         utils::VideoCodec codec, foxglove::RawChannel* channel) {
  foxglove::schemas::CompressedVideo vmsg;
  vmsg.timestamp =
      foxglove::schemas::Timestamp{.sec = static_cast<uint32_t>(img.ts.realtime.sec),
                                   .nsec = static_cast<uint32_t>(img.ts.realtime.nsec)};
  vmsg.frame_id = img.id;
  vmsg.format = utils::video_codec_format(codec);
  vmsg.data.assign(packet.data.begin(), packet.data.end());

  std::vector<uint8_t> payload(TROSSEN_MCAP_INITIAL_ENCODED_BUFFER_SIZE);
  size_t encoded_len = 0;
  auto encode_result = vmsg.encode(payload.data(), payload.size(), &encoded_len);
  if (encode_result == foxglove::FoxgloveError::BufferTooShort) {
    payload.resize(encoded_len);
    encode_result = vmsg.encode(payload.data(), payload.size(), &encoded_len);
  }
  if (encode_result != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to encode CompressedVideo: " << foxglove::strerror(encode_result) << "\n";
    return false;
  }

  auto st = channel->log(reinterpret_cast<const std::byte*>(payload.data()), encoded_len,
                         img.ts.realtime.to_ns());
  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write video frame: " << foxglove::strerror(st) << "\n";
    return false;
  }
  if (depth) {
    ++stats_.depth_images_written;
  } else {
    ++stats_.images_written;
  }
  return true;
}

void TrossenMCAPBackend::write_image_frame(const data::ImageRecord& img, bool depth,
                                           foxglove::RawChannel* channel) {
  if (cfg_ && cfg_->records_video()) {
    submit_video_frame(img, depth, channel);
    return;
  }
  // Meta is written only for a frame that reached the file, so the nth meta message on a
  // stream always describes the nth recorded frame.
  if (write_raw_image_message(img.image, img.id, img.width, img.height, img.encoding,
                              img.ts.realtime, channel,
                              depth ? &stats_.depth_images_written : &stats_.images_written)) {
    write_camera_meta_record(img.id, img.ts, img.seq, img.device_frame_number);
  }
}

void TrossenMCAPBackend::write_image_record(const data::ImageRecord& img) {
  // Determine if this is a depth frame based on encoding or topic
  const bool depth =
    is_depth_encoding(img.encoding) || is_depth_topic(trossen_mcap_defs::image_topic(img.id));
  foxglove::RawChannel* channel = nullptr;
  if (depth) {
    // Depth metadata; attempt to parse scale if provided in encoding (future) - for now leave
    // blank
    //
    // We cannot know depth_scale_m here without augmenting ImageRecord; future extension could
    // pass via id pattern.
    //
    // Minimal metadata: stream_type + semantics if derivable from encoding.
    std::unordered_map<std::string, std::string> md;
    md["stream_type"] = "depth";
    if (img.encoding == "depth16") {
      md["depth_encoding_semantics"] = "uint16_scaled";
      // depth_scale_m left to producer-specific channel creation path later when available
    } else if (img.encoding == "32FC1") {
      md["depth_encoding_semantics"] = "float_m";
    }
    channel = ensure_image_channel_with_metadata(img.id, md);
  } else {
    channel = ensure_image_channel(img.id);
  }
  if (!channel) {
    return;
  }

  write_image_frame(img, depth, channel);

  // Write optional depth image to a separate channel when ImageRecord carries depth
  if (img.has_depth()) {
    const std::string depth_topic_id = img.id + "_depth";
    std::unordered_map<std::string, std::string> md;
    md["stream_type"] = "depth";
    md["depth_encoding"] = "16UC1";
    if (img.depth_scale.has_value()) {
      md["depth_scale_m"] = std::to_string(img.depth_scale.value());
    }

    foxglove::RawChannel* depth_channel = ensure_image_channel_with_metadata(depth_topic_id, md);
    if (depth_channel) {
      // Build a lightweight ImageRecord view over the depth plane so it gets
      // its own encoder/channel; color and depth must never share either.
      data::ImageRecord drec = img;
      drec.id = depth_topic_id;
      drec.image = *img.depth_image;
      drec.encoding = "16UC1";
      drec.width = static_cast<uint32_t>(img.depth_image->cols);
      drec.height = static_cast<uint32_t>(img.depth_image->rows);
      write_image_frame(drec, /*depth=*/true, depth_channel);
    }
  }
}

void TrossenMCAPBackend::register_schemas_once() {
  const auto* pool = google::protobuf::DescriptorPool::generated_pool();

  // Helper: build a self-contained FileDescriptorSet for one root .proto file
  auto build_schema_blob = [&](const char* proto_path) -> std::string {
    google::protobuf::FileDescriptorSet set;
    std::unordered_set<std::string> visited;

    std::function<void(const google::protobuf::FileDescriptor*)> add_with_deps;
    add_with_deps = [&](const google::protobuf::FileDescriptor* fd) {
      if (!fd || !visited.insert(fd->name()).second) {
        return;
      }
      for (int i = 0; i < fd->dependency_count(); ++i) {
        add_with_deps(fd->dependency(i));
      }
      fd->CopyTo(set.add_file());
    };

    const google::protobuf::FileDescriptor* fd = pool->FindFileByName(proto_path);
    if (!fd) {
      // Basename fallback: compiler may have stripped the directory prefix
      std::string base(proto_path);
      if (auto pos = base.find_last_of('/'); pos != std::string::npos) {
        base = base.substr(pos + 1);
      }
      fd = pool->FindFileByName(base);
    }
    add_with_deps(fd);

    std::string blob;
    set.SerializeToString(&blob);
    return blob;
  };

  schema_data_js_ = build_schema_blob(
    "trossen_sdk/io/backends/trossen_mcap/proto/JointState.proto");
  schema_data_odom2d_ = build_schema_blob(
    "trossen_sdk/io/backends/trossen_mcap/proto/Odometry2D.proto");
  schema_data_imu_ = build_schema_blob(
    "trossen_sdk/io/backends/trossen_mcap/proto/Imu.proto");
  schema_data_log_ = build_schema_blob(
    "trossen_sdk/io/backends/trossen_mcap/proto/Log.proto");
  schema_data_frame_meta_ = build_schema_blob(
    "trossen_sdk/io/backends/trossen_mcap/proto/FrameMeta.proto");
}

foxglove::RawChannel* TrossenMCAPBackend::ensure_log_channel(const std::string& stream_id) {
  auto it = log_channels_.find(stream_id);
  if (it != log_channels_.end()) {
    return &it->second;
  }

  foxglove::Schema schema;
  schema.name = "trossen_sdk.msg.Log";
  schema.encoding = "protobuf";
  schema.data = reinterpret_cast<const std::byte*>(schema_data_log_.data());
  schema.data_len = schema_data_log_.size();

  auto channel_result = foxglove::RawChannel::create(
    trossen_mcap_defs::log_topic(stream_id), "protobuf", schema, context_, std::nullopt);
  if (!channel_result.has_value()) {
    std::cerr << "Failed to create log channel for " << stream_id << ": "
              << foxglove::strerror(channel_result.error()) << "\n";
    return nullptr;
  }
  auto [inserted_it, _] = log_channels_.emplace(stream_id, std::move(channel_result.value()));
  return &inserted_it->second;
}

void TrossenMCAPBackend::write_log_record(const data::LogRecord& log) {
  const char* level = log.level == data::LogLevel::Error     ? "ERROR"
                      : log.level == data::LogLevel::Warning ? "WARN"
                                                             : "INFO";
  const char* stream = log.stream == data::LogStream::Stderr ? "stderr" : "stdout";

  ++log_lines_;
  if (log.level != data::LogLevel::Info) {
    const bool error = log.level == data::LogLevel::Error;
    auto& kept = error ? summary_errors_ : summary_warnings_;
    ++(error ? log_errors_ : log_warnings_);
    if (kept.size() < kMaxSummaryLines_) {
      kept.push_back(std::to_string(log.ts.realtime.to_ns()) + " " + stream + " " + log.text);
    }
  }

  if (!log_file_.is_open()) {
    log_file_.open(std::filesystem::path(path_).replace_extension(".log"), std::ios::app);
  }
  if (log_file_) {
    log_file_ << log.ts.realtime.to_ns() << ' ' << level << ' ' << stream << ' ' << log.text
              << '\n';
    log_file_.flush();
  }

  auto* channel = ensure_log_channel(log.id);
  if (!channel) {
    return;
  }
  trossen_sdk::msg::Log out;
  fill_timestamp(out.mutable_ts(), log.ts);
  out.set_seq(log.seq);
  out.set_level(static_cast<trossen_sdk::msg::Log::Level>(log.level));
  out.set_stream(static_cast<trossen_sdk::msg::Log::Stream>(log.stream));
  out.set_text(log.text);
  std::string payload;
  out.SerializeToString(&payload);
  auto st = channel->log(
    reinterpret_cast<const std::byte*>(payload.data()), payload.size(), log.ts.realtime.to_ns());
  if (st == foxglove::FoxgloveError::Ok) {
    ++stats_.logs_written;
  }
}

void TrossenMCAPBackend::write_log_summary() {
  if (!writer_ || log_lines_ == 0) return;
  std::map<std::string, std::string> summary;
  summary["log_file"] = std::filesystem::path(path_).replace_extension(".log").filename().string();
  summary["lines"] = std::to_string(log_lines_);
  summary["warnings"] = std::to_string(log_warnings_);
  summary["errors"] = std::to_string(log_errors_);
  summary["warning_lines"] = nlohmann::json(summary_warnings_).dump();
  summary["error_lines"] = nlohmann::json(summary_errors_).dump();
  auto st = writer_->writeMetadata(
    trossen_mcap_defs::kLogSummaryMetadataName, summary.begin(), summary.end());
  if (st != foxglove::FoxgloveError::Ok) {
    std::cerr << "Failed to write the log summary: " << foxglove::strerror(st) << "\n";
  }
}

bool TrossenMCAPBackend::is_depth_topic(const std::string& topic) {
  // Simple heuristic: contains "/depth/" before final name
  return topic.find("/depth/") != std::string::npos;
}

bool TrossenMCAPBackend::is_depth_encoding(const std::string& enc) {
  return enc == "depth16" || enc == "32FC1" || enc == "16UC1";  // allow alias
}


// Pattern for episode filenames: a canonical UUID (the current <uuid>.mcap naming) or the
// legacy zero-padded episode_NNNNNN.mcap, so resuming/gating/discarding still see episodes
// written by older SDKs.
static const std::regex& episode_filename_pattern() {
  // TODO(lukeschmitt-tr): remove the legacy pattern once no longer needed.
  static const std::regex pattern(
    R"(([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}|episode_[0-9]{6})\.mcap)");
  return pattern;
}

std::filesystem::path TrossenMCAPBackend::find_latest_episode_file() const {
  // "Latest" is decided by last-write time.
  std::filesystem::path base_path = std::filesystem::path(cfg_->root) / cfg_->dataset_id;
  if (!std::filesystem::is_directory(base_path)) {
    return {};
  }

  std::filesystem::path latest;
  std::filesystem::file_time_type latest_time{};
  try {
    for (const auto& entry : std::filesystem::directory_iterator(base_path)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      if (!std::regex_match(entry.path().filename().string(), episode_filename_pattern())) {
        continue;
      }
      auto mtime = entry.last_write_time();
      if (latest.empty() || mtime > latest_time) {
        latest = entry.path();
        latest_time = mtime;
      }
    }
  } catch (const std::filesystem::filesystem_error& e) {
    std::cerr << "Filesystem error while locating latest episode: " << e.what() << std::endl;
    return {};
  }
  return latest;
}

uint32_t TrossenMCAPBackend::scan_existing_episodes() {
  std::filesystem::path base_path = std::filesystem::path(cfg_->root) / cfg_->dataset_id;
  // If directory doesn't exist, there are no episodes yet
  if (!std::filesystem::exists(base_path)) {
    return 0;
  }

  // If not a directory, return 0
  if (!std::filesystem::is_directory(base_path)) {
    std::cerr << "Warning: base_path exists but is not a directory: " << base_path << std::endl;
    return 0;
  }

  // Filenames are UUIDs, so there is no index to parse. Count the existing
  // episode files; SessionManager uses this count to resume and to enforce max_episodes.
  uint32_t count = 0;
  try {
    for (const auto& entry : std::filesystem::directory_iterator(base_path)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      if (std::regex_match(entry.path().filename().string(), episode_filename_pattern())) {
        ++count;
      }
      // Silently ignore non-episode files (as per design doc)
    }
  } catch (const std::filesystem::filesystem_error& e) {
    std::cerr << "Filesystem error while scanning episodes: " << e.what() << std::endl;
    return 0;
  }

  return count;
}

}  // namespace trossen::io::backends
