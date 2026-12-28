// StreamingSession — portable orchestration of the live loop. See streaming_session.hpp.
#include "td/core/streaming_session.hpp"

#include "td/core/control_plane.hpp"

#include <chrono>
#include <vector>

namespace td::core {

// How long a PONG or the final ERROR may wait for a frame in flight, and how long the peer gets to read
// that ERROR.
constexpr auto kFinalErrorGrace = std::chrono::milliseconds(500);

proto::VideoFrame BuildVideoFrame(encode::Codec codec, bool is_keyframe, std::uint64_t pts_100ns,
                                  std::uint32_t seq, const std::uint8_t* data, std::size_t size) {
  proto::VideoFrame vf;
  vf.codec_id = (codec == encode::Codec::H264) ? proto::kCodecH264 : proto::kCodecHEVC;
  vf.frame_type = is_keyframe ? proto::kFrameIDR : proto::kFrameDelta;
  vf.vflags = 0;
  vf.pts_us = pts_100ns / 10;  // 100-ns ticks -> microseconds
  vf.seq = seq;
  vf.bitstream.assign(data, data + size);
  return vf;
}

void StreamingSession::Send(const proto::Message& msg) {
  const auto bytes = proto::encode(msg);
  SendLocked(std::unique_lock<std::timed_mutex>(send_mutex_), bytes);
}

void StreamingSession::SendPong(std::uint64_t token) {
  // The control thread must get back to reading: the next message may be the one that ends the session.
  std::unique_lock<std::timed_mutex> lock(send_mutex_, kFinalErrorGrace);
  if (lock.owns_lock()) SendLocked(std::move(lock), proto::encode(proto::Pong{token}));
}

void StreamingSession::SendLocked(std::unique_lock<std::timed_mutex> lock,
                                  const std::vector<std::uint8_t>& bytes) {
  if (!running_) return;  // stopped while waiting for the lock: nothing may follow a final ERROR
  const bool should_close = !channel_.SendAll(bytes) && running_.exchange(false);
  lock.unlock();
  if (should_close) channel_.Close();
}

void StreamingSession::SendErrorAndStop(std::uint16_t code, const char* reason) {
  auto bytes = proto::encode(proto::ErrorMsg{code, reason});
  {
    std::unique_lock<std::timed_mutex> lock(send_mutex_, kFinalErrorGrace);
    running_ = false;
    if (!lock.owns_lock()) return;  // a peer that stopped reading would not see the ERROR either
    if (!channel_.SendAll(bytes)) return;
  }
  // The owner closes the channel once Run() returns, and Run() joins this thread. Closing a TCP socket
  // with unread input resets it, which can discard the ERROR, so give the peer time to read it first.
  // (Not a drain: a blocked Recv is not guaranteed to wake, and the session must stop.)
  std::this_thread::sleep_for(kFinalErrorGrace);
}

void StreamingSession::OnFrame(const capture::CapturedFrame& f) {
  if (!running_) return;
  if (!encoder_ready_) {
    config_.width = f.width;
    config_.height = f.height;
    if (encoder_.Initialize(capture_.GetDevice(), config_) != encode::EncodeStatus::Ok) {
      if (running_.exchange(false)) channel_.Close();
      return;
    }
    encoder_ready_ = true;
  }

  const bool idr = force_idr_.exchange(false);
  bool got_packet = false;
  encoder_.EncodeFrame(f.encoder_texture, f.timestamp_100ns, idr,
                       [this, &f, &got_packet](const encode::EncodedPacket& p) {
                         got_packet = true;
                         auto vf = BuildVideoFrame(config_.codec, p.is_keyframe, f.timestamp_100ns,
                                                   seq_.fetch_add(1), p.data, p.size);
                         Send(vf);
                       });
  if (idr && !got_packet) force_idr_ = true;  // the keyframe is still owed
}

void StreamingSession::ControlLoop() {
  proto::FrameParser parser;
  std::vector<std::uint8_t> buf(64 * 1024);
  while (running_) {
    const std::int64_t n = channel_.Recv(buf);
    if (n <= 0) { running_ = false; break; }
    parser.feed(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
    while (running_) {
      proto::WireError perr = proto::WireError::Ok;
      auto raw = parser.next(perr);
      if (!raw) {
        if (perr != proto::WireError::NeedMoreData) running_ = false;  // corrupt stream → terminal
        break;
      }
      proto::WireError derr = proto::WireError::Ok;
      auto msg = proto::decode_message(*raw, derr);
      if (!msg) {
        // PROTOCOL.md §4: a HELLO with another version, at any point, gets a typed ERROR and we stop.
        if (derr == proto::WireError::UnsupportedVersion && raw->type == proto::ctrl::kHello) {
          SendErrorAndStop(proto::kErrVersionMismatch, "unsupported protocol version");
          break;
        }
        continue;  // skip a single bad message; framing stayed in sync
      }
      const ControlActions act = HandleControlMessage(*msg);
      if (act.force_idr) force_idr_ = true;
      if (act.send_pong) SendPong(act.pong_token);
      if (act.disconnect) { running_ = false; break; }
      // act.format_change / act.have_client_caps are captured by the control plane but intentionally
      // not acted on in M4: mid-session renegotiation + capability-driven adaptation are M5.
    }
  }
  // The session is over. A frame may still be stuck in SendAll, and capture Stop() waits for it.
  channel_.Close();
  control_done_ = true;
}

bool StreamingSession::Run() {
  running_ = true;
  control_done_ = false;

  // Announce the host's capabilities + the negotiated format.
  Send(proto::Hello{proto::kProtocolVersion, proto::kMaskHEVC | proto::kMaskH264,
                    static_cast<std::uint16_t>(config_.width),
                    static_cast<std::uint16_t>(config_.height), config_.max_bitrate_kbps,
                    static_cast<std::uint16_t>(config_.fps), 0});
  Send(proto::Welcome{proto::kProtocolVersion,
                      config_.codec == encode::Codec::H264 ? proto::kCodecH264 : proto::kCodecHEVC,
                      static_cast<std::uint16_t>(config_.width),
                      static_cast<std::uint16_t>(config_.height), config_.target_bitrate_kbps,
                      static_cast<std::uint16_t>(config_.fps), 0});
  if (!running_) return false;

  control_thread_ = std::thread([this] { ControlLoop(); });

  const bool started =
      capture_.Start(target_, [this](const capture::CapturedFrame& f) { OnFrame(f); }) ==
      capture::CaptureStatus::Ok;
  if (!started) {
    if (running_.exchange(false)) channel_.Close();
  }

  while (running_) std::this_thread::sleep_for(std::chrono::milliseconds(20));

  // The control thread may still be sending the final ERROR. Give it its time, but no longer: if the peer
  // reads nothing, only closing the channel lets that thread and the capture thread go.
  const auto deadline = std::chrono::steady_clock::now() + 3 * kFinalErrorGrace;
  while (!control_done_ && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  channel_.Close();

  capture_.Stop();
  encoder_.Shutdown();
  if (control_thread_.joinable()) control_thread_.join();
  return started;
}

void StreamingSession::Stop() {
  running_ = false;
  channel_.Close();  // unblock the control thread's blocking Recv so Run() can join it
}

}  // namespace td::core
