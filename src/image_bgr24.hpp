#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace ny::bgr24 {

inline constexpr char name[] = "image.try_pack_bgr24";
inline constexpr std::array<const char *, 6> parameters{
    "array<i32>", "i32", "i32", "i32", "array<u8>", "i32"};
inline constexpr char invalid_call[] =
    "image.try_pack_bgr24 requires 6 arguments and a bool result";

inline bool valid_call(const std::vector<std::string> &args) {
  return args.size() == 4 && args[0] == "intrinsic" && args[1] == name &&
         args[2] == "6" && args[3] == "bool";
}

// Storage belongs to the caller. Prove both windows fit before reading a
// pixel or storing a byte, including for dimensions near the i32 limit.
template <class ReadPixel, class WriteByte>
bool pack(std::uint64_t pixels, std::int64_t width, std::int64_t height,
          std::int64_t scale, std::uint64_t bytes, std::int64_t offset,
          ReadPixel read_pixel, WriteByte write_byte) {
  constexpr auto maximum = std::numeric_limits<std::int32_t>::max();
  if (width <= 0 || width > maximum || height <= 0 || height > maximum ||
      scale <= 0 || scale > maximum || offset < 0 || offset > maximum ||
      static_cast<std::uint64_t>(offset) > bytes)
    return false;
  const auto w = static_cast<std::uint64_t>(width);
  const auto h = static_cast<std::uint64_t>(height);
  const auto repeat = static_cast<std::uint64_t>(scale);
  auto next = static_cast<std::uint64_t>(offset);
  // w*h fits in 62 bits. Multiplying by both scale factors might not.
  if (w * h > pixels || w * h > (bytes - next) / 3 / repeat / repeat)
    return false;

  for (std::uint64_t y = 0; y < h; ++y) {
    for (std::uint64_t row = 0; row < repeat; ++row) {
      for (std::uint64_t x = 0; x < w; ++x) {
        const auto rgb = static_cast<std::uint32_t>(read_pixel(y * w + x));
        for (std::uint64_t copy = 0; copy < repeat; ++copy) {
          write_byte(next++, static_cast<std::uint8_t>(rgb));
          write_byte(next++, static_cast<std::uint8_t>(rgb >> 8));
          write_byte(next++, static_cast<std::uint8_t>(rgb >> 16));
        }
      }
    }
  }
  return true;
}

} // namespace ny::bgr24
