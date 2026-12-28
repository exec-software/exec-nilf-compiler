#ifndef NIL_QR_PNG_HPP
#define NIL_QR_PNG_HPP

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ny::detail {

struct QrPngResult {
  std::vector<std::uint8_t> bytes;
  std::string error;
};

bool qr_png_available();
QrPngResult encode_qr_png(std::string_view payload, std::int64_t size, std::int64_t margin,
                         std::int64_t dark, std::int64_t light);

} // namespace ny::detail

#endif
