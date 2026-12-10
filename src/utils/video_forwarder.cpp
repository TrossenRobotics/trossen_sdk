/**
 * @file video_forwarder.cpp
 * @brief VideoForwarder: encoded camera packets to one TCP receiver.
 */

#include "trossen_sdk/utils/video_forwarder.hpp"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace trossen::utils {

namespace {

constexpr char kMagic[4] = {'T', 'R', 'L', 'V'};
constexpr uint8_t kWireVersion = 1;
constexpr uint8_t kFlagKeyframe = 0x01;
constexpr size_t kHeaderBytes = 16;
// About 0.3 s of three 18 Mbit/s streams. A keyframe is always queued, even past this.
constexpr size_t kMaxQueuedBytes = 2 * 1024 * 1024;
constexpr int kAcceptPollMs = 100;
constexpr auto kQueueWait = std::chrono::milliseconds(20);
// A send that cannot finish in this time means the link is gone; the connection is closed.
constexpr int kSendTimeoutMs = 2000;
// The kernel holds at most this much unsent data, so a slow link fills the forwarder's queue
// and triggers its keyframe drop rule instead of building seconds of delay in the socket.
constexpr int kNotSentLowWatermark = 256 * 1024;

// MSG_NOSIGNAL: a receiver that went away returns EPIPE instead of killing the recorder.
bool send_all(int fd, const void* data, size_t size) {
  const auto* p = static_cast<const char*>(data);
  while (size > 0) {
    const ssize_t n = ::send(fd, p, size, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

void put_le(uint8_t* out, uint64_t value, size_t bytes) {
  for (size_t i = 0; i < bytes; ++i) out[i] = static_cast<uint8_t>(value >> (8 * i));
}

}  // namespace

VideoForwarder::VideoForwarder(Params params) : params_(std::move(params)) {
  if (params_.stream_ids.empty()) {
    throw std::invalid_argument("video_forward: 'streams' is empty; list the camera ids to send");
  }
  wait_keyframe_.assign(params_.stream_ids.size(), true);
  seen_.assign(params_.stream_ids.size(), false);

  listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd_ < 0) {
    throw std::runtime_error(std::string("video_forward: socket(): ") + std::strerror(errno));
  }
  // The rig closes the last episode's connection itself, which keeps the port in TIME_WAIT for
  // about a minute; SO_REUSEADDR lets the next episode bind it anyway.
  const int one = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(params_.port);
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(listen_fd_, 4) != 0) {
    const std::string reason = std::strerror(errno);
    ::close(listen_fd_);
    throw std::runtime_error("video_forward: cannot listen on port " +
                             std::to_string(params_.port) + ": " + reason +
                             "; another recorder or an old process may hold it");
  }
  sender_ = std::thread([this]() { sender_loop_(); });
}

VideoForwarder::~VideoForwarder() {
  stopping_ = true;
  {
    // shutdown() wakes a send() blocked on a stalled link; the fd itself is closed by the
    // sender thread, which owns it.
    std::scoped_lock lk(mutex_);
    if (client_fd_ >= 0) ::shutdown(client_fd_, SHUT_RDWR);
  }
  cv_.notify_all();
  if (sender_.joinable()) sender_.join();
  if (listen_fd_ >= 0) ::close(listen_fd_);
  std::cerr << "[video_forward] port " << params_.port << ": " << sent_ << " packets sent, "
            << dropped_ << " dropped, " << connections_ << " receiver connection(s)\n";
}

void VideoForwarder::forward(const std::string& stream_id, int64_t timestamp_ns,
                             VideoEncoder::EncodedFrame&& packet) noexcept {
  try {
    const auto it = std::find(params_.stream_ids.begin(), params_.stream_ids.end(), stream_id);
    if (it == params_.stream_ids.end()) return;
    const auto index = static_cast<size_t>(it - params_.stream_ids.begin());
    {
      std::scoped_lock lk(mutex_);
      seen_[index] = true;
      if (!connected_) return;
      if (packet.is_keyframe) {
        // A keyframe replaces whatever this stream still has queued: the receiver needs nothing
        // older to decode it, and it is never dropped.
        for (auto q = queue_.begin(); q != queue_.end();) {
          if (q->stream == index) {
            queued_bytes_ -= q->data.size();
            q = queue_.erase(q);
            ++dropped_;
          } else {
            ++q;
          }
        }
        wait_keyframe_[index] = false;
      } else if (wait_keyframe_[index]) {
        ++dropped_;
        return;
      } else if (queued_bytes_ + packet.data.size() > kMaxQueuedBytes) {
        wait_keyframe_[index] = true;
        ++dropped_;
        return;
      }
      queued_bytes_ += packet.data.size();
      queue_.push_back(Queued{static_cast<uint8_t>(index), packet.is_keyframe, timestamp_ns,
                              std::move(packet.data)});
    }
    cv_.notify_one();
  } catch (...) {
    // Out of memory while queueing: the packet is lost, the stream resyncs at a keyframe.
    std::scoped_lock lk(mutex_);
    ++dropped_;
  }
}

std::vector<std::string> VideoForwarder::streams_seen() const {
  std::scoped_lock lk(mutex_);
  std::vector<std::string> out;
  for (size_t i = 0; i < seen_.size(); ++i) {
    if (seen_[i]) out.push_back(params_.stream_ids[i]);
  }
  return out;
}

bool VideoForwarder::send_hello_(int fd) const {
  std::string json = std::string("{\"codec\":\"") + video_codec_format(params_.codec) +
                     "\",\"streams\":[";
  for (size_t i = 0; i < params_.stream_ids.size(); ++i) {
    if (i > 0) json += ",";
    json += "\"" + params_.stream_ids[i] + "\"";
  }
  json += "]}\n";
  uint8_t head[5];
  std::memcpy(head, kMagic, sizeof(kMagic));
  head[4] = kWireVersion;
  return send_all(fd, head, sizeof(head)) && send_all(fd, json.data(), json.size());
}

void VideoForwarder::drop_connection_locked_() {
  if (client_fd_ >= 0) ::close(client_fd_);
  client_fd_ = -1;
  connected_ = false;
  queue_.clear();
  queued_bytes_ = 0;
}

void VideoForwarder::sender_loop_() {
  // Forwarding only moves finished packets, so it runs on CPU time nothing else wants; the
  // cameras and teleop always run first.
  sched_param sp{};
  if (::pthread_setschedparam(::pthread_self(), SCHED_IDLE, &sp) != 0) {
    std::cerr << "[video_forward] could not lower the sender thread's priority\n";
  }
  try {
    while (!stopping_) {
      // Accept a new receiver at any time; the newest one replaces the old, so a receiver whose
      // link dropped silently gets back in.
      pollfd pfd{listen_fd_, POLLIN, 0};
      bool connected;
      {
        std::scoped_lock lk(mutex_);
        connected = connected_;
      }
      if (::poll(&pfd, 1, connected ? 0 : kAcceptPollMs) > 0 && (pfd.revents & POLLIN)) {
        const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd >= 0) {
          const int one = 1;
          const timeval tv{kSendTimeoutMs / 1000, (kSendTimeoutMs % 1000) * 1000};
          const unsigned int user_timeout = kSendTimeoutMs;
          ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
          ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
          ::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, sizeof(user_timeout));
          ::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &kNotSentLowWatermark,
                       sizeof(kNotSentLowWatermark));
          const bool hello_ok = send_hello_(fd);
          std::scoped_lock lk(mutex_);
          drop_connection_locked_();
          if (hello_ok && !stopping_) {
            client_fd_ = fd;
            connected_ = true;
            ++connections_;
            std::fill(wait_keyframe_.begin(), wait_keyframe_.end(), true);
          } else {
            ::close(fd);
          }
        }
        continue;
      }

      Queued item;
      int fd;
      {
        std::unique_lock lk(mutex_);
        if (!connected_) continue;
        cv_.wait_for(lk, kQueueWait, [&]() { return stopping_ || !queue_.empty(); });
        if (stopping_ || queue_.empty()) continue;
        item = std::move(queue_.front());
        queue_.pop_front();
        queued_bytes_ -= item.data.size();
        fd = client_fd_;
      }

      uint8_t head[kHeaderBytes] = {};
      head[0] = item.stream;
      head[1] = item.keyframe ? kFlagKeyframe : 0;
      put_le(head + 4, static_cast<uint64_t>(item.timestamp_ns), 8);
      put_le(head + 12, item.data.size(), 4);
      // Header and body go out whole or the connection closes: a partial packet would break
      // the framing of every packet after it.
      const bool ok = send_all(fd, head, sizeof(head)) &&
                      send_all(fd, item.data.data(), item.data.size());
      std::scoped_lock lk(mutex_);
      if (ok) {
        ++sent_;
      } else if (client_fd_ == fd) {
        drop_connection_locked_();
      }
    }
  } catch (const std::exception& e) {
    std::cerr << "[video_forward] sender stopped: " << e.what() << "\n";
  }
  std::scoped_lock lk(mutex_);
  drop_connection_locked_();
}

}  // namespace trossen::utils
