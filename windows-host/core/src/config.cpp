// Host config parse/serialize/clamp — portable. See config.hpp.
#include "td/core/config.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>

namespace td::core {
namespace {

constexpr std::uint32_t kMinBitrate = 5000;

std::string trim(std::string_view s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string_view::npos) return {};
  const auto e = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(b, e - b + 1));
}

std::optional<std::uint64_t> toU64(const std::string& s) {
  std::uint64_t v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
  return v;
}

std::uint32_t clampToU32(std::uint64_t v) {
  return static_cast<std::uint32_t>(
      std::min<std::uint64_t>(v, std::numeric_limits<std::uint32_t>::max()));
}

// Notepad's "UTF-16" (once "Unicode") files. Every setting is plain ASCII, so any other character, which
// can only matter in a comment, becomes '?'. Text without a UTF-16 byte order mark is returned as it is.
std::string FromUtf16(std::string_view text) {
  const bool little = text.starts_with("\xFF\xFE");
  if (!little && !text.starts_with("\xFE\xFF")) return std::string(text);
  std::string out;
  for (std::size_t i = 2; i + 1 < text.size(); i += 2) {
    const char lo = text[little ? i : i + 1];
    const char hi = text[little ? i + 1 : i];
    out += (hi == 0 && static_cast<unsigned char>(lo) < 0x80) ? lo : '?';
  }
  return out;
}

}  // namespace

Config& Clamp(Config& c) {
  if (c.device_port == 0) c.device_port = 2345;
  c.fps = std::clamp<std::uint32_t>(c.fps, 1, 240);
  c.max_bitrate_kbps = std::clamp(c.max_bitrate_kbps, kMinBitrate, encode::kUsb2VideoCeilingKbps);
  c.target_bitrate_kbps = std::clamp(c.target_bitrate_kbps, kMinBitrate, c.max_bitrate_kbps);
  return c;
}

Config ParseConfig(std::string_view text) {
  if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);  // UTF-8 BOM, as some editors save
  Config c;
  std::istringstream in{FromUtf16(text)};
  std::string line;
  while (std::getline(in, line)) {
    const auto hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);  // strip comments
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trim(line.substr(0, eq));
    const std::string val = trim(line.substr(eq + 1));
    if (key == "device_port") {
      if (auto v = toU64(val); v && *v <= 65535) c.device_port = static_cast<std::uint16_t>(*v);
    } else if (key == "codec") {
      c.use_hevc = (val != "h264" && val != "H264");
    } else if (key == "target_bitrate_kbps") {
      if (auto v = toU64(val)) c.target_bitrate_kbps = clampToU32(*v);
    } else if (key == "max_bitrate_kbps") {
      if (auto v = toU64(val)) c.max_bitrate_kbps = clampToU32(*v);
    } else if (key == "fps") {
      if (auto v = toU64(val)) c.fps = clampToU32(*v);
    }
    // unknown keys ignored
  }
  return Clamp(c);
}

std::string SerializeConfig(const Config& c) {
  std::ostringstream o;
  o << "# TetherDisplay host config\n"
    << "device_port=" << c.device_port << "\n"
    << "codec=" << (c.use_hevc ? "hevc" : "h264") << "\n"
    << "target_bitrate_kbps=" << c.target_bitrate_kbps << "\n"
    << "max_bitrate_kbps=" << c.max_bitrate_kbps << "\n"
    << "fps=" << c.fps << "\n";
  return o.str();
}

bool SaveConfig(const Config& c, const std::string& path) {
  std::ofstream f(path, std::ios::trunc);
  if (!f) return false;
  f << SerializeConfig(c);
  return f.good();
}

std::optional<Config> LoadConfig(const std::string& path) {
  std::ifstream f(path, std::ios::binary);  // text mode would end a UTF-16 file at any 0x1A byte
  if (!f) return std::nullopt;
  std::stringstream ss;
  ss << f.rdbuf();
  return ParseConfig(ss.str());
}

}  // namespace td::core
