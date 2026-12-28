// Live-loop test for StreamingSession (M4), driven entirely by fakes in WSL: a fake capture source
// delivering frames on its own thread, a fake encoder, and an in-memory byte channel. Verifies the
// host streams continuous VIDEO_FRAMEs (IDR first, deltas after), answers PING with PONG, and forces
// an IDR on KEYFRAME_REQUEST.
#include "td/core/streaming_session.hpp"

#include "td/protocol/wire.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

using namespace td;

namespace {

class FakeChannel : public core::IByteChannel {
 public:
  explicit FakeChannel(int fail_send_after = -1) : fail_send_after_(fail_send_after) {}
  bool SendAll(std::span<const std::uint8_t> d) override {
    std::lock_guard<std::mutex> l(m_);
    if (!open_) return false;
    if (fail_send_after_ >= 0 && send_calls_ >= fail_send_after_) return false;
    ++send_calls_;
    sent_.insert(sent_.end(), d.begin(), d.end());
    cv_.notify_all();
    return true;
  }
  std::int64_t Recv(std::span<std::uint8_t> buf) override {
    std::unique_lock<std::mutex> l(m_);
    in_recv_ = true;
    cv_.notify_all();
    cv_.wait(l, [&] { return !inbound_.empty() || !open_; });
    if (inbound_.empty()) return 0;  // closed
    const std::size_t n = std::min(buf.size(), inbound_.size());
    std::copy(inbound_.begin(), inbound_.begin() + n, buf.data());
    inbound_.erase(inbound_.begin(), inbound_.begin() + n);
    return static_cast<std::int64_t>(n);
  }
  void WaitUntilInRecv() {
    std::unique_lock<std::mutex> l(m_);
    cv_.wait(l, [&] { return in_recv_ || !open_; });
  }
  void PushInbound(const std::vector<std::uint8_t>& d) {
    std::lock_guard<std::mutex> l(m_);
    inbound_.insert(inbound_.end(), d.begin(), d.end());
    cv_.notify_all();
  }
  void Close() override {
    std::lock_guard<std::mutex> l(m_);
    open_ = false;
    cv_.notify_all();
  }
  std::vector<std::uint8_t> Sent() {
    std::lock_guard<std::mutex> l(m_);
    return sent_;
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  std::vector<std::uint8_t> sent_, inbound_;
  bool open_ = true;
  bool in_recv_ = false;
  int fail_send_after_ = -1;
  int send_calls_ = 0;
};

// A peer that stops reading: once HELLO and WELCOME are out, SendAll blocks until Close().
class StalledChannel : public FakeChannel {
 public:
  explicit StalledChannel(int sends_before_stall = 2) : sends_before_stall_(sends_before_stall) {}
  bool SendAll(std::span<const std::uint8_t> d) override {
    std::unique_lock<std::mutex> l(stall_m_);
    if (calls_++ < sends_before_stall_) return FakeChannel::SendAll(d);
    stall_cv_.notify_all();
    stall_cv_.wait(l, [&] { return closed_; });
    return false;
  }
  void Close() override {
    {
      std::lock_guard<std::mutex> l(stall_m_);
      closed_ = true;
      stall_cv_.notify_all();
    }
    FakeChannel::Close();
  }
  bool WaitUntilStalled() {
    std::unique_lock<std::mutex> l(stall_m_);
    return stall_cv_.wait_for(l, std::chrono::seconds(3), [&] { return calls_ > sends_before_stall_; });
  }

 private:
  const int sends_before_stall_;
  std::mutex stall_m_;
  std::condition_variable stall_cv_;
  int calls_ = 0;
  bool closed_ = false;
};

class FakeCapture : public capture::ICaptureSource {
 public:
  explicit FakeCapture(capture::CaptureStatus start_status = capture::CaptureStatus::Ok,
                       std::function<void()> before_start = {})
      : start_status_(start_status), before_start_(std::move(before_start)) {}
  capture::CaptureStatus Start(const capture::CaptureTarget&, capture::FrameCallback cb) override {
    if (before_start_) before_start_();
    if (start_status_ != capture::CaptureStatus::Ok) return start_status_;
    cb_ = std::move(cb);
    running_ = true;
    th_ = std::thread([this] {
      std::uint64_t id = 0;
      while (running_) {
        capture::CapturedFrame f;
        f.encoder_texture = reinterpret_cast<void*>(0x1);
        f.width = 1280;
        f.height = 720;
        f.frame_id = id;
        f.timestamp_100ns = id * 100000;
        if (cb_) cb_(f);
        ++id;
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
      }
    });
    return capture::CaptureStatus::Ok;
  }
  void Stop() override {
    running_ = false;
    if (th_.joinable()) th_.join();
  }
  bool IsCapturing() const override { return running_; }
  void* GetDevice() const override { return reinterpret_cast<void*>(0x1); }

 private:
  capture::FrameCallback cb_;
  capture::CaptureStatus start_status_;
  std::function<void()> before_start_;
  std::atomic<bool> running_{false};
  std::thread th_;
};

class FakeEncoder : public encode::IEncoder {
 public:
  explicit FakeEncoder(std::chrono::milliseconds latency = std::chrono::milliseconds(0),
                       encode::EncodeStatus init_status = encode::EncodeStatus::Ok,
                       std::function<void()> before_init = {})
      : latency_(latency), init_status_(init_status), before_init_(std::move(before_init)) {}
  encode::EncodeStatus Initialize(void*, const encode::EncoderConfig&) override {
    if (before_init_) before_init_();
    return init_status_;
  }
  encode::EncodeStatus EncodeFrame(void*, std::uint64_t, bool force_idr,
                                   const encode::PacketCallback& cb) override {
    if (latency_.count() > 0) std::this_thread::sleep_for(latency_);
    if (failures_ > 0) {
      --failures_;
      return failure_status_;
    }
    const std::uint8_t fake[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    encode::EncodedPacket p;
    p.data = fake;
    p.size = sizeof(fake);
    p.is_keyframe = force_idr;  // the fake honors the requested keyframe flag
    if (cb) cb(p);
    return encode::EncodeStatus::Ok;
  }
  encode::EncodeStatus Flush(const encode::PacketCallback&) override { return encode::EncodeStatus::Ok; }
  void Shutdown() override {}
  // The next n frames produce no packet and return `status`; the real encoder can lose one and say Ok.
  void FailNextFrames(int n, encode::EncodeStatus status = encode::EncodeStatus::EncodeFailed) {
    failure_status_ = status;
    failures_ = n;
  }

 private:
  std::atomic<int> failures_{0};
  encode::EncodeStatus failure_status_ = encode::EncodeStatus::EncodeFailed;
  std::chrono::milliseconds latency_;
  encode::EncodeStatus init_status_;
  std::function<void()> before_init_;
};

// Parse every complete §5 message out of a byte buffer.
std::vector<proto::Message> ParseAll(const std::vector<std::uint8_t>& bytes) {
  proto::FrameParser parser;
  parser.feed(bytes);
  std::vector<proto::Message> out;
  while (true) {
    proto::WireError e = proto::WireError::Ok;
    auto raw = parser.next(e);
    if (!raw) break;
    proto::WireError de = proto::WireError::Ok;
    if (auto m = proto::decode_message(*raw, de)) out.push_back(*m);
  }
  return out;
}

template <typename Pred>
bool WaitFor(FakeChannel& ch, Pred pred, int timeout_ms = 3000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred(ParseAll(ch.Sent()))) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

int countVideoFrames(const std::vector<proto::Message>& msgs) {
  int n = 0;
  for (auto& m : msgs) if (std::holds_alternative<proto::VideoFrame>(m)) ++n;
  return n;
}

// Runs a session on its own thread. The encoder is slow so that a frame is nearly always in flight
// when a control message is handled.
class LiveSession {
 public:
  LiveSession() : done_(std::async(std::launch::async, [this] { return session_.Run(); })) {}
  ~LiveSession() { session_.Stop(); }  // done_'s destructor then waits for Run()

  bool WaitForVideo(int frames) {
    return WaitFor(ch, [&](const auto& msgs) { return countVideoFrames(msgs) >= frames; });
  }
  // True if Run() returned without anyone calling Stop() or closing the channel.
  bool EndedByItself() { return done_.wait_for(std::chrono::seconds(3)) == std::future_status::ready; }
  bool StillRunning() { return done_.wait_for(std::chrono::seconds(0)) != std::future_status::ready; }

  FakeChannel ch;

 private:
  static encode::EncoderConfig Config() {
    encode::EncoderConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.fps = 60;
    return cfg;
  }
  FakeCapture cap_;
  FakeEncoder enc_{std::chrono::milliseconds(15)};
  core::StreamingSession session_{cap_, enc_, ch, Config(), capture::CaptureTarget{L"FAKE"}};
  std::future<bool> done_;
};

std::vector<std::uint8_t> ClientHello(std::uint16_t version) {
  return proto::encode(proto::Hello{version, proto::kMaskHEVC, 2360, 1640, 80000, 60, 0});
}

int countErrors(const std::vector<proto::Message>& msgs) {
  int n = 0;
  for (auto& m : msgs) if (std::holds_alternative<proto::ErrorMsg>(m)) ++n;
  return n;
}

// Exactly one ERROR went out, it is VERSION_MISMATCH, and nothing was sent after it.
void ExpectEndsWithVersionMismatch(const std::vector<proto::Message>& msgs) {
  EXPECT_EQ(countErrors(msgs), 1);
  ASSERT_FALSE(msgs.empty());
  const auto* err = std::get_if<proto::ErrorMsg>(&msgs.back());
  ASSERT_NE(err, nullptr) << "ERROR must be the last message sent";
  EXPECT_EQ(err->code, proto::kErrVersionMismatch);
}

}  // namespace

TEST(BuildVideoFrame, MapsFieldsAndConvertsPts) {
  const std::uint8_t bits[3] = {1, 2, 3};
  auto vf = core::BuildVideoFrame(encode::Codec::Hevc, /*is_keyframe=*/true, /*pts_100ns=*/1'000'000,
                                  /*seq=*/5, bits, sizeof(bits));
  EXPECT_EQ(vf.codec_id, proto::kCodecHEVC);
  EXPECT_EQ(vf.frame_type, proto::kFrameIDR);
  EXPECT_EQ(vf.pts_us, 100000u);  // 1,000,000 ticks of 100ns = 100,000 us
  EXPECT_EQ(vf.seq, 5u);
  EXPECT_EQ(vf.bitstream, std::vector<std::uint8_t>({1, 2, 3}));
  auto delta = core::BuildVideoFrame(encode::Codec::H264, false, 0, 0, bits, 3);
  EXPECT_EQ(delta.codec_id, proto::kCodecH264);
  EXPECT_EQ(delta.frame_type, proto::kFrameDelta);
}

TEST(StreamingSession, LiveLoopStreamsAndHandlesControl) {
  FakeChannel ch;
  FakeCapture cap;
  FakeEncoder enc;
  encode::EncoderConfig cfg;
  cfg.codec = encode::Codec::Hevc;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.fps = 60;
  cfg.target_bitrate_kbps = 50000;
  cfg.max_bitrate_kbps = 80000;

  core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"FAKE"});
  std::thread runner([&] { session.Run(); });

  // Continuous streaming: opening HELLO+WELCOME then several VIDEO_FRAMEs.
  ASSERT_TRUE(WaitFor(ch, [](const auto& msgs) { return countVideoFrames(msgs) >= 5; }));
  {
    auto msgs = ParseAll(ch.Sent());
    ASSERT_GE(static_cast<int>(msgs.size()), 2);
    ASSERT_TRUE(std::holds_alternative<proto::Hello>(msgs[0]));
    ASSERT_TRUE(std::holds_alternative<proto::Welcome>(msgs[1]));
    // The handshake must advertise the real resolution, not 0x0.
    EXPECT_EQ(std::get<proto::Hello>(msgs[0]).max_width, 1280u);
    EXPECT_EQ(std::get<proto::Hello>(msgs[0]).max_height, 720u);
    EXPECT_EQ(std::get<proto::Welcome>(msgs[1]).width, 1280u);
    EXPECT_EQ(std::get<proto::Welcome>(msgs[1]).height, 720u);
    // First video frame is an IDR; later ones are deltas (no keyframe requested yet).
    bool firstVideoIsIdr = false, sawDelta = false;
    for (auto& m : msgs) {
      if (auto* vf = std::get_if<proto::VideoFrame>(&m)) {
        if (!firstVideoIsIdr && vf->seq == 0) firstVideoIsIdr = (vf->frame_type == proto::kFrameIDR);
        if (vf->frame_type == proto::kFrameDelta) sawDelta = true;
      }
    }
    EXPECT_TRUE(firstVideoIsIdr);
    EXPECT_TRUE(sawDelta);
  }

  // PING -> PONG echoing the token.
  ch.PushInbound(proto::encode(proto::Ping{0x123456789ABCull}));
  ASSERT_TRUE(WaitFor(ch, [](const auto& msgs) {
    for (auto& m : msgs)
      if (auto* p = std::get_if<proto::Pong>(&m)) if (p->token == 0x123456789ABCull) return true;
    return false;
  }));

  // KEYFRAME_REQUEST -> a later VIDEO_FRAME is an IDR. Record the current high-water seq first.
  std::uint32_t seqBefore = 0;
  for (auto& m : ParseAll(ch.Sent()))
    if (auto* vf = std::get_if<proto::VideoFrame>(&m)) seqBefore = std::max(seqBefore, vf->seq);
  ch.PushInbound(proto::encode(proto::KeyframeRequest{1, 0}));
  ASSERT_TRUE(WaitFor(ch, [&](const auto& msgs) {
    for (auto& m : msgs)
      if (auto* vf = std::get_if<proto::VideoFrame>(&m))
        if (vf->seq > seqBefore && vf->frame_type == proto::kFrameIDR) return true;
    return false;
  }));

  // Stop() alone must unblock the control thread's Recv and let Run() join (no manual channel close):
  // this exercises the production Ctrl+C/disconnect shutdown path.
  session.Stop();
  runner.join();
}

// ---- PROTOCOL.md §4: a HELLO with another version gets ERROR VERSION_MISMATCH and the host stops ----

TEST(StreamingSessionVersion, UnsupportedHelloSendsErrorAndStops) {
  for (std::uint16_t v : {std::uint16_t{0}, std::uint16_t{2}, std::uint16_t{0xFFFF}}) {
    SCOPED_TRACE(v);
    LiveSession s;
    s.ch.PushInbound(ClientHello(v));
    ASSERT_TRUE(s.EndedByItself());
    ExpectEndsWithVersionMismatch(ParseAll(s.ch.Sent()));
  }
}

TEST(StreamingSessionVersion, UnsupportedHelloMidStreamSendsErrorAndStops) {
  LiveSession s;
  s.ch.PushInbound(ClientHello(1));
  ASSERT_TRUE(s.WaitForVideo(3));
  s.ch.PushInbound(ClientHello(2));
  ASSERT_TRUE(s.EndedByItself());
  ExpectEndsWithVersionMismatch(ParseAll(s.ch.Sent()));
}

TEST(StreamingSessionVersion, MessagesAfterUnsupportedHelloAreNotAnswered) {
  LiveSession s;
  auto bytes = ClientHello(2);
  for (const auto& more : {ClientHello(2), proto::encode(proto::Ping{0x77}), ClientHello(1)})
    bytes.insert(bytes.end(), more.begin(), more.end());
  s.ch.PushInbound(bytes);
  ASSERT_TRUE(s.EndedByItself());
  const auto msgs = ParseAll(s.ch.Sent());
  ExpectEndsWithVersionMismatch(msgs);
  for (auto& m : msgs) EXPECT_FALSE(std::holds_alternative<proto::Pong>(m));
}

// The owner closes the channel when Run() returns; an immediate close can destroy an ERROR in transit.
TEST(StreamingSessionVersion, ChannelOutlivesTheErrorSoThePeerCanReadIt) {
  LiveSession s;
  s.ch.PushInbound(ClientHello(2));
  ASSERT_TRUE(WaitFor(s.ch, [](const auto& msgs) { return countErrors(msgs) == 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_TRUE(s.StillRunning());
  EXPECT_TRUE(s.EndedByItself());
}

TEST(StreamingSessionVersion, SupportedAndRepeatedHelloKeepStreaming) {
  LiveSession s;
  s.ch.PushInbound(ClientHello(1));
  ASSERT_TRUE(s.WaitForVideo(2));
  s.ch.PushInbound(ClientHello(1));
  s.ch.PushInbound(proto::encode(proto::Ping{0x55}));  // answered only after both HELLOs are handled
  ASSERT_TRUE(WaitFor(s.ch, [](const auto& msgs) {
    for (auto& m : msgs)
      if (auto* p = std::get_if<proto::Pong>(&m)) if (p->token == 0x55) return true;
    return false;
  }));
  ASSERT_TRUE(s.WaitForVideo(countVideoFrames(ParseAll(s.ch.Sent())) + 3));
  EXPECT_TRUE(s.StillRunning());
  EXPECT_EQ(countErrors(ParseAll(s.ch.Sent())), 0);
}

// ---- Startup / runtime error cleanup: Run() must unblock its control thread and return promptly ----

TEST(StreamingSessionErrors, CaptureStartFailureExitsPromptlyAndReturnsFalse) {
  FakeChannel ch;
  FakeCapture cap{capture::CaptureStatus::MonitorNotFound, [&] { ch.WaitUntilInRecv(); }};
  FakeEncoder enc;
  encode::EncoderConfig cfg;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.fps = 60;
  core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"MISSING"});

  auto done = std::async(std::launch::async, [&] { return session.Run(); });
  const bool exited = done.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  if (!exited) session.Stop();  // avoid hanging the test runner on failure
  ASSERT_TRUE(exited) << "Run() hung waiting for the control thread after capture Start() failed";
  EXPECT_FALSE(done.get());
}

TEST(StreamingSessionErrors, EncoderInitFailureExitsPromptly) {
  FakeChannel ch;
  FakeCapture cap;
  FakeEncoder enc{std::chrono::milliseconds(0), encode::EncodeStatus::SessionInitFailed,
                  [&] { ch.WaitUntilInRecv(); }};
  encode::EncoderConfig cfg;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.fps = 60;
  core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"FAKE"});

  auto done = std::async(std::launch::async, [&] { return session.Run(); });
  const bool exited = done.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  if (!exited) session.Stop();  // avoid hanging the test runner on failure
  ASSERT_TRUE(exited) << "Run() hung waiting for the control thread after encoder Initialize() failed";
}

TEST(StreamingSessionErrors, SendFailureUnblocksControlLoopAndExitsPromptly) {
  // Let HELLO and WELCOME succeed so the control thread is running, then fail the first VIDEO_FRAME
  // write while Recv() stays open/blocked (e.g. write-side error on a half-open connection).
  FakeChannel ch{/*fail_send_after=*/2};
  FakeCapture cap;
  FakeEncoder enc;
  encode::EncoderConfig cfg;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.fps = 60;
  core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"FAKE"});

  auto done = std::async(std::launch::async, [&] { return session.Run(); });
  const bool exited = done.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  if (!exited) session.Stop();  // avoid hanging the test runner on failure
  ASSERT_TRUE(exited) << "Run() hung waiting for the control thread after SendAll() failed";
}

// The peer ends the session while a frame is stuck in SendAll. capture Stop() waits for that frame, so
// the session has to close the channel itself, or the host never gets back to waiting for the iPad.
TEST(StreamingSessionErrors, PeerEndingSessionReleasesAStalledSend) {
  const std::vector<std::uint8_t> corrupt(8, 0xFF);
  auto after_pings = proto::encode(proto::Ping{1});  // answering must not wait for the stalled frame
  for (const auto& m : {proto::encode(proto::Ping{2}), proto::encode(proto::Disconnect{0, ""})})
    after_pings.insert(after_pings.end(), m.begin(), m.end());
  int n = 0;
  for (const auto& last :
       {proto::encode(proto::Disconnect{0, ""}), corrupt, ClientHello(2), after_pings}) {
    SCOPED_TRACE(n++);
    StalledChannel ch;
    FakeCapture cap;
    FakeEncoder enc;
    encode::EncoderConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"FAKE"});

    auto done = std::async(std::launch::async, [&] { return session.Run(); });
    EXPECT_TRUE(ch.WaitUntilStalled());
    ch.PushInbound(last);
    const bool exited = done.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (!exited) session.Stop();  // avoid hanging the test runner on failure
    EXPECT_TRUE(exited) << "Run() hung on the stalled send after the peer ended the session";
  }
}

// The final ERROR itself can be what gets stuck. Nobody else would close the channel then.
TEST(StreamingSessionErrors, StalledFinalErrorDoesNotHoldTheSession) {
  StalledChannel ch{/*sends_before_stall=*/2};
  FakeCapture cap;
  FakeEncoder enc{std::chrono::milliseconds(300)};  // ERROR gets to the channel before the first frame
  core::StreamingSession session(cap, enc, ch, encode::EncoderConfig{}, capture::CaptureTarget{L"FAKE"});
  ch.PushInbound(ClientHello(2));

  auto done = std::async(std::launch::async, [&] { return session.Run(); });
  const bool exited = done.wait_for(std::chrono::seconds(4)) == std::future_status::ready;
  if (!exited) session.Stop();  // avoid hanging the test runner on failure
  EXPECT_TRUE(exited) << "Run() hung on an ERROR the peer never read";
}

TEST(StreamingSessionErrors, KeyframeIsStillOwedAfterAFailedEncode) {
  for (const auto status : {encode::EncodeStatus::EncodeFailed, encode::EncodeStatus::Ok}) {
    SCOPED_TRACE(encode::to_string(status));
    FakeChannel ch;
    FakeCapture cap;
    FakeEncoder enc;
    enc.FailNextFrames(1, status);  // the frame that should have been the opening IDR
    encode::EncoderConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    core::StreamingSession session(cap, enc, ch, cfg, capture::CaptureTarget{L"FAKE"});

    auto done = std::async(std::launch::async, [&] { return session.Run(); });
    const bool streamed = WaitFor(ch, [](const auto& msgs) { return countVideoFrames(msgs) >= 1; });
    session.Stop();
    done.get();
    ASSERT_TRUE(streamed);
    for (auto& m : ParseAll(ch.Sent())) {
      if (auto* vf = std::get_if<proto::VideoFrame>(&m)) {
        EXPECT_EQ(vf->frame_type, proto::kFrameIDR) << "the iPad cannot decode a stream that opens on a delta";
        break;
      }
    }
  }
}
