#include "qr_png.hpp"

#if defined(NIL_ENABLE_QR_PNG)
#include <qrcodegen.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#endif

namespace ny::detail {

#if defined(NIL_ENABLE_QR_PNG)
namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t maximum_payload = 2048;
constexpr std::int64_t maximum_size = 512;
constexpr std::int64_t maximum_margin = 16;

void append_u32(Bytes &bytes, std::uint32_t value) {
  for (int shift : {24, 16, 8, 0}) bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

void append_chunk(Bytes &png, const std::array<char, 4> &kind, const Bytes &data) {
  append_u32(png, static_cast<std::uint32_t>(data.size()));
  const auto start = png.size();
  png.insert(png.end(), kind.begin(), kind.end());
  png.insert(png.end(), data.begin(), data.end());
  std::uint32_t crc = 0xffffffff;
  for (auto index = start; index < png.size(); ++index) {
    crc ^= png[index];
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 1) == 0 ? (crc >> 1) : ((crc >> 1) ^ 0xedb88320);
  }
  append_u32(png, crc ^ 0xffffffff);
}

Bytes stored_zlib(const Bytes &scanlines) {
  // One final uncompressed Deflate block. A filtered 512px one-bit image
  // needs no more than 33280 bytes, below the 65535-byte block limit.
  const auto length = static_cast<std::uint16_t>(scanlines.size());
  const auto complement = static_cast<std::uint16_t>(~length);
  Bytes result{0x78, 0x01, 0x01, static_cast<std::uint8_t>(length),
               static_cast<std::uint8_t>(length >> 8), static_cast<std::uint8_t>(complement),
               static_cast<std::uint8_t>(complement >> 8)};
  result.insert(result.end(), scanlines.begin(), scanlines.end());
  std::uint32_t first = 1;
  std::uint32_t second = 0;
  for (auto sample : scanlines) {
    first = (first + sample) % 65521;
    second = (second + first) % 65521;
  }
  append_u32(result, (second << 16) | first);
  return result;
}

} // namespace
#endif

bool qr_png_available() {
#if defined(NIL_ENABLE_QR_PNG)
  return true;
#else
  return false;
#endif
}

QrPngResult encode_qr_png(std::string_view payload, std::int64_t size, std::int64_t margin,
                         std::int64_t dark, std::int64_t light) {
#if defined(NIL_ENABLE_QR_PNG)
  if (payload.empty() || payload.size() > maximum_payload)
    return {{}, "QR payload must be from 1 through 2048 bytes"};
  if (size < 1 || size > maximum_size || margin < 0 || margin > maximum_margin ||
      dark < 0 || light > 255 || light <= dark)
    return {{}, "invalid QR image size, margin, or grayscale values"};

  std::array<std::uint8_t, qrcodegen_BUFFER_LEN_MAX> input{};
  std::array<std::uint8_t, qrcodegen_BUFFER_LEN_MAX> symbol{};
  std::copy(payload.begin(), payload.end(), input.begin());
  if (!qrcodegen_encodeBinary(input.data(), payload.size(), symbol.data(), qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, false))
    return {{}, "QR payload exceeds the symbol capacity"};

  const auto modules = qrcodegen_getSize(symbol.data());
  const auto scale = size / (modules + 2 * margin);
  if (scale == 0) return {{}, "QR image is too small for the symbol and its margin"};
  const auto offset = (size - modules * scale) / 2;
  const auto stride = (size + 7) / 8 + 1;
  Bytes scanlines(static_cast<std::size_t>(size * stride), 0xff);
  for (std::int64_t y = 0; y < size; ++y) scanlines[y * stride] = 0;
  for (int y = 0; y < modules; ++y) {
    for (int x = 0; x < modules; ++x) {
      if (!qrcodegen_getModule(symbol.data(), x, y)) continue;
      const auto left = offset + x * scale;
      const auto top = offset + y * scale;
      for (auto row = top; row < top + scale; ++row) {
        for (auto column = left; column < left + scale; ++column) {
          auto &pixel = scanlines[row * stride + 1 + column / 8];
          pixel &= static_cast<std::uint8_t>(~(0x80u >> (column % 8)));
        }
      }
    }
  }

  Bytes output{137, 80, 78, 71, 13, 10, 26, 10};
  Bytes header;
  append_u32(header, static_cast<std::uint32_t>(size));
  append_u32(header, static_cast<std::uint32_t>(size));
  header.insert(header.end(), {1, 3, 0, 0, 0});
  append_chunk(output, {'I', 'H', 'D', 'R'}, header);
  const auto ink = static_cast<std::uint8_t>(dark);
  const auto paper = static_cast<std::uint8_t>(light);
  append_chunk(output, {'P', 'L', 'T', 'E'}, {ink, ink, ink, paper, paper, paper});
  append_chunk(output, {'I', 'D', 'A', 'T'}, stored_zlib(scanlines));
  append_chunk(output, {'I', 'E', 'N', 'D'}, {});
  return {std::move(output), {}};
#else
  (void)payload;
  (void)size;
  (void)margin;
  (void)dark;
  (void)light;
  return {{}, "QR PNG encoding is unavailable in this interpreter"};
#endif
}

} // namespace ny::detail
