// Integration test: drive UsbmuxClient against an in-process MOCK usbmux daemon over real loopback
// sockets. Validates the whole flow (Listen -> Attached, separate Connect -> Result{0} -> raw tunnel)
// and error reporting without any Apple software or device.
#include "td/usbmux/usbmux_client.hpp"
#include "td/usbmux/usbmux_messages.hpp"
#include "td/usbmux/usbmux_protocol.hpp"

#include <gtest/gtest.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
using test_sock_t = SOCKET;
namespace {
constexpr test_sock_t kTestBadSock = INVALID_SOCKET;
int test_close(test_sock_t s) { return closesocket(s); }
}  // namespace
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using test_sock_t = int;
namespace {
constexpr test_sock_t kTestBadSock = -1;
int test_close(test_sock_t s) { return ::close(s); }
}  // namespace
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace td::usbmux;

namespace {

test_sock_t StartLoopbackListener(std::uint16_t& port_out) {
  test_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == kTestBadSock) return kTestBadSock;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;  // ephemeral
  if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
    test_close(fd);
    return kTestBadSock;
  }
  socklen_t len = sizeof(a);
  getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
  port_out = ntohs(a.sin_port);
  if (listen(fd, 4) != 0) {
    test_close(fd);
    return kTestBadSock;
  }
  return fd;
}

bool RecvPkt(test_sock_t fd, std::string& plist) {
  std::uint8_t hb[kHeaderSize];
  std::size_t got = 0;
  while (got < kHeaderSize) {
    auto r = recv(fd, reinterpret_cast<char*>(hb) + got, static_cast<int>(kHeaderSize - got), 0);
    if (r <= 0) return false;
    got += static_cast<std::size_t>(r);
  }
  auto h = DecodeHeader(hb);
  if (!h) return false;
  const std::size_t n = h->length - kHeaderSize;
  plist.resize(n);
  got = 0;
  while (got < n) {
    auto r = recv(fd, plist.data() + got, static_cast<int>(n - got), 0);
    if (r <= 0) return false;
    got += static_cast<std::size_t>(r);
  }
  return true;
}

void SendAllBytes(test_sock_t fd, const std::uint8_t* data, std::size_t size) {
  std::size_t s = 0;
  while (s < size) {
    auto r = send(fd, reinterpret_cast<const char*>(data) + s, static_cast<int>(size - s), 0);
    if (r <= 0) return;
    s += static_cast<std::size_t>(r);
  }
}

void SendPkt(test_sock_t fd, std::uint32_t tag, const std::string& plist) {
  auto pkt = EncodePacket(
      tag, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(plist.data()),
                                         plist.size()));
  SendAllBytes(fd, pkt.data(), pkt.size());
}

std::string AttachedPlist(int device_id, const std::string& connection_type) {
  return "<plist version=\"1.0\"><dict>"
         "<key>MessageType</key><string>Attached</string>"
         "<key>DeviceID</key><integer>" + std::to_string(device_id) + "</integer>"
         "<key>Properties</key><dict>"
         "<key>ConnectionType</key><string>" + connection_type + "</string>"
         "<key>SerialNumber</key><string>MOCKUDID123</string>"
         "</dict></dict></plist>";
}

std::string ResultPlist(int number) {
  return "<plist version=\"1.0\"><dict>"
         "<key>MessageType</key><string>Result</string>"
         "<key>Number</key><integer>" + std::to_string(number) + "</integer></dict></plist>";
}

test_sock_t AcceptWithStop(test_sock_t lfd, const std::atomic<bool>& stop) {
  while (!stop.load()) {
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(lfd, &rs);
    timeval tv{0, 25000};  // 25 ms poll so Stop() stays bounded without closing under accept()
    const int r = select(static_cast<int>(lfd) + 1, &rs, nullptr, nullptr, &tv);
    if (r < 0) return kTestBadSock;
    if (r == 0) continue;
    if (stop.load()) return kTestBadSock;
    return accept(lfd, nullptr, nullptr);
  }
  return kTestBadSock;
}

// Single-connection loopback mock for exercising error responses cleanly.
class SingleShotMock {
 public:
  explicit SingleShotMock(std::function<void(test_sock_t)> handler)
      : handler_(std::move(handler)) {}
  bool Start() {
    stop_ = false;
    listen_fd_ = StartLoopbackListener(port_);
    if (listen_fd_ == kTestBadSock) return false;
    const test_sock_t lfd = listen_fd_;
    thread_ = std::thread([this, lfd] {
      test_sock_t c = AcceptWithStop(lfd, stop_);
      if (c != kTestBadSock) {
        handler_(c);
        test_close(c);
      }
    });
    return true;
  }
  std::uint16_t port() const { return port_; }
  void Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ != kTestBadSock) { test_close(listen_fd_); listen_fd_ = kTestBadSock; }
  }
  ~SingleShotMock() { Stop(); }

 private:
  std::function<void(test_sock_t)> handler_;
  test_sock_t listen_fd_ = kTestBadSock;
  std::atomic<bool> stop_{false};
  std::uint16_t port_ = 0;
  std::thread thread_;
};

// Minimal mock usbmuxd: serves one Listen connection (replies Attached), then one Connect connection
// (replies Result{0}, then echoes raw bytes).
class MockDaemon {
 public:
  bool Start() {
    stop_ = false;
    listen_fd_ = StartLoopbackListener(port_);
    if (listen_fd_ == kTestBadSock) return false;
    const test_sock_t lfd = listen_fd_;
    thread_ = std::thread([this, lfd] { Run(lfd); });
    return true;
  }

  std::uint16_t port() const { return port_; }

  void Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ != kTestBadSock) { test_close(listen_fd_); listen_fd_ = kTestBadSock; }
  }

  ~MockDaemon() { Stop(); }

  // The Connect request the mock received (read after Stop()/join for a clean happens-before).
  const std::string& last_connect() const { return last_connect_; }

 private:
  void Run(test_sock_t lfd) {
    // Connection 1: Listen -> Attached event.
    test_sock_t c1 = AcceptWithStop(lfd, stop_);
    if (c1 != kTestBadSock) {
      std::string req;
      RecvPkt(c1, req);
      const std::string attached =
          "<plist version=\"1.0\"><dict>"
          "<key>MessageType</key><string>Attached</string>"
          "<key>DeviceID</key><integer>7</integer>"
          "<key>Properties</key><dict>"
          "<key>ConnectionType</key><string>USB</string>"
          "<key>SerialNumber</key><string>MOCKUDID123</string>"
          "</dict></dict></plist>";
      SendPkt(c1, 1, attached);
      test_close(c1);  // client closes its side after reading Attached
    }
    // Connection 2: Connect -> Result{0} -> raw echo.
    test_sock_t c2 = AcceptWithStop(lfd, stop_);
    if (c2 != kTestBadSock) {
      std::string req;
      RecvPkt(c2, req);
      last_connect_ = req;  // capture for the test to assert the Connect plist after join
      const std::string result =
          "<plist version=\"1.0\"><dict>"
          "<key>MessageType</key><string>Result</string>"
          "<key>Number</key><integer>0</integer></dict></plist>";
      SendPkt(c2, 2, result);
      char buf[256];
      for (;;) {
        auto r = recv(c2, buf, sizeof(buf), 0);
        if (r <= 0) break;  // client closed the tunnel
        SendAllBytes(c2, reinterpret_cast<const std::uint8_t*>(buf), static_cast<std::size_t>(r));
      }
      test_close(c2);
    }
  }

  test_sock_t listen_fd_ = kTestBadSock;
  std::uint16_t port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::string last_connect_;  // written by the worker before sending Result; read after join
};

}  // namespace

TEST(UsbmuxClientMock, FullListenConnectTunnelFlow) {
  MockDaemon mock;
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());

  AttachedDevice dev;
  ASSERT_EQ(client.WaitForDevice(2000, dev), MuxStatus::Ok);
  EXPECT_EQ(dev.device_id, 7);
  EXPECT_EQ(dev.serial, "MOCKUDID123");
  EXPECT_EQ(dev.connection_type, "USB");

  Tunnel tunnel;
  ASSERT_EQ(client.Connect(dev.device_id, /*device_port=*/2345, tunnel), MuxStatus::Ok);
  ASSERT_TRUE(tunnel.valid());

  const std::string msg = "hello-over-usb";
  std::vector<std::uint8_t> tx(msg.begin(), msg.end());
  ASSERT_TRUE(tunnel.SendAll(tx));

  std::vector<std::uint8_t> rx(tx.size());
  std::size_t got = 0;
  while (got < rx.size()) {
    auto r = tunnel.Recv(std::span<std::uint8_t>(rx.data() + got, rx.size() - got));
    ASSERT_GT(r, 0);
    got += static_cast<std::size_t>(r);
  }
  EXPECT_EQ(rx, tx);

  tunnel.Close();  // unblock the mock's echo recv (tunnel is declared after mock, so ~Tunnel runs
                   // first on any early ASSERT, closing c2 before ~MockDaemon joins)
  mock.Stop();     // join -> happens-before for reading the captured request

  // Keep the e2e flow non-vacuous: assert the daemon actually received our Connect plist with the
  // right DeviceID and the big-endian PortNumber (2345 -> htons -> 10505).
  EXPECT_NE(mock.last_connect().find("<key>DeviceID</key><integer>7</integer>"), std::string::npos);
  EXPECT_NE(mock.last_connect().find("<key>PortNumber</key><integer>10505</integer>"), std::string::npos);
}

// Apple's service also lists an iPad it can reach over Wi-Fi sync, as a second Attached event with its own
// DeviceID. Picking that one would send the stream over the network instead of the cable.
TEST(UsbmuxClientMock, WaitForDeviceSkipsNetworkDeviceAndPicksUsb) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    SendPkt(c, 1, AttachedPlist(3, "Network"));
    SendPkt(c, 1, AttachedPlist(4, "USB"));
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  ASSERT_EQ(client.WaitForDevice(2000, dev), MuxStatus::Ok);
  EXPECT_EQ(dev.device_id, 4);
  EXPECT_EQ(dev.connection_type, "USB");
}

TEST(UsbmuxClientMock, WaitForDeviceTimesOutWhenOnlyNetworkDeviceAttached) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    SendPkt(c, 1, AttachedPlist(3, "Network"));
    char b;
    recv(c, &b, 1, 0);  // hold the connection open until the client gives up
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  EXPECT_EQ(client.WaitForDevice(200, dev), MuxStatus::Timeout);
}

TEST(UsbmuxClientMock, WaitForDeviceFindsUsbDeviceAfterManyNetworkEvents) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    for (int i = 0; i < 64; ++i) SendPkt(c, 1, AttachedPlist(3, "Network"));
    SendPkt(c, 1, AttachedPlist(4, "USB"));
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  ASSERT_EQ(client.WaitForDevice(2000, dev), MuxStatus::Ok);
  EXPECT_EQ(dev.device_id, 4);
}

// Skipped events must not restart the clock: 15 of them, 100 ms apart, outlast a 400 ms limit.
TEST(UsbmuxClientMock, WaitForDeviceTimeLimitCoversSkippedEvents) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    for (int i = 0; i < 15; ++i) {
      fd_set rs;
      FD_ZERO(&rs);
      FD_SET(c, &rs);
      timeval tv{0, 100000};
      if (select(static_cast<int>(c) + 1, &rs, nullptr, nullptr, &tv) != 0) return;  // client gave up
      SendPkt(c, 1, AttachedPlist(3, "Network"));
    }
    SendPkt(c, 1, AttachedPlist(4, "USB"));
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  EXPECT_EQ(client.WaitForDevice(400, dev), MuxStatus::Timeout);
}

// The service answers Listen with a Result before any event. A refusal is final: no device will follow.
TEST(UsbmuxClientMock, WaitForDeviceReturnsListenRefusalAtOnce) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    SendPkt(c, 1, ResultPlist(1));
    char b;
    recv(c, &b, 1, 0);  // hold the connection open until the client gives up
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  EXPECT_EQ(client.WaitForDevice(1000, dev), MuxStatus::ResultError);  // not Timeout
}

TEST(UsbmuxClientMock, WaitForDeviceKeepsWaitingAfterListenIsAccepted) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    SendPkt(c, 1, ResultPlist(0));
    SendPkt(c, 1, AttachedPlist(4, "USB"));
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  ASSERT_EQ(client.WaitForDevice(2000, dev), MuxStatus::Ok);
  EXPECT_EQ(dev.device_id, 4);
}

TEST(UsbmuxClientMock, WaitForDeviceReportsRecvFailedOnDisconnect) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);  // read Listen, then close without replying
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  EXPECT_EQ(client.WaitForDevice(2000, dev), MuxStatus::RecvFailed);
}

TEST(UsbmuxClientMock, WaitForDeviceReportsProtocolOnMalformedHeader) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    const auto bad = EncodeHeader(MuxHeader{8, kVersionPlist, kMessagePlist, 1});
    SendAllBytes(c, bad.data(), bad.size());
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  AttachedDevice dev;
  EXPECT_EQ(client.WaitForDevice(2000, dev), MuxStatus::Protocol);
}

TEST(UsbmuxClientMock, ConnectReportsProtocolOnMalformedHeader) {
  SingleShotMock mock([](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    const auto bad = EncodeHeader(MuxHeader{0xFFFFFFFFu, kVersionPlist, kMessagePlist, 2});
    SendAllBytes(c, bad.data(), bad.size());
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  Tunnel tunnel;
  EXPECT_EQ(client.Connect(7, 2345, tunnel), MuxStatus::Protocol);
  EXPECT_FALSE(tunnel.valid());
}

TEST(UsbmuxClientMock, SingleShotMockStopsPromptlyWithNoClient) {
  SingleShotMock mock([](test_sock_t) {});
  ASSERT_TRUE(mock.Start());
  std::this_thread::sleep_for(std::chrono::milliseconds(50));  // let worker enter accept()
  auto done = std::async(std::launch::async, [&] { mock.Stop(); });
  ASSERT_EQ(done.wait_for(std::chrono::seconds(1)), std::future_status::ready)
      << "SingleShotMock::Stop() hung with no connecting client";
}

// Shutdown() is how a session gets a thread back that is blocked on the cable. Winsock's own shutdown()
// does not wake one, so this has to be checked on real sockets.
TEST(UsbmuxClientMock, TunnelShutdownReleasesABlockedTransfer) {
  for (const bool sending : {true, false}) {
    SCOPED_TRACE(sending ? "SendAll" : "Recv");
    std::atomic<bool> release{false};
    SingleShotMock mock([&](test_sock_t c) {  // accepts the tunnel, then neither reads nor writes
      std::string req;
      RecvPkt(c, req);
      SendPkt(c, 2, ResultPlist(0));
      while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    ASSERT_TRUE(mock.Start());
    UsbmuxClient client("127.0.0.1", mock.port());
    Tunnel tunnel;
    ASSERT_EQ(client.Connect(7, 2345, tunnel), MuxStatus::Ok);

    auto transfer = std::async(std::launch::async, [&] {
      std::vector<std::uint8_t> buf(64 * 1024);
      if (!sending) return tunnel.Recv(buf) > 0;
      while (tunnel.SendAll(buf)) {}  // fills the socket buffers, then blocks
      return false;
    });
    EXPECT_EQ(transfer.wait_for(std::chrono::milliseconds(500)), std::future_status::timeout);
    tunnel.Shutdown();
    EXPECT_EQ(transfer.wait_for(std::chrono::seconds(2)), std::future_status::ready)
        << "still blocked after Shutdown()";
    release = true;  // the peer hangs up, which ends the transfer in any case
    EXPECT_FALSE(transfer.get());
  }
}

// Data larger than the socket buffers must arrive whole and in order from a peer that reads slowly.
TEST(UsbmuxClientMock, TunnelSendsLargeDataWholeToASlowReader) {
  std::vector<std::uint8_t> sent(8 * 1024 * 1024);
  for (std::size_t i = 0; i < sent.size(); ++i) sent[i] = static_cast<std::uint8_t>(i * 31 + (i >> 12));
  std::vector<std::uint8_t> got;
  SingleShotMock mock([&](test_sock_t c) {
    std::string req;
    RecvPkt(c, req);
    SendPkt(c, 2, ResultPlist(0));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // long enough for the sender to block
    std::vector<char> buf(256 * 1024);
    while (got.size() < sent.size()) {
      const auto r = recv(c, buf.data(), static_cast<int>(buf.size()), 0);
      if (r <= 0) return;
      got.insert(got.end(), buf.begin(), buf.begin() + r);
    }
    const std::uint8_t ack = 1;
    SendAllBytes(c, &ack, 1);
  });
  ASSERT_TRUE(mock.Start());
  UsbmuxClient client("127.0.0.1", mock.port());
  Tunnel tunnel;
  ASSERT_EQ(client.Connect(7, 2345, tunnel), MuxStatus::Ok);
  ASSERT_TRUE(tunnel.SendAll(sent));
  std::uint8_t ack = 0;
  ASSERT_EQ(tunnel.Recv(std::span<std::uint8_t>(&ack, 1)), 1);  // also waits for an idle peer
  EXPECT_TRUE(got == sent);
  EXPECT_EQ(tunnel.Recv(std::span<std::uint8_t>(&ack, 1)), 0) << "the peer hanging up reads as 0";
}
