// Command-line number parsing shared by the host tools that dial the iPad. Portable, header-only.
#ifndef TD_USBMUX_CLI_ARGS_HPP
#define TD_USBMUX_CLI_ARGS_HPP

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace td::usbmux {

// A whole decimal number in [1, max], or nullopt. Unlike atoi, this refuses "abc", "23x" and values that
// would wrap when narrowed (70000 is not port 4464).
inline std::optional<std::uint32_t> ParsePositiveArg(std::string_view text, std::uint32_t max) {
  std::uint32_t v = 0;
  const char* end = text.data() + text.size();
  const auto [p, ec] = std::from_chars(text.data(), end, v);
  if (ec != std::errc{} || p != end || v == 0 || v > max) return std::nullopt;
  return v;
}

inline std::optional<std::uint16_t> ParsePortArg(std::string_view text) {
  const auto v = ParsePositiveArg(text, 65535);
  if (!v) return std::nullopt;
  return static_cast<std::uint16_t>(*v);
}

}  // namespace td::usbmux

#endif  // TD_USBMUX_CLI_ARGS_HPP
