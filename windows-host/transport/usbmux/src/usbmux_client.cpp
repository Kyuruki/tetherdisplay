// usbmux client — portable BSD-socket implementation. See usbmux_client.hpp.
#include "td/usbmux/usbmux_client.hpp"

#include "td/usbmux/usbmux_protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using sock_t = SOCKET;
namespace {
constexpr sock_t kBad = INVALID_SOCKET;
int close_sock(sock_t s) { return closesocket(s); }
void set_nonblocking(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
constexpr int kSendFlags = 0;
struct WsaInit {
  WsaInit() { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); }
  ~WsaInit() { WSACleanup(); }
};
WsaInit g_wsa;  // process-wide Winsock init
}  // namespace
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
namespace {
constexpr sock_t kBad = -1;
int close_sock(sock_t s) { return ::close(s); }
void set_nonblocking(sock_t s) { ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;  // a peer that hung up is a failed send, not a SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif
}  // namespace
#endif

namespace td::usbmux {
namespace {

sock_t as_sock(std::int64_t s) { return static_cast<sock_t>(s); }

sock_t DialTcp(const std::string& host, std::uint16_t port) {
  sock_t s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == kBad) return kBad;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) { close_sock(s); return kBad; }
  if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { close_sock(s); return kBad; }
  return s;
}

MuxStatus WaitReadable(sock_t s, int timeout_ms) {
  if (timeout_ms < 0) return MuxStatus::Ok;
  fd_set rs;
  FD_ZERO(&rs);
  FD_SET(s, &rs);
  timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  const int r = select(static_cast<int>(s) + 1, &rs, nullptr, nullptr, &tv);
  if (r > 0) return MuxStatus::Ok;
  return (r == 0) ? MuxStatus::Timeout : MuxStatus::RecvFailed;
}

bool SendAllRaw(sock_t s, const std::uint8_t* data, std::size_t n) {
  std::size_t sent = 0;
  while (sent < n) {
    const auto r = send(s, reinterpret_cast<const char*>(data + sent),
                        static_cast<int>(n - sent), 0);
    if (r <= 0) return false;
    sent += static_cast<std::size_t>(r);
  }
  return true;
}

MuxStatus RecvExact(sock_t s, std::uint8_t* buf, std::size_t n, int timeout_ms) {
  std::size_t got = 0;
  while (got < n) {
    if (auto st = WaitReadable(s, timeout_ms); st != MuxStatus::Ok) return st;
    const auto r = recv(s, reinterpret_cast<char*>(buf + got), static_cast<int>(n - got), 0);
    if (r <= 0) return MuxStatus::RecvFailed;
    got += static_cast<std::size_t>(r);
  }
  return MuxStatus::Ok;
}

bool SendPacket(sock_t s, std::uint32_t tag, const std::string& plist) {
  auto pkt = EncodePacket(
      tag, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(plist.data()),
                                         plist.size()));
  return SendAllRaw(s, pkt.data(), pkt.size());
}

MuxStatus RecvPacket(sock_t s, int timeout_ms, std::string& plist_out) {
  std::uint8_t hb[kHeaderSize];
  if (auto st = RecvExact(s, hb, kHeaderSize, timeout_ms); st != MuxStatus::Ok) return st;
  auto h = DecodeHeader(hb);
  if (!h) return MuxStatus::Protocol;
  const std::size_t plen = h->length - kHeaderSize;
  plist_out.resize(plen);
  if (plen == 0) return MuxStatus::Ok;
  return RecvExact(s, reinterpret_cast<std::uint8_t*>(plist_out.data()), plen, timeout_ms);
}

MuxStatus MapResult(int number) {
  switch (number) {
    case kResultBadDevice: return MuxStatus::ResultBadDevice;
    case kResultConnRefused: return MuxStatus::ResultConnRefused;
    default: return MuxStatus::ResultError;
  }
}

}  // namespace

const char* to_string(MuxStatus s) {
  switch (s) {
    case MuxStatus::Ok: return "Ok";
    case MuxStatus::ConnectFailed: return "ConnectFailed";
    case MuxStatus::SendFailed: return "SendFailed";
    case MuxStatus::RecvFailed: return "RecvFailed";
    case MuxStatus::Timeout: return "Timeout";
    case MuxStatus::Protocol: return "Protocol";
    case MuxStatus::ResultBadDevice: return "ResultBadDevice";
    case MuxStatus::ResultConnRefused: return "ResultConnRefused";
    case MuxStatus::ResultError: return "ResultError";
  }
  return "Unknown";
}

Tunnel::Tunnel(std::int64_t sock) : sock_(sock) {
  if (sock_ >= 0) set_nonblocking(as_sock(sock_));
}

Tunnel::~Tunnel() { Close(); }

Tunnel& Tunnel::operator=(Tunnel&& o) noexcept {
  if (this != &o) {
    Close();
    sock_ = o.sock_;
    shut_down_ = o.shut_down_.load();
    o.sock_ = -1;
  }
  return *this;
}

void Tunnel::Shutdown() {
  shut_down_ = true;  // Winsock's shutdown() leaves a blocked send() or recv() waiting; WaitReady sees this
  if (sock_ >= 0) {
#if defined(_WIN32)
    ::shutdown(as_sock(sock_), SD_BOTH);
#else
    ::shutdown(as_sock(sock_), SHUT_RDWR);
#endif
  }
}

void Tunnel::Close() {
  if (sock_ >= 0) {
    close_sock(as_sock(sock_));
    sock_ = -1;
  }
}

bool Tunnel::SendAll(std::span<const std::uint8_t> data) {
  if (!valid()) return false;
  std::size_t sent = 0;
  while (sent < data.size()) {
    if (shut_down_) return false;
    const auto r = send(as_sock(sock_), reinterpret_cast<const char*>(data.data() + sent),
                        static_cast<int>(data.size() - sent), kSendFlags);
    if (r > 0) {
      sent += static_cast<std::size_t>(r);
    } else if (!would_block() || !WaitReady(/*to_send=*/true)) {
      return false;
    }
  }
  return true;
}

std::int64_t Tunnel::Recv(std::span<std::uint8_t> buf) {
  if (!valid()) return -1;
  while (!shut_down_) {
    const auto r = recv(as_sock(sock_), reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0);
    if (r >= 0) return r;
    if (!would_block() || !WaitReady(/*to_send=*/false)) return -1;
  }
  return -1;
}

bool Tunnel::WaitReady(bool to_send) const {
  while (!shut_down_) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(as_sock(sock_), &fds);
    timeval tv{0, 50000};  // returns as soon as the socket is ready; this only bounds a Shutdown()
    const int r = select(static_cast<int>(sock_) + 1, to_send ? nullptr : &fds, to_send ? &fds : nullptr,
                         nullptr, &tv);
    if (r != 0) return r > 0 || would_block();  // the transfer itself reports what is wrong
  }
  return false;
}

MuxStatus UsbmuxClient::WaitForDevice(int timeout_ms, AttachedDevice& out) {
  sock_t s = DialTcp(host_, port_);
  if (s == kBad) return MuxStatus::ConnectFailed;
  if (!SendPacket(s, /*tag=*/1, BuildListenPlist())) { close_sock(s); return MuxStatus::SendFailed; }

  // Skip Network/Detached/other events. One deadline covers them all, so a chatty service can't hold us.
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  int left_ms = timeout_ms;
  do {
    std::string plist;
    if (auto st = RecvPacket(s, left_ms, plist); st != MuxStatus::Ok) {
      close_sock(s);
      return st;
    }
    // The service also lists devices it reaches over Wi-Fi sync; the stream must only use the cable.
    if (auto dev = ParseAttached(plist); dev && dev->connection_type != "Network") {
      out = *dev;
      close_sock(s);  // we only need the DeviceID for M2; a real session keeps this open for events
      return MuxStatus::Ok;
    }
    // The answer to Listen itself. After a refusal no event will ever come, so waiting is pointless.
    if (ParseMessageType(plist) == "Result") {
      if (auto number = ParseResultNumber(plist); number && *number != kResultOk) {
        close_sock(s);
        return MapResult(*number);
      }
    }
    if (timeout_ms >= 0) {
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
      left_ms = static_cast<int>(std::max<std::int64_t>(left, 0));
    }
  } while (left_ms != 0);
  close_sock(s);
  return MuxStatus::Timeout;
}

MuxStatus UsbmuxClient::Connect(int device_id, std::uint16_t device_port, Tunnel& out) {
  sock_t s = DialTcp(host_, port_);  // Connect REQUIRES its own socket, separate from Listen
  if (s == kBad) return MuxStatus::ConnectFailed;
  if (!SendPacket(s, /*tag=*/2, BuildConnectPlist(device_id, device_port))) {
    close_sock(s);
    return MuxStatus::SendFailed;
  }
  std::string plist;
  if (auto st = RecvPacket(s, /*timeout_ms=*/5000, plist); st != MuxStatus::Ok) {
    close_sock(s);
    return st;
  }
  auto number = ParseResultNumber(plist);
  if (!number) { close_sock(s); return MuxStatus::Protocol; }
  if (*number != kResultOk) { close_sock(s); return MapResult(*number); }
  out = Tunnel(static_cast<std::int64_t>(s));  // socket is now the raw tunnel; Tunnel owns it
  return MuxStatus::Ok;
}

}  // namespace td::usbmux
