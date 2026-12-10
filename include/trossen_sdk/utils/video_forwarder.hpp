/**
 * @file video_forwarder.hpp
 * @brief Forwards encoded camera video packets to one receiver over TCP.
 */

#ifndef TROSSEN_SDK__UTILS__VIDEO_FORWARDER_HPP_
#define TROSSEN_SDK__UTILS__VIDEO_FORWARDER_HPP_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "trossen_sdk/utils/video_encoder.hpp"

namespace trossen::utils {

/**
 * @brief Sends encoded video packets, as the encoder produced them, to the newest TCP receiver.
 *
 * Wire format, little endian. On connect the forwarder sends the hello: the 4 bytes "TRLV", a
 * u8 version (1), then one JSON line {"codec": "h265", "streams": ["camera_main", ...]}. Each
 * packet follows as u8 stream index (into "streams"), u8 flags (bit 0: keyframe), u16 zero,
 * i64 capture time in nanoseconds since the Unix epoch, u32 byte length, then the Annex B bytes.
 * A stream's first packet on every connection is a keyframe, and the packets of a stream form an
 * unbroken sequence from that keyframe on, so a receiver can decode everything it gets.
 */
class VideoForwarder {
 public:
  /// @brief Forwarder parameters.
  struct Params {
    /// @brief TCP port to listen on, on every interface.
    uint16_t port{0};
    /// @brief Ids of the color streams to forward; the order sets each stream's index.
    std::vector<std::string> stream_ids;
    /// @brief Codec of the forwarded packets, announced in the hello.
    VideoCodec codec{VideoCodec::H264};
  };

  /**
   * @brief Listen on the port and start the sender thread.
   *
   * @param params Port, streams and codec; `stream_ids` must not be empty.
   * @throws std::invalid_argument when `stream_ids` is empty.
   * @throws std::runtime_error when the port cannot be bound.
   */
  explicit VideoForwarder(Params params);

  /// @brief Stop the sender thread and close every socket; returns within about 2 s.
  ~VideoForwarder();

  VideoForwarder(const VideoForwarder&) = delete;
  VideoForwarder& operator=(const VideoForwarder&) = delete;

  /**
   * @brief Queue one encoded packet for sending; never waits on the network.
   *
   * Thread-safe. A packet is dropped when no receiver is connected, when the queue is full, or
   * while its stream waits for a keyframe after an earlier drop. A stream id not in `stream_ids`
   * is ignored.
   *
   * @param stream_id Stream the packet belongs to.
   * @param timestamp_ns Capture time of the frame, nanoseconds since the Unix epoch.
   * @param packet The encoded frame; its bytes are taken over.
   */
  void forward(const std::string& stream_id, int64_t timestamp_ns,
               VideoEncoder::EncodedFrame&& packet) noexcept;

  /// @brief Stream ids that have been given to forward() at least once, in `stream_ids` order.
  std::vector<std::string> streams_seen() const;

 private:
  struct Queued {
    uint8_t stream;
    bool keyframe;
    int64_t timestamp_ns;
    std::vector<std::byte> data;
  };

  void sender_loop_();
  bool send_hello_(int fd) const;
  void drop_connection_locked_();

  Params params_;
  int listen_fd_{-1};

  mutable std::mutex mutex_;          ///< Guards everything below except stopping_ and sender_.
  std::condition_variable cv_;        ///< Signalled on a new packet or a stop request.
  std::deque<Queued> queue_;          ///< Packets waiting to be sent, oldest first.
  size_t queued_bytes_{0};            ///< Sum of the queued packets' sizes.
  bool connected_{false};             ///< A receiver is connected.
  std::vector<bool> wait_keyframe_;   ///< Per stream: drop until the next keyframe.
  std::vector<bool> seen_;            ///< Per stream: forward() was called for it.
  uint64_t sent_{0};                  ///< Packets sent.
  uint64_t dropped_{0};               ///< Packets dropped while a receiver was connected.
  uint64_t connections_{0};           ///< Receivers accepted.

  int client_fd_{-1};                 ///< Opened and closed only by the sender thread.

  std::atomic<bool> stopping_{false};  ///< Set once by the destructor.
  std::thread sender_;
};

}  // namespace trossen::utils

#endif  // TROSSEN_SDK__UTILS__VIDEO_FORWARDER_HPP_
