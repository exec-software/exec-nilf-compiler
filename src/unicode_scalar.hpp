#ifndef NIL_COMPILER_UNICODE_SCALAR_HPP
#define NIL_COMPILER_UNICODE_SCALAR_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ny::detail {

// One shortest-form Unicode scalar. U+0000 is valid here. The native
// NUL-terminated text boundary enforces its additional restriction.
inline std::optional<std::int32_t> decode_single_utf8_scalar(std::string_view text) noexcept {
  if (text.empty() || text.size() > 4)
    return std::nullopt;
  const auto byte = [&](std::size_t index) {
    return static_cast<unsigned char>(text[index]);
  };
  const unsigned char first = byte(0);
  std::size_t length = 0;
  std::uint32_t value = 0;
  std::uint32_t minimum = 0;
  if (first <= 0x7f) {
    length = 1;
    value = first;
  } else if ((first & 0xe0U) == 0xc0U) {
    length = 2;
    value = first & 0x1fU;
    minimum = 0x80;
  } else if ((first & 0xf0U) == 0xe0U) {
    length = 3;
    value = first & 0x0fU;
    minimum = 0x800;
  } else if ((first & 0xf8U) == 0xf0U) {
    length = 4;
    value = first & 0x07U;
    minimum = 0x10000;
  } else {
    return std::nullopt;
  }
  if (text.size() != length)
    return std::nullopt;
  for (std::size_t index = 1; index < length; ++index) {
    const unsigned char continuation = byte(index);
    if ((continuation & 0xc0U) != 0x80U)
      return std::nullopt;
    value = (value << 6U) | (continuation & 0x3fU);
  }
  if (value < minimum || value > 0x10ffffU ||
      (value >= 0xd800U && value <= 0xdfffU))
    return std::nullopt;
  return static_cast<std::int32_t>(value);
}

inline std::optional<std::string> encode_utf8_scalar(std::int64_t value) {
  if (value < 0 || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
    return std::nullopt;
  std::string result;
  if (value <= 0x7f) {
    result.push_back(static_cast<char>(value));
  } else if (value <= 0x7ff) {
    result.push_back(static_cast<char>(0xc0 | (value >> 6)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  } else if (value <= 0xffff) {
    result.push_back(static_cast<char>(0xe0 | (value >> 12)));
    result.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  } else {
    result.push_back(static_cast<char>(0xf0 | (value >> 18)));
    result.push_back(static_cast<char>(0x80 | ((value >> 12) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  }
  return result;
}

} // namespace ny::detail

#endif
