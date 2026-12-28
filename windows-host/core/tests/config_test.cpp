// Portable unit tests for the host config (M6).
#include "td/core/config.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>

using namespace td::core;

namespace {
// The bytes an editor writes when it saves `text` as UTF-16 with a byte order mark.
std::string Utf16File(std::u16string_view text, bool big_endian) {
  std::string out;
  auto put = [&](char16_t u) {
    const char lo = static_cast<char>(u & 0xFF), hi = static_cast<char>(u >> 8);
    out += big_endian ? hi : lo;
    out += big_endian ? lo : hi;
  };
  put(0xFEFF);
  for (char16_t u : text) put(u);
  return out;
}
}  // namespace

TEST(Config, RoundTrips) {
  Config c;
  c.device_port = 4000;
  c.use_hevc = false;
  c.target_bitrate_kbps = 40000;
  c.max_bitrate_kbps = 60000;
  c.fps = 30;
  EXPECT_EQ(ParseConfig(SerializeConfig(c)), c);
}

TEST(Config, ClampsOutOfRange) {
  auto c = ParseConfig("device_port=0\nfps=999\nmax_bitrate_kbps=500000\ntarget_bitrate_kbps=400000\n");
  EXPECT_EQ(c.device_port, 2345);                          // 0 -> default
  EXPECT_EQ(c.fps, 240u);                                  // capped
  EXPECT_EQ(c.max_bitrate_kbps, td::encode::kUsb2VideoCeilingKbps);  // USB-2 ceiling
  EXPECT_EQ(c.target_bitrate_kbps, td::encode::kUsb2VideoCeilingKbps);  // can't exceed max
}

TEST(Config, TargetClampedBelowMax) {
  auto c = ParseConfig("max_bitrate_kbps=30000\ntarget_bitrate_kbps=90000\n");
  EXPECT_EQ(c.max_bitrate_kbps, 30000u);
  EXPECT_EQ(c.target_bitrate_kbps, 30000u);  // target <= max
}

TEST(Config, OutOfRangePortKeepsDefaultAndMalformedLinesSkipped) {
  // device_port > 65535 must not truncate-wrap; malformed lines are skipped without crashing.
  auto c = ParseConfig("device_port=70000\nno_equals_line\n=missingkey\nfps=\n");
  EXPECT_EQ(c.device_port, 2345);  // 70000 rejected -> default (not the wrapped 4464)
  EXPECT_EQ(c.fps, 60u);           // empty value ignored -> default
}

TEST(Config, ValuesAboveUint32MaxClampInsteadOfWrapping) {
  // 2^32 silently truncates to 0 if cast directly to uint32_t, turning huge values into minimums.
  auto c = ParseConfig(
      "fps=4294967296\nmax_bitrate_kbps=4294967296\ntarget_bitrate_kbps=4294967296\n");
  EXPECT_EQ(c.fps, 240u);
  EXPECT_EQ(c.max_bitrate_kbps, td::encode::kUsb2VideoCeilingKbps);
  EXPECT_EQ(c.target_bitrate_kbps, td::encode::kUsb2VideoCeilingKbps);

  auto c2 = ParseConfig("fps=4294967297\n");
  EXPECT_EQ(c2.fps, 240u);
}

TEST(Config, UnknownKeysAndCommentsIgnored) {
  auto c = ParseConfig("# a comment\nfuture_key=whatever\nfps=24  # inline comment\n");
  EXPECT_EQ(c.fps, 24u);
  EXPECT_EQ(c.device_port, 2345);  // unchanged default
}

TEST(Config, CodecParsing) {
  EXPECT_FALSE(ParseConfig("codec=h264").use_hevc);
  EXPECT_TRUE(ParseConfig("codec=hevc").use_hevc);
  EXPECT_TRUE(ParseConfig("codec=anything-else").use_hevc);  // default to HEVC
}

TEST(Config, CodecIgnoresCase) {
  EXPECT_FALSE(ParseConfig("codec=H264").use_hevc);
  EXPECT_TRUE(ParseConfig("codec=HEVC").use_hevc);
}

TEST(Config, Utf8ByteOrderMarkDoesNotHideFirstSetting) {
  // Notepad ("UTF-8 with BOM") and Windows PowerShell 5.1 put these three bytes at the start of the file.
  auto c = ParseConfig("\xEF\xBB\xBF" "device_port=4000\nfps=30\n");
  EXPECT_EQ(c.device_port, 4000);
  EXPECT_EQ(c.fps, 30u);
}

TEST(Config, Utf16FilesAreRead) {
  // Notepad's "UTF-16 LE" / "UTF-16 BE" (once "Unicode"), and `>` in Windows PowerShell 5.1.
  for (bool big_endian : {false, true}) {
    SCOPED_TRACE(big_endian);
    auto c = ParseConfig(Utf16File(u"device_port=4000\r\ncodec=h264\r\nfps=30\r\n", big_endian));
    EXPECT_EQ(c.device_port, 4000);
    EXPECT_FALSE(c.use_hevc);
    EXPECT_EQ(c.fps, 30u);
  }
}

TEST(Config, Utf16NonAsciiCharactersDoNotTurnIntoSyntax) {
  // U+0A23 holds the bytes of '#' and a newline, U+013D the byte of '='. Neither is one of those.
  auto c = ParseConfig(Utf16File(u"# \u0A23fps=24\nfps\u013D25\nfps=3\u0130\ndevice_port=4000", false));
  EXPECT_EQ(c.fps, 60u);
  EXPECT_EQ(c.device_port, 4000);
}

TEST(Config, Utf16FileOnDiskIsReadToTheEnd) {
  // U+041A (a Cyrillic letter) holds the byte 0x1A, which ends a file opened in Windows text mode.
  const std::string path = testing::TempDir() + "td_config_utf16_test.txt";
  std::ofstream(path, std::ios::binary) << Utf16File(u"# \u041A\r\nfps=30\r\n", false);
  const auto c = LoadConfig(path);
  std::remove(path.c_str());
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->fps, 30u);
}

TEST(Config, MissingFileReturnsNullopt) {
  EXPECT_FALSE(LoadConfig("/tmp/td-nonexistent-config-xyz.conf").has_value());
}
