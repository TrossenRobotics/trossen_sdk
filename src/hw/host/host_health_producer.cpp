/**
 * @file host_health_producer.cpp
 * @brief Implementation of HostHealthProducer.
 */

#include "trossen_sdk/hw/host/host_health_producer.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "trossen_sdk/data/timestamp.hpp"
#include "trossen_sdk/runtime/producer_registry.hpp"

namespace trossen::hw::host {

namespace {

constexpr float kMilliToUnit = 1e-3f;  // thermal zones report millidegrees
constexpr float kKiloToMega = 1e-3f;   // cpufreq reports kHz
constexpr float kKibToMib = 1.0f / 1024.0f;

/// @brief First whitespace-separated number in a file, or nullopt if it cannot be read
std::optional<double> read_number(const std::string& path) {
  std::ifstream in(path);
  double value = 0.0;
  if (!(in >> value)) return std::nullopt;
  return value;
}

/// @brief Value of one "<key>: <n> kB" line of /proc/meminfo, in KiB
std::optional<double> meminfo_kib(const std::string& key) {
  std::ifstream in("/proc/meminfo");
  std::string name;
  double value = 0.0;
  std::string unit;
  while (in >> name >> value >> unit) {
    if (name == key + ":") return value;
  }
  return std::nullopt;
}

}  // namespace

HostHealthProducer::HostHealthProducer(
  std::shared_ptr<hw::HardwareComponent> hardware, const nlohmann::json& config) {
  (void)hardware;
  stream_id_ = config.value("stream_id", "host_health");

  namespace fs = std::filesystem;
  std::error_code ec;
  // Sorted, so every episode lists the values in the same order
  auto sorted_entries = [&ec](const char* dir) {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(dir, ec)) paths.push_back(entry.path());
    std::sort(paths.begin(), paths.end());
    return paths;
  };
  for (const auto& zone_path : sorted_entries("/sys/class/thermal")) {
    const fs::directory_entry zone(zone_path);
    const std::string name = zone.path().filename().string();
    if (name.rfind("thermal_zone", 0) != 0) continue;
    const std::string temp = (zone.path() / "temp").string();
    if (!read_number(temp)) continue;
    std::ifstream type_file((zone.path() / "type").string());
    std::string type;
    if (!(type_file >> type)) type = name;
    thermal_.push_back({temp, kMilliToUnit});
    metadata_.value_names.push_back(type + "_c");
  }
  metadata_.value_names.push_back("load_1m");
  metadata_.value_names.push_back("memory_used_mib");
  for (const auto& cpu_path : sorted_entries("/sys/devices/system/cpu")) {
    const fs::directory_entry cpu(cpu_path);
    const std::string name = cpu.path().filename().string();
    if (name.rfind("cpu", 0) != 0 || name.size() < 4 ||
        name.find_first_not_of("0123456789", 3) != std::string::npos) {
      continue;
    }
    const std::string freq = (cpu.path() / "cpufreq" / "scaling_cur_freq").string();
    if (!read_number(freq)) continue;
    cpu_clocks_.push_back({freq, kKiloToMega});
    metadata_.value_names.push_back(name + "_mhz");
  }

  metadata_.type = "host_health";
  metadata_.id = stream_id_;
  metadata_.name = "Host Health Producer";
  metadata_.description = "Temperatures, load, memory and CPU clocks of the recording computer";
}

void HostHealthProducer::poll(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  auto rec = std::make_shared<data::JointStateRecord>();
  rec->ts = data::make_timestamp_now();
  rec->seq = seq_++;
  rec->id = stream_id_;
  rec->positions.reserve(metadata_.value_names.size());
  for (const auto& source : thermal_) {
    const auto value = read_number(source.path);
    rec->positions.push_back(value ? static_cast<float>(*value) * source.scale : kNaN);
  }
  const auto load = read_number("/proc/loadavg");
  rec->positions.push_back(load ? static_cast<float>(*load) : kNaN);
  const auto total = meminfo_kib("MemTotal");
  const auto available = meminfo_kib("MemAvailable");
  rec->positions.push_back(total && available
                             ? static_cast<float>(*total - *available) * kKibToMib : kNaN);
  for (const auto& source : cpu_clocks_) {
    const auto value = read_number(source.path);
    rec->positions.push_back(value ? static_cast<float>(*value) * source.scale : kNaN);
  }
  emit(rec);
  stats_.produced++;
}

REGISTER_PRODUCER(HostHealthProducer, "host_health");

}  // namespace trossen::hw::host
