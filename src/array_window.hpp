#ifndef NY_COMPILER_ARRAY_WINDOW_HPP
#define NY_COMPILER_ARRAY_WINDOW_HPP

#include <cstdint>

namespace ny {

// A zero-length window may start at the end. Subtract only after validating
// the offset, so an overflowing sum cannot authorize any partial write.
inline bool valid_array_window(std::uint64_t length, std::int64_t offset,
                               std::int64_t count) noexcept {
  return offset >= 0 && count >= 0 &&
         static_cast<std::uint64_t>(offset) <= length &&
         static_cast<std::uint64_t>(count) <= length - static_cast<std::uint64_t>(offset);
}

// A range is one row. Prove the last row fits before visiting the first.
// Dividing the remaining room avoids even a wide rows * stride product.
template <class WriteRow>
bool try_fill_array_rows(std::uint64_t length, std::int64_t offset,
                         std::int64_t width, std::int64_t rows,
                         std::int64_t stride, WriteRow write_row) {
  if (width < 0 || rows < 0 || stride < width ||
      !valid_array_window(length, offset, 0))
    return false;
  if (width == 0 || rows == 0)
    return true;
  if (!valid_array_window(length, offset, width))
    return false;
  const auto first = static_cast<std::uint64_t>(offset);
  const auto count = static_cast<std::uint64_t>(width);
  const auto step = static_cast<std::uint64_t>(stride);
  const auto height = static_cast<std::uint64_t>(rows);
  if (height > 1 && height - 1 > (length - first - count) / step)
    return false;
  for (std::uint64_t row = 0; row < height; ++row)
    write_row(first + row * step, count);
  return true;
}

} // namespace ny
#endif
