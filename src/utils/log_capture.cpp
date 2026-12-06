/**
 * @file log_capture.cpp
 * @brief Implementation of LogCapture.
 */

#include "trossen_sdk/utils/log_capture.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace trossen::utils {

namespace {

/// @brief Write all of @p data to @p fd, retrying short writes and interrupts
void write_all(int fd, const char* data, size_t size) {
  while (size > 0) {
    const ssize_t written = ::write(fd, data, size);
    if (written < 0) {
      if (errno == EINTR) continue;
      return;
    }
    data += written;
    size -= static_cast<size_t>(written);
  }
}

/// @brief UTC time as "YYYY-MM-DDTHH:MM:SS.uuuuuuZ"
std::string utc_string(const data::Timespec& t) {
  const std::time_t seconds = static_cast<std::time_t>(t.sec);
  std::tm tm{};
  gmtime_r(&seconds, &tm);
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S") << '.' << std::setw(6) << std::setfill('0')
      << (t.nsec / 1000) << 'Z';
  return out.str();
}

const char* level_name(data::LogLevel level) {
  switch (level) {
    case data::LogLevel::Error: return "ERROR";
    case data::LogLevel::Warning: return "WARN";
    case data::LogLevel::Info:
    default: return "INFO";
  }
}

}  // namespace

data::LogLevel classify_log_line(data::LogStream stream, const std::string& text) {
  // Whole words only, so "default" does not read as "fault"
  static const std::array<std::string, 11> kErrorWords{
    "error", "errors", "critical", "fatal", "fault", "faults", "failed", "failure",
    "exception", "terminate", "aborted"};
  static const std::array<std::string, 3> kWarningWords{"warn", "warning", "warnings"};
  bool warning = stream == data::LogStream::Stderr;
  std::string word;
  for (size_t i = 0; i <= text.size(); ++i) {
    const unsigned char c = i < text.size() ? static_cast<unsigned char>(text[i]) : ' ';
    if (std::isalpha(c)) {
      word.push_back(static_cast<char>(std::tolower(c)));
      continue;
    }
    if (word.empty()) continue;
    if (std::find(kErrorWords.begin(), kErrorWords.end(), word) != kErrorWords.end()) {
      return data::LogLevel::Error;
    }
    if (std::find(kWarningWords.begin(), kWarningWords.end(), word) != kWarningWords.end()) {
      warning = true;
    }
    word.clear();
  }
  return warning ? data::LogLevel::Warning : data::LogLevel::Info;
}

LogCapture& LogCapture::instance() {
  static LogCapture capture;
  return capture;
}

bool LogCapture::installed() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return installed_;
}

void LogCapture::install(const std::filesystem::path& session_log) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (installed_) return;

  std::error_code ec;
  std::filesystem::create_directories(session_log.parent_path(), ec);
  session_log_.open(session_log, std::ios::app);
  if (!session_log_) {
    throw std::runtime_error(
      "LogCapture: cannot open session log '" + session_log.string() +
      "'; check the directory exists and is writable");
  }

  std::fflush(stdout);
  std::fflush(stderr);
  for (size_t i = 0; i < readers_.size(); ++i) {
    const int fd = i == 0 ? STDOUT_FILENO : STDERR_FILENO;
    const data::LogStream stream = i == 0 ? data::LogStream::Stdout : data::LogStream::Stderr;
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
      throw std::runtime_error(
        std::string("LogCapture: pipe() failed: ") + std::strerror(errno));
    }
    const int original = ::dup(fd);
    if (original < 0 || ::dup2(pipe_fds[1], fd) < 0) {
      throw std::runtime_error(
        std::string("LogCapture: redirecting the stream failed: ") + std::strerror(errno));
    }
    ::close(pipe_fds[1]);
    readers_[i].pipe_fd.store(pipe_fds[0]);
    // The capture threads live as long as the process: they end when it does.
    std::thread(&LogCapture::read_loop, this, std::ref(readers_[i]), original, stream).detach();
  }
  installed_ = true;
}

int LogCapture::subscribe(std::function<void(const LogLine&)> callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  subscribers_.emplace(next_id_, std::move(callback));
  return next_id_++;
}

void LogCapture::unsubscribe(int id) {
  std::lock_guard<std::mutex> lock(mutex_);
  subscribers_.erase(id);
}

bool LogCapture::drain(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    bool idle = true;
    for (auto& reader : readers_) {
      const int fd = reader.pipe_fd.load();
      if (fd < 0) continue;
      // Bytes still in the pipe are checked before the busy flag: the capture thread sets
      // busy before its read() empties the pipe, so seeing both clear means the bytes
      // written before this call have been handled.
      int unread = 0;
      if (::ioctl(fd, FIONREAD, &unread) != 0) unread = 0;
      if (unread > 0 || reader.busy.load()) idle = false;
    }
    if (idle) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

void LogCapture::read_loop(Reader& reader, int original_fd, data::LogStream stream) {
  const int pipe_fd = reader.pipe_fd.load();
  std::array<char, 4096> buffer;
  std::string pending;
  while (true) {
    // poll() before read() so busy is set only while bytes are in hand, which drain()
    // relies on.
    pollfd ready{pipe_fd, POLLIN, 0};
    const int polled = ::poll(&ready, 1, -1);
    if (polled < 0 && errno == EINTR) continue;
    if (polled < 0) return;
    reader.busy.store(true);
    const ssize_t got = ::read(pipe_fd, buffer.data(), buffer.size());
    if (got < 0 && errno == EINTR) {
      reader.busy.store(false);
      continue;
    }
    if (got <= 0) {
      reader.busy.store(false);
      return;
    }
    write_all(original_fd, buffer.data(), static_cast<size_t>(got));
    pending.append(buffer.data(), static_cast<size_t>(got));
    size_t start = 0;
    for (size_t end; (end = pending.find('\n', start)) != std::string::npos; start = end + 1) {
      std::string text = pending.substr(start, end - start);
      if (!text.empty() && text.back() == '\r') text.pop_back();
      if (text.empty()) continue;
      LogLine line;
      line.ts = data::make_timestamp_now();
      line.stream = stream;
      line.level = classify_log_line(stream, text);
      line.text = std::move(text);
      dispatch(std::move(line));
    }
    pending.erase(0, start);
    reader.busy.store(false);
  }
}

void LogCapture::dispatch(LogLine line) {
  std::lock_guard<std::mutex> lock(mutex_);
  session_log_ << utc_string(line.ts.realtime) << ' ' << level_name(line.level) << ' '
               << (line.stream == data::LogStream::Stderr ? "stderr" : "stdout") << ' '
               << line.text << '\n';
  session_log_.flush();
  for (const auto& [id, callback] : subscribers_) callback(line);
}

}  // namespace trossen::utils
